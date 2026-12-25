# 06 - Toolchain: build, flash, monitor, test

Scope: Apple silicon Mac to Waveshare ESP32-S3-LCD-1.28 (CH343 bridge). Date: 2026-12-25. Nothing was installed or flashed, and the serial port was not opened.

Paths below: `ZB` = `daniloc/esp32s3-zigbee-sdr` at commit `c87432a`, `SDR` = `ESPARGOS/esp-sdr` at commit `3ab3b65`.

## 0. Recommendation

- Native **ESP-IDF v5.3.2** (tag), classic `install.sh esp32s3` into `~/esp`, driven by **Homebrew Python 3.12**, with IDF's own CMake 3.30.2 and Ninja.
- Vendor the `esp_sdr` and `sdr_os` components from NoModem at the commit the zigbee demo pins.
- Flash and monitor natively over CH343. Use Docker (`espressif/idf:v5.3.2`) only as a build fallback.
- Upgrade IDF later only as a deliberate step with an RF regression test.

## 1. Verified host state

| Item | Value |
|---|---|
| OS | macOS 27.0.1 on Apple silicon (arm64) |
| python3 | 3.14.6 (python.org framework install). No python3.12/3.13, uv, pipx |
| Tools present | Homebrew 7.0.9, cmake 4.4.2, ninja 1.13.2, Apple clang 21.0.0, git 2.54.0, node |
| Absent | `~/esp`, `~/.espressif`, `~/.platformio`, esptool, pio, dfu-util, ccache |
| Docker | CLI 29.4.3; **daemon not running** |

## 2. What each reference requires

### 2.1 esp32s3-zigbee-sdr (MIT; the working Zigbee demo)

