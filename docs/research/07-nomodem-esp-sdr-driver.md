# NoModem `esp_sdr` driver: deep read for the Zigbee gateway

Sources (read only, nothing built or run on hardware):

| Short name | What | Pin |
|---|---|---|
| **NM** | `jonathanmuller/NoModem` | `894ad5ba` |
| **ZR** | `daniloc/esp32s3-zigbee-sdr` (the end-device reference) | `c87432a` |
| **UP** | `ESPARGOS/esp-sdr` (upstream) | `3ab3b65` |
| **IDF 5.5.6** | the copy in the local ESPHome cache, used to check symbols and Kconfig | – |

File references are relative to those repos; `NM:esp_sdr.c` means `components/esp_sdr/src/esp_sdr.c`.

Labels: **[V]** read directly in code, a register map, a linker script or a disassembly. **[D]** arithmetic from [V] facts. **[C]** claimed by a code comment or doc, not re-measured. **[I]** my inference.

---

## 0. Bottom line

- The hardware supports what a coordinator radio needs: indefinite single-channel RX at 16 MS/s, arbitrary I/Q TX at 40 MS/s, cycle-timed TX start, and RX/TX on the same LO without retuning.
- The driver's *public API* does **not** provide continuous RX. It offers bursts (up to 1.02 ms) and spans (up to 2.88 ms). ZR's `live.h` gets continuous RX by writing the registers itself, and even that runs in windows of about 9–11.5 ms with gaps.
- Nothing in the driver or hardware blocks runtime channel changes. ZR's fixed channel is a `constexpr` plus two guard checks.
- It builds as a plain ESP-IDF component, because that is how NoModem itself uses it (IDF 6.1.1). `radio.py` only exists because the Arduino core's prebuilt IDF lacks `librftest`.
- Main design constraints: 192 KiB of SRAM is lost to the radio, core 1 must be dedicated, and flash writes conflict with long interrupt-masked windows.

---

## 1. Public API

### 1.1 Reference table

All functions return 0 or a negative errno unless noted. The driver holds one recursive mutex, `esp_sdr_lock`. "All calls may sleep" and "one user at a time" (`NM:esp_sdr.h:5`).

**Core (`esp_sdr.h`)**

| Item | Meaning, units, limits |
|---|---|
| `ESP_SDR_SAMPLES_MIN/MAX` = 256 / 16380 | Complex samples per bank for a burst or a TX bank (`:19-20`) |
| `ESP_SDR_BANKS` = 2 | Stale: three TX banks exist (`ESP_SDR_TX_BANK_COUNT 3U`, `NM:esp_sdr_tx.c:89`) |
| `ESP_SDR_TAU` | 2π |
| `enum esp_sdr_rate` | `80MSPS=0`, `40MSPS=1`, `16MSPS=6`. RX takes all three. TX takes 80 and 40 only |
| `esp_sdr_init()` | Powers the Wi-Fi/BT domain, enables the Wi-Fi module clock and PHY, tunes 2412 MHz. Repeatable. Call `sdr_os_init()` first |
| `esp_sdr_ready` | Read-only flag |
| `esp_sdr_set_freq(mhz)` | Whole MHz, accepts 100–6000. `-ERANGE` means tuned but the VCO is outside its window. Full retune plus settle |
| `esp_sdr_get_freq()` | MHz |
| `esp_sdr_set_freq_corr_ppb(ppb)` | Crystal correction, ±50 000 ppb, applied to every tune. Retunes. Non-zero forces direct PLL tuning |
| `esp_sdr_get_freq_corr_ppb()` | Current correction |
| `esp_sdr_fastlock_reset/enable/is_on/set_settle` | Caches PLL words per frequency, **4 slots** (`NM:esp_sdr.c:65`). Settle default 300 µs, max 3000 |
| `esp_sdr_retune_settle_us()` | Fast-lock settle, or 3000 µs when fast-lock is off |
| `esp_sdr_get_lo_residual_hz()`, `esp_sdr_lo_residual_at_hz(mhz)` | LO rounding error; up to 500 Hz remains because the PLL is set in whole kHz |

**Receive (`esp_sdr_rx.h`)**

