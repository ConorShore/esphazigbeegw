# M4a: the new demodulator on the chip

Date: 2026-12-25. Measured on the Waveshare ESP32-S3-LCD-1.28 with real received samples, except where
marked **[synthetic]** (generated samples decoded on the chip, radio off) or **[calculated]**.
Firmware: `firmware/bringup`, uncommitted working tree on `0a8124d`; `zb_demod.c` SHA-1 `e7fb0d6d`;
ESP-IDF 6.1.1; fixed gain 64. Logs: `firmware/bringup/captures/m4a/`.
Third-party frame contents were removed from these logs before publication (`<redacted>`), so the decoded frames
can no longer be checked against them; the receiver's own columns and, in the `pair` logs, the MAC sequence number
(`seq=`, hexadecimal) remain.

## Result

- **`zb_demod` runs in real time and loses no blocks.** The capture loop with it averages 11,914 of the
  15,360 cycles a 64 us block lasts. No missed block in any run (3.2 million
  blocks with `-O3`, not counting the runs with both receivers).
- About 0.8 % of the blocks take longer than they last (preamble and SFD, up to about 21,000 cycles). They
  are caught up in the next blocks without losing samples.
- **On the same samples it receives far more.** Weak neighbour traffic on channel 13, 285 s: 27 valid
  frames against 0, 33 start delimiters against 2. This compares weak signals only.
- The frame end reaches the MAC 20 to 27 us after it is on air, if the last blocks are kept short (7 frames).
- The strong-signal comparison with the thermostat was **not possible**: it stopped sending between 23:17 and 23:21.

## Recommended configuration for the RCP firmware

| Setting | Value | Reason |
|---|---|---|
| `ZB_DEMOD_TAPS` | 4 (default) | 6 is more sensitive but leaves about 2,000 cycles per block, too few for energy and MAC work |
| `ZB_DEMOD_SEARCH_PHASES` | 2 (default) | 1 saves 2,500 cycles but costs about 2 dB |
| Compiler | `-O3 -fno-predictive-commoning` for `zb_demod.c` | 1 to 4 % faster than `-O2`; 6 KiB more IRAM. Now set in `zb_phy/CMakeLists.txt` |
| Bank handover | as `listenCoherent()` in `main/zrx.h` | feeds exactly what was written, so late blocks are harmless |
| DC removal, seam repair of `zrx.h` | **not used** | `zb_demod` removes DC itself; exact run lengths replace the seam copying |
| Block length | 1024 samples; 256 from the PHR to the frame end; cut at frame end + 32 | frame end known 2 to 3 times sooner |

## Budget left

| | Cycles | Time |
|---|---|---|
| Average per 1024 samples, 1024-sample blocks | 3,446 of 15,360 | 14 us |
| Average per 1024 samples, 256-sample blocks (only within a frame) [calculated] | about 650 | 3 us |
| From the END callback to the ACK start (192 us), short blocks | | 165 us or more |
| Same, minus 84 us to switch the front end to transmit (M1) | | **81 us or more** |
| Same, one block cut at the frame end, no short blocks | | 49 us or more |

- Energy measurement (estimate: 1,776 cycles at stride 8, about 900 at stride 16) fits the average. Use
  stride 16, and leave it out while a frame is being received.
- Within a frame the 256-sample blocks nearly fill the time. MAC work there makes blocks longer, not lost,
  and delays END somewhat. 384 samples would be the compromise if that hurts; not measured.
- The ACK path itself was not run: no transmission in this task.

## Cycles

`zb_demod_feed` including callbacks. "Search": no preamble lock in the block. "Preamble": a lock,
training or SFD in it, mostly false locks on noise (about 460 per second). Average is per 1024 samples; maximum
is per block, and a block after a late one can be longer than 1024 samples.

Live, no frames (channel 20; last row channel 13, 80 s, short blocks on):

