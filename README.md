# esphazigbeegw

[![Host tests](https://github.com/ConorShore/esphazigbeegw/actions/workflows/host-tests.yml/badge.svg?branch=main)](https://github.com/ConorShore/esphazigbeegw/actions/workflows/host-tests.yml)
[![Firmware](https://github.com/ConorShore/esphazigbeegw/actions/workflows/firmware.yml/badge.svg?branch=main)](https://github.com/ConorShore/esphazigbeegw/actions/workflows/firmware.yml)
[![Lint](https://github.com/ConorShore/esphazigbeegw/actions/workflows/lint.yml/badge.svg?branch=main)](https://github.com/ConorShore/esphazigbeegw/actions/workflows/lint.yml)

A USB Zigbee gateway for Home Assistant on a plain ESP32-S3. The ESP32-S3 has no 802.15.4 radio, so
it cannot normally speak Zigbee. This firmware drives its Wi-Fi radio as a software-defined radio (SDR)
instead, and generates and decodes Zigbee's 2.4 GHz O-QPSK waveform in software. The board acts as an
OpenThread-style radio co-processor (RCP): it speaks Spinel over USB serial, and the Zigbee stack runs
on the host, either in ZHA through the [Ziggurat](https://github.com/zigpy/ziggurat) server or in
Zigbee2MQTT with its `zoh` (zigbee-on-host) adapter.

**This is a proof of concept.** It relies on undocumented hardware features, and its transmitter is
uncalibrated and has had no RF compliance testing. Read [Safety and legal](#safety-and-legal) before
you power it up. If you need a dependable Zigbee network, use a chip with a real 802.15.4 radio.

## Status

All results come from one board. The paired devices were about half a metre away, except in the run on the Home Assistant
machine, where the distance was not recorded.

| Area | State |
|---|---|
| ZHA with Ziggurat | Works. Two devices paired: a SONOFF SNZB-02D temperature/humidity sensor (battery) and a SONOFF S60ZBTPG smart plug (mains, router) |
| Zigbee2MQTT with `zoh` | Starts and forms a network on the board. No device has been paired this way |
| Soak test | 8 h 17 min with ZHA; no failed frames, details below |
| Longer runs, more devices, range | Not tested |
| Firmware update from Home Assistant | Written and tested without hardware. Not yet tried on a board; see [Updating](#updating) |
| Board plugged directly into the Home Assistant machine | Works with ZHA and Ziggurat on a Raspberry Pi 5. [Observed for about 12 minutes](docs/measurements/M9-on-the-pi.md), including a firmware update of the plug. Not tested with Zigbee2MQTT. In all earlier runs the board was attached to a Mac, which passed the serial link on over TCP |

Main numbers from the [overnight soak](docs/measurements/M7-soak.md):

- 0 warnings and 0 errors in the Ziggurat log, and none of the 7 entities checked became
  unavailable in Home Assistant.
- 0 late acknowledgements out of 3,859 sent since the board booted. The smallest margin before the
  192 us deadline was 92 us, as measured by the firmware rather than on air.
- 31 of the frames received since the first pairing session (0.31 %) had a bad checksum. No samples were lost.
- 54 transmit retries in 3,933 frames (1.4 %) over the same period. Four frames failed for lack of an acknowledgement,
  all while the plug was joining, before the soak window.

The sensor had moved to the plug as its parent before the soak began. The soak therefore covers the link
between the board and the plug, not a direct link to a sleepy battery device. The
[first pairing](docs/measurements/M6-zha-first-pairing.md), which was direct, lasted minutes.

### Known limits

- **USB only, and a host is required.** The board is only a radio; it does nothing without a Zigbee
  stack running elsewhere.
- **No Wi-Fi alongside Zigbee.** There is one radio. In [tests](docs/measurements/M2-wifi-coexistence.md),
  using Wi-Fi on an independent channel left Zigbee deaf for 8 to 21 ms per Wi-Fi beacon and 35 to 116 ms
  per scan slot. The RCP firmware does not use Wi-Fi networking.
- **Transmit power and RSSI are uncalibrated.** The dBm values shown to the host are estimates, and the
  clear-channel threshold depends on them.
- **Some acknowledgements seem to be missed.** In the soak the plug repeated about 2.6 % of its unicast
  frames although the board had acknowledged them. No data was lost. In
  [later tests](docs/measurements/M8-missed-acks.md) with generated traffic, most misses fell in a short slot
  that recurs every 104 ms, and changing the acknowledgement's timing or lowering its power did not help.
  The plug is the source: when it was power-cycled during a run the rhythm changed while the board ran on.
  What the plug does then is not known; it still does it
  [after a firmware update](docs/measurements/M9-on-the-pi.md#rhythms-seen-from-the-host-log). One change did help: waiting 1.5 ms before a retry cut failed second
  attempts from 15 % to 3 %, and is now the default.
- **macOS serial corruption.** On the development Mac, host-to-board writes of 512 bytes or more
  can arrive damaged, while writes up to 320 bytes were clean. Flashing and normal use there go through tools
  that pace the writes. On Linux (Home Assistant OS) the board ran without them and showed [no symptom](docs/measurements/M9-on-the-pi.md#serial-link),
  but no dedicated corruption test was run there. See the [notes](docs/research/08-ch343-macos-corruption.md).
- **Not implemented:** the LCD, and firmware updates over the Spinel link. Updates go through a Home Assistant app that uses
  the chip's own serial boot loader instead; see [Updating](#updating).

## How it works

```
 Home Assistant
   |
 Zigbee stack on the host:  ZHA + Ziggurat,  or  Zigbee2MQTT + zoh
   |
   |  Spinel over HDLC, USB serial at 921600 baud (or TCP, through a bridge)
   |
 +-|---------------------------- ESP32-S3 -----------------------------------+
 | |                                                                         |
 | core 0: UART, Spinel, waveform rendering                                  |
 |    |  ^                                                                   |
 |    v  |  lock-free queues                                                 |
 | core 1: real-time radio loop, interrupts masked                           |
 |    receive:   radio -> 16 MS/s I/Q capture -> demodulator -> MAC filter   |
 |    transmit:  CSMA-CA -> rendered I/Q samples -> 40 MS/s DAC -> radio     |
 +---------------------------------------------------------------------------+
   |
 2.4 GHz, 802.15.4 channels 11 to 26
```

An 802.15.4 acknowledgement is due 192 us after a frame ends, far too soon for a round trip to the host.
The board therefore handles the time-critical part of the MAC itself: checksums, address filtering,
acknowledgements with the frame-pending bit, CSMA-CA and retries. Network keys, routing and devices stay
on the host.

Core 1 processes samples in blocks of nominally 64 us or less and runs nothing else. Core 0 handles the
serial link and prepares waveforms ahead of time. [docs/RCP-FIRMWARE.md](docs/RCP-FIRMWARE.md)
describes this in detail.

## Hardware

- **Waveshare ESP32-S3-LCD-1.28** (ESP32-S3R2, 16 MB flash, CH343P USB-UART bridge, ceramic antenna).
  This is the only board tested. Another ESP32-S3 board would need at least its UART pins and flash size
  checked, and the radio measurements repeated.
- A USB data cable.
- A computer to build and flash from. Only macOS on Apple silicon has been used so far.
- Home Assistant. The ZHA test used Home Assistant OS on a Raspberry Pi 5.

## Quick start

1. **Build and flash** the firmware in `firmware/rcp`. The [developer guide](docs/DEVELOPMENT.md) covers
   the toolchain (ESP-IDF 6.1.1), dependencies and flashing. `scripts/env.sh` finds the
   serial port of the board; to choose it yourself, set `ESPPORT`, for example to `/dev/cu.usbmodemXXXX`.
2. **Plug the board into the Home Assistant machine**, if you use ZHA there, and go on with step 3. No bridge is needed.

   **If the board stays on a Mac, start the serial bridge** and give the host software its TCP address instead of the
   serial port:

   ```sh
   python3 -m venv .venv && .venv/bin/pip install -r host/tools/requirements.txt
   .venv/bin/python host/tools/serial_bridge.py /dev/cu.usbmodemXXXX --baud 921600 --port 6638
   ```

   It listens on this computer only. If Home Assistant runs elsewhere, add `--bind <mac-ip>`. The bridge has
   no authentication, so do this only on a network you trust.
3. **Connect a Zigbee stack.** Both transmit, so read [Safety and legal](#safety-and-legal) first.
   - ZHA, the route that has been tested with real devices: [host/ziggurat/README.md](host/ziggurat/README.md).
     With the board on the Home Assistant machine, set the Ziggurat app's `device` to the board's `/dev/serial/by-id/` path;
     with the bridge, set `network_address` to `tcp://<mac-ip>:6638` instead.
   - Zigbee2MQTT: [host/README.md](host/README.md).
4. **Pair a device** close to the board. Use a separate test network, not one your home depends on.

## Updating

A board that is plugged into the Home Assistant machine and used through the Ziggurat app can be updated in place. The app **Zigbee Gateway
Firmware** in this repository offers new [releases](https://github.com/ConorShore/esphazigbeegw/releases) on Home Assistant's
normal update card. It stops Ziggurat, writes the new firmware next to the old one, checks it, and goes back if it does not
work. Zigbee is expected to pause for about a minute.

Add `https://github.com/ConorShore/esphazigbeegw` as a repository in the app store and follow the
[app's documentation](host/gateway_firmware/DOCS.md). Before you install it, read what its
["manager" permission](host/gateway_firmware/DOCS.md#the-manager-permission) allows.

State on 2026-12-26: the command line tool and the app's service have updated a spare board from macOS, the service also from a test
Home Assistant with a simulated Supervisor. Installed on a Home Assistant host, the app has made one update, to the pre-release
0.2.0-rc.1 ([M10](docs/measurements/M10-firmware-update.md)). No cable-pull or power-loss test was made, and one rare fault of a running firmware cannot be repaired
by the app (M10, "Still open").

In any other arrangement, and for the first installation, flash the board by cable
([developer guide, section 5](docs/DEVELOPMENT.md#5-flash)).

## Repository layout

| Path | Content |
|---|---|
| `firmware/rcp/` | The gateway firmware (ESP-IDF project) |
| `firmware/components/` | PHY, MAC and Spinel in portable C; radio loop and board support for the ESP32-S3 |
| `firmware/bringup/`, `firmware/bringup_coex/` | Hardware experiments: radio bring-up, Wi-Fi coexistence |
| `host/tools/` | `spinel_probe.py` (test the board without a Zigbee stack), `serial_bridge.py` |
| `host/z2m/`, `host/ziggurat/` | Scripts and notes for each Zigbee stack |
| `host/gateway_firmware/` | The Home Assistant app that updates the board's firmware; also a command line tool |
| `repository.yaml` | Makes this repository an app repository for Home Assistant |
| `tests/host/` | Unit tests, and a simulated RCP that runs without hardware; `gateway_firmware/` has the tests of the update app |
| `scripts/` | Environment, dependency fetching, flashing, signal analysis |
| `third_party/` | Vendored MIT reference code |
| `docs/` | Plan, design, research notes and measurements |

## Documentation

- [Developer guide](docs/DEVELOPMENT.md): build, flash, test
- [Plan](docs/PLAN.md): architecture decisions and milestones
- [RCP firmware](docs/RCP-FIRMWARE.md): the firmware as built, and what is unverified
- [Interfaces](docs/INTERFACES.md): contract between the PHY, MAC and Spinel components
- Host setup: [Zigbee2MQTT](host/README.md), [ZHA with Ziggurat](host/ziggurat/README.md)
- [Firmware update app](host/gateway_firmware/DOCS.md): installing, updating, messages

Measurements, in order:

- [M1](docs/measurements/M1-bringup.md): radio bring-up
- [M2](docs/measurements/M2-wifi-coexistence.md): Wi-Fi coexistence
- [Receiver bench](docs/measurements/phy-bench.md): error rates in simulation
- [M4a](docs/measurements/M4a-demod-on-chip.md): demodulator on the chip
- [M4b](docs/measurements/M4b-rcp-on-air.md): RCP firmware on air
- [M6](docs/measurements/M6-zha-first-pairing.md): first devices paired through ZHA
- [M7](docs/measurements/M7-soak.md): overnight soak
- [M8](docs/measurements/M8-missed-acks.md): why the plug repeats acknowledged frames
- [M9](docs/measurements/M9-on-the-pi.md): the board on the Home Assistant machine
- [M10](docs/measurements/M10-firmware-update.md): the firmware update tool on a spare board, from a Mac

Research notes, mostly written before the firmware, so some statements are superseded by the measurements:

- [01](docs/research/01-esp-sdr.md) and [07](docs/research/07-nomodem-esp-sdr-driver.md): the SDR drivers
- [02](docs/research/02-esp32s3-zigbee-sdr.md): the reference Zigbee end device
- [03](docs/research/03-waveshare-board.md): the board
- [04](docs/research/04-ha-integration.md): Home Assistant integration
- [05](docs/research/05-mac-timing-feasibility.md): MAC timing
- [06](docs/research/06-toolchain.md): toolchain
- [08](docs/research/08-ch343-macos-corruption.md): serial corruption on macOS

## Credits

| Project | Role here | Licence |
|---|---|---|
| [ESPARGOS/esp-sdr](https://github.com/ESPARGOS/esp-sdr) | Origin of the `esp_sdr` driver | GPL-3.0-or-later |
| [jonathanmuller/NoModem](https://github.com/jonathanmuller/NoModem) | The `esp_sdr` version used here, which adds transmit, and the `sdr_os` shim | `esp_sdr`: GPL-3.0-or-later; `sdr_os`: AGPL-3.0-or-later |
| [daniloc/esp32s3-zigbee-sdr](https://github.com/daniloc/esp32s3-zigbee-sdr) | Zigbee end device on the same principle; starting point for the PHY | MIT |
| [ESP-IDF](https://github.com/espressif/esp-idf) | Framework and toolchain | Apache-2.0 |
| [esptool](https://github.com/espressif/esptool) | Writes the flash; used by the update app and `scripts/flash.sh` | GPL-2.0-or-later |
| [Ziggurat](https://github.com/zigpy/ziggurat) | Zigbee stack for ZHA, run separately | Apache-2.0 |
| [Zigbee2MQTT](https://github.com/Koenkk/zigbee2mqtt) | Zigbee host, run separately | GPL-3.0 |
| [zigbee-on-host](https://github.com/Nerivec/zigbee-on-host) | Zigbee stack behind the `zoh` adapter, run separately | GPL-3.0-or-later |

## Safety and legal

- **This is an experimental transmitter.** Its power, spectrum and spurious emissions have not been
  measured, and any approval the board has as a Wi-Fi product should not be assumed to cover this use.
  You are responsible for complying with the radio rules where you live.
- The firmware caps transmit power at a modest step, but the resulting output power is unknown. Do not
  raise the cap or add an amplifier or external antenna.
- Choosing a different channel does not remove these concerns. They apply to every channel, including when
  you use the `send` and `beacon` commands of `spinel_probe.py`.
- Do not use it for locks, alarms, heating or anything else where a missed message could cause harm.
- The software comes without warranty; see [LICENSE](LICENSE).

## Licence

Copyright (C) 2026 ConorShore.

This program is free software: you can redistribute it and/or modify it under the terms of the GNU
Affero General Public License as published by the Free Software Foundation, either version 3 of the
License, or (at your option) any later version. It is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A
PARTICULAR PURPOSE. See [LICENSE](LICENSE).

This covers the source in this repository and any firmware built from it, except the four unmodified
files in `third_party/esp32s3-zigbee-sdr`, which stay under the MIT licence.

- The firmware links the `esp_sdr` radio driver (GPL-3.0-or-later) and the `sdr_os` shim
  (AGPL-3.0-or-later) from `jonathanmuller/NoModem`. Neither is stored here; `scripts/fetch-deps.sh`
  fetches them at build time.
- The PHY, the radio loop (`sdr_radio`) and the bring-up firmware include code adapted from
  `daniloc/esp32s3-zigbee-sdr` (MIT, Copyright (c) 2026 Danilo Campos). Its notice is kept in [firmware/components/README.md](firmware/components/README.md) and
  [third_party/esp32s3-zigbee-sdr/LICENSE](third_party/esp32s3-zigbee-sdr/LICENSE).
- If you run a modified version as a network service, the AGPL requires you to offer its source to
  the users of that service.
- Firmware builds are to be published as [GitHub releases](https://github.com/ConorShore/esphazigbeegw/releases) with tags that start
  with `fw-v`. There is none yet (2026-12-26). Each will contain:

  | File | Content |
  |---|---|
  | `esphazigbeegw-rcp-<version>.bin` | the application image, which the update app installs |
  | `esphazigbeegw-manifest.json` | version, checksums and source commits, read by the update app |
  | `esphazigbeegw-factory-<version>.zip` | everything for flashing a board by cable, with instructions |
  | `esphazigbeegw-source-<version>.tar.gz` | the complete corresponding source: this repository at the exact commit, NoModem at its pinned commit, the `sdkconfig` and build instructions |
  | `sdkconfig`, `LICENSE`, `THIRD-PARTY-NOTICES.txt`, `SHA256SUMS`, `esphazigbeegw-<version>.elf.gz` | build configuration, licence texts, checksums, debug symbols |

- To rebuild a release, unpack its source archive, install the ESP-IDF version named in the build instructions and follow them. The
  image contains its build date, so a rebuild is not identical byte for byte. If you distribute a build yourself, you must provide the
  same things for it: complete source, ESP-IDF version, sdkconfig and third-party notices.
- **Open question.** The image also links Espressif's closed PHY libraries. Whether that is compatible with distributing a
  binary covered by the GPL and AGPL has not been settled. The owner of this repository intends to publish builds knowing that. Providing the
  source above does not answer the question, and anyone who passes a build on faces it too.
