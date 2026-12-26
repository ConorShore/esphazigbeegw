# Interfaces of the host-testable core

Contract for three components that can be built and tested independently: `zb_phy`, `zb_mac`, `spinel`
(all under `firmware/components/`), plus the simulator `tests/host/rcp_sim`. The headers are the
primary contract for each function; this file covers what spans several headers. If the two ever
disagree, stop and report it instead of choosing.

Sources: `docs/PLAN.md` sections 4 and 5; `docs/research/02`, `04` (sections 2, 3, 7), `05`, `07`.

Status: all three components and `rcp_sim` are implemented. Cycle budgets and signal-to-noise limits
below are the design targets; measured values are in `docs/measurements/` (`phy-bench.md`, `M4a-demod-on-chip.md`).

## 1. Components and dependencies

```
 host UART/TCP <-> spinel  --rcp_radio_ops-->  sdr_radio (target)  or  rcp_sim (host)
                      ^     <--callbacks----        |  both are built from
                      |                             v
                 zb_mac/rcp_radio.h            zb_mac  +  zb_phy
```

| Component | Headers | Uses |
|---|---|---|
| zb_phy | `zb_phy.h` constants, chips, CRC (complete, inline); `zb_phy_port.h` sample words (complete); `zb_mod.h`; `zb_demod.h`; `zb_energy.h` | nothing |
| zb_mac | `rcp_radio.h` radio boundary (types only); `zb_spsc.h` ring (complete, inline); `zb_srcmatch.h`; `zb_mac_rx.h`; `zb_mac_tx.h` | zb_phy inline helpers only |
| spinel | `spinel_proto.h` numbers (complete); `spinel_hdlc.h`; `spinel_codec.h`; `spinel_rcp.h` | `rcp_radio.h`, `zb_phy.h` inline helpers |

`zb_mac` and `spinel` call no non-inline function of another component, so each can be
changed and tested alone. Only `rcp_sim` needs all three.

## 2. Conventions

| Topic | Rule |
|---|---|
| Language | C11, no extensions needed. Not C++ (atomics). Allowed includes: `stdint`, `stdbool`, `stddef`, `stdatomic`, `string`, and our own headers |
| Forbidden in components | heap, VLAs, `float`/`double`, stdio, ESP-IDF headers, `__builtin_popcount` (libgcc call). Checked by the `source_rules` test |
| State | only in caller-provided structs. No writable file-scope variables; `static const` tables are fine |
| PSDU length | `len` always INCLUDES the two FCS octets (5..127) |
| PAN id, short address | `uint16_t` value; little endian on air and in Spinel |
| EUI-64 | `uint64_t` as printed: `00:12:4B:00:01:02:03:04` = `0x00124B0001020304`. Most significant octet first in Spinel, least significant first on air |
| Bit/chip order | octet: low nibble first; chip sequence: bit 31 first, even chips on I |
| Radio time | us since boot, `uint64_t`; or its low 32 bits, compared by signed difference |
| RX position | sample number at 16 MS/s, free-running `uint32_t`; 16 per us, 8 per chip, 256 per symbol |
| TX position | sample number from the start of a frame at 40 MS/s; 20 per chip, 640 per symbol |
| Power | `int8_t` dBm; -128 = invalid or off |
| Errors | `rcp_err_t` at the radio boundary, `bool` or a size of 0 elsewhere. NULL pointers and calls against the documented order are programming errors and need not be detected |
| Pointers in callbacks | valid only during the callback |
| Stack | under 512 octets per call chain in `zb_phy` and `zb_mac` (radio loop), 1.5 KiB in `spinel` |

## 3. Threads

Target: core 0 runs FreeRTOS with the **host task**; core 1 runs only the **radio loop**, with
interrupts masked, from IRAM. In `rcp_sim` both roles run on one thread.

| Code | Context | Notes |
|---|---|---|
| `spinel_*`, `hdlc_*` | host task | `hdlc_decoder_push` is also ISR-safe |
| all `rcp_radio_ops_t` functions, all callbacks | host task | callbacks only from inside `process()` |
| `zb_demod_*`, `zb_energy_*`, `zb_mac_rx_*`, `zb_mac_tx_*` | radio loop | |
| `zb_mod_render`, `zb_mod_patch` | either; ACK and first TX bank normally on core 0, see 4.1.1 | read-only on `zb_mod_t`; different buffers, or disjoint ranges of one, may be rendered concurrently |
| `zb_mod_wave_init`, `zb_demod_init` | before the radio loop starts | |
| `zb_txq_push` | host task (producer) | |
| `zb_txq_peek`, `zb_txq_pop` | radio loop (consumer) | |
| `zb_srcmatch_update_*`, `_enable`, `_clear` | host task (writer) | |
| `zb_srcmatch_pending_*` | radio loop (reader) | wait-free in practice |
| `zb_spsc_*` | one producer, one consumer | |

