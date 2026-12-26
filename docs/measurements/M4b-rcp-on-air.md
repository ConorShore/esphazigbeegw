# M4b: the RCP firmware on the board

Date: 2026-12-25 23:45 to 2026-12-26 00:25. Waveshare ESP32-S3-LCD-1.28, `firmware/rcp` (uncommitted, on `31d9aba`),
ESP-IDF 6.1.1, fixed gain 64, UART 921600 plugged directly into the Mac. Everything was measured on the board through
Spinel, except where marked **[self-test]** (synthetic received samples, everything after them real).
Logs and scripts: `logs/m4b/`.
Third-party frame contents were removed from the channel 13 logs before publication (`<redacted>`), so those frames
can no longer be checked; time, RSSI and LQI remain, and in the first two logs the MAC sequence number (`seq=`,
hexadecimal).

## Result

- **The RCP works on air with a real host stack.** It boots, answers Spinel, scans, sniffs, transmits, reports
  every transmit status correctly, and Zigbee2MQTT with zigbee-on-host starts and forms a network on it.
- **Strong nearby device: 62 of 62 thermostat Beacon Requests received** on channel 20 in 65 s, all with a valid FCS.
- **ACKs are ready in time**: at least 65 us of margin in 1,998 of 1,998 cases **[self-test]**. Before the receive
  loop was made cheaper there was almost no margin, and 15 % started over 10 us late.
- **Not shown: that a real device accepts our ACK**, and that anything decodes a frame sent by this firmware. No receiver was
  available. Joining a device is the next test, see below.

## Problems found and fixed

| Problem | Fix |
|---|---|
| `spinel_probe.py` got no answers. pyserial sets the line parameters again whenever `timeout` is assigned; on macOS that disturbs the baud rate for a moment and destroys bytes in both directions | `select()` instead of `timeout`, in `host/tools/spinel_probe.py`. The firmware was not at fault |
| Loop too slow while a frame arrives: 14,700 of 15,360 cycles per block on average, 12 % of blocks late, END 129 us after the frame, ACK margin -20 to +20 us | No energy measurement inside frames; only every 16th block when idle; RSSI is computed after the ACK from the bank that still holds the frame; no timer peripheral reads per block |
| END could only be seen at the end of a 64 us block | 512 or 256-sample blocks once the frame length is known (now 256) |

## Receiving

| Test | Result |
|---|---|
| Thermostat, channel 20, 65 s | 62 of 62 of its frames. The sequence numbers repeat the same pattern (steps 6, 1, 7, 1, 1) for 12 cycles without a gap. RSSI -69 to -76 dBm (one -128 from a bug introduced and fixed that evening; the fix was only checked in the host test), LQI 205 to 255 |
| | A 63rd frame at -91 dBm falls outside the pattern; probably sent on a neighbouring channel [inferred]. 6 bad FCS, probably likewise |
| Thermostat, sweep, 1.3 s per channel | heard on 10 of 16 channels, 20 frames valid, 2 bad FCS. Each channel is only used part of the time |
| Channel 13, weak neighbour, receive only | 12 valid, 4 bad FCS in 305 s. In the first two runs the sequence numbers covered 19 frames, 9 of them valid (47 %) |

- Channel, timestamp, RSSI and LQI are plausible. The interval between the thermostat's frames is steady to about 1 ms (0.263 to 0.266 s).
- RSSI remains uncalibrated. It is measured in 16 MHz, so weak frames read -95 to -99 dBm near the noise level.
- The thermostat was heard only between about 00:04 and 00:07; sweeps at 23:49, 00:09 and 00:15 found nothing.

Energy scan, 100 ms, maximum per channel (dBm, uncalibrated; the ranking varies between runs with Wi-Fi traffic):

| 11 | 12 | 13 | 14 | 15 | 16 | 17 | 18 | 19 | 20 | 21 | 22 | 23 | 24 | 25 | 26 |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| -61 | -76 | -76 | -64 | -80 | -64 | -79 | -80 | -86 | -80 | -77 | -76 | -77 | -73 | -80 | -71 |

## Real time

Budget 15,360 cycles per 1024 samples. Demodulator as recommended by M4a.

