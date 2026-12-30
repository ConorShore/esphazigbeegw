# Using the gateway with Home Assistant

This guide takes a new board to a working Zigbee network in Home Assistant, and then covers daily use and firmware updates. The short
version is in the [README](../README.md#getting-started).

**Read [Safety and legal](../README.md#safety-and-legal) first.** The board becomes an experimental radio transmitter. It is a proof of
concept: use it for a test network, not for one your home depends on.

- [How the parts fit together](#how-the-parts-fit-together)
- [What you need](#what-you-need)
  - [Supported boards and minimum requirements](#supported-boards-and-minimum-requirements)
- [1. Put the firmware on the board](#1-put-the-firmware-on-the-board)
- [2. Plug the board into Home Assistant](#2-plug-the-board-into-home-assistant)
- [3. Install the Ziggurat app](#3-install-the-ziggurat-app)
- [4. Add ZHA](#4-add-zha)
- [5. Pair a device](#5-pair-a-device)
- [6. Install the firmware update app](#6-install-the-firmware-update-app)
- [Daily use](#daily-use)
- [Updating the firmware](#updating-the-firmware)
- [Other arrangements](#other-arrangements)
- [If something does not work](#if-something-does-not-work)

## How the parts fit together

```mermaid
flowchart LR
    subgraph ha["Home Assistant machine"]
        zha["ZHA<br/>(Zigbee Home Automation)"]
        zig["Ziggurat Zigbee Server<br/>app: the Zigbee stack"]
        upd["Zigbee Gateway Firmware<br/>app: updates the board"]
        mqtt["Mosquitto broker<br/>app"]
    end
    board["ESP32-S3 board<br/>radio only"]
    devices(["Zigbee devices"])
    gh[("GitHub releases")]

    zha <-- "WebSocket" --> zig
    zig <-- "USB serial" --> board
    board <-. "2.4 GHz" .-> devices
    upd -. "stops and starts" .-> zig
    upd -- "USB serial,<br/>only during an update" --> board
    upd -- "update card" --> mqtt
    gh -- "new firmware" --> upd
```

- **The board is only a radio.** It sends and receives Zigbee frames and answers the ones that must be answered within microseconds.
- **Ziggurat is the Zigbee stack.** It runs as an app on the Home Assistant machine and talks to the board over USB.
- **ZHA is the integration you use.** It holds the network's keys and the list of devices, and shows the devices in Home Assistant.
- **The firmware update app is optional.** It puts new firmware on the board while the board stays plugged in.

ZHA cannot use the board directly. Selecting the board's serial port in ZHA does not work, because ZHA would then expect the Zigbee stack
inside the board.

## What you need

| | |
|---|---|
| Board | **Waveshare ESP32-S3-LCD-1.28**, or another ESP32-S3 board that meets the [minimum requirements](#supported-boards-and-minimum-requirements). Only the Waveshare board has been tested with Home Assistant |
| Cable | A USB data cable |
| Home Assistant | Home Assistant OS on `aarch64` or `amd64`. Tested on a Raspberry Pi 5 with Home Assistant 2026.12.3 and Home Assistant OS 18.5 |
| For the Ziggurat app | Home Assistant 2026.11.0b0 or newer |
| For the firmware update app | Home Assistant 2026.12.0 or newer, and the **Mosquitto broker** app with the MQTT integration |
| A computer | Only for the first installation of the firmware over a cable |
| A backup | A recent Home Assistant backup, before you change anything |

Ziggurat calls itself beta and its app experimental.

### Supported boards and minimum requirements

The firmware does not need the Waveshare board. It uses the ESP32-S3 itself, its flash and one serial port, and nothing else on the board:
no display, no motion sensor, no other pin. There is one set of files for the ESP32-S3. The files, and the board name that the update app
shows in Home Assistant, are those of the Waveshare ESP32-S3-LCD-1.28. A generic board that meets the requirements uses the same files and
is shown under that name.

**What was tested.** Everything not listed here is untested, and so is every other board.

| | Waveshare ESP32-S3-LCD-1.28 | ESP32-S3-DevKit N16R8, two boards |
|---|---|---|
| Hardware | ESP32-S3 revision v0.2, 16 MB flash, 2 MB PSRAM, CH343P bridge | ESP32-S3 revision v0.2, 40 MHz crystal, 16 MB quad flash (3.3 V), 8 MB PSRAM, bridge of the CH343 family with the same USB ID `1A86:55D3` |
| Released firmware, unchanged | Yes | Yes, on one of the two: 0.2.0-rc.2 and 0.2.0 ([M18](measurements/M18-release-0.2.0.md)), and 0.3.0-rc.1 without a radio test ([M20](measurements/M20-first-signed-release.md)) |
| Frames sent and received | Yes, with Zigbee devices | Yes, between the two boards: 20 of 20 each way ([M18](measurements/M18-release-0.2.0.md)). The timing of acknowledgements was measured on one of them ([M13](measurements/M13-compiler-warnings.md#on-a-board-2026-12-28)) |
| Update tool, without pressing a button | Yes | Yes, from a Mac with the command line |
| First installation with the update app's code | **Not tested** | Yes, on one of the two after erasing it, from a Mac with the command line ([M19](measurements/M19-new-board.md)) |
| A Zigbee device joined | Yes | **Not tested** |
| Plugged into a Home Assistant machine (Linux) | Yes | **Not tested** |
| Update from the card in Home Assistant | Yes | **Not tested** |
| Range | Not tested | Not tested |

**What a board needs.** "Firmware" means that the released firmware does not work without it, "update app" that the
[firmware update app](../host/gateway_firmware/DOCS.md) does not.

| Part | Minimum | Needed by | Notes |
|---|---|---|---|
| Chip | ESP32-S3 | Firmware, update app | The firmware uses both cores, one for the radio alone. The image accepts chip revisions v0.0 to v0.99; only v0.2 was tested |
| Flash size | 16 MB | Firmware, update app | The image is built for 16 MB and by the source of ESP-IDF does not start on a smaller flash (not tried), although its partition table ends at about 6.1 MB. The update app accepts exactly 16 MB, not more. A build for another size is not tested |
| Flash type | Quad SPI, at 80 MHz | Firmware | Octal flash is not configured and not tested |
| Flash protection | No secure boot, no flash encryption | Update app | It refuses a protected chip |
| PSRAM | None | – | The firmware leaves PSRAM off. Boards with 2 MB and 8 MB were tested. Nothing in the source needs it, but a board without PSRAM was **not tested** |
| Crystal | 40 MHz | Firmware | The only frequency that the build tools support for this chip |
| Serial connection | A USB-UART bridge on UART0: GPIO43 is the chip's transmit pin, GPIO44 its receive pin. 921600 baud, 8N1, no flow control | Firmware, update app | Only bridges with the USB ID `1A86:55D3` were tested with an ESP32-S3. Nothing else on the board may drive these two pins |
| The chip's own USB port (GPIO19 and GPIO20) | **Not supported** | – | The firmware talks on UART0 only, so the gateway does not answer there. On a board with two USB sockets use the one that leads to the bridge |
| Reset and boot circuit | The bridge's DTR and RTS lines drive reset and GPIO0, in the [usual two-transistor circuit](research/03-waveshare-board.md#auto-download-circuit) | Update app | The app starts the chip's boot loader this way and has no other. For the first installation over the cable, BOOT and RESET buttons do as well |
| Antenna | One for 2.4 GHz | Firmware | Signal strength and transmit power are uncalibrated on every board. There are no range figures and no calibration data for any board, and another antenna or layout can change both reception and what is transmitted |
| Power | A 3.3 V supply on the board that holds when the radio starts | Firmware | Current was not measured. If a board restarts again and again, suspect the supply first |
| Computer or Home Assistant machine | A driver that shows the bridge as a serial device | Update app, Ziggurat | For `1A86:55D3` macOS and Home Assistant OS have one built in. On macOS use the paced tools: see step 1. Other bridges are not tested with an ESP32-S3 |

## 1. Put the firmware on the board

A new board needs its firmware written once. After that, updates can come through Home Assistant. There are two ways; only the second
one has been tried as it is described here.

### From Home Assistant

**Not tried with a real board in Home Assistant yet.** The app's code has done it from a Mac, on one erased ESP32-S3-DevKit N16R8
([M19](measurements/M19-new-board.md)). Plug the board into the Home Assistant machine. Do
[step 6](#6-install-the-firmware-update-app) first, and on the app's Configuration tab also choose your board under **New board**. Start the app, open Settings,
Devices & services, MQTT, **Zigbee Gateway**, and press **Install on a new board**. If there is something on the board, a second button asks whether to erase
**everything** on it. The app can check the chip and the size of its flash, but not which board it is. When **Update status** says that the firmware is installed,
set **New board** back to **none** and go on with step 2. All steps and messages:
[the app's documentation](../host/gateway_firmware/DOCS.md#a-new-board).

### Over a cable, from a computer

From a release, without building anything:

1. Open the [releases](https://github.com/ConorShore/esphazigbeegw/releases) and download `esphazigbeegw-factory-<version>.zip` and
   `SHA256SUMS`. Take the one marked "Latest". Those marked "Pre-release" are test versions.
2. Check the download: `sha256sum -c SHA256SUMS --ignore-missing`. This finds damage only, because the sums come from the same place as the file. The
   update app also checks who made the firmware; on this way nobody does.
3. Install [esptool](https://github.com/espressif/esptool), for example with `pip install esptool`.
4. Unpack the archive. In the unpacked folder run

   ```sh
   esptool --chip esp32s3 -p PORT -b 921600 write-flash @flash_args
   ```

   `PORT` is the board's serial port, for example `/dev/ttyACM0` on Linux or `/dev/cu.usbmodemXXXX` on macOS.

- **On macOS stock esptool fails** on this board with checksum errors. Use `scripts/esptool_paced.py` from this repository with the same
  arguments. [Why](research/08-ch343-macos-corruption.md).
- **This replaces everything on the board,** including the firmware it came with.
- If the board does not enter download mode by itself, hold BOOT, press and release RESET, then release BOOT.
- Tested once, on a Mac with `scripts/esptool_paced.py`: a factory package from a dry run of the release pipeline was written to a
  board, which then reported that version. Not tested: writing the package of a release this way, and stock esptool on Linux or Windows.

From source: the [developer guide](DEVELOPMENT.md), sections 2 to 5.

## 2. Plug the board into Home Assistant

Plug the board into a USB port of the Home Assistant machine. Then find its device path:

1. Open Settings, System, Hardware, then the menu, **All hardware**.
2. Search for `1a86`. The board appears as a `ttyACM` device.
3. Note the path that starts with `/dev/serial/by-id/`. It looks like `/dev/serial/by-id/usb-1a86_USB_Single_Serial_XXXXXXXXXX-if00`.

Use this path and not `/dev/ttyACM0`: it stays the same when other USB devices are added.

## 3. Install the Ziggurat app

1. Open Settings, Apps, the app store, then the menu, **Repositories**. Add `https://github.com/zigpy/addons`.
2. Install **Ziggurat Zigbee Server**.
3. On its Configuration tab set:

   | Option | Value | Why |
   |---|---|---|
   | `device` | the `/dev/serial/by-id/...` path from step 2 | |
   | `network_address` | empty | a value here overrides `device` |
   | `baudrate` | `921600` | the firmware's speed; the app's default is 460800 |
   | `flow_control` | `none` | the board has no flow-control wire; the app's default is `hardware` |
   | `log_level` | `info` | |

4. Start the app. Its log shows `Listening for WebSocket clients` at once. That does not yet show that the board answers: Ziggurat opens
   the serial link only when ZHA connects.

## 4. Add ZHA

1. Open Settings, Devices & services, **Add integration**, and choose **Zigbee Home Automation**.
2. Choose manual entry.
3. Radio type: **Ziggurat**.
4. Device path: `ws://3ccd9485-ziggurat:9999`. If that name does not resolve, take the hostname from the Ziggurat app's Info tab.
5. Let it create a new network.

ZHA chooses a Zigbee channel, and the board then transmits on it. Make sure you may use that channel where you are.

In the tests the network was formed while the board was attached to another computer ([Other arrangements](#other-arrangements)), and
the board was then moved to the Home Assistant machine. Forming a new network with the board already on the Home Assistant machine has
not been tried.

## 5. Pair a device

1. In ZHA choose **Add device**.
2. Put the Zigbee device into pairing mode, close to the board.

Tested devices: a SONOFF SNZB-02D temperature and humidity sensor (battery) and a SONOFF S60ZBTPG smart plug (mains). Both paired about
half a metre from the board. Range has not been measured. More in [Status and known limits](STATUS.md).

## 6. Install the firmware update app

Optional, but without it every firmware update needs the cable and a computer again.

1. Install and start the **Mosquitto broker** app and set up the MQTT integration, if you have not already.
2. Open Settings, Apps, the app store, then the menu, **Repositories**. Add `https://github.com/ConorShore/esphazigbeegw`.
3. Install **Zigbee Gateway Firmware**. Home Assistant builds it on your machine; on a Raspberry Pi 5 that took 41 seconds.
4. On the Configuration tab choose the board under **Gateway board**: the same device as in the Ziggurat app.
5. On the Info tab switch on **Start on boot** and **Watchdog**.
6. Start the app.

The app asks for the "manager" permission, because it must stop and start the Ziggurat app.
[What that permission allows](../host/gateway_firmware/DOCS.md#the-manager-permission).

Everything else about the app is in its [documentation](../host/gateway_firmware/DOCS.md).

## Daily use

- **Devices** appear under Settings, Devices & services, Zigbee Home Automation, as with any other Zigbee coordinator.
- **The gateway's firmware** is on a device page of its own: Settings, Devices & services, MQTT, **Zigbee Gateway**. It is not on the
  page of the coordinator in ZHA.
- **Zigbee stops** whenever the Ziggurat app is stopped, the board is unplugged, or the firmware is being updated. In the tests the devices came back by
  themselves afterwards.
- **Back up Home Assistant.** ZHA holds all of the network's state: keys, counters and devices. The Ziggurat app holds none.
- **No Wi-Fi on the board.** It has one radio, and that is busy with Zigbee.

## Updating the firmware

With the firmware update app installed, new firmware appears as a normal update in Home Assistant.

```mermaid
sequenceDiagram
    actor you as You
    participant card as Firmware card
    participant app as Update app
    participant zig as Ziggurat app
    participant board as Board

    app->>card: new version available
    you->>card: Install
    app->>app: download and check the file
    app->>zig: stop
    Note over zig,board: Zigbee pauses, about half a minute
    app->>board: check the running firmware
    app->>board: write the new firmware next to the old one
    app->>board: switch to it and restart
    app->>board: check the new firmware
    alt it works
        app->>zig: start
        app->>card: "Updated to ..."
    else it does not
        app->>board: switch back to the old firmware
        app->>zig: start
        app->>card: "... did not start correctly, so ... was restored"
    end
```

1. Open Settings, Devices & services, MQTT, **Zigbee Gateway**. When a new version is offered, it is also listed at the top of the
   Settings page.
2. Read the release page that the card links to, then press **Install**.
3. Leave the board plugged in and Home Assistant running until **Update status** shows a result.

- **How long:** on a Raspberry Pi 5 the Ziggurat app was stopped for about 29 seconds, and the card was done after 54 seconds. That is
  one measurement. A faulty new firmware takes longer, because the app checks twice before it goes back.
- **Pre-releases** are offered only with the option **Offer test versions** switched on. Today that is 0.3.0-rc.1, the firmware of 0.2.0 with a signature. Without the option the newest
  version on offer is 0.2.0, until there is a full signed release. [What the app accepts](../host/gateway_firmware/DOCS.md#what-the-checks-do-and-do-not-protect-against).
- **Without pressing Install:** an automation can look for new firmware every night and install it.
  [Updating automatically](../host/gateway_firmware/DOCS.md#updating-automatically).
- **Do not start an update while a Zigbee device is itself being updated.**
- **The buttons** on the same page look for new firmware, read the version from the board, test the connection, rehearse an update
  and return to the previous firmware. [What each does](../host/gateway_firmware/DOCS.md#the-buttons).
- **What the messages mean:** [the app's documentation](../host/gateway_firmware/DOCS.md#what-the-messages-mean).
- **What has and has not been tested:** [M10](measurements/M10-firmware-update.md), [M18](measurements/M18-release-0.2.0.md) for release 0.2.0, and
  [M20](measurements/M20-first-signed-release.md) for the signed pre-release 0.3.0-rc.1, both from a Mac and not through Home Assistant. No test with a pulled cable or lost power was made
  on purpose.

Without the app, or if the board no longer answers, write the firmware over the cable again as in
[step 1](#1-put-the-firmware-on-the-board).

## Other arrangements

| Arrangement | State | Instructions |
|---|---|---|
| Board on another computer, reached over the network through a serial bridge | Works with ZHA and Ziggurat. It opens an unauthenticated port for the radio on your network, and the firmware update app cannot be used | [host/ziggurat/README.md, section A](../host/ziggurat/README.md#a-board-on-a-mac-ziggurat-on-home-assistant-os-tested) |
| Ziggurat built and run on your own computer | Untested | [host/ziggurat/README.md, section B](../host/ziggurat/README.md#b-ziggurat-on-your-own-computer-untested) |
| Zigbee2MQTT with its `zoh` adapter | Starts and forms a network. No device has been paired this way | [host/README.md](../host/README.md) |

## If something does not work

| What you see | What to do |
|---|---|
| ZHA cannot connect to `ws://3ccd9485-ziggurat:9999` | Check that the Ziggurat app is started, and take the hostname from its Info tab |
| ZHA connects but cannot form a network, or the Ziggurat log reports timeouts | Check `device`, `baudrate` `921600` and `flow_control` `none`, and that `network_address` is empty. Check that no other app uses the board |
| The board is not in the hardware list | Try another cable: many USB cables carry power only. Try another port |
| A device does not pair | Bring it next to the board. Take it out of its old network first |
| The device **Zigbee Gateway** does not appear under MQTT | Look into the update app's log. `no MQTT broker yet` means that the Mosquitto broker app is missing or not started |
| Zigbee is down after an update | Start the update app; it finishes or undoes the update and starts Ziggurat. More: [If something goes wrong](../host/gateway_firmware/DOCS.md#if-something-goes-wrong) |
| A device repeats messages, or reacts late | See [Known limits](STATUS.md#known-limits) |

To test the board without any Zigbee stack, use `spinel_probe.py` from a computer:
[developer guide, section 6](DEVELOPMENT.md#6-talk-to-the-board).
