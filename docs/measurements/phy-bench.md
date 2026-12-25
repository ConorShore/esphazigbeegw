# Receiver bench: packet error rates and cost

Host simulation, 2026-12-25. **Nothing here was measured on the ESP32-S3 or on air.** The numbers
belong to the uncommitted `firmware/components/zb_phy/src/zb_demod.c` with SHA-1
`bc57a37f`.

## Result

- `zb_demod.c` (symbol-coherent) replaces the port of the reference receiver as the default.
- 10 % loss is reached at about 3 dB less signal than with the reference (-4.5 against -1.3 dB SNR at no
  carrier offset, 20 octets), about 4 dB at -200 kHz.
- The reference never gets clean: it keeps losing 0.2 to 2 % of the frames up to +10 dB SNR. The new
  receiver lost none of 13750 frames at 0 dB and above in the first table.
- A clock that slips by even one sample per 1024 stops the reference completely. The new receiver
  follows up to 4 samples per 1024, which is the requirement; at 5 it fails.
- This does **not** explain the 28 to 77 % the reference saw on air. In this model it loses 1 to 2 %
  at usable signal levels. Slipping samples, gain control, gaps between receive windows and
  interference remain candidates; only the board can tell.

## Cost on the ESP32-S3 (estimate)

`tests/host/zb_phy/bench/xtensa/lx7sim.py` compiles the component with the ESP-IDF compiler and
interprets the resulting Xtensa instructions with a simple pipeline model. It does not model bus
contention, instruction fetch or window spills, so expect the board to be slower. Sanity check: it
gives 49790 cycles for rendering a bank of 24 symbols; the reference author measured 50837 on
hardware for similar code.

Cycles per 1024 samples, callbacks excluded (one block lasts 15360):

| | noise, mean / max | payload, mean / max | preamble and SFD, max |
|---|---|---|---|
| target in `zb_demod.h` | 9000 mean | 11000 max | 11000 max |
| **default** | 11089 / 11369 | 10699 / 11312 | 17064 |
| `-DZB_DEMOD_SEARCH_PHASES=1` | 8716 / 9117 | 10763 / 11892 | 18551 |
| `-DZB_DEMOD_TAPS=6` | 12575 / 13069 | 12388 / 13529 | 18001 |
| reference (`-DZB_DEMOD_VARIANT=0`) | 12525 / 12953 | 12311 / 13187 | 12537 |

Samples: a 127-octet frame and an ACK-sized frame in noise at +14.5, +3 and -3 dB SNR.

- **The targets are not fully met.** Searching costs 23 % more than the mean target, payload up to 3 %
  more than the maximum, and the one or two blocks with the preamble can take longer than they last.
  The following blocks catch up (about 4000 cycles spare each, less energy and MAC work); the ACK
  deadline of even the shortest frame lies at least two blocks later. At -5 dB SNR the mean is 12062 and the worst block 19042.
- Stack: 400 octets from `zb_demod_feed` down, callbacks excluded.
- `zb_energy_add`, 1024 samples, stride 8: 1776 cycles (target 1500). Use stride 16 if that is too
  much.
- `zb_mod_render` with LUT: 3.24 cycles per word (limit 4); one symbol 2118; patch of 7 symbols 14917
  (limit 18000).

## Variants

Compile-time switches, all in `zb_demod.c`; same samples for each column.

