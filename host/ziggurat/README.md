# Home Assistant with ZHA: the Ziggurat route

```mermaid
flowchart LR
    zha["ZHA"] -- "ws://" --> zig["Ziggurat server<br/>Zigbee stack, Rust"]
    zig -- "Spinel over HDLC" --> board["Board (RCP)<br/>UART0 through the CH343P"]
```

For the usual arrangement, with the board plugged into the Home Assistant machine, follow the
[Home Assistant guide](../../docs/HOME-ASSISTANT.md). This page has the other arrangements and what Ziggurat requires of the firmware.

ZHA cannot use the board directly: selecting the serial port in ZHA with radio type Ziggurat expects
Ziggurat *inside* the firmware, which ours does not have. The server must run somewhere.

**Status (2026-12-26): works** in the arrangements of sections A and C below. In A, a SONOFF SNZB-02D sensor and a SONOFF S60ZBTPG plug
joined through ZHA ([M6](../../docs/measurements/M6-zha-first-pairing.md)), followed by a run of 8 h 17 min
([M7](../../docs/measurements/M7-soak.md)). The board then moved to the Home Assistant machine, C, and the same network went on
there ([M9](../../docs/measurements/M9-on-the-pi.md)). C needs no bridge but has been observed only briefly; A is for a
board that must stay on another machine.

| Arrangement | State |
|---|---|
| A. Board on a Mac behind the serial bridge, Ziggurat app on Home Assistant OS | Used in M6 and M7: Home Assistant 2026.12.3, HA OS 18.5, Raspberry Pi 5, app 0.5.1 |
| B. Ziggurat built and run on your own computer | Untested |
| C. Board plugged into the Home Assistant machine, Ziggurat app there | Used in M9: Raspberry Pi 5, app 0.5.1, observed for about 12 minutes |