| Item | Meaning, units, limits |
|---|---|
| `struct esp_sdr_rx_burst {words, count}` | Raw words, valid until the next capture |
| `esp_sdr_rx_set_gain(index)` | `-1` = hardware AGC (default); otherwise a table index, **not dB**, up to the calibrated maximum (≤ 82). Does a full retune |
| `esp_sdr_rx_set_lpf(code)` | Analog low-pass: 0 widest, 63 narrowest, `-1` = PHY-calibrated |
| `esp_sdr_rx_burst_words()` | Start of the capture bank |
| `esp_sdr_rx_capture_at(rate, count, burst, at_cycle, max_wait_us, t0_out)` | One burst of 256–16380 samples. Starts at a 64-bit cycle count, 0 = now. Interrupts masked while waiting and capturing |
| `esp_sdr_rx_capture_span_at(rate, count, at_cycle, max_wait_us, fn, user, span)` | Gapless, up to 46 080 samples over three banks. Overwrites all staged TX data. `fn` runs after each bank switch and must return within ~15 µs |
| `struct esp_sdr_rx_span` | Up to 5 segments in time order, `t0`, `late` |
| `esp_sdr_rx_span_copy()` | Copies part of a span |
| `esp_sdr_rx_rate_hz(rate)` | Hz, or 0 |
| `esp_sdr_rx_i(w)`, `esp_sdr_rx_q(w)` | Sign-extended, -512..511 |

**Transmit (`esp_sdr_tx.h`)**

| Item | Meaning, units, limits |
|---|---|
| `esp_sdr_tx_set_gain(index)` | 0 (weakest, default) to 17. Takes effect at the next TX front-end switch |
| `esp_sdr_tx_set_lpf(a, b)` | TX low-pass codes, "experimental" |
| `esp_sdr_tx_rate_hz(rate)` | 80 M or 40 M, else 0 |
| `esp_sdr_tx_word(i, q)` | I in bits 9:0, Q in bits 19:10, i.e. **swapped relative to RX** |
| `esp_sdr_tx_loop_begin_on(rate, mhz)` | Opens a session and **always retunes** |
| `esp_sdr_tx_loop_end_on(mhz)` | Closes it, **always retunes** back to RX |
| `esp_sdr_tx_loop_end()` | Closes it, honouring `esp_sdr_turn_retune` |
| `esp_sdr_tx_loop_buf(bank, &words)` | Bank 0..2 pointer; reports 16384 words. Write only while the engine is on another bank or halted |
| `esp_sdr_tx_cpu_own()` | Returns bank ownership to the CPU before filling inside a session |
| `ESP_SDR_SEAM_CYCLES` = 84 | Cycles between banks: 14 samples at 40 MS/s, 350 ns |
| `esp_sdr_tx_fire_frame(counts[3], target_cycle)` | Plays **exactly three** banks, each 256–16380 samples, first sample at `target_cycle` (32-bit CCOUNT, more than 2 µs ahead, else `-ETIME`) |

**Private symbols that ZR uses (`esp_sdr_priv.h`)** — not a stable API; ZR re-declares them in `radio.h:11-16`.

| Item | Meaning |
|---|---|
| `esp_sdr_dac_begin(rate)` | Takes the lock, switches the front end to TX, waits the settle time |
| `esp_sdr_dac_end()` | Stops both engines, restores bank ownership, returns to RX, releases the lock. Must run on the same task (recursive mutex) |
| `bool esp_sdr_turn_retune` (default true) | Whether an RX/TX switch also retunes the PLL |
| `uint32_t esp_sdr_turn_settle_us` (default 3000) | Settle after an RX/TX switch |
| `int32_t esp_sdr_fofs_khz` | LO offset in kHz. Used by `esp_sdr_tune()`, has no public setter |

---

## 2. How RX works on the S3

### 2.1 Mechanism [V]

An undocumented factory-test "dump engine" copies receiver baseband samples into on-chip SRAM. It is not GDMA. Upstream found it in `librftest.a`'s `adctrig()` (`UP:docs/how-it-works.md`).

| Register | Role | Source |
|---|---|---|
| `0x60033d5c` | Control: 31 run, 19 trigger, 18 done, 17 circular, 16 = 16 MS/s, 15 = 40 MS/s, 13:0 count | `NM:esp_sdr_priv.h:18-24, 65` |
| `0x60033d60` | Write index (mod 16384) | `NM:esp_sdr_rx_span.c:13` |
| `0x60033d90` | Lane select; `0x000c2040` = receive I/Q | `NM:esp_sdr_priv.h:25-27` |
| `0x600c101c` (`SENSITIVE_INTERNAL_SRAM_USAGE_3`) | One-hot choice of which 64 KiB bank belongs to the engine | `NM:esp_sdr_priv.h:40-42`, `UP` S3 receiver `:37` |
| `0x6001c02c` | AGC: forced index 31:24, force 23, maximum 14:8 | `NM:esp_sdr_priv.h:51-54` |

Banks: engine bit 0 = `0x3fcb0000`, bit 1 = `0x3fcc0000`, bit 2 = `0x3fcd0000`. Bit 3 also holds ROM data and is not used. **The CPU cannot usefully read a bank while the engine owns it**, so data is available only after switching the engine to another bank.

