# M17: the update app on the ESP32-DevKitC-V4 (2026-12-28/29)

**Added on 2026-12-29:** the ESP32-S3 board of this note is an ESP32-S3-DevKit N16R8 (hardware address ending in 36bc), not the
Waveshare ESP32-S3-LCD-1.28. The app takes it for that board, because it tells boards apart by chip and flash size.

## Verdict

- **The update app updates the ESP32-DevKitC-V4 through its ROM loader**, with the same serial sequence as
  for the ESP32-S3 board and without a setting: it took the board for what it is from the version string,
  the chip and the flash size.
- **8 of 9 updates succeeded.** The one that failed did so because the serial port disappeared from the
  computer for about 3 s; nothing had been written and the old firmware ran.
- **An image that crashes and one that hangs were each replaced by the previous version**, and an update
  killed at each of seven stages left a working firmware every time.
- **An image for the other board was refused in both directions**, before the loader was entered.
- **The ESP32-S3 board behaves as before** in one pass: connection test, update, return.
- From a Mac with the command line of the app. No Home Assistant, no Linux host, no power loss, no slower
  speed than 921600 baud. See "Not shown".

## Setup

ESP32-DevKitC-V4 (ESP32-D0WD-V3 revision 3.0, 4 MB of flash, CP2102N bridge) on a USB port of a Mac. The
app of [pull request 29](https://github.com/ConorShore/esphazigbeegw/pull/29) from its command line
(`python -m gateway_firmware`), esptool 5.7.0. Images of `firmware/rcp_esp32`, 685,392 octets, built with
the default configuration, which transmits on no channel: versions `0.2.0-dev.a` and `.b`, one with
`CONFIG_RCP_TEST_FAULT_CRASH`, one with `CONFIG_RCP_TEST_FAULT_HANG`, and the image and manifest of a dry
run of the release build (`0.2.0-dry.1`). Before the first run the board had the bench build of
[M16](M16-esp32-rcp.md) in slot 0 and nothing in slot 1. Nothing was transmitted.

[Log](logs/m17/run1-update-app.log) of every run, hardware addresses and port names taken out.

## Results

| Run | n | Result | Time |
|---|---|---|---|
| Read the version, outside the killed-stage runs | 9 | 9 answered | 0.1 to 0.2 s |
| Connection test (loader entered, both slots read, restart) | 14 | 14 passed, all at 921600 baud, the first speed tried | 12.1 to 13.2 s with one image on the board (n = 11), 21.3 to 21.5 s with two (n = 3) |
| Rehearsal (write the slot that does not run, no switch) | 1 | passed, the old version kept running | 36.1 s |
| Update between two versions | 8 | 7 updated; 1 stopped by the port dropping, see below | 26.5 to 37.3 s |
| Return to the version before | 2 | 2 returned | 33.4 and 33.7 s |
| Update to an image that crashes at start | 1 | refused after its test; the previous version restored and answering | 89.8 s |
| Update to an image that hangs | 1 | the same | 89.7 s |
| Update with the release's manifest and image for this board | 1 | updated | 37.3 s |

One connection test, the first of all, was run by hand and is not in the log.

### The update killed at a stage

The process was ended hard at the stage (`--stop-at`), then the version was read, which lets the app make
up for what was left open. The update was from `.b` to `.a`.

| Killed at | What ran afterwards | Time of the read |
|---|---|---|
| `loader` | `.b` (old) | 1.0 s |
| `write` | `.b` | 1.0 s |
| `writing` | `.b` | 2.0 s |
| `verify` | `.b` | 1.0 s |
| `switching` | `.b` | 1.0 s |
| `verifying` | `.a` (new) | 6.3 s |
| `starting` | `.a` | 0.2 s |

Once each. The stages before the switch leave the old version selected, the two after it the new one.

### An image for the other board

| Offered | To | Result |
|---|---|---|
| S3 image (file) | the ESP32, known to the app | "this file is not firmware for this gateway. Nothing was changed", 0.2 s |
| S3 image (file) | the ESP32, with an empty data folder | the same, 0.1 s |
| S3 image with the S3's manifest from the release | the ESP32 | the same, 0.2 s |
| ESP32 image (file) | the S3 | the same, 0.1 s |

All four were refused after the version string had been read and before the loader. The refusal that the
loader itself makes, for a board whose firmware does not answer, was not run on hardware; it is covered by
the tests with a simulated loader.

### The S3 board

| Run | Result | Time |
|---|---|---|
| Read the version | `0.2.0-dev` | 0.1 s |
| Connection test | passed | 6.5 s |
| Update to `0.2.0-dry.1` | updated | 23.3 s |
| Return | `0.2.0-dev` again | 21.7 s |

One pass, to see that nothing is broken; [M10](M10-firmware-update.md) has the measurements.

## The port that dropped

During the first update, 9 s after the loader had been entered: `SerialException: read failed: [Errno 6]
Device not configured` at 921600 baud, then "the serial port cannot be opened: No such file or directory"
for about 3 s. The app ended with "Not installed: the board could not be switched to update mode. The old
firmware is running", and that was so. The next update, 1 s later, succeeded. It did not happen again in
the 45 runs that followed.

The cause is not known: the cable, the hub, or the bridge. One event.

## Not shown

- The app inside Home Assistant on a Linux host with this board: the driver for the CP2102N there, the
  Supervisor, a Zigbee stack that is stopped and started around the update.
- Power lost or the cable pulled during a write. The power-loss tests run against a model of the boot
  loader, for both layouts.
- Any speed below 921600 baud. The time reserves for 460800 and 115200 baud are calculated, not measured.
- The loader's own refusals on hardware (wrong chip, wrong layout, wrong image for a silent board).
- A release fetched from GitHub: the manifest and image came from a local dry run.
- More than one board, one cable and one evening. Each killed stage and each faulty image once.
- The radio after an update. The images transmit on no channel.

## State of the boards afterwards

The ESP32 runs `0.2.0-dry.1`, which transmits on no channel, with `0.2.0-dev.a` in the other slot. The
bench build of M16 is no longer on it. The S3 runs the firmware it had.

## Reproduce

```
. scripts/env.sh
scripts/ci/host-tests.sh app          # creates build/ci-host-app/venv
idf.py -C firmware/rcp_esp32 -B $PWD/build/m17/a/build -DSDKCONFIG=$PWD/build/m17/a/sdkconfig -DPROJECT_VER=0.2.0-dev.a build
cd host/gateway_firmware
PY=../../build/ci-host-app/venv/bin/python
$PY -m gateway_firmware probe    --port /dev/cu.usbserial-XXXX --data <dir>
$PY -m gateway_firmware rehearse --port /dev/cu.usbserial-XXXX --data <dir> --file ../../build/m17/a/build/rcp_esp32.bin
$PY -m gateway_firmware update   --port /dev/cu.usbserial-XXXX --data <dir> --file ../../build/m17/a/build/rcp_esp32.bin
$PY -m gateway_firmware update   --port /dev/cu.usbserial-XXXX --data <dir> --file <image> --stop-at verifying
$PY -m gateway_firmware info     --port /dev/cu.usbserial-XXXX --data <dir>
$PY -m gateway_firmware return   --port /dev/cu.usbserial-XXXX --data <dir>
```

The faulty images need `CONFIG_RCP_TEST_FAULT_CRASH=y` or `CONFIG_RCP_TEST_FAULT_HANG=y` in an extra
defaults file. The data folder holds the board's full hardware address: do not publish it.
