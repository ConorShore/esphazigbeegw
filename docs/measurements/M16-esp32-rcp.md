# M16: the RCP firmware on the original ESP32

Date: 2026-12-28. All numbers measured on the boards unless labelled **[calculated]** or
**[inferred]**. Background: [M15](M15-esp32-bringup.md), which found the way to transmit on this chip.

**Added on 2026-12-29:** the ESP32-S3 peer is an ESP32-S3-DevKit N16R8 (hardware address ending in 36bc), not the Waveshare
ESP32-S3-LCD-1.28.

## Verdict

- **The gateway firmware runs on the ESP32-DevKitC-V4.** The same program as on the ESP32-S3, with a radio
  driver of this chip's own behind the same interface. `spinel_probe.py` talks to it as to the S3: `info`,
  `scan`, `sniff`, `send`.
- **Against an ESP32-S3 with the gateway firmware as peer**, on channel 18, at this chip's lowest transmit
  level, half a metre apart: 994 of 1,000 frames from the ESP32 acknowledged, 992 of 1,000 the other way,
  and 200 of 200 frames of 127 octets each way with retries allowed.
- **The ESP32 hears the acknowledgement to its own frame** and assesses the channel before it sends.
- **The signal's spectrum** has the main lobe and side lobes of MSK and nothing else above the noise of the
  receiving board, which lies 18 dB below the signal. That is as far as this receiver can see.
- **The S3 firmware is unchanged**: no file that goes into its build was touched, and the image built
  from this branch is octet for octet the one built from `main` ("The S3 image" below).
- **A Zigbee device joined it**: a battery-powered knob, through Zigbee2MQTT on the bench computer, after
  the transmit level had been raised by about 15 dB with the owner's agreement.
- **Three hours later the device's events still arrived**, 38 in four groups with up to 48 minutes of
  silence between them, with no warning in the stack's log.
- **Not a product yet.** One board pair, one channel, one distance, one device that speaks only when used, no update
  over the serial link. See "Not shown" and "What is needed next".

## Setup

| Item | Value |
|---|---|
| ESP32 | ESP32-DevKitC-V4 as in M15, on a port of the host. `firmware/rcp_esp32`, built with `CONFIG_SDR_RADIO_ESP32_TX_CHANNEL=18`; as committed the value is 0 and the image never transmits |
| Its image | 685,392 bytes, 34 % of a 1,984 KiB slot [calculated]; 164,896 bytes of data RAM free below the capture area at `0x3ffe8000` |
| Peer | ESP32-S3 board (rev v0.2, CH343 bridge) with `firmware/rcp` 0.2.0-dev built from the same tree, on the same host, said to be about half a metre away |
| Host | macOS, `host/tools/spinel_probe.py` at 921600 baud on both. Two short scripts that use its classes to send frames in a loop and count (not in the repository) |
| Radio | Channel 18 only. Transmit: the lowest gain pair of the vendor's table, tone 7 dB below full scale. Receive gain index 64, default demodulator (two search phases) |
| Before transmitting | 62 s with both boards sniffing on channel 18: 0 frames on either ([log](logs/m16/run2-listen-and-sniff.log)) |

## What was built

| Part | Where | Notes |
|---|---|---|
| Radio loop | `firmware/components_esp32/sdr_radio/src/sdr_rt_esp32.c` | The S3 loop adapted: one ring of 8,192 samples in two halves, the stepped-tone transmitter, the work-mode return to receive. MAC, queues, commands and the energy scan are used as they are |
| Frame to tone steps | `src/zb_msk.c` | Pure C. One 32-bit word of turn directions per symbol; an acknowledgement is 22 table look-ups, prepared while its frame is still arriving |
| Host side of the driver | the S3's `sdr_ops.c`, compiled unchanged | With a stand-in for the S3 driver's OS layer and no renderer |
| Board | `firmware/components_esp32/board` | The S3 board's UART and log code with pins 1 and 3 |
| Program | `firmware/rcp/main/main.c`, compiled unchanged | A wrapper takes "S3" out of the version text, because editing that file would change the S3 image. It should come from the board component once the two are merged |
| Transmit guard | `CONFIG_SDR_RADIO_ESP32_TX_CHANNEL` | 0: never transmits. A channel number: transmits there only; on other channels frames fail and no acknowledgement is sent. 255: any channel |
| Host test | `tests/host/zb_msk` | Every turn ends on its chip of the standard's table; frames of 5 to 127 octets go through `zb_demod` in both spectrum orientations |
| CI | target `rcp_esp32` in the firmware workflow | Builds with warnings as errors; receive-only as built there |