PHY calls used (`NM:esp_sdr_priv.h:78-97`): `rom_pbus_workmode`, `rom_pbus_xpd_rx_on`, `rom_pbus_xpd_tx_off/on`, `rom_set_rxclk_en`, `rom_chip_i2c_readReg/writeReg` (ROM), `set_chanfreq`, `set_rf_freq_offset`, `stop_tx_tone` (`libphy.a`), `force_rx_gain`, `force_tx_gain`, `force_txon_mode` (`librftest.a`).

### 2.2 Sample format [V]

One 32-bit word per complex sample, signed 10-bit I and Q:

```
bits 31:28 unused | 27:20 RX gain index in force | 19:10 I | 9:0 Q     (NoModem naming)
```

- NoModem says Q is the low field, "checked against a known carrier" (`esp_sdr_rx.h:85`). Upstream names the low field I and says hosts must conjugate. These are the same fact stated twice.
- The gain index in bits 27:20 comes from `UP:docs/how-it-works.md`; NoModem and ZR ignore it. It is useful for RSSI (section 2.5).

### 2.3 Capture modes and gaps

| Mode | Longest gapless | Gap behaviour |
|---|---|---|
| Burst | 16 380 samples: 1.024 ms at 16 MS/s | Blind until the next call |
| Span | 46 080 samples: 2.88 ms at 16 MS/s | Seams are gapless, verified with sentinels |
| Circular, bank-alternating (ZR `live.h`, UP `ring_capture.c`) | Unlimited in principle | See below |

A full-length 802.15.4 frame is **4.256 ms** on air [D], so neither burst nor span can hold one. Continuous mode is mandatory.

**Seams.** The engine's write index keeps advancing (mod 16384) when the bank is switched, so no sample is lost: the stream is simply split at the exact switch point. Upstream proves this by checking that each unit starts where the previous one ended (`UP:ring_capture.c:1-28`). NoModem's span code does the same (`esp_sdr_rx_span.c:119-143`).

`live.h` does **not** do this. It assumes the split is on a 1024-sample boundary (`live.h:230-248`). The `late` samples written between the boundary and the switch land in the old bank, while the decoder reads stale words at the start of the new one. Its comment accepts this: "may discard a few samples at the boundary … the DSSS correlator absorbs a local chip error" (`live.h:207-208`). One chip is 8 samples at 16 MS/s, so a small `late` costs at most about one chip per 64 µs block [D].

### 2.4 Rates, filtering

- 80, 40 and 16 MS/s only. 16 MS/s gives 15 CPU cycles per sample at 240 MHz.
- The rate divider is probably not a filter. The scanner docs say a 16 MS/s capture folds signals 16, 32 and 48 MHz away onto each other (`NM:docs/getting-started.md`). Upstream confirmed plain sample-skipping on the S2.
- The analog low-pass is therefore the only anti-alias filter. S3 curve, approximate two-sided width: code 0 = 69 MHz, 16 = 33, 32 = 21, 48 = 16, **60 = 13 MHz** (`rx_bandwidth.h:84`).
- ZR never sets the low-pass, so it uses the PHY's calibrated default.

### 2.5 Gain, RSSI, energy detect

- Default is hardware AGC. Upstream warns it "is built to settle on packet preambles" of Wi-Fi and clips on strong continuous signals (`UP:docs/rx-controls.md`). ZR leaves AGC on.
- A forced gain is "occasionally lost (after some thousand transmissions; the AGC then raises the noise floor by up to 30 dB)", so the driver re-forces it if older than 20 ms, **but only inside its own capture calls** (`NM:esp_sdr_rx.c:45-61, 219`). A custom continuous loop must do this itself; every `dac_end()` also re-applies it.
- No RSSI, CCA or energy-detect function exists. All must be computed from I²+Q², corrected by the gain index. Nothing in either repo maps the result to dBm.

---

## 3. How TX works

### 3.1 Mechanism [V]

A mirror of the dump engine plays SRAM into the Wi-Fi DAC. Its control register is `0x60033d64`, with the same bit positions (`NM:esp_sdr_priv.h:30-34`). Confirmed independently: disassembling `dactrig` in IDF 5.5.6's `librftest.a` shows accesses to `0x60033d64`, a buffer at `0x3fcd0000`, count in bits 13:0, bit 15 for rate, bit 19 trigger, bit 31 run and polling bit 18. NoModem reimplements it so the vendor routine's ramp fill does not overwrite the samples.

- **Word:** I in bits 9:0, Q in bits 19:10, signed 10-bit (-512..511).
- **Rate:** 40 MS/s, or 80 with bit 15. There is no 16 MS/s TX.
- **ZR amplitude:** 230 peak (`radio.h:32`), about 7 dB below full scale [D]. Since O-QPSK half-sine is constant-envelope, more amplitude may be usable [I].

