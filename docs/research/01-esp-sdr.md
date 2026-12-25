# 01 - ESPARGOS/esp-sdr on the ESP32-S3

Scope: what esp-sdr does on the ESP32-S3, and what we can take from it for an 802.15.4 coordinator radio.

Source read: `esp-sdr` at commit `3ab3b65` (2026-11-16). Paths without a prefix are relative to that repo. `zb:` means the `daniloc/esp32s3-zigbee-sdr` clone at `c87432a`. Nothing was built, flashed or measured.

Evidence labels:

- **[V]** read directly in source or register headers.
- **[D]** stated by a project's own docs or comments. Not reproduced by us.
- **[I]** our inference or arithmetic.

## 1. Bottom line

1. esp-sdr is **receive-only**. It has no I/Q transmit path. TX on the S3 does exist elsewhere: NoModem, which the Zigbee reference depends on, adds it.
2. The S3 has a hardware sample-dump engine that writes 10-bit I + 10-bit Q, one 32-bit word per sample, into SRAM at **80, 40 or 16 MS/s**. 16 MS/s is the lowest S3 rate. That is 8 samples per chip at 2 Mchip/s.
3. Truly gapless 16 MS/s capture works, by rotating the engine across 64 KiB SRAM banks while it runs.
4. esp-sdr's own ring loop is **not usable as-is** for an 802.15.4 MAC. It hands data over in units of about 768 us (the ACK turnaround is 192 us), masks interrupts for the whole run, and only outputs spectra or I/Q at 250 kS/s and below.
5. The radio is taken over completely. Wi-Fi networking cannot run at the same time.
6. The code is GPL-3.0-or-later. The technique is free to reimplement, and eSpDR provides a 0BSD S3 receiver to work from.

## 2. How raw I/Q is captured

### 2.1 Mechanism ("the bypass")

Normally ADC samples feed the fixed-function Wi-Fi/BT modem. A factory-test block (the vendor function `adctrig` in `librftest.a`) can instead copy the same samples to SRAM. "Bypass" means the CPU reads those words and ignores the modem. It is not a new RF path: antenna, LNA, mixer, analog filter and ADC are the normal ones (`docs/how-it-works.md:3-31`) [D].

`adctrig` is declared at `main/targets/esp32s3/receiver.c:38`, but the S3 code never calls it. It programs the registers directly [V].

No sample interrupt or DMA descriptor is involved. Completion and progress are **polled** [V].

### 2.2 S3 registers and memory

| Address | Role | Evidence |
| --- | --- | --- |
| `0x60033d5c` | Dump control | `receiver.c:177-198`, `ring_capture.c:111` |
| `0x60033d60` | Write index (masked to 14 bits) | `ring_capture.c:112,1731` |
| `0x60033d90` | Lane select. `0x000c2040` = bytes 0,1,2,3 = I/Q word | `receiver.c:178`, `ring_capture.c:113,117` |
| `0x600c101c[3:0]` | SRAM bank owner, one bit per 64 KiB bank | `receiver.c:37,180`, `ring_capture.c:114,130` |
| `0x3fcb0000`, `0x3fcc0000`, `0x3fcd0000` | Banks 0, 1, 2 | `ring_capture.h:21-26` |

