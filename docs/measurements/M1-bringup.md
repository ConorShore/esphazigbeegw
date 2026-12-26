# M1: radio bring-up on the Waveshare ESP32-S3-LCD-1.28

Date: 2026-12-25. All numbers measured on the board unless labelled **[synthetic]** (decoder fed with
generated samples on the target), **[offline]** (host analysis of recorded I/Q) or **[inferred]**.

Firmware: `firmware/bringup` (uncommitted working tree on top of `1ceeba1`), ESP-IDF 6.1.1,
NoModem `894ad5ba` (`esp_sdr`, and `sdr_os` **as is**, so this binary is AGPL-3.0-or-later),
PHY 712,87e8c20e. Decoder adapted from esp32s3-zigbee-sdr `c87432a`.

## Verdict

- The radio works on this board in both directions. Real Zigbee frames were decoded with a valid FCS, and a
  real coordinator answered our Beacon Requests.
- The reference receiver settings are not good enough. Three problems were found and worked around: Wi-Fi
  AGC, DC offset, stale words at every bank switch.
- RX quality is still **poor on a weak signal**: 15 of 39 frames (38 %) with a valid FCS at about 4 dB SNR.
  Recorded I/Q shows that much of this is recoverable in software (see "What limits RX").
- The plan's gate ("if reception is as poor as 28 to 77 %, fix the PHY first") therefore applies.
- **Transport problem:** the USB-UART path corrupts host-to-device data when more than about 320 bytes are
  queued at once. This affects the RCP link, not only flashing.

## Setup

| Item | Value |
|---|---|
| Chip | ESP32-S3 rev v0.2, 2 MB in-package PSRAM (off), flash `ef4018` 16 MB, QIO 80 MHz |
| Reset on port open | None in 6 of 6 opens with pyserial defaults (DTR and RTS both asserted) |
| `esp_sdr_init` | 39 ms, returns 0 |
| Tune | 3.8 to 4.0 ms per channel including 3 ms settle; all of ch 11 to 26 return 0 (PLL in range) |

`phy: error: pll_cal exceeds 2ms!!!` appeared in 3 logs. The tunes still returned 0. Cause unknown.

## Problems found

### 1. USB-UART corrupts long host writes

Stock esptool failed 7 of 7 times ("Checksum error" while uploading its stub). `scripts/uart_rxtest.py`
against our own firmware, 3 repeats each, same picture at 115200, 460800 and 921600:

| One write of | Bytes received | Wrong bytes |
|---|---|---|
| 128, 256, 320 | all | 0 |
| 512 | 512 | 19 to 32, first at offset 352 to 365 |
| 1024 | 1024 | 39 to 64 |
| 2048 | 2048 | 114 to 159 |
| 1024, 2048 in paced 192-byte chunks | all | 0 |

The count is right and the content is wrong, so it is an overwritten buffer, not lost bytes. It is upstream of the
ESP32 (CH343P, macOS driver or hub chain; not separated). Workaround for flashing: `scripts/esptool_paced.py`
(9 of 9 connects and all later flashes succeeded). For the RCP: keep fewer than about 320 bytes in flight,
counting HDLC escapes. Test on the Home Assistant host and without the hubs.

### 2. The Wi-Fi AGC hunts inside packets

The gain index in each sample word shows AGC jumping between about 41 and 76 every few microseconds during a
strong packet. Test signal: BLE advertising on 2480 MHz (= ch 26), CRC-24 checked offline.

| Gain | BLE packets found | CRC-24 valid |
|---|---|---|
| Forced 60 or 64, single-bank burst | 6 | 6 |
| Forced 60 or 64, live two-bank loop | 4 | 4 |
| AGC, live two-bank loop | 6 | 2 |

Small samples. Bursts without a BLE access address (probably Wi-Fi) are not counted.

Forced gain: accepted for index 0 to 82. From 60 to 82 the noise rises about 0.9 dB per index, so little
sensitivity is lost at 60 [inferred]. Below 60 the table is not monotonic. Default is now 64.

### 3. DC offset at the channel centre

The driver does not recalibrate DC per channel. At AGC idle gain (about 76) it is 19 to 98 LSB depending on
channel; at gain 64 on ch 13 about 22 LSB, against 4.6 LSB for the real frames below.

[synthetic] 200 frames, amplitude 30 LSB, 12 dB SNR, DC 60 LSB: **0 decoded without DC removal, 199 with it.**