### 3.2 TX gain ladder [V]

`esp_sdr_tx_set_gain()` picks from 18 steps (`NM:esp_sdr_tx.c:25-31`). The table matches the vendor's own `.rodata` in `phy_tx_gain.o`, checked in the 5.5.6 `libphy.a`.

| Step | 0 | 4 | 7 (ZR default) | 10 | 13 | 17 |
|---|---|---|---|---|---|---|
| Vendor power value | -148 | -78 | -30 | 0 | 16 | 48 |

The unit is about 0.25 dB: `NM:lte_netif/Kconfig` says "about 1.9 dB per step at the top" [C], where the table moves 8 units per step. The range is therefore about 49 dB, and ZR's step 7 is about **19.5 dB below maximum** [D]. That is large unused link margin. **No absolute output power is documented or measured in the files read.** The same Kconfig calls step 17 "the S3's maximum". `force_tx_gain` also turns off TX power tracking.

### 3.3 Frame length

- One bank: 16 380 samples = 409.5 µs at 40 MS/s, or 25 symbols [D].
- `fire_frame` (three banks): about 1.23 ms. ZR's `stage()` caps the body at 29 bytes plus FCS, i.e. a 31-byte PSDU.
- Longer: refill a finished bank while another plays. `uplink.h` does this with 24 symbols (384 µs) per bank, 12 banks for a 127-byte PSDU.

| PSDU | On-air time | Samples at 40 MS/s | 24-symbol banks |
|---|---|---|---|
| 5 (ACK) | 352 µs | 14 080 | 1 |
| 31 | 1184 µs | 47 360 | 4 |
| 127 | 4256 µs | 170 240 | 12 |

### 3.4 Timing precision

- Output starts at the **arming** write, not the trigger. The trigger pulse follows 20 µs later (`NM:esp_sdr_tx.c:243-245`).
- `fire_frame` waits with a one-cycle-resolution loop (`sdr_wait_cycle`), masks interrupts 2 µs ahead and runs from IRAM. Start is deterministic to a few cycles at 240 MHz [V design]; on-air latency through the DAC and filters is not documented.
- `uplink.h` seams use an ordinary C polling loop, not the cycle-exact assembly, so their length can vary slightly.

### 3.5 Spectral caveats

- **350 ns hole at each bank seam.** The waveform generator skips 14 samples so timing stays continuous (`radio.h:51, 67`; `uplink.h:15, 19`). That is 0.7 of a chip, which DSSS absorbs, but the abrupt off/on adds brief wideband splatter [I]. A maximum-length frame has 11 seams.
- LO leakage and I/Q imbalance are uncorrected beyond Espressif's boot calibration.
- No compliance testing: "The radio path uses undocumented hardware features and has had no RF compliance testing" (`ZR:README.md`).

---

## 4. Turnaround

### 4.1 What a switch does [V]

**To TX** (`NM:esp_sdr_tx.c:53-66`): optional retune, PBUS work mode, RX off, TX on, apply TX gain, check LO divider, `force_txon_mode(1)`, settle.

**To RX** (`NM:esp_sdr_rx.c:63-79`): optional retune, stop tone, `force_txon_mode(0)`, PBUS work mode, TX off, RX on, RX clock on, apply RX gain, check LO divider, low-pass if forced, settle.

**The LO does not need retuning** on a single channel. ZR sets `esp_sdr_turn_retune = false` and `esp_sdr_turn_settle_us = 25` (`radio.h:33-34`), against a default of retune plus 3000 µs. Do not enable fast-lock without care: when it is on, turnarounds use *its* settle (300 µs default) instead (`NM:esp_sdr_rx.c:89`, `esp_sdr_tx.c:47`).

### 4.2 How `live.h` makes the 192 µs ACK

1. RX uses banks 1 and 2. Bank 0 is reserved for the ACK waveform.
2. As soon as the sequence byte arrives with the ACK-request bit set, core 1 publishes it (`live.h:154-155`).
3. A priority-9 task on core 0, already spinning, builds the 22-symbol ACK in bank 0 from a lookup table (`:46-59`). Even the shortest eligible frame leaves 6 more bytes (192 µs) plus the 192 µs turnaround.
4. When the FCS passes, `ackAt` is computed as frame end + 192 µs from the write index and cycle counter (`:244`).
5. Core 1 checks PAN and destination, calls `esp_sdr_dac_begin()`, and spins until `ackAt` (`:257-282`). It gives up if more than 10 µs late.
6. `ackSlack` records the remaining margin. **ZR's docs give no measured value**, and state "Actual RF timing has not been measured with a scope" (`docs/bench.md`).

