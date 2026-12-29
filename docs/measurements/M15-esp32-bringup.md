# M15: radio bring-up on the original ESP32 (ESP32-DevKitC-V4)

Date: 2026-12-27 (receive) and 2026-12-28 (transmit, three further leads, other projects' reports, the
stepped tone generator). All numbers measured on the board unless labelled
**[calculated]** or **[inferred]**. Everything of the first day is receive only: the transmit chain was never
switched on. The transmit tests of the second day are the section "Transmit" before "Not shown".

Firmware: `firmware/bringup_esp32` (uncommitted working tree on top of `9a236b4`), ESP-IDF 6.1.1. It does
not link the S3 radio driver; it drives the capture registers itself, following upstream esp-sdr `18edfec`.
Demodulator: `zb_phy` unchanged, default build (4 taps, 2 search phases, `-O3`).
Background and register sources: [research/09](../research/09-esp32-wroom-32e.md).

Two sessions on the same day. The console output of the first was not saved; its numbers were copied from
the screen. The second ("Later the same day", below) was logged: [`logs/m15/`](logs/m15/), with the lines
about other networks' frames removed.

**Added on 2026-12-29:** the ESP32-S3 boards of the second day are of the type ESP32-S3-DevKit N16R8, not the Waveshare
ESP32-S3-LCD-1.28. The receiver is the one whose hardware address ends in 36bc. S3 figures quoted from M4a and M4b are from the
Waveshare board.

## Verdict

- **Reception works, continuously.** The capture engine runs as an endless ring at 16 MS/s, and its two
  32 KiB memory halves can be swapped under it without losing a sample. Zigbee frames from networks in the
  neighbourhood were demodulated on the chip with a valid FCS.
- **A playback engine exists** where the S2 and S3 register layout predicts it, although no vendor code for
  this chip uses it. Shown by timing only. Whether its samples reach the antenna is **not shown**: that needs
  a transmission.
- **The processor is the tight spot.** With the default demodulator the receive loop needs 87 % of a block's
  duration on average (S3: 78 %). It falls behind during frames, and a frame end reached the callback up to
  198 us late. With one search phase in place of two it needs 68 %, and frame ends arrive 22 to 82 us late
  (about 400 frames). The S3 reports them after 20 to 27 us.
- **The place is busy.** Zigbee frames were received on 11 of the 16 channels. Channels 13, 14, 15, 17 and 18
  stayed silent for 80 s each.
- **Transmit: the front end works, the playback engine does not reach it.** With a second board as
  receiver: the vendor's own tone generator and the carrier leak are received when the transmit chain is
  switched on at the lowest gain. Nothing that the playback engine plays is received, in any of about 30
  configurations tried. Through that engine the chip cannot send a frame.
- **Three further leads, same result** ("Three further leads" below). The engine does walk through the
  capture memory, and an analog loop on the chip itself shows the vendor's tone at 41 dB and the engine's
  tone not at all, with every setting tried. No lead from the vendor code is left but one, which was not
  agreed.
- **Reception of a known transmitter:** 998 and 998 acknowledgement frames in two runs of 20 s, of about
  999 sent in each [calculated], none with a bad FCS. One distance, one level.
- **What other projects report** was checked the same evening: four fixes known from the S3 change
  nothing in the loop. Two transmit paths that avoid the engine are reported for this chip; they are
  assessed on paper only.
- **It transmits after all, by another path** ("Transmitting with the stepped tone generator"): the
  processor steps the vendor's tone generator once per chip. Through the on-chip loop 5,000 of 5,000
  frames decoded; on air at the lowest gain an ESP32-S3 with the gateway firmware received 497 of 500, and
  it counted 1,185 of 1,200 acknowledgements, which start 192 us after the frame end.
- **Not done:** sensitivity, and an error rate at more than one level.

## Setup

