# 03 - Target board: Waveshare ESP32-S3-LCD-1.28

Research date: 2026-12-25. Non-touch variant. Nothing was flashed, installed, or opened on the serial port; the host was only inspected with read-only `ioreg`/`ls`.

Evidence tags: **[V]** verified from a primary source (schematic, datasheet, vendor file, host inspection). **[I]** inference. **[U]** unverified.

## Sources

- S1 Docs page: https://docs.waveshare.com/ESP32-S3-LCD-1.28
- S2 Wiki page (shared with the touch variant: it lists TP_INT): https://www.waveshare.com/wiki/ESP32-S3-LCD-1.28
- S3 Schematic: https://files.waveshare.com/wiki/ESP32-S3-LCD-1.28/Esp32-s3-lcd-.128-sch.pdf (p1 circuit, p2 placement, p3 board photo)
- S4 Demo package: https://files.waveshare.com/wiki/ESP32-S3-LCD-1.28/ESP32-S3-LCD-1.28-Demo.zip
- S5 ESP32-S3 datasheet v2.2: https://documentation.espressif.com/esp32-s3_datasheet_en.pdf
- S6 ESP-IDF GPIO notes: https://docs.espressif.com/projects/esp-idf/en/stable/esp32s3/api-reference/peripherals/gpio.html

## 1. SoC, memory, clock, antenna

| Item | Value | Tag / evidence |
|---|---|---|
| SoC | ESP32-S3R2 (bare QFN56 chip on the board, not a module) | [V] S3 p1 U7, p3 photo; S1 |
| PSRAM | 2 MB in-package, **quad** SPI, 3.3 V | [V] S5 Table 1-1 (p13). S3R2 is marked end-of-life there (successor S3RH2) |
| Flash | 16 MB external Winbond W25Q128JVSIQ, quad | [V] S3 U6; S1 |
| Flash header of factory image | byte2=0x02 (DIO), byte3=0x4F (16 MB, 80 MHz) | [V] S4 `Firmware/factory-bin/ESP32-S3-LCD-1.28-factory.bin` offsets 0x0 and 0x10000. DIO in the header is what ESP-IDF writes for QIO builds too [I] |
| Crystal | 40 MHz (X1, 15 pF load caps C27/C28). No 32 kHz crystal (GPIO15/16 go to the header) | [V] S3 |
| Antenna | Onboard **ceramic chip** antenna at the edge opposite USB-C. No IPEX/u.FL | [V] S3 J1, p3 photo; S1 |
| Matching network | Series L2 (+ C21 at the chip side); C20, L3, C29 not fitted | [V] S3 |
| Power | VBUS -> Schottky D1 -> VSYS -> ETA6096 switching charger -> VBAT -> ME6217C33 LDO (800 mA) -> 3V3 | [V] S3 (U3 VIN is on the VBAT net) |

## 2. USB and serial

### Wiring
- USB-C data pins go through 0 ohm R16/R17 **only to the CH343P** (U8). CH343P TXD/RXD connect to U0RXD (GPIO44) / U0TXD (GPIO43). [V] S3 "Type-C TO UART"; S1.
- **Native USB (GPIO19/20) is not connected to the USB-C port and is not on either header.** The schematic shows net stubs on the chip pins with no other destination; H1/H2 omit both. [V] S3. Practical result: no USB CDC, no USB-Serial-JTAG, no built-in JTAG debug without soldering to the QFN.
- No CTS wire. RTS/DTR are used by the reset circuit. So **no hardware flow control**. [V] S3 (CH343P pin 15 CTS unconnected).

### Auto-download circuit
U9 is a dual transistor cross-coupled between DTR and RTS, driving RESET (CHIP_PU) and GPIO0. RESET has 10 k pull-up (R9) + 100 nF (C38); GPIO0 has 10 k (R10) + 100 nF (C42). [V] S3.

Behaviour in host-API terms (standard Espressif circuit; [I] from topology):