`0x600c101c` is in fact a named ESP-IDF register, `SENSITIVE_INTERNAL_SRAM_USAGE_3_REG`, with field `MAC_DUMP_USAGE` in bits 3:0 ([sensitive_reg.h, v5.3.2](https://github.com/espressif/esp-idf/blob/v5.3.2/components/soc/esp32s3/include/soc/sensitive_reg.h), line 109; base `0x600C1000`) [V]. The `0x60033dxx` registers are undocumented.

Dump control bits on the S3:

| Bits | Meaning | Evidence |
| --- | --- | --- |
| 0-14 | Sample count (snapshot) | `docs/how-it-works.md:88-95` |
| 15 | 40 MS/s | `receiver.c:181-183` |
| 16 | 16 MS/s ("hardware path", checked against a USRP B210 per the comment) | same |
| 14 + 17 | Circular mode, `0x00024000` | `ring_capture.c:116` |
| 18 | Done | `receiver.c:195` |
| 19 | Trigger pulse | `receiver.c:192-194` |
| 20+ | Source. 0 = I/Q | `receiver.c:185` |
| 31 | Run / enable | `ring_capture.c:115` |

The Zigbee reference writes the identical configuration: `BIT(31)|BIT(17)|BIT(16)|BIT(14)` and lane `0xc2040` (`zb:src/live.h:214-216`) [V]. eSpDR documents the same values independently ([RADIO.md](https://github.com/h0m3us3r/eSpDR/blob/main/docs/RADIO.md)) [D]. Three codebases agree, so confidence is high.

**Memory cost.** All three banks (192 KiB, both DRAM and IRAM aliases) are removed from the heap (`receiver.c:31-34`). The linker asserts `_iram_end <= 0x403a0000` and `_data_end`/`_bss_end <= 0x3fcb0000` (`sram_guard.ld`) [V]. esp-sdr avoids a fourth bank because it "holds ROM data" (`ring_capture.h:22`). eSpDR uses it, but saves and restores ROM working memory around a run [D].

### 2.3 PHY / ROM / blob symbols used on the S3

- Tuning: `set_chanfreq`, `set_rf_freq_offset`; wrapped `chip_v7_set_chan_ana`.
- RX front end: `rom_pbus_workmode`, `rom_pbus_xpd_rx_on`, `rom_pbus_xpd_tx_off`, `rom_set_rxclk_en`, `stop_tx_tone` (`receiver.c:39-50,128-137`).
- Analog I2C: `rom_chip_i2c_readReg` / `writeReg`. Block `0x67` regs 4/5 are the RX filter; `0x65:0[4]` is the 5/6 LO divider.
- Gain: `rom_rx_gain_force`, `g_phyFuns[11]`, wrapped `set_rx_gain_table`, plus readback from `0x60006118` / `0x6000611c` (`rx_gain_verify.c:14-61`).
- Calibration: `phy_param` (state word at offset 288), wrapped `set_rx_gain_cal_dc` (`rx_recalibration.c:197-200`, `rx_calibration_state.c:100-107`).
- `librftest` is linked through `CONFIG_ESP_PHY_ENABLE_CERT_TEST=y`, which forces a stub `cmd_parse` (`receiver.c:97-104`).

The code warns that these ABIs and the `phy_param` offsets belong to the **pinned** PHY archive (`rx_recalibration.c:6-8`, `rx_gain_verify.c:1-3`). Changing the ESP-IDF version can silently break calibration and gain. The capture registers themselves are silicon, not blob, so they should be stable [I].

## 3. Sample format, rates, bandwidth

- Word: I in bits 0-9, Q in bits 10-19, two's complement; bits 20-27 gain index (`docs/how-it-works.md:110-129`) [D]. The unpackers confirm the I/Q positions (`ring_capture.c:415-416`) [V].
- **Spectrum is inverted.** Raw data is (I, -Q): RF above the LO appears at negative frequency (`docs/protocol.md:43-48`, `docs/iq-stream.md:33-36`). A demodulator must conjugate, or accept the opposite rotation sign.
- Rates: 80, 40, 16 MS/s only (`burst_limits.h`, S3 branch; `README.md` chip table). The 4-20 MS/s rates belong to C5/C61/S31.
- Analog filter: about 13-69 MHz two-sided, via a 6-bit code (`rx_bandwidth.h`, S3 curve). The figures are approximate noise widths, measured at 2300 MHz, gain 75. Code 60 is the last characterized point; raw codes 61-63 exist but have no published width.

Consequences for 802.15.4 [I]:

- 16 MS/s covers LO +/-8 MHz. With the filter at 13 MHz, the 2 MHz-wide signal passes easily.
- The filter cannot isolate one channel. Neighbours at +/-5 MHz sit inside the passband, so adjacent-channel rejection must be digital.
- 40 MS/s on the S2 is plain sample-skipping with no digital filter (`docs/rx-controls.md:222-226`). For the S3 at 16 MS/s this is unstated, so assume aliasing and use the narrowest filter.

## 4. Snapshot vs continuous

### 4.1 Snapshot (`CAP`)

`capture()` (`receiver.c:157-215`): fill the buffer with a marker, set lanes, give bank 2 to the engine, trigger, poll done with a 20 ms timeout, take the bank back, verify no marker remains. Maximum 16,380 samples: 205 us at 80 MS/s, **1.02 ms at 16 MS/s**. The CPU cannot read the bank until the capture ends.

A maximum 802.15.4 PPDU is 133 bytes = 4.256 ms, so a snapshot can hold only about 32 bytes on air. Snapshots suit bring-up and offline analysis, not a receiver [I].

### 4.2 Gapless ring (`ring_capture.c`)

- One 16,384-sample index runs continuously. Selecting another bank redirects the writer mid-stream.
- Core 0 switches banks after 12,288 samples (`ring_capture.h:30`), and finds exact boundaries by binary search over sentinel words (`ring_capture.c:230-260`). Each unit must start where the last ended, which proves continuity (`:1921`).
- Interrupts are masked for the **whole run** (`:1688` to `:2030`). Both watchdogs are disabled (`sdkconfig.defaults.esp32s3`).
- Core 1 is started **bare-metal** outside FreeRTOS (`CONFIG_FREERTOS_UNICORE=y`, `s3_core1.S`, `c1_start()` at `:1490`), runs from IRAM only, and never returns.

Timing at 16 MS/s, 240 MHz CPU [I, arithmetic from [V] constants]:

| Quantity | Value |
| --- | --- |
| CPU budget per sample, one core | 15 cycles |
| CPU budget per chip, one core | 120 cycles |
| Unit length before hand-over | 12,288 samples = 768 us |
| Full bank / wrap deadline | 16,384 samples = 1,024 us |
| 802.15.4 symbol / byte | 256 / 512 samples |
| RX-to-TX turnaround | 192 us = 46,080 cycles |

**The 768 us unit is four times the ACK turnaround.** The ring scheme is right; its threshold is wrong for a MAC. The Zigbee reference uses the same engine but swaps two banks every **1,024 samples (64 us, 15,360 cycles)** and decodes the just-released block (`zb:src/live.h:13,210-251`) [V]. It drops sentinels and accepts losing a few samples at each swap (`zb:src/live.h:208-209`).

It is **not** continuous reception. `listen()` runs in windows of at most 11.52 ms with interrupts masked on its core, stops at the first complete frame, and is restarted from `loop()` with a `delay(1)` between windows (`zb:src/main.cpp`) [V].

### 4.3 Decimated I/Q stream (`IQS`)

Core 1 runs two FIR stages at about 12 cycles per input sample (`docs/iq-stream.md:77-79`) [D], and decimates by 64-1024, giving **at most 250 kS/s** from 16 MS/s. It is refused over UART (`receiver.c:415-418`). 250 kS/s is far below the signal bandwidth, so this mode is useless for Zigbee.

### 4.4 Assembly routines

| File | Function | Purpose | Use to us |
| --- | --- | --- | --- |
| `s3_unpack.S` | `s3_unpack_iq10_win` | Unpack + window for FFT, ~3 cycles/sample (`ring_capture.c:409`) | Pattern only |
| `s3_firdot.S` | `s3_unpack_iq10_split` | Unpack to separate int16 I and Q arrays | High |
| `s3_firdot.S` | `s3_fir8_l32`, `s3_fir_split` | SIMD decimating FIR; stage 1 is fixed at 32 taps, step 8 | Generic one fits: it steps in multiples of 8 samples |
| `s3_firdot.S` | `s3_rot_fs4` | Shift by fs/4 (4 MHz) | Useful for offset-LO reception |
| `s3_core1.S` | `s3_core1_entry` | Bare-metal core 1 start | Avoid if we want FreeRTOS on both cores |
| `s3_fft_rnd.S` | FFT | Spectra | Energy scan at most |

Decimating by 8 gives 2 MS/s, only one sample per chip. A step of 4 (4 MS/s) would need a kernel change because the step must be a multiple of 16 bytes [I]. The Zigbee reference avoids FIRs altogether: it boxcar-integrates half-chips and does differential detection (`zb:src/live.h:178-205`).

## 5. Tuning, gain, calibration

### 5.1 LO

`s3_tune()` (`receiver.c:53-65`):

1. `rx_recalibrate(mhz)` if the frequency changed or DC calibration is stale.
2. `set_chanfreq(2412, 0)`.
3. `set_rf_freq_offset(0, mhz, offset_khz)` to program the PLL directly.

Zigbee frequencies 2405...2480 never fall on the Wi-Fi grid that takes the shortcut (2412 + 5n, 2484), so **every Zigbee channel uses direct PLL tuning** [I]. Resolution is 1 kHz through this call; the S3 is reported to receive from about 1.85 to 2.75 GHz (`docs/rx-controls.md:203-207`) [D]. All of channels 11-26 are well inside.

`prepare_rx()` adds a fixed 3 ms settle (`receiver.c:135`), on top of recalibration. That is fine for one fixed channel and slow for scanning. The delay is esp-sdr's choice, not a hardware limit: NoModem's optional "fast-lock" restores cached PLL words for up to 4 frequencies and settles in 300 us by default (`esp_sdr.c:64-130`) [V in source]. There is no trusted lock indicator (`docs/rx-controls.md:184-189`).

### 5.2 Gain

- Default is the hardware Wi-Fi AGC. It is built for Wi-Fi preambles and clips on strong continuous signals (`docs/rx-controls.md:92-97`) [D].
- Manual gain is a table index, up to 82 on the S3 (`burst_gain.h:39-40`), not dB. eSpDR measured about 1 dB/step over indices 35-76 [D].
- Forcing the gain can fail to latch. The code verifies the analog settings and retries four times (`rx_gain_verify.c:63-81`). The gain index in the sample word is **not** proof, because the forced field is copied there regardless (`rx_gain_verify.c:1-3`).

A gateway should use fixed manual gain at first. Hearing both near and far devices may later need our own slow AGC [I].

### 5.3 Calibration

- IQ imbalance: once at startup. DC offset: at each new frequency, or when the PHY replaces it (`docs/rx-controls.md:143-170`).
- **Startup and background PHY calibration can still transmit** (`docs/rx-controls.md:156-160`) [D].
- PLL tracking is not disabled in the S3 profile. It can disturb a capture in progress (`docs/rx-controls.md:164-170`). `CONFIG_ESP_PHY_DISABLE_PLL_TRACK` is used for H2/S31; for the S3, the effect is untested.

## 6. Transmit

**None in esp-sdr** [V]. `README.md` calls it receive-only; `prepare_rx()` turns TX off; a search of `main/` finds no TX enable, TX gain or DAC-trigger code.

The hardware can transmit from the same banks. Evidence outside esp-sdr:

- `zb:src/radio.h` and `live.h` call `esp_sdr_dac_begin`, `esp_sdr_tx_fire_frame` and write `0x60033d64` (control + 8) as the DAC trigger. Those come from [NoModem](https://github.com/jonathanmuller/NoModem/tree/894ad5ba5fbcc533729b2a003d1a88e1adf56fc5/components/esp_sdr), whose README says it added playback of computed I/Q.
- NoModem's DAC code accepts **80 or 40 MS/s**, 10-bit I/Q, same word layout, up to 16,380 words per bank, with 18 power steps (`esp_sdr_tx.c`, `esp_sdr_tx.h`) [V in source]. Only **40 MS/s** is reported working over the air (NoModem README, Zigbee reference) [D]. Treat 80 MS/s as unproven. 16 MS/s is rejected for TX.
- At 40 MS/s one bank lasts 409.5 us (about 12.8 bytes), so longer frames must chain or refill banks. NoModem documents a 14-sample hole (350 ns, 0.7 chip) at each bank seam.
- NoModem's `esp_sdr_tx_fire_frame` plays exactly three pre-filled banks, which caps a frame at about 1.2 ms. The Zigbee reference uses it only for MAC bodies up to 29 bytes (`zb:src/radio.h`, `stage()`).
- **Full-length frames are already solved in the Zigbee reference.** `zb:src/uplink.h` rotates the three banks, refilling 24 symbols (384 us) at a time while the DAC plays, for bodies up to 125 bytes [V]. Slowest reported refill is 50,837 of 92,160 cycles (`zb:docs/bench.md`) [D]. It masks interrupts for the whole frame, so up to about 4.3 ms.
- TX overwrites the RX banks, so a frame cannot be staged there while three-bank RX runs. The reference receives in banks 1 and 2 and keeps bank 0 for the ACK.
- RX-to-TX turnaround can skip the retune and the 3 ms settle: the reference sets `esp_sdr_turn_retune = false` and a 25 us settle (`zb:src/radio.h`, `init()`) [V]. The DAC starts at the arming write, about 20 us before the trigger pulse (`esp_sdr_tx.c`, comment above `fire_frame_exact`) [D].
- RX and TX share the LO and banks: **half duplex** [V, header comment]. An 802.15.4 radio needs only that.

## 7. Build and system requirements

| Item | Value | Evidence |
| --- | --- | --- |
| ESP-IDF | commit `25fe69f946311abdaf9ad56591f25fedbc20ac98`, which is a 6.2.0 **development** commit from master, 2026-07-11 | `firmware-targets.json`; [version.cmake](https://github.com/espressif/esp-idf/blob/25fe69f946311abdaf9ad56591f25fedbc20ac98/tools/cmake/version.cmake) |
| PHY library | `esp-phy-lib` `e294ff0` at that commit | GitHub contents API |
| Build | `idf.py`/CMake, component manager off for burst builds | `README.md`, `CMakeLists.txt` |
| Submodule | `esp-dsp` `a53a075`, **not checked out in our clone** | `git submodule status` |
| Config | 240 MHz, UNICORE, 2 MB flash, `-O2` (PERF), no Wi-Fi IRAM opts, no PSRAM | `sdkconfig.defaults.esp32s3` |
| Partitions | `partitions.csv` exists, but the S3 defaults do not select it | same |

`dependencies.lock` targets the S31 streaming build and is irrelevant to us.

The two reference stacks use **different SDKs and PHY libraries**. The Zigbee repo pins the ESP-IDF 5.3.2-era RF library (`zb:setup.sh`), under Arduino; NoModem itself advertises ESP-IDF 6.1.1. Proven calibration offsets for one cannot be assumed for another.

### Our board

The [Waveshare docs](https://docs.waveshare.com/ESP32-S3-LCD-1.28) list an ESP32-S3R2 (2 MB PSRAM), 16 MB flash, and a CH343P bridge on GPIO43/44.

- esp-sdr's default UART pins are 43/44 at 2 Mbaud, so its stock S3 image should talk over this board's USB-C port [I].
- Over UART, `CAP`, `RING` and `RINGCAP` work; continuous `SPEC` and `IQS` return `ERR transport` (`receiver.c:381-384,415-418`).
- An 8-bit 16,380-sample capture is 32,760 bytes, about 164 ms at 2 Mbaud. Raw 16 MS/s (32 MB/s at 8-bit) can never leave the chip. **All demodulation must run on the S3.**

### Wi-Fi / BT coexistence

Wi-Fi is initialised only to power and calibrate the radio: `WIFI_MODE_NULL`, power save off, promiscuous on (`receiver.c:524-531`). The firmware then retunes and re-routes the radio behind the driver's back, and ring runs mask all interrupts.

The Wi-Fi driver is not actually required. NoModem powers the radio with `esp_wifi_bt_power_domain_on()`, `wifi_module_enable()` and `esp_phy_enable(PHY_MODEM_WIFI)` and never starts the driver (`esp_sdr.c`, `radio_up()`); eSpDR calls `register_chipv7_phy` directly. Skipping the driver should save heap, which matters with 192 KiB reserved [I].

Simultaneous Wi-Fi networking is **not supported** by the design [V]. There is one LO and RF chain, so a Wi-Fi backhaul on the same chip could only be time-sliced, going deaf to Zigbee during Wi-Fi activity. No source we read demonstrates this [I].

## 8. Licence

- esp-sdr: GPL-3.0-or-later. Its README says only the code is covered, not the capture mechanism, and invites independent implementations under any licence.
- Copying or adapting its files makes our distributed firmware GPL-3.0-or-later, with source. Home use without distribution triggers no such duty.
- NoModem's `esp_sdr` is also GPL-3.0-or-later, and its `sdr_os` is AGPL-3.0-or-later (`zb:README.md`). The MIT label on the Zigbee repo does not cover the binary it builds.
- [eSpDR](https://github.com/h0m3us3r/eSpDR/blob/main/LICENSE) is **0BSD** and contains full S3 tuning, gain, filter and ring-capture code. It is the best permissive base for receive. It has no TX.
- GPL combined with Espressif's closed RF libraries is a real question for anyone distributing binaries. Not legal advice.
- Host software talking over serial is a separate program and is not normally affected.

## 9. Reuse assessment for a continuous 802.15.4 receiver

| Part | Verdict |
| --- | --- |
| Register recipe, bank map, circular mode, 16 MS/s | Reuse the technique directly |
| Heap reservation + linker guard | Reuse; essential, corruption is silent otherwise |
| Tuning, filter, verified manual gain | Reuse, pinned to a matching PHY library |
| DC/IQ recalibration policy | Reuse; keep tracking away from live RX |
| `s3_unpack_iq10_split`, `s3_fir_split`, `s3_rot_fs4` | Useful if we want a filtered/coherent receiver |
| Stock firmware + host tools | Use for first bring-up on our board |
| Ring loop | Rework: ~64 us blocks, no whole-run interrupt mask |
| `IQS`, `SPEC`, USB-JTAG queue | Not useful |
| Serial command protocol | Not useful; Home Assistant needs a coordinator protocol |
| Demodulator, sync, timing, ACK, TX | **Absent.** Must come from elsewhere |

## Implications for the gateway

1. Run RX at 16 MS/s, narrowest filter (code ~60), fixed gain, direct PLL tune, two banks swapped every ~64 us.
2. Budget one core almost entirely for RX. One core has 15 cycles per sample; the Zigbee reference's demodulator is sized to that same limit. The other core gets serial, MAC logic and ACK preparation.
3. A coordinator must listen continuously. The biggest gap versus the references is running RX indefinitely while UART interrupts and the MAC still work. Keep RX code and data in internal RAM, on a core with no other interrupts.
4. ACKs must be generated on-chip. A USB round trip cannot meet 192 us. The reference's `prepareAck()` always sends frame-pending = 0 and starts at the sequence byte, before the source address is known. A coordinator with sleepy children must set that bit per source, so the ACK path needs redesign, not just porting.
5. Reserve 192 KiB for banks from the start and budget the rest of internal SRAM tightly.
6. Pick **one** SDK + PHY library pair early. TX is only proven with NoModem's combinations, so start from TX's needs, not esp-sdr's.
7. Decide the licence before copying code. Fastest route: accept GPL-3.0-or-later. Permissive route: eSpDR (0BSD) for RX plus an independent TX.
8. For the Wi-Fi goal, plan on a second chip or a host-side network bridge, and keep the transport layer separate.

## Open questions / risks

- Does the S3's 16 MS/s path low-pass filter, or skip samples? It affects aliasing and sensitivity.
- What receive sensitivity is achievable? No project gives a packet error rate or dBm figure. The Zigbee repo reports many missed ACKs (`zb:docs/bench.md`).
- Can FreeRTOS keep running on one core while the other captures indefinitely without loss? esp-sdr never shows it for the S3. The Zigbee reference shows it only for windows up to 11.52 ms, with a FreeRTOS helper task on core 0.
- How often does background PHY/PLL tracking disrupt long reception, and is it safe to disable?
- How many samples are lost per simple bank swap without sentinels?
- Do SRAM bank conflicts between cores stall the RX loop? eSpDR gives each core its own instruction and capture banks specifically to avoid this (`esp32s3/src/capture.c`, header comment); it publishes no measurement.
- DC offset and LO leakage fall in the middle of the signal at zero IF. Is a 4 MHz offset LO worth the cycles?
- Out-of-spec radio use: calibration emissions, spectral mask and power are untested, with no compliance evidence.
- Does the stock S3 image work on this board? Untested here.

## Verification notes

Second pass on 2026-12-25 against the same clones, NoModem at `894ad5b`, and the live eSpDR, ESP-IDF and Waveshare pages. Source reading only: nothing was built or measured.

Changed:

- Section 6: 80 MS/s TX downgraded to "in code, unproven"; added the three-bank limit, the reference's refill-based long-frame transmitter (`uplink.h`), bank sharing, and the fast turnaround settings.
- Section 4.2: the Zigbee reference receives in short windows, not continuously.
- Section 5.1: the 3 ms settle is a software choice; NoModem has a faster path.
- Section 7: the Wi-Fi driver is not needed to bring the radio up.
- Section 3: conditions and limits of the filter-width figures.
- Implications: the reference's ACK cannot signal frame-pending.
- Open questions: corrected the eSpDR stall statement, which its source does not support, and narrowed the FreeRTOS question.

Confirmed from primary sources: capture registers and control bits, rates and word format, 768 us ring unit and interrupt masking, direct PLL tuning for channels 11-26, the ESP-IDF pin (6.2.0, 2026-07-11) and PHY submodule `e294ff0`, licences (esp-sdr GPL-3.0-or-later, eSpDR 0BSD), and the board's UART bridge on GPIO43/44.

Still unverifiable without hardware:

- Gapless capture at 16 MS/s. The code checks continuity, and `docs/iq-stream.md` reports 60 s gap-free streams, but we have not reproduced it.
- Whether the 16 MS/s path filters before decimating.
- RF turnaround: the Zigbee reference says its timing was never measured with a scope.
- TX power, spectral mask, sensitivity and packet error rate.
- Behaviour on this Waveshare board, including its ceramic antenna.
