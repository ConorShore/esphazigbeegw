# MAC timing feasibility: 802.15.4 coordinator on an ESP32-S3 SDR

Desk study, 2026-12-25. Nothing was flashed, and nothing was measured on our board.

Labels: **[V]** read directly in the cited source. **[C]** calculated from verified numbers. **[I]** inference or estimate that needs a bench check.

Code path prefixes:

- `zb/` = `ref/esp32s3-zigbee-sdr/`
- `nm/` = `ref/NoModem/components/esp_sdr/`. This is the driver `zb/` actually links. `ref/NoModem` is at commit `894ad5b`, the one pinned in `zb/setup.sh`.
- `es/` = `ref/esp-sdr/`

`SPEC` = IEEE Std 802.15.4-2006, read from [this copy](https://people.ece.ubc.ca/~edc/7860/data/802.15.4-2006.pdf). Page numbers are PDF pages.

## 1. Verdict

1. **On-time ACKs look feasible.** The existing end-device firmware already targets a 192 us ACK. The one large unknown is the RX-to-TX front-end switch time, which nobody has published.
2. **The practical deadline is softer than 192 us.** The spec's ACK wait is 864 us, and an ACK takes 352 us on air, so an ACK starting up to about 512 us after the frame still completes inside it. Late ACKs are non-compliant, but the vendor radio stacks checked in 2.5 appear to tolerate roughly 200-320 us of lateness.
3. **Reception, not turnaround, looks like the bigger risk.** The reference firmware matched 28%, 74% and 77% of its poll ACKs in three runs, against a compliant CC2652 coordinator. The cause is unknown. It also listens in windows with gaps, never sets a receive gain, and stops listening after any valid frame.
4. **The whole time-critical MAC must run on the ESP32.** That covers ACK, frame-pending lookup, the indirect queue, CSMA, retries and duplicate rejection. USB-serial cannot be in any of those loops.
5. **Expect a usable bench gateway for nearby devices.** Do not expect certified-radio reliability. Sleepy battery devices are the highest-risk class.

## 2. Standards facts

### 2.1 PHY

| Item | Value | Source |
|---|---|---|
| Symbol rate | 62.5 ksym/s +/-40 ppm (16 us per symbol) | [V] SPEC 6.5.3.2, p67 |
| Chip rate | 2 Mchip/s, 32 chips per 4-bit symbol, 32 us per octet | [C] |
| PPDU | 4-octet preamble, 1 SFD (0xA7), 1 PHR (7-bit length), PSDU up to 127 | [V] SPEC Table 22, p63; `zb/src/radio.h:39` |
| Longest PPDU | 133 octets = 4.256 ms | [C] |
| Immediate ACK | 11 octets = 352 us | [C] |
| aTurnaroundTime | 12 symbols = 192 us, both directions, measured last chip to first chip | [V] SPEC Table 22 p63; 6.9.1-6.9.2, p81-82 |
| TX centre frequency tolerance | +/-40 ppm, so two worst-case nodes differ by about 200 kHz | [V] SPEC 6.9.4 p83; [C] |
| Receiver sensitivity | -85 dBm or better | [V] SPEC 6.5.3.3 p67 |
| TX power | must be capable of at least -3 dBm | [V] SPEC 6.9.5 p83 |
| CCA | mode 1 energy, mode 2 carrier sense, mode 3 combination; 8 symbols (128 us); ED threshold at most 10 dB above specified sensitivity; busy during a PPDU | [V] SPEC 6.9.9 p84 |

Symbol-clock drift is small. At 80 ppm relative error, a maximum frame drifts about 0.7 chip [C]. That is tolerable, but a long-frame decoder should allow a phase nudge mid-frame.

### 2.2 MAC

| Item | Value | Source |
|---|---|---|
| ACK start, non-beacon PAN | **exactly** aTurnaroundTime after the last symbol | [V] SPEC 7.5.6.4.2, p207 |
| ACK start, slotted CAP | aTurnaroundTime to aTurnaroundTime + 20 symbols | [V] same |
| macAckWaitDuration | 20 + 12 + 10 + 6x2 = **54 symbols = 864 us** | [V] SPEC eq. 13, p178; [C] |
| ACK match | the DSN only; an ACK carries no address | [V] SPEC 7.5.6.4.3, p208 |
| macMaxFrameRetries | default 3, so 4 attempts, same DSN | [V] SPEC Table 86, p182; 7.5.6.4.3, p208 |
| Indirect frame, no ACK | **no** autonomous retry; it stays queued until the next data request | [V] SPEC 7.5.6.4.3, p208 |
| Unslotted CSMA-CA | macMinBE 3, macMaxBE 5, macMaxCSMABackoffs 4, unit 20 symbols (320 us) | [V] SPEC Table 86, p181-182. Products differ: TI's OpenThread port uses macMinBE 1, Telink's end-device default is 0 |
| First backoff | 0 to 2.24 ms, then CCA of 128 us | [C] |
| SIFS / LIFS | 12 / 40 symbols (192 / 640 us); SIFS applies to MPDUs up to 18 octets | [V] SPEC Table 3 p48; 7.5.1.3 p187 |
| macTransactionPersistenceTime | 0x01F4 units, 7.68 s in a non-beacon PAN | [V] Microchip list; [Silicon Labs](https://docs.silabs.com/zigbee/9.0.2/zigbee-concepts-network/end-devices) gives 7.68 s |
| macResponseWaitTime | 32 x aBaseSuperframeDuration = 491.5 ms | [V] SPEC Table 86, p183; [C] |
| macMaxFrameTotalWaitTime | 1986 symbols = **31.8 ms** with default BE values | [V] SPEC eq. 14, p178; [C] |

ACKs are sent **without** CSMA.

### 2.3 Data requests and the frame-pending (FP) bit

SPEC 7.5.6.3 (p206) settles the policy question [V]:

- If the coordinator can determine in time whether data is pending, it sets FP accordingly. If it cannot, it **shall set FP to one**. "Always FP=1" is therefore the standard's own fallback, not a hack.
- FP=0: the child concludes nothing is pending. Any queued frame, including an association response, is missed on that poll.
- FP=1: the child keeps its receiver on for up to macMaxFrameTotalWaitTime (31.8 ms at defaults).
- After FP=1 with nothing queued, the coordinator shall send a data frame with **zero-length payload** and no ACK request. That lets the child sleep early.
- The data frame goes out with CSMA-CA in our case.
- **FP=1 applies only to data requests.** An ACK to a data frame, or to any other MAC command, shall carry FP=0 (SPEC p165) [V]. The radio must therefore identify the frame as a data request before finalising the ACK. The command ID is the last octet before the FCS, so it arrives only 64 us before the frame ends [C]. Frame type "MAC command" is known from the first octet, which allows an early guess.

A blanket FP=1 without the empty frame costs the child up to 31.8 ms of receive time per poll, against roughly 1 ms for a clean poll [C/I]. That would drain batteries, but it is safe for correctness.

Real radios use a source-match table: [ot-efr32](https://github.com/openthread/ot-efr32/blob/main/src/src/radio.c) looks up the source address mid-frame and sets FP, and logs "Too late to modify outgoing FP" when it misses [V].

### 2.4 Beacons and association

- An active scan listens for aBaseSuperframeDuration x (2^n + 1) symbols [V, SPEC 7.5.2.1]. That is 138 ms for n = 3 [C]. A beacon response needs milliseconds, not microseconds. Send it with CSMA and a small random delay.
- Association sequence [V, SPEC 7.5.3.1, p198]: request, ACK, wait macResponseWaitTime (491.5 ms), data request using the 64-bit source address, ACK with FP=1, association response, ACK from the child.
- The host has roughly 490 ms to decide the association if the child waits the full time. Some poll earlier. Queue the response on the ESP32, keyed by EUI-64.
- The FP lookup must support 64-bit addresses. A joining child has no short address yet.

### 2.5 How tolerant are real devices of late ACKs?

| Implementation | ACK timeout found | Apparent lateness margin |
|---|---|---|
| Spec | 864 us to a received ACK | 320 us [C] |
| Atmel AT86RF231/230 | 54 symbols, 864 us ([RF231](https://elcodis.com/parts/1756774/AT86RF231-ZF_p65.html), [RF230](https://elcodis.com/parts/1756771/AT86RF230-ZUR_p35.html)) | about 320 us [C] |
| TI CC2652 OpenThread port | macAckWaitDuration formula, 54 symbols ([cc2652_radio.h](https://github.com/openthread/ot-cc13x2-cc26x2/blob/main/src/cc2652/cc2652_radio.h)) [V] | about 320 us [I] |
| Telink Zigbee SDK | same formula ([zb_config.c](https://github.com/telink-semi/telink_zigbee_sdk/blob/master/tl_zigbee_sdk/stack/zigbee/common/zb_config.c)) [V] | about 320 us [I] |
| Silicon Labs, OpenThread port | `ack_timeout_us = 672` ([radio.c](https://github.com/openthread/ot-efr32/blob/main/src/src/radio.c)) [V] | about 320 us [C]: the timer runs from the end of TX and expires only before sync detect ([RAIL docs](https://docs.silabs.com/rail/latest/rail-api/rail-auto-ack-config-t)) [V]; sync ends 160 us into the ACK |
| Nordic nrf_802154 | 210 us + 352 us after the frame, cancelled at the radio's ADDRESS event, about 160 us into the ACK ([config](https://github.com/nrfconnect/sdk-nrfxlib/blob/main/nrf_802154/common/include/nrf_802154_config.h), [timer](https://github.com/nrfconnect/sdk-nrfxlib/blob/main/nrf_802154/driver/src/mac_features/nrf_802154_precise_ack_timeout.c)) [V] | about 210 us [C] |

Caveats:

- These are stack sources, not consumer firmware. **I found no measurements of late-ACK tolerance for Aqara, IKEA, Tuya, Hue or Sonoff products.** Their silicon is commonly from the vendors above [I, general knowledge]; nothing here proves how a given product behaves.
- A late ACK also occupies air that others may see as idle, so collision risk rises.
- Too early is also unsafe. The ot-efr32 port configures 182 us for TX-to-RX [V], so an ACK well before 192 us may be missed. Aim at 192 us and allow lateness only.

Missing ACKs are better documented:

- Silicon Labs: the lost-parent callback applies after 3 or more failed data-poll transactions ([End Device Support](https://docs.silabs.com/zigbee/8.2.1/zigbee-af-api/end-device-support-cb), via search extract). The device then tries to rejoin.
- Telink: parent-link retry threshold is 5 [V, `zb_config.h`].
- A poll transaction normally includes MAC retries, so one "failure" is several consecutive lost exchanges.

## 3. What the existing firmware does

### 3.1 Two receive paths

**Snapshot path (discovery only).** Captures 46,080 samples at 16 MS/s (2.88 ms), then decodes offline (`zb/src/radio.h:92`, `zb/src/main.cpp:48`). It cannot send ACKs.

**Live path** (`zb/src/live.h`). This is the relevant one:

| Stage | Detail | Time |
|---|---|---|
| Sampling | 16 MS/s, 8 samples per chip, 15 CPU cycles per sample at 240 MHz | |
| Block | 1,024 samples, `live.h:13` | 64 us |
| Bank swap | Engine moves to the other 64 KiB bank after each block; the CPU reads the finished one, `live.h:223-251` | |
| Buffering delay | 0 to 64 us, depending on where the frame ends in a block | [C] |
| Demodulation | Must finish within 15,360 cycles; the loop aborts if it lags by more than 512 samples, `live.h:235`. Actual cost is logged (`cost=`) but **not published** | under 64 us per block |
| Buffering + demod | L + (1-x)·64 + x·C for a frame ending at fraction x of a block with block cost C and bank-swap lateness L. **At most about 64 us when L is near zero**, and up to about 96 us at the lateness the code tolerates (512 samples, 32 us) | [C] |
| ACK preparation | Other core builds the waveform once the DSN byte is decoded, `live.h:26-60, 154` | parallel |
| FCS and address check | `live.h:156, 294-299`, after the frame ends | a few us [I] |
| Front end to TX | `esp_sdr_dac_begin`: mutex, PBUS mode, RX off, TX on, force gain, LO select, force TX on; `nm/src/esp_sdr_tx.c:53-66,100` | **unknown** |
| Settle | 25 us, `zb/src/radio.h:34` | 25 us |
| Fire | Busy-wait to `ackAt` = frame end + 192 us, arm, wait 20 us, trigger; `live.h:244, 269-274` | |

### 3.2 Are ACKs on time today?

- The firmware computes the 192 us target and **refuses to send if more than 10 us late** (`live.h:266`) [V].
- With no swap lateness, the worst case leaves 192 + 10 - 64 - 25 = **about 113 us** for the front-end switch and checks before an ACK is suppressed, or **about 103 us** to be exactly on time [C]. Each microsecond of swap lateness (up to 32 us is tolerated) comes off that.
- `esp_sdr_dac_begin` and `esp_sdr_tx_front_end` are not marked `IRAM_ATTR`, although their caller `respond()` is. They run from flash, so an instruction-cache miss adds jitter [V code, I effect].
- **An ACK can also be lost to a stale prebuild.** `request` latches the DSN of the first frame in a window with the AR bit set, before its FCS is checked, and `reset()` does not clear it (`live.h:91-97, 154`). If that frame then fails its FCS, a later good frame in the same window finds `ready != DSN`, and `respond()` sends nothing (`live.h:258`) [V code, C effect]. Our design must rebuild per frame.
- The prebuilt ACK always has FP=0 (`live.h:27`). FP support is new work.
- The switch includes an analog-I2C read in `rx_lo_select` (`es/main/common/rx_lo.h`). A driver comment says each I2C access "costs tens of us" (`nm/src/esp_sdr_rx.c:93`). The margin is plausibly thin [I].
- Interrupts are re-enabled between reception and response (`live.h:293-299`), so a tick can eat into it [V].
- `docs/bench.md:37` states the 192 us target and says RF timing has **not been measured with a scope**. Neither the `slack` counter nor the sent count is published.
- Joins with a CC2652 succeeded, which shows the link works. It does not prove ACK timing: the coordinator can retry.
- A comment says the DAC starts at the *arming* write, 20 us before the trigger (`nm/src/esp_sdr_tx.c:243-244`). If that is wrong, ACKs are 20 us late. A second radio must confirm it.

### 3.3 TX and return to RX

- Transmission is a pre-filled DAC bank at 40 MS/s. One bank holds 16,380 samples, or 409 us, which fits exactly one 352 us ACK [C].
- Longer frames rotate three banks with refill on the fly. Slowest refill was 50,837 of 92,160 cycles (`zb/docs/bench.md:38`). Each seam drops 14 samples, 0.35 us or 0.7 chip.
- Returning to RX repeats the front-end sequence, takes the I2C lock twice, and settles 25 us (`nm/src/esp_sdr_rx.c:63-92`). It should finish within 192 us. The decoder needs only about two preamble symbols plus the SFD, so a start as late as roughly 290 us after our last chip can still work [C]. Since poll ACKs are decoded at least sometimes, the TX-to-RX path takes less than that on those occasions. This gives **no** bound for RX-to-TX.
- There is **no CCA, CSMA or RSSI code** in `zb/src` (searched) [V]. Data frames are retried up to 3 times with 8-25 ms delays (`zb/src/endpoint.h:36-38`).

### 3.4 Measured link quality

| Run | Matching poll ACKs | Rate | All 4 attempts fail, if independent [C] |
|---|---|---|---|
| Early Feather | 29 of 104 | 28% | 27% |
| First S3 | 436 of 586 | 74% | 0.4% |
| Lighting run | 92 of 120 | 77% | 0.3% |

Source: `zb/docs/bench.md:43` [V]. The author warns that conditions differed.

This is a round trip: S3 transmits, CC2652 replies on time, S3 decodes. Our exchange has the same shape in reverse, plus our own turnaround. So these rates are a fair first proxy. The S3's **RX-to-TX** turnaround plays no part in them, but its **TX-to-RX** turnaround does: the S3 must be listening again before the CC2652's ACK preamble passes. That time is unmeasured, so turnaround cannot be ruled out as a cause [I]. MAC retries hide 75% well if losses are independent. Losses that come in bursts, from Wi-Fi or strong-signal clipping, are not hidden.

Poll ACKs arrive at a predictable time at the start of a window, so the first two items below cost ordinary traffic but **do not explain the missing poll ACKs**. TX-to-RX time, gain settling after TX, TX waveform quality and interference are the candidates there.

Likely causes of reception loss in general [I, each checkable]:

1. **Listening gaps.** Windows last 11.5 ms, with cleanup, a `delay(1)` and dispatch between them (`zb/src/main.cpp:300-304`). A frame crossing a window edge is lost.
2. **Early exit.** The receiver returns after *any* valid non-ACK frame, including other nodes' traffic (`live.h:163-168, 243-247`). On a busy network this creates extra gaps.
3. **Gain control.** `zb/src` never calls `esp_sdr_rx_set_gain`, so the default hardware AGC is active [V]. ESP-SDR says this AGC is built for packet preambles and clipped on a strong **continuous** tone a few centimetres away (`es/docs/rx-controls.md:13-17`). How it behaves on 802.15.4 bursts is untested; clipping by nearby devices is an inference.
4. **Hard decisions.** The demodulator keeps one sign bit per chip, which costs sensitivity compared with soft correlation.

## 4. Design for the coordinator radio

### 4.1 Core layout

- **Core 1: radio only.** One loop with interrupts masked: capture, demodulate, filter, ACK, CSMA, TX. ESP-SDR already runs core 1 as a bare-metal worker and masks interrupts during bank rotation (`es/main/common/ring_capture.c:1448, 1496`, header comment), so the pattern is proven for capture.
- **Core 0:** ACK waveform preparation at high priority, then the indirect queue, UART protocol and everything else.
- Exchange frames through lock-free queues in internal RAM. Keep hot code in IRAM, and never touch flash or PSRAM on core 1.

### 4.2 Continuous reception

- Run the ring permanently. Restart it only after a transmission.
- Queue every valid frame and keep decoding. Do not leave the loop per frame.
- ESP-SDR verifies gapless bank switching with sentinel words at rates up to 80 MS/s (`ring_capture.c:12-26`). Rollover loss at 16 MS/s should therefore be avoidable [I].
- Set a fixed gain, or a slow software AGC. Use the per-sample gain index in bits 20-27 (`es/docs/how-it-works.md:115`) for RSSI.
- Forced gain is occasionally lost after thousands of transmissions, and re-forcing is needed (`nm/src/esp_sdr_rx.c:45-47`).

### 4.3 Cutting ACK latency

1. **Align the last block to the frame end.** The PHR gives the length, so the exact final sample is known from the start. Swap banks there. Buffering delay drops from 0-64 us to nearly zero.
2. **Alternatively use 16 or 32 us blocks** while a frame is in progress. This is simpler, with more swap overhead.
3. **Parse the header early.** DSN arrives at octet 3 and the destination by octet 7 (short) or 13 (extended). In a 12-octet data request, the DSN is on air 288 us before the frame ends [C]. With 64 us blocks the CPU sees it up to 64 us later, so plan on about 224 us.
4. **Prebuild the ACK, then patch it.** Only the FP nibble, DSN and FCS change: 7 of 22 symbols. The current code copies the whole 56 KB waveform each time.
5. **Trim the front-end switch.** At 2.4 GHz the LO divider never changes, so the `rx_lo_select` I2C access can be skipped. Cache the TX gain. Test settle times below 25 us.
6. **Start the TX switch right after the last sample.** Check the last symbols and FCS on already captured data during settling. Abort before the DAC is armed if the check fails.
7. **Relax the late cut-off** from 10 us to about 100 us. A late ACK probably succeeds; a suppressed one certainly fails. Count both.

### 4.4 Latency budget, last RX chip to first ACK chip

| Stage | Today, worst case | Proposed |
|---|---|---|
| Buffering + demodulation | 64 us [C] | 16 us buffer + 11 us [I] |
| Filter, FCS, decision | 2-5 us [I] | 2 us, overlapped with settling |
| Interrupt jitter | 0-10 us [I] | 0 (masked) |
| Front-end switch | **unknown** | 50 us target **[must measure]** |
| Settle | 25 us [V] | 25 us |
| **Total** | 91-104 us + switch | about 104 us |
| **Margin to 192 us** | about 88-101 us minus switch | **about 88 us** |
| Margin to a 300 us start | | about 196 us |

If the switch costs up to about 135 us, the proposed design still reaches 192 us. Up to about 240 us, it would still reach a 300 us start, which the stacks in 2.5 appear to accept.

### 4.5 Meeting each requirement

**(a) Auto-ACK.** As above. ACK only when the FCS is valid, the frame version is known, the AR bit is set, and PAN and destination match. Never ACK broadcasts. Re-ACK duplicates but drop them, using source + DSN, because lost ACKs cause repeats.

**(b) Beacon requests.** Handle on the ESP32 from a host-supplied beacon payload, with a random delay of a few ms plus CSMA. Low risk.

**(c) Sleepy children.**

- Keep a table of children (short and EUI-64) and a real indirect queue on the ESP32.
- **Prepare every ACK to a data request with FP=1, then patch to FP=0 only if the lookup proves the queue is empty.** Any other frame type must get FP=0 (see 2.3), so also patch when the command ID turns out not to be a data request. The failure direction is then the one the spec requires. The source address (short) ends 96 us before the end of a 12-octet data request [C], and the DAC bank only has to be final just before the ACK is armed, so roughly 200 us are available for the lookup and patch [C/I].
- After FP=1 with nothing to send, transmit the zero-length data frame.
- Aim to start the pending frame within about 5 ms, and well inside 31.8 ms.
- After a failed indirect send, wait for the next poll. Do not retry autonomously.

**(d) CSMA and CCA.** Because reception is continuous, energy over the last 128 us is always available. Report busy if energy exceeds the threshold, or if a frame is being decoded, or during an expected ACK slot. After a clear CCA, switch to TX within 192 us. That needs the same switch time as the ACK. The threshold needs calibration against a known radio.

**(e) Low loss.** We are deaf during our own transmissions, at most 4.3 ms per frame plus two turnarounds. That is inherent in any half-duplex radio. The avoidable gaps are those listed in 3.4.

### 4.6 Host link

At 921,600 baud a 12-octet frame needs about 130 us on the wire alone [C], and USB plus OS scheduling adds milliseconds [I]. A host can never generate ACKs, set FP, or serve a poll on demand. It **can** handle association decisions, NWK/APS security, routing and ZCL.

## 5. What is likely not achievable

| Requirement | Outlook | Consequence |
|---|---|---|
| Guaranteed 192 us +/- small jitter | Probable on average, unproven | Slightly late ACKs, usually accepted [I] |
| -85 dBm sensitivity, coexistence near Wi-Fi | Unlikely without tuning; unmeasured | Short range; place devices or routers nearby |
| Packet loss near a real radio's | Unlikely at first | Retries, duplicates, slower commands |
| Mains-powered routers and lights | **Good candidates** | They retry and stay awake. NWK/APS retries add cover |
| Sleepy sensors: reports | Moderate | Four MAC attempts mask 75% exchange success |
| Sleepy sensors: joining | **Weakest point** | Several exchanges must work in sequence within seconds; retry pairing |
| Sleepy sensors: battery life | Degraded | Every lost exchange costs another TX and RX window |
| Sleepy sensors: staying joined | At risk under burst loss | A few failed polls trigger parent-loss and rejoin |
| Many devices, OTA, certification | Not realistic | Out of scope |

Putting sleepy devices behind a mains-powered Zigbee router moves their ACK and indirect-queue timing onto real silicon. This is the best practical mitigation.

## 6. Implications for the gateway

1. Build a radio co-processor with a full lower MAC on the ESP32. Do not stream frames for the host to answer.
2. **First hardware milestone: measure, do not build.** Log cycle counts for RX-to-TX, TX-to-RX and demod cost per block. This decides the project's risk early.
3. Second milestone: receive-only sniffer with continuous capture and fixed gain, compared with a known-good radio. Target at least 95% of frames at 1-2 m before starting on joins.
4. Third: auto-ACK verified by a second radio's timestamps, then a mains-powered device, then a sleepy one.
5. Export counters over serial: ACK sent, late, suppressed; slack histogram; FCS failures; block overruns; CCA busy; duplicates.
6. The radio reserves 192 KiB of SRAM for three banks, plus a 40 KB waveform table. Budget memory early.
7. **The Wi-Fi goal conflicts with this design.** The SDR uses the chip's Wi-Fi radio, and the reference project keeps Wi-Fi networking off (`zb/README.md:5`). Each Wi-Fi exchange would make Zigbee deaf. Time-sharing would add loss on top of section 3.4. A second ESP32 or wired Ethernet for the network side is the safer route [I].

## 7. Open questions and risks

1. How long do `esp_sdr_tx_front_end` and `rx_front_end` take on this board? **This is the top unknown.**
2. When does RF actually appear: at the arming write, or 20 us later?
3. What is the real demod cost per block, and the CPU headroom for soft decisions?
4. Is 25 us of settling enough for a clean first preamble symbol, and can it be shorter?
5. How much of the 23-72% exchange loss comes from gain control, gaps, TX quality or interference?
6. Do specific consumer devices accept ACKs 50-150 us late? No published data was found. Test by adding deliberate delay.
7. What is our crystal error? Two nodes at opposite limits differ by about 200 kHz; the synthetic tests cover only +/-100 kHz (`zb/test/phy.cpp:49-51`).
8. Can the interrupt-masked radio core coexist with ESP-IDF watchdogs, flash writes and the UART driver? ESP-SDR requires the interrupt watchdog off (`ring_capture.c` header).
9. TX power and spectral mask are uncalibrated, and the RF path has had no compliance testing (`zb/README.md:12`).

Limits of this study: the 2006 edition was used, so later editions may differ in names and enhanced ACKs. The Zigbee specification itself was not opened. Several vendor values came from search extracts, as marked.

## Verification notes

Adversarial check, 2026-12-25, against the 802.15.4-2006 PDF text, the cloned repos and vendor sources. Nothing was run on hardware.

Changed:

- 1, 2.5: late-ACK margins raised. RAIL's ACK timer stops at sync detect, giving about 320 us, not 128 us. Nordic's stops at the ADDRESS event, giving about 210 us, not 180 us.
- 2.2: retry count and backoff now cite the standard; vendor backoff differences added.
- 2.3, 4.5: added that FP must be 0 on ACKs to anything except a data request, and when the command ID is known.
- 3.1, 3.2: the 64 us latency bound assumes no bank-swap lateness; the code tolerates 32 us more. Added the 103 us on-time figure, flash-resident switch code, the stale-DSN defect and the fixed FP=0.
- 3.3, 3.4: the S3's TX-to-RX turnaround can contribute to missed poll ACKs, so "turnaround does not explain the losses" was wrong. Window gaps do not explain them either.
- 3.4: the ESP-SDR AGC warning concerns strong continuous signals, not nearby packets.
- 4.3: DSN availability corrected for block granularity.

Confirmed at source: ACK start, macAckWaitDuration, FP=1 fallback, empty data frame, eq. 14 (1986 symbols), CCA rules, poll-ACK counts, the missing CSMA/CCA/RSSI code, and that no scope timing exists.

Still unverifiable without the board or more sources:

- RX-to-TX and TX-to-RX switch times. The `force_tx_gain` and `force_txon_mode` bodies in the pinned `librftest.a` contain no explicit delay loop, but they call further PHY and ROM functions that were not traced.
- Demodulation cost per block, real swap lateness, and whether RF starts at the arming write.
- Late-ACK tolerance of any consumer product. The table shows stack defaults only.
- Zigbee-specification requirements; that document was not opened.
