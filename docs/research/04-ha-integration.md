# 04 - Home Assistant integration: how a stackless 802.15.4 radio becomes a Zigbee coordinator

Researched 2026-12-25. Everything here comes from reading source and docs; **nothing was built, run or flashed**.

- **[V]** = verified by reading the cited source.
- **[R]** = reported by a third party (issue, README); not reproduced.
- **[I]** = my inference or judgement.

Paths below refer to these repositories at the commit listed here.

| Short name | Repo | Commit read |
|---|---|---|
| zoh | https://github.com/Nerivec/zigbee-on-host | `b3b4a63` (v0.3.4) |
| herdsman | https://github.com/Koenkk/zigbee-herdsman | `d73d712` |
| ziggurat | https://github.com/zigpy/ziggurat | `b7a6a29` |
| zigpy-ziggurat | https://github.com/zigpy/zigpy-ziggurat | `df7c136` |
| zha | https://github.com/zigpy/zha | `2b1f5c0` |
| openthread | https://github.com/openthread/openthread | `fa9767c` |
| esp-idf | https://github.com/espressif/esp-idf | `8b02bb0` (master) |
| open-znp | https://github.com/gregoreesmaa/open-znp | `adfa7ec` |
| phoscon-zbstack | https://github.com/dresden-elektronik/phoscon-zbstack | `eb53a8b` |
| esp32-zoh | https://github.com/jabla/esp32-zigbee-on-host | `652aa82` |

**Version caveat:** the released Zigbee2MQTT 2.14.4 locks herdsman 11.3.0 and zoh **0.3.2**, not the herdsman 11.4.2 and zoh 0.3.4 trees read here. The zoh driver, Spinel, HDLC and MAC-handler files, and herdsman's `transport.ts` and `zohAdapter.ts`, are byte-identical between those versions, so sections 2 and 3 apply to the release. [V]

## 1. Answer

**Build an OpenThread-compatible RCP: Spinel over HDLC-lite on UART0.** That one firmware serves both Home Assistant routes, with no Zigbee stack to write:

- **Zigbee2MQTT**, built-in `zoh` adapter (stack = zigbee-on-host, TypeScript, inside Z2M).
- **ZHA**, radio type `Ziggurat` (stack = Ziggurat, Rust, run as a Home Assistant app). This contradicts the common assumption that ZHA has no host-stack option. It is in the ZHA library today.

Ranking:

| Rank | Option | Verdict |
|---|---|---|
| 1 | A + B: hand-written minimal Spinel RCP | ~20 properties, no Zigbee logic on the MCU, two independent hosts to test against |
| 2 | D: OpenThread `ot-rcp` on an SDR `otPlatRadio*` port | Same wire protocol, more complete, more integration work. Fallback if our Spinel code proves troublesome |
| 3 | C: open-znp stack on the S3, emulating TI ZNP | Now feasible, but it *consumes* a Spinel radio, so it is a later add-on to rank 1, not an alternative |
| 4 | C: write our own ZNP/EZSP/deCONZ coordinator | Not worth it |

The host side is not the hard part. **The radio must autonomously ACK, set the frame-pending bit, run CSMA, retry and filter addresses.** No host can do these for it (section 3).

## 2. Option A: Zigbee on Host through Zigbee2MQTT

### 2.1 What it is

- zoh targets OpenThread RCP firmware. Its README states the requirements as a proper `STREAM_RAW` implementation plus hardware MAC ACKing (`zigbee-on-host/README.md:9`). [V]
- It ships as a herdsman dependency (`zigbee-herdsman/package.json:37`, `^0.3.4`) and is selected with `adapter: zoh` (`src/adapter/adapter.ts:107-110`). Z2M latest is 2.14.4 with herdsman 11.3.0. [V]
- It is never auto-detected (`adapterDiscovery.ts:478-482`), so `adapter: zoh` must be explicit. [V]
- Licence is GPL-3.0-or-later. We only talk to it over a wire. [V]
- Maturity: "Work in progress"; live networks "pending" in its own README. [V]

### 2.2 Exact Spinel sequence

From `zigbee-on-host/src/drivers/ot-rcp-driver.ts`. [V]

**`start()` (711-749)**