| | Before | Now |
|---|---|---|
| Average, whole loop, listening | not measured | **12,050** (demodulator 11,470) |
| Average, 50 synthetic frames per second **[self-test]** | 14,700 | 12,350 |
| Blocks switched over 3 us late, listening | 12 % | 0.5 % |
| Largest delay of a switch | 1,295 samples | 517 samples (of 16,384) |
| Longest block | 26,124 cycles | 22,247 cycles |
| Overruns, stalls, lost gain, RX queue drops | 0 | 0 |
| END after frame end, real frames | not measured | avg 28 us; max 32 us (ch 13, 7 frames), 60 us (ch 20, 69 frames) |

"Before" is the firmware as delivered; its self-test rows already include the short blocks.
Late blocks lose no samples, they are only longer. Bank-switch markers disagreed with the index twice in 3.9 million
blocks; the demodulator gets an announced gap then. Free heap 77 KB, largest block 31 KB.

## Transmitting (channel 20, step 7)

| Test | Sent | Status |
|---|---|---|
| Beacon Request, CSMA | 20 | 20 OK, median 3.2 ms from host request to result |
| Broadcast, 100 octets, CSMA and without | 5 + 5 | 10 OK |
| Unicast to nobody, 3 retries | 10 | 10 NO_ACK after exactly 4 attempts each, 12.6 ms |
| Unicast to nobody, 0 retries | 5 | 5 NO_ACK, 1 attempt |
| CCA threshold forced to -120 dBm | 10 | 10 CCA_FAILURE, nothing sent, 77 ms |
| Same threshold, CSMA off | 2 | 2 OK |
| Threshold back at -75 dBm | 5 | 5 OK |

- No DAC fault and no late bank, including 9-bank frames. Rendering a bank takes at most 46,030 cycles of 92,160.
- Switch to transmit: at most 14,869 cycles (62 us).
- Nobody answered the Beacon Requests, so there is no coordinator in range on channel 20 or our frames are not good.
  M1's transmissions were proven good, but with other modulator code and another bank order.
- Nothing was transmitted on channel 13.

## Auto-ACK

No device sent us frames that ask for an ACK. Instead a test build (`CONFIG_SDR_RADIO_ACK_SELFTEST`) replaces received
samples by a synthetic frame to our own address every 20 ms (12, 40 and 127 octets). Demodulator, MAC,
staging by core 0, front-end switch and DAC are the real ones, and the ACK leaves the antenna (channel 20).

| Margin before frame end + 192 us, when the DAC was ready | before | now |
|---|---|---|
| 100 to 10 us late | 79 | 0 |
| 10 to 0 us late | 240 | 0 |
| 0 to 20 us early | 281 | 0 |
| 60 to 70 us early | 0 | 77 |
| 70 to 80 us | 0 | 911 |
| 80 to 90 us | 0 | 1,000 |
| over 90 us | 0 | 10 |
| ACKs sent / frames | 600 / 600 | **1,998 / 1,998**, least margin 65 us |

The frame pending bit was set for all 1,000 Data Requests and for none of the 998 data frames. The self-test
is somewhat pessimistic: its samples reach the demodulator in pieces of 256, which costs more cycles (END 48 us on average, 28 us
for real frames).

Unverified:
- the ACK instant on air. The delays of the receive and transmit paths are assumed to be zero, which makes the real ACK late by their
  sum; expected to be a few us, against the 864 us a sender waits [estimate];
- that the ACK is decoded by a real device.

**The next test**: Zigbee2MQTT with joining allowed and the thermostat in pairing mode. What to look for:

1. Beacon Request in, beacon out, then an **Association Request** from the thermostat, addressed to us. This alone proves that it decodes our
   beacons.
2. If our ACK is accepted, one Association Request is followed about 0.5 s later by a **Data Request**. If not, the
   same Association Request (same sequence number) arrives 4 times within some 10 ms, then the thermostat starts over.
3. The Data Request must be answered by an ACK with the pending bit and then the Association Response, for which **we** get an ACK
   (`tx_ok` rises, not `tx_no_ack`).
4. `spinel_probe.py stats` or the `ack slack` debug line: `ack_sent` equal to the requests, bins 0 to 2 empty. If the
   ACKs are on time but not accepted, vary `SDR_RADIO_ACK_TRIM_CYCLES` first.

## Host stack

- `smoke.mjs --rcp` with Zigbee2MQTT 2.14.4 and zigbee-on-host 0.3.2: **6 of 6 checks**, both through
  `serial_bridge.py` and directly on the serial port: driver start, network formed on channel 25, Z2M running, clean stop, sniffer.
  Joining was not permitted; the network is temporary and was deleted.
- zigbee-on-host alone, channel 20, 45 s, joining closed: no error. The thermostat had just stopped, so no beacon
  was requested or sent. A watch on channel 20 from 00:17 to
  00:23 did not hear it again, so answering a real Beacon Request is untested.

