# M9: the board on the Home Assistant host (2026-12-26)

## Summary

- The board was moved from the development Mac to a USB port of the Raspberry Pi 5 that runs Home Assistant OS.
  Ziggurat opened the port directly, the network came back without re-pairing, and the Mac is no longer involved.
- **Linux serial link:** no sign of trouble in the host log at 921600 baud without the pacing bridge that macOS needs.
- **A Zigbee firmware update of the plug went through the gateway** (0x00001002 to 0x00002103, about 8 minutes).
- **Clean load test:** 3,500 of 3,500 reads answered at 14.8 per second; 2 of 3,510 transmit requests failed for lack
  of an ACK; the plug repeated 64 of 3,534 frames (1.8 %), within the range of three desk
  runs (1.54 to 1.85 %; `M8-missed-acks.md` gives two of them, the third is its retry-gap run, 335 of 21,750).
- **The plug's 104 ms rhythm is still there after its update**, and it can be seen from the host's log alone.
- Not measured here: distance and placement, and anything that needs the board's own counters, which cannot be read
  while Ziggurat holds the port.

## Setup

- Product image with the 1.5 ms retry gap (rcp.bin sha1 279e817a...), flashed on the Mac beforehand.
- Raspberry Pi 5 on Ethernet, its own Wi-Fi off; the board is the only USB device. Linux sees it as `/dev/ttyACM0`
  (driver `cdc_acm`); the Ziggurat app's `device` option was set to
  `/dev/serial/by-id/usb-1a86_USB_Single_Serial_XXXXXXXXXX-if00`.
- Ziggurat 0.5.1: that device, 921600 baud, flow control `none`, log level `debug`. `network_address` removed.
- Peers as before: SONOFF S60ZBTPG plug and, as its child, a SONOFF SNZB-02D sensor. Their distance from the board in
  its new place was not recorded.

## Start

Ziggurat began to open the port at 13:01:34.925 UTC. The radio announced a reset 8 ms later and the stack was running
26 ms after that. The announcement reads "power on", but the firmware also sends that in answer to a host's request to
reset the Spinel stack, and 8 ms is too short for the chip to start. So opening the port apparently did not reset the
chip, and it did not leave it in the boot loader (the board's reset and boot pins hang on the serial chip's DTR and
RTS lines, `research/03-waveshare-board.md`). The plug's address was mapped within 2 s; the sensor was first heard at
13:06:32. Nothing had to be paired again: the network lives in the host stack.

## Firmware update of the plug, with a load test on top

An over-the-air update of the plug was started from Home Assistant at about 13:01 and finished by 13:09:29, when Home
Assistant showed 0x00002103 as installed; the plug had restarted. From 13:01:50 to 13:06:46 the read load of M8 ran at
the same time, so the two competed for the radio and neither is a clean measurement:

| Window | Transmit requests | Failed for lack of an ACK | Refused, channel busy | Frames from the plug | Repeats |
|---|---|---|---|---|---|
| Update and load together (13:01:50 to 13:06:46) | 4,085 | 90 | 16 | 5,942 | 303 |
| Update without the load (13:07 and 13:08) | 1,439 | 103 | 4 | 3,003 | 272 |

The second window is not quite the update alone: the two switch commands below, and perhaps some of 40 slower test
reads, fall in it. All 2,477 reads of the load were answered in the end, presumably after retries by higher layers, at
a rate that fell from 14 to 7 per second. The plug switched off and on on command during the update (96 and 123 ms,
read-back correct). Forty reads spaced 100 ms apart, made while the update was still running, were all answered, with
a median of 77 ms, but one took 5.07 s. The host stack twice reported that the plug had stopped communicating (13:05:15
and 13:09:21, the second at its restart), and in the minute of the restart 20 of 49 requests failed. The losses in the
second window are high (103 of 1,439 requests, 7 %). Whether that is the plug
being busy writing its flash, the pattern of the update traffic, or the link, was not separated. After the restart the
plug's relay was off, as its power-on setting says.

## Clean load test (13:10:00 to 13:13:56)

Same load, nothing else running, plug on its new firmware:

| | On the Pi | On the desk (M8) |
|---|---|---|
| Reads answered | 3,500 of 3,500, 14.8 per second | 2,500 of 2,500, 14.8 per second (product check) |
| Transmit requests failed for lack of an ACK | 2 of 3,510 | 0 of 5,062 frames (product check) |
| Refused, channel busy | 1 | not recorded |
| Plug's frames repeated | 64 of 3,534 = 1.8 % | 1.54 to 1.85 % of ACKs to first copies, three runs |

Over the session the plug read -79 to -87 dBm and the sensor -81 to -82 dBm on the board's uncalibrated scale, against
-77 dBm for the plug at 0.5 m; link quality 239 to 255. Two things changed against the desk at once, the place and the
plug's firmware, so a difference could not have been assigned to either. None was detected in losses or repeats: 2
failures in 3,510 against 0 in 5,062 is not significant (p about 0.17). With so few failures a small difference would
not show.

## Rhythms seen from the host log

Ziggurat's debug log has a microsecond time stamp per event. Folding those times as in M8 (Rayleigh statistic z; a z
of about 14 has a chance of 1 % for the periods searched, 50 to 500 ms):

| Events in the clean test | n | Best period | z |
|---|---|---|---|
| Frames of the plug that were then repeated | 64 | 103.739 ms | 34.5 |
| Exchanges 1.1 to 6 ms slower than the median (16.6 ms from request to response) | 653 | 102.40 ms | 72.5 |
| The same, near the plug's period | 653 | 103.74 ms | 21.9 |
| Exchanges more than 6 ms slower than the median | 75 | 102.41 ms | 24.1 |
| The requests themselves, at either period | 3,510 | | at most 0.7 |
| The repeats near 102.4 ms | 64 | | at most 4.7 |

The two delay classes were chosen after looking at the distribution of delays, not beforehand.

- The plug's rhythm of M8 is still there with firmware 0x00002103, at 103.74 ms by the Pi's clock. After the power cut
  in M8 the board's clock had given 103.78 to 103.85 ms and falling.
- 102.40 ms is the beacon interval of Wi-Fi (100 time units of 1.024 ms). On the Pi some exchanges are delayed on
  that rhythm. Waiting for a clear channel near an access point could look like this, but the cause was not tested and
  no access point was identified. The repeats show no clear sign of this rhythm.
- So under generated traffic the plug's rhythm can be found from the log alone. Whether that also works under natural
  traffic was not tried.

## Serial link

The log of the whole session shows no time-out, parse error or unexpected reset; the only reset announced is the one at
start. On macOS the corruption appeared when more than about 320 bytes were in flight
(`research/08-ch343-macos-corruption.md`); how large the bursts were here is not known, and the
board's `hdlc_errors` counter could not be read, so this is "no symptom", not a measured zero.

## Open

- Distance and placement were not varied or recorded.
- The board's counters are out of reach on the Pi. Ziggurat prints only that it ignored a debug message, not its
  text; a way to read the firmware's diagnostic lines there would restore them.
- Updating the board's own firmware still means carrying it back to the development machine (`PLAN.md`).
- A long run under natural traffic on the Pi, and the losses during an update of a peer.
- Forming a network or joining a device with the board on the Pi was not tried; both devices had been paired before.