1. Write a lone `0x7E`.
2. GET `PROTOCOL_VERSION` (1), `NCP_VERSION` (2), `INTERFACE_TYPE` (3), `RCP_API_VERSION` (0xB0), `RCP_MIN_HOST_API_VERSION` (0xB1). The values are only logged; no version is enforced.
3. Send `RESET` (cmd 1) with `STACK` (2), no reply expected.
4. Wait up to 5 s for `PROP_VALUE_IS(LAST_STATUS)` equal to `RESET_POWER_ON` (112) or `RESET_SOFTWARE` (114) (338-344, 696-703). Other reset codes are not accepted.

**`formNetwork()` (608-649)**

| Order | Operation | Property (id) | Type |
|---|---|---|---|
| 1 | SET | `PHY_ENABLED` (0x20) = 1 | bool |
| 2 | SET | `PHY_CHAN` (0x21) | u8 |
| 3 | SET | `PHY_TX_POWER` (0x25) | i8 |
| 4 | SET | `MAC_15_4_LADDR` (0x34) | EUI64, big-endian |
| 5 | SET | `MAC_15_4_SADDR` (0x35) = 0x0000 | u16 LE |
| 6 | SET | `MAC_15_4_PANID` (0x36) | u16 LE |
| 7 | SET | `MAC_RX_ON_WHEN_IDLE_MODE` (0x3B) = 1 | bool |
| 8 | SET | `MAC_RAW_STREAM_ENABLED` (0x37) = 1 | bool |
| 9 | GET | `PHY_TX_POWER`, `PHY_RSSI` (0x26), `PHY_RX_SENSITIVITY` (0x27) | i8 |
| 10 | GET | `PHY_CCA_THRESHOLD` (0x24) | i8; failure tolerated (635-639) |

**Runtime**: SET `STREAM_RAW` (0x71), and SET `PHY_CHAN` on a network channel change.

**Stop**: `PHY_ENABLED` = 0, then `MAC_RAW_STREAM_ENABLED` = 0 (777-781).

**Sniffer** (558-583): adds `MAC_PROMISCUOUS_MODE` (0x38) = 2.

**Energy scan** (528-550): `MAC_SCAN_MASK` (0x31), `MAC_SCAN_PERIOD` (0x32), `MAC_SCAN_STATE` (0x30) = 2, results as `MAC_ENERGY_SCAN_RESULT` (0x39). The herdsman adapter does not call it.

**Not used by zoh**: `CAPS`, `RADIO_CAPS`, `HWADDR`, and any source-match property. A grep for `SRC_MATCH` outside `properties.ts` returns nothing.

### 2.3 Framing and replies

- HDLC-lite: flag `0x7E`, escape `0x7D` with XOR `0x20`, CRC-16 (init `0xFFFF`, good `0xF0B8`), sent low byte first. Escaped bytes: `0x7E 0x7D 0x11 0x13 0xF8` (`src/spinel/hdlc.ts:1-15,103-152`). [V]
- Spinel header: `0b10 | IID(2) | TID(4)`. zoh uses IID 0 and TID 1-14. **Every reply must echo the TID**; unsolicited frames use TID 0 (`ot-rcp-driver.ts:211-215,313-368`). [V]
- For a SET, zoh accepts any `PROP_VALUE_IS` with the right TID. If it is `LAST_STATUS`, non-zero means failure. Ziggurat additionally wants the property echoed for `PHY_CHAN`, `PHY_TX_POWER` and `MAC_SCAN_STATE`. **Echo the property and value on success; send `LAST_STATUS` on failure.** [V]
- Command timeout is 10 s (`ot-rcp-driver.ts:375`). [V]
- **zoh does not recover from an RCP reboot.** A `RESET_*` status is acted on only while its own start-up reset is pending (338-344); at any other time it is ignored and nothing is reconfigured. If our board browns out or crashes, Z2M keeps running against an unconfigured, deaf radio until it is restarted. [V] The firmware should therefore keep the last radio configuration (channel, PAN, addresses, enables, source match) in reset-surviving memory and restore it after an unexpected reset, but not after `RESET(STACK)`. [I] Ziggurat does reconfigure on any reset status (112 upwards), so also announce the reset at boot. [V]

### 2.4 `STREAM_RAW` transmit

Host to RCP (`src/spinel/spinel.ts:596-613`; RCP decode at `openthread/src/ncp/ncp_base_radio.cpp:538-598`): [V]