Budget [D]: 192 µs must cover up to 64 µs of block latency, the block's decode time, PBUS and gain writes, and the 25 µs settle.

### 4.3 Timing table

| Item | Value | Basis |
|---|---|---|
| Symbol / chip | 16 µs / 0.5 µs | [D] |
| RX block, `live.h` | 1024 samples = 64 µs = 15 360 cycles | [V] |
| One bank at 16 MS/s | 1.024 ms | [D] |
| 24-symbol TX bank | 384 µs = 92 160 cycles | [V] |
| Worst measured TX refill | 50 837 cycles (212 µs, 55 % of budget) | [C] ZR bench |
| Full PLL tune (VCO search) | ~1.15 ms | [C] `NM:esp_sdr.c:64` |
| Settle after a tune | 3 ms default | [V] |
| **`esp_sdr_set_freq()` total** | **~4.2 ms or more** | [D] |
| Fast-lock retune | register writes + 300 µs; NoModem runs it at 125 µs | [V] |
| RX/TX switch settle, no retune | 25 µs in ZR, plus register and I²C time | [V] / total not measured |
| One analog I²C access | "tens of us" | [C] `NM:esp_sdr_rx.c:93` |
| TX seam | 84 cycles = 350 ns | [V] |
| ACK target | frame end + 192 µs | [V] |

### 4.4 RX blind time around TX in ZR

- **Before a long TX:** `uplink::send()` fills three banks before keying up (`uplink.h:48-49`). RX uses two of them, so the receiver is off meanwhile. At the measured refill cost that is roughly **0.6 ms** [D].
- **During TX:** fully blind (half duplex), up to 4.3 ms.
- **After TX:** switch, 25 µs settle, then RX start. The peer's ACK begins 192 µs after our last symbol, so this fits. The decoder needs only two clean preamble symbols plus the SFD.
- **After every RX window:** `listen()` returns on the first valid frame or after 8.8–11.5 ms. Then interrupts are restored, the frame is parsed, serial is printed and `delay(1)` runs. That is at least ~1–2 ms deaf per window [D].

ZR's results fit this picture: matching ACKs decoded for 29 of 104, 92 of 120 and 436 of 586 polls (`docs/bench.md`).

---

## 5. Tuning to 802.15.4 channels

- `esp_sdr_set_freq()` takes whole MHz, so 2405, 2410 … 2480 are all exact. The PLL itself steps in 1 kHz.
- None of the 16 channels is on the Wi-Fi grid (`is_channel()`, `NM:esp_sdr.c:34-37`), so each always goes through `set_chanfreq(2412)` and then `set_rf_freq_offset(0, mhz, khz)` (`:182-183`).
- 2405–2480 MHz is inside the S3's measured good range (2300–2650 MHz, `UP:docs/rx-controls.md`). The 5/6 divider is not involved.
- **Calibration:** NoModem relies on boot calibration around 2412 MHz. Upstream re-measures RX DC offset at every new frequency (`rx_recalibrate()`), and NoModem does not. A DC spur sits at the centre of the Zigbee channel. ZR works anyway at channel 20.
- **Fast-lock has 4 slots and no temperature invalidation.** It is not useful for a 16-channel scan and is a drift risk for long uptimes. A coordinator rarely retunes, so leave it off.
- **Crystal error:** the author's board is +9.6 ppm, about 24 kHz at 2.45 GHz [D]. 802.15.4 allows ±40 ppm and the demodulator is differential, so correction is optional.

---

## 6. Hard requirements

### 6.1 Toolchain versions

| Project | Framework | `librftest.a` |
|---|---|---|
| ZR | pioarduino `53.03.13` = Arduino 3.1.3 on IDF 5.3.2 | Downloaded separately |
| NM | **ESP-IDF 6.1.1**, plain `idf.py` | Bundled with IDF |
| UP (S3) | IDF at a pinned commit, plain `idf.py` | Bundled with IDF |

### 6.2 `librftest.a`: why, and how it is linked

- It supplies three functions the driver needs and `libphy.a` lacks: `force_rx_gain`, `force_tx_gain`, `force_txon_mode`. Verified with `nm` on 5.5.6.
- It is **additional** to `libphy.a`, not a replacement.
- The pinned commit `1f551c53` is **exactly the `esp-phy-lib` submodule commit of ESP-IDF v5.3.2** (checked on GitHub). The archive reaches into `libphy`'s private `phy_param` struct and `g_phyFuns` table, so the two must come from the same release.
- In native IDF it is one option: **`CONFIG_ESP_PHY_ENABLE_CERT_TEST=y`** adds the matching `librftest.a` to the link. Present in 5.3.2, 5.5.6 and 6.1.1. No download, no checksum.

