# M6: first device paired through ZHA (2026-12-26, about 00:53 to 00:57 UTC)

**Result: a real Zigbee device joined a ZHA network whose only radio is the ESP32-S3 SDR, completed its
interview and reports values in Home Assistant.**

## Setup

- Board: Waveshare ESP32-S3-LCD-1.28 running `firmware/rcp` at commit `41b5467` (RCP reports
  `ESPHAZIGBEEGW/0.1.0`), plugged directly into the development Mac.
- Mac: `host/tools/serial_bridge.py $ESPPORT --baud 921600 --port 6638 --bind <mac-ip>`
  (paced writes; the Mac was on Wi-Fi, a link type Ziggurat does not officially support for the RCP).
- Home Assistant 2026.12.3, HA OS 18.5, Raspberry Pi 5. Ziggurat Zigbee Server app 0.5.1 with options
  `network_address: tcp://<mac-ip>:6638`, `baudrate: 921600`, `flow_control: none`, `log_level: debug`.
- ZHA added by manual entry: `ws://3ccd9485-ziggurat:9999`, radio type Ziggurat, recommended set-up
  (new network). ZHA chose channel 20, PAN ID 0xC1FC. Coordinator IEEE = the board's EUI-64.

## What happened

1. Ziggurat connected to the RCP, ran its energy scan, formed the network ("Zigbee stack initialized and running").
2. `zha.permit` for 254 s; the maintainer put a SONOFF SNZB-02D (battery temperature/humidity sensor with display)
   in pairing mode next to the board.
3. Within about 40 s ZHA listed the device: SONOFF SNZB-02D, EndDevice, short address 0x85DE, LQI 245,
   RSSI -65 dBm (uncalibrated scale), quirk `zhaquirks.sonoff.snzb02d` applied, 12 entities.
4. Values read back in Home Assistant: temperature 22.9 °C, humidity 63.7 %, battery 100 %, plus the
   configuration entities (comfort limits, offsets, display unit).

## What this proves, and what it does not

Proven on air, for the first time:
- a real device decodes frames transmitted by this firmware (beacons, association response, NWK/APS traffic);
- a real device accepts our MAC acknowledgements (association and the Data Request polling both depend on it);
- frame-pending handling and indirect delivery to a sleepy end device work with Ziggurat's source-match table;
- the whole chain ZHA -> Ziggurat -> TCP bridge -> UART -> SDR radio carries a join and a full interview.

Not shown:
- reliability over time (this was minutes, one device, half a metre away);
- loss rate: the visible Ziggurat log window (about 100 lines) held one "next hop did not ACK" warning;
- range, more devices, routers, a mains-powered device, behaviour after resets of either side;
- operation with the board on the Pi's own USB port (the Linux side of the CH343 write corruption is untested).

## Radio counters for the first session (read 00:58 with Ziggurat stopped)

rx_good 677, rx_bad_fcs 1, ack_sent 614, ack_late 0, ack_slack_min 92 us, tx_attempts 383 (tx_ok 262,
tx_no_ack 51, tx_cca_failure 10), cca_busy 206, rx_overruns 0, block_cycles_max 21916, Spinel frames 16874
with 0 HDLC errors. Receive and ACK timing are solid; the transmit side (unacknowledged attempts, and a busy
count that probably reflects the uncalibrated CCA threshold) is the first thing to examine in a soak test.

## Second device: mains-powered router (01:01 UTC)

After a Ziggurat stop/start (the network came back in 6 s), a SONOFF S60ZBTPG smart plug in pairing mode
joined 8 s after `zha.permit`: Router, short address 0xA00D, LQI 249, RSSI -58 dBm, quirk applied, 9 entities,
mains voltage read as 242.21 V. Four "next hop did not ACK" warnings occurred within 1.2 s during its join and
none in the following 40 s. Switching the plug from Home Assistant was not tested at that point.

Open at the time of writing: whether the battery sensor resumed reporting after the 3.5 minutes during which
the coordinator was stopped (one Data Request from it had been seen since the restart).