| Field | Type | zoh value (`zohAdapter.ts:105-116`) |
|---|---|---|
| length + PSDU | u16 LE + bytes | PSDU **includes a 2-byte FCS** |
| channel | u8 | network channel |
| max CSMA backoffs | u8 | 1 |
| max frame retries | u8 | 4 (named `ccaRetries`, but this is MAC retries) |
| CSMA-CA enabled | bool | true |
| header updated | bool | true |
| is retransmission | bool | false |
| security processed | bool | true |
| tx delay, tx delay base | u32, u32 | 0, 0 |
| rx channel after TX | u8 | same channel |
| tx power (OpenThread only) | i8 | not sent |

Every field after `channel` is optional and positional. Ziggurat stops after "security processed" for normal frames (`ziggurat-phy-spinel/src/lib.rs:446-482`). [V]

**Reply only when the transmit is finished** (ACK received, or retries exhausted): `PROP_VALUE_IS LAST_STATUS` with the same TID and `OK` (0), `NO_ACK` (17) or `CCA_FAILURE` (18). OpenThread appends framePending, headerUpdated and the ACK frame (`ncp_base_radio.cpp:280-300`); both Zigbee hosts read only the status. zoh uses `NO_ACK` to penalise routes (`mac-handler.ts:127-136`), so false `NO_ACK`s do damage. [V]

### 2.5 `STREAM_RAW` receive

RCP to host, TID 0, layout from `ncp_base_radio.cpp:70-127`: [V]

```
u16 len | PSDU incl. 2-byte FCS | i8 rssi | i8 noise(-128) | u16 flags
| u16 10 | u8 channel | u8 lqi | u64 timestamp_us        (PHY struct)
| u16 n  | packed-uint rx_error (0)                      (vendor struct)
| u16 5  | u8 ack_key_id (0) | u32 ack_frame_counter (0) (MAC struct)
```

- zoh reads only PSDU, rssi, noise and flags, and strips two bytes as FCS without checking them (`mac.ts:1116-1135`). **The RCP must verify the FCS.** [V]
- Ziggurat parses the PHY and vendor structs and drops the frame if they are missing (`ziggurat-spinel/src/client.rs:113-180`). [V]
- **Flag `0x0010` (`ACKED_FP`) must be set when our ACK carried frame-pending = 1.** Ziggurat releases a queued indirect frame only if it is set (`ziggurat-driver/src/zigbee_stack/unauthenticated.rs:236-245`). Without it, sleepy devices and association responses fail on the ZHA route. [V]

### 2.6 Serial settings and TCP

From `herdsman/src/adapter/transport.ts`. [V]