## Serial link

Commands with fully known answers, both directions checked (`spinel_probe.py soak`):

| Baud, path | Commands under way | Time | Commands | Lost |
|---|---|---|---|---|
| 921600, direct | 8 | 45 s | 48,376 | 0 |
| 921600, direct | 4 | 15 s | 11,844 | 2 |
| 921600, direct | 14 | 15 s | 1,867 | 9 (13 damaged frames) |
| 921600, `serial_bridge.py` | 14 | 20 s | 7,741 | **0** |
| 460800, direct | 8 | 30 s | 16,473 | 0 |
| 460800, direct | 14 | 10 s | 1,365 | 4 (8 damaged frames) |

One host write of N bytes at 921600, 30 times each: up to 384 bytes no loss; 512 bytes 9 %, 1024 bytes 9 %, 2048 bytes 10 % of
the commands lost.

- Spinel **is** affected by the Mac's host-to-device corruption (M1 problem 1) when much is queued, equally at both baud rates.
  Damage was only seen towards the board; from the board to the Mac there was none.
- With the bridge there was no loss. Use it on this Mac for anything but small requests.
- The UART handler itself is clean: no overflow, line error or full ring in any report looked at.

## Resets

| Cause | Announced | Back after | Channel, PAN, receiver restored |
|---|---|---|---|
| `RESET(PLATFORM)` | SOFTWARE | | defaults, as intended |
| `abort()` | CRASH | 0.15 s | yes |
| Interrupt watchdog | WATCHDOG | 0.44 s | yes |
| Core 1 heartbeat lost (forced) | WATCHDOG | 2.14 s | yes |

Forced with a temporary change that is no longer in the source. Brownout not tested. A crash that the restored configuration itself
triggers repeated for ever (seen by accident); limited since, see Verification.

## Verification

Independent check, 2026-12-26 00:24 to 00:52, by another agent than the integrator. The sections above describe the firmware before the
fixes listed here. Logs: `logs/m4b/verify/`. Nothing was transmitted on channel 13; joining was never permitted.

### Reproduced with the integrator's source, clean build directory, documented commands only

Same size as documented (249,088 bytes, `_bss_end` `0x3FCAE1D0`). Flash, `info` and `scan` work.