Why a second driver and not one driver with a chip layer, as
[research/10](../research/10-esp32-port-design.md) proposes: any edit to the S3 driver's files changes the
S3 image, and that was to stay as it is while this port is on the bench. About 500 lines of the loop are
now in both.

## Results

### Without transmitting

| Check | Result |
|---|---|
| `info` | version `ESPHAZIGBEEGW/0.2.0-dev; ESP32; …`, protocol 4.3, RCP API 12 |
| `scan --channels 11-26 --period 200` | -58 to -56 dBm on every channel; the S3 a minute later: -60 to -56 dBm ([log](logs/m16/run1-energy-scan.log)). Not calibrated on either |
| `sniff -c 18` while the S3 sends 500 frames of 20 octets | 500 received, none damaged; RSSI -56 dBm for 452 of them, -60 at the lowest; LQI 255 for 392, 231 at the lowest |

### Frames and acknowledgements

Data frames with short addresses; the receiving side has the destination address, so it answers those that
ask for it. `status` is what the sending firmware reports for each frame
([log](logs/m16/run3-frames-to-the-s3.log), [log](logs/m16/run4-acknowledged-both-ways.log)).

| Sender | Frames | CSMA, retries | Delivered by the receiver | Acknowledged at the sender | Other outcomes |
|---|---|---|---|---|---|
| ESP32 | 200 x 20 octets, no ack request | off, 0 | 200 | – | – |
| ESP32 | 1,000 x 20, ack request | on, 0 | 994 | **994** | 6 no acknowledgement |
| S3 | 1,000 x 20, ack request | on, 0 | 998 | **992** | 6 no acknowledgement; 2 channel busy at the S3 |
| ESP32 | 200 x 127, ack request | on, 3 | 200 | **200** | 12 of them on a second attempt |
| S3 | 200 x 127, ack request | on, 3 | 200 | **200** | none repeated |

- An earlier run of 500 each way gave 497 and 498.
- Level of the ESP32's frames at the S3: -70 dBm in the middle. Level of the S3's frames at the ESP32:
  -56 dBm. Neither scale is calibrated; taken at face value the S3 at its normal setting arrives 14 dB
  stronger than the ESP32 at its lowest.
- The losses are in the ESP32-to-S3 direction in both tests that count them: frames in one, acknowledgements
  in the other. [inferred] It is the weak signal, as in M15.

### Timing on the ESP32

| | |
|---|---|
| Acknowledgement: time left when the front end is ready | 10 to 20 us in 1,085 cases, 0 to 10 us in 2, none late (lead of 70 us before the due time). With a lead of 50 us it was 0 to 10 us and once 6 us late |
| Switch to transmit | 56 us at most (M15 measured 41 us in the bring-up firmware) |
| End of an own frame to a running receiver | 27 us at most |
| Frame end to the MAC | 63 us on average, 88 us at most, 2,281 frames |
| Retune | 1.1 ms at most |
| Receive loop | 13,568 cycles per 1,024 samples, 88 % of the time available; 12,816 of them in the demodulator |
| Blocks switched more than 3 us late | 41,973 of 565,390 (7 %); largest 1,127 samples. No stall, 2 seams where the sentinel disagreed |
| Chips written late while transmitting | 0 |

- The acknowledgement deadline is met with the default demodulator here, with 10 us to spare. The frame end
  reaches the MAC later than in the bring-up firmware (88 against 35 us at most), since the MAC's address
  filter and the RSSI now run before it.
- On a busy channel M15 saw frame ends up to 198 us late with this demodulator. That case is still untested;
  the one-search-phase setting stays the remedy to try.

### Spectrum

The ESP32 (bring-up firmware, same transmitter) sent trains of 127-octet frames; the S3 with
`firmware/bringup` took 12 raw snapshots of 16,380 samples at 16 MS/s, started 60 ms after each train. 219
segments of 512 samples lay inside a frame, 52 held noise only. Hann window, 31 kHz bins
([log](logs/m16/run5-spectrum.log), [data](logs/m16/run5-spectrum.csv)).