| condition (20 / 127 octets) | default | 6 taps | 1 search phase |
|---|---|---|---|
| -5 dB, +0 kHz | 14.7 / 14.8 | 2.1 / 1.6 | 37.7 / 42.0 |
| -4 dB, +0 kHz | 5.7 / 4.8 | 0.2 / 0.8 | 19.8 / 22.4 |
| -3 dB, +0 kHz | 1.6 / 1.6 | 0.1 / 0.0 | 9.5 / 10.8 |
| -2 dB, +0 kHz | 0.7 / 0.0 | 0.0 / 0.0 | 3.5 / 5.2 |
| -1 dB, +0 kHz | 0.2 / 0.4 | 0.0 / 0.0 | 0.9 / 0.8 |
| 0 dB, +0 kHz | 0.0 / 0.0 | 0.0 / 0.0 | 0.3 / 1.2 |
| 1 dB, +0 kHz | 0.0 / 0.0 | 0.0 / 0.0 | 0.2 / 0.4 |
| -5 dB, -200 kHz | 27.3 / 28.4 | 5.3 / 2.4 | 60.8 / 62.4 |
| -4 dB, -200 kHz | 9.6 / 10.8 | 1.6 / 0.8 | 39.2 / 42.8 |
| -3 dB, -200 kHz | 4.0 / 2.8 | 0.3 / 0.0 | 23.3 / 22.8 |
| -2 dB, -200 kHz | 1.3 / 0.4 | 0.2 / 0.0 | 12.0 / 12.0 |
| -1 dB, -200 kHz | 0.3 / 0.0 | 0.1 / 0.0 | 5.3 / 7.6 |
| 0 dB, -200 kHz | 0.0 / 0.0 | 0.0 / 0.0 | 2.6 / 2.8 |
| 1 dB, -200 kHz | 0.0 / 0.0 | 0.0 / 0.0 | 1.5 / 0.8 |
| interferer +0 dB at +5 MHz | 0.4 / 0.8 | 0.0 / 0.0 | 0.8 / 0.8 |
| interferer +6 dB at +5 MHz | 4.2 / 2.8 | 0.0 / 0.0 | 8.9 / 8.8 |
| interferer +12 dB at +5 MHz | 51.4 / 62.8 | 0.3 / 0.0 | 71.9 / 76.8 |
| interferer +18 dB at +5 MHz | 100.0 / 100.0 | 11.9 / 19.2 | 100.0 / 100.0 |

Six samples per chip are 1.5 to 2 dB more sensitive and reject the adjacent channel about 8 dB better.
**If the board has about 1500 cycles per block to spare, use `ZB_DEMOD_TAPS=6`.** If it has too few,
`ZB_DEMOD_SEARCH_PHASES=1` saves 2400 cycles while searching for about 2 dB of sensitivity.

Both variants miss the strictest seam test of `test_demod.c` in single cases (of 40 frames each: 6 taps
4 with lost samples at amplitude 8; one phase 1 with lost samples at 50 and 1 with garbage at 20).

## Known limits

