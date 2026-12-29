# esphazigbeegw: plan

Goals for after the proof of concept: [ROADMAP.md](ROADMAP.md).

A Zigbee gateway for Home Assistant on an ESP32-S3, which has no 802.15.4 radio. The S3's Wi-Fi
radio is driven as a software-defined radio and the 802.15.4 O-QPSK waveform is generated and
decoded in software. Board: Waveshare ESP32-S3-LCD-1.28 (ESP32-S3R2, 16 MB flash, 2 MB quad PSRAM,
CH343P USB-UART bridge on UART0 = GPIO43/44, round GC9A01 LCD).

Background and evidence for every decision below: `docs/research/01..08-*.md`.

## 1. Architecture decision

**The ESP32-S3 is an OpenThread-compatible Radio Co-Processor (RCP): Spinel over HDLC-lite on
UART0. The Zigbee stack runs on the host.**

```
 Zigbee2MQTT (adapter: zoh, zigbee-on-host)  ─┐
                                              ├─ Spinel/HDLC, 8N1, no RTS/CTS ── CH343 ── ESP32-S3 RCP ── 2.4 GHz
 ZHA ── ws:// ── Ziggurat server (zigpy)     ─┘
```

Why:

- No Zigbee stack has to be written or ported. Both host stacks exist today and both accept
  `tcp://` as well as a serial port.
- One firmware serves both Home Assistant routes (Zigbee2MQTT and ZHA).
- The reference end device's upper layers are hard-coded and have little reuse value; its PHY,
  receive loop and long-frame transmit are the valuable parts.

What must run on the ESP32 because a host round trip is far too slow (ACK is due 192 us after a
frame ends): FCS check, address filtering, auto-ACK with the frame-pending bit, CCA/CSMA-CA,
ACK wait and retransmission, energy detect, immediate return to receive.

Rejected: emulating a vendor NCP (needs a whole coordinator stack on a chip whose two cores are
already near their deadlines); porting OpenThread's `ot-rcp` (its ESP-IDF radio layer is not built
for the S3 and it brings neither auto-ACK nor filtering). `open-znp` on-chip is a possible later
add-on because it consumes Spinel frames.

### Wi-Fi in parallel: answered by M2

Four source readings predicted that Wi-Fi networking cannot usefully share the single radio (one LO, one RF
chain) with an always-listening coordinator. M2 measured it: with independent channels the radio can only be
**time-sliced**, and Zigbee is deaf for 8 to 21 ms per Wi-Fi beacon wake and 35 to 116 ms per scan slot.
Simultaneous reception works only when both share one LO setting; a gateway built on that is unproven. No Wi-Fi
association or TCP traffic was tested. See `docs/measurements/M2-wifi-coexistence.md`. The RCP firmware is the same
either way; a gateway over Wi-Fi would use a second ESP as a serial-to-TCP bridge.

## 2. Toolchain (installed)

- ESP-IDF v6.1.1 at `~/esp/esp-idf-v6.1.1`, tools in `~/.espressif`. This is the version the radio
  driver's own project builds and tests against.
- Activate: `export SSL_CERT_FILE=/etc/ssl/cert.pem; . ~/esp/esp-idf-v6.1.1/export.sh`
  (the python.org Python 3.14 on the development Mac has no CA bundle configured; the variable fixes downloads).
- Port: `/dev/cu.usbmodemXXXX` (CH343P, bcdDevice 0x0445). DTR/RTS drive reset/boot, so
  opening the port may reset the board. Never enable RTS/CTS.
- Host tests: clang + CMake + ctest with sanitizers. Host tools: Python venv in `.venv`.
- Step by step: `docs/DEVELOPMENT.md`.

## 3. Third-party code

| Source | Licence | Use |
|---|---|---|
| `jonathanmuller/NoModem` @ `894ad5ba`: `components/esp_sdr`, `third_party/esp-sdr` | GPL-3.0(-or-later) | Radio driver (raw RX dump, 40 MS/s DAC TX). Fetched by `scripts/fetch-deps.sh` into `third_party/_fetched/`, never committed |
| same: `components/sdr_os` | AGPL-3.0-or-later | Thin OS shim, linked unchanged |
| `daniloc/esp32s3-zigbee-sdr` @ `c87432a` | MIT | `phy.h`, `live.h`, `uplink.h` are the starting point for our PHY; adapted code keeps attribution |

