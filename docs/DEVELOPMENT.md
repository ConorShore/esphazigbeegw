# Development guide

From a fresh clone to a working gateway and a passing test run. What the project is: [README](../README.md). Its state:
[STATUS.md](STATUS.md). Using it with Home Assistant: [HOME-ASSISTANT.md](HOME-ASSISTANT.md). Design and milestones: [PLAN.md](PLAN.md).

> **Radio warning.** The firmware transmits through undocumented hardware features. Transmit power, RSSI and
> spectrum are uncalibrated, and there has been no RF compliance testing. You are responsible for what your board
> transmits. Transmit only on a channel you may use, keep the power limit in the source, and prefer
> receive-only commands while you explore.

Contents: [1 Host](#1-what-you-need) · [2 Toolchain](#2-install-the-toolchain) ·
[3 Radio driver](#3-fetch-the-radio-driver) · [4 Build](#4-build) · [5 Flash](#5-flash) ·
[6 Talk to the board](#6-talk-to-the-board) · [7 Serial bridge](#7-the-serial-bridge) ·
[8 Home Assistant](#8-connect-home-assistant) · [9 Tests](#9-tests) · [10 Source layout](#10-source-layout) ·
[11 Radio loop rules](#11-rules-for-the-radio-loop) · [12 Measurements](#12-measurements) ·
[13 Bring-up firmware](#13-bring-up-firmware) · [14 Pitfalls](#14-known-pitfalls) ·
[15 Continuous integration](#15-continuous-integration) ·
[16 Firmware updates](#16-firmware-updates) ·
[17 Compiler warnings](#17-compiler-warnings)

## 1. What you need

- An ESP32-S3 board with 16 MB of flash and a USB-UART bridge on UART0. This has run on the Waveshare ESP32-S3-LCD-1.28
  (ESP32-S3R2, CH343P bridge) and on two ESP32-S3-DevKit N16R8 boards with a bridge of the same family. What a board needs, and what was
  tested on which: [minimum requirements](HOME-ASSISTANT.md#supported-boards-and-minimum-requirements).
- A computer to build on:

| Host | State |
|---|---|
| macOS 27 on Apple silicon, ESP-IDF v6.1.1, Python 3.14, Homebrew CMake and Ninja | Used for everything in this repository |
| Intel Mac, older macOS | Untested |
| Linux | Untested for building and flashing (running the gateway on it: section 8). The scripts are plain `sh` and Python; paths and package names below are for macOS |
| Windows | Untested, and the scripts need a POSIX shell |

- Only for the Zigbee2MQTT route: Node 24. Only for building Ziggurat yourself: Rust. See section 8.

## 2. Install the toolchain

Use ESP-IDF **v6.1.1**, the version the radio driver's own project targets. The driver relies on private PHY
symbols and undocumented registers, so another version can fail to link or change how the radio behaves.
([research/06-toolchain.md](research/06-toolchain.md) was written before the first build and recommends v5.3.2.
That advice was not followed; its analysis of the PHY libraries is still useful.)

```sh
brew install cmake ninja python
export SSL_CERT_FILE=/etc/ssl/cert.pem       # see below
mkdir -p ~/esp
git clone -b v6.1.1 --depth 1 --recursive --shallow-submodules \
    https://github.com/espressif/esp-idf.git ~/esp/esp-idf-v6.1.1
~/esp/esp-idf-v6.1.1/install.sh esp32s3
```

These are the standard ESP-IDF steps, not a script of this repository. ESP-IDF v6.1.1 needs Python 3.10 or newer and
does not install CMake and Ninja by itself on macOS.

**Certificates.** The python.org build of Python for macOS comes without a configured CA bundle, so ESP-IDF's
downloads fail with certificate errors. `SSL_CERT_FILE` points Python at the bundle macOS provides. If
`/etc/ssl/cert.pem` does not exist on your system, set the variable to your own CA bundle before sourcing `env.sh`.

In every new shell, from the repository root:

```sh
. scripts/env.sh
```

[`scripts/env.sh`](../scripts/env.sh) sets `SSL_CERT_FILE`, `IDF_PATH` (default `~/esp/esp-idf-v6.1.1`) and
`ESPPORT` where they are unset, and activates ESP-IDF. It finds the port by the USB ID of the board's bridge
(`1A86:55D3`). If no such device or more than one is plugged in, it says so and leaves `ESPPORT` unset; set it yourself
then (`ls /dev/cu.usbmodem*`). Building needs no port.

The host tools have their own Python environment:

```sh
python3 -m venv .venv
.venv/bin/pip install -r host/tools/requirements.txt     # pyserial, pytest
```

## 3. Fetch the radio driver

```sh
scripts/fetch-deps.sh
```

This fetches [`jonathanmuller/NoModem`](https://github.com/jonathanmuller/NoModem) at a pinned commit into
`third_party/_fetched/` (gitignored) and refuses to continue if that copy is modified or at another revision. The firmware links
two components from it:

| Component | Licence | Use |
|---|---|---|
| `esp_sdr` | GPL-3.0-or-later | raw sample capture and DAC transmit |
| `sdr_os` | AGPL-3.0-or-later | thin operating system layer |

A firmware binary therefore contains GPL and AGPL code. Do not commit the fetched sources.

## 4. Build

```sh
(cd firmware/rcp && idf.py build)
(cd firmware/rcp && idf.py size)             # after a change to static data or IRAM code
```

`firmware/rcp/sdkconfig.defaults` selects the target and options. `sdkconfig` is generated and gitignored: if the defaults
change, delete it and build again. The version of a build is `0.3.0-dev` unless you pass `-DPROJECT_VER=...` (section 15). Main options of this project (`idf.py menuconfig`):

| Option | Default | Meaning |
|---|---|---|
| `BOARD_UART_BAUD_460800` | off (921600) | slower serial link; the host must use the same rate |
| `RCP_DIAG_PERIOD_S` | 30 | period of the debug counters, 0 = never |
| `SDR_RADIO_RX_GAIN` | 64 | fixed receive gain |
| `SDR_RADIO_TX_STEP_MAX` | 7 | transmit power limit, the highest step tried on this board. Leave it |
| `SDR_RADIO_ACK_TRIM_CYCLES` | 0 | start transmissions earlier or later |
| `SDR_RADIO_RETRY_GAP_US` | 1500 | extra wait before a retry after a missing ACK, up to 10000 us; 0 is the standard behaviour. Measured in [M8](measurements/M8-missed-acks.md); the link-experiment builds use 0 |
| `SDR_RADIO_ACK_SELFTEST` | off | bench test, **transmits ACKs** |
| `SDR_RADIO_LINK_EXP` | off | experiment on missed ACKs: varies, and on purpose degrades, the ACKs it **transmits**. Not for normal use. Results: [M8](measurements/M8-missed-acks.md). Built separately by `scripts/build-xp.sh` |

## 5. Flash

```sh
scripts/flash.sh firmware/rcp                # optional second argument: baud rate, default 921600
```

This replaces the factory firmware. Close anything that uses the port first.

**Do not use `idf.py flash` on macOS.** When more than about 320 bytes are queued towards this board's CH343P at once,
they arrive with the right count and the wrong content. Stock esptool sends larger blocks and failed 7 of 7 times with
"Checksum error". `flash.sh` runs [`esptool_paced.py`](../scripts/esptool_paced.py), which is esptool with writes cut into
192-byte pieces, each given time to leave the wire. The fault lies between the host application and the
CH343P's UART output; whether the chip or Apple's driver causes it is not known. Flashing from Linux is untested; the running gateway showed
no symptom there ([M9](measurements/M9-on-the-pi.md#serial-link)). Details:
[research/08-ch343-macos-corruption.md](research/08-ch343-macos-corruption.md).

`flash.sh` writes the whole layout and starts the board from slot 0. To install only a new application, with a check and a way back,
use the update tool of section 16.

If the board does not enter download mode by itself, hold BOOT, press and release RESET, then release BOOT.

## 6. Talk to the board

[`host/tools/spinel_probe.py`](../host/tools/spinel_probe.py) speaks Spinel to the board without a Zigbee stack. The first argument is a
serial device or `tcp://host:port`.

```sh
.venv/bin/python host/tools/spinel_probe.py $ESPPORT info
```

`info` should print a version starting `ESPHAZIGBEEGW/`, the EUI-64 and the radio state.

| Command | Does | Transmits |
|---|---|---|
| `info` | versions, capabilities, radio state | no |
| `stats` | counters of this firmware, cumulative since the chip started | no |
| `channel [N]` | show or set the channel | no |
| `scan [-c 11-26] [-p MS]` | energy per channel (uncalibrated) | no |
| `sniff -c N [-w FILE] [-n COUNT] [-t S]` | receive everything on a channel; `-w` writes a pcap, `-w -` pipes it | no |
| `soak [-t S] [-w WINDOW]` | load test of the serial link, radio off | no |
| `reset [--platform]` | reset the stack, or restart the chip | no |
| `beacon -c N[,N...]` | send Beacon Requests, list the answers | **yes** |
| `send -c N HEX` | send one MAC frame, given without FCS | **yes** |

All commands except `info`, `stats` and `channel` reset the Spinel stack, so do not run them against a board that a Zigbee host is using. `channel N` does not reset, but it retunes the radio under that host.
To watch in Wireshark:

```sh
.venv/bin/python host/tools/spinel_probe.py $ESPPORT sniff -c 20 -w - | wireshark -k -i -
```

A sniffer also hears networks that are not yours. Do not commit or publish such captures.

## 7. The serial bridge

[`host/tools/serial_bridge.py`](../host/tools/serial_bridge.py) puts the board on a TCP port and paces writes in the same way as the
flash script. The CH343P fault affects Spinel too. With 14 commands under way, 20 s through the bridge lost none of
7,741 commands; 15 s directly on the port lost 9 of 1,867 ([M4b](measurements/M4b-rcp-on-air.md#serial-link)). Use it on macOS for every Zigbee host.
With the board plugged into the Home Assistant machine it was not needed ([M9](measurements/M9-on-the-pi.md#serial-link)).

```sh
.venv/bin/python host/tools/serial_bridge.py $ESPPORT --baud 921600 --port 6638
.venv/bin/python host/tools/spinel_probe.py tcp://127.0.0.1:6638 info       # second terminal
```

It serves one client at a time and refuses others. Ctrl-C stops it and prints byte counts.

It listens on 127.0.0.1 unless told otherwise. If Home Assistant runs on another machine and the board stays on this one, it needs an
address on your network:

```sh
.venv/bin/python host/tools/serial_bridge.py $ESPPORT --baud 921600 --port 6638 --bind <mac-ip>
```

> **This exposes an unauthenticated, unencrypted port.** Anyone who can reach it can reconfigure the radio, transmit with it and
> read what it receives. Do this only on a network you trust, never forward the port, and stop the bridge when you are done.

## 8. Connect Home Assistant

| Route | State | Instructions |
|---|---|---|
| ZHA through the Ziggurat server | **Works.** Two devices joined, then an 8 h 17 min run ([M6](measurements/M6-zha-first-pairing.md), [M7](measurements/M7-soak.md)). Board on a Mac behind the bridge, Ziggurat on Home Assistant OS | [host/ziggurat/README.md](../host/ziggurat/README.md) |
| Zigbee2MQTT with the `zoh` adapter | Starts and forms a network on the S3 board; no device has been joined there this way. With the original ESP32 as radio one device joined ([M16](measurements/M16-esp32-rcp.md)) | [host/README.md](../host/README.md) |
| Board plugged into the Home Assistant machine | **Works** with ZHA and Ziggurat, without the bridge, observed for about 12 minutes ([M9](measurements/M9-on-the-pi.md)). **Untested** with Zigbee2MQTT | [host/ziggurat/README.md, section C](../host/ziggurat/README.md#c-board-plugged-into-the-home-assistant-machine-tested) |

Step by step, for a user: [HOME-ASSISTANT.md](HOME-ASSISTANT.md). The host forms a network and the board then transmits on the channel the host chose: see the warning at the top. Use a test network, not one you
depend on, and keep devices close; range has not been measured.

## 9. Tests

None of these needs a board or ESP-IDF. Use a shell in which `env.sh` has not been sourced.

**Unit tests and simulator** (`zb_phy`, `zb_mac`, `spinel`, `rcp_sim`), built with address and undefined-behaviour
sanitizers:

```sh
cmake -S tests/host -B build/host -G Ninja
cmake --build build/host
ctest --test-dir build/host --output-on-failure
```

A complete set was 38 tests on 2026-12-27. Two are left out if their tools are missing when CMake runs: `rcp_sim_probe` needs `.venv`
(section 2), and `rcp_sim_zoh` needs Node 24 from Homebrew and `npm ci` in `host/z2m`
([host/README.md](../host/README.md)). Run the first `cmake` line again after installing them. `zb_phy_replay` replays
generated (synthetic) bursts, not a recording from the air.

- `-DZB_SANITIZE=thread` checks the lock-free code. Use a separate build directory.
- A new `tests/host/<component>/test_*.c` is picked up automatically.
- `source_rules` enforces the rules for the pure C components (section 10).
- A compiler warning or a Python warning fails the build or the test ([section 17](#17-compiler-warnings)).

**Real-time layer** against simulated hardware:

```sh
firmware/components/sdr_radio/host_test/run.sh
```

It proves the logic, not the timing on the chip. `DEMOD=n` and `WAKE=n` change the simulated costs
([RCP-FIRMWARE.md](RCP-FIRMWARE.md#host-test)).

**Host tools**:

```sh
.venv/bin/python -m pytest host/tools
```

**Zigbee2MQTT** against a fake RCP, a few seconds: `scripts/ci/host-tests.sh z2m`, after `npm ci` in `host/z2m`.

**Update app** (`host/gateway_firmware`), against a simulated flash, serial loader and firmware (about three minutes):

```sh
.venv/bin/pip install --require-hashes -r host/gateway_firmware/requirements.txt
.venv/bin/python -m pytest tests/host/gateway_firmware
```

**Simulator by hand**: the firmware's protocol code with a simulated radio, for trying a Zigbee host without hardware.

```sh
build/host/rcp_sim/rcp_sim --tcp 9999
.venv/bin/python host/tools/spinel_probe.py tcp://127.0.0.1:9999 info       # second terminal
```

Options and scripts: [tests/host/rcp_sim/README.md](../tests/host/rcp_sim/README.md).

**Fuzzing** of the code that reads data from outside. The targets are `tests/host/fuzz/fuzz_*.c`, for radio frames (`mac_rx`), the framing and
value codecs (`hdlc`), streams of host commands with radio events between them (`spinel`), receive samples (`demod`), and all of it together
in the simulated board (`rcp_sim`). Three more compile the firmware's sources that need ESP-IDF, with stand-ins for it: the radio loop,
renderer and radio operations on a simulated receive engine and DAC (`sdr_radio`), the UART driver and the log (`board`), and `main.c` with
its resets and the saved configuration (`rcp_main`). They show nothing about time on the chip. The radio loop of the original ESP32 has no target. Each `ctest` run above replays their committed inputs, `tests/host/fuzz/corpus/`, on every platform. Looking for
new ones needs LLVM's clang with libFuzzer, for example on Linux; Apple's clang has none:

```sh
scripts/ci/fuzz.sh run 60                 # seconds for each of the eight targets; or: run 600 spinel demod
scripts/ci/fuzz.sh coverage               # which lines the inputs reach
scripts/ci/fuzz.sh reduce                 # drop found inputs that reach nothing new
scripts/ci/fuzz.sh python 60              # the parsers of the update app; runs on macOS, too
```

- A crash is minimised and left in `build/ci-report/fuzz/crashes/<target>/`. Run it again with
  `build/host/fuzz/fuzz_<target> <file>` from the unit-test build above. After the fix copy it to
  `tests/host/fuzz/corpus/<target>/regress-<what>`, and it stays a test.
- A crash can also be a fault of the simulation. Look for that first in `sdr_radio`: a rule that fails there has to be compared with what
  `sdr_rt.c` does before anything in the radio loop is changed ([section 11](#11-rules-for-the-radio-loop)).
- `sdr_radio` is left out with the thread sanitizer, because GCC's does not know a fence that the radio loop uses.
- The files `seed-*` are made from the frames and commands in the unit tests. If `fuzz_seeds` fails after you changed those, run
  `tests/host/fuzz/make_seeds.py`. Changing the input format of a target makes its older inputs meaningless.
- `test_fuzz.py` in the update app's tests changes manifests, images, release lists, OTA data and the Supervisor's answers at random and checks two rules: only
  documented errors, and nothing but the genuine file is ever written to the board. For a new board it also changes factory packages, the contents of the flash and the commands:
  the flash stays as it is without the button or the exact confirmation, and holds only the genuine package afterwards. A failure names the seed and the case
  (`FUZZ_SEED`, `FUZZ_CASE`).
- Results: [M12](measurements/M12-fuzzing.md).

**Coverage**: which lines and branches the tests above reach. It is reported, and no limit fails a check: a line that was reached has run,
which does not mean that a test would notice if it were wrong.

```sh
scripts/ci/coverage.sh docker             # the C code. On Linux with GCC: scripts/ci/coverage.sh
COVERAGE=1 scripts/ci/host-tests.sh app   # the update app; the same tests, also on a Mac
scripts/ci/coverage.sh summary            # the tables, as Markdown
```

- C: `zb_phy`, `zb_mac` and `spinel` as reached by `ctest`, **the replayed fuzzing inputs included**, and `sdr_radio` apart, by its own host test.
  The code is compiled for this without optimisation and without sanitizers, with warnings as errors
  like everywhere else. It takes GCC on Linux, because Apple's `gcov` has no JSON output.
- Update app: the `gateway_firmware` package with coverage.py, in the test process and in the Python processes that the tests start.
  Use Python 3.14 (`python3 --version`), as the pipeline does: which lines count depends on the version, so another one gives another number.
  After a change of version delete `build/ci-host-app/venv` and `build/ci-coverage/venv`, which keep the old one.
  Continuous integration deals the tests out over four parts. A part reaches less than all tests together, so it reports no number and
  only leaves its raw data; `coverage.sh app 4` combines the four and fails if one is missing. The same by hand, one after the other because
  they share a build folder:

  ```sh
  rm -rf build/ci-report/app-coverage-data  # parts measured from other source would give a wrong number
  for p in 1 2 3 4; do SHARD=$p/4 COVERAGE=1 scripts/ci/host-tests.sh app || break; done
  scripts/ci/coverage.sh app 4
  ```

- The tests' own code is not counted. Neither are `board`, `firmware/rcp`, the bring-up projects, the host tools and the scripts, for which
  there is no number at all.
- Numbers, and what else is left out: [M14](measurements/M14-coverage.md).

**Compile check of the pure C components for the chip** (needs ESP-IDF, not a board):
`. scripts/env.sh && idf.py -C tests/host/target_check build`.

Continuous integration runs all of these on every pull request, builds the app's container image and installs the app in a real Home Assistant
([section 15](#15-continuous-integration)). Run the first three
yourself before proposing a change, and the update app's tests if you touch it, `partitions.csv` or the version text.

## 10. Source layout

| Path | Content |
|---|---|
| `firmware/components/zb_phy` | chips, FCS, modulator, demodulator, energy. Pure C |
| `firmware/components/zb_mac` | address filter, ACK decision, source match, transmit queue, CSMA and retries. Pure C |
| `firmware/components/spinel` | HDLC, Spinel codec, property handling. Pure C |
| `firmware/components/sdr_radio` | real-time radio loop and waveform renderer on top of `esp_sdr` |
| `firmware/components/board` | UART0 transport, log ring |
| `firmware/rcp` | the product firmware: main loop, saved configuration, watchdog, partition table |
| `firmware/bringup`, `firmware/bringup_coex` | experiments, section 13 |
| `tests/host` | unit tests, `rcp_sim`, demodulator bench |
| `host/tools`, `host/z2m`, `host/ziggurat` | probe and bridge; Zigbee2MQTT; ZHA |
| `host/gateway_firmware`, `repository.yaml` | the Home Assistant app that updates the board, section 16 |
| `scripts` | environment, fetch, flash, capture and analysis helpers |
| `third_party/esp32s3-zigbee-sdr` | unmodified MIT reference sources |
| `docs/research`, `docs/measurements` | studies made before building, the latest on [ZHA without Ziggurat](research/11-zha-without-ziggurat.md) and [other ESP32 boards and chips](research/12-other-esp32-boards-and-chips.md); results |

"Pure C" means C11 without heap, floating point, stdio or ESP-IDF headers, with all state in structs owned by the caller. That is what lets the
same code run on the chip, in the unit tests and in the simulator. Contracts between components, threads and Spinel properties:
[INTERFACES.md](INTERFACES.md). How the firmware was actually built, and where it departs from that contract:
[RCP-FIRMWARE.md](RCP-FIRMWARE.md).

## 11. Rules for the radio loop

An ACK must start 192 us after a frame ends, so core 1 does nothing but run the radio.

**What may run where**

- **Core 1**: only the loop in `sdr_rt.c`, with interrupts masked while the radio runs. No blocking, no
  logging, no heap, no floating point. Notifying a task on core 0 is allowed.
- Everything on the time-critical path is in IRAM and its constants in internal RAM; initialisation, retuning and idle waiting may use flash. `linker.lf` in `sdr_radio`, `zb_mac` and
  `zb_phy` takes care of it. After a change, check in the link map or disassembly that nothing new is reached in
  flash; compiler-generated helper calls count.
- **Core 0**: UART, Spinel, main loop, and the renderer that prepares ACK and transmit waveforms.
- Data crosses between cores only through the lock-free structures listed in [INTERFACES.md section 3](INTERFACES.md#3-threads).
- `esp_sdr` may be called only from the radio task, which holds the driver's lock permanently.
- **Never write flash while the radio runs.** Call `sdr_radio_pause()` first and `sdr_radio_resume()` afterwards, from the main task.

**Cycle budget.** A block of 1,024 samples lasts 64 us, or 15,360 cycles at 240 MHz.

| | Cycles per block |
|---|---|
| Whole loop, listening, average | 12,050 |
| of which the demodulator | 11,470 |
| Whole loop, 50 synthetic frames per second, average | 12,350 |

About 3,000 cycles are left on average. Single blocks may run over: capture continues and later blocks catch up. A higher
average is not acceptable, and work added while a frame is arriving comes straight out of the ACK margin. That is why
energy is not measured inside frames.

**Memory budget.** The capture hardware owns 192 KiB from `0x3FCB0000`. Static data and IRAM code must end below that address;
the link fails otherwise. On 2026-12-26, 7,440 bytes were free. Check `_bss_end` when `zb_phy` or `sdr_radio` grows. PSRAM is off.

**After changing `sdr_rt.c`, `sdr_render.c` or `zb_demod.c`**

1. Run the tests in section 9.
2. On the board, sniff on a quiet channel and read the `RCP:` lines on stderr: `all` in the `cyc/1024` line near 12,050, `stall` and `gain` 0.
3. Run the ACK self-test, which **transmits**. Build commands are in [M4b, "Reproduce"](measurements/M4b-rcp-on-air.md#reproduce). In the `ack slack`
   line the first three bins (late ACKs) must stay 0. The Python scripts in
   `docs/measurements/logs/m4b/scripts` take the port from `ESPPORT` (set by `scripts/env.sh`).

**`UNVERIFIED-HW:`** marks an assumption in the source that no measurement on the board has confirmed.
Add it when you rely on such an assumption. Remove it only with a measurement, and name the document. List them:

```sh
git grep -n UNVERIFIED-HW -- firmware
```

## 12. Measurements

Results go in [`docs/measurements/`](measurements), one document per milestone or experiment. Each states:

- date, board, ESP-IDF version, and the exact commit, or a hash if the source was not committed;
- the setup and method, with the commands to reproduce it;
- numbers with their sample size, and which are measured, synthetic, calculated or inferred;
- what was **not** shown. Failed and contradictory runs stay in.

| Document | Subject |
|---|---|
| [M1](measurements/M1-bringup.md) | radio bring-up, CH343P fault, gain, DC offset |
| [M2](measurements/M2-wifi-coexistence.md) | Wi-Fi next to the radio: time-sliced only on independent channels |
| [phy-bench](measurements/phy-bench.md) | demodulator error rates, simulated |
| [M4a](measurements/M4a-demod-on-chip.md) | demodulator cost and reception on the chip |
| [M4b](measurements/M4b-rcp-on-air.md) | RCP firmware: timing, transmit, serial link, resets |
| [M6](measurements/M6-zha-first-pairing.md) | first devices joined through ZHA |
| [M7](measurements/M7-soak.md) | overnight run and open issues |
| [M8](measurements/M8-missed-acks.md) | why a plug repeats frames we acknowledged |
| [M9](measurements/M9-on-the-pi.md) | the board on the Home Assistant host, without the bridge |
| [M10](measurements/M10-firmware-update.md) | the firmware update tool: a spare board from a Mac, and one update on the Home Assistant host |
| [M11](measurements/M11-static-analysis.md) | static analysis: the first findings and what was decided about each |
| [M12](measurements/M12-fuzzing.md) | fuzzing of the parsers and the simulated board: coverage, findings |
| [M13](measurements/M13-compiler-warnings.md) | compiler warnings with every flag on: the count before any fix, the result, and the radio loop's timing on a board before and after the last fixes |
| [M14](measurements/M14-coverage.md) | which lines and branches of the C code and of the update app the tests reach |
| [M15](measurements/M15-esp32-bringup.md) | the original ESP32: capture engine, continuous receive, demodulator cost, and transmit tests in which nothing played was received |
| [M16](measurements/M16-esp32-rcp.md) | the RCP firmware on the original ESP32 against an ESP32-S3 as peer: frames, acknowledgements, timing, spectrum |
| [M17](measurements/M17-esp32-update.md) | the update app on the original ESP32, from a Mac |
| [M18](measurements/M18-release-0.2.0.md) | release 0.2.0 on an ESP32-S3-DevKit N16R8: installed with the update tool, frames in both directions |
| [M19](measurements/M19-new-board.md) | release 0.2.0 on an erased ESP32-S3-DevKit N16R8: first installation with the update app's command line, refusals, installations that were cut off |
| [M20](measurements/M20-first-signed-release.md) | the first signed release, the pre-release 0.3.0-rc.1: the signature checked by hand, altered copies refused, and the update on an ESP32-S3-DevKit N16R8 |

Before committing logs, remove network keys, hardware addresses, LAN addresses and other people's traffic.

## 13. Bring-up firmware

Separate ESP-IDF projects with a text console at 115200 baud. They are not gateways. Build and flash them like `firmware/rcp`; flash that again afterwards.

| Project | Use it to |
|---|---|
| `firmware/bringup` | test a new board: tuning, energy, raw I/Q dumps, receiver comparison, serial link test. Commands: [M1](measurements/M1-bringup.md#reproduce), [M4a](measurements/M4a-demod-on-chip.md#reproduce). `br` transmits |
| `firmware/bringup_coex` | repeat the Wi-Fi coexistence experiment ([M2](measurements/M2-wifi-coexistence.md)). Wi-Fi scans and SoftAP transmit |
| `firmware/bringup_esp32` | probe the original ESP32 (ESP32-DevKitC-V4): capture engine, continuous receive, demodulator cost. It does not use the S3 radio driver. Its `tx*` and `ncotx` commands, and `listen` with acknowledgements, transmit and refuse to run until `txallow` names a channel. Flash it with plain `idf.py -p PORT flash`; `scripts/flash.sh` is for the S3 board. Commands: [M15](measurements/M15-esp32-bringup.md#reproduce) |

`firmware/rcp_esp32` is not a bring-up project: it is the RCP firmware for the original ESP32, on the bench
([M16](measurements/M16-esp32-rcp.md)). Its radio driver and board code are in `firmware/components_esp32`; the
program and the other components are those of `firmware/rcp`. As committed it never transmits
(`CONFIG_SDR_RADIO_ESP32_TX_CHANNEL` is 0). Flash it with plain `idf.py -p PORT flash`.

```sh
(cd firmware/bringup && idf.py build)
scripts/flash.sh firmware/bringup
python scripts/serial_capture.py --reset --delay 1.5 -t 15 -s "tunes@.1" --until "ok tunes"
python scripts/uart_rxtest.py                # is your host affected by the CH343P fault?
```

[`serial_capture.py`](../scripts/serial_capture.py) is a time-limited monitor that works without a terminal. The analysis scripts
`decode_frames.py`, `iq_analyze.py` (needs numpy) and `ble_check.py` read its logs.

## 14. Known pitfalls

- **No answer, or damaged frames, on macOS**: use the bridge. In your own pyserial code do not assign `timeout` between reads: on macOS
  that disturbs the baud rate for a moment and destroys bytes. Use `select()`.
- **DTR and RTS drive reset and boot.** Never enable RTS/CTS flow control. DTR off with RTS on holds the board in reset.
- **Nothing may print on UART0** in `firmware/rcp`; it carries Spinel. Logs travel as Spinel debug messages. The boot ROM still
  prints a few hundred characters at 115200 baud after a reset, which hosts must discard.
- **One program per port.** Stop the bridge before flashing, and the Zigbee host before using the probe through the bridge.
  While Ziggurat holds the port on the Home Assistant machine, the board's counters cannot be read ([M9](measurements/M9-on-the-pi.md#open)).
- **zsh does not split variables**: `P="python ... $ESPPORT"; $P info` in some documents needs `${=P} info`.
- **`-DPROJECT_VER` sticks.** CMake keeps it in the build directory, so later plain builds there carry the same version. Use a separate
  directory for versioned builds (`idf.py -B`), or run `idf.py fullclean`.
- **`RSSI`, energy and transmit power are estimates.** Compare them only with each other.
- **`esp_timer: Task is already initialized`** appears as an error at every start and is harmless.
- **zoh does not notice a board restart.** The firmware restores its settings after a crash, but after flashing or a power cut restart Zigbee2MQTT.
- **Open issues** from the overnight run: a mains plug repeated about 2.6 % of its unicast frames although we had acknowledged them
  (nothing was lost). Under generated traffic most misses fell in a short slot that recurs every 104 ms, and varying the ACK's timing
  or lowering its power did not reduce them; that the overnight repeats had the same cause is not shown
  ([M8](measurements/M8-missed-acks.md)). The plug's rhythm survived its firmware update and shows in Ziggurat's `debug` log alone
  ([M9](measurements/M9-on-the-pi.md#rhythms-seen-from-the-host-log)). Also, at least one block took 30,377 cycles, about twice the budget, for an unknown reason ([M7](measurements/M7-soak.md#things-to-look-at)).

## 15. Continuous integration

GitHub Actions runs seven workflows ([`.github/workflows`](../.github/workflows)) on every pull request and every push to `main`.
An eighth one makes firmware releases ([below](#firmware-releases)). Two more run on a schedule and are no check of a pull request: one looks
every day for known vulnerabilities in what the project uses ([VULNERABILITIES.md](VULNERABILITIES.md)), one compares pinned versions
with upstream once a week ([below](#updates-of-what-the-project-pins)).
Each step is a script in [`scripts/ci`](../scripts/ci), so the same checks run on your machine, except "App install":

| Workflow | Checks | Locally |
|---|---|---|
| Lint | `sh -n` on shell scripts, Python compiled without running it and with warnings as errors, `node --check`, the check that no build file or source escapes the warning rule ([section 17](#17-compiler-warnings)), the guard below, and that no private key is in the tree and no workflow but `release.yml` names the [release key](#the-release-key), in capitals or not, and every secret is named as `secrets.NAME` | `scripts/ci/lint.sh` |
| Host tests | Section 9 on Linux with GCC: `ctest` with the address and undefined-behaviour sanitizers and again with the thread sanitizer; the `sdr_radio` host test as product, with `RETRY_GAP_US=3000` and in link-experiment modes 0, 1 and 3; the unit tests, the simulator and the `sdr_radio` host test (product and link-experiment mode 1) built and run with clang 18 and `-Weverything`; Zigbee2MQTT of `host/z2m` against a fake RCP; `pytest` on the host tools; `pytest` on the update app with Python 3.14, its hashed requirements and `rcp_sim` (tests that need an ESP-IDF build are skipped; they are dealt out over four parts that run side by side, each on its own runner, see `SHARD` in `tests/host/gateway_firmware/conftest.py`). The app's tests also measure their coverage, which one more job combines from the four parts, and a job of its own measures that of the C code | `scripts/ci/host-tests.sh`; the thread sanitizer, clang and the app are steps of their own: `scripts/ci/host-tests.sh tsan`, `... clang`, `... app`; coverage: section 9 |
| Firmware | In the `espressif/idf:v6.1.1` image: `firmware/rcp`, the link-experiment images 0, 1 and 3 through `scripts/build-xp.sh` with its limit of 3,000 bytes, both bring-up projects and `tests/host/target_check`; and our components once more with the build options that are off in all of those (`scripts/ci/firmware-options.sh`, compiled and not linked). Each build job puts image size and the bytes free below `0x3FCB0000` in its summary. For `rcp` also the [bill of materials](#bills-of-materials) | `. scripts/env.sh && scripts/ci/firmware-build.sh rcp` |
| App image | The update app's container image, built from its `Dockerfile` with the build arguments of the Home Assistant Supervisor, natively for aarch64 and amd64; then the program is started in it without network or board and checks one signature made on the spot, and the image's [bill of materials](#bills-of-materials) is made | `scripts/ci/app-image.sh` (needs Docker; your machine's architecture only) |
| App install | The update app in a real Home Assistant, on amd64: the Supervisor and Home Assistant Core are started on the runner, the commit is added as an app repository, the Supervisor builds and installs the app next to the official Mosquitto app, and its update entity, status sensor and enabled buttons have to appear in Core, go when the app is stopped and come back with it. What it does not test: [below](#the-app-in-a-real-home-assistant) | Not possible: it takes over the machine, so [`ha_install.py`](../scripts/ci/ha_install.py) refuses to run elsewhere, except for its `--self-test` |
| Analysis | Tools that read the code without running it: cppcheck, clang-tidy and GCC's `-fanalyzer` on the C code that compiles without ESP-IDF; ruff with its security rules on Python; shellcheck; actionlint and zizmor on the workflows. CodeQL for C and Python, as a second opinion. If the container image of `analyze.sh docker` or the script changes, all but CodeQL once more in that container | `scripts/ci/analyze.sh docker` (needs Docker), or on Linux `scripts/ci/analyze.sh`. `python`, `shell` and `actions` alone also run on a Mac without Docker |
| Fuzzing | The targets of section 9, each in a job of its own, with clang on Linux: 90 seconds each on a pull request that touches the fuzzed code and on `main`, an hour each every night; the update app's parsers for the same time | `scripts/ci/fuzz.sh run 90`, `scripts/ci/fuzz.sh python 90` |

- **A pull request runs only what it can affect.** The first job of a workflow compares the pull request with its base, and
  [`changed.py`](../scripts/ci/changed.py) decides from the paths which jobs start: a change to documentation alone starts none of the
  builds, tests and analysers; a change to the app's Python code starts only the app's tests, image and fuzzing and the analysers for
  Python. A path that no rule names starts everything, and so does every push to `main` and every manual run, so a rule that is too narrow
  shows up there. When a job starts to depend on a new file, add the file to `RULES` in that script; `scripts/ci/changed.py --self-test`
  runs with the lint.
- **Branch protection requires one check per workflow:** `Firmware: result`, `Host tests: result`, `App image: result`, and the lint job
  `Syntax and local details`. `Analysis: result`, `Fuzzing: result` and `App install: result` have had green runs on GitHub and are not required yet (2026-12-28);
  until they are, a failure there is shown but does not prevent a merge. A result job fails if a job of its workflow
  failed or was cancelled; a skipped job counts as passed. Jobs can therefore be renamed or added without touching the protection.
- **Every finding of an analyser fails its job, except CodeQL's**, which are listed under "Security", "Code scanning" on GitHub. By GitHub's
  documentation code scanning also adds a check of its own to a pull request, which fails on new alerts of severity error, high or critical;
  it is not a required check. Correct the finding or suppress it as narrowly as possible, with the reason: a comment on the line, or an
  entry in `.clang-tidy`, `tests/host/.clang-tidy`, `sdr_radio/host_test/.clang-tidy`, `ruff.toml`, `.shellcheckrc` or
  [`scripts/ci/analysis`](../scripts/ci/analysis). The first findings and decisions: [M11](measurements/M11-static-analysis.md). clang-tidy,
  ruff, zizmor, shellcheck and actionlint are pinned with hashes. Not pinned: cppcheck and GCC 14 come from Ubuntu 24.04, which changes
  their packages but hardly their versions. CodeQL's version is the one that belongs to the pinned action.
- **A crash found by fuzzing fails `Fuzzing: result`.** The input, also minimised, is in the artifacts of the run. The nightly run keeps what
  it has found in the cache and the next one goes on from there, so a pull request can meet a crash that is older than its change. GitHub
  stops nightly runs after 60 days without activity in the repository.
- **Coverage is reported, not required.** The tables are in the summaries of the jobs `Coverage of the C code` and `Coverage of the update app`,
  on a pull request that can change them and on every push to `main`. The second one combines the data of the four parts of the app's tests;
  a part alone shows no number. No percentage fails a job; a failing test does, and so does a measurement that cannot be made, for
  instance because the data of a part is missing.
- **The badges in the [README](../README.md) show the last run on `main`.** Those for workflows come from GitHub. `Analysis` includes the
  CodeQL jobs, but stays green when CodeQL finds something: it says that CodeQL ran, and its findings are under "Security". `Fuzzing`
  includes the nightly runs. The two for coverage are drawn by shields.io from small files on the branch
  [`badges`](https://github.com/ConorShore/esphazigbeegw/tree/badges), which has a history of its own and nothing else on it. After a push
  to `main`, when both coverage jobs of `Host tests` have passed, the job `Publish the coverage badges` turns their results into these
  files ([`coverage_report.py`](../scripts/ci/coverage_report.py)) and pushes them if they changed
  ([`publish-badges.sh`](../scripts/ci/publish-badges.sh)). Nobody edits them by hand. It is the only job of these workflows that may push
  to the repository; it never runs for a pull request, and `main` is protected against it. If one of the two coverage jobs fails or `main` has moved on in the meantime, the old numbers stay.
  If only the publishing fails, for instance because GitHub refuses the push, the badge `Host tests` turns red too although every test passed: the
  run shows which job it was.
  The badge shows lines, rounded down, so 100 % means every line: "portable C coverage" is `zb_phy`, `zb_mac` and `spinel` together, without
  `sdr_radio`, `board` and `firmware/rcp`; "app coverage" is the update app. Colours: from 90 % bright green, 80 % green, 70 % yellow-green, 60 % yellow, 50 % orange,
  below that red. shields.io and GitHub keep a picture for some minutes.
- **There is no board in it.** Nothing is flashed and nothing is measured. A green run means that the code builds and the logic
  tests pass on Linux; a radio change still needs the measurement that [CONTRIBUTING.md](../CONTRIBUTING.md) asks for.
- **These seven upload no firmware image.** They upload reports only: sizes, an excerpt of the link map, build, test and analysis logs,
  coverage data, fuzzing inputs.
  `UPLOAD_FIRMWARE_BINARIES` at the top of [`firmware.yml`](../.github/workflows/firmware.yml) is `'false'`: an image may be handed out
  only together with its source ([Licensing](LICENSING.md)), and a release does that.
- **Link-experiment mode 2 is not built**, here or anywhere else without `XP_ALLOW_HIGH_POWER=1` (`scripts/build-xp.sh`).
- **The guard against local details** ([`check_local_details.py`](../scripts/ci/check_local_details.py)) reads every tracked file and
  the commit messages of the change. It rejects a home directory with a user name in it, a private or link-local network address,
  a device path or hardware ID that carries a USB serial number, a scratch directory of one machine, and an e-mail address. Write
  a placeholder instead: `/Users/<name>` or `~`, `<gateway-ip>` or `192.168.x.y`, `/dev/cu.usbmodemXXXX`. A true exception goes into
  [`local-details.allow`](../scripts/ci/local-details.allow). It does not replace reading a log before you commit it
  ([section 12](#12-measurements)): it knows nothing about network keys, hardware addresses or other people's traffic.
- **Versions are pinned**, and a new one arrives as a pull request or in a weekly report:
  [Updates of what the project pins](#updates-of-what-the-project-pins).
- The compiler cache of the firmware jobs is saved by runs on `main`; a branch saves one only if it found none.
- **The runners are Linux only.** macOS remains the system the project is developed on (sections 1 to 5), and the scripts in
  `scripts/ci` run there unchanged, except the coverage of the C code, which takes Docker there; GitHub just does not run them on macOS for you.

### The app in a real Home Assistant

[`app-install.yml`](../.github/workflows/app-install.yml) runs [`ha_install.py`](../scripts/ci/ha_install.py) when the app (its Markdown files
apart), `repository.yaml` or the job itself changes. It took about three minutes before the button for a new board was added, and follows the steps that the app's [DOCS.md](../host/gateway_firmware/DOCS.md) gives a user.

| Real | Stood in | Not tested |
|---|---|---|
| Supervisor and Core, in pinned versions; the Supervisor's reading of `repository.yaml` and `config.yaml`, its build of the image, options, start and health check; its API as the app uses it; Mosquitto and the login from the Supervisor; the MQTT integration, discovery, and the entities as Core's API shows them | The repository is served by git on the runner, not by GitHub. The option `device` is a serial port of the runner that opens but has nothing behind it, because the app does not start without one. Home Assistant has its first user already, made with Core's own command instead of the welcome pages | Everything that needs a board or a Zigbee app: reading a version, stopping and starting the Zigbee app, flashing. Of the buttons only the one for a new board is pressed, see below. aarch64, Home Assistant OS, and an update of the app from an older version |

- It also fails if a warning or an error in Core's log names one of the app's MQTT topics or ids: Core drops a message that it does not
  like, and the unit tests cannot know which it likes. The three buttons that are disabled by default have to be in Core's entity registry.
- It chooses a new board in the options, restarts the app and presses the button that appears. The app then asks the real Supervisor whether the Zigbee app is installed, downloads the
  newest release from GitHub and checks its factory package. It has to end with "the board could not be switched to update mode", which comes only after that check. "GitHub could not be reached" counts as
  passed, too, and then the package was not checked: the job's log shows which of the two it was. Then the option goes back, and the button has to go with it.
- For the button the serial port has to be one that opens. Linux offers `/dev/ttyS1` and higher also where no hardware is behind them, and
  using such a port is an I/O error. GitHub has two kinds of runners: with 32 ports, where `ttyS1` worked in every run that was looked at, and with four,
  where only `ttyS0` did, the console of the machine (seen on 2026-12-30). So the script tries every port that the Supervisor offers, in a container without
  more rights than the app's. It takes the first that works, and `ttyS0` only if there is no other, after stopping the login program on it. The log shows
  the ports offered, what each one said and which was chosen. If they cannot be tried at all, the job fails and
  says so. If none works, the job fails and says that the runner is the reason: leaving out the button with a notice would be overlooked.
  "The connection to the board broke" stays a failure. The port opened and took its settings when it was tried,
  so look at the app first. That does not rule out the port: the app does more with it, and in another container.
  `scripts/ci/ha_install.py --self-test` tests the choice on any machine, and is part of the lint.
- "Started" is not enough: the container's health check must say healthy, because the Supervisor calls an app started whose check fails.
  An error or a traceback in the app's log, or a restart of the app, fails the job too. The app runs for a few seconds only, so
  what goes wrong later is not seen.
- Supervisor and Core stay at their pinned versions only because of four settings that the script makes before the first start
  (`start_supervisor`). Without them a Supervisor that is not the newest replaces itself, or refuses to install apps.
- The logs of all containers are in the artifact `app-install-logs`, without tokens and passwords.
- It needs more of other people's services than the other workflows: GitHub's and Docker's registries, the version server of Home Assistant,
  and the app repositories that every new Supervisor fetches. If one is down, the job is red without a fault here; start it again.

### Firmware releases

[`release.yml`](../.github/workflows/release.yml) publishes the product firmware as a GitHub release when a tag `fw-vX.Y.Z`, or
`fw-vX.Y.Z-rc.N` for a pre-release, is pushed. The tag must be annotated: the first line of its message becomes the summary that the
Home Assistant app shows (at most 160 characters), the rest becomes "what changed" in the release notes.

```sh
git tag -a fw-v0.3.0 -m "One line that says what this release is" -m "What changed, in as many lines as it needs."
git push origin fw-v0.3.0
```

Four jobs do it, one after the other:

| Job | Does | Secret |
|---|---|---|
| `build` | builds every released target, today `firmware/rcp` alone, with that version in the pinned ESP-IDF image, without a compiler cache, checks and assembles the files | none |
| `sign` | waits until the owner has approved it. Then it checks that the files belong to this tag and to a commit of `main`, and signs them with [`sign-release.sh`](../scripts/ci/sign-release.sh) | the [release key](#the-release-key), in one step |
| `verify` | checks the signature and all files with the app's own code and the keys that the app lists at this tag. Every signature must be valid and by a listed key, while one is enough for the app. So a secret that does not fit its listed key stops the release here, also when a second one is good | none |
| `publish` | compares the files once more, creates a draft release, attaches them and then publishes it. It runs no code from the repository | the token that may write releases |

The jobs `sign`, `verify` and `publish` ran for the first time in this form on 2026-12-30, for the pre-release 0.3.0-rc.1 ([M20](measurements/M20-first-signed-release.md)). A dry run does not reach them.
Nothing else publishes firmware, and a release that exists is never
overwritten. [`release_assets.py`](../scripts/ci/release_assets.py) is the one place that defines the files:

| File | Content |
|---|---|
| `esphazigbeegw-manifest.json` | what the app reads: version, sizes and hashes, chip and board, source commits |
| `esphazigbeegw-rcp-<v>.bin` | the application image, the only file the app writes to a gateway |
| `esphazigbeegw-factory-<v>.zip` | boot loader, partition table, OTA data, application, `flash_args` and instructions, for a cable, and for a new board through the app |
| `esphazigbeegw-source-<v>.tar.gz` | this repository at the commit, the radio driver at its pinned commit, the `sdkconfig`, build instructions |
| `esphazigbeegw-rcp-<v>.cdx.json`, `esphazigbeegw-update-app-aarch64.cdx.json`, `…-amd64.cdx.json` | the [bills of materials](#bills-of-materials) |
| `esphazigbeegw-<v>.elf.gz`, `sdkconfig`, `LICENSE`, `THIRD-PARTY-NOTICES.txt`, `SHA256SUMS` | for crash decoding, licence compliance and finding damage |
| `esphazigbeegw-release.json` | the statement: version, commit, and the SHA-256 of every other file. `SHA256SUMS` does not name it |
| `esphazigbeegw-release.sig` | the signature of the statement, one line for each key. Made by the job `sign`, not by `release_assets.py` |

**More than one board.** One tag and one version cover all targets. The table `TARGETS` in `release_assets.py` lists them. The names above
belong to the Waveshare ESP32-S3-LCD-1.28 and never change, because installed apps fetch `esphazigbeegw-manifest.json`.
Generic ESP32-S3 boards that meet the [minimum requirements](HOME-ASSISTANT.md#supported-boards-and-minimum-requirements) use the same
files. Every other target
adds files of its own, with the board in the name. For the ESP32-DevKitC-V4 (`firmware/rcp_esp32`):

| File | Content |
|---|---|
| `esphazigbeegw-manifest-esp32-devkitc-v4.json` | its manifest, with the same fields |
| `esphazigbeegw-rcp-esp32-devkitc-v4-<v>.bin`, `esphazigbeegw-factory-esp32-devkitc-v4-<v>.zip` | its application image and its files for a cable |
| `esphazigbeegw-esp32-devkitc-v4-<v>.elf.gz`, `esphazigbeegw-rcp-esp32-devkitc-v4-<v>.cdx.json`, `sdkconfig-esp32-devkitc-v4` | its ELF file, bill of materials and configuration |

The source archive then holds the `sdkconfig` and build instructions of each target; it, the licence files, the lists of the update app and
`SHA256SUMS`, the statement and the signature are shared. `Requires-cable-flash` and `Min-updater-version` in the tag message apply to every target.

The ESP32-DevKitC-V4 is **not in releases yet** (`released=False`): its transmit level is not cleared for release, and as committed its
firmware transmits on no channel ([M16](measurements/M16-esp32-rcp.md)). A dry run with `--all-targets`, as the workflow makes it, builds,
packages and checks it with the same rules. Before it is switched on, its build must be given a channel list other than the default.

It refuses to release if

- the update app lists no release key (`KEYS` in [`trust.py`](../host/gateway_firmware/gateway_firmware/trust.py)), or `release.yml` signs with a name that is not in that list. This is checked before the build;
- the version is not SemVer without build metadata, is longer than 16 characters, is not above 0.1.0, or does not match the tag;
- the version or the project name inside the image, the hash of the ELF file, the chip or the ESP-IDF version differ from the manifest;
- the application is larger than the board's slot, or the flash size is not the board's;
- the partition table differs from the one that boards of that type in the field have, unless the tag message has the line `Requires-cable-flash: yes`;
- `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE` or a `CONFIG_BOOTLOADER_SKIP_VALIDATE_*` option is set;
- a deliberate test fault is set: `CONFIG_RCP_TEST_FAULT_NONE=y` is required and no other `CONFIG_RCP_TEST_FAULT_*`;
- the radio driver is not the unmodified commit that `scripts/fetch-deps.sh` pins, or the checkout is not clean.

`Min-updater-version: X.Y.Z` in the tag message overrides the default of 0.1.0. The workflow also runs
`python -m gateway_firmware check` on the manifest and the image of each target, and `check-factory` on its factory package, the checks the app itself makes. They run with the Python that
ESP-IDF installs, whose pyserial is the only package they need: keep the app's other dependencies out of what they import. `check-signature` in the job `verify` needs `cryptography` as well,
which is there too.

**Try it first.** A manual run of the workflow, a pull request that touches the release pipeline or the app's Python package, or
`. scripts/env.sh && scripts/ci/release-build.sh --all-targets 0.3.0-dry.1` on your machine is a dry run: the same build, files and checks,
with the result in the job summary (locally in `build/release`), and nothing published. The workflow then signs a copy with a key that it makes for this and throws away, and
four altered copies have to be refused. That tests the script and the check, not the environment, the secret and the last three jobs. Without `--all-targets` a local dry run makes only the files a release would contain. Your machine makes the bill of materials of the
update app for its own architecture only, with `scripts/ci/app-image.sh`; a local dry run says which one it goes without.

### The release key

The update app installs only firmware that this project has signed. **State (2026-12-30): one release is signed with the key `fw-1`, the pre-release 0.3.0-rc.1.** The signature was
checked by the workflow, by hand and on a spare board, from a Mac ([M20](measurements/M20-first-signed-release.md)). Not tested: a signed release through Home Assistant, and a change of the key.

The app installs only release 0.2.0, which it knows by its hashes, and firmware with a valid signature by a listed key. The signature is not enough alone: a signed release that needs
a newer app or a cable is refused, too. What it *offers* depends on `include_prereleases`, too: with that
off, as by default, 0.2.0 stays the newest version on offer until a full signed release exists.

**What is signed.** `esphazigbeegw-release.json`, the statement, names version, commit and the SHA-256 of every other file, for all boards and with the bills of materials.
`esphazigbeegw-release.sig` has one to four lines, each with the name of a key and a plain Ed25519 signature (base64) over the exact octets of the statement. One valid signature by a listed
key is enough.

**What the app trusts** is in [`trust.py`](../host/gateway_firmware/gateway_firmware/trust.py): `KEYS`, the public keys with their names, and `RELEASES`, the SHA-256 of the
files of 0.2.0, the one release that needs no signature. [`signature.py`](../host/gateway_firmware/gateway_firmware/signature.py) checks

1. when a release is offered, before anything in its manifest is read. Without a valid signature it is shown, and there is no Install button and no older release in its place;
2. after the download, for a file from the cache, too;
3. in the child process that writes, on the octets that it writes, before the port is opened.

A signature for another version is refused, so an old release under a new tag is, too. If `cryptography` does not work, everything but 0.2.0 is refused.

**By hand**, with OpenSSL 3 or later, in a folder with all files of a release and the public key of its signature:

```sh
sed -n 's/^fw-1 //p' esphazigbeegw-release.sig | openssl base64 -d -A > signature.bin
openssl pkeyutl -verify -rawin -pubin -inkey fw-1.public.pem -sigfile signature.bin -in esphazigbeegw-release.json
jq -r '.files | to_entries[] | "\(.value)  \(.key)"' esphazigbeegw-release.json | shasum -a 256 -c
```

#### Making the key

Steps for the owner of the repository, once. **State (2026-12-30):**

| Step | State |
|---|---|
| 1, 3, 4, 6 | done |
| 2, 7 | not recorded here: the copy of the key and the removal of the working copy are the owner's |
| 5 | **open:** there is no ruleset for tags, and immutable releases are off |
| 8 | the pre-release 0.3.0-rc.1 is published and was installed on a spare board ([M20](measurements/M20-first-signed-release.md)). The full version is open |

1. **Make the key** on your own computer, in a folder outside the repository. `openssl version` must say OpenSSL 3 or later. macOS has LibreSSL in `/usr/bin`, which will not do.

   ```sh
   umask 077
   mkdir /path/outside/the/repository/release-key && cd /path/outside/the/repository/release-key
   openssl genpkey -algorithm ed25519 -out fw-1.private.pem
   openssl pkey -in fw-1.private.pem -pubout -out fw-1.public.pem
   ```

2. **Keep a copy** of `fw-1.private.pem` in a password manager or on an offline medium, and check that you can read it back. GitHub never shows a secret again.
3. **Make the environment.** On GitHub: Settings, Environments, New environment, with the name `release-signing`.
   - Required reviewers: on, yourself. Leave "Prevent self-review" off, or you cannot approve your own release.
   - "Allow administrators to bypass configured protection rules": off.
   - Deployment branches and tags: "Selected branches and tags", with one rule of the type tag: `fw-v*`. No rule for a branch.
4. **Store the secret** in the environment, not in the repository:

   ```sh
   gh secret set FIRMWARE_SIGNING_KEY --repo ConorShore/esphazigbeegw --env release-signing < fw-1.private.pem
   gh secret list --repo ConorShore/esphazigbeegw --env release-signing    # must show it
   gh secret list --repo ConorShore/esphazigbeegw                          # must not show it
   ```

5. **Protect the tags.** Settings, Rules, Rulesets, New tag ruleset: active, for `fw-v*`, restrict creations, updates and deletions, with a bypass for the repository admin only.
   Also switch on immutable releases in the settings of the repository.
6. **List the public key.** Put the middle line of `fw-1.public.pem`, 60 characters, into `KEYS` in `trust.py`: `"fw-1": "<that line>"`. Raise the version of the app, add to
   `CHANGELOG.md`, open a pull request and merge it when the checks are green. The public key is no secret. Do steps 3 and 4 first.
7. **Remove** the working copy of the private key from the computer, once you have read back the copy of step 2.
8. **Make the first signed release a pre-release:** an annotated tag such as `fw-v0.3.0-rc.1` on a commit of `main` that contains step 6. Add `Min-updater-version:` with the app version of
   step 6 to its message. Apps from before then ask for an update of the app first. The workflow waits at `sign`. Before you approve, check that the tag names the commit you meant, that it is on `main`, and that you know every change to `release.yml`
   and `sign-release.sh` in it. Install the pre-release on a spare board, then publish the full version.

Later releases need step 8 only: tag, look, approve.

#### Replacing the key

An app can only learn of a new key through an update of the app. So the app always comes first.

A signature is found by the name of its key. So a new key always gets a new name, here `fw-2`, and never the name of an old one. That name is in two places that must agree:
`KEYS` in `trust.py`, and `"fw-1=$KEY"` in the job `sign` of `release.yml`. If the workflow names a key that is not listed, the tag is refused before the build.

- **Planned.** Publish an app that lists `fw-1` and `fw-2`. Then sign with both: a second secret, and a second `NAME=KEYFILE` for `sign-release.sh` in `release.yml`. The lint allows the secret in one place only and has to be changed with it.
  Apps that know only one of the two accept such a release. `verify` checks both signatures. Later publish an app without `fw-1`, and stop signing with it in the same pull request.
- **Lost, with no copy left.** Make a new key as in [steps 1 and 2](#making-the-key), with the name `fw-2`. Store it in place of the old one:
  `gh secret set FIRMWARE_SIGNING_KEY --repo ConorShore/esphazigbeegw --env release-signing < fw-2.private.pem`. In one pull request add `fw-2` to `KEYS`, change `fw-1=$KEY` to `fw-2=$KEY`
  in `release.yml`, and raise the version of the app. Then publish firmware. An app from before refuses that firmware until it is updated. The gateways go on working.
- **Stolen.** At once: delete the secret, and every release that is not yours. Then publish an app without that key. If the newest good release was signed with it, add it to
  `RELEASES`, the one case in which a signed release belongs there. Take the sums from files that you know to be good, not from the release page. An entry needs, by their names in the release, `SHA256SUMS` and for each released board its
  manifest, its application image and its factory package (today the four files that 0.2.0 has there). The app refuses a file that is missing in the entry. A test pins that table and has to be changed with it.
  Then make a new key with a new name, store it, and change `KEYS` and `release.yml` as for a lost key. Publish a security advisory. **The limit:** an app that is never updated goes on trusting the stolen key.

### Bills of materials

[`scripts/ci/sbom/sbom.py`](../scripts/ci/sbom/sbom.py) writes what a build is made of, as CycloneDX 1.6 JSON. The firmware job makes the
list of `rcp`, the app image job one for each architecture; both upload them (`sbom-firmware`, `sbom-update-app-<arch>`), and a release
attaches them, for the first time 0.2.0-rc.2 and 0.2.0. Locally they come with the same two scripts:

```sh
. scripts/env.sh && scripts/ci/firmware-build.sh rcp     # build/ci-report/firmware/rcp/esphazigbeegw-rcp.cdx.json
scripts/ci/app-image.sh                                  # build/ci-report/app/esphazigbeegw-update-app-<arch>.cdx.json
```

| List | Made by | Completed by our script |
|---|---|---|
| firmware | Espressif's [`esp-idf-sbom`](https://github.com/espressif/esp-idf-sbom), which writes CycloneDX since 1.5.0 | see below |
| update app | [syft](https://github.com/anchore/syft), which finds the Alpine, Python and Go packages | Python's and the base image's origin, and what lies in the base image without a package: s6-overlay, bashio, jemalloc, and a `libz` left over from an older zlib |

What `esp-idf-sbom` 1.5.0 writes for `firmware/rcp` (2026-12-27): the linked components of ESP-IDF with its commit, FreeRTOS, Mbed TLS and
TLSF with their own versions, the toolchain, and the PHY libraries as the submodule `esp_phy-lib` with its commit. It misses, and the script
adds: version, origin and licence of `esp_sdr` and `sdr_os`, of which it knows the names only; `libgcc` and `libstdc++`; an identifier for
picolibc; the boot loader, which is a second link with a list of its own; and the closed libraries as files with a hash. It also
records which published vulnerabilities do not apply to ESP-IDF's versions of these projects, with Espressif's reason.

**A part that the list does not name stops the job.** The comparison does not use the tools that made the list:

- firmware: every archive the linker took something from, in both linker maps; every source and header file the compiler read, from
  ninja's record; the hash of every library that came ready-made. A file from a place that no rule knows is an error, so a new
  driver or a new folder under `third_party/` has to be named in `sbom.py` before the firmware builds again. So is a part without version or origin.
- update app: Alpine's and Python's own package databases, every pin of `requirements.txt`, and every program, library and executable script that
  belongs to no package. A new build of the base image comes as a pull request of its own, and this check reads it there.

In each run the list is then robbed of every part in turn, and the comparison has to notice each time. The finished list is checked against the
CycloneDX schema, and for local details like everything else that is published. What it still cannot know is in
[Licensing](LICENSING.md#bills-of-materials).

The tools are pinned with hashes in [`scripts/ci/sbom`](../scripts/ci/sbom): `requirements.txt` (`esp-idf-sbom` and the schema check) and
`downloads.txt` (syft, and grype for the [search for vulnerabilities](VULNERABILITIES.md)).

### Updates of what the project pins

Dependabot opens pull requests on GitHub, weekly, for releases that are at least seven days old where the registry states a date
([`dependabot.yml`](../.github/dependabot.yml)). What it cannot see, [`pins.py`](../scripts/ci/pins.py) compares with upstream every Monday
([`pins.yml`](../.github/workflows/pins.yml)): the table is in the job summary, and the run fails if something is behind. It changes nothing.

| Pin | Where | Raised by | What tests a raise |
|---|---|---|---|
| GitHub actions, by commit | `.github/workflows/*.yml` | Dependabot, all in one pull request | Every workflow that changed, `release.yml` as a dry run |
| ESP-IDF, tag and digest | `scripts/ci/images/esp-idf/Dockerfile` | Dependabot | All firmware builds and the release dry run. **Needs a board**, see below |
| Base image of the update app, digest | `host/gateway_firmware/Dockerfile` | Dependabot, new builds of the same versions only | The app's tests, image and fuzzing |
| Python and Alpine version of that image | the same line | By hand; `pins.py` reports | The same |
| Home Assistant Supervisor and Core that the app is installed in, tag and digest | `scripts/ci/images/home-assistant/Dockerfile` | Dependabot, both in one pull request, releases only (see below) | App install |
| Python packages of the update app, with hashes | `host/gateway_firmware/requirements.in`, `.txt` | Dependabot | The app's tests, image and fuzzing |
| Analysers from PyPI, with hashes | `scripts/ci/analysis/requirements.in`, `.txt` | Dependabot | All analysers |
| pyserial and pytest of the host tools | `host/tools/requirements.txt` | Dependabot | Host tests, the app's tests |
| Zigbee2MQTT, zigbee-on-host and what they need | `host/z2m/package.json`, `package-lock.json` | Dependabot, all in one pull request | Host tests: the simulator against zigbee-on-host, Zigbee2MQTT against a fake RCP. Joining a device is not tested |
| System of the analysers' container, digest. `coverage.sh docker` uses it too | `scripts/ci/images/analysis/Dockerfile` | Dependabot, new builds of the same Ubuntu only | All analysers in that container. No job runs `coverage.sh docker` |
| Ubuntu release | that file, and `runs-on` in the workflows | By hand; `pins.py` reports | Everything |
| shellcheck, actionlint, with hashes | `scripts/ci/analysis/downloads.txt` | By hand with `pins.py --raise-downloads`; `pins.py` reports | All analysers |
| coverage.py, with hashes | `scripts/ci/coverage/requirements.in`, `.txt` | Dependabot | The app's tests, which run under it, and the job that combines their four parts |
| `esp-idf-sbom` and the schema check, with hashes | `scripts/ci/sbom/requirements.in`, `.txt` | Dependabot | The bills of materials, in the firmware and app image jobs |
| syft and grype, with hashes | `scripts/ci/sbom/downloads.txt` | By hand with `pins.py --raise-downloads`; `pins.py` reports | The same, and the search for vulnerabilities |
| Radio driver, by commit | `scripts/fetch-deps.sh` | By hand; `pins.py` reports commits that touch the parts used here | Everything. **Needs a board** |
| Reference sources of the PHY, by commit | `third_party/esp32s3-zigbee-sdr` | By hand; `pins.py` reports | Everything. **Needs a board** |
| Python 3.12 and Node 24 of the jobs | `host-tests.yml`, `lint.yml`, `host/z2m/package.json` | By hand; `pins.py` reports | The host tests |

Not pinned, so a change comes without a commit here: what the runners have installed (among it clang 18); what `apt` installs (Ninja, cppcheck, GCC 14, clang with its libFuzzer: the
version hardly changes within an Ubuntu release; `libclang-rt-18-dev` in `fuzz.yml` carries the LLVM version of the release in its name); the packages that pytest needs; pip itself; the Alpine packages that the update app's
`Dockerfile` raises, which have a lowest version only (see below). CodeQL's version belongs to the pinned action.
In "App install" the Supervisor itself fetches the newest Mosquitto app, its own helper containers and the `docker` image it builds with; the
logs name their versions.

- **One place for each image.** Dependabot reads neither the `container:` line of a workflow nor a script. The images are therefore in a
  `Dockerfile` that nothing is built from, and `firmware.yml`, `release.yml`, `vulnerabilities.yml`, `release_assets.py`, `analyze.sh`, `coverage.sh` and `ha_install.py` read its `FROM` line.
- **The lint checks the pins** (`pins.py --consistent`, offline). It fails if a workflow names an image itself, if a `Dockerfile`,
  requirements file or `package.json` has no entry in `dependabot.yml`, if two places that must agree do not, or if the pinned Home Assistant
  is not a release.
- **A new ESP-IDF fails the lint on purpose**, because Dependabot's pull request is not complete: after the board check, raise the version in
  `scripts/env.sh` and sections 1 and 2 as well.
- **Only releases of Home Assistant** (`2026.12.4`), no nightly builds (`2027.1.0.dev...`) and no betas (`2027.1.0b3`). Dependabot does propose
  those for Core when it is not told otherwise, because the image's tag `latest` names an old version. It has no rule for "no pre-releases", so
  `dependabot.yml` ignores what comes before each monthly release, one line a month. The lint fails if one is pinned all the same, and if
  the list does not reach three months beyond the pinned Core: then add lines, in Dependabot's pull request or before it. Do not merge a pull
  request for a nightly build or a beta, even if "App install" is green. No date is known for these images, so a release is proposed without
  the wait of seven days.
- **A red pull request for a new Home Assistant is a warning for users of the app**: they get that version too. Look at the logs before you
  change the script. The app's lowest version of Core, `homeassistant` in its `config.yaml`, is a different thing and stays.
- **A new Python for the update app** is raised in its `Dockerfile`, in `host-tests.yml` (two jobs), `fuzz.yml` and in `dependabot.yml`, and `requirements.txt` is
  made again ([section 16](#rules-for-the-app)).
- **The Alpine packages in the update app's `Dockerfile`** (`apk add`, eight of them since app 0.1.3) are corrections that its base image does not
  have yet. Each has a lowest version, because Alpine keeps no older build to pin. The list is changed by hand, and nothing reports
  that a line should be raised or can go: Dependabot and `pins.py` do not read them, and the daily search for vulnerabilities stays green
  when Alpine corrects one of these packages again ([why](VULNERABILITIES.md#what-to-do-with-a-finding)). So look at them with every new
  build of the base image: `docker run --rm --entrypoint apk IMAGE list -I` prints the versions in it, and a line whose version it has
  reached can go. A raised line reaches users only with a new version of the app.
- **What may be merged on green checks alone:** actions, analysers, coverage.py, the tools of the bills of materials, host tools,
  the analysers' container, the Home Assistant of "App install", `host/z2m`, and new builds of the app's base image. Read the release notes of an action that `release.yml` uses. The app's Python packages too, except
  `esptool` and `pyserial`, which write the flash of a real board: run `rehearse` and `update` on a spare one first, also for a new Python.
  Users get none of the app's changes until its version is raised.
- **What needs a board:** ESP-IDF, the radio driver and the PHY sources. The radio path depends on timing and on private functions of the
  PHY library, and a build proves neither. Measure as [section 12](#12-measurements) says, and compare with the numbers before the change.
- **A pin that stays behind on purpose** is in [`pins-held.txt`](../scripts/ci/pins-held.txt) with the newest version that was looked at and
  the reason. The weekly run is green for it until upstream has something newer than that.
- For a Dependabot version you do not want, close its pull request with the comment `@dependabot ignore this minor version` (or `major`),
  or add it under `ignore` in `dependabot.yml`, where the reason can be written down. `@dependabot rebase` renews a stale pull request.
- GitHub switches off scheduled workflows in a public repository after 60 days without a commit. Start "Pins" by hand on the
  Actions page to see the table at any time; `scripts/ci/pins.py` prints it on your machine.

## 16. Firmware updates

`host/gateway_firmware` is a Home Assistant app and, with the same Python package, a command line tool. What a user sees is described in
its [DOCS.md](../host/gateway_firmware/DOCS.md). `board.py` is the only module that writes the flash of a gateway. It accepts only the two application slots and the two
`otadata` sectors. The one exception puts back the boot loader and partition table read in the same session, should they have changed. A [new board](#a-new-board) is
written by `newboard.py`, which no update can reach.

**State (2026-12-30):** the command line tool and the app's service have updated a spare board from macOS, the service also from a test
Home Assistant with a simulated Supervisor. Installed on a Home Assistant host, the app has made one update, to the pre-release
0.2.0-rc.1 ([M10](measurements/M10-firmware-update.md)). The command line tool installed the first full release, 0.2.0, on a spare board
([M18](measurements/M18-release-0.2.0.md)), and on 2026-12-30 the first signed one, the pre-release 0.3.0-rc.1 ([M20](measurements/M20-first-signed-release.md)); through Home Assistant
neither has been done. Continuous integration installs the app in a real Home Assistant
without a board ([section 15](#the-app-in-a-real-home-assistant)). No cable-pull or power-loss test was made, and one rare fault of a running firmware cannot be repaired
by the app (M10, "Still open"). The command line tool has also made the first
installation on a real, erased board, from a Mac ([M19](measurements/M19-new-board.md)). **From Home Assistant, and on Linux, the installation on a new board has run only against a
simulated one.**

### Command line

For trying a build on a spare board. Run it from `host/gateway_firmware`, with the board attached and nothing else using the port:

```sh
cd host/gateway_firmware
P=/dev/cu.usbmodemXXXX
RCP=../../firmware/rcp/build/rcp.bin
../../.venv/bin/python -m gateway_firmware info --port $P
../../.venv/bin/python -m gateway_firmware rehearse --port $P --file $RCP --unsigned    # a build of your own has no signature
```

| Command | Does | Writes flash |
|---|---|---|
| `info --port P` | version of the running firmware | no |
| `probe --port P` | enters the loader and checks chip, flash layout and slots | no |
| `rehearse --port P --file $RCP --unsigned` | everything except the change to the new firmware | unused slot |
| `update --port P --file $RCP --unsigned` | writes, switches, checks, and goes back if the check fails | unused slot, `otadata` |
| `return --port P` | back to the previous firmware, if it is still in the other slot | `otadata` |
| `examine --port P --board B` | enters the loader and says what is on the flash of a new board | no |
| `new --port P --board B --release-dir DIR` | installs a release on a [new board](#a-new-board). If the flash is not empty: only with `--erase LAST4` | **all of it** |
| `check --manifest M --file F` | checks a release file, but not its signature. Needs no board | no |
| `check-factory --release-dir DIR --board B` | checks the factory package of a release, but not its signature. Needs no board | no |
| `check-signature --release-dir DIR` | checks every signature and every file of a release, which must all be in the folder. One bad signature or one by a key that is not listed is enough to refuse. Needs no board. `--tag T` compares the version, too; `--trust-key NAME=FILE` takes another public key than the listed ones | no |
| `service --fake-supervisor URL --port P` | the app itself, for development only | on request |

**Where the firmware is from.** For a file of a release give `update` and `rehearse` its manifest with `--manifest`. The statement and the signature have to be in the same folder as the
manifest; release 0.2.0 needs neither. `new` looks for them in `--release-dir`. `--unsigned` leaves this check out, and only this one. It exists for builds of your own, on the command line only: the
app in Home Assistant has no such option. `service --unsigned` works only with `--fake-supervisor` and `--release-dir`.

`rehearse` and `update` may also write `otadata` once to make the present choice of slot explicit. Without `--manifest` the version comes from the
image; all checks of the image still apply. `--stop-at STAGE` ends the process at a stage, for interruption tests.

Every command with `--port` opens the port for itself alone, so stop the Zigbee host first. All of them can restart the board except `info`, which only asks for the
version and the hardware address, unless an earlier job has to be finished.

The tool keeps a journal, as the app does. It is in `$XDG_STATE_HOME/esphazigbeegw` or `~/.local/state/esphazigbeegw`, unless you give `--data DIR`. The directory contains
the full hardware address of the board and a copy of its boot area: do not publish it. If a job was ended early, by `--stop-at` or a crash, the next command
with `--port` first finishes or undoes it and then does what you asked for.

### A new board

The job "Install on a new board" writes a whole flash: boot loader, partition table and application, from the factory package of a release. Four modules do only this:

| Module | Does |
|---|---|
| `factory.py` | checks the package: against `SHA256SUMS`, the manifest and the board's profile. The addresses in `flash_args` are compared, never followed |
| `newboard.py` | says what is on the flash, and writes it. It accepts whole pieces of 1 MiB to blank, and octets of the checked package at their own address, both only with a permit for this chip |
| `newproc.py` | the child process around it, apart from that of the updates |
| `newjob.py` | the job: when it refuses, the confirmation, the journal, the texts |

1. Who may be using the port? Then download and check. Nothing has been touched yet.
2. Ask for the firmware's version, with resets, as before an update. Whoever answers is left alone.
3. Enter the loader, compare chip, flash size and protection with the chosen board, and let the chip compute the MD5 of every MiB. If all of them are 0xFF the flash is empty.
   If not, the job ends here with a description and waits up to 10 minutes for the confirmation: a random token, bound to the chip and to the contents.
4. Write the journal, then blank whatever is not empty, the first MiB first, by writing 0xFF. Write application and partition table and compare the whole flash.
5. Write the boot loader, its first sector last. Until then nothing on the board can start, and a second run begins again from step 1.
6. Restart, and test the firmware like a new one after an update. The OTA data stays empty; the boot loader fills it in at its first start.

After a crash the app only restarts and tests the board. It never goes on writing by itself.

For a bench test download the manifest, `SHA256SUMS`, the factory package and, for a release after 0.2.0, the statement and the signature into a folder of their own:

```sh
B=waveshare-esp32-s3-lcd-1.28
R=~/Downloads/fw-0.2.0
../../.venv/bin/python -m gateway_firmware check-factory --release-dir $R --board $B
../../.venv/bin/python -m gateway_firmware examine --port $P --board $B
../../.venv/bin/python -m gateway_firmware new --port $P --board $B --release-dir $R
```

On an empty board the last one took 82.6 s ([M19](measurements/M19-new-board.md)). If there is something on the flash it changes nothing, says what it is, and names the `--erase` option to add. With that option
it asks and examines the board a second time before it erases, about 49 s more. `--stop-at STAGE` works here, too.

A board can be chosen once releases contain it: set `released` in `profile.py`, add it to the option `new_board` in `config.yaml`, and to `released` in `release_assets.py`. Tests compare
the three.

### Rules for the app

- Never add another file named `config.yaml`, `config.yml` or `config.json` to this repository. Home Assistant takes each one for an app.
- The version in `config.yaml` equals `__version__` in `gateway_firmware/__init__.py` (a test compares them). Raise both and add to `CHANGELOG.md`, or Home Assistant
  offers no update of the app.
- `requirements.txt` is made from `requirements.in` with hashes for all platforms. After a change, use Python 3.14 as in the `Dockerfile`:
  `pip-compile --generate-hashes --strip-extras --output-file=requirements.txt requirements.in`.
- Never log a whole hardware address, serial number or device path. `redact()` shortens them.

### Before and after a release

How a release is made, and what it contains: [Firmware releases](#firmware-releases) in section 15. App versions never use the `fw-v` prefix.

1. Run the tests of section 9 and, after a change to the radio, the checks of section 11.
2. If the release is signed with a key that the published app does not list yet, or needs anything else from a newer app: publish the app first, the firmware later, and name the
   app's version with `Min-updater-version:` in the tag message. This was so for the first signed release, 0.3.0-rc.1 ([the release key](#the-release-key)).
3. Publish a pre-release first and install it on a spare board. The app offers it only with `include_prereleases` on. Publish the final
   version once it has worked there.
4. Afterwards, set the default `PROJECT_VER` in `firmware/rcp/CMakeLists.txt` and `firmware/rcp_esp32/CMakeLists.txt` to the next `-dev` version, and
   the version of a dry run in `release.yml` and in section 15.

Whoever controls the GitHub account can approve a signature, and can change the app itself. So the signature does not replace a well-protected account. Use two-factor login and
immutable releases.

## 17. Compiler warnings

**The rule.** All code of our own is compiled with every warning its compiler has that can apply to it, and compiles without one. A
warning is an error. This is rule 10 of the "Power of Ten" rules ([roadmap, goal 8](ROADMAP.md#8-all-compiler-warnings-on-none-left)).
It holds for the firmware (Xtensa GCC of ESP-IDF), for `tests/host` and the `sdr_radio` host test (GCC and clang), and for Python:
every `pytest` run and the lint treat a Python warning as an error.

**Where it is defined.** [`firmware/warnings`](../firmware/warnings/README.md) and nowhere else: the flag lists per compiler, the
warnings that are deliberately not taken with the reason for each, and every exception. No `CMakeLists.txt` of ours names a warning flag, and the
one script that compiles C, the `sdr_radio` host test's, reads the same lists.

**What you have to do**

- A new target of ours (an `idf_component_register`, `add_executable` or `add_library`) calls `zb_warnings(<target>)`. The lint fails
  if one does not ([`check.py`](../firmware/warnings/check.py)).
- Before a pull request, build what you touched. Section 9 and `scripts/ci/firmware-build.sh <target>` do it with warnings as errors;
  `scripts/ci/host-tests.sh clang` is the build with clang's `-Weverything`, `scripts/ci/coverage.sh` builds with the same lists
  and without optimisation, and `scripts/ci/firmware-options.sh` compiles the code behind build options that are off everywhere else.
- Fix a warning by saying what the code means: the cast that was implied, the type that was meant, the prototype that was missing. A cast
  that hides a truncation or a wrong sign is not a fix. If the warning points at a defect, fix the defect and add a test.
- In `sdr_radio` and on the receive and transmit path ([section 11](#11-rules-for-the-radio-loop)), compare the object file before
  and after (`xtensa-esp32s3-elf-objdump -dr` of both builds, made in the same directory). A fix that changes generated code there needs
  a measurement on a board like any other change to that code; without one it waits, switched off at the place and listed. The last
  three such places were done that way ([M13, "On a board"](measurements/M13-compiler-warnings.md#on-a-board-2026-12-28)), and the
  measurement chose between two forms of one fix.

**A legitimate exception.** Sometimes the warning is wrong for one place, or the code is right as it is and cannot say so.

1. Switch the warning off at that place only: `#pragma GCC diagnostic push`, `ignored "-W..."` and `pop` around the smallest piece of
   code, with a comment that says why.
2. Add a row to the table "Places in the source" in the [README](../firmware/warnings/README.md#exceptions). The lint fails for a pragma
   in a file that the table does not name.
3. Say so in the pull request. An exception is reviewed like code.

A warning that is wrong for the whole project goes into the README's table "Left out on purpose", with its count and its reason, and out
of the lists. A `-Wno-` in a `CMakeLists.txt` is neither: the lint rejects it.

**Code that is not ours** (ESP-IDF, the radio driver, `third_party/`) is compiled as before. Its headers are system headers for our
targets, so nothing is reported from inside them; what our code does with them is still checked.

**A new compiler.** A new version brings new warnings, also inside `-Wall`. [`zb_warnings.cmake`](../firmware/warnings/zb_warnings.cmake)
lists the compilers the code has been made clean with (`ZB_CHECKED_COMPILERS`: GCC 13 and 15, clang 18, Apple clang 21).

- With one of them, warnings are errors. That is every pipeline job and every release: the release is built in the same pinned ESP-IDF
  image as the firmware job of the pull request before it, so it cannot meet a warning the pipeline has not met.
- With another one, a plain build shows the warnings, does not fail, and says once that this compiler has not been checked. The
  scripts in `scripts/ci` set `ZB_WERROR=on` and stop instead, with a message that names the compiler: a runner image that brings a new
  GCC fails with that sentence and not with a list of warnings nobody can place.
- To adopt it: `ZB_WERROR=off`, fix what it reports, look at what is new in it (`ZB_WARNINGS_EXTRA="-W..."` tries a flag), extend the
  lists, add the version to `ZB_CHECKED_COMPILERS`. One pull request, with nothing else in it.

Updating the macOS command line tools changes Apple clang; the first build afterwards tells you if it is a version the list does not have.
