# M18: release 0.2.0 on a spare board (2026-12-29)

**Corrected on 2026-12-29:** this note first called the board under test a Waveshare ESP32-S3-LCD-1.28. It is an ESP32-S3-DevKit N16R8, and so is
the peer. The results are unchanged. They show that the released image, unmodified, runs on a board other than the Waveshare one.

## Summary

- **The first full release, 0.2.0, was installed on a spare board with the command line update tool**, from the files of the GitHub release and
  with the release's manifest. The pre-release 0.2.0-rc.2, built from the same commit, was installed in the same way just before it.
- **With 0.2.0-rc.2 on the board, 20 of 20 frames arrived in each direction** between it and a second board. No radio test with 0.2.0 itself is
  recorded.
- It is a short check that the release installs, starts, sends and receives. It says nothing about acknowledgements, range or a longer run.
- Not through Home Assistant, and with no Zigbee device. See [Not done](#not-done).

## The releases

| | 0.2.0-rc.2 | 0.2.0 |
|---|---|---|
| Kind | pre-release | full release, the first |
| Published (UTC) | 13:58 | 14:05 |
| Release workflow | [run 52535348333](https://github.com/ConorShore/esphazigbeegw/actions/runs/52535348333) | [run 52536661985](https://github.com/ConorShore/esphazigbeegw/actions/runs/52536661985) |
| Commit | `5a16cfe` | `5a16cfe` |
| Files | 12 | 12 |
| Application image | 249,312 octets, SHA-256 `0220e71a221d6d76...` | 249,312 octets, SHA-256 `6e62d75eed4e870a...` |

- Both were built with ESP-IDF v6.1.1.
- All 11 files that `SHA256SUMS` of 0.2.0 names matched after the download, and so did those of 0.2.0-rc.2.
- These are the first releases with [bills of materials](../DEVELOPMENT.md#bills-of-materials), in CycloneDX 1.6: one for the firmware, with 64
  components, and two for the update app (0.1.3), one for each architecture.

## Setup

- Board under test: an ESP32-S3-DevKit N16R8 (hardware address ending in 668c) on a USB port of a Mac, with firmware 0.2.0-dev at
  the start.
- Peer: a second ESP32-S3-DevKit N16R8 (address ending in 36bc) with firmware 0.2.0-dev.
- Both boards: ESP32-S3 (QFN56) revision v0.2, 40 MHz crystal, 8 MB embedded PSRAM (the firmware does not use it), 16 MB quad flash at 3.3 V
  (manufacturer 68, device 4018), a USB-UART bridge of the CH343 family (`1A86:55D3`). The tool entered the loader through the bridge's DTR and
  RTS lines; no button was pressed.
- Tool: `python -m gateway_firmware update` with `--manifest`, on the downloaded files.
- Not recorded: the distance between the boards, the commit of the two 0.2.0-dev builds, and how the frames were sent and counted. No log is in
  the repository.

## Results

In the order of the test. One run of each step is recorded.

| Step | Result |
|---|---|
| Update from 0.2.0-dev to 0.2.0-rc.2 | updated, about 25 s from "preparing" to "Updated". The board then reported `ESPHAZIGBEEGW/0.2.0-rc.2` |
| Energy scan with 0.2.0-rc.2 | ran |
| Listen on channel 18 for 60 s | 0 frames |
| 20 short broadcast data frames from the updated board to the peer, channel 18 | 20 of 20 received |
| 20 the other way | 20 of 20 received by the updated board, at about -57 dBm (uncalibrated) |
| Update from 0.2.0-rc.2 to 0.2.0 | updated. The board then reported `ESPHAZIGBEEGW/0.2.0`. The time was not recorded |

- The listen without a frame does not show that the receiver works. The 20 frames from the peer do.
- Broadcast frames are not acknowledged, so no acknowledgement was tested in either direction.
- This was the first run on hardware of the correction in `board_log.c` ([M12](M12-fuzzing.md)). The firmware ran with it. The case that it
  corrects, a nearly full log without a line end, was not provoked on the board.

## Not done

- **The update through Home Assistant**, on the Home Assistant host, for this release. The last one there was to 0.2.0-rc.1
  ([M10](M10-firmware-update.md#on-the-home-assistant-host-release-020-rc1)).
- The timing of acknowledgements (the ACK self-test) on this image.
- Joining a Zigbee device.
- Pulling the cable or losing power during an update.
- A radio test with 0.2.0 itself: none is recorded. It has the same source as 0.2.0-rc.2 and differs in version and build date.
- Writing the release's factory package over a cable: not recorded either.

## Reproduce

```
gh release download fw-v0.2.0 --dir <dir>
(cd <dir> && shasum -a 256 -c SHA256SUMS)
cd host/gateway_firmware
python -m gateway_firmware update --port $ESPPORT --manifest <dir>/esphazigbeegw-manifest.json --file <dir>/esphazigbeegw-rcp-0.2.0.bin
python -m gateway_firmware info   --port $ESPPORT
```

These commands write the flash of the board and transmit nothing. To send and receive frames there is `host/tools/spinel_probe.py`; read
[Safety and legal](../../README.md#safety-and-legal) before you transmit.