| Offset from the centre | Signal, share of its total power | The receiver's noise in the same band |
|---|---|---|
| 0 to 0.75 MHz, each side | -3.5 dB | -33 and -29 dB |
| 0.75 to 1.5 MHz | -13.5, -13.2 dB | -33 dB |
| 1.5 to 2.5 MHz | -28.3, -27.7 dB | -31, -33 dB |
| 2.5 to 3.5 MHz | -36.2, -35.8 dB | -33 dB |
| 3.5 to 5 MHz | not above the noise | -30 dB |
| 5 to 8 MHz | not above the noise | -23, -26 dB |

- The centre is 85 kHz below the S3's, the crystal offset between the boards.
- Both sides are alike within 0.6 dB. The strongest bins outside the main lobe are the first side lobe at
  1.7 to 2.0 MHz, 23 to 24 dB below the strongest bin.
- **No spur stands out of the noise** between 1.6 and 7.8 MHz from the centre.
- **Limits.** The signal is only 18 dB above this receiver's noise in 16 MHz, so anything weaker than about
  -30 dB of the total in a 1 MHz band is invisible, and nothing beyond 8 MHz from the centre is seen at all.
  Harmonics, the image of the frequency steps and the transient at the two register writes per chip cannot
  be judged this way. A spectrum analyser is needed for a statement about emissions.
- A first attempt with frames sent through the RCP firmware caught a frame in 1 snapshot of 30, and that
  one was another transmitter 6.7 MHz off. It is not used.

## Raising the level (2026-12-28)

Agreed by the owner: on channel 18, step by step, until the S3 reads the ESP32 as strongly as the ESP32
reads the S3, and no further. Reference, taken first: the ESP32 firmware reports the S3's frames at
-56 dBm (275 of 300; -59 at the lowest). Each step: 100 frames of 20 octets from the bring-up firmware
with the work-mode sequence, level at the S3 as sniffer ([log](logs/m16/run6-level-steps.log)).

| Tone below full scale | Gain pair | Received | Level at the S3, median (lowest to highest) |
|---|---|---|---|
| 7 dB (the level of everything above) | lowest | 100 | -70 dBm (-103 to -61) |
| 5 dB | lowest | 100 | -69 dBm |
| 3 dB | lowest | 99 | -66 dBm |
| 1 dB | lowest | 99 | -65 dBm |
| 0 dB, full scale | lowest | 100 | **-63 dBm** (-95 to -60) |

- The tone generator's level gives 7 dB, as its register says. **7 dB are still missing to the S3's
  -56 dBm**, and they have to come from the gain pair.
- The steps of the gain pair were made later the same day, once the owner had agreed to them in the
  session itself; next section.
- The driver has build options for the tone level and the gain pair
  (`CONFIG_SDR_RADIO_ESP32_TONE_ATT_Q2`, `_TX_PA`, `_TX_BB`); their defaults are the level of the
  measurements above. The board on the bench has that default build.
- One run of the step script failed before it reached either board (its shell lacked the Python
  environment); nothing was sent in it.

### The gain pair

After another 62 s without a frame on channel 18. Tone at full scale throughout
([log](logs/m16/run7-gain-steps.log)).

| Baseband code | RF code | Level at the S3, median |
|---|---|---|
| 0 | 0 | -66 dBm (-63 and -64 in the runs before and after) |
| `0x08`, `0x10` | 0 | -61, -64 dBm |
| `0x18` | 0 | -60 dBm, twice |
| `0x20` to `0x38` | 0 | -61, -60, -60, -60 dBm |
| `0x40` | 0 | -63 dBm |
| `0x18` | 2, 4, 6, 8, 12, 16, 20, 24, 32 | -59, -60, then -59 seven times |

- The reading stopped rising at -59 dBm, and the highest single frame in every step was -57 dBm. To tell
  whether the transmitter or the reading had reached its end, the tone was lowered by 7 dB again:

| Tone | Baseband | RF | Median |
|---|---|---|---|
| 7 dB below full scale | 0 | 0 | -71 dBm |
| 7 dB below | `0x18` | 0 | -63 dBm |
| 7 dB below | `0x18` | 32 | -59 dBm |

- So the baseband code `0x18` adds 8 dB, and **the S3's reading ends at about -59 dBm**: with RF code 32
  it stays there although the tone is 7 dB lower.
