# Status and known limits

What has been tested, with which result, and what is known not to work. The measurement notes behind each statement are listed in the
[developer guide, section 12](DEVELOPMENT.md#12-measurements). Getting started: [README](../README.md).

## Status

The results with Zigbee devices come from one kind of board, the Waveshare ESP32-S3-LCD-1.28, except for the original ESP32 in the last row. The
paired devices were about half a metre away, except in the run on the Home Assistant machine, where the distance was not recorded.

| Area | State |
|---|---|
| ZHA with Ziggurat | Works. Two devices paired: a SONOFF SNZB-02D temperature/humidity sensor (battery) and a SONOFF S60ZBTPG smart plug (mains, router) |
| Zigbee2MQTT with `zoh` | Starts and forms a network on the board. No device has been paired this way |
| Soak test | 8 h 17 min with ZHA; no failed frames, details below |
| Longer runs, more devices, range | Not tested |
| Firmware update from Home Assistant | Works. The installed app made one update on a Raspberry Pi 5, to the pre-release 0.2.0-rc.1, and many on a spare board from a Mac ([M10](measurements/M10-firmware-update.md)). The first full release, 0.2.0, was installed on an ESP32-S3-DevKit N16R8 with the command line tool ([M18](measurements/M18-release-0.2.0.md)), and then the signed pre-release 0.3.0-rc.1 in the same way ([M20](measurements/M20-first-signed-release.md)); neither yet through Home Assistant. No cable-pull or power-loss test; see the [app's documentation](../host/gateway_firmware/DOCS.md) |
| First installation with the update app | The command line tool installed release 0.2.0 on an erased ESP32-S3-DevKit N16R8 from a Mac, three times in the same way, and again after installations that were cut off ([M19](measurements/M19-new-board.md)). The button in Home Assistant has run only against a simulated board. Not tested: Linux, a Home Assistant machine, a Waveshare board, lost power |
| Signature check of the update app | Since app version 0.1.5. The first signed release is the pre-release 0.3.0-rc.1. From a Mac the command line tool installed it on an ESP32-S3-DevKit N16R8 and refused four altered copies ([M20](measurements/M20-first-signed-release.md)). The app installs 0.2.0, whose contents it knows, and every release with a valid signature by a key that it lists. Pre-releases are offered only with **Offer test versions** on, so without it 0.2.0 stays the newest on offer until there is a full signed release. Not tested: a signed release through Home Assistant, a board on Linux, a change of the key ([how it works](DEVELOPMENT.md#the-release-key)) |
| Board plugged directly into the Home Assistant machine | Works with ZHA and Ziggurat on a Raspberry Pi 5. [Observed for about 12 minutes](measurements/M9-on-the-pi.md), including a firmware update of the plug. Not tested with Zigbee2MQTT. In all earlier runs the board was attached to a Mac, which passed the serial link on over TCP |
| Other ESP32-S3 boards | The released firmware runs unchanged on the ESP32-S3-DevKit N16R8, a generic development board with 16 MB of flash and a CH343-family bridge. Two have been used: updates with the command line tool, an energy scan, 20 of 20 frames each way between them ([M18](measurements/M18-release-0.2.0.md)), and the timing of acknowledgements on one ([M13](measurements/M13-compiler-warnings.md#on-a-board-2026-12-28)). Not tested on them: a Zigbee device, a Home Assistant machine, an update from the card, range. [What a board needs](HOME-ASSISTANT.md#supported-boards-and-minimum-requirements) |
| Other chips | The original ESP32 (ESP32-DevKitC-V4) receives: a bring-up firmware demodulated Zigbee frames of other networks continuously, with no lost samples. It also transmits: not through sample playback, which does not reach its converter, but by stepping the vendor's tone generator once per chip. At the lowest gain an ESP32-S3 with the gateway firmware received 497 of 500 of its frames and counted 1,185 of 1,200 acknowledgements. The gateway firmware now runs on it too, with a radio driver of its own: against an ESP32-S3 as peer, 994 and 992 of 1,000 frames were acknowledged in the two directions. One Zigbee device has joined it through Zigbee2MQTT and was still delivering its events three hours later. One channel, one device, half a metre ([M16](measurements/M16-esp32-rcp.md)). The update app updates this board too, chosen by what the board reports; it is not in releases ([M17](measurements/M17-esp32-update.md)). Earlier work ([M15](measurements/M15-esp32-bringup.md), [design](research/10-esp32-port-design.md)) |

Main numbers from the [overnight soak](measurements/M7-soak.md):

- 0 warnings and 0 errors in the Ziggurat log, and none of the 7 entities checked became
  unavailable in Home Assistant.
- 0 late acknowledgements out of 3,859 sent since the board booted. The smallest margin before the
  192 us deadline was 92 us, as measured by the firmware rather than on air.
- 31 of the frames received since the first pairing session (0.31 %) had a bad checksum. No samples were lost.
- 54 transmit retries in 3,933 frames (1.4 %) over the same period. Four frames failed for lack of an acknowledgement,
  all while the plug was joining, before the soak window.

The sensor had moved to the plug as its parent before the soak began. The soak therefore covers the link
between the board and the plug, not a direct link to a sleepy battery device. The
[first pairing](measurements/M6-zha-first-pairing.md), which was direct, lasted minutes.

### Known limits

- **USB only, and a host is required.** The board is only a radio; it does nothing without a Zigbee
  stack running elsewhere.
- **No Wi-Fi alongside Zigbee.** There is one radio. In [tests](measurements/M2-wifi-coexistence.md),
  using Wi-Fi on an independent channel left Zigbee deaf for 8 to 21 ms per Wi-Fi beacon and 35 to 116 ms
  per scan slot. The RCP firmware does not use Wi-Fi networking.
- **Transmit power and RSSI are uncalibrated.** The dBm values shown to the host are estimates, and the
  clear-channel threshold depends on them.
- **Some acknowledgements seem to be missed.** In the soak the plug repeated about 2.6 % of its unicast
  frames although the board had acknowledged them. No data was lost. In
  [later tests](measurements/M8-missed-acks.md) with generated traffic, most misses fell in a short slot
  that recurs every 104 ms, and changing the acknowledgement's timing or lowering its power did not help.
  The plug is the source: when it was power-cycled during a run the rhythm changed while the board ran on.
  What the plug does then is not known; it still does it
  [after a firmware update](measurements/M9-on-the-pi.md#rhythms-seen-from-the-host-log). One change did help: waiting 1.5 ms before a retry cut failed second
  attempts from 15 % to 3 %, and is now the default.
- **macOS serial corruption.** On the development Mac, host-to-board writes of 512 bytes or more
  can arrive damaged, while writes up to 320 bytes were clean. Flashing and normal use there go through tools
  that pace the writes. On Linux (Home Assistant OS) the board ran without them and showed [no symptom](measurements/M9-on-the-pi.md#serial-link),
  but no dedicated corruption test was run there. See the [notes](research/08-ch343-macos-corruption.md).
- **Not implemented:** the LCD, and firmware updates over the Spinel link. Updates go through a Home Assistant app that uses
  the chip's own serial boot loader instead; see the [app's documentation](../host/gateway_firmware/DOCS.md).
