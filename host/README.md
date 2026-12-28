# Host side: Zigbee2MQTT with the `zoh` adapter

The board is only an 802.15.4 radio (a Spinel RCP). The Zigbee network (keys, devices, routing)
lives here on the host, in Zigbee2MQTT's `zoh` adapter (zigbee-on-host). Both zoh and Zigbee2MQTT
describe it as young software: use a test network first.

This page covers the Zigbee2MQTT route. For ZHA, the route on which real devices have been joined, see
[`ziggurat/README.md`](ziggurat/README.md). Building and flashing: [`docs/DEVELOPMENT.md`](../docs/DEVELOPMENT.md).

**Status (2026-12-26):**

- On the board, Zigbee2MQTT 2.14.4 with zoh starts, forms a network and stops cleanly, and the sniffer runs: 6 of 6 checks of
  `smoke.mjs --rcp`, directly on the serial port and through the serial bridge
  ([M4b](../docs/measurements/M4b-rcp-on-air.md#host-stack)).
- **Not done on the S3 board: joining a device through Zigbee2MQTT**, a long run with it, and the Home Assistant steps below.
  With the original ESP32 as radio one device has joined this way
  ([M16](../docs/measurements/M16-esp32-rcp.md#first-device-paired-2026-12-28-evening)).

**Radio warning.** Starting a network makes the board transmit. The radio path is uncalibrated and has had no RF compliance
testing. Choose a channel you may use (`advanced.channel`, default 25) and leave the power setting low.

## Install (macOS)

```sh
brew install node@24
node --version                           # check which node your shell now gets, see below
cd host/z2m
PATH=/opt/homebrew/opt/node@24/bin:$PATH npm ci
```

npm may warn that install scripts were not run. None is needed here: serialport ships prebuilt
binaries, and `unix-dgram` is optional (syslog only).

`node@24` is a keg-only formula, but check anyway: on the Mac used for development, Homebrew did link
it into `/opt/homebrew/bin`. A shell that searches that folder before your usual Node (there, a
`bash` login shell) then gets Node 24 by default; `zsh` still got the old one. `brew unlink node@24`
undoes the link, and the scripts here do not need it.

Node 24 is required: Zigbee2MQTT 2.14.4 does not accept newer releases such as 26.8. The scripts
use `/opt/homebrew/opt/node@24/bin`; set `NODE_DIR` to use another location.

The packages are pinned in `package.json` and `package-lock.json`. Dependabot raises them, and the pipeline runs the test
below with the new ones ([how](../docs/DEVELOPMENT.md#updates-of-what-the-project-pins)).

## Test without hardware

```sh
cd host/z2m
/opt/homebrew/opt/node@24/bin/node smoke.mjs
```

This starts a fake RCP and a private MQTT broker on random ports, takes Zigbee2MQTT through
start-up and shutdown, then runs the sniffer. The fake answers Spinel only: it has no radio, no MAC
timing and no devices, so passing says nothing about the firmware.

## Run with the board

1. Flash the RCP firmware and close any serial monitor.
2. On macOS start the [serial bridge](#macos-pace-writes-with-the-serial-bridge), then, from the repository root:
   `Z2M_DATA=host/z2m-data RCP_PORT=tcp://127.0.0.1:6638 host/z2m/run-z2m.sh`.
   Where direct serial access is reliable: `RCP_PORT=/dev/serial/by-id/... host/z2m/run-z2m.sh` (untested on Linux with
   Zigbee2MQTT; Ziggurat used the port directly there without a symptom, [M9](../docs/measurements/M9-on-the-pi.md#serial-link)).
   Set `RCP_PORT` on the first run: the port in the template is not yours. It is then saved in the configuration.
3. Open <http://127.0.0.1:8080>, enable "Permit join", then pair a device close to the board.

The first run creates `host/z2m-data/` (gitignored): `configuration.yaml` with a random network key
and PAN ID, `zoh_config.json` with a unique coordinator EUI64, and later `zoh.save` (network state)
and `database.db` (devices). **Back this folder up.** Losing it means pairing every device again;
there is no `coordinator_backup.json` with zoh.

If nothing listens on `127.0.0.1:1883`, the script starts the bundled broker (`broker.mjs`:
loopback only, no password, nothing retained across restarts). For a real broker on the same computer,
install it yourself (`brew install mosquitto && brew services start mosquitto`), or point at another
one with `MQTT_SERVER=mqtt://host:1883 ./run-z2m.sh` (this is saved into the configuration; add
`user`/`password` under `mqtt:` if needed).

Board-specific traps (DTR/RTS, XON/XOFF, reset on port open) are described at the top of
`z2m/configuration.example.yaml`. If 921600 baud proves unreliable, set both the firmware and
`serial.baudrate` to 460800.

## Simulator or network bridge (tcp://)

```sh
RCP_PORT=tcp://127.0.0.1:PORT ./run-z2m.sh     # data in host/z2m-data/tcp
node smoke.mjs --rcp tcp://127.0.0.1:PORT      # temporary data, deleted afterwards
node zoh-sniff.mjs tcp://127.0.0.1:PORT 25
```

Use this with the simulator [`tests/host/rcp_sim`](../tests/host/rcp_sim/README.md) or with the serial bridge. `smoke.mjs --rcp` also
accepts a serial device.

`RCP_PORT` is written into that data folder's `configuration.yaml`. With a `tcp://` value the data
folder defaults to `z2m-data/tcp`, so test runs cannot touch the real network. To move the **real**
network to a Wi-Fi/Ethernet serial bridge, keep its folder:
`Z2M_DATA=../z2m-data RCP_PORT=tcp://<bridge-ip>:6638 ./run-z2m.sh`.

## macOS: pace writes with the serial bridge

On macOS, host-to-device data through the board's USB-UART is corrupted when more than about 320
bytes are queued (`docs/research/08-ch343-macos-corruption.md`). Instead of the serial port, give
Zigbee2MQTT, Ziggurat or `spinel_probe.py` the bridge's TCP address:

```sh
.venv/bin/python host/tools/serial_bridge.py /dev/cu.usbmodemXXXX --baud 921600 --port 6638
RCP_PORT=tcp://127.0.0.1:6638 host/z2m/run-z2m.sh      # second terminal
```

`--baud` must match the firmware. It serves one client at a time, on 127.0.0.1 unless `--bind` names another address, leaves DTR/RTS
alone, and prints byte counts on exit; if the serial port fails it exits with status 1. With a
`tcp://` port the Z2M data folder defaults to `z2m-data/tcp`; for the real network set `Z2M_DATA`
as described above.

**`--bind <mac-ip>` exposes the board, without authentication or encryption, to everyone who can reach that address.** Use it only on a
trusted network, for a Zigbee host on another machine.

The bridge carried the 8 h 17 min run in [M7](../docs/measurements/M7-soak.md) on one connection. Its tests need no board:
`.venv/bin/python -m pytest host/tools/test_serial_bridge.py`.

## Sniffer: exercise the RCP without Zigbee2MQTT

```sh
cd host/z2m
N=/opt/homebrew/opt/node@24/bin/node
$N zoh-sniff.mjs /dev/cu.usbmodemXXXX 25                  # print frames
$N zoh-sniff.mjs /dev/cu.usbmodemXXXX 25 -w air.pcap      # also save for Wireshark
$N zoh-sniff.mjs /dev/cu.usbmodemXXXX 25 -w - | wireshark -k -i -
```

It uses zigbee-on-host's `OTRCPDriver` sniffer calls and the same transport as Zigbee2MQTT. It
prints whether each frame's FCS is correct. The pcap uses link type 802.15.4 TAP (channel and
RSSI included). To decrypt Zigbee traffic, add your network key in Wireshark under Preferences,
Protocols, ZigBee. A sniffer also hears networks that are not yours: do not publish such captures. `-h` is not implemented; run without arguments for usage.

## Connecting Home Assistant

Home Assistant never talks to the board. It talks MQTT to the broker, and Zigbee2MQTT publishes
MQTT discovery messages (`homeassistant.enabled: true`).

### A. Zigbee2MQTT on a Mac, Home Assistant elsewhere

Not tried yet.

Use the broker Home Assistant already uses (on HA OS, the Mosquitto broker app/add-on; create a
Home Assistant user for MQTT). Then:

1. Home Assistant: add the **MQTT** integration (Settings, Devices & services).
2. Here: stop Z2M, set `mqtt.server: mqtt://<ha-host>:1883`, `user` and `password` in
   `host/z2m-data/configuration.yaml`, then start it again as above.

Devices appear in Home Assistant by themselves. The bundled broker is not reachable from other
machines, by design.

### B. Everything on HA OS

These steps have not been tried on Home Assistant; the board itself has run there with ZHA
([M9](../docs/measurements/M9-on-the-pi.md)). They were checked against the Zigbee2MQTT app's
`config.json` and start script (version 2.14.4-1, 2026-12-25).

1. Install the **Mosquitto broker** app (add-on) and add the **MQTT** integration.
2. Add the repository `https://github.com/zigbee2mqtt/hassio-zigbee2mqtt` to the app store and
   install **Zigbee2MQTT**. Do not start it yet.
3. Plug the board into the Home Assistant machine. Find its `/dev/serial/by-id/...` path under
   Settings, System, Hardware.
4. **Leave the `serial` options on the app's Configuration tab empty.** Their `adapter` list does not
   include `zoh`, so the app rejects it there. Set the serial port in
   `zigbee2mqtt/configuration.yaml` inside the Home Assistant configuration folder (the app's
   default `data_path`, `/config/zigbee2mqtt`), using the File editor or Samba app. For a new network:

```yaml
version: 5
serial:
  port: /dev/serial/by-id/usb-1a86_...     # or tcp://<bridge-ip>:6638
  adapter: zoh
  baudrate: 921600
  rtscts: false
advanced:
  channel: 25
  network_key: GENERATE
  pan_id: GENERATE
  ext_pan_id: GENERATE
```

5. Next to it, create `zoh_config.json` with a coordinator address of your own (otherwise every zoh
   install uses the same one): `{"eui64": "0x02.............."}`, 16 hex digits starting `02`.
6. Start the app. The MQTT server and login come from the Mosquitto app, and the app sets up the
   frontend itself. If the first start times out (trap 3 in `z2m/configuration.example.yaml`), start
   it again.

To move a network created on your computer instead, stop Zigbee2MQTT in both places and, before the
app's first start, copy **all** of `configuration.yaml`, `zoh.save`, `zoh_config.json` and
`database.db` from `host/z2m-data/` into that folder. Then edit the copied `configuration.yaml`:

- change `serial.port` to the path on the Home Assistant machine;
- delete `frontend.host` and `frontend.port` (`127.0.0.1` would make the app's web UI unreachable);
- delete `mqtt.server`, `user` and `password`, so that the Mosquitto app's values are used.

Keep the network key and both PAN IDs exactly as they are: if they differ from `zoh.save`, zoh
discards the saved network.

Docker Desktop on macOS cannot normally pass a USB serial port into a container, so run
Zigbee2MQTT natively on a Mac.

ZHA uses a different route (Ziggurat server); see `docs/research/04-ha-integration.md` section 9.
Build, run and configuration steps for it: [`ziggurat/README.md`](ziggurat/README.md).