Fix: running mean per gain index, subtracted from the chip integrals.

### 4. Stale words at every bank switch

The reference assumes the switch happens on the block boundary. It lands about 2.5 samples later (max 5), so
each 64 us block starts with stale words. That is small for the decoder, but it broke anything that reads the
first word (gain, DC estimate). Fix: mark the bank tail with sentinels, recover the late samples and patch
them in. No inconsistent split in 1.0e7 blocks (long sweep).

**Consequence:** an earlier 40 s/channel sweep ran before this fix, with DC removal silently inactive. It heard
nothing on any channel, including ch 13 where there is a network. It is not evidence of silence.

## Real-time cost

Budget 15,360 cycles per 64 us block. Live noise input unless stated.

| Configuration | Average | Max | Misses |
|---|---|---|---|
| Reference receiver, decoder in IRAM | 10,280 | 11,961 | 0 |
| Same, decoder in flash (as in the reference) | 10,277 | **19,060** | 0 |
| Improved (DC, seam, fixed gain), IRAM | 11,700 | 13,265 | 0 |
| Improved, decoder in flash | 11,714 | **17,954** | 0 |
| All samples + DC, before the seam fix | 14,450 | 16,252 | 0 |
| All samples + DC + seam | 15,773 | 19,766 | **every window** |

- Decoder hot path is in IRAM: `feed 0x40377948`, `consume 0x40376eb4`, `listen` 0x4037xxxx. In flash,
  the average is the same but cold-cache blocks exceed the budget.
- Bank-switch lag: max 5 samples (0.3 us) in normal use; up to 155 samples when all samples are used.
- Gap between windows: 22 us (reference, 11.5 ms windows), 171 us average and 192 us max (improved, 100 ms
  windows; 0.17 %). The reference's larger gaps came from its work between windows.
- RX/TX turnaround without retune, including the 25 us settle: to TX 72 to 90 us, to RX 66 to 81 us (n = 10).

## Memory

`idf.py size` DIRAM 130,742 bytes = `.bss` 66,528 + `.data` 19,359 + IRAM text 44,855. The window up to the
radio banks (0x3FCB0000) is 163,840 bytes: **`_bss_end` 0x3FCA7F80, so 32,896 bytes are free**. A separate 16 KiB of
IRAM (16 KiB instruction cache) is full. 40 KiB of `.bss` is the TX symbol table, 8 KiB is test-only noise.
Free heap with everything running: 90,100 bytes, largest block 36,864.

## What is on the air

Energy, forced gain 60, 60 bursts of 1 ms per channel, dB re 1 LSB^2, DC removed. Uncalibrated, relative only.

| ch | mean | max 128 us | ch | mean | max 128 us |
|---|---|---|---|---|---|
| 11 | 6.5 | 18.3 | 19 | 5.9 | 18.2 |
| 12 | 13.5 | 24.4 | 20 | 5.2 | 16.6 |
| 13 | 10.8 | 24.8 | 21 | 5.2 | 17.2 |
| 14 | 7.9 | 23.1 | 22 | 5.7 | 18.8 |
| 15 | 19.9 | 36.7 | 23 | 5.5 | 17.4 |
| 16 | 7.9 | 24.4 | 24 | 5.4 | 18.2 |
| 17 | 12.5 | 22.6 | 25 | 6.5 | 24.5 |
| 18 | 9.2 | 20.2 | 26 | 19.4 | 41.8 |

Channels 19 to 24 are the quietest. Ch 15 (near BLE 2426 MHz) and 26 (BLE 2480 MHz) see BLE advertising;
11 to 17 look like Wi-Fi [inferred].

**802.15.4 traffic, improved receiver, 40 s per channel: only ch 13.** The other 15 channels gave zero SFDs. That
does not exclude weak or rarely transmitting networks.

The ch 13 traffic is an unrelated Zigbee network nearby (identifiers withheld); only its coordinator was heard.
Third-party frame contents and the raw recordings were removed before publication, so the counts and the
[offline] results for this source cannot be re-derived from the repository.

## RX quality on that source

About 5 minutes each, one after the other, so fading is not controlled. MAC sequence numbers show what was sent.

| | Improved | Reference settings |
|---|---|---|
| Sent (sequence numbers) | 39 (134 to 172) | at least 18 up to the last frame heard; expected about 40 [inferred] |
| SFD detected | 29 | 11 |
| Valid FCS | **15 (38 %)** | **2** |
| Bad FCS | 13 | 7 |

