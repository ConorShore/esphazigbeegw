# Zigbee Gateway Firmware

Updates the ESP32-S3 or ESP32 Zigbee gateway of [this project](https://github.com/ConorShore/esphazigbeegw) while the board stays plugged into the
Home Assistant machine, and puts the firmware on a new board. New firmware appears on the normal update card. The app stops the Ziggurat app, writes the new firmware next
to the old one, checks it, and goes back if it does not work. It installs only firmware with a valid signature of this project, and
release 0.2.0, whose contents it knows. The only signed release so far is the pre-release 0.3.0-rc.1, which it offers only if you ask for test versions.

**Experimental** (state of 2026-12-30). On a Home Assistant host it has made one update of a real board, to the pre-release 0.2.0-rc.1
([M10](https://github.com/ConorShore/esphazigbeegw/blob/main/docs/measurements/M10-firmware-update.md)). All other updates of real boards were
made on spare boards from a Mac, among them those to the full release 0.2.0
([M18](https://github.com/ConorShore/esphazigbeegw/blob/main/docs/measurements/M18-release-0.2.0.md)) and to the signed pre-release 0.3.0-rc.1
([M20](https://github.com/ConorShore/esphazigbeegw/blob/main/docs/measurements/M20-first-signed-release.md)), both with the command line tool. Pulling the cable or losing power during
an update has not been tested. Installing on a new board has worked on one real, erased board,
from a Mac with the command line tool ([M19](https://github.com/ConorShore/esphazigbeegw/blob/main/docs/measurements/M19-new-board.md)), and not yet from Home Assistant.

You need:

- a Waveshare ESP32-S3-LCD-1.28, another ESP32-S3 board that meets the
  [minimum requirements](https://github.com/ConorShore/esphazigbeegw/blob/main/docs/HOME-ASSISTANT.md#supported-boards-and-minimum-requirements),
  or an ESP32-DevKitC-V4 (4 MB of flash), that already runs firmware from this project and is used by the **Ziggurat Zigbee Server** app,
  or a new ESP32-S3 board of these;
- the **Mosquitto broker** app and the MQTT integration.

The app has the role "manager", because it must stop and start the Ziggurat app. That role allows much more: control of other apps, backups,
Home Assistant and the host. What the app does with it is described on the Documentation tab ([DOCS.md](DOCS.md)). Read that before you install it.