Data crosses the cores in exactly these ways, all without locks:

| Object | From, to | Type |
|---|---|---|
| transmit requests | host, radio | `zb_txq_t` |
| transmit results | radio, host | ring of 16 `rcp_tx_result_t` |
| received frames | radio, host | ring of `RCP_RX_QUEUE_LEN` `rcp_rx_frame_t` |
| source-match tables | host, radio | `zb_srcmatch_t` |
| configuration, scan start, reset | host, radio | command mailbox private to `sdr_radio`, one command at a time, acknowledged |
| waveform jobs (stage ACK, stage first TX bank) and their completion | radio, core 0 renderer | private to `sdr_radio`; carries a `zb_mod_t` and a job number, so that a stale result is recognised |
| scan result, statistics | radio, host | private to `sdr_radio` |

**IRAM.** `linker.lf` puts all code and constants of `zb_phy` and `zb_mac` in internal memory, so
no attribute is needed in the sources. `spinel` stays in flash. Compiler-generated calls
(`memcpy`, 64-bit helpers) must be checked in the link map by whoever changes `sdr_radio`.

**Rules that both radio implementations must follow**

1. Start no new transmission while the result ring is full.
2. An ACK promises delivery: before acknowledging, check that the receive ring has a free slot. If
   not, send no ACK, drop the frame and count `rx_dropped`; the sender will retry.
3. Change `zb_mac_rx_cfg_t` only between frames.
4. On `set_channel` and friends, finish the frame being transmitted (all its attempts), apply, then
   go on with the queue.
5. Table changes, CCA threshold, TX power, `get_rssi`, `get_stats` and `submit_tx` do not go through
   the mailbox and never wait for the radio loop.
6. A queue is emptied only by its consumer: on `reset` and on disable the radio loop drains
   `zb_txq_t` when told to; the host task drains the result and receive rings itself.
7. Duplicates (same source and sequence number) are acknowledged again and passed up again, as
   OpenThread's RCP does. The hosts reject duplicates in their upper layers.

## 4. Data flow

### 4.1 Receive and automatic ACK

```
 air       ...preamble SFD PHR | b0 ... seq ... dst ... src cmd fcs |<---- 192 us ---->| ACK (352 us)
 events                SFD  PHR  BYTE BYTE BYTE ...                END
 zb_mac_rx             begin     byte: ack=YES,seq known, fp guess  end: final
 staging                       patch ACK (seq, fp guess) -> patch fp    start exactly at END.sample + 3072
```

1. The radio loop captures blocks (64 us; the last one of a frame is cut at
   `zb_demod_frame_end` + `ZB_DEMOD_LOOKAHEAD`) and calls `zb_demod_feed` directly on the bank memory,
   without copying. It feeds exactly the samples that belong to the block, split where the bank
   was switched or wraps, so run lengths are arbitrary.
2. SFD: remember the time. PHR: `zb_mac_rx_begin`. BYTE: `zb_mac_rx_byte`.
3. As soon as the sequence number is known (`ZB_HAVE_SEQ`), the ACK-request bit is set and `v.ack` is
   not NO, build the ACK with the current `v.fp` guess (`zb_mac_build_ack`, `zb_mod_init`) and order
   its staging. Do not wait for `v.ack == YES`: that comes four octets later, which is too late if
   the bank has to be rendered in full. A wrong guess sends nothing; at worst
   it destroys staged transmit data, which has to be rendered again (4.2).
4. When `v.fp` changes, order a patch of symbols 13 and 18-21. For a 12-octet Data Request the guess
   already uses the source-match table at the last source octet, 96 us of air time before the frame
   ends, and only a command that is not a Data Request changes it again at the identifier.
5. END: `zb_mac_rx_end(fcs_ok)`. If `ack == YES` (and rule 2 holds) start the ACK so that its first
   chip is on air 192 us after `END.sample`; never earlier. Later is allowed up to 100 us (count
   `ack_late`); beyond that suppress it (count `ack_suppressed`).
6. If `accept == YES`, queue an `rcp_rx_frame_t`. `flags` gets `RCP_RX_FLAG_ACKED_FP` only if an ACK
   was really sent and carried frame pending = 1. Queue it after the ACK has been started, so that
   the flag is true. A frame whose ACK was suppressed is still delivered.