- **The nine steps of the RF code went out at a level that could not be read.** The stop rule waited for
  a reading of -57 dBm, which this receiver never gives. About 900 frames of 0.83 ms. From the last table
  that level was at least 4 dB above what the S3 can show; how far above is not known. The RF code is not
  used: it is 0 again.
- **Setting chosen: tone at full scale, baseband code `0x18`, RF code 0.** From the two steps measured
  where the reading still follows, 7 dB and 8 dB, the ESP32 arrives at the S3 at about -56 dBm
  [calculated], the figure that the ESP32 shows for the S3.
- That figure is probably the end of the ESP32's reading too: 275 of 300 frames read exactly -56 dBm. The
  S3 may be stronger than that. The two levels cannot be compared more closely with these readings; a
  lower receive gain on both sides or an attenuator would be needed.

### Counts at the level chosen

RCP firmware built with that setting, same tests as above
([log](logs/m16/run8-acknowledged-raised-level.log)).

| Sender | Frames | Delivered | Acknowledged at the sender |
|---|---|---|---|
| ESP32 | 1,000 x 20 octets, ack request, CSMA, no retries | 996 | **996** |
| S3 | the same | 1,000 | **1,000** |
| ESP32 | 200 x 127 octets, 3 retries | 200 | **200**, 6 on a second attempt |
| S3 | the same | 200 | **200**, 9 on a second attempt |

- Acknowledgements from the ESP32: 10 us to spare at the least, none late.

## First device paired (2026-12-28, evening)

Zigbee2MQTT 2.14.4 with zigbee-on-host on the bench computer, the ESP32 as its radio on its own serial
port, channel 18, the level chosen above. Before it, 62 s without a frame on the channel
([log](logs/m16/run9-first-pairing.log), addresses and keys taken out).

| Step | Result |
|---|---|
| Start | Network started with 0 devices. The S3, asking for beacons on channel 18, got one answer: coordinator `0x0000`, joining closed |
| Joining opened for 180 s | A battery-powered rotary knob (sold as HOBEIAN ZG-101ZD), in pairing mode next to the board, joined after 9 s |
| Interview and configuration | Completed 8 s after the join; the device was recognised, reported its battery and one `hold` action, link quality 85 to 92 |
| 16 s after the first join | The device left and joined again 9 s later; second interview and configuration completed within 8 s. It was probably put into pairing mode a second time [inferred] |
| Joining closed | By request after 52 s; a beacon afterwards shows "joining closed" |
| 9 minutes later, the knob turned by hand | `rotate_right` once and `rotate_left` twice arrived within 2 s, link quality 92; the device then reported a change of its operation mode |

- **This is the first device joined through Zigbee2MQTT in this project, and the first on this chip.**
- It is a join, an interview, a configuration, a handful of reports, and three events ten minutes later,
  half a metre from the board. The device had been silent for nine minutes in between and was still on
  the network. It says nothing about hours, sleepy-device polling over time, routers, or distance.
- Five times the stack rejected a frame as a replay: twice just before a join, three times in the 15 s
  before the events nine minutes later. Not looked into. None in the three hours that followed.

## Three hours with the paired device (2026-12-28, 19:15 to 22:15)

The same network left running, joining closed, the knob half a metre from the board and used by hand at
four moments ([log](logs/m16/run10-three-hours.log)).

| | |
|---|---|
| Actions that arrived | 38, in four groups of 11, 12, 8 and 7 |
| Silence before each group | 41, 47, 48 and 38 minutes; in each case the first action after the silence arrived |
| Link quality reported | 65 to 92; 35 of 38 at 85 or 92 |
| Leaves, joins | none |
| Log lines with level warning or error | none |
| Zigbee2MQTT at the end | running, as was the radio: the last group arrived 8 minutes before the end |

- **The receive loop did not stall and did not lose its gain in three hours**, as far as a device at half
  a metre shows it: after each silence the first frame was received and the stack answered.
- How many actions the knob sent was not counted, so this gives no loss rate. The radio's own counters
  were not read: the serial port belongs to Zigbee2MQTT while it runs.
- The device sleeps and speaks only when used. Nothing was sent to it on the stack's initiative, so a
  frame held for a sleeping device and fetched by its poll is not shown.

## Flash layout: decided

