# The original ESP32 (ESP32-WROOM-32E) as a gateway radio

Question: can the gateway firmware run on an ESP32-DevKitC-V4 with an ESP32-WROOM-32E? The expectation taken
from the esp-sdr project was that this chip has the same raw-sample capability as the ESP32-S3. This note
checks that claim against source code and vendor binaries. Nothing in it was run on the radio; the only
hardware step was identifying the board with `esptool`.

The experiments of section 8 were then run as far as they go without transmitting. Their results are in
[M15](../measurements/M15-esp32-bringup.md) and are noted here as **Since measured**.

Sources:

| Short name | What | Pin |
|---|---|---|
| **NM** | `jonathanmuller/NoModem`, the driver the firmware links | `894ad5ba` |
| **UP** | `ESPARGOS/esp-sdr` (upstream) | `18edfec` |
| **IDF** | ESP-IDF v6.1.1: sources, `esp_phy/lib/{esp32,esp32s2,esp32s3}`, ROM linker scripts, ROM ELF `esp32_rev300_rom.elf` | – |
| **Board** | Espressif's DevKitC V4 schematic and user guide, WROOM-32E and ESP32 datasheets, chip errata | – |

Labels: **[V]** read directly in code, a register header, a linker script or a disassembly. **[D]** arithmetic
from [V] facts. **[C]** claimed by a document or code comment, not re-checked. **[I]** inference.

---

## 0. Bottom line

| Question | Verdict |
|---|---|
| Receive capture | **Supported** by upstream at 80, 40 and 16 MS/s, as single snapshots of up to 16,380 samples [V] |
| Continuous receive | **Unknown.** The vendor capture routine has the same "circular" bit as the S3, but nobody has shown an endless ring on this chip, and the chip has one 64 KiB capture area where the S3 design rotates three |
| Transmit of computed samples | **No code exists.** The S3 path was derived from the vendor routine `dactrig`. The ESP32 is the only chip whose vendor test library has no `dactrig`. Whether the hardware has the playback engine anyway is unknown |
| ROM and PHY functions | Receive side: all present, some under other names. Transmit side: `force_tx_gain`, `force_txon_mode`, `stop_tx_tone`, `set_rf_freq_offset` are absent; partial equivalents exist |
| ESP-IDF v6.1.1 | Supports the chip and revision 3.0, and links the vendor test library for it [V] |
| The pinned driver | S3 only. Register addresses, memory addresses and four PHY calls differ. It cannot be built for this chip unchanged |
| Processor | Same clock, about 19 % less work per cycle than the S3 [D]. The demodulator uses 75 % of its time budget on the S3, so this is tight |
| Board | CP2102N bridge, usual auto-reset circuit, UART0 on GPIO1/GPIO3, 4 MB flash, no PSRAM. The S3 partition table does not fit |

So the claim "same capability as the S3" is **not established by any source**. Snapshot receive is. A gateway
needs continuous receive and timed transmit, and both depend on hardware behaviour that only experiments on
the chip can show (section 8).

**Since measured** ([M15](../measurements/M15-esp32-bringup.md)): continuous receive works by swapping the two
halves of the capture area under a running ring. A playback engine answers at the extrapolated address with
the timing of 40 and 80 MS/s; whether it drives the antenna is still open. The demodulator is 7 % slower than
on the S3, and that is enough to make the receive loop late.

---

## 1. The board in hand

`esptool` reports: ESP32-D0WD-V3, revision v3.0, two cores, 40 MHz crystal, 4 MB flash (manufacturer 0x68,
device 0x4016), flash voltage 3.3 V. The USB bridge enumerates as a Silicon Labs CP2102N, USB ID 10C4:EA60, on
`/dev/cu.usbserial-XXXX`.

## 2. Receive capture

### 2.1 What upstream does [V]

`UP:main/targets/esp32/receiver.c`, described as derived from the vendor routines `adctrig` and `mac_init`:

| Item | ESP32 | S3, for comparison |
|---|---|---|
| Capture control | `0x60033d90` | `0x60033d5c` |
| Write index / status | `0x60033d94` | `0x60033d60` |
| Lane select | `0x60033dc4` = `0x03020100` | `0x60033d90` = `0x000c2040` |
| Memory | `0x3ffe8000`, 64 KiB, one area | three 64 KiB banks at `0x3fcb0000` |
| Memory owner | `DPORT_IRAM_DRAM_AHB_SEL` bits 6:5 (`MAC_DUMP_MODE`) = 3 | one-hot bank choice in `SENSITIVE_INTERNAL_SRAM_USAGE_3` |
| Gain force | `0x3ff5c02c` | `0x6001c02c` |
| Extra | ADC forced on through `0x3ff460a0` bits 9:8, otherwise "short runs of the inactive converter's fixed I/Q value" appear [C] | – |
| Rates | 80, 40, 16 MS/s: bit 16 = 16 MS/s, bit 15 = 40 MS/s | the same bits |
| Word format | 10-bit I and Q ("IQ10") | the same |

Upstream's chip table lists the ESP32 as supported with snapshots only. Continuous capture is listed for the
C6, C61, S3 and S31.

### 2.2 The vendor routine, disassembled [V]

`adctrig` in the ESP32 `librftest.a` (`mac_common.o`) writes `0x60033d90` as
`(trigger source << 28) + (data source << 20) + (flag << 17) + (rate << 16) + count + 1`, sets bit 31, pulses
bit 19, polls bit 18, then reads a 15-bit index from `0x60033d94`.

- Bit 17 is taken from an argument, as on the S2 and S3, and with it set the routine skips its "index equals
  count" check. That is the behaviour of a capture that does not stop at the count. On the S3 the same bit
  gives the endless ring the firmware uses.
- `bt_bb_dump` (in `libbttestmode.a`) uses the same engine with a hardware trigger and clears bit 17.
- No vendor code sets bit 15. The 40 MS/s rate is upstream's finding.

### 2.3 Memory [V]

- `MAC_DUMP_MODE` has an empty description in the register header. The vendor code uses 2 (`mac_init`) and 3
  (`bt_bb_dump`); upstream says 2 fills half the buffer and 3 all of it. Value 1 is used nowhere.
- ESP-IDF's heap table names the two halves: `0x3ffe8000` "used for MAC dump" and `0x3fff0000` "can be used
  for MAC dump", 32 KiB each. Normally both belong to the heap.
- [I] The field is probably one bit per half. Which half belongs to value 1 and which to 2 is unknown.

### 2.4 What this means for continuous receive

The S3 loop never reads memory the engine owns: it lets the engine write one bank, switches it to another,
and reads the first. The write index keeps counting across the switch, so no sample is lost
([research/07](07-nomodem-esp-sdr-driver.md), section 2.3). On the ESP32 that leaves three possibilities, in
order of preference:

1. Rotate the two 32 KiB halves the way the S3 rotates banks. Needs: the ring bit works, values 1 and 2
   select different halves, and the index runs on across a switch. A half holds 8,192 samples, 512 us at
   16 MS/s [D], against 1,024 us per S3 bank.
2. Let the engine keep the whole area and read it while it is being written. Upstream reports that on the C3
   the processor reads "a repeating pattern" from memory the engine owns [C]; nothing is known for the ESP32.
3. Stop, copy, restart. That leaves gaps, which a coordinator cannot have: a full-length frame lasts 4.256 ms.

## 3. Transmit

### 3.1 No playback code for this chip [V]

| Chip | `adctrig` | `dactrig` |
|---|---|---|
| ESP32 | yes | **no** |
| S2, S3, C2, C3, C5, C6, C61, H2, H21, H4, S31 | yes | yes |

Searched: every symbol of the ESP32 `libphy.a`, `librftest.a`, `librtc.a`, `libbttestmode.a`, the Wi-Fi,
coexistence and Bluetooth controller libraries, and both ROM images, for the names and for the register
addresses `0x60033d80` to `0x60033ddc` in both address aliases.