7. If `is_ack`, pass sequence and pending bit to `zb_mac_tx_event`.
8. After any transmission call `zb_demod_reset` and resume reception immediately.

#### 4.1.1 Where the ACK waveform is made

Two hardware facts rule out the obvious solution (rendering on core 1 on demand):

- One 64 us block is 15360 cycles and demodulation may take 11000 of them. A full ACK (14120 words)
  costs up to 56000 cycles, a patch of 7 symbols up to 18000. Neither fits.
- The CPU cannot access a 64 KiB bank while the capture or DAC engine owns it. The ACK bank must
  therefore be final, frame-pending bit included, before the DAC is armed. Patching the tail of an
  ACK that is already playing is impossible.

So: bank 0 is never used for capture; capture alternates between banks 1 and 2. While no data frame
is staged, bank 0 always holds a complete ACK, and only symbols 13 and 16-21 are patched per frame.
If bank 0 holds a staged data frame when an SFD arrives, start at once to restore ACK symbols 0-12 and
14-15, which are the same in every ACK. Core 0 renders, in a high-priority IRAM context that is not
delayed by the UART; core 1 only posts jobs and checks the completed job number before arming. If the
job is not complete in time, the ACK is late or suppressed, and counted. Core 1 may render only if
the measured spare time allows it, one symbol at a time.

| Time budget for the shortest poll (12 octets), worst block alignment | |
|---|---|
| sequence number visible to core 1 (after up to 64 us of block and 46 us of demodulation) | 178 us before the frame ends |
| pending bit (table lookup) visible, likewise | 14 us after the frame ends |
| front end must start switching (estimate 75 us including settling, not measured) | 117 us after it |
| so: full ACK render has | 295 us, needs up to 235 us |
| and: patch of the pending bit (5 symbols) has | 103 us, needs up to 54 us |

ACK state belongs to one frame. A frame with a bad FCS must leave nothing behind that could affect
the next one (a known fault of the reference firmware).

Frame RSSI: energy of the last receive block that lies completely between SFD and END; if there is
none, of the block that contains END. Timestamp: end of the SFD.

### 4.2 Transmit

```
 host -> STREAM_RAW set (TID) -> submit_tx -> zb_txq_t -> radio loop:
   [retune if the channel differs] -> zb_mac_tx_start -> WAIT/CCA/TRANSMIT/LISTEN_ACK ... -> COMPLETE
   -> zb_txq_pop, result ring -> process() -> tx_done -> LAST_STATUS with the same TID
```

- Strict FIFO, one frame at a time, one reply per request in order. Never reorder.
- The loop keeps receiving and acknowledging during WAIT, CCA and LISTEN_ACK.
- After an attempt without an ACK the next backoff starts `retry_gap_us` later (`zb_mac_tx_t`, set from
  `SDR_RADIO_RETRY_GAP_US`, default 1500 us, 0 = the standard, at most 10 ms). It is part of the same WAIT as the backoff. The
  first attempt and retries after a CCA failure or a radio fault are not delayed. One frame takes at most 0.43 s
  without the gap and 0.50 s with the longest one (sum in `zb_mac_tx.h`).
- A frame longer than one ACK needs several DAC banks: play `zb_mod_bank(mod, 24, 14, k)` in order.
  Only `k = 0` can be staged while receiving (physical bank 0; capture owns the other two). The
  receiver stops when the front end switches, and from then on core 1 has nothing else to do: while
  bank `k` plays it renders `k + 1` into a free bank, and `k + 2` if time is left.
- Bank 0 is shared with the ACK, so an ACK sent during backoff destroys staged data. Stage it again
  before the CCA; the CCA action allows for that wait.
- The frame's `zb_mod_t` is made by the radio loop from `zb_txq_peek` and handed to the renderer; core 0
  never reads the TX queue as a consumer.
- `rx_channel_after`: retune after COMPLETE, unless `channel_epoch` shows that `set_channel` was called
  after the frame was submitted. It becomes the listening channel until the next `set_channel` or
  off-channel frame. Without the epoch, frames queued before a channel change would pull the radio
  back to the old channel for good, since zigbee-on-host always fills this field in.
- The result of the ACK (`ack_rssi_dbm`, `ack_lqi`, `timestamp_us`) comes from the ACK frame itself.

### 4.3 Energy scan

`energy_scan` waits only for the frame being transmitted, holds the rest of the TX queue, retunes
(about 4 ms), keeps the maximum of consecutive 128 us energies for the requested time, retunes back,
and reports. Ziggurat gives up 2 s after the end of the scan period. `spinel` handles lists: it scans the
channels of `MAC_SCAN_MASK` in ascending order, one op at a time.