| Check | Result | Reproduces |
|---|---|---|
| Serial soak, window 8, 921600 | 15 s: 16,249 commands, 0 lost (final build, 45 s: 48,110, 0 lost) | yes |
| `tx.py 20` | 20 of 20, 10 of 10, 10 NO_ACK after 4 attempts each, 5 NO_ACK, 10 CCA_FAILURE, 2 OK, 5 OK | yes |
| ACK self-test, 40 s (integrator's source plus the first edits below) | 1,998 of 1,998 sent, none late, least margin 62 us; pending bit on 1,000 of 1,000 Data Requests, 0 of 998 data frames | yes (was 65 us) |
| Loop cost, listening | 12,050 to 12,080 cycles | yes |
| Channel 13, receive only | **0 valid frames** in 215 s (new build) and 0 in 140 s (integrator's build) | **no**; the neighbour was not heard by either build |
| Thermostat, 62 of 62 | see below | **no**, signal 15 dB weaker this time |

### Defects found and fixed

| Defect | Evidence | Fix |
|---|---|---|
| **A dead capture engine was never noticed.** A frozen write index lies 4 samples before the read position, which reads as 16,380 samples available: stale memory was processed for ever, heartbeat running, `stall` 0 | Forced on the board: deaf for 12 s without any reset | Such an index does not count as data; the heartbeat needs samples. Forced again: WATCHDOG reset |
| **The synthesizer could be on an unknown frequency while transmitting.** `-ERANGE` was accepted as tuned. A PLL calibration that times out (`pll_cal exceeds 2ms`) is reported as success; whether the frequency is wrong then is unknown | 1 of 241 retunes took 6,318 us, the others 3,770 to 3,880 | Repeat if `-ERANGE` or over 5 ms, up to 3 times; three times `-ERANGE` fails the op. One slow retune occurred later and was repeated |
| A frame with a hole (DAC bank rendered too late) was reported as sent | Review; never seen on the board | Frame given up, attempt counts as failed |
| Endless crash loop with a restored configuration | Forced `abort()` on every start | Defaults after 3 restarts none of which ran 60 s; checked on the board with a crash and with the dead engine |

The image left on the board was then checked again: soak 15 s, `tx.py 20`, overlapping requests, retunes, `smoke.mjs`, `rcp_check.py`.
The 45 s soak, the 215 s on channel 13 and the bridge latency were measured one build earlier (without the dead-engine index check).

Added to the diagnosis: `back` (end of our frame to running receiver): **at most 14,605 cycles, 61 us**, so the receiver is on well before
an ACK can start (192 us). After the fixes: host test of `sdr_radio` passes, `tests/host` 32 of 32, ACK self-test 1,499 of 1,499 sent, none late,
least margin 65 us.

### Reviewed without finding a defect

Frame-pending decision and sequence number of the ACK, ACK deadline and its suppression when unstaged or over 100 us late (counted), source-match
table swap, TX/result/RX rings, channel change against transmission and scan, pause handshake, wrap of the clocks. Remarks:
- No ACK is sent when the RX queue is full, as intended. The firmware does not itself refuse channel 13; the host chooses the channel.
- With CSMA off, a transmission does not wait for a frame that is arriving. Both hosts use CSMA.
- `capture_stalls`, `tune_*`, `tx_render_late` and `seam_bad` are visible only in the 30 s debug lines, not in `spinel_probe.py stats`.

### Host stack

- `rcp_check.py` (what Ziggurat asks for), through the bridge: 17 of 18. The failure is the tool's: it expects 8 dBm echoed, we answer
  the real -8 dBm. Ziggurat checks only which property is answered (`ziggurat-phy-spinel/src/lib.rs`, `set_tx_power`). Ziggurat itself was not run.
- `smoke.mjs --rcp` through the bridge: 6 of 6 again.
- 14 transmit requests outstanding at once, five times: every one answered with its own TID, 35 OK, 35 NO_ACK to nobody. 60 retunes between
  channels 20 and 25, each followed by a frame: 60 OK.
- Host request to transmit result through the bridge: median 4.9 ms, max 5.6 ms (31 octets), short against the time a polling device listens.
- **First real exchange**: zigbee-on-host on channel 20, 40 s, joining closed: 11 Beacon Requests from the thermostat received, 11 beacons sent, all OK.
  With joining closed the thermostat has no reason to react, so this does **not** show that it decodes our beacons.

### Thermostat, second appearance (about 00:44 to 00:47)

| Build | Valid | Expected from the pattern | RSSI |
|---|---|---|---|
| Final | 13 | 27 (30 s) | -81 to -88 dBm |
| Integrator's | 7 | 26 (26 s) | -88 to -92 dBm |
| Final | 1 | | then silent |

At 00:04 it read -69 to -76 dBm and nothing was lost. The weaker signal is the likely cause, not the build; it is not proven. Put the device
right next to the board for the pairing attempt.

### Still open

Everything that needs a peer: ACK accepted, our frames decoded, ACK instant, RSSI and power calibration.

## Not done

- Anything that needs a second radio: ACK acceptance, quality of our transmissions, power, spectrum, RSSI calibration.
- Transmitting and receiving under load together; runs longer than about 4 minutes.
- Devices closer than about 1 m or stronger than -65 dBm.

## Reproduce

```sh
. scripts/env.sh
(cd firmware/rcp && idf.py build); scripts/flash.sh firmware/rcp
P="python host/tools/spinel_probe.py $ESPPORT"          # bash; zsh needs ${=P}
$P info; $P scan; $P sniff -c 20 -t 65 -w ch20.pcap; $P stats; $P soak -t 45
python docs/measurements/logs/m4b/scripts/tx.py 20      # transmits
# ACK self-test, transmits ACKs:
D=build/ack; mkdir -p $D; echo CONFIG_SDR_RADIO_ACK_SELFTEST=y > $D/defaults; echo CONFIG_RCP_DIAG_PERIOD_S=5 >> $D/defaults
(cd firmware/rcp && idf.py -B $PWD/../../$D/build -DSDKCONFIG=$PWD/../../$D/sdkconfig \
    -DSDKCONFIG_DEFAULTS="$PWD/sdkconfig.defaults;$PWD/../../$D/defaults" build)
scripts/flash.sh $D; python docs/measurements/logs/m4b/scripts/ack.py 20 40
(cd host/z2m && /opt/homebrew/opt/node@24/bin/node smoke.mjs --rcp $ESPPORT)
```

The Python scripts under `logs/m4b/scripts` take the port from `ESPPORT`; `zoh.mjs` expects the bridge on 127.0.0.1:6638.
