# M15: radio bring-up on the original ESP32 (ESP32-DevKitC-V4)

Date: 2026-12-27. All numbers measured on the board unless labelled **[calculated]** or **[inferred]**.
Receive only: the transmit chain was never switched on. The firmware has transmit probes since the second
session; they were not run.

Firmware: `firmware/bringup_esp32` (uncommitted working tree on top of `9a236b4`), ESP-IDF 6.1.1. It does
not link the S3 radio driver; it drives the capture registers itself, following upstream esp-sdr `18edfec`.
Demodulator: `zb_phy` unchanged, default build (4 taps, 2 search phases, `-O3`).
Background and register sources: [research/09](../research/09-esp32-wroom-32e.md).

Two sessions on the same day. The console output of the first was not saved; its numbers were copied from
the screen. The second ("Later the same day", below) was logged: [`logs/m15/`](logs/m15/), with the lines
about other networks' frames removed.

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
- **Not done:** error rate against a known transmitter, anything that transmits. There was no second board
  to receive or send.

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

## Not shown

- Any transmission, and with it: whether the playback engine drives the antenna, which memory it reads,
  transmit gain control, the turnaround time, the acknowledgement deadline.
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
| `listen [ms] [short] [quiet]` | the continuous receive loop |
| `rxtest bytes baud` | the board's side of `scripts/uart_rxtest.py` (set `ESPPORT`) |
| `txallow N`, `txcfg`, `txframe`, `txtone` | **transmit.** They refuse to run until `txallow` names the channel. Not run yet |
| `frames 1` | print frame contents. Other people's traffic: do not publish it |