| Item | Value |
|---|---|
| Board | ESP32-DevKitC-V4, ESP32-WROOM-32E: ESP32-D0WD-V3 rev v3.0, 40 MHz crystal, 4 MB flash, DIO 40 MHz |
| USB bridge | CP2102N, USB ID 10C4:EA60, Apple's built-in macOS driver |
| Flashing | `idf.py -b 460800 flash`, 6 of 6 times over the day without error (690 KiB image in 11 s). No pacing tool used |
| Reset on port open | Yes, every time, with DTR and RTS set low before opening (pyserial) |
| Radio setup | Wi-Fi driver started without a mode, promiscuous, as upstream. Tune: `set_chanfreq(2412)`, then `rom_set_rf_freq_offset` to the 802.15.4 channel |
| Heap after start | 156 KiB free, largest block 94 KiB, with the 64 KiB capture area reserved |
| Fixed gain | index 64 of 0 to 72 (the S3's value; no sweep was run here) |

## Capture engine

Registers as in [research/09](../research/09-esp32-wroom-32e.md), section 2.

**Snapshots.** 16,380 samples:

| Rate setting | Time until "done" | Rate [calculated] |
|---|---|---|
| bit 16 | 1,024 to 1,029 us | 16 MS/s |
| bit 15 | 411 us | 40 MS/s |
| neither | 206 us | 80 MS/s |

**Word format.** `0x23c01809`: bits 19:10 and 9:0 hold I and Q as on the S3, bits 27:20 the gain index. Two
differences from the S3:

- Bits 31:28 are `2` in most words (16,178 of 16,380 in one snapshot with automatic gain; all of them in three
  others). The S3 leaves them 0. The demodulator ignores them.
- With a forced gain of 64 the gain field read 64 in most words and 192 in some (range seen: 64 to 192).
  [inferred] Bit 27 is a flag, not part of the index.

**Memory.** Sentinels in both halves, then one snapshot per `MAC_DUMP_MODE` value:

| Value | Words written at `0x3ffe8000` | at `0x3fff0000` |
|---|---|---|
| 0 | 0 | 0 |
| 1 | 0 | 8,192 |
| 2 | 8,192 | 0 |
| 3 | 8,192 | 8,188 |

In all four cases the engine reported done with an index of 16,380 after 1,025 us. With one half selected,
the second 8,192 samples overwrite the first.

**Ring.** With bit 17 set and no trigger pulse the index wraps for as long as it was watched, and "done"
never appears:

| Run | Wraps | Samples per second [calculated] |
|---|---|---|
| 5 ms, count 16,383, both halves | 4 | 15.97 M |
| 20 ms, count 8,192, one half | 39 | 15.98 M |

- The ring is as long as the count field says: with 8,191 the last word of the half stays untouched, with
  8,192 it is written.
- With a trigger pulse (bit 19) in ring mode the engine stops after 2 samples with "done" set.

**Swapping halves under a running ring.** Start in one mode, switch `MAC_DUMP_MODE` after a wait, stop:

| Start, then | Index read before / after the switch | First half selected holds | Second holds |
|---|---|---|---|
| 2, then 1 | 4,863 / 4,931 | positions 0 to 4,929 | 4,930 to 8,191 |
| 1, then 2 | 4,863 / 4,931 | 0 to 4,929 | 4,930 to 6,598 |
| 2, then 1, ring 8,192 | 1,663 / 1,731 | 0 to 1,729 | 1,730 to 6,598 |
| 3, then 1 | 3,263 / 3,331 | 0 to 3,329 | 3,330 to 6,598 |
| 2, then 0 | 3,263 / 3,331 | 0 to 3,329 | nothing |

The index runs on, and each sample lands at its ring position in whichever half is selected at that moment.
This is what the S3 loop relies on with its banks. A half holds 8,192 samples, 512 us; an S3 bank 1,024 us.

**Reading memory the engine owns** does not work. 16 words read just behind the index, then again after the
engine was stopped: 0 of 16 equal in 4 of 4 runs that captured. The live read returned the old sentinel
(3 runs) or other values (1 run).

## Playback engine at `0x60033d98`

No transmission: the transmit chain stayed off, the memory held zeros.

**Which bits exist.** Write, read back, restore:

| Register | Wrote `0x002abfff` | Wrote `0x00154000` | Before |
|---|---|---|---|
| `0x60033d98` | `0x0028bfff` | `0x00100000` | 0 |
| `0x60033d9c` | 0 | 0 | 0 |
| `0x60033da0`, `a4`, `a8` | unchanged | unchanged | `0x11766`, `0x8c8`, `0x8c1` |

Bits 13:0, 15, 19, 20 and 21 hold a value; 14, 16, 17 and 18 do not. Bits 22 to 27 were not tried. That is
the layout the vendor's `dactrig` writes on the S2 and S3: count in 13:0, rate in 15, bit 19, a field from
bit 20 up.

**Does it run?** Count written, bit 31 set, time until bit 18:

| Count | Bit 15 | Time | Samples per second [calculated] |
|---|---|---|---|
| 16,383 | 0 | 413.8 us | 39.6 M |
| 8,191 | 0 | 209.0 us (one run 216.9) | 39.2 M |
| 4,095 | 0 | 106.5 us | 38.5 M |
| 16,383 | 1 | 209.0 us | 78.4 M |
| 8,191 | 1 | 106.7 us | 76.8 M |
| 4,095 | 1 | 55.5 us | 73.8 M |

The times follow count / 40 MS/s and count / 80 MS/s with about 4 us of fixed overhead, as on the S3.

- With bit 19 set (three runs) "done" did not come within 10 ms.
- `MAC_DUMP_MODE` 0, 1 and 3 gave the same time. Which memory the engine reads in each is **not known**.
- `0x60033d9c` read 0 before, 100 us into and after every run. If it is an index, it was not seen moving.

## Demodulator cost on the LX6

`zb_demod_feed` on freshly captured samples, interrupts masked, channel 15, 64 snapshots each:

| Block | Average | Maximum | Blocks longer than they last |
|---|---|---|---|
| 1,024 samples (lasts 15,360 cycles) | 12,247 | 15,988 | 9 of 960 |
| 256 samples (lasts 3,840) | 3,202 | 8,597 | 70 of 4,032 |

The S3 needs 11,440 on average for the same build ([M4a](M4a-demod-on-chip.md)). The ESP32 is 7 % slower
here, less than the 19 % the CoreMark figures suggested.

## Continuous receive

The S3 loop of `sdr_rt.c` ported to the two halves: ring of 8,192, blocks of 1,024 samples, 256 once a frame
length is known, sentinels to find the exact switch point. It ran on core 1 with interrupts masked.

| Channel | Filter | Time | Samples per second | Bad seams | Stalls | Late blocks | Largest lag | Loop average / maximum (cycles) |
|---|---|---|---|---|---|---|---|---|
| 26 | calibrated | 1 s | 15.9991 M | 0 | 0 | 1,875 of 15,609 | 1,225 | 13,368 / 45,941 |
| 26 | calibrated | 5 s | 15.9999 M | 0 | 0 | 9,793 of 78,107 | 3,433 | 13,353 / 68,649 |
| 26 | narrowest | 5 s | 15.9998 M | 0 | 0 | 9,846 of 78,073 | 3,793 | 13,311 / 73,706 |
| 15 | narrowest | 5 s | 15.9998 M | 0 | 0 | 9,424 of 77,978 | 711 | 13,646 / 25,060 |
| 20 | narrowest | 5 s | 15.9998 M | 0 | 0 | 9,603 of 78,476 | 3,057 | 13,425 / 70,102 |

"Late": more than 48 samples had arrived beyond the planned end of the block. "Lag" is in samples.

- No sample was lost in any run: no bad seam, no stall, and the sample count matches the clock.
- About 12 % of the blocks are late, against 0.8 % of blocks longer than they last on the S3. The loop
  averages 13,350 to 13,650 of 15,360 cycles, of which the demodulator takes about 12,550.
- The largest lag, 3,793 samples, is 46 % of the ring. At 8,192 the ring would overrun. The large maxima
  appeared only in runs with frames; a late block is followed by a longer one, so they are catching up, not
  a single stall [inferred].
- The S3 was not run side by side today; its figures are from M4a and M4b.

**Frames.** Sent by networks in the neighbourhood, not by us. Contents were not recorded.

| Channel | Filter | Time | Start delimiters | Valid FCS | Bad FCS | Aborted |
|---|---|---|---|---|---|---|
| 26 | calibrated | 5 s | 8 | 6 | 1 | 1 |
| 26 | narrowest | 5 s | 1 | 1 | 0 | 0 |
| 15 | narrowest | 5 s | 0 | – | – | – |
| 20 | narrowest | 5 s | 20 | 14 | 6 | 0 |

- Lengths from 5 (acknowledgements) to 70 octets with a valid FCS; chip errors from 0 to 9 of 31 per symbol.
- These are single runs of unknown senders at unknown distances. They show that the receiver works, not how
  well. No error rate can be stated.
- The two channel 26 runs differ in the filter setting and in what happened to be on air. They say nothing
  about the filter.

**Frame end to callback.** How far the capture had moved past the frame end when the demodulator reported it:

| Run | Frames | Minimum | Average | Maximum |
|---|---|---|---|---|
| Channel 26, 5 s | 7 | 24 us | 106 us | 198 us |
| Channel 20, 5 s | 20 | 27 us | 43 us | 99 us |

On the S3 this is 20 to 27 us (M4a). An acknowledgement must start 192 us after the frame end, and the front
end needs time to turn around. With these delays most acknowledgements would be late.

## Energy

Snapshots at gain 64, calibrated filter, 32 per channel, dB relative to 1 LSB². "Wide" is all 16 MHz,
"narrow" an 8-sample average (first null at 2 MHz either side).

| Channel | Wide | Narrow | Strongest snapshot, narrow | Clipped samples of 524,160 |
|---|---|---|---|---|
| 11 | 40.6 | 28.3 | 39.1 | 4,083 |
| 12 | 32.8 | 23.1 | 27.3 | 0 |
| 13 | 40.0 | 27.0 | 36.6 | 1,749 |
| 14 | 39.3 | 24.9 | 31.4 | 3,022 |
| 15 | 37.4 | 31.7 | 46.3 | 2,084 |
| 16 | 39.6 | 23.3 | 29.2 | 3,111 |
| 17 | 38.9 | 26.7 | 33.6 | 1,521 |
| 18 | 41.8 | 27.2 | 38.8 | 4,395 |
| 19 | 42.6 | 33.6 | 47.5 | 6,814 |
| 20 | 46.3 | 38.2 | 47.3 | 19,551 |
| 21 | 40.8 | 35.0 | 49.8 | 5,228 |
| 22 | 45.2 | 32.9 | 44.1 | 13,961 |
| 23 | 41.0 | 29.5 | 40.3 | 2,874 |
| 24 | 40.6 | 25.4 | 30.4 | 1,723 |
| 25 | 36.0 | 25.6 | 32.8 | 408 |
| 26 | 34.1 | 26.3 | 32.6 | 0 |

- One pass, about 0.3 s per channel. It is a picture of that moment.
- Samples clip on most channels at this gain. The band is busy here, and gain 64 was chosen for another
  board in another place. A sweep is needed.
- The DC offset moves with the channel, from (-21, 8) LSB on channel 11 to (-42, -41) on channel 26. On the
  S3 it was within a few LSB. The demodulator removes DC itself; the energy measurement of the RCP firmware
  would have to as well.

## Later the same day

Same board, same place, default settings unless stated: gain 64, calibrated filter, short blocks.

### Frames per channel

`listen 20000 1 1` on each channel, 20 s, default demodulator. Frames of other networks; nothing recorded
but the counts.

| Channel | Start delimiters | Valid FCS | Bad FCS | Clipped of 1.33 M sampled |
|---|---|---|---|---|
| 11 | 6 | 3 | 3 | 5,097 |
| 12 | 0 | 0 | 0 | 4,126 |
| 13 | 0 | 0 | 0 | 2,248 |
| 14 | 0 | 0 | 0 | 5,147 |
| 15 | 0 | 0 | 0 | 7,408 |
| 16 | 1 | 1 | 0 | 5,793 |
| 17 | 0 | 0 | 0 | 4,599 |
| 18 | 0 | 0 | 0 | 2,481 |
| 19 | 51 | 50 | 1 | 9,643 |
| 20 | 64 | 60 | 3 | 18,252 |
| 21 | 191 | 178 | 13 | 22,185 |
| 22 | 61 | 55 | 6 | 18,446 |
| 23 | 80 | 75 | 5 | 6,675 |
| 24 | 17 | 12 | 5 | 2,016 |
| 25 | 57 | 55 | 2 | 4,581 |
| 26 | 6 | 1 | 5 | 4,504 |

- Channel 12, 60 s before this table: one frame with a valid FCS (13 octets, 5.7 chip errors per symbol) in
  the second of three 20 s runs, none in the others. With the table that is 1 frame in 80 s.
- Channels 13, 14, 15, 17 and 18, another 60 s each after the table: no start delimiter in any of the
  15 runs.
- Preamble locks without a start delimiter: 8,200 to 10,700 per 20 s on most channels, about 2,300 on
  channel 14 in all three runs, 3,300 on 24 and 26. Not explained.
- In all 34 runs of 20 s: no bad seam, no stall, 16.0000 MS/s.

### Gain sweep

On channel 15, which had no frames, 32 snapshots per step, calibrated filter. "Quietest" is the snapshot
with the least power: traffic and Wi-Fi bursts only ever add. dB relative to 1 LSB².

| Gain index | Wide, quietest | Narrow, quietest | Mean DC (I, Q) | Clipped samples of 524,160 |
|---|---|---|---|---|
| 0 | 4.1 | -4.2 | -1, -2 | 0 |
| 20 | 7.0 | -1.7 | 0, -3 | 0 |
| 36 | 7.2 | -1.6 | -1, -3 | 0 |
| 40 | 10.1 | 0.9 | -3, -3 | 1,078 |
| 48 | 15.1 | 5.7 | -4, -3 | 0 |
| 56 | 22.5 | 13.2 | -11, -4 | 0 |
| 60 | 26.4 | 17.1 | -16, -8 | 0 |
| 64 | 30.2 | 20.9 | -21, -14 | 5,187 |
| 68 | 34.3 | 25.0 | -41, -20 | 2,790 |
| 72 | 37.8 | 28.6 | -61, -33 | 4,060 |

- Up to index 36 the noise does not follow the gain: the converter's own noise dominates. From 40 to 72 it
  rises 27.7 dB over 32 steps, 0.87 dB per index. The S3 gave 0.9.
- At 64 the noise is 30 dB, 32 LSB rms, and 24 dB below full scale [calculated]. The clipped samples come
  from bursts in some snapshots, not from noise: their number does not follow the gain.
- The DC offset grows with the gain and is not small against the noise: 25 LSB against 32 at index 64.
- With the narrowest filter the same sweep gives 27.6 dB wide and 19.8 dB narrow at 64: 2.6 dB and 1.1 dB
  less. The analog filter does reduce what reaches the converter; how much it helps reception was not measured.
- The gain field of the samples showed the index, or the index plus 128, at every step from 8 up.

**First attempt, not usable.**

Noise per gain index on channel 26, 8 snapshots each. The values do not rise steadily (index 28: 21.7 dB,
32: 12.9 dB, 36: 10.0 dB, 48: 38.2 dB, 52: 27.3 dB), because frames and Wi-Fi bursts fell into some
snapshots. It reported means only.

### One search phase

Build with `-DDEMOD_DEFS="ZB_DEMOD_SEARCH_PHASES=1"`.

| | Two phases (default) | One phase |
|---|---|---|
| `zb_demod_feed`, 1,024 samples, average / maximum (960 blocks) | 12,247 / 15,988 | 9,148 / 15,013 |
| Same, 256 samples (4,032 blocks) | 3,202 / 8,597 | 2,439 / 6,766 |
| Receive loop, average per block (20 s runs) | 13,350 to 13,650 | 10,330 to 10,490 |
| Blocks late by more than 48 samples | 12 % | 4.5 to 5.8 % |
| Largest lag, runs with frames | 3,057 to 3,793 | 634 to 779 |

Frame end to callback with one phase, short blocks on:

| Channel | Frames | Minimum | Average | Maximum |
|---|---|---|---|---|
| 21 | 149 | 23 us | 38 us | 82 us |
| 20 | 58 | 23 us | 37 us | 65 us |
| 21 | 136 | 22 us | 34 us | 74 us |
| 21 | 144 | 22 us | 34 us | 68 us |

With 1,024-sample blocks throughout (channel 21, 218 frames): 44 / 59 / 75 us.

- The loop's own statistics, taken in every 16th block, cost up to 8,400 cycles there. That is the
  bring-up's instrumentation and explains most of the late blocks that remain: 6.2 % of the blocks took
  longer than they last, and 1 in 16 is 6.25 %. In the last two rows of the table they are skipped inside a
  frame. A product loop would measure energy there instead, which costs 900 to 1,800 cycles on the S3.
- Valid FCS in these runs: 127 of 149, 53 of 58, 123 of 136, 131 of 144, and 206 of 218 with long blocks.
  Unknown senders; the default build was not run on the same frames.

## Transmit (2026-12-28)

Channel 18 (2440 MHz), agreed by the owner of the boards, lowest gain pair (`pa` 0, `bb` 0) throughout.
Receiver: an ESP32-S3 board (rev v0.2, CH343 bridge) on the same host, said to be about half a metre away;
the distance was not measured. The ESP32 was on a port of the host itself.

**Before each of the two sessions:** 60 s of listening on channel 18 with both boards at once: no start
delimiter in 3 x 20 s on the ESP32 ([log](logs/m15/run11-listen-ch18.log)), 0 frames on the S3.

**Front-end sequence** (`tx_on` in the bring-up firmware, rebuilt from vendor routines,
[research/09](../research/09-esp32-wroom-32e.md) section 3.3): gain table set to the pair, gain index
forced, `rom_pbus_debugmode`, `ram_pbus_xpd_tx_on`, transmit clock on, receive forced off and transmit
forced on. It takes 37 to 41 us including a settle time of 25 us; the way back takes 22 to 30 us.

### What the S3 received

Two detectors. With the RCP firmware 0.2.0-dev: `spinel_probe.py sniff` and the PHY counters (start
delimiters). With `firmware/bringup`: one raw snapshot of 16,380 samples taken while the ESP32 sends a train
of bursts, cut into 2,048-sample segments, power in 7.8 kHz bins (script not in the repository). In that
second detector the strongest of 34 bins around the expected frequency lies 8 to 12 dB above the median
reference bin when nothing is sent.

| Sent by the ESP32 | Detector | Result |
|---|---|---|
| Nothing | snapshot | 22 to 23 dB per segment; strongest bin at 1 MHz 9.6 to 10.9 dB over the reference (4 snapshots) |
| Vendor tone generator, 400 us bursts, 7 dB below full scale | snapshot | **received**: 45 dB in the segment, a line 39.4 and 39.5 dB over the reference at -59 kHz (2 of 2) |
| Transmit chain on, playback of zeros | snapshot | a line at -62 kHz, 41 dB in its bin, segments at 28 to 29 dB: **the carrier leak** |
| Playback: 5-octet frames, six variants of the sequence, 20 + 180 frames | sniff, PHY counters | 0 frames, 0 start delimiters |
| Playback: 1 MHz tone, amplitude 230 of 511, four variants of the sequence | snapshot | carrier leak only; at +-1 MHz 8.3 to 11.3 dB over the reference, as with nothing sent |
| The same with the engine started in four other ways (bit 19 held or pulsed, bits 27:20 set) | snapshot | carrier leak only |
| The same with bits 20, 21, 20 and 21, 20 to 27 of the control set | snapshot | carrier leak only |
| The same with `MAC_DUMP_MODE` 0, 1, 2 instead of 3 | snapshot | carrier leak only |
| The same after `force_wifi_mode(1)`; after a reset of the front-end data path (`0x3ff450ec` bits 26:25); with all modem clocks on (`0x3ff000cc`) | snapshot | carrier leak only |
| Playback of a constant word | snapshot | carrier leak only |

Logs: [frames](logs/m15/run12-first-frames.log), [frames, six variants](logs/m15/run13-frames-six-variants.log),
[tone](logs/m15/run14-tone-s3-fft.log), [vendor tone](logs/m15/run15-vendor-tone.log),
[start modes, control bits, memory modes](logs/m15/run16-start-modes-and-memory.log).

- The offset of -59 to -62 kHz between the boards is 24 to 25 ppm at 2440 MHz [calculated].
- **The transmit chain works**, and at the lowest gain it is strong enough: the vendor tone arrives 22 dB
  above the S3's noise in 16 MHz. A frame at that level would be decoded.
- **The playback engine's samples are not in what is transmitted.** A tone, a constant and zeros give the
  same result. The engine reports "done" after the right time in every case (409 us for 16,380 words).
- Two snapshots showed 46 and 51 dB with broad lines 5 to 7 MHz off the centre. They did not repeat with the
  same settings and look like other transmitters in the band [inferred].
- With bit 19 held, the engine reported "done" only when bits 27:20 held 1; with 0, 2, 3, `0xfc` and `0xff`
  it did not within one pass. [inferred] Bit 19 repeats the playback and bits 27:20 count the passes.

### Seen on the ESP32 itself, without the S3

- **The receiver does not come back** after the sequence above. A 2 s receive run right after a burst train
  read (-512, -488) in every sample, all 132,809 sampled words clipped, no preamble lock
  ([log](logs/m15/run12-first-frames.log)). After a reset it worked. The first explanation, that
  `ram_pbus_xpd_tx_on` leaves the four DC-offset registers at mid scale, does not hold: the loop-back test
  of the later section never calls that routine and leaves the receiver in the same state
  ([log](logs/m15/run21-loopback-vendor-tone.log), last lines). Common to both are debug mode and the way
  back to work mode. A retune recovers it; see "The receiver after a debug-mode sequence" below.
- **Capture sources.** The capture control has a source field. Values 0 to 7 all gave what looks like the
  receiver's noise (30.5 to 32.5 dB), with the engine idle and playing, transmit chain off.
- **Byte lanes.** `0x60033dc4` selects which four bytes of a wider bus the capture stores
  ([log](logs/m15/run18-lanes.log)). Bytes 4 to 7 hold a slowly changing value (`0x0001903e`), 8 to 11
  `0x08197bff`, 12 to 15 `0xa6`, 24 to 27 `0x80`, all others up to 63 zero. None was identified.
- **Words that a capture leaves unwritten while the engine plays.** In those lane captures, words 100 to
  107 still held the tone written before, and in a test with the own receiver on
  ([log](logs/m15/run17-own-receiver.log)) 160 of 4,096 words behaved as not written. That log's first
  reading, a shift of the saturated samples caused by our own signal, was wrong. The explanation is in
  "Three further leads": while the engine runs, the capture stores at the engine's address, and the words
  that the engine has passed before the capture starts are skipped. It also means that the source and lane
  captures above, taken with the engine playing, could not have shown the engine's samples: the engine was
  not reading the memory then.
- The engine does not write to memory: sentinels in all 16,384 words survive a run in modes 1, 2 and 3.

### How much was sent

All on channel 18 at the lowest gain pair, in bursts of 0.35 to 0.41 ms: 200 frames, about 900 tone bursts
10 ms apart, and 28 trains of 2,000 bursts 1 ms apart (3 s each, about a quarter of that time on air).
About 23 s on air in total [calculated], over about two hours. The later section added 12 such trains,
about 10 s on air [calculated], and 23 loop runs of under 0.3 ms with transmit forced on and the amplifier
blocks off. No frame of another network was seen on the
channel in the two 60 s checks; the S3's energy scan showed -57 dBm on it before any transmission, which is
Wi-Fi.

### Where that leaves the port

The chip can listen and has a working transmit chain, but no way is known to put our own samples into it.
The vendor code contains none: no library or ROM routine for this chip references `0x60033d98`, and on the
chips that have the vendor's `dactrig` nothing else is set for it either.

Four leads were left from a second reading of the vendor code. Three were followed the same day, next
section. The fourth, playing while the modem transmits a real Wi-Fi frame, occupies a Wi-Fi channel and was
not agreed.

## Three further leads (2026-12-28, later)

Same boards and place. The first two radiate nothing: the transmit chain stays off, or runs with the power
amplifier blocks off. None of the three made the engine's samples appear.

### 1. Which memory the engine uses

- **Timing the processor's reads shows nothing.** 4,096 reads of either half take 20,494 cycles with the
  engines idle, with the playback engine running at 40 or 80 MS/s and with a capture running, at all four
  owner settings, 8 runs each ([log](logs/m15/run19-read-timing.log)). The control with a capture, which
  certainly uses the memory, is the same, so the method cannot tell.
- **Running both engines at once does** ([log](logs/m15/run20-shared-memory.log)). The memory is filled
  with a mark, then the playback engine is started for 16,380 words and the capture for 4,096:

| Owner (`MAC_DUMP_MODE`) | Words changed, lower half | upper half |
|---|---|---|
| 0 | 0 | 0 |
| 1 | 0 | 8,189 (3 to 8,191) |
| 2 | 8,189 (3 to 8,191) | 0 |
| 3 | 8,189 (3 to 8,191) | 8,189 (0 to 8,188) |

- The capture stores **at the playback engine's address and at its rate**: one receive sample per word at
  40 MS/s although the capture was set to 16 MS/s, from the word the engine has reached to its last one. It
  needs only the capture's run bit, no trigger, and goes on after the capture reports "done". With the
  engine set to 2,000 words, words 3 to 2,000 change and nothing after them, although the capture counts on
  to its own end.
- With the capture's run bit clear the engine changes nothing, as found before.
- So the engine addresses this memory: the lower half then the upper with owner 3, one half with owner 1 or
  2 [inferred for reading: only the address was observed, through the capture's writes]. The transmit tests
  above used owner 3 and tried 0, 1 and 2. Memory selection is not what is missing.
- Capture and playback cannot be used together: the memory has one address for both.

### 2. A loop on the chip, power amplifier off

Front end in debug mode with these block values: receive RF block (0,1) 0, baseband block (1,1) `0x1f9`
(transmit and receive baseband on together, the value of the ROM's `rom_set_loopback_gain`), baseband gain
(1,2) `0x20`, power amplifier blocks (4,1) and (5,1) 0. Transmit not forced on in the front-end control.
Source for comparison: the vendor's tone generator at step 64, 7 dB below full scale. Powers are in the
units of the capture words, DC removed ([log](logs/m15/run21-loopback-vendor-tone.log)).

| Loop-back switch (`rom_loopback_mode_en`) | (0,1) | (1,2) | Vendor tone at the own receiver |
|---|---|---|---|
| off | 0 | 0 | 35.3 dB at -2.5 MHz |
| off | 0 | `0x20` | 41.3 dB at -2.5 MHz; 2.4 dB in all without the tone |
| on | 0 | 0, `0x20`, `0x60` | -11.6, -6.2, -2.7 dB |
| on | `0x184` (receive on) | `0x20` | 16.6 dB at +2.5 MHz |

- Step 64 gives 2.5 MHz, so one step is 39 kHz [calculated: 40 MHz / 1,024].
- The strong path is the one with the switch off. [inferred] It is a baseband path inside the chip; the
  switch selects the path through the mixers instead, which is weak with the amplifier off. The row with the
  receive RF block on was run once and not used again, since it may involve the antenna.

The capture cannot observe the engine (lead 1), so two other observers were used.

**The first words stored.** The engine plays a 2.5 MHz tone for 50 us, then the capture's run bit is set:
from that moment the memory is written at the engine's address, and what is still on its way through the
transmit and receive path is the first thing stored. With the vendor's tone switched off one register write
after the run bit, the tone was seen dying out over 6 to 8 words in one run of two
([log](logs/m15/run22-loopback-first-words.log)); the moment at which the run bit takes effect varies by
about 30 words between runs.

**The front end's estimator.** The vendor's calibration measures the receive level with a block of the
front end (`0x3ff4607c`, results from `0x3ff460dc` on; read from the vendor code, not documented). It needs
no memory, so the engine keeps reading while it runs. 4,096 samples take 51 us.

| Source | Estimator, DC removed | First 16 stored words |
|---|---|---|
| Nothing | 2.8, 3.3 dB | – |
| Vendor tone | **41.3, 41.3, 41.3 dB** | 41.3 dB |
| Engine, zeros | 3.2, 3.3, 2.8 dB | -3.3, 2.2, 2.3 dB |
| Engine, 2.5 MHz tone, amplitude 230 of 511 | **3.2, 3.2 dB** | -2.8, 1.8, 2.9 dB |
| The same, started with bit 19, 20, 21, 20 to 27 of the control | 2.5 to 3.1 dB | -3.4 to -0.8 dB |
| The same with bits 13:12 of the front-end control set | 3.0 dB | -3.2 dB |
| The same with one front-end bit changed (list below) | 0.4 to 2.8 dB | -3.8 to -0.5 dB |
| The same with the first four changed together | 0.3 dB | 2.0 dB |
| Vendor tone with those four changed | 41.1 dB | 41.2 dB |

Logs: [first words](logs/m15/run22-loopback-first-words.log), [estimator](logs/m15/run23-loopback-estimator.log).
The first-word figures move by a few dB between runs because the samples toggle between two or three
values; the listed samples show no tone in any engine run.

Front-end bits, each a setting that the S2 and S3 vendor code makes and this chip's never does; the read-back
during the run showed the new value in every case but the last:

| Register | Change | At rest |
|---|---|---|
| `0x3ff450ec` bit 27 (the DAC rate on the S2 and S3) | 1 | `0xa7000040` |
| `0x3ff450dc` bit 29 | 1 | `0xd85b1ffe` |
| `0x3ff450f4` bit 8 | 0 | `0x00000300` |
| `0x3ff450cc` bit 22 ("dpd_bypass" in the test firmware) | 0; it is 1 at rest | `0x004fffff` |
| `0x3ff4609c` bit 27 | 1 | `0x76ffdfff` |
| `0x3ff46090` bits 12:9 | `0xd`; the bits did not hold | `0x00000020` |

Clearing `0x3ff450ec` bits 26:25 during the run gives all-zero samples: that is the reset of the data path.

### 3. The same with transmit forced on, and on air

Before it, 60 s of listening on channel 18 with both boards: no start delimiter on the ESP32, no frame on
the S3 ([log](logs/m15/run24-listen-ch18.log)).

**In the loop, transmit forced on in the front-end control** (bits 11:10 = 3), amplifier blocks still off,
channel 18 ([log](logs/m15/run25-loopback-transmit-forced.log)):

| Source | Estimator, DC removed |
|---|---|
| Nothing | -0.5 dB |
| Vendor tone | 41.3, 41.1 dB |
| Engine, zeros | 1.0, 1.3, 0.7 dB |
| Engine, tone | 1.0, 1.4 dB |
| Engine, tone, the four start variants | 0.6 to 1.0 dB |
| Engine, tone, bits 13:12 set | 0.9 dB |
| Engine, tone, each front-end bit, and the first four together | 0.8 to 2.0 dB |

**On air**, lowest gain pair, playback of a 1 MHz tone in trains of 2,000 bursts, received by the S3 as in
"Transmit" above, 2 snapshots each ([log](logs/m15/run26-s3-front-end-bits.log)):

| Sent | Strongest bin near +-1 MHz over the reference |
|---|---|
| Nothing | 10.1, 8.4 dB |
| Vendor tone (line near the carrier) | 38.3 dB in 1 of 2 snapshots, 40.6 dB in 1 of 3 |
| Playback tone, no change | 9.0, 10.8 dB |
| Each of the six front-end bits, debug-mode sequence | 8.4 to 12.2 dB |
| `0x3ff4609c` bit 27 with the work-mode sequence, the state in which the S3 plays | 10.6, 9.2 dB |
| The first four together, both sequences | 9.3 to 10.8 dB |

- In several snapshots no burst was caught at all (segment power 22 to 23 dB, the noise), also with the
  vendor tone. The on-air rows are therefore weaker evidence than the loop, where every run has its control.
- The registers read inside a burst ([log](logs/m15/run26-s3-front-end-bits.log), line `tx state`) show
  nothing unexpected: `0x3ff00024` reads `0x10000002`, bit 1 set, which rules out the one explanation that
  a single register could have given.

### Where the three leads leave it

- The engine runs, counts, addresses the capture memory in the way the owner setting says, and reports
  "done" on time. Its samples are not at the converter: a loop on the chip that shows the vendor's tone
  38 dB above its floor shows nothing of the engine's, in 40 runs with transmit off and forced on, four
  ways of starting, and six front-end settings.
- Not excluded: a setting that no vendor code for any of the chips makes, and the fourth lead (the engine's
  path being open only while the modem itself transmits). The loop makes both cheap to test without
  radiating, apart from the Wi-Fi frame itself.
- Without that, **the engine has to be taken as not connected to the converter on this chip**. Other
  projects report transmit paths on this chip that do not use the engine; see "What other projects report"
  below.

### Receiving a known transmitter

The first 60 s check of this session ran into a self-test of another board of ours, an ESP32-S3 with the
gateway firmware at the same desk, sending 5-octet acknowledgement frames 20 ms apart on channel 18
([log](logs/m15/run24-listen-ch18.log)). Receive gain index 64, default demodulator.

| 20 s run | Start delimiters | Valid FCS | Bad FCS |
|---|---|---|---|
| 1 (the test began during it) | 73 | 73 | 0 |
| 2 | 998 | 998 | 0 |
| 3 | 998 | 998 | 0 |

- The S3 used as sniffer next to it counted 2,123 frames in 42.5 s, which is 999 in 20 s [calculated]. So
  about one frame in a thousand was missed in each full run, and none arrived damaged.
- The frames arrived at the S3 sniffer at -57 to -65 dBm for the most part. It is one level and the
  shortest frame there is; it is not a sensitivity figure.
- Frame end to callback: 433 to 1,095 samples (27 to 68 us).

## What other projects report, checked on the loop (2026-12-28, evening)

A search of public projects on these chips, made for this project by other readers, gave four things to
try and two transmit paths that do not use the playback engine. The sources were not opened for this note;
what they say is given as reported. Nothing below was copied from them.

- No public project plays samples through the engine on this chip. The upstream capture project is receive
  only on it. One project on an older revision of the chip reports the result of this note: the engine
  runs in every owner setting and its samples do not reach the antenna.

### Tried in the loop

Loop and estimator as in "Three further leads", amplifier blocks off
([log](logs/m15/run27-loopback-tone-keying.log)). Floor in this run -1.7 to -2.3 dB, vendor tone 41.3 dB.

| Reported for the S3 | Done here | Engine tone, estimator |
|---|---|---|
| Key the chain with the vendor tone, then clear only the tone generators' enable bits | tone on for 20 us, bit 18 of `0x3ff460b8`, `bc` and `c4` cleared, then the engine | -2.2, -2.3 dB (zeros: -2.1 dB) |
| Control: the same with the tone left on | | 41.3 dB |
| Grant the memory after keying; playback may want another owner value than capture | owner 0, 1, 2, 3 set after the keying; read back while playing as set | -2.0, -2.0, -1.8, -2.2 dB |
| The same without the keying | owner 1, 2, 3 | -2.1, -2.2, -2.1 dB |
| Start variants | one write with the run bit; bit 19 pulsed after the start; bit 19 held, with one and two writes; bit 20 | -2.1, -2.0, -2.1, -1.9, -2.2 dB |
| Transmit clock still on after the tone is stopped | front-end control reads `0x4103c300` in every run: bits 17:16 = 3 | – |
| Samples clip above about 250 of 511 | amplitude was 230 throughout | – |

After a clean 60 s listen on channel 18 the keyed variants were repeated with transmit forced on in the
front-end control (bits 11:10 = 3; front-end control `0x4103cf00`), amplifier blocks off
([log](logs/m15/run29-loopback-tone-keying-transmit-forced.log)): engine tone 1.4 to 2.1 dB in 14 runs,
engine zeros 1.6 and 2.2 dB, vendor tone 41.3 dB. 19 loop runs of under 0.3 ms in all.

- Not testable in the loop: receive forced off (bits 9:8 = 2), which the vendor's transmit routines set.
  The loop needs the converter on. The on-air tests of "Transmit" used that setting.
- **Result: none of the reported fixes makes the engine's samples appear.** Nothing was sent on air for
  this, since the loop showed nothing to confirm.

### The receiver after a debug-mode sequence

- The "saturated" samples are one constant word (`0x5008321c`: I -500, Q -484), 3,248 or more of 4,096
  ([log](logs/m15/run28-receiver-after-loop.log)). That is what the idle converter gives [reported for this
  chip by the upstream project; it fits].
- The front-end control reads the same before and after (`0x0100c000`), as do the other registers that the
  `regs` command prints, the receive gain register and `0x3ff450a8`. Receive is not left forced off.
- **A retune recovers it without a reset** (`ch 18`: the vendor's `set_chanfreq`, the frequency offset, and
  the same work-mode, receive-on and clock calls that the way back already makes). So the missing step is
  in `set_chanfreq` or the frequency setting. The earlier statement "until reset" was wrong: no retune had
  been tried.
- Not tried: `ram_txcal_work_mode()` on the way back, which the other projects on this chip call, and a
  PHY disable and enable cycle.

### Two transmit paths without the engine, on paper

Both are reported as working on air on this chip family by their authors. Neither was tried here.

**A. Stepping the tone generator once per chip.** O-QPSK with half-sine shaping is MSK: a constant
envelope whose frequency is 500 kHz above or below the centre for each 0.5 us chip. The vendor's tone
generator has a frequency word in `0x3ff460b8`; the processor rewrites it every 120 cycles.

| Question | Assessment |
|---|---|
| Does the chain pass the generator's output | Yes, measured here: received by the S3 at the lowest gain 22 dB above its noise, and at 41 dB in the loop |
| Frequency step | One step measured as 39 kHz (step 64 gave 2.5 MHz). 500 kHz is 12.8 steps: 13 steps give 508 kHz, 1.4 degrees too much per chip [calculated]. The sign alternates with the data, so it does not add up over a frame [inferred] |
| Phase continuity at a step | Required. Not measured here; the reported acknowledgements imply it |
| Negative steps | Needed. The field's format is not known here |
| Processor | One core is busy for the whole frame with interrupts masked: 0.35 ms for an acknowledgement, 4.3 ms for the longest frame [calculated]. The receiver is off for that time anyway. The serial interrupt has to live on the other core: at 921600 baud the 128-byte receive FIFO fills in 1.4 ms [calculated] |
| Pacing | One register write (12 cycles reported for this address range) per 120 cycles. Timing by the cycle counter; code and tables in RAM |
| Acknowledgement deadline, 192 us after the frame end | Frame end to callback measured here: 22 to 82 us with one search phase, up to 198 us with two. Transmit chain on: 37 to 41 us. Leaves 70 to 130 us with one search phase, to be filled by waiting; **does not fit with two** |
| Memory | No sample memory needed, so the capture ring can stay as it is and no chaining question arises |
| Level control | Constant envelope: the generator's attenuation field and the gain pair. Not explored beyond the lowest pair |

**B. Writing each sample from the processor.** A register of the front end (`0x3ff450d0`, reported) takes
an I/Q word that goes to the converter and holds until the next write.

| Question | Assessment |
|---|---|
| Rate | Reported: 8 MS/s with 0.7 % of writes late, 10 MS/s not sustained; on air shown at 1 and 4 MS/s for raw words |
| For 2 Mchip/s | 8 MS/s is 4 samples per chip, 30 cycles per sample: the core has no slack. 4 MS/s is 2 samples per chip with a held output, which leaves strong images |
| Gain over A | Arbitrary waveforms and amplitude. 802.15.4 needs neither |
| Deadline, serial interrupt, memory | As for A |

- **View:** for this protocol A is the better fit: a quarter of the writes, no late-write question, exact
  chip timing. B is the fallback if the generator's steps turn out not to be phase continuous.
- **Either can be tested without radiating.** The capture is free when the engine is not used, so the loop
  can store our own frame at 40 MS/s and the project's demodulator can decode it on the same chip.
- The project reported for A is under GPL-3.0-or-later; this project is under AGPL-3.0. Whether to build
  on it or to derive the transmitter from the registers measured here is a decision for the owner.
- With either path the port needs the one-search-phase demodulator, and the transmit part of
  [research/10](../research/10-esp32-port-design.md) (playback from memory, the small ring for
  acknowledgements) would be replaced.

## Transmitting with the stepped tone generator (2026-12-28, night)

Path A of the section before, built after the owner agreed: the playback engine is not used. The processor
rewrites the frequency word of the vendor's tone generator once per 0.5 us chip. Derived from the
measurements below and the ROM routine; no code of another project was used.

**Result: the chip sends 802.15.4 frames, an ESP32-S3 with this project's gateway firmware receives them,
and acknowledgements start 192 us after the frame end.**

### The frequency word

Measured in the loop with the capture, frequency taken from the mean rotation between samples
([log](logs/m15/run30-tone-register.log)):

| | |
|---|---|
| `0x3ff460b8` bits 8:0 | signed, 155.64 kHz per count: 1, 2, 3 give -155.6, -311.4, -467.1 kHz; `0x1ff` and `0x1fd` give +155.7 and +467.1 kHz |
| bit 9 | not part of it: `0x200` gives no tone, `0x3ff` the same as `0x1ff` |
| `0x3ff450a8` bits 1:0 | two finer bits, used when bit 29 of `0x3ff460b8` is set [read from the ROM's `rom_start_tx_tone_step`] |
| One step of the ROM routine | 38.92 kHz: steps 1, 2, 3, 5, 13 give -38.9, -77.9, -116.8, -194.5, -506.1 kHz |
| Negative steps through the ROM routine | no tone: it writes them over the attenuation field. Writing the registers directly works |
| Bits 31:28 written 0, 1, 2, 3, 4, 8 | no change |
| Bit 19 | two lines at plus and minus the frequency: not used |

- The sign is that of the loop's receive path; the demodulator accepts either orientation.
- 13 steps are 506 kHz, 1.2 % above the 500 kHz that a quarter turn per chip needs.

### In the loop, nothing radiated

Frames of type 7 (reserved) with a counter and a valid FCS, sent through the loop of "Three further leads"
(amplifier blocks off, transmit not forced), one capture of 1.02 ms per frame, decoded by `zb_demod` on the
same chip ([log](logs/m15/run31-stepped-tone-loop.log)). 120 cycles per chip, two register writes per chip.

| Setting | Frames | Valid FCS, right content | Bad FCS | Not found |
|---|---|---|---|---|
| 13 steps, 5 octets | 1,000 | 1,000 | 0 | 0 |
| 13 steps, 20 octets | 1,000 | 1,000 | 0 | 0 |
| 12 steps (467 kHz), 14 steps (545 kHz) | 500 each | 500, 500 | 0 | 0 |
| The two writes in the other order | 500 | 500 | 0 | 0 |
| Tone 10 dB lower; loop gain `0` and `0x60` | 500 each | 500 each | 0 | 0 |
| Control: 118 and 122 cycles per chip | 200 each | 0 | 0 | 200 |

- Mean chip errors 0 in every decoded frame, and no chip written late (interrupts masked, loop in RAM).
- So a frequency step is phase continuous, which the method needs.
- The loop has no noise to speak of. It shows that the waveform is right, not how good it is.

### On air

Channel 18, lowest gain pair, tone 7 dB below full scale, each session after 60 s of listening with both
boards without a start delimiter. Receiver: the ESP32-S3 with the gateway firmware 0.2.0-dev as sniffer,
said to be about half a metre away ([log](logs/m15/run32-stepped-tone-on-air.log)).

| Sent | Front-end sequence | Received with valid FCS |
|---|---|---|
| 200 frames of 5 octets, 100 of 20 | debug mode | 299 of 300 |
| 50 frames of 127 octets (4.26 ms) | debug mode | 49 of 50 |
| 50 of 20 octets, three times | debug mode, work mode, work mode with the ROM's switch-on routine | 149 of 150 |

- Level at the S3: -79 dBm in the middle, -96 to -66 dBm at the ends. The lowest gain pair reaches half a
  metre with about one frame in a hundred lost; it will not reach across a house.
- **The receiver survives the work-mode sequence** (`txcfg 1`): a snapshot right after it shows normal
  noise. After the debug-mode sequence it shows the idle converter's constant word, as before, and a
  retune takes 588 us. The acknowledgement tests use the work-mode sequence.

### The other direction, and acknowledgements

The S3 sends data frames of 20 octets with its own modulator at its normal power; the ESP32 runs the
continuous receive loop at gain index 64, default demodulator (two search phases)
([log](logs/m15/run33-reverse-and-acknowledgements.log)).

| S3 sends | ESP32 received, valid FCS | Bad FCS |
|---|---|---|
| 500 without acknowledgement request | 500 | 0 |
| 300 each at receive gain index 30, 20, 14, 10, 6, 2, 0 ([log](logs/m15/run34-receive-gain.log)) | 300 each, but 299 at index 14 (one frame aborted) | 0 |

With acknowledgement request: the receive loop notes the frame end, builds the acknowledgement's chips,
switches the transmit chain on 50 us before the due time and starts the first chip 192 us after the frame
end, counted in processor cycles from the sample position of the frame end. The S3's firmware, which keeps
the standard's acknowledgement window, reports whether it got one. No retries.

| Frames | ESP32 received and answered | First chip after the frame end | S3 reports acknowledged |
|---|---|---|---|
| 200 | 200 | 192 us at best, 192.3 on average, 258 at worst; 1 started late | 199 |
| 1,000 | 1,000 | 192, 192.1, 259 us; 1 started late | 986 (98.6 %) |

- Frame end to callback in these runs: 355 to 567 samples (22 to 35 us). Building the chips took up to
  89 us; they could be prepared ahead, since only the sequence number and FCS differ.
- **The deadline is met with the default demodulator on this quiet channel**: 2 late starts in 1,200. The
  one-search-phase setting was therefore not used. On a busy channel the default demodulator reported frame
  ends up to 198 us late (first day); there it would be needed. That could not be tested: the agreed
  channel is quiet.
- 14 of 1,000 acknowledgements did not count at the S3 although only one started late. One frame in a
  hundred was also lost in the one-way tests at this gain, so most of these are the weak signal [inferred].
- **What one search phase costs in sensitivity could not be measured here.** The S3 is so close that every
  frame arrives even at receive gain index 0, so there is no edge to compare at.
- After each acknowledgement the capture ring is restarted. What that costs in reception right after an
  acknowledgement was not measured.

### How much was sent

By the ESP32, channel 18, lowest gain pair: 500 frames (0.49 s on air [calculated]) and 1,200
acknowledgements (0.42 s). By the S3 at its normal power, on the same channel: 3,800 frames of 20 octets
(3.2 s).

### What this changes

- The chip can be a transceiver for this protocol without the playback engine. One core is busy for the
  length of each frame sent; no sample memory is needed for transmitting.
- For a gateway it still needs: its own radio driver behind the chip layer of
  [research/10](../research/10-esp32-port-design.md), whose transmit part is now this method; transmit
  level control above the lowest pair, which needs a channel and a level agreed; clear-channel assessment
  and receiving the acknowledgements to its own frames; the 4 MB flash layout; and a real device to pair.

## Not shown

- With the stepped tone: reception of an acknowledgement to an own frame, clear-channel assessment, any
  gain above the lowest pair, the spectrum of the signal (it was only decoded, never looked at on an
  analyser), behaviour on a busy channel, and a real Zigbee device.
- The playback engine's samples on air. The stepped tone replaces it; chaining is no longer a question.
- Error rate and sensitivity, and what the analog filter does for them.
- What the one-search-phase demodulator costs in sensitivity on this chip. On the S3 it was about 2 dB.
- What stops the loop for 130 us about once in 20 s on a channel without frames (largest lag 2,149 and 2,202
  samples in two runs, against 500 to 900 otherwise).
- Why the board lost power between the two sessions (next section).

## The board lost power once

Between the sessions the serial port disappeared from the host and the board's power light was off. It came
back when the board was plugged in again. The board hangs on a bus-powered travel hub.

- **Last thing done to it:** `listen 5000 1` on channel 20, which printed its results and `done`. It stops
  the capture engine and restores the registers it changed. After that nothing was sent to the board for
  several minutes; the port was found missing when the next flash was attempted.
- **Everything done in that session:** snapshots, the ring and half-swap probes, the playback register
  probes (write and read back of `0x60033d98` to `0x60033da8`, then the playback engine run nine times with
  zeros in memory), tuning to channels 15, 20 and 26, a forced receive gain of 64, the receive filter set to
  its narrowest code, the receive loop for 1 to 5 s at a time.
- **Not done:** nothing wrote to a power, regulator, clock or PLL register other than through the tuning
  functions. The transmit chain and the power amplifier were never enabled; the firmware of that session had
  no code to enable them.
- **Since then** the same firmware and two later builds ran for 14 minutes of continuous receive (42 runs
  of 20 s), four flashes and three gain sweeps without a drop, until the second one below. Not repeated: the filter at its narrowest code
  for long, and the playback probes.
- **View:** nothing that was run raises the board's current sharply; receiving is its normal state. A cut by
  the hub or the host, or the cable, is the likelier cause. It is not shown either way.

**A second drop** came during the serial test below, at 18:07: the host's serial driver reported "Device not
configured" while `scripts/uart_rxtest.py` was in its first run of 4,096 bytes at 115200 baud. Seconds later
the port was listed again; the power light was not checked. The firmware was idle apart from that test: no
capture running, no radio command for minutes, and the transmit chain off as always. Work on the board
stopped there.

- Two drops, neither during a radio command and neither with the transmit chain on. That speaks against
  anything the firmware does to the radio and for the USB path: the hub, the cable or the connector.
- Not excluded: the board's current as such (Wi-Fi driver started, receiver on, both cores busy) being too
  much for that hub port. The board was then moved to a port of the host itself; see "Thirty minutes on a
  port of the host" below.

## Thirty minutes on a port of the host

After the second drop the board was moved from the hub to a port of the host. Then 90 runs of 20 s on
channel 21, the busiest, default demodulator ([log](logs/m15/run10-soak-ch21.log)):

| | |
|---|---|
| Blocks | 31,504,299 |
| Bad seams, stalls | 0, 0 |
| Samples per second | 15.9999 M or 16.0000 M in every run |
| Start delimiters | 17,327 |
| Valid FCS | 16,401 (94.7 %) |
| Bad FCS, aborted | 910, 16 |
| Loop average per block | 13,261 to 13,415 cycles |
| Largest lag | 3,779 samples; above 3,000 in 5 of 90 runs |
| Frame end to callback | 22 us at best, 197 us at worst |
| Port drops | none |

- No drop in 30 minutes of the board's heaviest receive load, plus the serial test before it. With the two
  drops on the hub that makes the hub, its cable or its port the likely cause. It is one run.
- The 5.3 % of frames without a valid FCS are frames of other networks at unknown strength, some of them
  colliding with each other on a busy channel. It is not an error rate of this receiver.
- With two search phases the lag reaches 46 % of the ring, as in the first session.

## Serial link

`scripts/uart_rxtest.py`: the host sends a known pattern in one `write`, the board counts wrong bytes.
Through the CP2102N with Apple's driver, after the board had been moved to a port of the host itself,
6 runs per size and rate ([log](logs/m15/run9-uart-rxtest.log)):

| Baud | 128 | 320 | 512 | 1,024 | 2,048 | 4,096 bytes |
|---|---|---|---|---|---|---|
| 115200 | 0 bad | 0 bad | 0 bad | 0 bad | 0 bad | 0 bad |
| 460800 | 0 bad | 0 bad | 0 bad | 0 bad | 0 bad | 0 bad |
| 921600 | 0 bad | 0 bad | 0 bad | 0 bad | 0 bad | 0 bad |

- 108 of 108 runs arrived complete and without a wrong byte. The S3 board's bridge damages writes of 512
  bytes and more at 921600 baud on the same host ([research/08](../research/08-ch343-macos-corruption.md));
  this one does not. Pacing tools are not needed for this board.
- The first attempt, on the hub, ended at 115200 baud and 4,096 bytes when the port dropped
  ([log](logs/m15/run8-uart-rxtest.log)); up to 2,048 bytes it had 30 clean runs of 30.
- Not tested: board-to-host at 921600, long transfers, the RCP's framing on this link.

## Reproduce

```
. scripts/env.sh
idf.py -C firmware/bringup_esp32 -p /dev/cu.usbserial-XXXX -b 460800 flash
```

Console at 115200 baud, one command per line, each answered with `done`:

| Command | Does |
|---|---|
| `ch N`, `gain N`, `lpf N`, `rate 16\|40\|80` | settings; `gain -1` and `lpf -1` return to the automatic values |
| `cap [n] [mode]`, `modes` | one snapshot with statistics; one per `MAC_DUMP_MODE` |
| `ring [us] [mode] [count] [pulse]`, `rot a b [us1] [us2] [count]` | the ring and the half swap |
| `dacrb`, `dacrun mode value` | the playback register probes. They do not transmit |
| `scan [snapshots]`, `gains [snapshots]` | energy per channel; noise per gain index |
| `cost [snapshots] [block]` | demodulator cycles on captured samples |
| `listen [ms] [short] [quiet] [ack]` | the continuous receive loop; with `ack` 1 it **transmits** an acknowledgement to every frame that asks for one |
| `ncocfg [steps] [att] [cycles] [invert] [order] [retune]` | settings of the stepped-tone transmitter |
| `ncolb n [len] [gain] [show]` | n frames through the loop on the chip, decoded there. No transmission |
| `ncotx n [len] [gap] [pa] [bb] [fcf]` | **transmits** n frames with the stepped tone |
| `rxtest bytes baud` | the board's side of `scripts/uart_rxtest.py` (set `ESPPORT`) |
| `txallow N` | names the one channel on which the commands below may transmit; without it they refuse |
| `txcfg variant [settle] [start] [bits] [memory]` | which front-end sequence, settle time in us, how the engine is started, extra control bits, `MAC_DUMP_MODE` plus 16 times a preparation step |
| `txframe n pa bb [amp] [seq]`, `txtone n pa bb [amp] [khz]`, `txtrain ...`, `txword n pa bb word` | **transmit** from the playback engine: frames, tone bursts 10 ms or 1 ms apart, a constant word |
| `txvt n pa bb [att] [step]` | **transmits** the vendor's tone generator in 400 us bursts |
| `txloop source [txon] [pa] [bb] [play]`, `lanes value` | capture while the engine plays; `txon` 1 or 2 **transmits** |
| `fetch [txon] [rate80] [reps]` | times processor reads of each half; with `txon` it **transmits** the carrier leak |
| `share owner play cap [how]` | playback and capture at once, then the words that changed. No transmission |
| `lb rfrx bb gain src [arg] [fe]` | the loop on the chip, amplifier blocks off; sources and observers are listed in the source. `fe` bit 0 forces transmit on and needs `txallow` |
| `tweak [when addr mask value]` | up to four register changes applied around each burst or loop run; without arguments: none |
| `regs`, `spec`, `loopmarks 0\|1` | the registers that say who owns the transmit path; spectrum of the last snapshot; marks in place of the tone for `txloop` |
| `frames 1` | print frame contents. Other people's traffic: do not publish it |
