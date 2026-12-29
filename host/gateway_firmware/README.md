# Zigbee Gateway Firmware

Updates the ESP32-S3 or ESP32 Zigbee gateway of [this project](https://github.com/ConorShore/esphazigbeegw) while the board stays plugged into the
Home Assistant machine. New firmware appears on the normal update card. The app stops the Ziggurat app, writes the new firmware next
to the old one, checks it, and goes back if it does not work.

**Experimental:** tested against simulations only (2026-12-26). It has not updated a real board yet.

You need:

- a Waveshare ESP32-S3-LCD-1.28 or an ESP32-DevKitC-V4 (4 MB of flash) that already runs firmware from this project and is used by the **Ziggurat Zigbee Server** app;
- the **Mosquitto broker** app and the MQTT integration.

The app has the role "manager", because it must stop and start the Ziggurat app. That role allows much more: control of other apps, backups,
Home Assistant and the host. What the app does with it is described on the Documentation tab ([DOCS.md](DOCS.md)). Read that before you install it.
