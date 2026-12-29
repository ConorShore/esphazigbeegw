# RCP firmware as built

`firmware/rcp` with `firmware/components/{board,sdr_radio}`. **It runs on the board** (2026-12-26): reception, transmit
status, energy scan, resets and the start of Zigbee2MQTT are verified, see `docs/measurements/M4b-rcp-on-air.md`. Real
devices accept our ACKs and decode our frames (`docs/measurements/M6-zha-first-pairing.md`). Contract: `docs/INTERFACES.md`. What the board
has not confirmed is marked `UNVERIFIED-HW:` in the source.

## Structure

```
 core 0                                                        core 1 (interrupts masked)
 UART0 ISR <-> byte rings <-> main task (prio 1)               "radio" task (prio 23), sdr_rt.c, IRAM
                              spinel_rcp <-> sdr_ops.c  --mailbox, TX queue-->  capture, demodulator, MAC,
                                                        <--RX ring, results---  ACK, CSMA, transmit, scan
 "render" task (prio 23), sdr_render.c, IRAM  <--waveform jobs--  |
                        `-- writes DAC bank 0 --------------------'
```

| File | Content |
|---|---|
| `rcp/main/main.c` | main loop, reset reason, saved configuration, core 1 watchdog, periodic counters |
| `board/src/board_uart.c` | UART0, own IRAM interrupt handler, 4 KiB ring each way, all-or-nothing writes |
| `board/src/board_log.c` | `ESP_LOGx` and ROM/PHY printf into a 2 KiB ring, sent as `STREAM_DEBUG` |
| `sdr_radio/src/sdr_rt.c` | everything on core 1 |
| `sdr_radio/src/sdr_render.c` | keeps bank 0 filled with the ACK or the first bank of a frame, symbol by symbol |
| `sdr_radio/src/sdr_ops.c` | `rcp_radio_ops_t` |
| `sdr_radio/linker.lf` | IRAM placement, including the driver's receive/transmit turnaround |
| `sdr_radio/host_test/` | the three files above against a fake dump engine, DAC, air and scheduler |

Decisions that go beyond `INTERFACES.md`:

- **Block boundaries.** Bring-up copied the samples written before a bank switch into the next block. Here
  nothing is copied: sentinels show where the switch took effect and the block is fed up to there. Without a
  sentinel (first block after a start, block after a cut at a frame end) up to 5 samples are left out and
  announced to the demodulator as a gap. A block that starts late is simply longer.
- **Physical banks.** Bank `k` of a frame plays from physical bank `k % 3` (0, 1, 2, ...), because only bank 0 can
  be staged while receiving. The reference plays 2, 1, 0.
- **Block length.** 1024 samples, 256 from the PHR of a frame on (`FRAME_BLOCK`), and the last block ends at the frame
  end + 32. The end of a frame is then known 28 us after it on average instead of up to 110 us.
- **Energy** costs time that the ACK needs: none inside a frame, every 16th block when idle (so the RSSI property is up to 1 ms
  old), every block while transmitting or scanning. The RSSI of a frame is computed after its ACK.
- **Capture window.** Restarted once per second between frames (`SDR_RADIO_RX_WINDOW_MS`), and when samples
  show a gain index other than the forced one. Bring-up restarted every 100 ms.
- **Driver lock.** The radio task holds the driver's recursive lock for good, so the turnaround never enters the
  scheduler. All other use of `esp_sdr` must come from that task.
- **Transmit power** is capped at ladder step 7 (`SDR_RADIO_TX_STEP_MAX`), the step used in M1, shown to the host
  as -8 dBm. A host that asks for more gets -8. The dBm scale is a guess.
- **RSSI** = 10 log10(LSB^2) - 113 dB at gain 64. An estimate from the noise level, not a calibration. The CCA
  threshold (-75 dBm by default) depends on it.
- **Watchdogs.** Core 1 cannot feed one. The main task restarts the chip if core 1 shows no heartbeat for 2 s and
  reports reason 120 (watchdog).
- **Dead capture engine.** The heartbeat only advances when samples arrive or the radio is idle, so an engine that stays dead ends in
  a watchdog restart after 2 s.
- **Retuning.** `-ERANGE`, or a retune over 5 ms (PLL calibration timed out, which the driver reports as success), is repeated up to 3
  times. `-ERANGE` three times fails the op: nothing is transmitted on a frequency we are not sure of. `tune a/b c us` in the diagnosis:
  errors, slow retunes, longest.
- **`radio_reset` is never called.** Capture faults are repaired in place and counted.

### Start-up and reset

The ROM prints a few hundred characters at 115200 baud after every reset. An application cannot prevent that (an
eFuse can; do not burn it). The bootloader and the application print nothing. At 921600 the host sees the ROM text
as garbage; the RCP then sends `11 7E`, which ends it, and every HDLC decoder drops it by its FCS.

| Reset | Announced | Configuration |
|---|---|---|
| Power on, reset pin | 112, 113 | defaults |
| Panic, watchdog, brownout, core 1 stuck | 116, 120, 115, 120 | restored from RTC memory; defaults after 3 restarts in a row, none of which ran for 60 s |
| `RESET(PLATFORM)` | 114 | defaults |
| `RESET(STACK)` | 112, no reboot | defaults; the saved copy is overwritten with them |

### Flash writes

`sdr_radio_pause()` / `sdr_radio_resume()` from the main task. Nothing uses them yet. Never write flash without them:
core 1 would not answer and still runs a little code from flash (retuning).

### Updates

The firmware takes no part in its own update. `host/gateway_firmware` resets the chip into the ROM's serial loader and writes the
application slot that is not in use, then one `otadata` sector to select it. It relies on these properties of the firmware:

| Property | Where | If it changes |
|---|---|---|
| Partition table: two slots at `0x10000` and `0x310000`, `otadata` at `0xd000` | `partitions.csv` | the app refuses the board; it needs one flash by cable |
| `NCP_VERSION` is `ESPHAZIGBEEGW/<version>; ESP32S3; <build date>`, taken from the application descriptor | `main.c` | the app takes good firmware for faulty and switches back |
| Project name `rcp`, and the text `ESPHAZIGBEEGW/` in the image | `CMakeLists.txt`, `main.c` | the app refuses the file |
| `NCP_VERSION`, `HWADDR` and the energy scan answer after a reset | `spinel` | as for the version text |

The version is `PROJECT_VER`, at most 16 characters. Without `-DPROJECT_VER=...` a build calls itself `0.3.0-dev`, which sorts above the
release 0.2.0 and below a release 0.3.0. Images built before this default existed say `0.1.0`. Boot loader rollback is off.

## Size

`idf.py size`, 2026-12-26:

| | Bytes |
|---|---|
| DIRAM used | 156,186 (`.bss` 72,848) |
| `_bss_end` | `0x3FCAE2F0`, so **7,440 bytes free** below the radio banks at `0x3FCB0000` |
| 16 KiB IRAM block | full, as in bring-up; further IRAM code goes to DIRAM |
| Application image | 249,360 bytes of 3 MiB per slot |

Free heap at run time: 77,392 bytes, largest block 31,744.

Keep an eye on `_bss_end` when `zb_phy` or `sdr_radio` grows; the link fails at `0x3FCB0000`. To save memory: UART rings
(8 KiB), log ring (2 KiB), and `-O2` instead of `-O3` for `zb_demod.c` (about 6 KiB according to its CMake file).

Static check of the linked image: from the radio task, renderer and UART handler no code in flash is reachable
except initialisation, retuning, idle waiting and assertion failures.

## Host test

`firmware/components/sdr_radio/host_test/run.sh` (a few seconds; clang, no ESP-IDF). Passed. It covers reception and ACK in all
addressing cases, both frame-pending policies, frames of 5 to 40, 69, 98 and 127 octets decoded from the
DAC banks, retries, polls arriving while frames are staged, busy channel, scan, cancel, channel change, pause, reset,
late and suppressed ACK, and a wrap of the cycle counter. Every sample fed to the demodulator is compared with the ideal stream.

The simulated hardware behaves as we believe the real one does. It proves the arithmetic, not the timing.
`DEMOD=n` sets the demodulator cost in cycles per sample, `WAKE=n` the wake-up time of the other core in us:

| Demodulator, cycles per sample (per block) | Result with an 80 us front-end switch |
|---|---|
| 11 to 13 (11300 to 13300) | all ACKs on time, slack mostly 50 to 80 us (measured before the short blocks; over 90 us at the default cost with them) |
| 14 (14300) and more | some ACKs late |

## State of the hardware checks

| Point | State |
|---|---|
| ACK slack (`send_ack`) | Verified with synthetic input: 65 us or more in 1,998 cases |
| **ACK instant on air** | Accepted by real devices; shifts of -30 to +100 us made no detectable difference to one plug (`M8-missed-acks.md`). **The absolute instant is open**: pipeline delays are assumed to be zero (`SDR_RADIO_ACK_TRIM_CYCLES`) |
| **Our frames decoded by others** | Yes, by two real devices at about 0.5 m (`M6-zha-first-pairing.md`, `M7-soak.md`). Range and signal quality are open |
| `esp_sdr_dac_begin()` with interrupts masked | Works, at most 62 us |
| Task notification from core 1 with interrupts masked | Works |
| Demodulator cost with energy and MAC work | 12,050 cycles per block listening, 12,350 with 50 frames per second |
| Off-grid bank switches, 1 s windows | Work; 2 marker disagreements in 3.9 million blocks, no stalls |
| Bank 0 written by core 0 while banks 1 and 2 capture | Works: no unstaged ACK, reception undisturbed |
| Refill one bank ahead | On time, 46,030 of 92,160 cycles |
| UART handler at 921600 and 460800 | Clean |
| Gain index equals the forced one | Yes, `gain` stayed 0 |
| RTC memory and restart after panic, interrupt watchdog, core 1 watch | Work. Brownout open |
| RSSI, CCA threshold, energy scan scale; transmit power scale | **Open**, uncalibrated. A device next to the board reads about -70 dBm, clear of the estimated clipping point (-59); a plug at 0.5 m reads -77 dBm, below the CCA threshold (`M8-missed-acks.md`) |

## Bring-up checklist

```sh
. scripts/env.sh
(cd firmware/rcp && idf.py build)
scripts/flash.sh firmware/rcp          # not idf.py flash, see M1 problem 1
P="python host/tools/spinel_probe.py $ESPPORT"
```

Counters arrive every 30 s as `RCP:` lines on stderr (`RCP_DIAG_PERIOD_S`; lower it for bring-up).
On this Mac use `host/tools/serial_bridge.py` for anything that sends more than about 320 bytes at once.

1. `$P info`. No answer on macOS: is something setting pyserial's `timeout` between reads? That disturbs the baud rate.
2. `$P soak -t 30`. No losses with the default window of 8; more in flight is damaged by this Mac, not by the board.
3. `$P sniff -c 13 -t 120` (receive only). `blk` rises by about 15,600 per second, `late` by about 80; `stall`, `gain` 0; `all` in the
   `cyc/1024` line near 12,050.
4. `$P scan`, then the transmit tests in `docs/measurements/logs/m4b/scripts/tx.py` on a quiet channel, never 13.
5. ACK timing: build with `SDR_RADIO_ACK_SELFTEST` (it transmits ACKs) and run `ack.py`. In `ack slack`, bins 0 to 2 must stay 0 and
   most counts are in bins 9 to 11. Repeat this after every change to `sdr_rt.c` or `zb_demod.c`.
6. A real device joins. Done through ZHA (`M6-zha-first-pairing.md`), not yet through Zigbee2MQTT. What to look for is in `M4b-rcp-on-air.md`, "Auto-ACK".
7. Data Requests with source match off (pending = 1) and on (pending = 0 for an unknown source).

If ACKs get late: check first that nothing new runs per block in `rx_block`, then `ZB_DEMOD_SEARCH_PHASES=1`.

## Not done

- LCD, use of the pause handshake (the firmware itself never writes flash), update over the Spinel link (see "Updates" for how it is done instead).
- UHCI DMA for the UART; the interrupt handler should do.
- `sdr_os` is linked unchanged and the binary is **AGPL-3.0-or-later**, which is also the project's licence (`LICENSE`).
- `esp_timer: Task is already initialized` appears as an error at every start: `esp_sdr` calls `esp_timer_init()` a second time and
  accepts that answer. Harmless.
- PLL tracking is off as in bring-up; drift with temperature is untested.
