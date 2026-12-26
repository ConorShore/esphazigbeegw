# Home Assistant with ZHA: the Ziggurat route

```
ZHA --ws://--> Ziggurat server (Zigbee stack, Rust) --Spinel/HDLC--> board (RCP), UART0 via CH343P
```

ZHA cannot use the board directly: selecting the serial port in ZHA with radio type Ziggurat expects
Ziggurat *inside* the firmware, which ours does not have. The server must run somewhere.

**Status: nothing here has been run against Ziggurat.** Rust is not installed on this Mac, and no image
was pulled. Everything about Ziggurat comes from reading
[zigpy/ziggurat](https://github.com/zigpy/ziggurat) `b7a6a29`,
[zigpy/zigpy-ziggurat](https://github.com/zigpy/zigpy-ziggurat) `df7c136` and
[zigpy/addons](https://github.com/zigpy/addons) `ziggurat/` 0.5.1 (read 2026-12-25). The add-on builds
Ziggurat `81ec8c0`, not the commit read here. The project calls itself beta, the add-on "experimental".

## A. Home Assistant OS, board plugged into the HA machine (the intended route)

Needs Home Assistant **2026.11.0b0 or newer** (the add-on's `config.yaml`; Ziggurat's README still says
2026.7.0) on `aarch64` or `amd64`.

1. Flash the RCP firmware. Note its baud rate (plan: 921600).
2. Settings, Apps (add-ons), store, menu, Repositories: add `https://github.com/zigpy/addons`.
3. Install **Ziggurat Zigbee Server**. Configuration:

| Option | Value | Default |
|---|---|---|
| `device` | the board, `/dev/serial/by-id/usb-1a86_USB_Single_Serial_XXXX-if00` (path inferred) | none |
| `network_address` | leave empty. `tcp://host:port` overrides `device` | none |
| `baudrate` | `921600` (the firmware's rate) | `460800` |
| `flow_control` | `none` (the board has no CTS wire) | `hardware` |
| `log_level` | `info`; `debug` logs every frame | `info` |

4. Start it. The log should pass `Listening for WebSocket clients`; it first waits for the RCP to answer.
5. Add the ZHA integration (or "migrate radio" for an existing network), choose manual entry, device path
   `ws://3ccd9485-ziggurat:9999`, radio type **Ziggurat**. The add-on's DOCS say `ws://local-ziggurat:9999`,
   which is the name for a locally copied add-on; `3ccd9485` is the hostname prefix for this store
   repository (inferred). If neither resolves, take the hostname from the add-on's info page.

ZHA then holds all network state (keys, frame counters, devices); the server is stateless. **Back up
Home Assistant.** Whether the CH343 corruption seen on macOS also happens on HA OS is untested
(`docs/research/08-ch343-macos-corruption.md`). Test that first: if it does, a paced bridge is needed
there too.

## B. Ziggurat on this Mac (local testing, or HA elsewhere)

Needs Rust **1.98 or newer** (workspace `rust-version`, edition 2024). Not installed; not installed by us.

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
- For HA on another machine: `LISTEN=0.0.0.0:9999`, then `ws://<mac-ip>:9999` in ZHA. No authentication
  was found in the server: anyone on the network could drive the Zigbee stack. Trusted LAN only.
- On Linux the bridge is unnecessary if the corruption test is clean:
  `RCP_DEVICE=/dev/serial/by-id/... host/ziggurat/run-ziggurat.sh`.
- Ziggurat supports TCP to the RCP only over wired links; loopback is fine, Wi-Fi is not supported.

## What Ziggurat requires of the RCP (beyond zigbee-on-host)

`rcp_check.py` makes these requests through `spinel_probe.py` and times them:

```sh
.venv/bin/python host/ziggurat/rcp_check.py tcp://127.0.0.1:6638              # no transmission
.venv/bin/python host/ziggurat/rcp_check.py tcp://127.0.0.1:6638 -c 15 --listen 30 --pending 1234
```

It passed against `tests/host/rcp_sim` (also through the bridge over a PTY), including ACKED_FP set for
the listed address and clear for another. **Not run against the board.**

| # | Requirement | Source (ziggurat crates) | Test |
|---|---|---|---|
| 1 | GET `HWADDR` (0x08): 8 bytes. First query, asked every second until `--reconnect-timeout` (60 s) | `ziggurat-server/src/main.rs` | `spinel_probe.py PORT info`; rcp_check |
| 2 | RESET (stack) announces `LAST_STATUS` RESET_* (112 to 120) within 2 s (5 attempts). A reset wipes the configuration; Ziggurat sends it all again | `ziggurat-driver/src/zigbee_stack.rs` | `spinel_probe.py PORT reset`; rcp_check |
| 3 | SET, in order: `PHY_ENABLED`, `PHY_CHAN`, `PROMISCUOUS` (0 or **2**), `LADDR`, `SADDR`, `PANID`, `RX_ON_WHEN_IDLE`, `RAW_STREAM`, `SRC_MATCH_ENABLED`, both tables; then `PHY_TX_POWER` = 8 dBm. A rejected TX power fails the start | `ziggurat-phy-spinel/src/lib.rs` | rcp_check |
| 4 | `SRC_MATCH_SHORT` (0x1304, u16 LE array) and `..._EXT` (0x1305, EUI-64 big-endian array): each SET **replaces** the table, empty allowed. Swap atomically: a poll during clear-then-refill gets FP=0 | same | rcp_check (replace, empty); atomicity: code review only |
| 5 | Received frames carry `ACKED_FP` (flags 0x0010) when the ACK had frame-pending set. Ziggurat's child message holding depends on it | `ziggurat-spinel/src/client.rs` | rcp_check `--listen --pending`, with a polling device or second radio |
| 6 | RX record: PSDU with FCS, i8 rssi, i8 noise, u16 flags, struct(channel, lqi, u64 µs timestamp), struct(packed receive error). Missing fields: frame silently dropped | same | rcp_check `--listen` (checks the layout up to the timestamp); `spinel_probe.py PORT sniff -c N` |
| 7 | Energy scan: SET `SCAN_MASK` (one channel), `SCAN_PERIOD`, `SCAN_STATE`=2 (the reply must be `SCAN_STATE`), then `SCAN_RESULT` (channel, i8 dBm) within period + 2 s; `PHY_CHAN` is restored afterwards | `ziggurat-phy-spinel/src/lib.rs` | `spinel_probe.py PORT scan`; rcp_check |
| 8 | Network scan: `PROMISCUOUS`=2, channel changes, beacon request, then promiscuous 0 and home channel | `zigbee_stack.rs` | rcp_check; `spinel_probe.py PORT beacon -c 11-26` (transmits) |
| 9 | **Every command answered within 2 s**, a transmit with all its CSMA attempts and retries included. Gets/sets are retried once, transmits never; 4 consecutive timeouts trigger reset recovery | `client.rs`, `lib.rs` | rcp_check prints times; `spinel_probe.py PORT soak -t 120` |
| 10 | Transmit: all optional fields up to `is_security_processed`; delay, base and RX channel only for timed or off-channel sends. One transmit at a time. Result `LAST_STATUS`: OK, NO_ACK, CCA_FAILURE distinguished | `client.rs`, `ziggurat-phy-spinel` | `spinel_probe.py PORT send -c N HEX` (transmits) |
| 11 | No flow control needed by the host with `--flow-control none`; `0x11`/`0x13` are escaped | `ziggurat-spinel/src/lib.rs` | `soak` (sends those bytes) |

Ziggurat does not ask for `NCP_VERSION` or capabilities.