| Build | Search avg / max | Preamble avg / max | Whole loop avg |
|---|---|---|---|
| default, `-O2` | 11,528 / 16,620 | 12,924 / 20,413 | 12,070 |
| **default, `-O3`** (1.2 s) | 11,440 / 15,688 | 12,615 / 16,214 | 11,985 |
| 6 taps, `-O2` (1.2 s) | 12,841 / 17,514 | 14,299 / 18,638 | 13,392 |
| 6 taps, `-O3` (1.1 s) | 12,785 / 17,455 | 14,085 / 19,573 | 13,343 |
| 1 search phase, `-O2` (1.1 s) | 8,959 / 13,343 | 10,750 / 15,748 | 9,469 |
| **default, `-O3`**, ch 13 | 11,364 / 16,829 | 12,728 / 20,809 | 11,914 |

The short runs understate the maxima. The bring-up receiver needs 11,690 in its own loop.

Payload, **[synthetic]**, 20 frames of 127 octets at 30 dB SNR:

| Build | avg / max | Blocks over 15,360 |
|---|---|---|
| default, `-O2` | 11,104 / 14,203 | 0 of 1,280 |
| **default, `-O3`** | 10,608 / 14,013 | 0 of 1,280 |
| 6 taps, `-O2` | 12,568 / 15,907 | 1 of 1,280 |
| 6 taps, `-O3` | 12,224 / 15,602 | 2 of 1,279 |
| 1 search phase, `-O2` | 11,016 / 13,341 | 0 of 1,280 |

Real payload, default `-O3`, 1024-sample blocks: 11,492 average, 13,263 maximum (164 runs).

- Default, `-O3`, histogram of the whole loop in 1024-cycle bins (ch 13, 55 s): 86,837 blocks at 10k, 618,037 at
  11k, 132,725 at 12k, 3,363 at 13k, 9,591 at 14k, 6,183 at 15k, 680 at 16k and above.
- The host estimate was good: 11,089 estimated and 11,528 measured for search, 10,699 and 11,104 for payload.
- The loop costs about 500 cycles per block on top of `zb_demod_feed`.

**Memory.** All functions of `zb_demod.c` are at 0x40383600 to 0x40386740 (IRAM), its tables in DRAM
(0x3fc9....), checked with `nm`. No direct call from the receive path goes to flash (disassembly; indirect calls
are the callback and the ROM).

## Late blocks

The radio keeps filling the current bank until the CPU switches, so a late switch only makes the block longer;
a bank holds 1024 us. The loop finds the exact split with markers in the bank (0 to 2 samples before the
index read) and passes the true run length and position. If the switch is more than 48 samples late there are
no markers and the split is estimated, to about 1 sample; this affects 0.5 % of the blocks, and `zb_demod`
tolerates 4.

Largest delay seen: 1,138 samples (71 us) of 16,384. In 80 s, 492 of 1.25 million blocks started more
than 8 us late. With both receivers running (below), delays reached 9,791 samples and frames were still decoded.

## Receiver comparison

**Same samples.** Core 1 runs `zb_demod`; core 0 copies each block and runs the bring-up decoder (DC removal
on, contiguous samples). Channel 13, receive only, neighbour's coordinator, 17 to 20 dB total power
(M1 found about 4 dB SNR for this network).

| 2 runs, 285 s together | bring-up receiver | `zb_demod` |
|---|---|---|
| Start delimiters | 2 | 33 |
| Valid FCS | **0** | **27** |
| Bad FCS | 2 | 6 |

`zb_demod` received both frames the bring-up receiver found, with a valid FCS. By the coordinator's
sequence numbers, `zb_demod` detected 30 of 36 frames and got 24 with a valid FCS (67 %); 6 were missed
entirely. The pause between capture windows (2 %) is included. Core 0 fell behind 82 times in 4.2 million
blocks, which can cost the bring-up receiver at most a frame or so.

**Alternating slots** of 2.5 s, 130 s per receiver, channel 13, original capture loop for each:

| | bring-up receiver | `zb_demod` |
|---|---|---|
| Start delimiters | 2 | 6 |
| Valid FCS | 0 | 4 |
| Bad FCS | 2 | 2 |

Too few frames on their own, but in line with the first table. A later run of `zb_demod` alone gave 12 valid of
13 detected in 135 s.

