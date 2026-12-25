# Research 02: daniloc/esp32s3-zigbee-sdr

Date: 2026-12-25. Subject: commit `c87432a` (the repo's only commit, pushed 2026-12-21).

**Path conventions**

- `Z:` = the root of `https://github.com/daniloc/esp32s3-zigbee-sdr` at commit `c87432a`
- `E:` = the root of `https://github.com/ESPARGOS/esp-sdr` at commit `3ab3b65`
- `N:` = `https://github.com/jonathanmuller/NoModem/blob/894ad5ba5fbcc533729b2a003d1a88e1adf56fc5/`. This is the revision pinned by `Z:setup.sh:6`. It is not vendored in the repo, so I read it over the network.

**Evidence labels**

- **[V]** verified by reading code or a page, or by running a check.
- **[A]** claimed by the author, not independently verified.
- **[I]** my inference or calculation.

**What was and was not run.** Nothing was flashed or built for the ESP32. The three host tests were compiled with `c++ -std=c++17 -O2 -Wall -Wextra -fsyntax-only` on this Mac and passed with no warnings. They were **not executed**, because that would write binaries and this task allowed only the report file to be written.

---

## 1. Bottom line

1. **It is a real bidirectional 802.15.4 PHY on the S3.** TX does not use BLE or Wi-Fi packets. The firmware plays arbitrary 10-bit I/Q samples from SRAM into the Wi-Fi DAC at 40 MS/s, using an undocumented DMA/trigger register at `0x60033d64`.
2. **The low-level radio driver is not in this repo and is not MIT.** It comes from NoModem: `esp_sdr` is GPL-3.0-or-later and `sdr_os` is AGPL-3.0-or-later. The assumption "MIT licence, so reuse is fine" holds only for the files in this repo.
3. **It sends real MAC ACKs in software, scheduled at frame end + 192 us.** The code measures its margin, but the author published no margin values and never checked RF timing with a scope.
4. **Reliability is poor.** Published poll-to-ACK success is 28%, 77% and 74%. There is no sensitivity, range, PER or latency data.
5. **There is no CCA/CSMA, energy detect, RSSI or runtime channel selection, and reception is windowed, not continuous.** These are the main gaps for a coordinator radio.
6. **The Zigbee layers above MAC are end-device-only and mostly hard-coded.** They have little value for a gateway. The PHY and ACK engine are the valuable parts.

---

## 2. Architecture

### 2.1 Hardware access and origin of the driver

The dependency chain is:

ESPARGOS esp-sdr (RX only on S3) -> esp-sdr-zephyr -> NoModem `components/esp_sdr` (adds TX) -> this repo

Credits are at `Z:README.md:79`.

The local ESPARGOS S3 receiver has no TX playback. It turns TX off (`E:main/targets/esp32s3/receiver.c:131`). NoModem's README says it added the ability to "play computed I/Q samples out of the transmitter". **[V]**

| Register / resource | Function | Source |
|---|---|---|
| `0x60033d5c` | RX dump control: b31 run, b19 trigger, b18 done, b17+b14 circular, b16 = 16 MS/s, b15 = 40 MS/s | `N:components/esp_sdr/src/esp_sdr_priv.h` 17-24, 65; `Z:src/live.h:9,216` |
| `0x60033d60` | RX write index (& 16383) | `N:.../esp_sdr_rx_span.c:13`; `Z:src/live.h:9,220` |
| `0x60033d64` | **DAC playback control/trigger** (same bits, 40 MS/s default, b15 = 80 MS/s) | `esp_sdr_priv.h:30-34`; `Z:src/live.h:9` |
| `0x60033d90` = `0xc2040` | Selects RX I/Q as the dump source | `esp_sdr_priv.h:25-27`; `Z:src/live.h:214` |
| `SENSITIVE_INTERNAL_SRAM_USAGE_3_REG`, MAC_DUMP_USAGE field | One-hot choice of the 64 KiB bank given to the engine | `esp_sdr_priv.h:36-42`; `Z:src/live.h:10-12` |
| `0x3fcb0000-0x3fcdffff` | Three 64 KiB sample banks | `Z:src/live.h:14`; `esp_sdr_priv.h:103-110` |

The front end is brought up **without the Wi-Fi driver**: `esp_wifi_bt_power_domain_on()`, `wifi_module_enable()`, `esp_phy_enable(PHY_MODEM_WIFI)` (`N:.../esp_sdr.c:204-216`).

RX/TX switching uses ROM `pbus` calls plus `force_rx_gain`, `force_tx_gain` and `force_txon_mode` from Espressif's `librftest.a` (`esp_sdr_priv.h:78-97`).

### 2.2 Sample formats

- RX word: Q in bits 9:0, I in bits 19:10, signed (`N:.../esp_sdr_rx.h:27-30, 85-97`).
- TX word: the opposite, I in bits 9:0, Q in bits 19:10 (`N:.../esp_sdr_tx.h:28-32`).
- RX is 16 MS/s = 8 samples per 0.5 us chip.
- TX is 40 MS/s = 20 samples per chip period, 640 samples per 16 us symbol.

### 2.3 Receive

There are **two independent demodulators**.

| | `phy::Decoder` (`Z:src/phy.h`) | `live::Stream` (`Z:src/live.h:82-206`) |
|---|---|---|
| Use | Offline, on a finished snapshot | Streaming, inside a 64 us deadline |
| Used for | Beacon discovery, ACK check after `client::send`, idle scan | Polls, association, all downlink data |
| Input | All samples, pairwise averaged to 8 MS/s | **Every other sample** (`j += 2`, line 184), no filter before decimation |
| Timing hypotheses | 4 per chip | 2 per chip, half a chip apart |
| Sync threshold | <=4 of 31 transitions wrong, then <=7 | <=4 of 31, then <=8 for preamble and <=7 for the SFD |
| Minimum preamble symbols | 3 | 2 |
| Host-tested | Yes | **No** |

**Demodulation method (both).** O-QPSK with half-sine shaping is equivalent to MSK. The code never recovers carrier phase. It takes the sign of the cross product of two successive one-chip integrals, which gives the direction of phase rotation:

```cpp
// phy.h:56
bits[p][count[p]++] = (lastI[p] * qsum - lastQ[p] * isum) > 0;
// live.h:192
reg[0] = reg[0] * 2 + (oldI * q > oldQ * i);
```

The 32-chip sequences are converted to 31 transition bits (`phy.h:7-15`):

```cpp
return (chips(s) ^ (chips(s) >> 1) ^ 0x55555555U) & 0x7fffffff;
```

Despreading picks the symbol with the smallest Hamming distance over 16 codes (`phy.h:61-75`, `live.h:119-126`). This is a hard-decision, non-coherent detector.

- I computed the pairwise distances: the minimum is 13 of 31. Symbols `s` and `s^8` are exact complements in this domain. **[V, computed]**
- Spectrum inversion therefore looks like an XOR of all bits. It is resolved from the preamble as `polarity` (`phy.h:128-131`, `live.h:105`). Everything rests on that one decision.

**Frame sync.** The decoder looks for repeated symbol 0, then symbols 7 and 10 (SFD byte `0xA7`), then the length (`phy.h:86-101`, `live.h:113-146`).

- The live path pre-filters with a 4096-entry table on the last 12 transitions (`live.h:73-76, 201`).
- The CRC is the standard reflected 0x8408 with init 0 (`phy.h:16-24`). The live path computes it byte by byte while receiving.

**Continuous buffering (`listen`, `live.h:210-256`).**

- The engine runs in 16384-word circular mode. Every 1024 samples (64 us) the CPU switches the engine between banks 1 and 2, then decodes the block just filled.
- The write index continues across the switch. A few samples at each seam go to the wrong bank. The author relies on DSSS to absorb this (`live.h:208-209`).
- If the CPU is more than 512 samples late, the window is aborted and `misses` increments (`live.h:235-238`).
- Budget: 15,360 cycles per block at 240 MHz. The peak cost is measured and printed (`live.h:240-242, 307`) but **no value is published**.

**`listen()` is not an endless receiver. [V]**

- It runs for a fixed number of blocks: 8768 us after a poll (`main.cpp:132`) or 11520 us when idle (`main.cpp:300`).
- It returns on the first valid non-ACK frame, whoever it is addressed to (`live.h:163-168, 243-248`).
- It does not extend when a frame is in progress at the end of the window.
- Between windows there is `delay(1)`, state reset, logging and dispatch, all deaf time.

**Estimated window loss. [I]** With window W = 11.5 ms, gap g of about 1 ms and frame airtime T, an unsolicited frame is lost with probability of about (T+g)/(W+g). For a 1.5 ms frame that is about **20%** before any RF loss. Tolerable for a polling end device, bad for a coordinator. True continuous RX looks achievable because the bank alternation has no built-in end.

### 2.4 Transmit

**Waveform.** A 40-point half-sine pulse with amplitude 230 of a 511 full scale (`Z:src/radio.h:30-35`):

```cpp
pulse[k] = lround(230 * sin(M_PI * k / 40));
```

Even chips go to I, odd chips to Q, delayed by 20 samples (0.5 us), as O-QPSK requires (`radio.h:61-66`). Each of the 16 symbols is pre-rendered as 640 words in `lut[16][640]` (`live.h:64-72`). The Q half-pulse that spills into the next symbol is ORed in (`live.h:36-38`, `uplink.h:20-21`).

**Emission (ACK version, `live.h:263-274`).**

```cpp
uint32_t mode = BIT(31) | 14120;                       // run | sample count
REG_WRITE(usage, (saved & ~mask) | (1u << shift));     // give bank 0 to the engine
REG_WRITE(dac, 0);
while (int32_t(ackAt - esp_cpu_get_cycle_count()) > 0) {}
REG_WRITE(dac, mode);                                  // DAC starts here
esp_rom_delay_us(20);
REG_WRITE(dac, mode | BIT(19));                        // trigger
REG_WRITE(dac, mode);
```

NoModem documents that "the DAC starts at the arming write" and the trigger follows 20 us later (`N:.../esp_sdr_tx.c:243-245`). The count 14120 equals 22 symbols x 640 + 40 tail samples, i.e. a complete ACK PPDU.

**Three TX paths.**

| Path | Max body (without FCS) | Method |
|---|---|---|
| `radio::stage` + `exchange` (`radio.h:36-98`) | 29 bytes | Whole frame split over 3 banks, 14-sample hole (0.35 us, under one chip) at each seam |
| `uplink::send` (`uplink.h:32-90`) | 125 bytes, i.e. a full 127-byte PSDU | 24 symbols per bank, a finished bank is refilled while the next one plays, up to 12 bank visits |
| `live::respond` (`live.h:257-282`) | ACK only | Single bank, no seam |

- Slowest reported refill: 50,837 of 92,160 cycles, 55% of budget (`Z:docs/bench.md:29,38`). **[A]**
- `uplink::send` masks interrupts for the entire frame, up to about 4.3 ms (`uplink.h:55-87`).

**Power. [V for codes, I for dBm]**

- Gain step 7 is used for normal frames (`uplink.h:51`, `main.cpp:130`), step 4 for discovery on the `s3` target (`main.cpp:281`).
- In NoModem's 18-step ladder (`esp_sdr_tx.c:21-31`) step 7 has "target power" -30 and the top step has 48. If the unit is 0.25 dB, as in Espressif's Wi-Fi API, step 7 is about -7.5 dBm and the maximum about +12 dBm, before the digital back-off of amplitude 230/511 (about -7 dB).
- So there is probably unused TX power. Actual output power and spectrum have not been measured by anyone in this chain.
- `radio::exchange` refuses gain above 10 (`radio.h:72`).

**Turnaround.** `esp_sdr_turn_retune = false` and a 25 us settle time replace NoModem's default retune and 3000 us settle (`radio.h:33-34`; `N:.../esp_sdr.c:30-32`). RX and TX share one LO frequency.

---

## 3. Timing, ACKs and channel access

### 3.1 ACK path

1. Core 1 decodes the frame. As soon as the sequence byte is known, and only if the ACK-request bit is set, it publishes it: `if (nibble == 5 && (buf[0] & 32) && request == -1) request = byte;` (`live.h:154-155`).
2. The helper task on core 0 is spinning on `request`. It renders the ACK into bank 0, which RX is not using (`live.h:46-59, 26-44`).
3. Core 1 finishes the frame, checks FCS, PAN and destination (`live.h:294-300`), then calls `respond()`.
4. `respond()` requires the ACK to be ready already. It does not wait (`live.h:258`).
5. TX starts at `ackAt`, derived from the sample position of the last chip + 192 x 240 cycles (`live.h:244-246`). It is abandoned if more than 10 us late (`live.h:266`).

**Decode latency. [I]** The end of a frame is seen when its 64 us block completes, plus the time to decode that block up to the frame end. The two parts trade off, because the decoder stops at the end of the frame. If the frame ends `x` us into its block and decoding costs a fraction `c < 1` of real time, latency is `(64 - x) + c*x`, which **never exceeds 64 us** plus bank-switch lateness (at most 32 us before the window is aborted). So at least about 96 us, and normally 128 us or more, remains for PAN/address checks and TX turnaround. That turnaround includes the 25 us settle inside `esp_sdr_dac_begin()` plus the ROM/analog setup calls, whose duration is not published.

**Does it meet the timing?**

- By design it targets exactly 192 us, well inside the 864 us sender timeout. The timeout covers reception of the ACK, which itself lasts 352 us, so an ACK must start no later than about 512 us after frame end for a sender using the standard value. **[V, code; I for 512 us]**
- Evidence it works: both boards completed association, key transport and interview with a CC2652 coordinator (`bench.md:5-11`). **[A]**
- The author states: "Actual RF timing has not been measured with a scope" (`bench.md:37`). `ackSlack` is computed and printed (`live.h:264, 307-311`), but no numbers are given.

**ACK preparation budget. [I]** For the shortest frame that matters to a coordinator, a MAC Data Request with short addresses (12-byte PSDU), 288 us of air time remain after the sequence byte. Block-wise decoding can shift both events by up to 64 us relative to each other, so the guaranteed budget is only about 224 us. `prepareAck` writes 14,120 words (56 KB), so it needs about 3.8 cycles per word or better, on a bus shared with the RX engine. Plausible, but unmeasured. If it is late, `respond()` silently sends no ACK.

Rendering a template once and patching only the symbols that change removes this risk. Those are symbol 13 (pending bit), 16-17 (sequence) and 18-21 (FCS), plus the Q tails that follow them.

### 3.2 ACK limitations that matter for a gateway [V]

- **The frame-pending bit is always 0**: the ACK's FCF is hard-coded to `2, 0` (`live.h:27`).
- **One ACK request per window.** `request` is only reset in `receive()` (`live.h:154, 288, 302`). If an ACK-requesting frame that later fails its FCS sets it first, a later valid frame in that window is not ACKed (unless the sequence numbers happen to match). A *valid* frame for another node does not poison the latch, because it ends the window (section 2.3), but it costs a re-arm gap. An endless receiver would hit both cases.
- PAN and destination matching happen after full reception, against one short address and one EUI-64.
- No duplicate rejection at MAC level.
- `respond()` runs with normal interrupts restored (`live.h:291-299`), so an ISR can add jitter.

### 3.3 Waiting for ACKs after TX

- `client::send`: up to 3 attempts with random 8 to 25 ms delays (`endpoint.h:36-49`). Each captures 14,500 samples (906 us) and then decodes offline. The radio is deaf during decoding.
- `pollParent` and the association request are single attempts per cycle.

### 3.4 CSMA/CA, CCA, energy

None. A search for rssi, lqi, cca, csma, energy and backoff finds nothing in the source. The firmware transmits blind. `Frame::quality` is the sum of chip errors, which could be mapped to an LQI. There is no RSSI or energy estimate, although raw I/Q is available to build one. Absolute values would also need the current AGC gain.

---

## 4. Measured results

From `Z:docs/bench.md`, all **[A]**: Sonoff CC2652 coordinator, ZHA, channel 20, "coordinator close".

| Metric | Value |
|---|---|
| Poll ACK decoded, early Feather run | 29/104 = 27.9% |
| Poll ACK decoded, lighting run | 92/120 = 76.7% |
| Poll ACK decoded, first S3 | 436/586 = 74.4% |
| Slowest TX refill | 50,837 / 92,160 cycles |
| Sensitivity, range, RSSI, PER by length, latency, ACK slack, RX block cost | **Not published** |

- These figures are round trip: our TX, the coordinator's RX and TX, then our RX. They cannot be split into RX and TX loss. The author warns against comparing them (`bench.md:43`).
- With three independent tries, 75% per attempt gives about 98.4%. Real losses are probably correlated. **[I]**
- Poll ACKs arrive at a predictable time at the start of a window, so the window loss in section 2.3 does **not** explain the missing 25%. The cause is unknown. Candidates are AGC settling after TX, turnaround, TX waveform quality, interference and crystal offset. **[I]**

---

## 5. Zigbee layers: what exists

| Layer | Implemented | Missing |
|---|---|---|
| PHY | TX and RX of 127-byte frames, FCS | ED, CCA, RSSI, calibrated LQI, runtime channel |
| MAC | Beacon request, beacon parsing, association request/response (client side), data poll, ACK TX/RX, simple retry | Coordinator role, CSMA, indirect queue, pending bit, orphan/realign, scan, dedupe |
| NWK | Fixed 8-byte header plus security aux header; unicast to 0x0000 or broadcast 0xFFFD (`endpoint.h:18-32`); accepts only frames from 0x0000 to itself (`endpoint.h:61-63`) | Routing, relay, link status, leave, rejoin, network update, broadcast reception |
| NWK security | AES-CCM*, 4-byte MIC, network key, replay check (`commission.h:80-128`) | Key rotation, multiple keys, per-source counters |
| APS | Unicast data, APS ACK reply (`interview.h:7-13`), decryption of Transport-Key | Fragmentation, APS retries, groups, binding, other APS commands |
| Commissioning | Well-known key `ZigBeeAlliance09` and key-transport hash (`commission.h:27-78`); accepts exactly one 54-byte Transport-Key layout (`commission.h:102-117`) | **Install codes**, unique link-key exchange, verify-key |
| Rejoin / persistence | Outgoing frame counter reserved in NVS in blocks of 65,536 (`commission.h:13-25`) | Network key is RAM-only: a reset requires pairing again (`README.md:12`) |
| ZDO | IEEE address (not NWK address), node, power, simple and active-endpoint requests; bind answered "unsupported" (`interview.h:15-75`) | Everything else |
| ZCL | Read Attributes for Basic; On/Off, Level, Color subsets on Feather | Reporting, scenes, groups, transitions |

Notes:

- `interview.h:19` handles cluster 1 (IEEE_addr_req). Cluster 0 (NWK_addr_req) is not answered.
- `associate()` accepts a parent only at short address 0x0000 on the compiled PAN (`main.cpp:82, 150-168, 207`).

### 5.1 What a coordinator-side radio needs in addition

This list assumes a radio co-processor, with NWK and above on the host. Role: **M** = must be on the ESP32 (timing), **H** = may live on the host.

| Function | Role | Why / status |
|---|---|---|
| Continuous RX with prompt re-arm after every frame | M | Children transmit at any time; today reception is windowed |
| Auto-ACK for our PAN with short address 0x0000 **and** our EUI-64 | M | 192 us; exists, needs a queue of requests instead of one per window |
| Frame-pending bit from a source-address table | M | The ACK to a Data Request must announce queued data. The decision comes after the source address is received and cannot wait for USB. **Simplest first version: always set the bit in ACKs to Data Requests** (see below) |
| Indirect TX queue for sleepy children, sent right after their Data Request | M (queue), H (content) | The child listens only briefly (1220 symbols, about 19.5 ms, in the original standard; `macMaxFrameTotalWaitTime` in later ones) |
| Beacon in reply to a Beacon Request, with configurable payload and permit-join | M or H | No ACK-level deadline; easiest on chip |
| Association handling: accept request, ACK, deliver response indirectly to the EUI-64 | H, delivery M | No code here for this side |
| CSMA-CA with CCA, up to 4 backoffs; up to 3 retries on missing ACK | M | Absent |
| Energy detect scan, active scan | M | Absent; needed for network formation |
| Runtime channel, PAN, short address, EUI-64, TX power | M | All `constexpr` or fixed today |
| Promiscuous mode, RX metadata (RSSI, LQI, timestamp) | M | Decoder already sees all frames; filter is afterwards |
| MAC duplicate rejection | M or H | Absent |
| Broadcast and multi-frame TX queue, frame-counter handling if the host delegates security | M/H | Depends on the host protocol |
| Host link (framing, flow control) | M | Absent: the serial console is single-character commands plus log text |

**Pending bit: a table is optional at first.** ESP-IDF's native 802.15.4 driver has a mode documented as "Frame pending bit always set to 1 in the ack to Data Request" (`ESP_IEEE802154_AUTO_PENDING_DISABLE` in `esp_ieee802154_types.h`), and a Zigbee mode that clears it only for short addresses found in a table. The cost of a false "pending" is that the child stays awake until its response timeout, so it wastes battery but does not lose data. The command identifier that marks a Data Request arrives after the sequence byte, so the ACK template still needs a late patch of one symbol (plus FCS), or the bit must be set in every ACK. In the local `zigbee-on-host` clone the Spinel source-match properties are defined but never used outside `properties.ts`, so a radio serving that host cannot expect a table from it. **[V for sources, I for consequences]**

---

## 6. Channels, cores, interrupts, memory, Wi-Fi

**Channel.** Compile-time constant: `mhz = 2405 + (testChannel - 11) * 5` (`radio.h:21`), from `network.local.h`. The driver can retune at runtime with `esp_sdr_set_freq()`, with a 3 ms settle by default (`esp_sdr_priv.h:132`). Zigbee channels never coincide with Wi-Fi channel centres, so the driver always tunes to 2412 MHz and applies an offset (`N:.../esp_sdr.c:172-183`).

**Crystal error.** Not corrected; the driver's `esp_sdr_set_freq_corr_ppb()` is unused. Host tests cover +/-100 kHz (`test/phy.cpp:48-51`), about +/-41 ppm. Boards at about 10 and -21.9 ppm are reported ([NoModem README](https://github.com/jonathanmuller/NoModem), [issue 20](https://github.com/jonathanmuller/NoModem/issues/20)), so this should normally be within range.

**RX filter and gain.** Never set by this firmware, so the PHY-calibrated low-pass and Wi-Fi hardware AGC apply (`N:.../esp_sdr_rx.c:19-20`).

- Since `live::Stream` keeps every second sample without filtering, strong signals from other channels can alias into the band. **[I]**
- NoModem's [PR 59](https://github.com/jonathanmuller/NoModem/pull/59) saw 3/12 to 11/12 MIB decodes in a 16 MS/s LTE capture on going from code 0 (widest, 69 MHz) to code 32 (21 MHz). That baseline is **not** this firmware's automatic setting, so the gain does not transfer directly. `esp_sdr_rx_set_lpf(48)` (listed there as about 16 MHz) is a cheap experiment.

**Cores and tasks.**

| Core | Work |
|---|---|
| 1 (Arduino `loop`) | RX decode, TX, protocol, display. Interrupts up to level 3 masked for a whole window, up to 11.5 ms, or a whole TX frame |
| 0 (`ack` task, priority 9, 3 KB stack) | Busy-waits for the sequence byte for up to 14 ms per window (`live.h:51`), then renders the ACK |

No ISRs are used by the radio; everything is polled. Both cores are nearly saturated while listening, and lower-priority core 0 tasks starve for up to a window.

**Consequence for UART. [I]** The S3 UART FIFO is 128 bytes and fills in 11.1 ms at 115200 baud, or 2.8 ms at 460800. An ISR on core 1 would be blocked for up to 11.5 ms and **lose host data**. The UART driver must be installed from core 0, with its task above the ACK helper's priority, or the helper must stop busy-waiting. The ISR on core 0 is not blocked by the helper (it busy-waits with interrupts on), only the UART task is. A DMA receive path is the alternative: the S3 has one UHCI block, and ESP-IDF ships a UHCI UART driver from v5.5 (absent in 5.3.2 and 5.4).

**Code placement. [V placement, I consequence]** `listen`, `respond`, `uplink::fill` and `uplink::send` are `IRAM_ATTR`, but the decoder hot path `Stream::feed`/`Stream::consume` and `prepareAck` are not, so they run from flash through the shared instruction cache. Cache misses caused by other code (host protocol, LCD) come out of the 64 us block budget. Flash or NVS writes need both cores to cooperate and will stall the decoder or wait for its window to end. In a gateway, put the hot path in IRAM and do no flash writes during operation.

**Memory.**

- 192 KiB for the three banks, removed from the heap (`N:.../esp_sdr.c:20-23`).
- Link-time assertions keep `.data`, `.bss` and IRAM code below `0x3fcb0000` (`N:.../radio_guard.ld`). That leaves a **160 KiB** window from `0x3fc88000` shared by static data and IRAM code. With a 16 KB instruction cache there is a further 16 KB of IRAM-only space at `0x40374000`; with the 32 KB cache NoModem uses there is not. **[V, addresses from the IDF 5.3.2 memory layout and linker script]**
- Heap is not limited to that window: `0x3fce0000`-`0x3fcf7fff` (about 96 KB with a data cache of 32 KB or less) lies above the banks and is available to the heap after start-up, less ROM-reserved parts. **[V, layout]**
- In that window: symbol table 40,960 bytes, offline decoder about 23.4 KB, prefix and popcount tables 4.4 KB. A gateway could drop the offline decoder.
- PSRAM is optional for a radio-only build. The Feather uses it for the framebuffer (`feather.h:14`). LCD code should do the same or draw without a framebuffer.

**Wi-Fi coexistence.** Not possible as built: "Wi-Fi networking stays off" (`README.md:5`). The SDR takes over the only 2.4 GHz front end, LO, MAC dump engine and 192 KiB of SRAM, and bypasses the Wi-Fi driver. Time-slicing would mean missing Zigbee frames during every Wi-Fi slot, plus retune time. **[I]** The future Wi-Fi goal therefore most likely needs a second radio or chip for the network side.

---

## 7. Build system and porting

### 7.1 Toolchain [V]

| Item | Value |
|---|---|
| PlatformIO platform | pioarduino 53.03.13 (`platformio.ini:5`) |
| Framework | Arduino core 3.1.3 on ESP-IDF 5.3.2.250210 ([release](https://github.com/pioarduino/platform-espressif32/releases/tag/53.03.13)) |
| Flags | `-O3`, 240 MHz required (static assert in `N:components/sdr_os/sdr_os.c:9-10`) |
| `setup.sh` | Fetches NoModem at the pinned commit and `librftest.a` from esp-phy-lib `1f551c5` with a SHA-256 check |
| `radio.py` | PlatformIO pre-build script, **not** a host radio tool: checks the hash, adds include paths, compiles `esp_sdr` and `sdr_os.c`, adds the linker guard, links `librftest.a` first |
| `idf53.h` | One missing prototype, `esp_wifi_bt_power_domain_on()`, force-included for C files (`radio.py:16`) |
| Licences of dependencies | `esp_sdr` GPL-3.0-or-later, `sdr_os` AGPL-3.0-or-later, `esp-phy-lib` repository Apache-2.0 (binary) |

NoModem itself targets **ESP-IDF 6.1.1** (its README). A plain ESP-IDF build can get the RF test functions with `CONFIG_ESP_PHY_ENABLE_CERT_TEST=y`, so `idf53.h` and the manual `librftest.a` step are specific to the Arduino route.

Do **not** import that file wholesale: it sets `CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG=y` with no secondary console, which leaves our CH343 port silent, and it assumes 4 MB flash and `-Os`.

Settings used by NoModem's `components/lte_netif/sdkconfig.lte` and worth copying:

- 240 MHz CPU, `FREERTOS_HZ=1000`, power management off, dual core
- `ESP_PHY_ENABLE_CERT_TEST`, `ESP_PHY_DEBUG`, `ESP_PHY_DISABLE_PLL_TRACK`
- full RF calibration at boot
- main and timer tasks on core 0
- idle watchdog on core 0 only, interrupt watchdog at 300 ms
- 32 KB instruction and data caches (8-way, 32-byte lines)

### 7.2 Board assumptions

- `feather` = Adafruit Feather ESP32-S3 Reverse TFT (4 MB flash, 2 MB PSRAM): ST7789 240x135, NeoPixel on GPIO 33, backlight on GPIO 45, button on GPIO 0. Selected with `TT_FEATHER_TFT`.
- `s3` = the author's "Waveshare-based ThermTerm", 16 MB flash and **octal** PSRAM. Not our board.

### 7.3 Changes for the Waveshare ESP32-S3-LCD-1.28

Board facts from [Waveshare](https://docs.waveshare.com/ESP32-S3-LCD-1.28): ESP32-S3R2, 2 MB PSRAM, 16 MB flash, CH343P to GPIO43/44, auto-download circuit, ceramic antenna. LCD pins: DC 8, CS 9, CLK 10, MOSI 11, RST 12, BL 40.

| Setting | Repo (`s3`) | Needed |
|---|---|---|
| Console | `ARDUINO_USB_CDC_ON_BOOT=1` (native USB) | `=0`, so `Serial` is UART0. **Otherwise nothing appears on the CH343 port** |
| PSRAM | `qio_opi` | `qio_qspi` (R2 is quad), or PSRAM off |
| Flash / partitions | 16 MB, `partitions.csv` | Usable as is |
| Reset after flashing | `--after watchdog_reset` (README) | Default hard reset through the CH343 |
| Baud | 115200 | Higher, with RX on core 0 (section 6) |
| Display | none | Optional GC9A01-type round LCD; keep DMA buffers out of the three banks |

**Useful evidence from a sibling board. [A]** NoModem [issue 27](https://github.com/jonathanmuller/NoModem/issues/27) and [PR 24](https://github.com/jonathanmuller/NoModem/pull/24) report an earlier commit of the same radio driver (`c47d28d` plus the UART console change, not the pinned `894ad5b`) running on the Waveshare ESP32-S3-**Touch**-LCD-1.28, with the same ESP32-S3R2, CH343 (1a86:55d3) and UART0.

- The build, console and self-test worked under IDF 6.1.1. The self-test uses synthetic signals, and no cells were received, so this proves bring-up, not RF performance. TX was not tested.
- "Opening the CH343 port resets the board." The host software must hold DTR/RTS correctly or tolerate a reboot on every connect.
- Two unexplained resets were seen during long scans, possibly the cable.

---

## 8. Tests

`test/run.sh` builds and runs three host programs with any C++17 compiler.

| Test | Covers |
|---|---|
| `phy.cpp` | FCS vector; 144 synthetic waveforms (2 polarities x 9 frequency offsets x 8 sub-chip delays); rejects bad FCS, bad length and missing SFD |
| `lighting.cpp` | Light state and colour conversion |
| `interview.cpp` | ZDO/ZCL responses at the APS boundary, duplicate suppression, truncated input |

- **`phy.h` is host-testable on macOS.** It has no ESP dependency and compiles cleanly here. **[V]**
- Not covered: noise, interference, fading, frames longer than 16 bytes on air, `live::Stream`, the TX waveform generators, ACK logic and crypto.
- `live::Stream` could be tested on the host after separating it from the register code. It is the decoder that matters most, so this is a sensible first step.

---

## 9. Limitations stated by the author

- "This is a bench experiment"; misses frames; commands can take seconds or time out (`README.md:12`).
- Reset loses the network key. Small subset of Zigbee. No RF compliance testing (`README.md:12`).
- Changing the board definition, clock, optimisation flags or SDK can affect timing (`README.md:48`).
- Talks only directly to the coordinator (`README.md:52`).
- Receiver has gaps between windows and while transmitting; keep the coordinator close; "unsuitable for critical control" (`bench.md:45`).
- No durable rejoin, key rotation, mesh routing or full compliance testing (`bench.md:47`).

---

## 10. File-by-file reuse assessment

| File | Reuse | Comment |
|---|---|---|
| `src/phy.h` | **High** | Chip tables, FCS, offline decoder. Pure C++, MIT. Use as test oracle and for host tests |
| `src/live.h` | **High, needs restructuring** | Best asset: streaming decoder, bank switching, timed ACK. Make RX endless, queue ACK requests, add pending bit and address table, remove `Serial` and Arduino use |
| `src/uplink.h` | **High** | Full-length TX. Add CCA before it; parameterise gain |
| `src/radio.h` | Medium | Pulse and init values are useful; `stage`/`exchange` are superseded by `uplink.h`; replace compile-time config |
| `src/commission.h` | Low | AES-CCM* and AES-MMO helpers are useful only for on-chip security or tests |
| `src/endpoint.h`, `src/interview.h` | None to low | End-device behaviour; retry loop is a reference only |
| `src/main.cpp` | Low | Bring-up order (`sdr_os_init`, `esp_sdr_init`, `set_freq`, init) and EUI-64 derivation |
| `src/lighting.h`, `src/feather.h` | None | A status-screen idea for the round LCD at most |
| `src/network.example.h` | None | Replace with runtime configuration |
| `test/phy.cpp`, `test/run.sh` | **High** | Extend with noise and `live::Stream` |
| `test/lighting.cpp`, `test/interview.cpp` | None | |
| `platformio.ini`, `radio.py`, `setup.sh`, `idf53.h` | Medium | Pinning recipe if Arduino is kept; mostly unnecessary with plain ESP-IDF |
| `partitions.csv` | Medium | Fits our 16 MB flash |
| NoModem `esp_sdr` (external) | **Required** | GPL-3.0-or-later. The only source found here for S3 TX |
| NoModem `sdr_os` (external) | Replaceable | AGPL-3.0-or-later. Thin FreeRTOS wrapper; an independent shim would remove the AGPL part |

---

## 11. Implications for the gateway

1. **Build a MAC-level radio co-processor and run the Zigbee stack on the host.** Nothing above MAC here helps a coordinator, and CPU and SRAM are nearly used up by the radio. The host protocol must allow auto-ACK, pending-bit, indirect TX and CSMA to stay on the ESP32. This is subject to the host-protocol research.
2. **Order of work, by risk:** (a) endless RX as a sniffer, measured against a real Zigbee network; (b) ACK timing with `ackSlack` statistics and a real device; (c) CCA/CSMA; (d) pending bit and indirect queue; (e) host protocol. If (a) stays near 75% frame success, the project needs PHY work before anything else.
3. **Licence.** (Not legal advice.) With `esp_sdr` linked, treat the firmware as GPL-3.0-or-later, and as AGPL-3.0 if `sdr_os` is kept. Decide this when creating the repo. Espressif's `librftest.a`/`libphy.a` are binary-only, so distributing a *combined binary* under the GPL also raises a corresponding-source question; publishing source only, as this author does, avoids the question.
4. **Prefer plain ESP-IDF** (NoModem uses 6.1.1) over Arduino, for control of core affinity, cache, watchdogs and PHY options. Re-verify timing after the change.
5. **Reserve core 1 for the radio.** Put UART, protocol and LCD on core 0, and replace the helper's busy-wait.
6. **Instrument from day one:** ACK slack, RX block cost, bank lateness, SFD count vs FCS failures. The counters already exist in `live::report()`.
7. **Set user expectations:** experimental, short range, isolated test network. A certified radio stays the right choice for daily use.

## 12. Open questions / risks

- What causes the ~25% missed ACKs: RX, TX or turnaround?
- Actual sensitivity and usable range, particularly with the board's ceramic antenna and the Wi-Fi AGC on a 2 MHz-wide signal.
- Actual ACK slack and worst-case RX block cost. Is there CPU left for CCA, filtering and queueing?
- Can RX run without a gap for hours, with interrupts on core 1 masked or nearly so?
- TX output power, spectral mask, frequency accuracy and carrier leakage are unmeasured. The firmware transmits without CCA through an undocumented path and has no RF compliance testing, so start at low power and with a short range.
- RSSI and energy detect: is the AGC gain readable quickly enough?
- PHY calibration and PLL drift over long uptime. NoModem sessions last about a minute, and it re-forces a manual gain that is "occasionally lost" (`esp_sdr_rx.c:45-47`).
- Sleepy-device behaviour (pending bit, indirect TX) has no precedent in either repo.
- Dependency maturity: this repo is four days old with one commit, and the driver is pinned to one commit of a fast-moving project.
- NoModem's README contains a note asking AI agents to get the user's confirmation of a controlled lab before building anything that makes *that LTE firmware* transmit. It concerns licensed LTE bands, whereas we would transmit in the 2.4 GHz band. I did not act on it. It is recorded so the user knows before the first TX test.

## Verification notes

Adversarial re-check on 2026-12-25 against the cloned repo at `c87432a` (still the head of `main`), a local NoModem clone at the pinned `894ad5b`, ESP-IDF sources and the linked GitHub and Waveshare pages.

**Changed**

- 3.1: decode latency corrected from "0 to 130 us" to at most 64 us plus bank-switch lateness. The old figure added two worst cases that cannot coincide. ACK timing is less tight than first stated.
- 3.1: ACK preparation budget reduced from 288 us to about 224 us guaranteed; latest useful ACK start added.
- 3.2: a valid frame for another node does not block later ACKs in the same window, since it ends the window. Only a frame with a bad FCS does.
- 5: ZDO table no longer claims NWK address requests are answered.
- 5.1: always-pending ACK option added; response-wait constant clarified.
- 6: PR 59 baseline corrected; flash-resident decoder, UART DMA option, extra IRAM and remaining heap added.
- 7: console trap in `sdkconfig.lte`, cache settings and exact driver revision in the sibling-board report added.
- 11: binary PHY library versus GPL distribution noted.

**Confirmed by re-reading:** DAC transmit path and registers, power ladder, licences, ACK scheduling and +10 us cut-off, hard-coded pending bit 0, poll ACK counts, absence of CCA/ED/RSSI, bank addresses, code distances (minimum 13), toolchain versions, Waveshare pins. The three host tests again passed `-fsyntax-only`.

**Still unverifiable without hardware or a build**

- All of the author's bench results, and the claim that ACKs reach the air at 192 us. The RX pipeline and DAC start latencies are unknown and not compensated in code.
- ACK slack, RX block cost, TX/RX setup time, gap between windows (the 20% loss estimate assumes 1 ms).
- TX power in dBm, spectrum, sensitivity, and any RF operation on the ESP32-S3-LCD-1.28. The sibling board showed no reception, and TX was not tested.
- Runtime results of the host tests: not executed, only syntax-checked.