### 6.3 What `radio.py` does and the native equivalent

| `radio.py` | Native ESP-IDF |
|---|---|
| Checks and links the downloaded `librftest.a` | `CONFIG_ESP_PHY_ENABLE_CERT_TEST=y` |
| Include paths and sources for `esp_sdr` | Already in its `CMakeLists.txt` |
| `-T radio_guard.ld` | Already done (`CMakeLists.txt:9`) |
| Builds only `sdr_os.c` | The component builds `sdr_console.c` too |
| Force-includes `idf53.h` (one missing prototype) | Not needed: declared in `esp_phy_init.h` in 5.5.6 and 6.1.1 |

**It builds as a plain IDF component: on 6.1.1 this is proven by NoModem.** On 5.5.x, `sdr_os/CMakeLists.txt` lists `esp_hal_usb` and `esp_hal_uart`, which do not exist there. Dropping `sdr_console.c`, or using `hal` instead, should be enough. All other symbols, headers and Kconfig options I checked exist in 5.5.6, but **I did not build it**.

### 6.4 Settings to copy

From `NM:components/lte_netif/sdkconfig.lte`:

```
CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ_240=y       # static assert in sdr_os.c:9
CONFIG_FREERTOS_HZ=1000
# CONFIG_FREERTOS_UNICORE is not set
# CONFIG_PM_ENABLE is not set
CONFIG_ESP_PHY_ENABLE_CERT_TEST=y
CONFIG_ESP_PHY_RF_CAL_FULL=y
CONFIG_ESP_PHY_DEBUG=y
CONFIG_ESP_PHY_DISABLE_PLL_TRACK=y
CONFIG_ESP_MAIN_TASK_AFFINITY_CPU0=y
CONFIG_ESP_TIMER_TASK_AFFINITY_CPU0=y
# CONFIG_ESP_TASK_WDT_CHECK_IDLE_TASK_CPU1 is not set
```

`CONFIG_ESP_PHY_DISABLE_PLL_TRACK` matters. IDF otherwise runs a once-per-second timer that adjusts PHY parameters behind the receiver's back. It exists in 5.5.6 and is **missing in 5.3.2**, so ZR runs with tracking on. The trade-off is no automatic temperature compensation. `CONFIG_ESP_WIFI_ENABLED` must stay on (the default) even though the Wi-Fi driver is not started.

### 6.5 Memory

- The driver reserves `0x3FCB0000–0x3FCE0000`, **192 KiB**, from the heap (`NM:esp_sdr.c:23`).
- `radio_guard.ld` asserts that IRAM, `.data` and `.bss` end below it. IRAM code and static data therefore share `0x3FC88000–0x3FCB0000`: **160 KiB total** [D]. Choosing a 16 KiB instruction cache adds a separate 16 KiB of IRAM on top.
- Heap is what is left of that, plus about 38 KiB up to `0x3FCE9710` and a little more, depending on cache size.
- ZR's receiver tables take ~41 KiB of `.bss`, mostly the 40 KiB waveform table [D].
- **PSRAM is not needed.** The engine cannot use it.

### 6.6 Cores, interrupts, flash

- **Core 1 should be dedicated to the radio.** Core 0 runs FreeRTOS, UART and protocol work. NoModem uses this split ("The radio owns CPU core 1 while connected").
- RX loops mask interrupts up to level 3 on their own core only. FreeRTOS on core 0 carries on.
- With interrupts masked for long periods, disable the interrupt watchdog on core 1, or unmask briefly well within its timeout. Upstream disables both watchdogs. NoModem keeps a 300 ms watchdog, with a worst case of 30 ms.
- **Flash writes will hang against a permanently masked core 1.** `spi_flash_disable_interrupts_caches_and_other_cpu()` sends an IPC to the other core and busy-waits with no timeout (IDF 5.5.6, `spi_flash/cache_utils.c`). Any NVS write needs a handshake that pauses the radio. Conversely, a core-1 loop must not run from flash while the cache is off: `Stream::feed()` and `consume()` are **not** `IRAM_ATTR` today.
- `sdr_cycles64()` extends the 32-bit counter from the FreeRTOS tick. With interrupts masked, call it at least every 17.9 s or it loses wraps [D].
- Cycle counts are per core. Never compare values from different cores.

### 6.7 Wi-Fi or Bluetooth in the same firmware

- **Linking and initialising together works:** upstream calls `esp_wifi_init()`, `esp_wifi_start()` and promiscuous mode, then drives the engine.
- **Networking at the same time does not:** there is one radio and one LO, and the driver takes over tuning, gain and TX enable without telling the Wi-Fi driver. NoModem never runs both.
- Time-slicing would mean handing back the channel, gain and PBUS state and missing Zigbee traffic during each Wi-Fi slot, plus beacons the other way. No code for this exists in any of the repos. For a coordinator that should always listen, I consider it impractical [I].
- **The Wi-Fi-connected goal therefore needs a second radio or wired network:** for example, a second ESP32 bridging this board's UART to TCP, or SPI Ethernet.