**Thermostat.** The bring-up receiver still heard it on nearly every channel at 23:17. Dwells on channel 20 from 23:21
(60 s) and sweeps at 23:22, 23:33 and 23:43 heard no Beacon Request with either receiver. So there is
no comparison on a strong signal and no missed-frame estimate from its sequence numbers.

**Sensitivity [synthetic]**, 20 octets, 300 frames per value (40 for `-O2` default), SNR in 2 MHz (subtract
9 dB for the scale of `phy-bench.md`):

| Frames decoded | 3 dB | 5 dB | 7 dB | 9 dB | 12 dB |
|---|---|---|---|---|---|
| bring-up receiver | 0 % | 14 % | 78 % | 97 % | 99 % |
| **default, `-O3`** | 70 % | 98 % | 100 % | 99.7 % | |
| 6 taps, `-O3` | 93 % | 99 % | | | |
| 1 search phase | 41 % | 81 % | | | |

This confirms the 3 dB or more predicted by the host bench.

## Host checks

- `zb_demod.c` was not changed, only its compiler option on the target.
- All 32 host tests pass.
- `phy_bench` was rerun because `phy-bench.md` belongs to an older version of the source (`bc57a37f`). Its tables
  still hold: at no carrier offset, 20 octets, the loss is 34.6, 16.3, 6.4, 1.9 and 0.1 % at -6, -5, -4, -3 and 0 dB SNR
  (old: 31.5, 14.7, 5.7, 1.6, 0.0). The chip lost 30 % at the equivalent of -6 dB.

## END delay

From the frame end on air to the callback, live frames on channel 13:

| Block mode | Frames | Min | Avg | Max |
|---|---|---|---|---|
| Fixed 64 us blocks [calculated] | | | | about 112 us |
| `cut 1`: last block ends at frame end + 2 us | 6 | 47 us | 53 us | 59 us |
| `cut 2`: also 256-sample blocks from the PHR on | 7 | 20 us | 24 us | 27 us |

Shortening must start early: decoding takes about 3/4 of a block's length, so block length can only shrink by a
quarter each time. Starting 2,048 samples before the end gave only 37 us. All frames here had 50 or 51 octets; a
12-octet poll has 384 us from PHR to end, which should be enough (about 290 us needed [calculated]), not measured.

## Not done

- Strong-signal and thermostat comparison; adjacent-channel interference; temperature drift.
- ACK transmission, MAC and energy code in the loop; everything above is the demodulator alone.
- 6 taps on air: cost was measured on noise, sensitivity only synthetically.
- Longest single run about 145 s.
- Frame power in the `F` lines is missing (-30 dB) when the frame's tail lies in an earlier block.

## Reproduce

```sh
. scripts/env.sh
(cd firmware/bringup && idf.py build)          # variants: -B DIR/build -DSDKCONFIG=DIR/sdkconfig -DDEMOD_DEFS="ZB_DEMOD_TAPS=6"
scripts/flash.sh firmware/bringup
C="python scripts/serial_capture.py --reset --delay 1.5"
$C -t 90  -s "ch 20@.1" -s "rx 1@.1" -s "self 20 127 30@.1" -s "self 300 20 3@.1" -s "run 1@15" -s "stats@.1" --until "ok stats"
$C -t 148 -s "bad 1@.1" -s "ch 13@.1" -s "cut 2@.1" -s "ab 2500 56@1" --until "ok ab"
$C -t 148 -s "bad 1@.1" -s "ch 13@.1" -s "pair 1@.1" -s "run 1@140" -s "stats@.1" --until "ok stats"
```

New commands: `rx 0|1` bring-up receiver or `zb_demod`; `cut 0|1|2` block mode at the frame end; `ab MS SLOTS`
alternating slots; `pair 0|1` both on the same samples. `F` lines carry `rx=B` or `rx=Z`; `stats`
adds `ZC` (cost by kind of block) and `ZL` (END delay in samples, bank split and delay histograms).
After a reset the board starts with the bring-up receiver selected and stopped.