### 4.4 Reset and start-up

| Event | Action |
|---|---|
| Boot, power on | `spinel_rcp_init`, `spinel_rcp_start(POWER_ON)` |
| Boot after crash, watchdog or brownout | `spinel_rcp_init`, `spinel_rcp_restore(saved)`, `spinel_rcp_start(reason)`. Needed because zigbee-on-host ignores an unexpected reset; Ziggurat reconfigures by itself |
| `RESET(STACK)` | clear everything, emit `80 06 00 70`; no reboot. The saved copy becomes the defaults too |
| Radio layer restarts by itself | it reports lost frames as FAILED, then calls `radio_reset`; `spinel` re-applies its configuration (source match stays disabled) and emits the reason |

Saving `spinel_rcp_config_t` in RTC memory, with magic number and checksum, is the application's
job.

### 4.5 Defaults (after init and after `RESET(STACK)`)

| Item | Value |
|---|---|
| PHY enabled, raw stream | off, off |
| Receive when idle | **on** (a host that never sets it must still receive) |
| Channel | 11 |
| PAN id, short address | 0xFFFF, 0xFFFE |
| EUI-64 | `info.hwaddr` |
| TX power, CCA threshold | `info.tx_power_default_dbm`, `info.cca_threshold_default_dbm` |
| Promiscuous | off |
| Source match | disabled, both tables empty |
| Scan | idle, mask empty, period 100 ms |

`ops->reset()` sets the radio side of this table. In the radio, `set_rx_on` starts as **false**;
`spinel` owns the policy and calls
`set_rx_on(phy_enabled && raw_stream && rx_on_when_idle)` whenever one of the three changes. The
radio therefore never acknowledges a frame that the host would not get to see.

## 5. Spinel behaviour

General reply rules and the `STREAM_RAW` layouts are in `spinel_rcp.h`. Hosts to satisfy:
zigbee-on-host (zoh; up to 14 overlapping transmits, never writes source match) and Ziggurat
(one transmit at a time, 2 s command timeout, uses source match, `ACKED_FP` and scans).

### 5.1 Property table

"echo" = `IS(property, value now in effect)`. Every access not listed gives `PROP_NOT_FOUND`.

| Id | Property | Access | Value | SET action, limits |
|---|---|---|---|---|
| 0x00 | LAST_STATUS | GET, emit | i | |
| 0x01 | PROTOCOL_VERSION | GET | i 4, i 3 | |
| 0x02 | NCP_VERSION | GET | text + NUL | |
| 0x03 | INTERFACE_TYPE | GET | i 3 | |
| 0x05 | CAPS | GET | i 24, 34, 64, 65, 513 | |
| 0x08 | HWADDR | GET | EUI-64, 8 octets big endian | |
| 0x20 | PHY_ENABLED | GET SET | b | `set_enabled`, then the `set_rx_on` rule. 0 also cancels a scan, without any further scan message; the echo comes first, then queued frames end with DROPPED. Echo |
| 0x21 | PHY_CHAN | GET SET | C | `set_channel`; 11..26, else INVALID_ARGUMENT. Echo. During a scan: INVALID_STATE |
| 0x24 | PHY_CCA_THRESHOLD | GET SET | c | `set_cca_threshold`; -128 turns the energy test off. Echo |
| 0x25 | PHY_TX_POWER | GET SET | c | `set_tx_power`; echo the level actually in use |
| 0x26 | PHY_RSSI | GET | c | `get_rssi`; answer -128 if the op fails |
| 0x27 | PHY_RX_SENSITIVITY | GET | c | |
| 0x30 | MAC_SCAN_STATE | GET SET, emit | C | see 5.2 |
| 0x31 | MAC_SCAN_MASK | GET SET | list of C, ascending in the echo | each 11..26, else INVALID_ARGUMENT. May be empty |
| 0x32 | MAC_SCAN_PERIOD | GET SET | S, ms | 0 is INVALID_ARGUMENT |
| 0x34 | MAC_15_4_LADDR | GET SET | EUI-64 big endian | `set_ext_addr`. Echo |
| 0x35 | MAC_15_4_SADDR | GET SET | S | `set_short_addr`. Echo |
| 0x36 | MAC_15_4_PANID | GET SET | S | `set_pan_id`. Echo |
| 0x37 | MAC_RAW_STREAM_ENABLED | GET SET | b | `set_rx_on` rule. Echo |
| 0x38 | MAC_PROMISCUOUS_MODE | GET SET | C | 0..2, else INVALID_ARGUMENT. Echo the value given |
| 0x39 | MAC_ENERGY_SCAN_RESULT | emit | C channel, c dBm | |
| 0x3B | MAC_RX_ON_WHEN_IDLE_MODE | GET SET | b | `set_rx_on` rule. Echo |
| 0x70 | STREAM_DEBUG | emit | text | |
| 0x71 | STREAM_RAW | SET, emit | see `spinel_rcp.h` | reply only on completion |
| 0xB0 | RCP_API_VERSION | GET | i 12 | |
| 0xB1 | RCP_MIN_HOST_API_VERSION | GET | i 4 | |
| 0x1303 | MAC_SRC_MATCH_ENABLED | GET SET | b | `src_match_enable`. Echo |
| 0x1304 | MAC_SRC_MATCH_SHORT | SET INSERT REMOVE | list of S | REPLACE, ADD, REMOVE of all entries. Reply LAST_STATUS OK |
| 0x1305 | MAC_SRC_MATCH_EXT | SET INSERT REMOVE | list of EUI-64 | likewise |
| 0x3CF0 | VENDOR_STATS | GET | C 15, C 8, then 23 L | ours; for `host/tools` |