| Host DTR | Host RTS | Effect |
|---|---|---|
| deasserted | deasserted | run |
| asserted | asserted | run (both transistors off) |
| deasserted | asserted | **chip held in reset** |
| asserted | deasserted | GPIO0 pulled low (download mode if reset now) |

Consequences [I]:
- A normal open that asserts both lines together should not reset; Espressif documents this two-transistor behaviour ([esptool boot mode notes](https://docs.espressif.com/projects/esptool/en/latest/esp32s3/advanced-topics/boot-mode-selection.html)). Any software that changes them one at a time and passes through DTR deasserted + RTS asserted can reset the chip. Treat "opening the port may reboot the gateway" as expected and make the host protocol resynchronise. `esp-sdr/docs/protocol.md:24-27` warns of the same thing and tells clients to send a nonce (`SYNC`) and discard everything before its echo.
- **pyserial trap**: `open()` updates DTR first, then RTS, in two separate ioctls (v3.5 `serialposix.py` `open`, `_update_dtr_state`, `_update_rts_state`) [V]. Presetting `dtr=False, rts=False` therefore passes briefly through the reset state if the OS asserted both at open [I]. Leaving the pyserial defaults (both asserted) avoids that transition.
- **zigbee-herdsman `zoh` trap**: the optional `tiSerialSkipBootloader` stack setting drives DTR=false, RTS=true for 150 ms (`zohAdapter.ts:206-213`) [V], which is exactly this board's reset state. Leave it off.
- Host-side rule for our tools: keep both lines asserted (the open default) and do not sequence them, except for a deliberate reset. Keep `rtscts` off.
- This must be measured on macOS and on the Home Assistant host. [U] Since measured: no reset in 6 of 6 opens with pyserial defaults on macOS ([M1](../measurements/M1-bringup.md)), and apparently none in the one open by Ziggurat on the Home Assistant host, judged from the log's timing ([M9](../measurements/M9-on-the-pi.md#start)).

### macOS driver (this laptop, macOS 27.0.1)
- Enumerates as VID 0x1A86 / PID 0x55D3, "USB Single Serial", with a serial number, bcdDevice 0x0445, full speed (12 Mbit/s). [V] `ioreg -p IOUSB -l`.
- Bound to Apple's built-in **`AppleUSBACMData`** (CDC ACM), node `/dev/cu.usbmodemXXXX`. No WCH driver is in use. [V] `ioreg -r -c AppleUSBACMData -l`.
- The wiki FAQ says to install the CH34x macOS driver if flashing fails (S2). Do **not** install it pre-emptively; the built-in driver is already bound. WCH's driver: https://github.com/WCHSoftGroup/ch34xser_macos (device then appears as `tty.wchusbserial*`).
- On a Linux HA host the stable path would likely be `/dev/serial/by-id/usb-1a86_USB_Single_Serial_XXXX-if00` [I]. Confirmed there, with the driver `cdc_acm` ([M9](../measurements/M9-on-the-pi.md#setup)).

### Baud rate
- CH343 chip: up to 6 Mbit/s (vendor spec as reported at https://www.cnx-software.com/2022/04/19/wch-ch343-usb-to-serial-chips-support-1-8v-to-5v-io-voltage-6-mbps-baud-rate-custom-vid-pid/). [V, secondary]
- Maximum reliable rate through AppleUSBACMData on this Mac: **not established**. No authoritative macOS figure was found. [U]
- ESP-SDR defaults to 2,000,000 on UART0 GPIO43 (`esp-sdr/main/Kconfig.projbuild:12-25`, `esp-sdr/sdkconfig.defaults.esp32s3` last line) and allows up to 3,000,000; its README:101 says adapters must handle 2 Mbaud.
- **Known bad rates**: a third-party sweep on a CH343P with firmware bcdDevice 4.45 (Linux `cdc_acm`) found **1,152,000, 2,304,000, 4,608,000 and 5,000,000 fail completely** (no data either way, even in loopback), while 460,800, 921,600, 1,000,000, 1,500,000, 2,000,000, 3,000,000, 4,000,000 and 6,000,000 work. The author attributes it to the CH343P baud generator, not the driver or ESP32: https://github.com/leeebo/ch343ser_linux (README). [V as that author's report; not reproduced here.] **This unit reports the same bcdDevice (0x0445)**, so avoid those rates on macOS too [I].
- Recommendation [I]: use 460800 as the default protocol rate and 921600 for flashing. 115200 works for bring-up but is slower than the 250 kbit/s air rate: a 127-byte frame takes about 11 ms on the wire (2.8 ms at 460800), which hurts latency and bursts. Go to 2 Mbaud for I/Q debugging after a CRC soak test.
- The board is currently attached **through a chain of USB hubs** (4-port hub -> USB2.1 hub), not directly to the laptop [V, `ioreg -p IOUSB`]. Do the soak test in that setup and directly attached.

### Boot noise
The ROM bootloader prints on UART0 at 115200 after every reset (default eFuses, S5 sec. 3.3). The host protocol must discard leading garbage. Do not burn eFuses to silence it.

## 3. Peripherals and pins

### LCD (GC9A01A, 240x240 round IPS, SPI, write-only)
| Signal | GPIO |
|---|---|
| DC | 8 |
| CS | 9 |
| SCLK | 10 |
| MOSI | 11 |
| RST | 12 |
| Backlight | 40, **active high** (GPIO -> R2 1 k -> N-FET Q1 gate, R6 10 k pull-down, so off at reset) |

No MISO, no tearing-effect line. [V] S3 LCD block; S4 `Arduino/libraries/TFT_eSPI_Setups/Setup207_GC9A01.h:16-23,35` (80 MHz SPI), `Arduino/examples/ESP32-S3-LCD-1.28-Test/DEV_Config.h:56-62`.

### Other
- IMU QMI8658C: SDA 6, SCL 7 (4.7 k pull-ups), INT1 47, INT2 48. SDO/SA0 tied to GND. The demo defines both 0x6A and 0x6B and probes them (`QMI8658.cpp:5-6,539`). [V]
- Battery sense: GPIO1 (ADC1_CH0). **Vendor conflict**: S1/S2 say 200 k/100 k and the demo multiplies by 3 (`ESP32-S3-LCD-1.28-Test.ino:78`), but the text of schematic S3 reads R4 = 100 k, R7 = 100 k (ratio 2). [V that they disagree]. Irrelevant for the gateway.
- Buttons: BOOT (GPIO0, usable as a user button at runtime, e.g. "permit join") and RESET. [V]
- User LED: **none** on a GPIO. [V] no LED in S3 schematic. Use the LCD/backlight for status.
- Headers (1.27 mm, 2x10): H1: GPIO36, 46, 35, 45, 34, 42, 33, 41, 21, 40, 18, 39, 17, 38, 16, 37, 15, VSYS, 14, GND. H2: GND, GND, VSYS, 3V3, GPIO6, BOOT, GPIO7, RUN, GPIO8, GPIO0, GPIO9, GPIO1, GPIO10, GPIO2, GPIO11, GPIO3, GPIO12, GPIO4, GPIO13, GPIO5. [V] S3 H1/H2. Several header pins are shared with LCD/IMU/backlight. UART0 (43/44) is not on the headers.

## 4. Strapping and reserved pins

- Strapping: GPIO0, GPIO3, GPIO45, GPIO46 (S5 sec. 2.3.4 and 3).
- **GPIO45 has a 10 k pull-up to 3V3 (R18)**. [V] S3. On a bare chip, high on GPIO45 selects 1.8 V VDD_SPI; the board works with a 3.3 V flash, so the eFuse `VDD_SPI_FORCE` must already select 3.3 V on this in-package-PSRAM part [I; S5 sec. 3.2 describes the override]. Do not drive GPIO45 and never touch VDD_SPI eFuses. Check read-only with `espefuse summary` once tools exist.
- GPIO26-32: flash and in-package PSRAM (CS1 = GPIO26). Do not use (S5 Table 2-14, S6).
- GPIO33-37: **free** on this board, because PSRAM is quad, not octal (S5 Table 2-14). [V]
- GPIO19/20: not accessible (section 2). GPIO43/44: owned by the CH343P link.

## 5. Recommended sdkconfig [I, derived from the facts above; not build-tested]

```
CONFIG_IDF_TARGET="esp32s3"
CONFIG_ESPTOOLPY_FLASHSIZE_16MB=y
CONFIG_ESPTOOLPY_FLASHMODE_QIO=y
CONFIG_ESPTOOLPY_FLASHFREQ_80M=y
CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ_240=y

# PSRAM: not needed by the radio path. Leave off at first; if enabled it MUST be quad.
# CONFIG_SPIRAM=y
# CONFIG_SPIRAM_MODE_QUAD=y
# CONFIG_SPIRAM_SPEED_80M=y

# UART0 carries the host protocol, so no text console on it in release builds.
CONFIG_ESP_CONSOLE_NONE=y
CONFIG_BOOTLOADER_LOG_LEVEL_NONE=y
# Debug variant instead: CONFIG_ESP_CONSOLE_UART_DEFAULT=y (GPIO43/44)
```
Do not set `CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG` (nothing is wired to it).

### Deltas against the reference repos
- `esp-sdr/sdkconfig.defaults.esp32s3`: sets `CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG=y` and 2 MB flash. Console must be overridden. Its UART0 transport (enabled by default, TX default GPIO43, 2 Mbaud) matches this board's wiring.
- `esp32s3-zigbee-sdr/platformio.ini` `[env:s3]`: `board_build.arduino.memory_type = qio_opi` (**octal** PSRAM, wrong here; PSRAM will not initialise as configured, and whether that aborts the boot is untested. The only explicit PSRAM allocation in `src/` is the Feather framebuffer, `feather.h:14`, so the `s3` radio code itself does not ask for PSRAM) and `-DARDUINO_USB_CDC_ON_BOOT=1` / `ARDUINO_USB_MODE=1` (**`Serial` would go to the unconnected native USB**). For this board use `qio_qspi` and `ARDUINO_USB_CDC_ON_BOOT=0`.
- Same repo `[env:feather]` targets a 4 MB / 2 MB-PSRAM board with its own GPIOs (display backlight 45, NeoPixel 33 per its README). Do not reuse those pin numbers: GPIO45 is a strap with a pull-up here.

## 6. RF considerations

- [V] Small round PCB (R = 18.25 mm, S3 p3), ceramic chip antenna at the bottom edge, between the BOOT and RESET keys.
- [I] The 32.4 mm LCD on the front covers most of the disc, likely including the area behind the antenna. Its metal frame/FPC can detune and shadow it. Expect less range than a dev board with a free PCB antenna; sensitivity and pattern are unmeasured.
- [I] Harmonics of 40 MHz and 80 MHz fall on 2400/2440/2480 MHz, near Zigbee channels 11 (2405), 18 (2440) and 26 (2480). The LCD demo clocks SPI at 80 MHz. Keep SPI idle or slow during reception (or update the screen rarely), use a static backlight level (100% or off, no PWM), and prefer channels 15, 20 or 25 for bring-up; compare packet error rate with the LCD on and off.
- [I] With no battery fitted, the 3V3 LDO is fed from the output node of the switching charger. Possible supply ripple; a fix is not needed unless measurements show spurs.
- [I] Place the board in free space: USB extension cable, away from the laptop, USB 3 hubs (2.4 GHz noise) and Wi-Fi access points. It is currently plugged into a dock with a USB 3 hub and Ethernet adapter (section 2), a poor position for RF tests.
- [V as a warning in `esp-sdr/README.md:103-105`] The radio draws current spikes at start-up and weak 3.3 V supplies can brown out in a loop. Here the 3V3 rail is an 800 mA LDO, but it is fed through D1 and the charger; if the board reboots when the radio starts, suspect supply first.

## Implications for the gateway

1. The only host link is UART0 through the CH343P. Design the protocol for 8N1 without hardware flow control, with framing, CRC and resynchronisation. HA radio protocols with their own software flow control/ACKs fit this.
2. One serial stream is shared by protocol, flashing and boot ROM text. Logs need to be off, or encapsulated inside protocol frames; use the LCD for status.
3. A host-triggered reset is possible at port open. With a host-side stack (zigbee-on-host restores its saved network state on the host, `zohAdapter.ts:218`), keys, frame counters and device tables live on the host; the radio firmware must announce its reset and accept being fully reconfigured (channel, PAN ID, addresses, pending table). Only a stack running on the ESP32 would need NVS persistence (the reference loses its key on reset, per its README:12).
4. 16 MB flash leaves ample room for OTA/dual partitions, useful for the later Wi-Fi transport. Note that Wi-Fi transport and the SDR share the single radio, so a future "Wi-Fi endpoint" is a radio time-sharing problem, not just a transport swap [I].
5. Build for quad PSRAM or none. Copying the reference `s3` env unchanged will not work.
6. Keep a transport abstraction (UART now, TCP later).

## Open questions / risks

- Maximum lossless baud on this Mac and on the HA host (needs a CRC loopback soak test).
- Does opening/closing the port reset the board under macOS, pyserial, and the HA radio library? Measure with an uptime/boot counter. Opening: no reset seen in 6 opens with pyserial on macOS (M1) and apparently none in one by Ziggurat on Linux (M9). Closing: open.
- Where does Home Assistant run? Docker Desktop has no direct USB passthrough; it offers USB/IP since 4.35 (https://docs.docker.com/desktop/features/usbip/), and using the Mac itself as the USB/IP server is unverified. So a TCP bridge (ser2net or `socket://`) or moving the dongle to the HA host is needed.
- Actual chip revision, eFuse state and flash ID of this unit: read with `esptool chip_id`/`flash_id` and `espefuse summary` when tools are installed (read-only, but these reset the chip).
- RF sensitivity and TX power with the LCD assembled; no vendor data.
- ESP32-S3R2 is end-of-life in S5; later boards may ship S3RH2 (chip revision v0.2). Raw radio tricks can be revision or PHY-library sensitive.
- Battery divider value conflict (cosmetic).
- I found no vendor GitHub repository specific to this board; demo code is the zip in S4.

## Verification notes

Second-pass check on 2026-12-25 against the schematic (re-downloaded, byte-identical), datasheet v2.2 text, the S1/S2 pages, demo sources, both reference repos and live `ioreg`.

Confirmed: SoC, flash, PSRAM, crystal, all LCD/IMU/battery/UART pins, header lists, GPIO45 pull-up, U9 truth table (re-derived from the transistor connections), CTS unconnected, GPIO19/20 not routed, Apple CDC driver binding.

Changed:
- Baud rate: read the CH343P sweep at its source and added its list of failing rates; this unit has the same bcdDevice. Default recommendation raised to 460800.
- Reset on open: added the pyserial ordering trap, the herdsman `tiSerialSkipBootloader` trap and the ESP-SDR `SYNC` advice; the earlier "same state" rule was incomplete.
- State persistence: corrected for a host-side Zigbee stack.
- Reference `s3` env: softened the PSRAM failure wording (consequence untested).
- Added the USB hub chain, the supply warning, and corrected the Docker Desktop statement.

Still unverifiable without touching hardware: lossless baud rate on this Mac; whether opening the port resets the board on macOS; the unit's chip revision, eFuses and flash ID; RF sensitivity and the effect of the LCD; the battery divider ratio (docs say 200k/100k, schematic says 100k/100k); whether the recommended sdkconfig builds and boots.