### What limits RX [offline]

Eight SFD-triggered recordings (not published), analysed with `scripts/iq_analyze.py`:

- Amplitude 4.2 to 5.0 LSB at gain 64: below the 16 MHz-wide noise, about 4 dB above the noise in 2 MHz.
- Carrier offset +81 kHz (33 ppm, both crystals together).

| Chip integrator, same recordings | Mean chip errors per symbol |
|---|---|
| Reference: every other sample | 4.2 |
| All 8 samples | 1.6 |
| All 8 samples, carrier offset removed | 1.3 |

[synthetic] 20-byte frames, zero offset, SNR in 2 MHz:

| SNR | Every other sample | All samples |
|---|---|---|
| 9 dB | 198/200 | 49/50 |
| 6 dB | 123/200 | 195/200 |
| 3 dB | 0/50 | 118/200 |

So using all samples is worth about 3 dB and is the first thing to do. It does not fit the budget in scalar C++.
Suggested: S3 vector instructions for the integrators, then carrier-offset correction from the preamble, then
soft decisions.

The `pwr` field of `F` lines is wideband and includes noise (before the last fix also DC). It is not an RSSI.

## Transmit

Channel 13 only, 10 Beacon Requests, gain step 7, one per second. Nothing else was transmitted.

- 6 beacons came back from the coordinator, 4 with valid FCS, with consecutive sequence numbers 83 to 88.
- About 11 minutes of logged listening on ch 13 beforehand contained no decoded beacon.
- So a real Zigbee radio decoded at least 6 of 10 of our frames.
- Beacon content withheld (third-party network).

## Not done

- No ACK transmission or ACK timing; no absolute power, sensitivity or spectrum measurement.
- No long soak; longest single run about 11 minutes.
- PLL tracking is off, so drift with temperature is untested.
- RX not compared against a known-good sniffer.
- LCD effect on RX not tested (LCD unused).

## Reproduce

```sh
. scripts/env.sh
scripts/fetch-deps.sh
(cd firmware/bringup && idf.py build)
scripts/flash.sh firmware/bringup            # not idf.py flash, see problem 1
C=scripts/serial_capture.py
python $C --reset --delay 1.5 -t 15  -s "tunes@.1" --until "ok tunes"
python $C -t 90  -s "gain 60@.1" -s "scan 60@.1" --until "ok scan"
python $C -t 700 -o sweep.log --reset --delay 1.5 -s "bad 1@.1" -s "sweep 40000 1@1" --until "ok sweep"
python scripts/decode_frames.py sweep.log
python $C -t 316 -o a.log --reset --delay 1.5 -s "bad 1@.1" -s "ch 13@.1" -s "run 1@305" -s "stats 1@.1" --until "ok stats"
#   reference receiver: add  -s "improved 0@.1"  first
python $C -t 60  -s "self 200 20 6@.1" --until "ok self"        # frames, length, SNR dB, [kHz, amplitude, DC]
python $C -t 70  -o iq.log -s "ch 13@.1" -s "sdump 60@.1" --until "ok sdump"
python $C -t 40  -s "ch 26@.1" -s "gain 60@.1" -s "ldump 38@.1" -o ble.log --until "ok ldump"; python scripts/ble_check.py ble.log
python scripts/uart_rxtest.py
# transmits, at most 20 per channel per boot, gain step 0..7:
python $C -t 40  -s "ch 13@.1" -s "br 7 10 1000@.1" --until "ok br"
# flash-resident decoder: idf.py -B DIR/build -DSDKCONFIG=DIR/sdkconfig -DHOT_IN_FLASH=1 build; scripts/flash.sh DIR
```

Serial excerpts (third-party frame contents removed):

```
tune ch=13 2415 MHz err=0 time=3898 us
F t=91645770 ch=13 len=50 q=282 pol=0 pwr=26.4dB gain=64 crc=ok <redacted>
STAT ch=13 gain=64 windows=3045 blocks=4756290 lag=5 cost_max=13265 cost_avg=11698/15360 misses=0 sync=25939
     sfd=29 badlen=1 badcrc=13 valid=15 acks=0 dropped=0 gap_avg=171us gap_max=192us seam=11648703/0
BR ch=13 seq=73 gain=7 ok=1 total=975us to_tx=84us to_rx=77us
  beacon <redacted>
```