- A `bool` accepts any non-zero octet as true and echoes 1.
- Address lists: a trailing partial entry is a PARSE_ERROR and changes nothing. INSERT or REMOVE
  with no entry is a PARSE_ERROR; SET with none empties the table.
- OpenThread answers INSERT/REMOVE with commands 7/8. We emit only command 6; OpenThread's host code
  accepts `LAST_STATUS OK` there as well (read in `radio_spinel.cpp`, not run).

### 5.2 Energy scan

- SET 2 (energy): needs PHY enabled and no scan running, else INVALID_STATE; empty mask:
  INVALID_ARGUMENT. Start the first channel; if the op fails, reply with its error. Else echo 2.
- Then, per channel, unsolicited `MAC_ENERGY_SCAN_RESULT`; after the last one, unsolicited
  `MAC_SCAN_STATE = 0`. If a later channel cannot be started, skip to that final message.
- SET 0 (idle): always echoes 0. A running scan ends after its current channel, whose result is
  still emitted, followed by the unsolicited idle message.
- Any other state: INVALID_ARGUMENT.
- `energy_scan_done` for the last channel sends the result and the idle message back to back, and the
  scan counts as finished before either is written: Ziggurat sets `PHY_CHAN` right after the result.
- `radio_reset` during a scan forgets the scan; only the reset reason is announced.

### 5.3 Error mapping

| `rcp_err_t` | Status | | `rcp_tx_status_t` | Status |
|---|---|---|---|---|
| INVALID_ARG | 3 INVALID_ARGUMENT | | OK | 0 OK |
| INVALID_STATE | 4 INVALID_STATE | | NO_ACK | 17 NO_ACK |
| NO_MEM | 11 NOMEM | | CCA_FAILURE | 18 CCA_FAILURE |
| BUSY | 12 BUSY | | ABORTED | 14 DROPPED |
| NOT_FOUND | 20 ITEM_NOT_FOUND | | FAILED | 1 FAILURE |
| UNSUPPORTED | 2 UNIMPLEMENTED | | | |
| TIMEOUT, FAILED | 1 FAILURE | | | |

### 5.4 Test vectors

Computed with a separate Python script from the rules above, not captured from a device. All of them
were also encoded and decoded by zigbee-on-host's own `hdlc.ts` and `spinel.ts` (0.3.4) with equal
results. The same bytes are in `tests/host/spinel/vectors.h`.

| Case | Wire bytes |
|---|---|
| RESET(STACK), TID 1 | `7E 81 01 02 36 AA 7E` |
| its only answer | `7E 80 06 00 70 EE 74 7E` |
| GET PROTOCOL_VERSION, TID 2 | `7E 82 02 01 A1 5D 7E` |
| answer | `7E 82 06 01 04 03 17 17 7E` |
| SET PHY_CHAN 17, TID 3 (0x11 is escaped) | `7E 83 03 21 7D 31 FA 20 7E` |
| echo | `7E 83 06 21 7D 31 47 19 7E` |
| GET unknown 0x0D, TID 4 | `7E 84 02 0D 14 41 7E` |
| PROP_NOT_FOUND | `7E 84 06 00 0D 60 AE 7E` |
| GET RCP_API_VERSION, TID 5 | `7E 85 02 B0 01 B8 21 7E` |
| answer | `7E 85 06 B0 01 0C 1A 71 7E` |
| SET SRC_MATCH_SHORT {1234, 5678}, TID 7 | `7E 87 03 84 26 34 12 78 56 72 35 7E` |
| LAST_STATUS OK | `7E 87 06 00 00 48 50 7E` |
| TX result NO_ACK, TID 9, header updated | `7E 89 06 00 7D 31 00 01 06 22 7E` |
| ACK PSDU, sequence 0x5A, pending 0 / 1 | `02 00 5A 67 48` / `12 00 5A F2 CD` |