- `0x60033d98` to `0x60033da8` are referenced by no code at all.
- `get_txdumpaddr` and `clear_txdumpmem` look promising by name but are not playback: they return and fill
  the capture area, sit next to the encryption test, and have no caller. [I] They belong to a dump *of* a
  transmitted frame, not a source for one.
- The tone functions (`wifiscwout`, `bt_tx_tone`, `rom_start_tx_tone_step`) drive a generator with a
  frequency step and an attenuation. It makes two tones, takes no memory pointer and cannot make O-QPSK.
- An address computed at run time would escape this search.

### 3.2 Could the hardware be there unused? [I]

On the S3 and the S2 the playback control register is the capture control plus 8, and the lane-select register
is the capture control plus 0x34. The ESP32 keeps the 0x34 distance (`0x60033d90` and `0x60033dc4`), and four
more registers of this block map from the S2 with one common offset. If the first chip of the family already
had the playback engine, its control would be `0x60033d98`. That is an extrapolation with no code behind it.

### 3.3 Transmit control functions [V]

| S3 driver calls | ESP32 |
|---|---|
| `force_tx_gain(pa, bb, dig)` | absent. `force_power_level(en, level)` and `ram_pbus_xpd_tx_on(pa, bb)` set gains by other means |
| `force_txon_mode(1/0)` | absent. `force_txon_en(1/0)` does something else; the nearest recipe for continuous transmit is the register sequence inside `fcc_bt_force_tx_tone` |
| `stop_tx_tone` | ROM `rom_stop_tx_tone` |
| `set_rf_freq_offset` (kHz) | ROM `rom_set_rf_freq_offset`, offset in 1/1024 MHz |
| `rom_pbus_workmode`, `rom_pbus_xpd_rx_on`, `rom_pbus_xpd_tx_on/off`, `rom_set_rxclk_en`, `rom_chip_i2c_*`, `set_chanfreq`, `force_rx_gain` | present. Upstream uses the patched `ram_chip_i2c_*` and releases a capacitor code before a direct retune |

The 18-step power ladder of the S3 has no counterpart found. Any transmit power setting on this chip would be
new, unmeasured work.

**A second reading of the vendor code** found the pieces under other names [V]:

| S3 | ESP32 |
|---|---|
| `force_tx_gain(pa, bb, dig)`: the same gain in every table entry | `set_tx_gain_table(pa, bb)` with `force_tx_gain_en = 1`, as the vendor's `phy_wifitx_low_power` does |
| `force_txon_mode(1)`: force the gain index, then RX off and TX on | the same fields: `0x3ff46000` bit 1 and bits 17:10; `0x3ff460a0` bits 11:8 = `0b1110`, which `fcc_bt_force_tx_tone` writes |
| front end to transmit | `txcal_debuge_mode`: `rom_pbus_debugmode`, `ram_pbus_xpd_tx_on(pa, bb)`, `ram_set_txclk_en(1)` |

- Gain: `pa` is a code from a table that is not monotonic (`0x5f` default, `0x00` lowest, 38 to 40 dB less);
  `bb` adds 0 to 12 dB (`0x120` default, 10 dB). The lowest pair, (0, 0), is about 50 dB below the default.
  The vendor prints powers in quarter dB.
- No vendor code combines the forced transmit bits with the debug-mode front end, and none plays samples.
  That the combination passes the playback engine's samples to the antenna is an inference from the S3.
- `rom_pbus_workmode` clears a forced receive gain under some conditions, so the gain has to be set again
  after every return to receive.
- No register that selects the source of the DAC was found on either chip.

### 3.4 Memory for an acknowledgement