- pioarduino platform `53.03.13`, `framework = arduino` (`ZB/platformio.ini:5-7`).
- That platform bundles Arduino-ESP32 3.1.3, esp32-arduino-libs `idf-release_v5.3-489d7a2b`, ESP-IDF 5.3.2 and esptool 4.8.6 (platform.json: https://raw.githubusercontent.com/pioarduino/platform-espressif32/53.03.13/platform.json).
- Radio driver: `jonathanmuller/NoModem` pinned at `894ad5ba...` (`ZB/setup.sh:6-13`), components `esp_sdr` and `sdr_os`, compiled from source (`ZB/radio.py:12-18`).
- `librftest.a` from `espressif/esp-phy-lib@1f551c53...`, SHA-256 checked (`ZB/setup.sh:14-17`, `ZB/radio.py:10-11`), prepended to the link (`ZB/radio.py:19`).
- `ZB/idf53.h:1-4` declares `esp_wifi_bt_power_domain_on()`, missing from the exported headers.
- README: keep the CPU at 240 MHz; changing board definition, clock, optimisation flags or SDK can affect timing (`ZB/README.md:48`).
- Licences: `esp_sdr` is GPL-3.0-or-later and `sdr_os` is AGPL-3.0-or-later (README credits section). This affects how our repo can be licensed and distributed.

Two settings are **wrong for our board**:

| Demo setting | Our board | Change |
|---|---|---|
| `memory_type = qio_opi` (octal PSRAM), `ZB/platformio.ini:8` | ESP32-S3R2, 2 MB PSRAM (R2 is quad; inference from the part number), 16 MB flash | quad PSRAM or PSRAM off |
| `ARDUINO_USB_CDC_ON_BOOT=1`, `ZB/platformio.ini:13-14` (Serial = native USB) | USB-C goes to a CH343P on UART0, GPIO43/44 | Serial/protocol on UART0 |

Board facts: https://docs.waveshare.com/ESP32-S3-LCD-1.28

### 2.2 esp-sdr (GPL-3.0; receive-only generic firmware)

- S3 is pinned to ESP-IDF commit `25fe69f946311abdaf9ad56591f25fedbc20ac98` (`SDR/firmware-targets.json:44-49`). CI checks out exactly that commit (`SDR/.github/workflows/firmware.yml:39-45`), and `tools/build_firmware.py` refuses any other revision.
- That commit reports version **6.2.0** (https://raw.githubusercontent.com/espressif/esp-idf/25fe69f946311abdaf9ad56591f25fedbc20ac98/tools/cmake/version.cmake), dated 2026-07-11. It is a development snapshot.
- `SDR/dependencies.lock` (`idf: 6.2.0`, `target: esp32s31`) concerns the S31 streaming build. The S3 burst build disables the component manager (`SDR/CMakeLists.txt`).
- Uses `esp-dsp` as a git submodule, `CONFIG_ESP_PHY_ENABLE_CERT_TEST=y` and `CONFIG_ESP_PHY_DEBUG=y` (`SDR/sdkconfig.defaults.esp32s3:3-4`).
- UART transport is on UART0 at 2,000,000 baud, GPIO43/44 (`SDR/sdkconfig.defaults.esp32s3:28` and following; `SDR/main/common/burst_serial.c:90-96`). This is a useful template for our CH343 link.

### 2.3 How tightly is the PHY blob pinned, and why

The SDR path depends on:

- Undocumented registers (`0x60033d5c`, `0x60033d90`, `0x60033d64`, `0x6001c02c`) and fixed SRAM banks `0x3FCB0000-0x3FCE0000` (`SDR/main/targets/esp32s3/sram_guard.ld`; NoModem `radio_guard.ld`).
- Private symbols in ROM, `libphy.a` and `librftest.a`: `set_chanfreq`, `set_rf_freq_offset`, `force_rx_gain`, `force_tx_gain`, `force_txon_mode`, `stop_tx_tone`, `rom_pbus_*` (NoModem `esp_sdr_priv.h`).
- In esp-sdr also `--wrap` hooks on blob internals and a patched entry in the `g_phyFuns` table at slot 11 (`SDR/main/common/rx_gain_verify.c:23-55`; its header comment says these ABIs belong to the pinned PHY/ROM). Also `SDR/main/CMakeLists.txt:95-116` and `rx_calibration_link.cmake`.

PHY library submodule commits by IDF version (GitHub contents API for `components/esp_phy/lib`):

| ESP-IDF | esp-phy-lib | esp_wifi/lib |
|---|---|---|
| v5.3.2 | `1f551c53` | `75710820` |
| `489d7a2b` (Arduino libs used by the demo) | `1e3487dc` | not checked |
| v5.4.2 | `fc76520d` | `206fe3e1` |
| v5.5 | `f6746cee` | `8a1b7bbc` |
| v6.1.1 | `20f1db05` | `ec08f0ce` |
| esp-sdr pin | `e294ff03` | `77143eec` |

Conclusions:

- Verified: `librftest.a` in the demo is the same esp-phy-lib commit as the IDF v5.3.2 submodule. A native v5.3.2 build with `CERT_TEST=y` links it automatically (`components/esp_phy/CMakeLists.txt` in v5.3.2), so no separate download is needed.
- Verified: the demo's Arduino libs point at a different esp-phy-lib commit (`1e3487dc`), **but the ESP32-S3 blobs are byte-identical in both commits**. SHA-256 matches for `libphy.a` (`95560823...`), `librftest.a` (`c54d1422...`), `libbtbb.a`, `librfate.a` and `libbttestmode.a`. A native v5.3.2 build therefore uses the same PHY blobs as the demo. What can still differ: `esp_phy`/`esp_hw_support` source between v5.3.2 and `489d7a2b`, sdkconfig, compiler flags (the demo adds `-O3`) and the Wi-Fi libs (not used by the driver).
- Verified: `esp_sdr` source is not locked to one IDF. NoModem targets IDF 6.1.1 (https://github.com/jonathanmuller/NoModem/tree/894ad5ba5fbcc533729b2a003d1a88e1adf56fc5), and the demo compiles the same `.c` files against 5.3 through its own script and a header shim. NoModem's **CMake files do not work unchanged on 5.3.2** (section 4).
- Inference: the symbols tolerate several releases, but RF behaviour (gain tables, calibration, timing) may shift with each blob. Pin the exact tag and record blob hashes.

## 3. ESP-IDF installation options

Releases now available: v5.3.6, v5.4.5, v5.5.7, v6.0.3, v6.1.1, v6.2-beta1 (https://github.com/espressif/esp-idf/releases). We choose 5.3.2 for reproducibility, not recency.

| Option | Verdict |
|---|---|
| Classic `install.sh` | **Recommended.** Simple, pinned by git tag, documented for 5.3.2: https://docs.espressif.com/projects/esp-idf/en/v5.3.2/esp32s3/get-started/linux-macos-setup.html |
| EIM (`brew tap espressif/eim; brew install eim`) | Current recommended installer for IDF 6.x; supports host Python 3.10-3.15 (https://docs.espressif.com/projects/idf-im-ui/en/latest/prerequisites.html). Its support for Python 3.14 does not show that IDF 5.3.2 works on it. Not needed here |
| Docker `espressif/idf:v5.3.2` | Has a linux/arm64 image (`docker manifest inspect`). Build only: no USB serial passthrough on macOS |

### Python 3.14

- IDF 5.3.2 only enforces a minimum (3.8) and has no upper bound (`tools/python_version_checker.py:23`).
- A `pydantic-core` build failure on Python 3.14 was reported on macOS with IDF 5.5.1: https://github.com/espressif/esp-idf/issues/17731. The issue thread says it is fixed for all supported branches by re-running the install script.
- The fix lives in the constraints file that `install.sh` downloads, which is shared by all 5.3.x. The current https://dl.espressif.com/dl/esp-idf/espidf.constraints.v5.3.txt states `newest-python: 3.15` and allows `pydantic-core` up to 2.50.5. So 3.14 will **probably install**; it is untested with the v5.3.2 tag's own scripts.
- **3.12 is still the conservative choice**, not a hard requirement.
- `tools/detect_python.sh` takes the first `python3` on PATH and overwrites `ESP_PYTHON`, so put 3.12 first on PATH for both `install.sh` and `export.sh`.

### CMake 4 risk

In v5.3.2's `tools.json`, `cmake` and `ninja` are `on_request`, so by default the build would use Homebrew CMake 4.4.2. CMake 4 rejects `cmake_minimum_required` below 3.5. The declarations checked in this tree pass: `project.cmake` and the bootloader subproject say 3.16, and upstream mbedTLS 3.6.2 says 3.5.1. So a CMake 4 failure is a low risk, not an expected one (not built). For reproducibility, still install IDF's CMake 3.30.2 with `idf_tools.py install cmake ninja`.

## 4. Setup sequence (copy-paste)

Time and size figures are estimates, not measurements. Download time depends on the network.

| Step | Disk (est.) | Time (est.) |
|---|---|---|
| brew packages | 0.2 GB | 2 min |
| IDF clone, shallow with submodules | 1-1.5 GB | 3-8 min |
| Toolchains and Python env | 1.5-2 GB | 3-8 min |
| First build / incremental | 0.3 GB | 1-3 min / seconds |

```sh
# 1. prerequisites
brew install python@3.12 dfu-util ccache
export PATH="$(brew --prefix python@3.12)/libexec/bin:$PATH"
python3 --version            # expect 3.12.x

# 2. ESP-IDF v5.3.2
mkdir -p ~/esp
git clone -b v5.3.2 --depth 1 --recursive --shallow-submodules \
  https://github.com/espressif/esp-idf.git ~/esp/esp-idf-v5.3.2
cd ~/esp/esp-idf-v5.3.2
./install.sh esp32s3
python3 tools/idf_tools.py install cmake ninja

# 3. activate (every new shell)
export PATH="$(brew --prefix python@3.12)/libexec/bin:$PATH"
. ~/esp/esp-idf-v5.3.2/export.sh
idf.py --version && cmake --version   # expect v5.3.2 and 3.30.2

# 4. smoke test outside the repo
cp -r $IDF_PATH/examples/get-started/hello_world /tmp/hello && cd /tmp/hello
idf.py set-target esp32s3 build
```

The factory backup in section 6 is optional.

Project components (sketch): `components/esp_sdr`, `components/sdr_os` and `third_party/esp-sdr` from NoModem `894ad5ba` (vendored, with licences). `esp_sdr`'s `PRIV_INCLUDE_DIRS` expects `../../third_party/esp-sdr`, so keep that layout.

**Porting changes needed on 5.3.2** (from reading source; not built):

1. `sdr_os/CMakeLists.txt` has `PRIV_REQUIRES esp_hal_usb esp_hal_uart`. Those components do not exist in v5.3.2 (nor in 5.4.2/5.5 for `esp_hal_usb`), so CMake configuration will fail. Replace it, compiling only `sdr_os.c` as the demo does (`ZB/radio.py:18`). `sdr_console.c` writes directly to the console FIFO and would clash with our UART0 protocol.
2. `esp_sdr.c:210` calls `esp_wifi_bt_power_domain_on()`. v5.3.2 defines it in `phy_init.c` but the headers checked do not declare it. Force-include a prototype for the C sources, as `ZB/idf53.h` does.
3. `CONFIG_ESP_PHY_DEBUG` and `CONFIG_ESP_PHY_DISABLE_PLL_TRACK` **do not exist in 5.3.2** (absent from `components/esp_phy/Kconfig` in v5.3.2, `489d7a2b`, v5.4.2 and v5.5; present in v6.1.1). NoModem relies on them to stop the PHY's 1 s PLL/parameter tracking. On 5.3.2 `esp_phy_enable()` starts that timer (`phy_common.c`, `phy_track_pll_init()`), so it can retune or adjust the radio in the middle of a frame. The demo runs with it. Candidate fix: call `phy_track_pll_deinit()` (`esp_private/phy.h`) after `esp_sdr_init()`, and never call `esp_phy_disable()` afterwards because it deinitialises the timer again. Test on hardware, including long-term drift.
4. The demo compiles everything with `-O3`. Set `-O3` on the radio and DSP components (`target_compile_options`) to match its timing; `CONFIG_COMPILER_OPTIMIZATION_PERF` is only `-O2`.

Starting `sdkconfig.defaults` (to be validated on hardware):

```
CONFIG_IDF_TARGET="esp32s3"
CONFIG_ESPTOOLPY_FLASHSIZE_16MB=y
CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ_240=y
CONFIG_COMPILER_OPTIMIZATION_PERF=y
CONFIG_ESP_PHY_ENABLE_CERT_TEST=y
CONFIG_ESP_PHY_RF_CAL_FULL=y
CONFIG_FREERTOS_HZ=1000
# radio task owns core 1; keep the watchdogs, but do not check core 1's idle task
CONFIG_ESP_INT_WDT=y
CONFIG_ESP_TASK_WDT_EN=y
CONFIG_ESP_TASK_WDT_CHECK_IDLE_TASK_CPU0=y
CONFIG_ESP_TASK_WDT_CHECK_IDLE_TASK_CPU1=n
# UART0 belongs to the host protocol
CONFIG_ESP_CONSOLE_NONE=y
CONFIG_BOOTLOADER_LOG_LEVEL_NONE=y
```

The calibration and watchdog lines follow NoModem's `components/lte_netif/sdkconfig.lte`, the settings its driver was calibrated with. esp-sdr disables both watchdogs because its ring capture masks interrupts for a whole run; a gateway should not need that. Do **not** copy `CONFIG_FREERTOS_UNICORE=y` from esp-sdr: the zigbee demo uses the second core to prepare ACKs (`ZB/src/live.h:77`). During bring-up keep the console on UART0, then turn it off. The ROM bootloader still prints at 115200 on reset, so the host protocol must resynchronise past garbage.

## 5. PlatformIO (pioarduino) alternative

Pros: reproduces the demo's toolchain and libs with `./setup.sh && pio run -e s3` (board fixes from 2.1 still needed), which makes it a good A/B reference for RF behaviour.

Cons: Arduino layer and precompiled libs limit sdkconfig control; libs and IDF are a mixed set; third-party platform fork; demo's env needs PSRAM and console changes.

Python: PlatformIO Core is separate from the platform, and one third-party log reports "Python version must be between 3.10 and 3.13" for pioarduino 55.03.35 (unconfirmed origin). Install Core under 3.12:

```sh
/opt/homebrew/opt/python@3.12/bin/python3.12 -m venv ~/esp/pio-venv
~/esp/pio-venv/bin/pip install platformio
~/esp/pio-venv/bin/pio run -e s3     # in a scratch copy of the demo
```

Untested here. Expect roughly 2-4 GB under `~/.platformio`.

## 6. Flashing and monitoring this board

Path: Mac, USB-C, CH343P, UART0 (GPIO43/44). There is no native USB CDC or JTAG on this connector. macOS already enumerates it as `/dev/cu.usbmodem*` without a vendor driver.

- Auto-reset: Waveshare says the board supports auto-download over Type-C. The usual circuit maps DTR/RTS to GPIO0/EN (general esptool knowledge, not checked against the schematic).
- Manual download mode: hold **BOOT**, press and release **RESET**, release BOOT (Waveshare page).
- Baud: start at **921600**; try 2000000 once stable. esp-sdr uses 2 Mbaud for data on UART0, which suggests the chip side is fine; the CH343 path at 2 Mbaud on this Mac is untested.

The IDF 5.3 environment ships esptool 4.x (`esptool.py`, underscore commands). esptool 5.x, including Homebrew's 5.7.0, uses `esptool` and hyphenated commands (`chip-id`, `flash-id`, `read-flash`, `write-flash`).

```sh
PORT=/dev/cu.usbmodemXXXX

# Read-only with respect to flash, but resets the chip
esptool.py --chip esp32s3 --port $PORT chip_id
esptool.py --chip esp32s3 --port $PORT flash_id    # expect 16MB

# Optional: back up factory firmware before the first write
esptool.py --chip esp32s3 --port $PORT --baud 921600 \
  read_flash 0 0x1000000 ~/esp/waveshare-factory-16MB.bin

# Restore
esptool.py --chip esp32s3 --port $PORT --baud 921600 \
  write_flash 0 ~/esp/waveshare-factory-16MB.bin

# Normal development
idf.py -p $PORT -b 921600 flash
idf.py -p $PORT monitor          # Ctrl-] exits; decodes backtraces; resets on open
python -m serial.tools.miniterm $PORT 115200 --dtr 0 --rts 0   # Ctrl-] exits
```

`idf.py monitor` needs an interactive terminal. For scripts, CI or agents, capture logs with a short pyserial script that has a timeout.

Only one program can use the port, so stop monitors and Home Assistant before flashing. Opening the port can toggle DTR/RTS and reset the board; the host driver and the HA integration must tolerate that or hold the lines deasserted (inference; verify on hardware).

## 7. Host tests and host tools

Keep PHY/MAC/framing code free of IDF headers and test it on the Mac. The demo already does this: `ZB/test/run.sh` compiles `test/{phy,lighting,interview}.cpp` with `c++ -std=c++17 -O2 -Wall -Wextra`; README reports 144 synthetic waveforms.

```sh
# layout: host_test/CMakeLists.txt with enable_testing() + add_test()
cmake -S host_test -B build-host -G Ninja -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined"
cmake --build build-host && ctest --test-dir build-host --output-on-failure

/opt/homebrew/opt/python@3.12/bin/python3.12 -m venv .venv
.venv/bin/pip install pyserial numpy pytest esptool
```

Run host tests in a shell without IDF activated (Homebrew cmake is fine; require `cmake_minimum_required(VERSION 3.16)`). Add `.venv/`, `build*/`, `sdkconfig` and flash dumps to `.gitignore`. Apple clang builds do not catch Xtensa timing or alignment behaviour.

## 8. Fallbacks

1. **Build fails natively** (Python or CMake): Docker build, native flash. Start Docker Desktop first. The image is several GB (estimate).

```sh
docker run --rm -v "$PWD":/project -w /project -e HOME=/tmp \
  espressif/idf:v5.3.2 idf.py set-target esp32s3 build
# then on macOS, with .venv esptool 5.x, using offsets from build/flash_args:
cd build && ../.venv/bin/esptool --chip esp32s3 -p /dev/cu.usbmodemXXXX -b 921600 write-flash @flash_args
```

2. **Radio misbehaves on native 5.3.2**: build the unmodified demo approach with pioarduino (section 5) and compare.
3. **Want esp-sdr for RF diagnostics**: separate checkout at commit `25fe69f9...` in `~/esp/esp-idf-sdr`, `git submodule update --init` in esp-sdr, then the `idf.py -B build-s3 ...` command in its README. Or use the ESPARGOS browser flasher (flashing replaces our firmware).

## Implications for the gateway

- One primary toolchain (IDF 5.3.2, native) is enough; a second IDF is needed only to run stock esp-sdr.
- The host link is UART0 through CH343, not USB CDC. Logs, ROM boot text and the Home Assistant protocol share that wire. Choose the baud rate with the HA-side protocol in mind.
- Port the demo from Arduino to IDF: `Serial` to the UART driver, `Preferences` to NVS, keep mbedTLS, `IRAM_ATTR` and the pinned-core task. The `idf53.h` shim or a proper private include is still needed.
- Transmit capability comes from the NoModem driver; stock esp-sdr is described as receive-only.
- Future Wi-Fi transport conflicts with this design: the radio is taken over by SDR use, and the demo keeps Wi-Fi networking off (`ZB/README.md:5`). A Wi-Fi endpoint on the same S3 likely needs time-slicing or a second chip (inference).

## Open questions / risks

1. `esp_sdr` + `sdr_os` need the section 4 porting changes on native IDF 5.3.2; do they then build and run? `heap_memory_layout.h`, `uart_ll.h` and `sensitive_reg.h` exist there. Not built.
2. How much does the 1 s PHY tracking timer disturb receive/transmit on 5.3.2, and is stopping it safe?
3. PSRAM type and flash size need confirmation with `flash_id` and boot log.
4. Exact host baud and reset behaviour of CH343 on macOS and on the Home Assistant host.
5. GPL-3.0 and AGPL-3.0 components: is that acceptable for the user's repository?
6. Transmitting through undocumented paths has had no RF compliance testing (`ZB/README.md`).
7. Which machine runs Home Assistant, and can the board be plugged into it (or is a network serial bridge needed)?

## Verification notes

Checked independently on 2026-12-25 against the cloned repos, ESP-IDF source at the named refs, and downloaded blobs. Nothing was built, installed or flashed.

Changed:

- **2.3**: removed the claim that the demo's `libphy.a` differs from native 5.3.2. The commits differ, but all five S3 archives are byte-identical.
- **4**: added the porting changes (missing `esp_hal_usb`/`esp_hal_uart` components, missing prototype, PLL tracking timer, `-O3`). The report had implied the NoModem components drop in unchanged.
- **4**: removed `CONFIG_ESP_PHY_DEBUG`, which 5.3.2 does not have. Replaced the disabled watchdogs with NoModem's settings and added full PHY calibration.
- **3**: downgraded the Python 3.14 and CMake 4 risks after reading the issue thread, the current v5.3 constraints file and the CMake declarations.
- **4, 6**: marked the factory backup optional; noted that `idf.py monitor` needs a TTY.

Still unverifiable without hardware or a build:

- Whether the ported components build and work on 5.3.2, and the effect of the tracking timer.
- Quad PSRAM type (Waveshare's page gives only "ESP32-S3R2, 2 MB"), CH343 stability at 921600 and 2000000 baud, and DTR/RTS reset behaviour on macOS.
- The contents of the prebuilt Arduino libs archive: blob identity was checked at the esp-phy-lib commit it references, not by unpacking the archive.
- Disk and time estimates.