Received Data Request from 0x1234 to 0x0000, PAN 0x1062, sequence 0x5A, RSSI -60, ACKed with
pending = 1, channel 15, LQI 255, at 1 000 000 us (payload before HDLC):

```
80 06 71 | 0C 00 | 63 88 5A 62 10 00 00 34 12 04 A4 FE | C4 80 10 00
| 0A 00  0F FF 40 42 0F 00 00 00 00 00 | 01 00 00 | 05 00 00 00 00 00 00
```

## 6. rcp_sim

A host program, `tests/host/rcp_sim/` (own `CMakeLists.txt`; picked up automatically). It is the RCP with a simulated
air in place of the radio hardware, for real zigbee-on-host and Ziggurat to connect to.

```
TCP client or PTY <-> spinel_rcp <-> sim_radio (rcp_radio_ops_t) <-> zb_mac_rx/tx, srcmatch
                                          |                              zb_mod, zb_demod, zb_energy
                                          +-- air model <-> scripted peers
```

**Rules**

- `sim_radio` follows sections 3 and 4 like the hardware, on one thread. All receive data really
  passes through `zb_mod_render`, the air model and `zb_demod_feed`. Shortcuts around the waveform are
  allowed only with `--ideal-phy`, for speed.
- libm, POSIX and heap are allowed here. The components stay unchanged.
- Bind TCP to 127.0.0.1 only.

**Time.** Event-driven simulated clock in us. Default: simulated time follows the wall clock, in steps
of at most 1 ms, and skips silent air without generating samples. `--fast`: no waiting (tests).
If waveform work cannot keep up, simulated time falls behind and a warning gives the lag.

**Air.** Each transmission has a start time, channel, power and TX words. For receive sample `m` of a
frame starting at time 0, interpolate at TX position 2.5 m: the mean of the samples at floor and
ceil. Then per transmitter: scale from dBm (inverse of `ZB_ENERGY_CAL_DEFAULT` at a fixed gain
index), rotate by the carrier offset, optionally negate Q; add all overlapping transmitters; add
Gaussian noise; round and clip to 10 bits; `zb_port_rx_word`. The RCP is deaf while it transmits.
Peers hear the RCP through the same path.

**Command line**

| Option | Default | Meaning |
|---|---|---|
| `--tcp PORT` | off | listen; one client at a time, a new client replaces the old one |
| `--pty PATH` | off | create a PTY in raw mode and a symlink PATH to it |
| `--script FILE` | none | peers and events, below |
| `--seed N` | 1 | all randomness; same seed, script and `--fast` give the same trace |
| `--noise DBM` | -95 | noise power in the 16 MHz sample bandwidth |
| `--cfo HZ`, `--invert` | 0, off | carrier offset and spectrum inversion of all peers |
| `--seam-garbage N` | 0 | overwrite the first N samples of every 1024-sample block |
| `--ack-delay US` | 192 | when our ACK starts after frame end |
| `--fast`, `--ideal-phy` | off | see above |
| `--log FILE` | stderr | one line per frame and Spinel command, with simulated time |

At least one of `--tcp` and `--pty` is required, unless `--fast` is used with a script that
injects host bytes. On connect the RCP behaves like a running device: no reset announcement until
the host sends RESET.

**Script.** One statement per line, `#` starts a comment, hexadecimal without separators.

```
peer  lamp  short=1234 ext=00124B0001020304 rssi=-55 channel=15 [ack=on] [ack_delay=192] [cfo=0]
at    100ms lamp send 6188016210000034120102 [retries=3]   # PSDU without FCS; waits for our ACK
at    1s    lamp poll [every=500ms] [src=short|ext] pan=1062   # MAC Data Request
at    2s    lamp ack off                # stop acknowledging (host should see NO_ACK)
at    3s    noise -50 200ms channel=15  # makes CCA busy
at    4s    host 81 01 02               # inject a Spinel payload as if from the host
at    5s    expect ack from=rcp to=lamp fp=1 within=1ms      # else exit code 1
at    5s    expect tx  match=6188 within=100ms               # PSDU prefix sent by the RCP
at    5s    expect host match=800671 within=100ms            # Spinel payload prefix to the host
at    9s    quit
```