---

## 7. Board assumptions and our ESP32-S3R2 board

- `board_xtal` is misleadingly named: it only stores a ppb correction in NVS. NoModem measures it from LTE cells. We can skip it.
- The driver assumes a 40 MHz crystal (`set_rf_freq_offset(0, …)`; 0 selects 40 MHz). It is the only option IDF offers for the S3.
- Tested boards: NM on a WROOM-1U; ZR on a Waveshare-based board (16 MB flash, **octal** PSRAM) and an Adafruit Feather (4 MB flash, 2 MB PSRAM).

| Risk for ESP32-S3-LCD-1.28 | Assessment |
|---|---|
| Quad, not octal, PSRAM | ZR's `s3` target uses `qio_opi`, wrong for the S3R2. Use quad mode or disable PSRAM |
| USB goes through a CH343 to UART0 | ZR sends `Serial` to native USB (`ARDUINO_USB_CDC_ON_BOOT=1`). Use UART0 instead. NM supports UART0 consoles |
| UART interrupts vs radio | Install the UART driver from core 0 so its interrupt stays there |
| LCD | Not needed. Its SPI/DMA buffers would compete for scarce internal RAM |
| Antenna and supply | Upstream warns of start-up current spikes. On-board antenna performance is unknown |
| Same silicon | The S3R2 is the same die family, so register addresses should hold [I] |

---

## 8. Licensing

*An engineer's reading, not legal advice.*

| Files | Licence |
|---|---|
| `components/esp_sdr/**` | GPL-3.0-or-later |
| `third_party/esp-sdr/**` | GPL-3.0 |
| `components/sdr_os/**`, `components/board_xtal/**` | AGPL-3.0-or-later |
| `apps/`, LTE components | AGPL-3.0 (not needed) |
| ZR's own code (`live.h`, `uplink.h`, `phy.h`, `radio.h`) | MIT: may be copied into our repo with its notice |
| `libphy.a`, `librftest.a` (`esp-phy-lib`) | Apache-2.0, binary only |

- Linking `esp_sdr` **and** `sdr_os` makes the combined firmware effectively **AGPL-3.0-or-later**. Simplest choice: license the firmware that way.
- To be GPL-3.0-or-later only, replace `sdr_os`. `esp_sdr` uses about 15 small helpers from it (mutex, cycle counter, interrupt mask, delay, log, bit macros), so a clean shim is perhaps 100 lines.
- AGPL's extra duty (offering source to users who interact over a network) applies to modified versions. It becomes relevant if the gateway later gets a network interface.
- **Fetching vs vendoring changes nothing for released binaries:** distributing firmware triggers source obligations either way. Fetching only lets the *source* repo carry another licence, as ZR does with MIT. Vendoring is better for reproducibility and for the driver changes we need.
- Unresolved: closed Espressif PHY binaries inside a GPL firmware. Every project here does it. It matters if you distribute binaries, less for personal use.
- A Python host program that talks over serial is a separate work [I].

---

## 9. Coordinator requirements

| Need | Driver provides | Liftable from ZR | Missing |
|---|---|---|---|
| **Continuous RX** | Only burst and span; registers and front-end setup | `listen()`: two-bank 64 µs rotation | Endless loop that queues frames and keeps going; exact seam handling; IRAM placement; gain refresh |
| **O-QPSK demod** | Raw samples | `Stream`: streaming, two half-chip phases, FCS on the fly | Better filtering and sensitivity; LQI and RSSI |
| **Auto-ACK** | Fast turnaround, timed DAC | `prepareAck()`, `respond()`, core-0 helper | Frame-pending bit; re-arming after a bad frame; coordinator address rules |
| **TX up to 127-byte PSDU** | Bank access only | `uplink::send()` works to 125 bytes + FCS | Shorter blind time before TX; CSMA-CA; retries; ACK wait on the live receiver |
| **CCA / energy detect** | Nothing | Nothing | All of it |
| **Runtime channel change** | `esp_sdr_set_freq()` | – | Replace the `constexpr`; stop RX first; run it on the radio task |

### 9.1 Continuous RX

`live::receive()` is a one-shot window. The fix is structural: one permanent core-1 task that owns the radio, decodes, pushes frames to a lock-free queue and takes TX or retune commands between blocks. Per-block budget is 15 360 cycles. `live.h` measures its real cost (`peak`), but no value is published, so **measure this first**.