- An adjacent-channel 802.15.4 signal 6 dB above ours costs 3 to 5 %, at +12 dB about half of the
  frames (default variant; the front end's own filter is not modelled).
- Full-scale garbage at the seams costs weak signals something: at amplitude 20 and +10 dB SNR, 0.4 %
  of the 127-octet frames for 16 samples per seam and 6.4 % for 32, against 0.4 and 1.6 % for the
  reference. The capture method in `docs/INTERFACES.md` 4.1 produces no such garbage.
- Beyond +-200 kHz it degrades quickly: 4 to 8 % loss at 250 kHz.
- Not simulated: gain control steps, front-end filter, multipath, phase noise, Wi-Fi interference.

## Method

`phy_bench` with the settings below. An independent floating-point modulator (`refmod.c`: chip table
typed in from the standard, half-sine pulses evaluated at 16 MS/s) makes each frame with random
content, start (any fraction of a sample) and carrier phase. The channel adds offsets, interferer,
noise and seam faults, then rounds and clips to 10 bits. SNR is per sample in the 16 MHz bandwidth;
a chip gets 6 dB more, a symbol 21 dB more in the default variant. Both receivers get the same words in
1024-sample blocks and are never reset between frames. Amplitude 150 unless stated. A frame counts as
received if an END event with good FCS carries exactly its content.

    cmake -S tests/host -B build/host-zb_phy-bench -G Ninja -DZB_SANITIZE= -DCMAKE_BUILD_TYPE=Release
    cmake --build build/host-zb_phy-bench --target phy_bench
    build/host-zb_phy-bench/zb_phy_bench/phy_bench                       # all tables, 5 minutes
    build/host-zb_phy-bench/zb_phy_bench/phy_bench --dump words.bin
    . scripts/env.sh; python3 tests/host/zb_phy/bench/xtensa/lx7sim.py words.bin /tmp/lx7

With 1000 and 250 frames per point, a table value of 1 % is uncertain by about 0.6 and 1.3 points
(95 %), and 0.0 means below about 0.3 and 1.2 %.

## Tables

"reference" and "coherent" are the variants, 20 and 127 the PSDU lengths in octets.

Frames per point: 1000 with a 20-octet PSDU, 250 with 127 octets. Values are packet error rates in %.

### SNR, carrier offset +0 kHz

| SNR dB | reference 20 | coherent 20 | reference 127 | coherent 127 |
|---|---|---|---|---|
| -12 | 100.0 | 100.0 | 100.0 | 100.0 |
| -11 | 100.0 | 100.0 | 100.0 | 100.0 |
| -10 | 100.0 | 99.9 | 100.0 | 100.0 |
| -9 | 100.0 | 97.5 | 100.0 | 100.0 |
| -8 | 100.0 | 84.2 | 100.0 | 97.2 |
| -7 | 100.0 | 60.0 | 100.0 | 65.6 |
| -6 | 100.0 | 31.5 | 100.0 | 35.2 |
| -5 | 98.7 | 14.7 | 100.0 | 14.8 |
| -4 | 85.0 | 5.7 | 99.6 | 4.8 |
| -3 | 48.9 | 1.6 | 83.6 | 1.6 |
| -2 | 17.6 | 0.7 | 40.0 | 0.0 |
| -1 | 6.1 | 0.2 | 12.4 | 0.4 |
| 0 | 2.4 | 0.0 | 2.8 | 0.0 |
| 1 | 1.1 | 0.0 | 1.6 | 0.0 |
| 2 | 0.8 | 0.0 | 1.2 | 0.0 |
| 3 | 0.9 | 0.0 | 1.2 | 0.0 |
| 4 | 0.9 | 0.0 | 1.2 | 0.0 |
| 5 | 0.5 | 0.0 | 1.6 | 0.0 |
| 6 | 0.2 | 0.0 | 0.8 | 0.0 |
| 8 | 0.3 | 0.0 | 0.4 | 0.0 |
| 10 | 0.5 | 0.0 | 0.4 | 0.0 |
| 12 | 0.4 | 0.0 | 0.0 | 0.0 |
| 14 | 0.4 | 0.0 | 0.0 | 0.0 |

### SNR, carrier offset +100 kHz

| SNR dB | reference 20 | coherent 20 | reference 127 | coherent 127 |
|---|---|---|---|---|
| -12 | 100.0 | 100.0 | 100.0 | 100.0 |
| -11 | 100.0 | 100.0 | 100.0 | 100.0 |
| -10 | 100.0 | 99.9 | 100.0 | 100.0 |
| -9 | 100.0 | 98.0 | 100.0 | 100.0 |
| -8 | 100.0 | 87.4 | 100.0 | 97.2 |
| -7 | 100.0 | 63.3 | 100.0 | 78.0 |
| -6 | 100.0 | 33.8 | 100.0 | 43.2 |
| -5 | 99.9 | 16.6 | 100.0 | 19.2 |
| -4 | 92.8 | 5.9 | 100.0 | 6.0 |
| -3 | 60.8 | 2.1 | 93.2 | 2.4 |
| -2 | 26.9 | 0.1 | 52.0 | 0.8 |
| -1 | 9.2 | 0.0 | 15.6 | 0.0 |
| 0 | 3.0 | 0.0 | 6.4 | 0.0 |
| 1 | 1.8 | 0.0 | 3.6 | 0.0 |
| 2 | 1.6 | 0.0 | 2.0 | 0.0 |
| 3 | 1.0 | 0.0 | 2.0 | 0.0 |
| 4 | 0.8 | 0.0 | 1.2 | 0.0 |
| 5 | 0.7 | 0.0 | 1.2 | 0.0 |
| 6 | 0.6 | 0.0 | 0.4 | 0.0 |
| 8 | 0.2 | 0.0 | 0.4 | 0.0 |
| 10 | 0.2 | 0.0 | 0.4 | 0.0 |
| 12 | 0.3 | 0.0 | 0.0 | 0.0 |
| 14 | 0.2 | 0.0 | 0.0 | 0.0 |

### SNR, carrier offset -200 kHz

| SNR dB | reference 20 | coherent 20 | reference 127 | coherent 127 |
|---|---|---|---|---|
| -12 | 100.0 | 100.0 | 100.0 | 100.0 |
| -11 | 100.0 | 100.0 | 100.0 | 100.0 |
| -10 | 100.0 | 99.9 | 100.0 | 100.0 |
| -9 | 100.0 | 98.9 | 100.0 | 100.0 |
| -8 | 100.0 | 91.6 | 100.0 | 99.6 |
| -7 | 100.0 | 75.5 | 100.0 | 78.4 |
| -6 | 100.0 | 48.0 | 100.0 | 47.2 |
| -5 | 100.0 | 27.3 | 100.0 | 28.4 |
| -4 | 99.6 | 9.6 | 100.0 | 10.8 |
| -3 | 92.7 | 4.0 | 100.0 | 2.8 |
| -2 | 64.7 | 1.3 | 96.4 | 0.4 |
| -1 | 31.0 | 0.3 | 58.8 | 0.0 |
| 0 | 9.8 | 0.0 | 22.8 | 0.0 |
| 1 | 4.6 | 0.0 | 8.8 | 0.0 |
| 2 | 1.4 | 0.0 | 2.4 | 0.0 |
| 3 | 0.8 | 0.0 | 0.4 | 0.0 |
| 4 | 0.3 | 0.0 | 0.0 | 0.0 |
| 5 | 0.2 | 0.0 | 0.0 | 0.0 |
| 6 | 0.0 | 0.0 | 0.0 | 0.0 |
| 8 | 0.0 | 0.0 | 0.0 | 0.0 |
| 10 | 0.0 | 0.0 | 0.0 | 0.0 |
| 12 | 0.0 | 0.0 | 0.0 | 0.0 |
| 14 | 0.0 | 0.0 | 0.0 | 0.0 |

### Carrier offset at +10 dB SNR

| offset | reference 20 | coherent 20 | reference 127 | coherent 127 |
|---|---|---|---|---|
| -200 kHz | 0.0 | 0.0 | 0.0 | 0.0 |
| -200 kHz, inverted | 0.0 | 0.0 | 0.0 | 0.0 |
| -100 kHz | 0.0 | 0.0 | 0.0 | 0.0 |
| -100 kHz, inverted | 0.1 | 0.0 | 0.0 | 0.0 |
| -50 kHz | 0.1 | 0.0 | 0.4 | 0.0 |
| -50 kHz, inverted | 0.4 | 0.0 | 0.4 | 0.0 |
| +0 kHz | 0.5 | 0.0 | 0.4 | 0.0 |
| +0 kHz, inverted | 0.4 | 0.1 | 0.8 | 0.0 |
| +50 kHz | 0.2 | 0.0 | 0.0 | 0.0 |
| +50 kHz, inverted | 0.3 | 0.0 | 0.8 | 0.0 |
| +100 kHz | 0.2 | 0.0 | 0.4 | 0.0 |
| +100 kHz, inverted | 0.0 | 0.0 | 0.8 | 0.0 |
| +200 kHz | 0.5 | 0.0 | 0.4 | 0.0 |
| +200 kHz, inverted | 0.5 | 0.0 | 0.0 | 0.0 |
| +250 kHz | 2.0 | 5.7 | 2.8 | 8.0 |
| +250 kHz, inverted | 1.8 | 4.7 | 2.4 | 4.0 |
| +300 kHz | 27.2 | 36.1 | 24.0 | 34.8 |
| +300 kHz, inverted | 26.5 | 34.4 | 24.8 | 40.0 |

### Carrier offset at 0 dB SNR

| offset | reference 20 | coherent 20 | reference 127 | coherent 127 |
|---|---|---|---|---|
| -200 kHz | 9.8 | 0.0 | 22.8 | 0.0 |
| -200 kHz, inverted | 10.1 | 0.0 | 26.8 | 0.0 |
| -100 kHz | 3.6 | 0.0 | 7.6 | 0.0 |
| -100 kHz, inverted | 3.1 | 0.0 | 6.4 | 0.0 |
| -50 kHz | 2.7 | 0.0 | 6.0 | 0.0 |
| -50 kHz, inverted | 2.2 | 0.0 | 5.2 | 0.0 |
| +0 kHz | 2.4 | 0.0 | 2.8 | 0.0 |
| +0 kHz, inverted | 3.0 | 0.0 | 4.8 | 0.4 |
| +50 kHz | 2.4 | 0.0 | 4.0 | 0.0 |
| +50 kHz, inverted | 2.5 | 0.0 | 6.0 | 0.0 |
| +100 kHz | 3.0 | 0.0 | 6.4 | 0.0 |
| +100 kHz, inverted | 2.5 | 0.0 | 6.8 | 0.0 |
| +200 kHz | 12.6 | 0.4 | 28.8 | 1.2 |
| +200 kHz, inverted | 11.9 | 0.0 | 26.0 | 0.0 |
| +250 kHz | 46.0 | 4.5 | 71.2 | 7.6 |
| +250 kHz, inverted | 44.9 | 3.4 | 67.2 | 7.2 |
| +300 kHz | 97.4 | 30.8 | 99.6 | 32.0 |
| +300 kHz, inverted | 97.0 | 26.8 | 100.0 | 34.4 |

### Amplitude (peak LSB; above 511 it clips), +6 dB SNR

| amplitude | reference 20 | coherent 20 | reference 127 | coherent 127 |
|---|---|---|---|---|
| 1 | 0.2 | 0.0 | 1.2 | 0.0 |
| 1.5 | 1.2 | 0.0 | 1.2 | 0.0 |
| 2 | 1.0 | 0.0 | 0.8 | 0.0 |
| 3 | 0.6 | 0.0 | 1.2 | 0.0 |
| 5 | 0.8 | 0.0 | 1.2 | 0.0 |
| 10 | 1.0 | 0.0 | 0.8 | 0.0 |
| 50 | 1.0 | 0.0 | 1.2 | 0.0 |
| 300 | 1.1 | 0.0 | 1.2 | 0.0 |
| 500 | 0.7 | 0.0 | 2.0 | 0.0 |
| 1000 | 0.6 | 0.0 | 0.8 | 0.0 |
| 2000 | 0.4 | 0.0 | 0.8 | 0.0 |

### DC offset relative to the amplitude (on I and, negated, on Q), +10 dB SNR

| DC / A | reference 20 | coherent 20 | reference 127 | coherent 127 |
|---|---|---|---|---|
| 0.0 | 0.4 | 0.0 | 0.4 | 0.0 |
| 0.1 | 0.2 | 0.0 | 0.8 | 0.0 |
| 0.2 | 0.2 | 0.0 | 0.8 | 0.0 |
| 0.4 | 0.2 | 0.0 | 0.4 | 0.0 |
| 0.7 | 100.0 | 0.0 | 100.0 | 0.0 |
| 1.0 | 100.0 | 0.0 | 100.0 | 0.0 |

### Seams every 1024 samples, amplitude 150, +10 dB SNR

| seam | reference 20 | coherent 20 | reference 127 | coherent 127 |
|---|---|---|---|---|
| 0 samples garbage | 0.4 | 0.0 | 0.4 | 0.0 |
| 16 samples garbage | 0.3 | 0.0 | 0.4 | 0.0 |
| 32 samples garbage | 0.6 | 0.0 | 1.6 | 0.0 |
| 48 samples garbage | 1.3 | 0.0 | 3.6 | 0.0 |
| 1 samples lost | 100.0 | 0.0 | 100.0 | 0.0 |
| 2 samples lost | 100.0 | 0.0 | 100.0 | 0.0 |
| 3 samples lost | 100.0 | 0.0 | 100.0 | 0.0 |
| 4 samples lost | 100.0 | 0.0 | 100.0 | 0.0 |
| 5 samples lost | 100.0 | 23.5 | 100.0 | 50.4 |
| 6 samples lost | 100.0 | 86.2 | 100.0 | 89.2 |
| 7 samples lost | 100.0 | 96.8 | 100.0 | 98.0 |
| 8 samples lost | 100.0 | 100.0 | 100.0 | 100.0 |

### Seams every 1024 samples, amplitude 20, +10 dB SNR

| seam | reference 20 | coherent 20 | reference 127 | coherent 127 |
|---|---|---|---|---|
| 0 samples garbage | 0.5 | 0.0 | 0.4 | 0.0 |
| 16 samples garbage | 0.3 | 0.0 | 0.4 | 0.4 |
| 32 samples garbage | 1.1 | 1.3 | 1.6 | 6.4 |
| 48 samples garbage | 1.5 | 0.9 | 3.6 | 2.8 |
| 1 samples lost | 100.0 | 0.0 | 100.0 | 0.0 |
| 2 samples lost | 100.0 | 0.0 | 100.0 | 0.0 |
| 3 samples lost | 100.0 | 0.0 | 100.0 | 0.0 |
| 4 samples lost | 100.0 | 0.0 | 100.0 | 0.0 |
| 5 samples lost | 100.0 | 25.5 | 100.0 | 49.6 |
| 6 samples lost | 100.0 | 85.7 | 100.0 | 88.4 |
| 7 samples lost | 100.0 | 96.6 | 100.0 | 98.4 |
| 8 samples lost | 100.0 | 100.0 | 100.0 | 100.0 |

### Another 802.15.4 signal, +15 dB SNR

| interferer | reference 20 | coherent 20 | reference 127 | coherent 127 |
|---|---|---|---|---|
| -9 dB at +0 MHz | 1.0 | 1.5 | 0.8 | 0.8 |
| -6 dB at +0 MHz | 1.1 | 1.1 | 0.4 | 0.4 |
| -3 dB at +0 MHz | 2.2 | 1.4 | 2.0 | 1.2 |
| +0 dB at +0 MHz | 100.0 | 49.0 | 100.0 | 50.4 |
| +3 dB at +0 MHz | 100.0 | 99.0 | 100.0 | 98.8 |
| +6 dB at +0 MHz | 100.0 | 100.0 | 100.0 | 100.0 |
| +0 dB at +5 MHz | 0.9 | 0.4 | 1.6 | 0.8 |
| +6 dB at +5 MHz | 2.0 | 4.2 | 3.6 | 2.8 |
| +12 dB at +5 MHz | 99.2 | 51.4 | 100.0 | 62.8 |
| +18 dB at +5 MHz | 100.0 | 100.0 | 100.0 | 100.0 |
| +24 dB at +5 MHz | 100.0 | 100.0 | 100.0 | 100.0 |
| +0 dB at -5 MHz | 1.4 | 0.2 | 1.6 | 0.0 |
| +6 dB at -5 MHz | 2.8 | 4.8 | 2.8 | 4.0 |
| +12 dB at -5 MHz | 99.4 | 47.5 | 100.0 | 60.4 |
| +18 dB at -5 MHz | 100.0 | 100.0 | 100.0 | 100.0 |
| +24 dB at -5 MHz | 100.0 | 100.0 | 100.0 | 100.0 |

### Six frames back to back without a pause

| SNR dB | reference 20 | coherent 20 | reference 127 | coherent 127 |
|---|---|---|---|---|
| 0 | 2.8 | 0.0 | 6.7 | 0.0 |
| 5 | 0.9 | 0.0 | 0.4 | 0.0 |
| 10 | 0.1 | 0.0 | 0.0 | 0.0 |
| 15 | 0.1 | 0.0 | 0.0 | 0.0 |

### Noise only

| variant | seconds | locks/s | SFD events | good frames |
|---|---|---|---|---|
| reference | 10.0 | 119 | 0 | 0 |
| coherent | 10.0 | 561 | 0 | 0 |

### Host speed (relative comparison only)

| what | ns per sample |
|---|---|
| zb_demod_feed, reference, noise | 0.65 |
| zb_demod_feed, reference, 95 % in a frame | 0.57 |
| zb_demod_feed, coherent, noise | 0.56 |
| zb_demod_feed, coherent, 95 % in a frame | 0.64 |
| zb_mod_render, no LUT | 1.95 |
| zb_mod_render, LUT | 0.07 |
| zb_energy_add, stride 8, per sample of the block | 0.059 |