Peers acknowledge unicasts to their short or extended address, and after an ACK with pending = 1 a
polling peer listens for 20 ms and logs whether data arrived.

**Done when**

1. Scripted tests run in ctest: poll with pending 0 and 1; NO_ACK after 1 + retries attempts; CCA
   failure; 14 overlapping transmits answered in order; energy scan; RESET in mid-transmit.
2. zigbee-on-host's `OTRCPDriver` (`tcp://127.0.0.1:PORT`) completes `start()`, `formNetwork()` and the
   sniffer, and gets answers to transmits.
3. Ziggurat's start-up sequence (`apply_config`, `hw_eui64`, energy scan) succeeds: with the real
   server if Rust is available, otherwise as a byte-level replay. Report which one was done.

## 7. Work packages

Common definition of done: the build is clean with `-Werror`, ctest
passes under ASan+UBSan, zb_mac tests also pass with `-DZB_SANITIZE=thread`, and
`tests/host/target_check` builds for the ESP32-S3. New tests go to `tests/host/<component>/test_*.c`.

**Changing a public header.** Private struct areas and `ZB_DEMOD_PRIV_WORDS` may be changed freely.
Anything else that callers can see needs a report to the coordinator first, because others build on
it at the same time. Do not edit another component, `tests/host/CMakeLists.txt` or `zbtest.h`.

### 7.1 zb_phy

| Acceptance test | Pass criterion |
|---|---|
| LUT and direct rendering | word-for-word equal for all symbols, both `invert_q` |
| Waveform against the definition in `zb_mod.h`, from an independent floating-point model in the test | equal within 1 LSB |
| Rendering in random pieces; `zb_mod_patch` from ACK (seq a, fp 0) to (seq b, fp 1) | equal to one full render |
| Bank plan for every length 5..127, seam 0 and 14 | covers the frame exactly minus the seams; 1 bank for 5, 12 for 127; every count in 256..16380 |
| Loopback, noiseless: lengths 5, 12, 127; offsets 0, +-100, +-200 kHz; both orientations; 16 start phases | all decoded; event order as documented; `END.sample` within 8 of the truth |
| Block sizes 1, 7, 64, 1000, 1024 and random, and 1024 split at a random point | same events |
| Latency: feed one sample at a time; and feed up to `zb_demod_frame_end` + `ZB_DEMOD_LOOKAHEAD` in one call | every event arrives with at most `ZB_DEMOD_LOOKAHEAD` samples after its `sample`; the END is delivered in that call |
| Early stop at END, then feeding the rest | second frame directly after the first is still found |
| Seams: 16 garbage samples per 1024; 4 lost per 1024; announced gaps up to 16; gap of 100 | first three decode at 127 octets, the last gives ABORT(GAP) and the next frame is found |
| DC offset of 60 LSB at amplitude 150; clipping at 3x overdrive | decoded |
| Noise, amplitude 150, SNR per sample in 16 MHz: +3 dB, 20-octet frames | at least 99 % of 1000 frames; also print the curve from -6 to +6 dB |
| One second of noise only | no good frame, at most 5 SFD events |
| Bad FCS, PHR 0, 4, 128, 255 | END with `fcs_ok` false; ABORT(BAD_PHR) |
| Energy: tones from 2 to 511 LSB, with DC, strides 1 and 8 | within 0.3 dB; `zb_db_q8` within 0.05 dB for all powers of two and 1000 random values |

Give the operation count or a host benchmark of `zb_demod_feed` and `zb_mod_render` as an estimate
and label it so; the real cycle count is measured on the board later.

Starting point: `live.h` and `phy.h` of the reference (MIT; keep the attribution). Known weaknesses to
avoid: it uses every second sample only, decides chips hard, and cannot follow a time slip.

### 7.2 zb_mac