The owner chose two update slots of 1,984 KiB (option A of
[research/10](../research/10-esp32-port-design.md), section 6), as the bench build already had:
`firmware/rcp_esp32/partitions.csv`, slots at `0x10000` and `0x200000`. The image fills 34 % of one. What
the update app, the manifest and the release files need for a second board type is in
[M17](M17-esp32-update.md).

## Prepared for a first pairing

Nothing was transmitted for the preparation. The pairing itself is the section before.

| Item | State |
|---|---|
| Host stack | Zigbee2MQTT 2.14.4 with the `zoh` adapter, as in [host/README.md](../../host/README.md), installed with `npm ci` in `host/z2m` under Node 24. Its hardware-free test passes: 8 of 8 checks of `smoke.mjs` |
| Why this route | ZHA through Ziggurat is the route on which devices were joined before, but it needs a Home Assistant of its own; this one runs on the bench computer alone. **No device has been joined through Zigbee2MQTT in this project yet**, with either chip |
| Configuration | In an ignored folder with a fresh network key and PAN ID: channel 18, the ESP32's serial port directly (its bridge showed no write corruption, M15), frontend on 127.0.0.1:8080, the bundled broker on 127.0.0.1:1883. Both ports were free |

## The S3 image

`firmware/rcp` built twice in one directory, from `main` at `97e1c13` and from this branch at `8d548dc`,
each from an empty build directory, with `SOURCE_DATE_EPOCH` set so that the build time in the image is
the same:

| File | SHA-256, both builds |
|---|---|
| `rcp.bin`, 249,280 bytes | `9079847f1fb262890fc8789f4032805868ac07d26eae6129c75941be72d3e388` |
| `bootloader.bin` | `bbdfe2ed5b1a8c714e3e56bd0dd84f700b3c37591d992de2a2640d41d6bf8c07` |
| `partition-table.bin` | `76765979e8593645be428978883e4eca2c09b98043abd86f0c7282897838cebc` |

Without the fixed build time two builds of the same commit differ in the date and time that the image
carries.

## How much was sent

By the ESP32, channel 18, lowest gain pair [calculated from the counts]: frames and acknowledgements of the
tests above, 2.9 s on air; for the spectrum 3,000 frames of 127 octets through the RCP firmware in the
attempt that was not used (12.8 s) and 480 from the bring-up firmware (2.0 s). By the S3 at its normal
power on the same channel: about 2,200 frames and 1,700 acknowledgements.

Later the same day, for the level steps and after them: about 2,800 frames of 20 octets from the bring-up
firmware at the levels of the step tables (2.3 s), then with the chosen setting 1,200 frames, 1,200
acknowledgements and the traffic of the pairing.

## Not shown

- More than one device at half a metre: a router, a device further away, ZHA.
- The transmit level in dBm, and how it compares with the S3's beyond what the readings allow.
- A busy channel: lateness of frame ends there, clear-channel assessment against real traffic, the
  one-search-phase demodulator and what it costs in sensitivity.
- Receive sensitivity and an error rate at a weak level.
- Long runs under load: three hours with one device that spoke four times is the longest. No run with
  steady traffic, no radio counters over hours, nothing overnight.
- Wi-Fi coexistence. The Wi-Fi driver is started without a mode, as in the bring-up.
- The update over the serial link is in [M17](M17-esp32-update.md); the pause that it needs inside Home
  Assistant is not measured.
- RSSI and energy values in dBm: the offset is the S3's estimate.

## What is needed next

- The paired device at a distance, a mains-powered router, and a run with steady traffic and the
  radio's counters read at the end.
- A way to compare the two boards' levels that does not end at the receivers' ceiling.
- Merging the two radio loops into one with a chip layer, which changes the S3 image and so needs its own
  round of the S3 measurements.

## Reproduce

```
. scripts/env.sh
idf.py -C firmware/rcp_esp32 build                 # receive only
idf.py -C firmware/rcp_esp32 -p /dev/cu.usbserial-XXXX flash
host/tools/spinel_probe.py /dev/cu.usbserial-XXXX info
host/tools/spinel_probe.py /dev/cu.usbserial-XXXX scan --channels 11-26 --period 200
host/tools/spinel_probe.py /dev/cu.usbserial-XXXX sniff -c 18
```

To let it transmit on one channel, add a file with `CONFIG_SDR_RADIO_ESP32_TX_CHANNEL=<channel>` to
`SDKCONFIG_DEFAULTS` and build from a clean directory. Do that only on a channel you may use.