An acknowledgement is 14,080 samples at 40 MS/s, 55 KiB [D]. The S3 keeps it ready in a bank the receiver
never touches. On the ESP32 it would fill nearly the whole 64 KiB area, which the receiver is writing until
the frame ends. Even with a working playback engine, the acknowledgement would have to be rendered in the
192 us after the frame, or receive and transmit memory would have to be split in a way the registers may not
allow. The S3 firmware renders a transmit bank in about 212 us on the faster core
([research/07](07-nomodem-esp-sdr-driver.md), section 4.3).

## 4. ESP-IDF v6.1.1 [V]

- `esp32` is a supported target. The minimum revision defaults to 0.0; 3.0 is accepted.
- `CONFIG_ESP_PHY_ENABLE_CERT_TEST` links `librftest.a` and `libbttestmode.a`. A minimal project with it
  builds.
- `CONFIG_ESP_PHY_DISABLE_PLL_TRACK` has no chip restriction. It depends on `CONFIG_ESP_PHY_DEBUG`, and with
  that set it appears in the built configuration. Its effect on this chip was not measured.
- Registers in the DPORT range must be accessed with the `DPORT_*` macros on a two-core ESP32, and the
  read workaround is applied on revision 3.0 too.

## 5. The pinned driver and our firmware [V]

Everything that names the S3:

| Where | What |
|---|---|
| `NM:esp_sdr` | registers `0x60033d5c/60/64/90`, `0x6001c02c`, `0x600c101c`; banks at `0x3fcb0000`; `soc/sensitive_reg.h`, which does not exist for the ESP32; `radio_guard.ld` with S3 addresses; the four absent PHY calls |
| `NM:sdr_os` | requires `esp_hal_usb`; `sdr_console.c` includes the USB-Serial-JTAG header when the UART console is off, as it is in `firmware/rcp`. The cycle counter and wait loop are plain Xtensa and should carry over [I] |
| `firmware/components/sdr_radio` | the same registers and banks, `CYC_US 240`, the 18-step ladder, `linker.lf` entries for `stop_tx_tone` |
| `firmware/components/board` | pins 43/44, the CH343P |
| `firmware/bringup`, `firmware/rcp` | target, flash mode and size, partition table, the version string |
| `zb_phy`, `zb_mac`, `spinel` | nothing. No S3 vector instructions are used anywhere |

A port is therefore a second implementation of `esp_sdr` and `sdr_radio` for this chip, behind the existing
`rcp_radio_ops_t` boundary, not a set of conditionals.

## 6. Processor and memory

| | ESP32 (LX6) | ESP32-S3 (LX7) |
|---|---|---|
| CoreMark per MHz, one core | 2.25 [C, datasheet] | about 2.77 [D, half the two-core figure] |
| Vector instructions | none | present, not used by us |
| Flash cache | 32 KiB per core, two-way | configurable, larger |
| IRAM | 128 KiB | about 350 KiB shared with data |
| Static DRAM segment | 180 KiB, below the capture area | shared |

- The demodulator needs 11,500 of the 15,360 cycles a block lasts on the S3
  ([M4a](../measurements/M4a-demod-on-chip.md)). Scaled by 2.77/2.25 that is about 14,200, or 92 % [D],
  before energy measurement and MAC work. CoreMark is not this workload, so this has to be measured.
- All real-time code is in IRAM. `firmware/rcp` for the S3 would have to fit 128 KiB of IRAM here.
- Errata that still apply to revision 3.0: CPU-3.16 (speculative reads of peripheral addresses), CPU-3.18
  and CPU-3.21 [C]. They matter for a loop that polls registers at `0x60033d9x` with interrupts masked.
- A flash write stalls against a core with interrupts masked, as on the S3. `sdr_radio_pause()` covers it.

## 7. Board