| Acceptance test | Pass criterion |
|---|---|
| Parser: every addressing mode pair, with and without PAN compression, version 0/1/2, truncated at every length | fields right, no read past `len`, malformed gives reject |
| Decision timing | each decision settles at exactly the octet given in `zb_mac_rx.h` |
| Filter table | one test per numbered rule, including beacon, foreign PAN, PAN 0xFFFF, short 0xFFFE, no destination, promiscuous |
| Header layout | version 2 table row by row; secured version 1 Data Request, all four key identifier modes; PSDU one octet too short for its address modes rejected at octet 1 |
| ACK rules | one test per condition; broadcast, no destination, version 2, bad FCS and promiscuous never ACK |
| Pending bit guess | with the table enabled and the source absent, `fp` turns false at the last source octet of a command |
| Pending bit | disabled: 1 for Data Requests and 0 for everything else; enabled: table result for short and extended sources; no source |
| ACK builder | vectors in 5.4 |
| Source match | replace, add, remove, duplicate, overflow at 65 (unchanged), empty list |
| Source match under load: writer swaps between two tables that both contain X while a reader looks up X | never false, also under TSan |
| TX queue | 14 fit, the 15th gives NO_MEM, order kept, FCS recomputed, a popped slot is reusable, invalid arguments |
| State machine | a test per transition line in `zb_mac_tx.h`; full traces compared for: clean send, zoh settings (1 backoff, 4 retries) on a busy channel, no ACK, wrong ACK sequence, late ACK with carrier, retry gap (after a missing ACK only, abort inside it), timed frame (with and without CSMA, already past, 1 s ahead, more than 1 s ahead), abort in each state |
| Time wrap | all traces repeated with a start time just below 2^32 |
| Random fuzz of events and header octets | no sanitizer report; attempts never exceed `max_retries + 1` |

### 7.3 spinel (then rcp_sim)

| Acceptance test | Pass criterion |
|---|---|
| HDLC | vectors in 5.4; all 256 octet values round-trip; 0x11/0x13 inserted at every position, including after 0x7D, change nothing; shared and repeated flags; short, aborted, oversized and corrupted frames are counted and the next frame is decoded |
| Codec | packed uint at 127, 128, 16383, 16384, 2097151; 0xB0 and 0x1303; every reader truncated at every length |
| Property table | one test per row of 5.1 against a fake radio that records its calls: GET, SET, bad value, truncated value, access not allowed |
| STREAM_RAW set | zoh form (all fields but power), Ziggurat form (stops after "security processed"), channel only, every truncation in between; no reply before `tx_done`; TID echoed; results for all statuses; 14 outstanding in order, the 15th NOMEM even if the radio would take it |
| STREAM_RAW emit | exact bytes of 5.4; nothing unless both enables are on |
| RESET | the exact five-byte rule: only `80 06 00 70`; transmits pending before it are never answered; source match disabled again |
| `set_rx_on` rule | all eight combinations |
| Scan | one and several channels, busy, cancel, disabled PHY |
| Start-up traces | replay the message lists of report 04 section 2.2 (zoh) and section 4 (Ziggurat) |
| Transport refusing data | received frames dropped and counted, nothing blocks |
| Random byte fuzz into `spinel_rcp_rx` | no sanitizer report |

## 8. Budgets

Sizes from the Xtensa compiler with the current headers (static internal RAM):

| Object | Bytes |
|---|---|
| `zb_mod_lut_t` | 40960 |
| `zb_demod_t` | 6304 |
| `zb_txq_t` | 2316 |
| receive ring, 16 x 144 | 2304 |
| `spinel_rcp_t` | 2032 |
| `zb_srcmatch_t` | 1960 |

Together about 55 KiB of the 160 KiB available for static data plus IRAM.

Time per 64 us block on core 1 (15360 cycles, targets): demodulation without callbacks at most 11000,
energy 1500, the rest (2860) for the MAC callbacks, bank switching and bookkeeping. Rendering is not
in this budget, see 4.1.1. Rendering while transmitting: 61440 of the 92160 cycles of a bank.

## 9. Decisions made here that were open

| Decision | Reason |
|---|---|
| A CCA failure also consumes a frame retry | OpenThread does so (`sub_mac.cpp`), and zoh allows only 1 backoff |
| ACK to our own unicast address even with destination PAN 0xFFFF | standard filtering; touchlink needs it |
| Promiscuous mode never ACKs | sniffer must be passive; Ziggurat uses it only while scanning |
| Host retries clamped to 7, backoffs to 5 | the standard's ranges; keeps a transmit under 0.5 s, also with the longest retry gap |
| Commands with TID 0 are not answered | a TID 0 frame means "unsolicited" to both hosts |
| Timed transmit supported (`tx delay`) | Ziggurat uses it for Green Power |
| Random backoff even with 0 allowed backoffs | the standard; OpenThread skips it. Neither host sends 0 together with CSMA by default |
| A timed frame that is late is sent at once; one more than 1 s ahead is DROPPED | the first as OpenThread's sub-MAC; the second protects the FIFO, which 32-bit time could block for 35 minutes |
| Missing retries field defaults to 3 | the standard's macMaxFrameRetries; OpenThread uses 15. Both hosts send the field |
| Late ACK window of 100 us | report 05, section 4.3: a late ACK probably works, a missing one cannot |
| Source match not restored after a crash | disabled means pending = 1, the safe direction |