Ziggurat calls itself beta and its app "experimental". The requirements table at the end comes from reading
[zigpy/ziggurat](https://github.com/zigpy/ziggurat) `b7a6a29`,
[zigpy/zigpy-ziggurat](https://github.com/zigpy/zigpy-ziggurat) `df7c136` and
[zigpy/addons](https://github.com/zigpy/addons) `ziggurat/` 0.5.1 on 2026-12-25. The app builds Ziggurat `81ec8c0`, not the
commit read here.

**Radio warning.** ZHA forms a network, and the board then transmits on the channel ZHA chose. The radio path is uncalibrated
and has had no RF compliance testing. Make sure you may use that channel.

## A. Board on a Mac, Ziggurat on Home Assistant OS (tested)

The app's `config.yaml` asks for Home Assistant **2026.11.0b0 or newer** on `aarch64` or `amd64`.

1. Flash the RCP firmware ([DEVELOPMENT.md](../../docs/DEVELOPMENT.md)).
2. On the Mac, from the repository root:

```sh
.venv/bin/python host/tools/serial_bridge.py /dev/cu.usbmodemXXXX --baud 921600 --port 6638 --bind <mac-ip>
```

   **This opens an unauthenticated, unencrypted port on your network**: anyone who can reach it can control the radio. Use a trusted
   network only and stop the bridge when you are done. The Mac must stay awake; `caffeinate -i -s` in front of
   the command does that while it is on mains power and the lid is open.
3. Home Assistant: Settings, Apps (add-ons), store, menu, Repositories: add `https://github.com/zigpy/addons`.
4. Install **Ziggurat Zigbee Server** and configure it:

| Option | Value | Default |
|---|---|---|
| `network_address` | `tcp://<mac-ip>:6638`; it overrides `device` | none |
| `baudrate` | `921600` | `460800` |
| `flow_control` | `none` (the board has no CTS wire) | `hardware` |
| `log_level` | `info`; M6 and M7 ran with `debug`, which logs far more | `info` |

5. Start it. It logs `Listening for WebSocket clients` at once. That does not show that the board is reachable: according to its source
   (`81ec8c0`, `ziggurat-server/src/main.rs`) it opens the link to the RCP on first use, that is when ZHA connects in step 6.
6. Add the ZHA integration, choose manual entry, device path `ws://3ccd9485-ziggurat:9999`, radio type **Ziggurat**, and let
   it create a new network. If the name does not resolve, take the hostname from the app's info page.
7. Permit joining in ZHA and put a device next to the board in pairing mode.

ZHA holds all network state (keys, frame counters, devices); the server is stateless. **Back up Home Assistant.** While
the bridge or the app is stopped, all devices are unreachable.

Ziggurat supports TCP to the RCP only over wired links. The Mac was on Wi-Fi in M6 and M7, and that worked, but it is outside
what Ziggurat supports.

## B. Ziggurat on your own computer (untested)

Needs Rust **1.98 or newer** (workspace `rust-version`, edition 2024). `run-ziggurat.sh` has never been run to completion here,
because Rust was not installed.

```sh
git clone https://github.com/zigpy/ziggurat third_party/_fetched/ziggurat

# terminal 1: pace writes to the board (required on macOS)
.venv/bin/python host/tools/serial_bridge.py /dev/cu.usbmodemXXXX --baud 921600 --port 6638

# terminal 2
host/ziggurat/run-ziggurat.sh
```

The script runs:

```sh
cargo run --release --locked --bin ziggurat -- --device tcp://127.0.0.1:6638 \
    --baudrate 921600 --flow-control none --listen 127.0.0.1:9999 --log-level info
```

- `--device` takes a serial path or `tcp://host:port`; baud and flow control are ignored for TCP.
- Server defaults differ from ours: `--baudrate 460800`, `--flow-control hardware`, `--log-level debug`,
  `--listen 0.0.0.0:9999`.
- For Home Assistant on another machine: `LISTEN=0.0.0.0:9999`, then `ws://<mac-ip>:9999` in ZHA. No authentication
  was found in the server: anyone on the network could drive the Zigbee stack. Trusted LAN only.
- On Linux the bridge was not needed in M9 (section C), though the corruption test itself has not been run there:
  `RCP_DEVICE=/dev/serial/by-id/... host/ziggurat/run-ziggurat.sh`.

## C. Board plugged into the Home Assistant machine (tested)

No bridge, and no open port for the radio on your network. Flash the firmware on the development machine first (step 1 of A), then plug
the board into the Home Assistant machine. Follow steps 3 to 7 of A with these options:

| Option | Value |
|---|---|
| `device` | the board, a path like `/dev/serial/by-id/usb-1a86_USB_Single_Serial_XXXXXXXXXX-if00` |
| `network_address` | empty; a value here overrides `device` |
| `baudrate` | `921600` |
| `flow_control` | `none` |
| `log_level` | `info`; M9 ran with `debug` |

If ZHA already uses this Ziggurat app through the bridge, only these options change. In M9 the network came back without pairing
anything again. Forming a new network or joining a device was not tried in this arrangement.

- **Serial link:** M9 showed no symptom of the corruption seen on macOS, but the board's error counter could not be read, so this is not
  a measured zero ([research/08](../../docs/research/08-ch343-macos-corruption.md#is-linux-the-home-assistant-host-affected)).
- **Counters:** `spinel_probe.py` cannot be used while Ziggurat holds the port.
- **Updating the board's firmware** is the job of the app [Zigbee Gateway Firmware](../gateway_firmware/DOCS.md): it stops this app for about
  a minute and starts it again. Choose the same `device` in both, and leave `network_address` empty. It made one update on a
  Raspberry Pi 5 ([M10](../../docs/measurements/M10-firmware-update.md#on-the-home-assistant-host-release-020-rc1)). If it fails, carry the board
  back to the development machine and flash it there.
- Range and placement have not been measured.

## What Ziggurat requires of the RCP (beyond zigbee-on-host)

`rcp_check.py` makes these requests through `spinel_probe.py` and times them:

```sh
.venv/bin/python host/ziggurat/rcp_check.py tcp://127.0.0.1:6638              # no transmission
.venv/bin/python host/ziggurat/rcp_check.py tcp://127.0.0.1:6638 -c 15 --listen 30 --pending 1234   # TRANSMITS ACKs
```

Use `--listen` only on a channel you may use; see the radio warning above.

It passed against `tests/host/rcp_sim` (also through the bridge over a PTY), including ACKED_FP set for
the listed address and clear for another. Against the board, through the bridge, 17 of 18 checks passed (`--listen` was not
reported). The failing check is too strict: it expects the requested 8 dBm to be echoed, while the firmware answers the -8 dBm
it really uses, which Ziggurat accepts ([M4b](../../docs/measurements/M4b-rcp-on-air.md#host-stack-1)).

| # | Requirement | Source (ziggurat crates) | Test |
|---|---|---|---|
| 1 | GET `HWADDR` (0x08): 8 bytes. First query, asked every second until `--reconnect-timeout` (60 s) | `ziggurat-server/src/main.rs` | `spinel_probe.py PORT info`; rcp_check |
| 2 | RESET (stack) announces `LAST_STATUS` RESET_* (112 to 120) within 2 s (5 attempts). A reset wipes the configuration; Ziggurat sends it all again | `ziggurat-driver/src/zigbee_stack.rs` | `spinel_probe.py PORT reset`; rcp_check |
| 3 | SET, in order: `PHY_ENABLED`, `PHY_CHAN`, `PROMISCUOUS` (0 or **2**), `LADDR`, `SADDR`, `PANID`, `RX_ON_WHEN_IDLE`, `RAW_STREAM`, `SRC_MATCH_ENABLED`, both tables; then `PHY_TX_POWER` = 8 dBm. A rejected TX power fails the start; a lower value in the answer does not | `ziggurat-phy-spinel/src/lib.rs` | rcp_check |
| 4 | `SRC_MATCH_SHORT` (0x1304, u16 LE array) and `..._EXT` (0x1305, EUI-64 big-endian array): each SET **replaces** the table, empty allowed. Swap atomically: a poll during clear-then-refill gets FP=0 | same | rcp_check (replace, empty); atomicity: code review only |
| 5 | Received frames carry `ACKED_FP` (flags 0x0010) when the ACK had frame-pending set. Ziggurat's child message holding depends on it | `ziggurat-spinel/src/client.rs` | rcp_check `--listen --pending`, with a polling device or second radio |
| 6 | RX record: PSDU with FCS, i8 rssi, i8 noise, u16 flags, struct(channel, lqi, u64 µs timestamp), struct(packed receive error). Missing fields: frame silently dropped | same | rcp_check `--listen` (checks the layout up to the timestamp); `spinel_probe.py PORT sniff -c N` |
| 7 | Energy scan: SET `SCAN_MASK` (one channel), `SCAN_PERIOD`, `SCAN_STATE`=2 (the reply must be `SCAN_STATE`), then `SCAN_RESULT` (channel, i8 dBm) within period + 2 s; `PHY_CHAN` is restored afterwards | `ziggurat-phy-spinel/src/lib.rs` | `spinel_probe.py PORT scan`; rcp_check |
| 8 | Network scan: `PROMISCUOUS`=2, channel changes, beacon request, then promiscuous 0 and home channel | `zigbee_stack.rs` | rcp_check; `spinel_probe.py PORT beacon -c 11-26` (transmits) |
| 9 | **Every command answered within 2 s**, a transmit with all its CSMA attempts and retries included. Gets/sets are retried once, transmits never; 4 consecutive timeouts trigger reset recovery | `client.rs`, `lib.rs` | rcp_check prints times; `spinel_probe.py PORT soak -t 120` |
| 10 | Transmit: all optional fields up to `is_security_processed`; delay, base and RX channel only for timed or off-channel sends. One transmit at a time. Result `LAST_STATUS`: OK, NO_ACK, CCA_FAILURE distinguished | `client.rs`, `ziggurat-phy-spinel` | `spinel_probe.py PORT send -c N HEX` (transmits) |
| 11 | No flow control needed by the host with `--flow-control none`; `0x11`/`0x13` are escaped | `ziggurat-spinel/src/lib.rs` | `soak` (sends those bytes) |

Ziggurat does not ask for `NCP_VERSION` or capabilities.
