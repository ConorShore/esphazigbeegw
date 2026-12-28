# A gateway firmware for the original ESP32: design and open decisions

What a port of `firmware/rcp` to the ESP32-DevKitC-V4 would look like, written before any of it exists.
It rests on [research/09](09-esp32-wroom-32e.md) (what the chip offers) and
[M15](../measurements/M15-esp32-bringup.md) (what was measured, receive only). Nothing here has been built
except where a measurement is cited. Two things need a decision by the owner: the flash layout (section 6)
and the demodulator setting (section 5).

Labels: **[M]** measured in M15. **[V]** read in code. **[D]** arithmetic. **[P]** proposal.

---

## 0. Summary

**Since this note was written** the first transmit tests were made
([M15](../measurements/M15-esp32-bringup.md#transmit-2026-12-28)): the front-end sequence of section 4
transmits, but nothing the playback engine plays was received. Sections 4 and 7 describe a transmit path
that does not exist yet; risk 1 of section 8 has occurred. Three further leads were followed
([M15](../measurements/M15-esp32-bringup.md#three-further-leads-2026-12-28-later)) with the same result; one
is left, and it needs a Wi-Fi channel. Then a transmitter that does not use the engine was built and
works ([M15](../measurements/M15-esp32-bringup.md#transmitting-with-the-stepped-tone-generator-2026-12-28-night)):
the processor steps the vendor's tone generator once per chip. Sections 4 and 7 would have to be rewritten
for it: no sample memory, no chaining, one core busy for the length of a frame. The RCP firmware has since
been brought up with a second driver next to the S3's instead of the chip layer of section 2
([M16](../measurements/M16-esp32-rcp.md)); `firmware/rcp_esp32/partitions.csv` is option A of section 6. Until that is solved the rest of this design has
no use beyond a receiver.

- The portable components (`zb_phy`, `zb_mac`, `spinel`) and the boundary `rcp_radio_ops_t` stay as they are.
- `sdr_radio` today is two things in one file: the radio loop (blocks, frames, acknowledgements, CSMA,
  commands) and the chip (registers, memory banks, front end). The proposal is to split it there, into a
  loop that is the same for both chips and a small chip layer with one implementation per chip, chosen by
  the build system.
- Three parts of the loop cannot be shared as they are, because the ESP32 has two memory halves where the
  S3 has three banks: staging an acknowledgement, refilling a long frame, and the ring length.
- Whether any of the transmit side works is unknown until a frame has been sent and received
  (experiments in section 7). The design below is therefore a plan with stated assumptions, not a result.

## 1. What differs

| | ESP32-S3 | ESP32 | Source |
|---|---|---|---|
| Capture memory | three banks of 16,384 words | two halves of 8,192 words | [M] |
| Ring | 16,384 samples, 1,024 us | 8,192 samples, 512 us | [M] |
| Memory owner | one-hot field, plain register | `MAC_DUMP_MODE` in the DPORT range: 2 lower half, 1 upper, 3 both | [M] |
| Reading memory the engine owns | not usable | not usable | [M] |
| Spare memory for transmit | bank 0, never captured into | none | [D] |
| Capture control / index | `0x60033d5c` / `60` | `0x60033d90` / `94`, plus ADC forced on | [V] |
| Playback control | `0x60033d64`, started by a trigger pulse 20 us after arming | `0x60033d98`; runs without a trigger, and with bit 19 set it did not finish | [M] |
| Sample word | bits 31:28 zero | bits 31:28 mostly 2; bit 27 set in some words with a forced gain | [M] |
| Receive gain | index 0 to 82, forced through the driver | index 0 to 72; lost on every `rom_pbus_workmode` | [M], [V] |
| Transmit gain | 18-step ladder | `pa` code and `bb` code, 16 listed `pa` values | [V] |
| Front end to transmit | driver function | sequence rebuilt from vendor routines, untested | [V] |
| Demodulator, default build | 11,440 cycles per block | 12,247 | [M] |
| IRAM | about 350 KiB shared with data | 128 KiB | [V] |
| DC offset | a few LSB | (-21, -14) LSB at gain 64, moving with channel and gain | [M] |
| Flash | 16 MB, bootloader at `0x0` | 4 MB, bootloader at `0x1000` | [V] |
| UART0 | GPIO43/44, CH343P | GPIO1/3, CP2102N | [V] |

## 2. The split [P]

```
firmware/components/
  sdr_radio/            the loop, as today, without register addresses
    src/sdr_rt.c        calls the chip layer through sdr_chip.h
    include/sdr_chip.h  the chip layer's interface
  sdr_chip_esp32s3/     wraps the pinned esp_sdr driver; today's register code moves here unchanged
  sdr_chip_esp32/       drives the registers directly, from firmware/bringup_esp32
  board/                pins and names per board, selected by Kconfig
```

- `firmware/rcp/CMakeLists.txt` adds one of the two chip components according to `IDF_TARGET`. No `#ifdef`
  on the chip in `sdr_rt.c`, `sdr_ops.c` or the portable components.
- The chip layer is called once per block from a loop that has 15,360 cycles. Its hot functions are
  `static inline` in a header that the chip component provides (`sdr_chip_impl.h`), so the split costs no
  call. The S3 build must produce the same machine code for the loop as today; comparing the two images'
  `sdr_radio` object is the check.
- The fetched driver stays S3 only and is not patched. The ESP32 component does not link it. `sdr_os` is
  used by both for its cycle counter and mutex; its console file is S3 only and has to be left out of the
  ESP32 build, which means listing its sources ourselves or providing the few helpers in `board`.

### 2.1 Interface sketch

| Function | Meaning | S3 | ESP32 |
|---|---|---|---|
| `SDR_CHIP_RING` | samples per ring and per memory unit | 16,384 | 8,192 |
| `SDR_CHIP_UNITS` | memory units capture alternates between | banks 1, 2 | halves 0, 1 |
| `chip_words(unit)` | start of a unit | `0x3fcb0000 + n * 64 KiB` | `0x3ffe8000 + n * 32 KiB` |
| `chip_capture_start(unit)` / `_stop()` | ring on, into this unit | as `rx_start` today | M15's `listen_start` |
| `chip_capture_switch(unit)` | engine moves to the other unit; index runs on | usage register | `_DPORT_REG_WRITE` of the mode |
| `chip_capture_index()` | write position | `0x60033d60` | `0x60033d94` |
| `chip_rx_gain(index)`, `chip_rx_gain_seen(word)` | force the gain; gain field of a sample without flag bits | driver | register, masked to 7 bits |
| `chip_tune(mhz)` | retune, front end to receive | `esp_sdr_set_freq` | as in bring-up |
| `chip_to_tx(step)` / `chip_to_rx()` | turn the front end around | `esp_sdr_dac_begin` / `_end` | `tx_on` / `tx_off` of the bring-up |
| `chip_play(unit, count)` / `chip_play_done()` | start playback of a unit, poll for its end | control + trigger | control only |
| `chip_tx_steps`, `chip_tx_step_dbm(step)` | the power ladder | 18 | to be measured |

The sentinel that marks a planned switch point (`0xa5a0055a`) works on both chips: no sample has `a` in its
top four bits.

## 3. Receive [P]

The loop of `sdr_rt.c` ports with two constants changed. M15 ran exactly that port for 34 runs of 20 s
without a bad seam or a stall.

- **Ring.** 8,192 samples. The overrun guard (13,000 samples behind on the S3) becomes about 6,500, 406 us.
  The largest lag seen was 3,793 with the default demodulator and 779 with one search phase, plus two
  unexplained 2,150 to 2,200 on a channel without frames [M]. The margin is half the S3's.
- **Gain.** Forced index 64, as on the S3: noise 30 dB above 1 LSB² in 16 MHz, 24 dB below clipping [M].
  It must be applied again after every return from transmit [V].
- **Energy and RSSI.** `zb_energy` must remove DC here: the offset reaches 61 LSB at gain 72 and 21 at 64,
  against a noise of 32 LSB rms at 64 [M]. The S3 loop assumes it is negligible. Calibration constants
  (slope, offset) have to be measured for this chip.
- **PHY tracking.** `CONFIG_ESP_PHY_DISABLE_PLL_TRACK` as on the S3; effect not measured.
- **Core 1** runs the loop with interrupts masked, as on the S3. `CONFIG_ESP_INT_WDT_CHECK_CPU1=n`.

## 4. Transmit [P]

Everything in this section assumes that the playback engine drives the DAC, that `MAC_DUMP_MODE` selects
the memory it reads the way it selects the memory capture writes, and that the front-end sequence works.
None of the three has been shown.

### 4.1 Acknowledgements

14,100 words at 40 MS/s, 352.5 us. The S3 keeps the waveform staged in bank 0 and patches seven symbols
while the frame arrives. Here both halves belong to the receiver until the frame ends.

What the receiver actually overwrites depends on the ring length. A ring of 8,192 uses both halves
entirely. Two alternatives:

| | A: play in two parts | B: small ring |
|---|---|---|
| Idea | Keep a rendered acknowledgement in ordinary RAM (56 KiB). After the frame end, copy what the lower half needs and start; copy the upper half's part while the lower half plays | Capture with a ring of 2,048 at the start of each half, so 6,144 words per half are never touched by the receiver and hold the staged acknowledgement |
| Copy before the start | 8,192 words | 2,048 words in each half, the first of them before the start |
| Time for it [D] | 8,192 words at 3 cycles is 102 us. The S3 has 81 us of slack at this point; here the frame end arrives later | 2,048 words, 26 us |
| Cost | Too slow unless the fixed part (preamble, SFD, length: symbols 0 to 12) stays in place between acknowledgements and only what the receiver overwrote is restored: that is all of it with this ring | Ring of 128 us: the loop may be 2 blocks behind at most, against 6 today. M15's largest lag with one search phase was 779 samples; 2,202 was seen twice without frames |
| Seam | One, between the halves: 12.8 symbols in | The same |

**B is the plan**, with a ring of 4,096 (256 us, 4,096 words per half left for the waveform) as the
fallback if 2,048 overruns: then the copy is 4,096 words before the start and the same again during
playback. Both need the playback engine to continue from one half into the other, which is experiment T3.

If playback cannot be chained across halves at all, an acknowledgement does not fit one half (8,192 words
of 14,100) and this chip cannot acknowledge. That would end the port as a gateway.

**Deadline [D].** Frame end to first sample: 192 us. Frame end known after 22 to 82 us with one search
phase [M]. Front end to transmit: 84 us on the S3, not measured here; the bring-up's `tx_on` contains a
gain-table write, six front-end writes and a settle time, and part of it runs from flash. Copy: 26 us (B).
Sum with the S3's turnaround: 132 to 192 us. There is no margin until the turnaround is measured and the
late frame ends are understood.

### 4.2 Data frames

Up to 170,260 words. The S3 plays 24 symbols per bank and renders the next bank on core 0 meanwhile. Here:
12 symbols per half, 7,680 words, 192 us of playback, during which the other half is rendered. The S3
needs 4 cycles a word with the table, 30,720 cycles or 128 us for 12 symbols [D]; on the LX6 about 7 % more.
That is 71 % of the time available, against 55 % on the S3, and there are twice as many seams (22 in a
full-length frame). The rendering table is 40 KiB of RAM, which is available (150 KiB of heap in bring-up).

### 4.3 Power

No ladder exists. The vendor's own table gives 16 `pa` codes over 40 dB and `bb` codes over 12 dB, in
quarter dB relative to its default [V]. A ladder for `set_tx_power` would be built from those and checked
against a receiver; absolute power is as unknown as on the S3. The lowest pair is the starting point for
every test.

## 5. Processor budget and the demodulator setting

| | Two search phases | One |
|---|---|---|
| Loop average, of 15,360 cycles | 13,350 to 13,650 (87 to 89 %) | 10,330 to 10,490 (67 to 68 %) |
| Frame end known after | 24 to 198 us | 22 to 82 us |
| Sensitivity | reference | about 2 dB worse on the S3; not measured here |

With two phases the loop cannot acknowledge in time. **Proposal: build this chip with one search phase**,
set in the ESP32 project's CMake as the bring-up already does, not in the component. The S3 keeps two.
**Decision wanted:** accept about 2 dB for this chip, or first look for the cycles elsewhere (the
demodulator was tuned for the LX7; nothing was tried for the LX6).

The product loop also measures energy, parses MAC headers and drives transmissions in the same budget. M15
had none of that, so its 68 % is a lower bound.

## 6. Flash layout: a decision

`firmware/rcp/partitions.csv` puts the two update slots at `0x10000` and `0x310000`, 3 MiB each. The update
app writes the unused slot and one `otadata` sector, and refuses a board whose layout differs
([RCP firmware](../RCP-FIRMWARE.md#updates)). The image is 250 KiB. A 4 MB chip cannot hold the second slot.

| Option | What changes | For | Against |
|---|---|---|---|
| **A. A second layout for 4 MB boards** | New `partitions-4mb.csv`: slots at `0x10000` and `0x200000`, 1,984 KiB each. The ESP32 build uses it. Releases get a second file; the manifest and the app learn "board type" and take slot addresses from it | S3 boards in use are untouched. It is the "one firmware file per board" step that [roadmap goal 3](../ROADMAP.md#3-other-boards-and-other-chips) plans anyway | The app, the manifest and the release checks all need the board notion before the first ESP32 release |
| B. One layout for all boards | Shrink both slots to fit 4 MB everywhere | One table, one set of addresses in the app | Every installed S3 board has slot 1 at `0x310000`. Moving it means rewriting the partition table in the field, which the app does not do and which bricks the board if interrupted. Still needs a second release file, because the chips differ |
| C. ESP32 without update slots | One application partition; updates only by cable | Nothing to change in the app | The app cannot update the board at all. Not a product |

**Decided 2026-12-29: A**, two slots of 1,984 KiB; `firmware/rcp_esp32/partitions.csv` has it. The app, the
manifest and the release files are not adapted yet.

**Recommendation at the time of writing: A**, and not before the radio works: until then the ESP32 builds are bring-up and test
images flashed by cable, which need no release file. Nothing in the release pipeline, the update app or the
S3 partition table has been changed.

Also different and to be handled with A: the bootloader sits at `0x1000` on this chip; the app's chip check
(`ESP32-S3`, 16 MB) and the version string (`ESP32S3`) name the S3; the USB ID the tools search for is the
CH343P's.

## 7. Order of work when a second board is here

Each step stops the port if it fails. T1 to T4 transmit and need the owner's agreement to a channel.

| | Step | Shows |
|---|---|---|
| T1 | 5-octet frames from the ESP32 at the lowest gain, S3 listening | that played samples reach the antenna, and with which front-end variant |
| T2 | The same with different tones in the two halves and each `MAC_DUMP_MODE` | which memory playback reads |
| T3 | One playback started as the other ends, in both orders | whether halves can be chained, and the gap |
| T4 | Receive, then transmit: time from the last captured sample to the first played one | the turnaround, and with it the acknowledgement deadline |
| R1 | Frames from the S3 at falling power, both demodulator settings on the ESP32 | error rate and what one search phase costs |
| R2 | 921600 baud, large writes, through the CP2102N | the host link |
| P1 | The chip layer split on the S3 alone, images compared | that the S3 is unchanged |
| P2 | `sdr_chip_esp32`, `firmware/rcp` for the ESP32, `spinel_probe.py`, `rcp_check.py` | an RCP |
| P3 | A real device paired | a gateway |

## 8. Risks

| # | Risk | Consequence |
|---|---|---|
| 1 | Playback does not reach the DAC, or cannot be chained across halves | No transmit, or no acknowledgement: receiver only |
| 2 | Turnaround plus late frame ends exceed 192 us | Late acknowledgements; devices retry and may not join |
| 3 | The ring overruns with the small ring of plan B | Lost frames; fall back to 4,096 |
| 4 | Rendering the next half takes longer than it plays | Long frames fail. Short ones (most Zigbee traffic) are not affected |
| 5 | 128 KiB of IRAM is not enough for the loop, the demodulator and the modulator | Code in flash on the radio core: slower, and unsafe during flash writes |
| 6 | The board dropped off USB twice, both times without the transmit chain on (M15) | Unreliable tests until the USB path is sorted out; with the transmit chain on the current rises further, so the board may need its own supply |