The project is licensed **AGPL-3.0-or-later** as a whole (decided on 2026-12-26): our source,
and the firmware binary that links the GPL driver and the AGPL shim. Code adapted from the MIT reference keeps
its copyright and permission notice (`firmware/components/README.md`, `third_party/esp32s3-zigbee-sdr/LICENSE`).

## 4. Repository layout

```
firmware/
  components/
    zb_phy/      pure C, no IDF deps: chip tables, FCS, modulator, streaming demodulator, energy
    zb_mac/      pure C: frame parse, address filter, ACK decision + builder, source-match tables,
                 CSMA/retry state machine, TX queue
    spinel/      pure C: HDLC-lite codec, Spinel pack/unpack, property dispatch -> rcp_radio_ops
    sdr_radio/   target only: core-1 real-time loop on top of esp_sdr; implements rcp_radio_ops
    board/       target only: UART0 transport, log ring (LCD status is planned, not built)
  rcp/           the product firmware (ESP-IDF project)
  bringup/       hardware experiments (ESP-IDF project): M1 radio bring-up, M4a demodulator on the chip
  bringup_coex/  hardware experiment (ESP-IDF project): M2 Wi-Fi coexistence
tests/host/      ctest: unit tests for zb_phy, zb_mac, spinel; rcp_sim (the RCP minus the radio,
                 on a PTY/TCP socket, with a simulated air) so real zoh/Ziggurat can be run against it;
                 gateway_firmware (pytest): the update app against a simulated board
host/
  tools/         spinel_probe.py (talk to the RCP without a Zigbee stack), pcap capture for Wireshark
  z2m/           Zigbee2MQTT + zoh configuration and run scripts
  ziggurat/      ZHA route notes and run scripts
  gateway_firmware/  Home Assistant app and command line tool that update the board's firmware
scripts/         fetch-deps.sh, env.sh, flash/monitor helpers
third_party/     vendored MIT sources with attribution; `_fetched/` is gitignored
docs/            this plan, research/, measurements/
```

## 5. Runtime design

This is the design. The firmware as built, and where it differs, is in `docs/RCP-FIRMWARE.md`; the LCD is not implemented.

- **Core 1** runs only the radio loop, in IRAM, interrupts masked: continuous 16 MS/s capture
  rotating SRAM banks in 64 us blocks, streaming demodulator, early header parse, ACK firing at
  frame end + 192 us, CCA, TX of queued frames, return to RX. No flash access while it runs; any
  flash/NVS write needs a pause handshake.
- **Core 0** runs FreeRTOS: UART0 (interrupt or UHCI DMA; the 128-byte FIFO fills in 1.4 ms at
  921600), Spinel, TX waveform staging, ACK waveform pre-rendering, LCD.
- Cores exchange data through lock-free single-producer/single-consumer queues only.
- 192 KiB of SRAM is taken by the three radio banks; static data + IRAM must fit in 160 KiB.
  PSRAM is not needed by the radio.
- Frame pending: source match disabled (zoh, and the reset state) means FP = 1 in every ACK to a
  MAC Data Request; enabled (Ziggurat) means FP = 1 only if the source is in the table. RX metadata
  flag 0x0010 reports that we ACKed with FP = 1.
- Serial: 921600 baud target (460800 fallback, settle with a soak test); escape and tolerate
  0x11/0x13; send XON + 0x7E at boot; no logging on UART0 in the product firmware (logs go to the
  LCD or Spinel `STREAM_DEBUG`); after an unexpected reset announce it and restore the last radio
  configuration from RTC memory.
- Protocol surface: `docs/research/04-ha-integration.md` sections 2.3 to 2.5, 3 and 7 are normative.

## 6. Milestones and gates

Status as of 2026-12-26.

