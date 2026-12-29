# esphazigbeegw

[![Host tests](https://github.com/ConorShore/esphazigbeegw/actions/workflows/host-tests.yml/badge.svg?branch=main)](https://github.com/ConorShore/esphazigbeegw/actions/workflows/host-tests.yml)
[![Firmware](https://github.com/ConorShore/esphazigbeegw/actions/workflows/firmware.yml/badge.svg?branch=main)](https://github.com/ConorShore/esphazigbeegw/actions/workflows/firmware.yml)
[![Lint](https://github.com/ConorShore/esphazigbeegw/actions/workflows/lint.yml/badge.svg?branch=main)](https://github.com/ConorShore/esphazigbeegw/actions/workflows/lint.yml)
[![Static analysis, CodeQL included](https://github.com/ConorShore/esphazigbeegw/actions/workflows/analysis.yml/badge.svg?branch=main)](https://github.com/ConorShore/esphazigbeegw/actions/workflows/analysis.yml)
[![Fuzzing](https://github.com/ConorShore/esphazigbeegw/actions/workflows/fuzz.yml/badge.svg?branch=main)](https://github.com/ConorShore/esphazigbeegw/actions/workflows/fuzz.yml)
[![Lines of the portable C code reached by the tests](https://img.shields.io/endpoint?url=https%3A%2F%2Fraw.githubusercontent.com%2FConorShore%2Fesphazigbeegw%2Fbadges%2Fcoverage-c.json)](docs/measurements/M14-coverage.md)
[![Lines of the update app reached by the tests](https://img.shields.io/endpoint?url=https%3A%2F%2Fraw.githubusercontent.com%2FConorShore%2Fesphazigbeegw%2Fbadges%2Fcoverage-app.json)](docs/measurements/M14-coverage.md)

**A USB Zigbee gateway for Home Assistant, made from a plain ESP32-S3.**

The ESP32-S3 has no Zigbee radio. This firmware drives its Wi-Fi radio as a software-defined radio instead, and generates and decodes
Zigbee's 2.4 GHz signal in software. Plugged into Home Assistant, the board works as the radio of a Zigbee network, and its firmware
can be updated from Home Assistant's own update card.

> [!WARNING]
> **This is a proof of concept.** It relies on undocumented hardware features, and its transmitter is uncalibrated and has had no RF
> compliance testing. Read [Safety and legal](#safety-and-legal) before you power it up. If you need a dependable Zigbee network, use a
> chip with a real 802.15.4 radio.

```mermaid
flowchart LR
    ha["Home Assistant<br/>ZHA"] <--> zig["Ziggurat app<br/>Zigbee stack"]
    zig <-- "USB" --> board["ESP32-S3 board<br/>this firmware"]
    board <-. "Zigbee, 2.4 GHz" .-> dev(["Sensors, plugs, ..."])
```

## What works

| | |
|---|---|
| Home Assistant with ZHA | **Works.** Two devices paired, a battery sensor and a mains plug; an overnight run of 8 hours without a failed frame |
| Board plugged into the Home Assistant machine | **Works** on a Raspberry Pi 5 |
| Firmware update from Home Assistant | **Works.** Zigbee paused for about half a minute |
| Zigbee2MQTT | Starts and forms a network. No device paired yet |
| Range, many devices, long runs | Not tested |

The Zigbee results come from one kind of board, the Waveshare ESP32-S3-LCD-1.28, and two devices. The details, the numbers and the known limits are in
[Status and known limits](docs/STATUS.md).

## Getting started

You need an ESP32-S3 board, a USB data cable, Home Assistant OS, and a computer for the first installation. Each step is described in
full in the [Home Assistant guide](docs/HOME-ASSISTANT.md).

**The board.** Tested in Home Assistant: the **Waveshare ESP32-S3-LCD-1.28**. The released firmware also runs unchanged on the
**ESP32-S3-DevKit N16R8**, tested with two of them on a Mac only and without a Zigbee device. Another ESP32-S3 board needs at least:

- 16 MB of quad SPI flash; PSRAM is not used;
- a USB-UART bridge on UART0 (GPIO43 and GPIO44) that works at 921600 baud. The chip's own USB port is not supported;
- a reset and boot circuit on the bridge's DTR and RTS lines, for updates without pressing buttons.

[All requirements, and what was tested](docs/HOME-ASSISTANT.md#supported-boards-and-minimum-requirements).

### 1. Put the firmware on the board

Download `esphazigbeegw-factory-<version>.zip` from the [releases](https://github.com/ConorShore/esphazigbeegw/releases), unpack it,
and in the unpacked folder run

```sh
esptool --chip esp32s3 -p PORT -b 921600 write-flash @flash_args
```

On macOS use `scripts/esptool_paced.py` from this repository in place of `esptool`.
[More](docs/HOME-ASSISTANT.md#1-put-the-firmware-on-the-board), or [build it yourself](docs/DEVELOPMENT.md). The firmware update app can also do this
[from Home Assistant](docs/HOME-ASSISTANT.md#from-home-assistant), which has not been tried with a real board there. Its command line has done it from a Mac ([M19](docs/measurements/M19-new-board.md)).

### 2. Plug the board into Home Assistant

Note its device path under Settings, System, Hardware. It starts with `/dev/serial/by-id/`.
[More](docs/HOME-ASSISTANT.md#2-plug-the-board-into-home-assistant)

### 3. Install the Ziggurat app

Add the repository `https://github.com/zigpy/addons` to the app store and install **Ziggurat Zigbee Server**. Set:

| Option | Value |
|---|---|
| `device` | the path from step 2 |
| `baudrate` | `921600` |
| `flow_control` | `none` |

[More](docs/HOME-ASSISTANT.md#3-install-the-ziggurat-app)

### 4. Add ZHA

Add the integration **Zigbee Home Automation**, choose manual entry, radio type **Ziggurat** and the device path
`ws://3ccd9485-ziggurat:9999`. [More](docs/HOME-ASSISTANT.md#4-add-zha)

### 5. Pair a device

Choose **Add device** in ZHA and put a Zigbee device into pairing mode next to the board.
[More](docs/HOME-ASSISTANT.md#5-pair-a-device)

### 6. Install the firmware update app

Add the repository `https://github.com/ConorShore/esphazigbeegw` to the app store and install **Zigbee Gateway Firmware**. New firmware
then appears as a normal update in Home Assistant. [More](docs/HOME-ASSISTANT.md#6-install-the-firmware-update-app)

## Updating

```mermaid
flowchart LR
    rel[("GitHub release")] --> app["Zigbee Gateway Firmware app"]
    app --> card["Update card:<br/>Install"]
    card --> write["New firmware written<br/>next to the old one"]
    write --> check{"Does it work?"}
    check -- "yes" --> done(["Zigbee runs on the new firmware"])
    check -- "no" --> back(["Old firmware restored"])
```

The app stops the Ziggurat app, writes the new firmware next to the old one, checks it, and goes back if it does not work. In the one
update made on a Home Assistant machine so far, Zigbee paused for about half a minute.
[How to update](docs/HOME-ASSISTANT.md#updating-the-firmware), and the [app's documentation](host/gateway_firmware/DOCS.md).

## How it works

```mermaid
flowchart TB
    host["Zigbee stack on the host<br/>ZHA with Ziggurat, or Zigbee2MQTT with zoh"]
    subgraph esp["ESP32-S3"]
        direction TB
        c0["Core 0<br/>serial link, Spinel protocol, waveform rendering"]
        c1["Core 1<br/>real-time radio loop"]
        c0 <-- "lock-free queues" --> c1
    end
    radio(["2.4 GHz, 802.15.4 channels 11 to 26"])
    host <-- "Spinel over USB serial, 921600 baud" --> c0
    c1 <-- "receive: 16 MS/s samples, demodulator, MAC filter<br/>transmit: CSMA-CA, rendered samples, 40 MS/s DAC" --> radio
```

A Zigbee acknowledgement is due 192 microseconds after a frame ends, far too soon for a round trip to the host. The board therefore
handles the time-critical part itself: checksums, address filtering, acknowledgements, channel access and retries. Network keys,
routing and devices stay on the host. [The firmware in detail](docs/RCP-FIRMWARE.md)

## Documentation

**Using it**

- [Home Assistant guide](docs/HOME-ASSISTANT.md): from a new board to a working network, daily use, updates, troubleshooting
- [Firmware update app](host/gateway_firmware/DOCS.md): options, buttons, messages
- [Status and known limits](docs/STATUS.md): what has been tested, and what does not work
- [Roadmap](docs/ROADMAP.md): goals for later, each with a first plan
- Other arrangements: [board on another computer](host/ziggurat/README.md), [Zigbee2MQTT](host/README.md)

**Building and changing it**

- [Developer guide](docs/DEVELOPMENT.md): build, flash, test, releases, repository layout
- [Plan](docs/PLAN.md): architecture decisions and milestones
- [RCP firmware](docs/RCP-FIRMWARE.md): the firmware as built, and what is unverified
- [Interfaces](docs/INTERFACES.md): contract between the PHY, MAC and Spinel components
- [Measurements](docs/DEVELOPMENT.md#12-measurements) and [research notes](docs/research)

**Legal**

- [Licensing, third-party code and releases](docs/LICENSING.md)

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

Copyright (C) 2026 ConorShore. Free software under the GNU Affero General Public License, version 3 or later, without any warranty:
see [LICENSE](LICENSE).

The firmware links GPL and AGPL code from other projects, and builds on several more. What that means for a build you pass on, what a
release contains, and the credits: [Licensing, third-party code and releases](docs/LICENSING.md).
