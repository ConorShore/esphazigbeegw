# Changelog

These are versions of the app. The firmware has its own versions and
[releases](https://github.com/ConorShore/esphazigbeegw/releases).

## 0.1.0

First version.

- Updates the gateway's firmware from the firmware card in Home Assistant while the board stays plugged in.
- Checks the new firmware after the update and goes back to the old one if it does not work.
- Checks the running firmware before an update, too. If only the other firmware on the board works, that one is kept.
- Buttons to look for firmware, read the version, test the connection, rehearse an update and return to the previous
  firmware.
