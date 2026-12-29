# M19: the first installation on an erased board, with the update app's command line (2026-12-29)

## Summary

- **The update app's code put release 0.2.0 on a completely erased ESP32-S3-DevKit N16R8**, from a Mac, with the command `new`. No button on the
  board was pressed. Three rounds of erasing and installing ended the same way: 82.6 s each, and the same digest of the whole flash.
- **Every loader session that began on an empty flash worked:** 8 of 8, without a reconnect.
- **It did not write where it must not.** A board that answers as a gateway was refused, also with `--erase`. A flash that was not empty was refused without the
  right `--erase`. The checksums of all 16 MiB were the same before and after.
- **An installation that was cut off can be repeated.** The programs were killed while the application was being written, and in another run stopped before the first sector
  of the boot loader. The board did not start either time, and a second run made a gateway of it.
- No defect was found that stops an installation, writes without permission or leaves a board that cannot be recovered. Five small ones were found:
  [below](#what-was-found).
- **Not through Home Assistant, and not on Linux.** Nothing here was started from a card or a button. See [Not done](#not-done).

## Setup

- Board: the ESP32-S3-DevKit N16R8 with the hardware address ending in 36bc, on a USB port of a Mac. It is not a Waveshare ESP32-S3-LCD-1.28.
  esptool reported an ESP32-S3 (QFN56) revision v0.2, a 40 MHz crystal and 8 MB of embedded PSRAM. It ran firmware 0.2.0-dev at the start.
- It was installed as the board `waveshare-esp32-s3-lcd-1.28`, the only one that can be chosen. The app checks the chip and the flash size, and both boards have the same.
- Software: the app at commit `cc8241d` (version 0.1.4, not on `main` at that time), unchanged. For the test that killed the programs a wrapper outside the repository started it.
- Files: those of the release `fw-v0.2.0`, downloaded with `gh`. All that `SHA256SUMS` names matched, and `check-factory` accepted the factory package. The command `new` has no download
  of its own.
- esptool 5.7.0 through `scripts/esptool_paced.py`, to erase the board and to read it back.
- No log is in the repository.

## Refusals

| State of the board | Command | Result |
|---|---|---|
| Runs gateway firmware 0.2.0-dev | `new`, `new --erase 36bc`, `examine` | status 1 after 0.1 s each: "this board already runs gateway firmware 0.2.0-dev. Nothing was changed." |
| Holds the rest of a killed installation | `new`, `new --erase 0000` | status 1 after 49.1 s each: the board "holds data but no firmware that can start, as after an unfinished installation" |

Before and after both groups the chip computed the MD5 of each of its 16 MiB: no difference.

## Three installations on an erased flash

Each round: `erase-flash`, a look whether anything answers (nothing did), `examine`, `new`, and the checks below.

| Step | Round 1 | Round 2 | Round 3 |
|---|---|---|---|
| `erase-flash`, all in all | 6.6 s | 3.7 s | 3.1 s |
| `examine`: "The board ...36bc is empty." | 48.6 s | 48.6 s | 48.6 s |
| `new`: "Firmware 0.2.0 is installed" | 82.6 s | 82.6 s | 82.6 s |
| Version afterwards | 0.2.0 | 0.2.0 | 0.2.0 |
| Energy scan of channels 11 to 26 | ran, 1.8 s | ran, 1.8 s | ran, 1.8 s |
| Listening on channel 18 for 30 s | 0 frames, 0 damaged on the serial link | the same | the same |

- Where the 82.6 s went in round 1, by the whole seconds of the log: 35 s asking the board for its version, which an empty one cannot answer; 13 s in the loader until the flash was known to be
  empty; 29 s blanking, writing and comparing; 6 s starting and testing the firmware.
- No confirmation was asked for, because the flash was empty.
- Read back with esptool: boot loader (15,056 octets), partition table (3,072) and application (249,312) were identical to the factory package. The gaps up to 0x60000 and MiB 1 to 15 were blank.
- `otadata` was read after the first start. It differed from the blank file of the package in 12 octets: sequence 1, state 2 and a checksum, which the boot loader fills in.
- 0 frames do not show that the receiver works. No frame was sent on purpose.
- After round 1 a normal `update` to the same version ran on top: 23.5 s, both slots then held 0.2.0, and slot 1 ran.

## Installations that were cut off

| How | What was on the flash | The next command | The repeated installation |
|---|---|---|---|
| App and flash process killed (SIGKILL) at 81,920 of the 158,519 compressed octets of the application | a part of the application; no boot loader, no partition table | `info` wrote nothing and said that the installation was not finished (81.0 s) | `new --erase 36bc`: 136.6 s, 0.2.0 installed |
| `--stop-at first_sector` | everything but the first 4,096 octets of the boot loader | – | `new --erase 36bc`: 181.6 s with the end of the earlier job, 0.2.0 installed |

- After both the digest of the flash was that of round 3.
- **With a blank first sector the chip's ROM starts nothing.** It printed `invalid header: 0xffffffff` again and again. The order of writing relies on this. A first sector of which only a part was
  written was not tried.
- The loader session of the first repetition, from its beginning: connected after 1.7 s, contents known after 13.5 s, 15 s blanking (11 s if everything is blank already), 4 s writing, 11 s
  comparing, 2 s for the boot loader.
- The board kept its power in both tests. This is not a test with a pulled cable or lost power.

## What was found

All are about the texts, the output and the time. The corrections were made after this test and **have not run on a board**, only in the tests with a simulated one.

| Found | Now |
|---|---|
| After a cut-off installation `info` first gave the right advice, then "The board does not answer. Unplug it, plug it in again and press Install." In the tests with a simulated board the app in Home Assistant did that, too, after **Read version from board** | The advice to repeat the installation stays until a firmware answers |
| With the right `--erase`, `new` printed "Nothing was changed. ... press "Erase board ...36bc" within 10 minutes" and then erased the board | It says that `--erase` was given and that it goes on |
| The texts on the command line named buttons and cards of Home Assistant | The texts of this job name commands and options there |
| About 30 s without any output while the board was erased and written | Each step is logged when it begins |
| With `--erase` the board is asked and examined twice, about 49 s more | Not changed: the second look makes sure that the chip and its contents are still those that were shown |

## Not done

- **Home Assistant.** Not the button **Install on a new board**, not the button that erases, not the question to the Supervisor about the Zigbee app, not the app's own download from GitHub on the way
  to a real board.
- **Linux**, and with it the app's container and Home Assistant OS. Whether the loader can be entered there on an empty flash is open.
- The check of the USB bridge: macOS does not tell the app its identification.
- A Waveshare ESP32-S3-LCD-1.28, and any other board than this one.
- Pulling the cable or losing power.
- A board with foreign firmware, or with gateway firmware that does not answer, as what is to be erased.
- Receiving or sending a frame after the installation, acknowledgements, a Zigbee device.
- Stock esptool.

## Reproduce

This erases the board. Set `P` and work in `host/gateway_firmware`, as in the [development guide](../DEVELOPMENT.md#a-new-board).

```sh
B=waveshare-esp32-s3-lcd-1.28
gh release download fw-v0.2.0 --dir <dir>
(cd <dir> && shasum -a 256 -c SHA256SUMS)
../../.venv/bin/python ../../scripts/esptool_paced.py -b 921600 -p $P erase-flash
../../.venv/bin/python -m gateway_firmware examine --port $P --board $B
../../.venv/bin/python -m gateway_firmware new --port $P --board $B --release-dir <dir>
../../.venv/bin/python -m gateway_firmware info --port $P
```