| # | Milestone | Done when | Needs hardware | Status |
|---|---|---|---|---|
| M0 | Toolchain, repo, plan | builds a hello-world for esp32s3 | no | Done |
| M1 | Radio bring-up on this board | driver inits, tunes ch 11 to 26, per-channel energy readout, reference-style receiver decodes real frames; block cost, lag and misses measured | yes | Done (`M1-bringup.md`). Weak-signal reception was poor; the demodulator was replaced, see the gate below |
| M2 | Wi-Fi coexistence experiment | measured answer: simultaneous, time-sliced (with switch cost), or not possible | yes | Done (`M2-wifi-coexistence.md`): time-sliced only for independent channels |
| M3 | Host-testable core | zb_phy, zb_mac, spinel pass unit tests; rcp_sim answers real zoh start-up | no | Done: 32 of 32 host tests (`M4b-rcp-on-air.md`) |
| M4 | Real-time radio | continuous RX, auto-ACK with measured slack, full-length TX, CCA/CSMA, energy scan | yes | Done (`M4a-demod-on-chip.md`, `M4b-rcp-on-air.md`). ACK start on air, RSSI and power remain uncalibrated |
| M5 | RCP on air | spinel_probe sniffs to Wireshark; a spare mains-powered device joins through Zigbee2MQTT | yes + a test device | **Partly.** Sniffing works; Zigbee2MQTT starts and forms a network on the board (`M4b-rcp-on-air.md`). No device has been joined through Zigbee2MQTT |
| M6 | ZHA route | same device joins through Ziggurat + ZHA | yes + a test device | Done (`M6-zha-first-pairing.md`): a battery sensor and a mains plug joined and report. Board behind the serial bridge on a Mac; for the Home Assistant machine see M9 |
| M7 | Hardening | soak test, loss statistics, sleepy device, LCD status, user docs | yes | **In progress.** 8 h 17 min run without a failed frame, with one device linked directly to the board (`M7-soak.md`). Open: the plug repeats about 2.6 % of its unicast frames although we acknowledged them (`M8-missed-acks.md`), a sleepy device linked directly over a long run, range, LCD |
| M9 | Gateway on the Home Assistant host | the host opens the board's port directly and the ZHA network runs without the serial bridge | yes | Done for ZHA (`M9-on-the-pi.md`): the network came back without pairing again, a load test matched the desk results, and a firmware update of the plug went through. Not shown: placement and range, a long run, Zigbee2MQTT there. The board's counters cannot be read there |
| later | Gateway over Wi-Fi | per M2 result: time-sliced only, so a second ESP as serial-to-TCP bridge | yes | Not started. The host-side bridge `host/tools/serial_bridge.py` served as the TCP link in M6 and M7, with the Mac on Wi-Fi |
| last | Firmware update while plugged into Home Assistant | a release is installed from the update card on the live gateway, and a faulty image is switched back without help | yes | **Partly** (state of 2026-12-29). Chosen: esptool from a small Home Assistant app, `host/gateway_firmware`, through the CH343 DTR/RTS circuit into the unused one of the two application slots. Firmware comes from GitHub releases. The pre-release 0.2.0-rc.1 was installed from the update card on the live gateway (`M10-firmware-update.md`), and the full release 0.2.0 on a spare board with the command line tool (`M18-release-0.2.0.md`). Faulty images were switched back without help on spare boards only (`M10-firmware-update.md`, `M17-esp32-update.md`). Open: 0.2.0 through Home Assistant, a faulty image on the live gateway, a pulled cable and lost power as tests. Not chosen: an update over the Spinel link (the firmware would have to write its own flash, and could not repair itself if it does not start) and carrying the board to a laptop, which remains the fallback. Known gap: if new firmware is faulty *and* the app never runs again, the board stays on it; only boot loader rollback would close that |

Gate after M1/M2: if reception on this board is as poor as the reference's 28 to 77 % poll-ACK
figure, fix the PHY (fixed gain, continuous capture, soft decisions) before building upward.
Outcome: the gate applied (38 % of frames valid at about 4 dB SNR in M1). In a weak-signal comparison on the same samples,
the new demodulator decoded 27 valid frames and the old one none (M4a).

## 7. Working rules

`CONTRIBUTING.md` has the full list. In short:

- Only one program at a time can use the board's serial port. Stop hosts and monitors before flashing.
- Measurements go in `docs/measurements/` with the exact firmware commit and method.
- Label a test that was not run, or a number that was estimated, as such.
- Transmit only on a test channel you may use, at modest power, and only frames that belong to the protocol
  under test. The radio path has had no compliance testing.

## 8. Decisions

1. ~~Repository licence~~ Decided 2026-12-26: AGPL-3.0-or-later for the whole project.
2. ~~Which host to set up first~~ ZHA with Ziggurat was set up first (M6). Joining a device through Zigbee2MQTT is still to do.
3. Firmware distribution, decided 2026-12-26: builds are published as GitHub releases with tags `fw-v<version>`. Whether Espressif's closed
   PHY libraries may be distributed linked with GPL and AGPL code remains unsettled (README, "Licence").
4. **Open:** for the Wi-Fi goal, whether a second ESP as a network bridge is acceptable. M2 confirmed that the
   single radio cannot do both on independent channels.