| Item | Fact |
|---|---|
| USB bridge | CP2102N, up to 3 Mbaud [C]. 921600 comes out as 923,077 baud, +0.16 %, by the divider formula of the Linux driver [D]. Harmless for a UART |
| macOS | The port is served by Apple's built-in driver here. The fault of the S3 board's CH343P ([research/08](08-ch343-macos-corruption.md)) belongs to that chip; whether this bridge has one of its own at 921600 baud is **not tested** |
| Reset and boot | DTR and RTS through two transistors to EN and GPIO0, the classic circuit `esptool` expects. The update app's reset sequence was written for the S3 board and is untested here |
| UART0 | TX GPIO1, RX GPIO3 |
| Flash | 4 MB, default mode DIO at 40 MHz, bootloader at `0x1000` (S3: `0x0`) |
| PSRAM | none (not needed) |
| Crystal | 40 MHz, as the tuning code assumes |
| Antenna | PCB antenna on the module. Every radio measurement has to be repeated |

**Flash layout.** `firmware/rcp/partitions.csv` ends at `0x610000` and does not fit. On 4 MB, two equal update
slots can be 1,984 KiB each (`0x10000` and `0x200000`). The S3 image is about 250 KiB, so size is no obstacle.
A second layout means a second release file and a way for the manifest and the update app to tell boards
apart, which is step 3 of [roadmap goal 3](../ROADMAP.md#3-other-boards-and-other-chips). Not decided here.

## 8. Experiments that decide it

In this order. A to C1 do not transmit.

| | Experiment | Decides |
|---|---|---|
| A | Snapshot capture as upstream does it; frames from a known transmitter demodulated off-line and on the chip | Receive works at all; gain, DC offset, demodulator cost on the LX6 |
| B | Ring: bit 17 set, watch the index wrap for several ms and bit 18 stay clear | Whether the engine can run without end |
| B2 | Sentinels in both halves; capture with `MAC_DUMP_MODE` 1, 2, 3; switch the value while the ring runs | Whether two halves can be rotated, and whether the index runs on |
| B3 | Read the area while the engine writes it | The fallback if B2 fails |
| C1 | Write and read back `0x60033d98`; if bits stick, start it with a count and see whether "done" arrives after a time that follows the count | Whether a playback engine exists. Transmit chain off |
| C2 | Only after C1 and with a channel agreed: play a tone at minimum gain, look for it on a second receiver | Whether the samples reach the antenna |
| D | Acknowledgement turnaround with whatever A to C leave | The 192 us deadline |

If B fails in all three forms, the chip can be a sniffer for single short frames at best. If C1 or C2 fails,
it can be a receiver but not a gateway.

**Since measured:** A, B and B2 passed, B3 failed (not needed), C1 passed. C2 failed: the vendor's tone was
received, the engine's was not. D has nothing to measure without it. Later in the same measurement note:
the engine addresses the capture memory as the owner setting says, but its samples do not arrive at
the converter in a loop on the chip that shows the vendor's tone at 41 dB
([M15](../measurements/M15-esp32-bringup.md), "Three further leads").

## 9. Open questions

| # | Question | Impact |
|---|---|---|
| 1 | Does bit 17 give an endless ring? **Yes** (M15) | Continuous receive |
| 2 | What do `MAC_DUMP_MODE` 1 and 2 select, and does the index survive a switch? **1 the upper half, 2 the lower; yes** (M15) | Continuous receive without reading live memory |
| 3 | Is there a playback engine at `0x60033d98`? **One runs there, but nothing it plays was received although the transmit chain works** (M15) | Everything beyond a receiver |
| 4 | Transmit gain and transmit enable without the S3's functions | Power control, turnaround time |
| 5 | Demodulator cost on the LX6. **12,247 cycles a block, 80 %; the loop around it is late in 12 % of blocks** (M15) | Whether the default demodulator fits a block |
| 6 | PHY tracking: the option exists (section 4); does it do on this chip what it does on the S3? | Parameters changing behind the receiver once per second |
| 7 | 921600 baud through the CP2102N on macOS, large writes. **Clean, 108 runs** (M15) | Host link, flashing |
| 8 | 16 MS/s on this chip: filtered or sample-skipping, as on the S2? | Aliasing; choice of the analog filter |
