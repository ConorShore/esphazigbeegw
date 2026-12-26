# 08 - Corrupted host-to-device data through the CH343P on macOS

Researched 2026-12-25. **No driver was installed, no USB traffic was captured and nothing new was run on the
board.** The measurements are those of `docs/measurements/M1-bringup.md`, problem 1.

Labels: **[measured]** (M1), **[source]** (read on the web or in this Mac's `ioreg`), **[inferred]**.

## Symptom [measured]

One `write()` of up to 320 bytes arrives intact; 512 bytes or more arrive with the right count and wrong
content (19 to 32 wrong of 512, first at offset 352 to 365; about 6 % of 2048). The picture is the same at
115200, 460800 and 921600 baud. Writes paced in 192-byte chunks are clean. Stock esptool fails 7 of 7 times.

This Mac: macOS 27.0.1 (26A434), CH343P `1A86:55D3`, bcdDevice 0x0445, full speed, device class CDC, one
configuration, bound to Apple's `AppleUSBACMData` (`com.apple.driver.usb.cdc.acm`) [source: `ioreg`].

## Likely cause

| Statement | Confidence |
|---|---|
| The fault is between the host application and the CH343P's UART output, not in our firmware. The ESP32 ROM loader (esptool) is hit too. | High [inferred] |
| A buffer of roughly 320 to 384 bytes is overrun or reused before it is sent. The first bad offset does not depend on the baud rate, i.e. on how fast the wire drains it: it fills over USB (12 Mbit/s) far faster than the UART empties it. | Medium [inferred] |
| It is the interaction of this chip (no hardware flow control here, CTS not wired) with Apple's generic CDC-ACM driver: WCH's own driver may configure or feed the chip differently. | Low [inferred]. Supported only by third-party reports below |
| It is in the chip itself (accepts USB packets when it should NAK), so every OS is affected. | Cannot be ruled out |
| USB hubs or cable. | Unlikely: it was seen with and without hubs; a USB transfer error would be retried, not delivered corrupted [inferred] |

Nothing found on the web describes exactly this (count right, content wrong, threshold near 350 bytes).

Related reports [source], none of them a confirmed diagnosis:
- Several people with WCH bridges on macOS could not flash with the built-in driver and could after installing
  WCH's: [esptool #908](https://github.com/espressif/esptool/issues/908) (the maintainer blames UART/driver
  problems), [PlatformIO thread](https://community.platformio.org/t/mac-upload-fails-to-dev-tty-usbmodem52d60049421/26229),
  [squix.org on CH9102](https://blog.squix.org/2021/08/ch9102-driver-issues-failed-to-write-to-target-ram.html).
  Their symptom is a failed upload, not a measured corruption.
- Other macOS 27 USB-serial regressions exist
  ([openQCM PR #8](https://github.com/openQCM/openqcm-next/pull/8),
  [esptool #1213](https://github.com/espressif/esptool/issues/1213)) but they are different (lost or held data
  towards the host; native USB). Whether this fault is new in macOS 27 is unknown.
- A third-party CH343P test found some baud rates broken on this same bcdDevice
  ([leeebo/ch343ser_linux](https://github.com/leeebo/ch343ser_linux)); ours are not among them.

## WCH's macOS driver

[source] [WCHSoftGroup/ch34xser_macos](https://github.com/WCHSoftGroup/ch34xser_macos) (README and issues;
CH343 is listed as supported):

- **What it changes:** a vendor driver takes the device instead of Apple's CDC-ACM driver. The node becomes
  `/dev/cu.wchusbserial*` (some users report `usbserial-*`). Our scripts and `ESPPORT` would need that name.
- **Two forms.** macOS 11 and later: an app, `CH34xVCPDriver`, that activates a DriverKit extension
  (`cn.wch.CH34xVCPDriver.dext`) when you press "Install". The older package also carries kernel extensions.
- **Approval is needed:** System Settings, General, Login Items & Extensions, Driver Extensions (admin
  rights), possibly a restart. No reduced-security boot setting is mentioned for the DriverKit form.
- **Which download:** users in [issue #27](https://github.com/WCHSoftGroup/ch34xser_macos/issues/27) report
  that the DMG from GitHub works where the package does not. The Homebrew cask
  `wch-ch34x-usb-serial-driver` (2.1) installs the package, names a kernel extension and requires Rosetta 2
  [source: cask file]; do not use it.
- **Reliability:** the issue list has many Sequoia/Tahoe installation failures, including
  "Cannot install on osx 26" (#47). Nothing there mentions macOS 27 or data corruption.
- **Uninstall:** move the app to the Trash and restart.

## Is Linux (the Home Assistant host) affected?

**No symptom seen in one session; the test below has not been run.** [M9](../measurements/M9-on-the-pi.md#serial-link)
(2026-12-26): the board on a Raspberry Pi 5 with Home Assistant OS, driver `cdc_acm`, 921600 baud, opened by Ziggurat without
pacing. The host log of about 12 minutes, with a load test and a firmware update of a Zigbee device, shows no time-out, parse
error or unexpected reset. Limits: the size of the bursts written is not known, so it is not shown that they passed the
roughly 320 bytes at which macOS fails, and the board's `hdlc_errors` counter could not be read.

Written before that: Linux uses its own `cdc_acm` driver (or WCH's optional `ch343ser_linux`), so a fault
in Apple's driver would not carry over, but a fault in the chip would. CH343 boards are widely flashed from
Linux without pacing [inferred from general experience; no source checked], which suggests it is not
affected. Do not rely on that.

Test on the HA machine or any Linux box with the board plugged in and the bring-up firmware flashed:

```sh
python3 scripts/uart_rxtest.py --bauds 115200,460800,921600 --sizes 320,512,1024,2048 --repeat 10
# with ESPPORT=/dev/serial/by-id/usb-1a86_USB_Single_Serial_XXXX-if00
```

(On HA OS itself Python and the port are not readily available; a Linux PC or Raspberry Pi is easier.)
With the RCP firmware instead, `host/tools/spinel_probe.py PORT soak -t 120` is the equivalent check: it
sends 256-byte table writes several at a time and counts damaged frames at both ends.

## Recommendation

1. **Now, on this Mac:** keep Apple's driver and pace. esptool through `scripts/esptool_paced.py`; everything
   else through `host/tools/serial_bridge.py`. Cost: about 1 ms extra per 192-byte chunk, host-to-device only.
2. **Before any Linux or HA use:** run the test above. If clean, no bridge is needed there.
3. **Only if direct serial access on the Mac matters:** install WCH's DriverKit app (the machine owner's decision: it
   is third-party system software) and rerun `uart_rxtest.py` on the new node. Success is not guaranteed.
4. **In the firmware/protocol:** keep rejecting frames with a bad HDLC CRC and count them; corruption then
   shows as `hdlc_errors`, not as wrong behaviour.
5. If Linux is affected too, the chip is at fault: keep the pacing bridge next to the host stack
   (Zigbee2MQTT and Ziggurat both accept `tcp://`), or put a different UART bridge on UART0.