### 9.2 Demodulator weaknesses seen in the code

- Uses only half the samples: `for (j = 0; j < 4; j += 2)` (`live.h:184`).
- Decides each chip hard, from a differential comparison, with no channel filter beyond that short sum. Adjacent-channel and Wi-Fi rejection is likely poor [I].
- Quick wins: `esp_sdr_rx_set_lpf(60)` for ~13 MHz, sum all samples, and drop AGC for a well-chosen fixed gain.

### 9.3 Auto-ACK defects for a coordinator

- **Frame-pending is always 0:** the ACK's frame control byte is hard-coded to 2 (`live.h:27`). Sleepy devices stop polling if the bit is clear, so indirect delivery, **including joining**, would fail. Always setting it in ACKs to MAC Data Requests is a workable first version; precise source matching can follow.
- **One ACK per window:** `request` is set by the first frame asking for an ACK, before its FCS or address is checked, and is reset only on the next `receive()` call (`:154, 288`). One corrupt or foreign frame blocks further ACKs in that window.
- `live::respond()` runs after interrupts are restored (`:293-299`), so an interrupt can eat into the margin.

### 9.4 Long TX with less blind time

Pre-fill only the first 384 µs segment, in the bank RX is not using (bank 0), while still receiving. After keying up, fill each next segment while the current one plays. Measured cost is 55 % of the segment time, so one segment ahead is enough [D]. Bank 0 is also the ACK bank, so an incoming frame that needs an ACK forces the pending TX to be re-staged.

### 9.5 CCA and energy detect

Sum I²+Q² over 128 µs (8 symbols, 2048 samples) from the running stream. With a fixed gain, this needs one calibration constant per gain index. CSMA then needs CCA, RX→TX switch and transmit to fit the 192 µs turnaround, which the ACK path already achieves.

### 9.6 Why ZR cannot change channel at runtime

`constexpr int mhz` (`radio.h:21`) plus guards that refuse to send if the tuned frequency differs (`radio.h:72`, `uplink.h:33`), and one `esp_sdr_set_freq()` in `setup()`. No hardware reason. Two rules: stop the RX loop first, because `listen()` uses the registers **without** taking `esp_sdr_lock`; and expect ~4–5 ms per change, so a 16-channel scan has under 0.1 s of retune overhead.

---

## 10. Implications for the gateway

1. **Use native ESP-IDF, not Arduino/PlatformIO.** It removes `radio.py` and the separate download, and gives control over PLL tracking, watchdogs and core affinity. 6.1.1 is the version the driver is proven on.
2. **Vendor `esp_sdr` and `third_party/esp-sdr`** at `894ad5ba`. Vendor or shim `sdr_os`. License the firmware AGPL-3.0-or-later unless we write the shim.
3. **Architecture:** core 1 = radio task only (RX, ACK, CCA, TX, tune). Core 0 = UART, host protocol, frame queues, ACK building.
4. **Write a new RX loop** based on `live.h`, with the exact-seam method from `esp_sdr_rx_span.c` or upstream `ring_capture.c`.
5. **Keep state on the host.** Avoid flash writes at runtime, or pause the radio for them.
6. **Plan memory from the start:** 160 KiB for IRAM plus static data. Keep LCD support out.
7. **Raise TX power** from step 7 once the link works, within local limits.
8. **Wi-Fi later means extra hardware.** Keep the host protocol transport-independent.

**Suggested first hardware tests, in order:** (a) driver init and tuning on this board; (b) `cost`, `lag` and `misses` from `live.h`; (c) `ackSlack` against a real Zigbee device; (d) frame loss against a known-good sniffer.

---

## 11. Open questions and risks

| # | Question or risk | Impact |
|---|---|---|
| 1 | Actual decode cost per 64 µs block is unpublished | Decides whether better DSP fits |
| 2 | ACK timing never checked with a scope or sniffer | Missed ACKs cause retries and failed joins |
| 3 | ZR's receive reliability is poor (28–77 % of poll ACKs). How much is RX gaps and how much is sensitivity? | Biggest risk to a usable coordinator |
| 4 | Sensitivity and blocking next to Wi-Fi are unknown | Range |
| 5 | No absolute TX power or spectrum data; no compliance testing | Legal and practical limits on power |
| 6 | Long-term stability with PLL tracking off, or forced gain lost, is untested | A gateway runs for months; plan periodic re-init |
| 7 | Seam splatter effect on other receivers is unmeasured | Possibly higher error rate on long frames |
| 8 | IDF 5.5.x build is untested | Only matters if 6.1.1 is not used |
| 9 | Private PHY symbols may change between IDF releases | Pin the IDF version |
| 10 | GPL firmware with closed PHY binaries | Only if distributing binaries |