- 8N1; baud defaults to 115200 if unset (164). The zoh README recommends 921600.
- `rtscts: false` turns **XON/XOFF on** (155-167). There is no "no flow control" choice for zoh, which calls `transport.open()` with defaults (`zohAdapter.ts:203`).
- It is on in **both directions** (`IXON` and `IXOFF` in node-serialport's `serialport_unix.cpp`). The host's tty driver can thus insert raw `0x11`/`0x13` bytes into what our firmware receives. **The firmware's HDLC decoder must discard unescaped `0x11` and `0x13`.** [I from the termios flags]
- `tcp://host:port` is supported with `TCP_NODELAY` and keepalive (231-269).

### 2.7 Known defects and field reports

| Item | Status | What we should do |
|---|---|---|
| zoh sends overlapping `STREAM_RAW`; an OT RCP has one TX buffer, so the first is lost and times out. Reported 21% timeouts under parallel reads ([PR 176](https://github.com/Nerivec/zigbee-on-host/pull/176), open) | mechanism [V], 21% [R]. OpenThread overwrites the frame buffer and cached TID, and `SubMac::Send` accepts a new frame mid-transmit (`ncp_base_radio.cpp:601-634`, `sub_mac.cpp:447-480`) | **Queue TX frames in firmware**, each with its TID. zoh has 14 TIDs, so 14 is the most that can be outstanding |
| zoh never writes the source-match table; ESP32-C6 joins failed until it did ([PR 126](https://github.com/Nerivec/zigbee-on-host/pull/126), open) | absence [V], effect [R] | Default to frame-pending = 1 (section 3) |
| ESP-IDF ignored `aEnable` in `otPlatRadioEnableSrcMatch` ([#18699](https://github.com/espressif/esp-idf/issues/18699)); fixed on master and on the `release/v5.5` and `release/v6.0` branches, but **not** in tags v5.3.2, v5.3.4, v5.5, v5.5.2 or v6.0 (`esp_openthread_radio.c`) | [V] | Avoid the same bug. Matters if an ESP32-C6 is used as a reference RCP |
| Strict Zigbee 3.0 joiners that insist on completing the trust-centre link-key exchange (zoh answers with the global key) loop forever, reproduced on EFR32 ([discussion 94](https://github.com/Nerivec/zigbee-on-host/discussions/94)) | [R] | Host-side; do not debug it as a radio fault |
| esp32-zoh carries 15 zoh patches, many not upstream (`esp32-zigbee-on-host/zoh/UPSTREAM`) | [V] | A useful patched Z2M build if stock zoh misbehaves |

Known-good RCP firmwares per the zoh README: Silicon Labs and TI "ongoing", Nordic pending. ESP32-C6/H2 with stock `ot_rcp` has mixed reports.

## 3. What the RCP must do on its own

A host round trip takes milliseconds. An ACK is due 192 us after the frame ends. (That is the standard's target. A sender normally gives up only 864 us, or 54 symbols, after its frame ends, and the ACK itself lasts 352 us, so a somewhat late ACK may still be accepted. How late real devices tolerate is untested. [background knowledge]) These therefore live in firmware:

1. **Auto-ACK** unicast frames with the ACK-request bit, addressed to our PAN and short or extended address, after the FCS passes. Do not ACK frames with no destination address (`openthread/include/openthread/platform/radio.h:962-976`). [V]
2. **Frame-pending bit in ACKs to MAC Data Requests.**
   - Source match **disabled** (state after reset): always 1. This is OpenThread's contract (`radio.h:1653-1670`) and what zoh depends on.
   - Source match **enabled** (Ziggurat): 1 only if the source is in the short or extended table.
   - Cost of always-1: sleepy devices stay awake waiting for data that never comes. [I]
3. **Address filtering.** Pass our PAN or 0xFFFF, with destination = our short address, our EUI64 or 0xFFFF. zoh dispatches MAC *commands* before any PAN check (`frame.ts:55-65`), so leaked foreign association or data requests would be acted on. Broadcast beacon requests must pass. So must beacon frames, which carry no destination (`radio.h:955-957`). Ziggurat's network scan sets promiscuous mode and retunes `PHY_CHAN` per channel to collect beacons (`ziggurat-driver/src/zigbee_stack.rs`, `run_network_scan`). [V]
4. **CSMA-CA and CCA**, honouring the per-frame flag and backoff count.
5. **ACK wait and retransmission**, reusing the same sequence number.
6. **Return to RX immediately after TX.** The ACK, and usually a reply, follows directly.
7. **FCS check on receive.** On transmit, computing it ourselves is safest; both hosts also supply a valid one.

Association makes the timing concrete: the device sends an Association Request, waits, polls, needs FP = 1 in the ACK, then needs the response while still listening. zoh sends that response only after seeing the poll (`mac-handler.ts:343-366,548-583`). [V]

### Serial budget

Worst case is about 152 bytes host-to-RCP and 162 bytes RCP-to-host before escaping, at 10 bits per byte: [I, arithmetic]

| Baud | 152 B | 162 B |
|---|---|---|
| 115200 | 13.2 ms | 14.1 ms |
| 460800 | 3.3 ms | 3.5 ms |
| 921600 | 1.65 ms | 1.76 ms |

Use 921600, falling back to 460800. 115200 risks missing the child's short listening window after a poll.

## 4. Option B: ZHA

**ZHA supports a host-side stack today.** [V]

- `RadioType.ziggurat` is defined at `zha/zha/application/const.py:114-117`, and `zigpy-ziggurat==1.3.0` is pinned in `zha/pyproject.toml:24`.
- Home Assistant core lists it in `RECOMMENDED_RADIOS` (`homeassistant/components/zha/radio_manager.py:48-53`, default branch). Latest HA release seen: 2026.12.3.
- The Ziggurat README says HA 2026.7.0 or newer; the current app requires 2026.11.0b0 ([config](https://github.com/zigpy/addons/blob/HEAD/ziggurat/config.yaml)).
- Status: "beta testing" in the README, `stage: experimental` in the app. The issue tracker is very active with open join and routing bugs.
- Licence: Apache-2.0.

Path: `ZHA -> ws://...:9999 -> Ziggurat server -> Spinel serial -> our RCP`.

**No custom component is needed**, but ZHA itself does not speak to an RCP: the separate Ziggurat server must be running, as a Home Assistant app (HA OS) or as a process or container you run yourself. Selecting our serial port directly in ZHA as "Ziggurat" does *not* work: that mode expects Ziggurat running inside the firmware, tunnelled through vendor property 0x3D5A (README; `zigpy_ziggurat/zigbee/transport.py:56-98`).

### Extra Spinel demands compared with zoh

From `ziggurat/crates/ziggurat-phy-spinel/src/lib.rs:365-444,510-595` and `ziggurat-spinel/src/client.rs`. [V]

- GET `HWADDR` (8), 8 bytes. It is the first query, retried every second until the reconnect timeout (60 s by default).
- SET `MAC_PROMISCUOUS_MODE` (0x38).
- SET `MAC_SRC_MATCH_ENABLED` (0x1303), `..._SHORT_ADDRESSES` (0x1304, u16 LE array), `..._EXTENDED_ADDRESSES` (0x1305, EUI64 BE array). Each SET **replaces** the table, possibly with an empty list. Swap it atomically: Ziggurat notes that OT's clear-then-refill can wrongly ACK with FP = 0.
- Energy scan as in 2.2, one channel at a time, result within period + 2 s.
- RX metadata structs and the `ACKED_FP` flag (2.5).
- Command timeout is 2 s; four consecutive timeouts trigger recovery. A transmit including retries must finish well inside 2 s.

It sends one transmit at a time (`client.rs`, `exclusive_lock`), so it avoids the zoh overlap problem.

### Had Ziggurat not existed

A zigpy radio library must implement `connect`, `start_network`, `send_packet`, `permit_ncp`, `load_network_info`, `write_network_info` and others (`zigpy/zigpy/application.py:1166-1984`), and with a raw radio, the whole NWK/APS/trust-centre stack beneath them. Ziggurat is about 50k lines including tests. There is no reason to do this.

## 5. Option C: emulate an NCP

Requires a full coordinator on the MCU. Open implementations now exist: [V from READMEs and source layout; performance claims are R]

| Project | Fit |
|---|---|
| **open-znp** (MIT/Apache-2.0, Rust `no_std`) | Speaks TI ZNP to ZHA (`zigpy-znp`) and Z2M (`zstack`). Has an ESP32-S3 static library shim (`firmware/esp32s3-zigbee-ncp-shim`) with a C API |
| **Ziggurat on-device** (Apache-2.0) | ESP32-C6, EFR32MG24, nRF52840; no S3 target |
| **phoscon-zbstack** (BSD-style, C99) | Portable, coordinator role, but APS commands and the application layer are partial |

The important detail about open-znp: its C API takes **decoded Spinel frames** on the radio side (`ARCHITECTURE.md`, "C FFI Contract"). It addresses the radio as Spinel **IID 1**, so a single-interface RCP like ours must rewrite IID 1 to 0 outbound and 0 to 1 inbound (`crates/zigbee-ncp/include/zigbee_ncp_ffi.h`). Its published ESP32-S3 results used the S3 beside a separate EFR32MG24 radio, not an S3 acting as the radio. A Spinel RCP core built for option A could feed it inside the same chip. The result would look like an ordinary TI coordinator to ZHA and Z2M with no Ziggurat app or experimental adapter. It would also have to share CPU and SRAM with a demodulator that already runs close to its deadlines. **Treat it as a later phase.** [I]

Writing our own stack, or porting a vendor blob (ZBOSS, Z-Stack, EmberZNet), is months of work or not possible on this chip. [I]

## 6. Option D: port OpenThread's RCP

**Does the ESP-IDF component build for `esp32s3` in RCP mode?** Not usefully as it stands. [V by reading; not compiled]

- `CONFIG_OPENTHREAD_RADIO` has no SoC dependency (`components/openthread/Kconfig:196-201`), so it can be *selected*.
- `ot_rcp` lists only C5, C6, H2, H21, H4 and S31 as targets.
- The RCP source list always compiles `esp_openthread_radio.c` and `esp_openthread_ncp.cpp` (`srcs_radio.cmake:88-93`). Both call `esp_ieee802154_*`.
- Those functions are compiled only under `CONFIG_IEEE802154_ENABLED`, which defaults on only with `SOC_IEEE802154_SUPPORTED` (`components/ieee802154/CMakeLists.txt`, `Kconfig`). Expect missing symbols. [I]

**Work required** [I]: a local copy of the component with

- `esp_openthread_radio.c` replaced by an SDR version of about 25 `otPlatRadio*` functions;
- the 802.15.4 vendor-hook parts of `esp_openthread_ncp.cpp` removed;
- radio capabilities set honestly.

OpenThread would then supply Spinel, HDLC, and software CSMA backoff and retries. The latter two are already enabled in `openthread-core-esp32x-radio-config.h:300-316`. It would **not** supply auto-ACK, frame-pending or address filtering; the platform must do those either way.

| | Hand-written RCP | OpenThread port |
|---|---|---|
| Protocol completeness | Only what the two hosts use | Full, including Thread |
| Multiple TX in flight | We can queue | One buffer; hits the zoh bug |
| CSMA/retry timing | Next to the radio code | Through OT's timer and task loop |
| Testable on the Mac without hardware | Easily, plain C | Harder |
| Build risk | Low | Forked ESP-IDF component |

I prefer hand-writing. The surface is small, and the hard real-time work is identical in both.

**Does zoh work with stock OpenThread RCP?** Yes, that is its design target, with the ESP32 caveats in 2.7.

## 7. Minimal protocol surface to implement

**Commands**: `NOOP`(0), `RESET`(1), `PROP_VALUE_GET`(2), `SET`(3), `INSERT`(4), `REMOVE`(5). Emit `PROP_VALUE_IS`(6).

| Property | Id | Access | zoh | Ziggurat |
|---|---|---|---|---|
| LAST_STATUS | 0x00 | GET / emit | yes | yes |
| PROTOCOL_VERSION (4, 3) | 0x01 | GET | yes | - |
| NCP_VERSION (NUL-terminated) | 0x02 | GET | yes | - (getter exists, never called) |
| INTERFACE_TYPE (3) | 0x03 | GET | yes | - |
| CAPS | 0x05 | GET | - | - (other OT tools) |
| HWADDR | 0x08 | GET | - | yes |
| PHY_ENABLED, PHY_CHAN | 0x20, 0x21 | SET/GET | yes | yes |
| PHY_CCA_THRESHOLD | 0x24 | GET/SET | optional | - |
| PHY_TX_POWER | 0x25 | GET/SET | yes | yes |
| PHY_RSSI, PHY_RX_SENSITIVITY | 0x26, 0x27 | GET | yes | - |
| MAC_SCAN_STATE / MASK / PERIOD | 0x30 / 0x31 / 0x32 | SET | driver only | yes |
| MAC_15_4_LADDR / SADDR / PANID | 0x34 / 0x35 / 0x36 | SET | yes | yes |
| MAC_RAW_STREAM_ENABLED | 0x37 | SET | yes | yes |
| MAC_PROMISCUOUS_MODE | 0x38 | SET | sniffer | yes |
| MAC_ENERGY_SCAN_RESULT | 0x39 | emit | driver only | yes |
| MAC_RX_ON_WHEN_IDLE_MODE | 0x3B | SET | yes | yes |
| STREAM_RAW | 0x71 | SET / emit | yes | yes |
| RCP_API_VERSION, RCP_MIN_HOST_API_VERSION | 0xB0, 0xB1 | GET | yes | - |
| MAC_SRC_MATCH_ENABLED / SHORT / EXT | 0x1303 / 0x1304 / 0x1305 | SET (+INSERT/REMOVE) | - | yes |

Notes:

- Ids at or above 0x80 use packed-uint encoding: 0xB0 is `B0 01`, 0x1303 is `83 26`.
- Unknown property: reply `LAST_STATUS = PROP_NOT_FOUND` (13) at once, never silence.
- After `RESET(STACK)`: clear state, set source match to disabled, emit `80 06 00 70` (TID 0, `LAST_STATUS`, 112). Do **not** reboot the chip. OpenThread also reports 112 here (`ncp_base.cpp:1315-1329`).
- OpenThread's current RCP API version is 12, minimum host version 4 (`spinel.h:422,433`).

## 8. Board-specific serial issues

The Waveshare page says the CH343P connects to GPIO43/44 with an auto-download circuit ([docs](https://docs.waveshare.com/ESP32-S3-LCD-1.28)); it does not document native USB access. The rest is inference to check on hardware. [I]

1. **Keep `rtscts: false`.** The schematic shows the CH343P's CTS unconnected, and DTR/RTS driving the reset/boot circuit (see `03-waveshare-board.md`, section 2). Ziggurat defaults to *hardware* flow control and must be set to `none`. Leave zoh's `tiSerialSkipBootloader` off: it sets DTR false and RTS true for 150 ms (`zohAdapter.ts:206-213`), which holds this board in reset.
2. **A stray XOFF can deadlock Z2M.** With XON/XOFF active, a `0x13` in boot-ROM output, which looks like noise at 921600, would stop the host transmitting. Send `0x11` (XON) and `0x7E` when the firmware starts, and always escape both control bytes. One report describes a related deadlock: an EFR32 RCP that had already stalled left XOFF asserted, which blocked the host from resetting it. XOFF was not the cause of that stall ([discussion 94](https://github.com/Nerivec/zigbee-on-host/discussions/94)).
3. **Opening the port may reset the board.** zoh's first request then goes unanswered and start fails after 10 s. Ziggurat retries. Boot quickly.
4. **No logging on UART0.** Any `printf` or ESP log corrupts the stream. Use the LCD, or `STREAM_DEBUG` (0x70).
5. **UART overflow.** The 128-byte hardware FIFO fills in about 1.4 ms at 921600. SDR code that masks interrupts for longer will drop host bytes; use DMA or an IRAM interrupt handler on the non-radio core.

## 9. How the user runs it

### Zigbee2MQTT

HA OS: install the Mosquitto and Zigbee2MQTT apps, add the MQTT integration, then:

```yaml
serial:
  port: /dev/serial/by-id/usb-1a86_...      # later: tcp://192.168.x.x:6638
  adapter: zoh
  baudrate: 921600
  rtscts: false
```

Network state is stored in `zoh.save`. There is no `coordinator_backup.json`, so moving to another adapter later is manual. The coordinator EUI64 comes from Z2M, not the board (zoh README). All zoh users share one default EUI64, so set a unique `eui64` in `zoh_config.json` (`zohAdapter.ts:57-63,143-167`).

### ZHA

Add `https://github.com/zigpy/addons`, install Ziggurat, choose the port, set `baudrate: 921600` and `flow_control: none`. In ZHA choose manual entry, URL `ws://3ccd9485-ziggurat:9999` (README; the app docs show `ws://local-ziggurat:9999`, so check the hostname), radio type Ziggurat.

### On this Mac

| Level | Tool | Needs |
|---|---|---|
| 1. Protocol, no radio | Our Spinel code compiled natively; test vectors from zoh's `test/` | C compiler |
| 2. RCP smoke test and sniffer | 30-line Node script around `OTRCPDriver.startSniffer()`, output to Wireshark through `src/dev/wireshark.ts` (ZEP, UDP 17754) | Node, `serialport` |
| 3. RCP probe | phoscon `tools/rcp_probe.c`: reads the RCP, transmits only with `--tx --allow-tx`. Compatibility with a non-Phoscon RCP is untested | cmake |
| 4. Full Zigbee, no HA | Z2M natively plus Mosquitto in Docker | Node 24 |
| 5. ZHA path | `cargo run --bin ziggurat -- --device /dev/cu.usbmodemXXXX --baudrate 921600 --flow-control none`, then Home Assistant in Docker with ZHA pointed at `ws://host.docker.internal:9999` (not tried) | Rust (not installed), Docker |

- zoh has **no ready-made CLI** for exercising an RCP; its `dev:*` scripts only convert save files. Level 2 is ours to write. [V]
- **Node version trap:** this Mac has Node 26.8.1. Z2M 2.14.4 declares `^22.2.0 || ^24 || <=26.2`, and herdsman carries a workaround for a serialport bug above Node 26.3 (`transport.ts:193-201`). Use Node 24. [V]
- Docker Desktop on macOS generally cannot pass a USB serial device through. Run Z2M natively, or bridge the port to TCP and use `tcp://host.docker.internal:PORT`. [background knowledge, not checked]

## 10. The future Wi-Fi goal

- **Protocol:** easy. Both hosts accept `tcp://host:port` carrying the same bytes. Keep the Spinel core independent of its transport.
- **Host support differs.** herdsman takes TCP without qualification. Ziggurat says Wi-Fi RCP links are unsupported because latency spikes can trigger recovery (`client.rs:20-24`, `ziggurat-server/src/main.rs:309-311`). [V]
- **The real obstacle is the radio.** The S3 has one 2.4 GHz radio and the SDR occupies it. The reference project keeps Wi-Fi networking off (`esp32s3-zigbee-sdr/README.md`). Time-sharing would make the coordinator deaf during Wi-Fi activity. [I] A more realistic design uses a second device for the network link: a small Linux host, or another ESP32 bridging UART to TCP.

## 11. Implications for the gateway

1. Firmware = SDR PHY + small real-time MAC + Spinel codec + UART transport, with clean seams between them.
2. Treat section 7 as the contract, and pass **both** hosts. They exercise different paths: zoh uses always-1 frame pending and overlapping TX; Ziggurat uses the match table, `ACKED_FP` and energy scan.
3. Bring up with zoh first, since it needs only Node and has a sniffer call. For daily use, Z2M and ZHA are the user's preference; both host stacks are experimental.
4. Start with **mains-powered devices close to the board**. Sleepy devices depend on the tightest timing.
5. **Continuous receive is a much stricter requirement than the reference demo meets.** That end device polls when it chooses; a coordinator must hear unsolicited frames at any time. The demo reports receive gaps and decoded matching ACKs for 29/104, 92/120 and 436/586 polls in different sessions (`docs/bench.md`). MAC retries will hide some loss, not a deaf window.
6. Precompute both ACK variants. The source address and command id arrive before the FCS, so the frame-pending decision can be made before the ACK deadline.

## 12. Open questions / risks

- Can the S3 receive continuously and ACK within 192 us while servicing a 921600-baud UART? This decides whether the project works. Nothing in this topic answers it.
- What are the RTS/DTR wiring and the reset-on-open behaviour of this board under macOS and Linux?
- Can the SDR measure energy well enough for CCA and report RSSI in dBm? Both hosts derive link quality from it.
- How long after a poll do real devices keep listening? The serial budget in section 3 is arithmetic, not a measured margin.
- Both host stacks change weekly. Pin versions during development.
- Does the zoh strict-joiner problem (2.7) affect the user's devices? Unknown until we know which devices they have.
- Licences: the host stacks are separate programs, but the SDR code being reused is GPL-3.0 or AGPL-3.0 (`esp32s3-zigbee-sdr/README.md`, "Credits and licensing"), which governs our firmware.
- The radio path is uncertified and undocumented. Use an isolated test network.

## Verification notes

A second pass on 2026-12-25 reopened the cited sources and tried to refute the main claims. Nothing was built, run or flashed. No main claim was refuted.

**Corrected**

- Ziggurat does not query `NCP_VERSION`; the getter has no caller outside tests (section 7).
- Discussion 94: XOFF did not cause the stall, it blocked recovery from it; and the joiner needs the link-key exchange completed (sections 2.7, 8).
- The ESP-IDF source-match fix is missing from the release tags checked (section 2.7).
- Flow control and DTR/RTS wiring now rest on the schematic reading in `03-waveshare-board.md`, not inference (section 8).

**Added**

- Z2M 2.14.4 ships zoh 0.3.2 and herdsman 11.3.0; the relevant files match what was read.
- zoh ignores unexpected RCP resets, so the firmware must restore its own configuration (section 2.3).
- XON/XOFF is active in both directions, so the firmware must drop unescaped `0x11`/`0x13` (section 2.6).
- The overlapping-TX loss is confirmed in OpenThread source (section 2.7).
- Beacon frames in the receive filter, ACK lateness tolerance, the Ziggurat server requirement, open-znp's IID 1 and its separate-radio benchmarks, and how to finish the ZHA test on the Mac.

**Still unverifiable without hardware or a build**

- The 21% timeout figure, the ESP32-C6 join failures and open-znp's performance (third-party reports).
- That ESP-IDF's `ot_rcp` fails to build or link for ESP32-S3 (read, not compiled).
- That boot output can trigger an XOFF stall, that opening the port resets the board, and that 921600 baud is reliable here. `03-waveshare-board.md` recommends 460800 as the default; both rates fit the budget in section 3.
- Whether the S3 can receive continuously and ACK in time, and how late an ACK real devices accept.
