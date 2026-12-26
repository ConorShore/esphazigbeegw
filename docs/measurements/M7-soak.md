# M7: overnight soak (started 2026-12-26 01:06:05 UTC)

## Setup at start

- Board on the development Mac, `firmware/rcp` as flashed by the verifier (rcp.bin sha1 eadf82cc...), repo at `b4755f5`.
- Mac: `serial_bridge.py` on `<mac-ip>:6638`, kept awake by `caffeinate -i -s -w <pid>`
  and the app's keep-awake hold. Lid must stay open and the charger connected. Mac on Wi-Fi.
- Home Assistant: Ziggurat app (debug log) started 01:00:41 UTC, ZHA on channel 20, PAN 0xC1FC.
- Devices: SONOFF SNZB-02D (battery sensor, 0x85DE) and SONOFF S60ZBTPG (mains plug, router, 0xA00D),
  both within about half a metre of the board.

## Baseline at 01:06 UTC

- Ziggurat session log: 512 lines, 4 warnings, all "next hop did not ACK" during the plug's join at 01:01:07-08.
- Both devices available; sensor last seen 01:04:55, plug 01:05:31; LQI 245 / 247.
- Plug switched off and on once at about 01:03 with correct read-back; voltage reading back to 241.9 V.

## To collect in the morning

1. Ziggurat log since 01:00:41: warnings by kind, "did not ACK" count and its distribution over time, RCP resets,
   reconnects, timeouts.
2. Home Assistant history: report cadence and gaps for the sensor's temperature/humidity and the plug's voltage;
   any `unavailable` periods for either device.
3. Bridge output (reconnects, statistics) and whether the Mac stayed awake.
4. Board counters via `spinel_probe.py tcp://<mac-ip>:6638 stats` after stopping Ziggurat briefly
   (rx_good/bad, ack_late, ack_slack_min, tx_ok/no_ack/cca_failure, cca_busy, rx_overruns, hdlc_errors).
5. A plug off/on with read-back to confirm control still works.

## Results (collected 2026-12-26 09:21-09:24 UTC)

Soak window: 01:06:05 to 09:23:36 UTC, 8 h 17 min. Ended at the user's request.

### What the soak covered

The battery sensor rejoined through the plug at 01:03:21 (`StandardDeviceSecuredRejoin` from router 0xA00D),
so for the whole window the board had one radio neighbour, the plug, about half a metre away. Every frame the
coordinator received carried the plug's network frame counter (4,673 frames); the sensor's traffic arrived
relayed. This run therefore tests the board-to-plug link and the host chain, not a direct link to a sleepy
end device, and not range.

### Host chain

- Mac: no Sleep or Wake entry in `pmset -g log` after 2026-12-25 18:51; on mains at 100%.
- Bridge: one client connection for the whole run (process up 8 h 20 min, no reconnect lines).
- Ziggurat log (18,837 parsed lines back to 00:53:30; 17,354 in the window): 0 WARN and 0 ERROR in the window.
  The last warning is 01:01:08 (the plug's join) and the last RCP reset announcement is 01:00:49 (start-up).
  No gap longer than 20 s between log lines; 1,862 to 2,141 lines in each full hour.
- APS acknowledgements sent by the coordinator: 88 to 90 in every full hour, so traffic was steady all night.

### Devices as Home Assistant saw them

- No `unavailable` or `unknown` state for any of the 7 entities checked.
- Plug voltage: 1,920 recorded changes, median 9 s apart, longest 158 s, range 235.98 to 246.86 V.
- Sensor: 10 temperature changes (22.9 to 20.9 C, last at 06:19:18) and 5 humidity changes (56.9 to 61.9 %,
  last at 02:41:38). All 15 coincide with a frame in the Ziggurat log. The sensor reports on change, and Home
  Assistant records changes only, so this does not show whether an unchanged-value report was ever missed.
- At the end both devices available: sensor last seen 09:19:10 (LQI 247, RSSI -57), plug 09:22:02 (LQI 247,
  RSSI -68).
- Plug off/on at 09:23: service calls returned in 54 ms and 34 ms; the on/off attribute read back false, then
  true (26 ms and 49 ms).

### Board counters (read 09:23:51 with Ziggurat stopped)

A Spinel reset does not restart the chip, so the counters are cumulative since the board booted. The right-hand
column subtracts the 00:58 reading in `M6-zha-first-pairing.md`; it therefore also includes the plug's join at
01:01, before the soak baseline.

| Counter | 09:23:51 | Since 00:58 |
|---|---|---|
| rx_good | 10,732 | 10,055 |
| rx_bad_fcs | 32 | 31 (0.31 % of frames) |
| rx_filtered | 1,513 | not read at 00:58 |
| ack_sent | 3,859 | 3,245 |
| ack_late | 0 | 0 |
| ack_slack_min_us | 92 | unchanged |
| frames sent (tx_ok + tx_no_ack + tx_cca_failure) | 4,256 | 3,933 |
| tx_ok | 4,191 | 3,929 |
| tx_no_ack | 55 | 4 |
| tx_cca_failure | 10 | 0 |
| tx_attempts | 4,370 | 3,987 (54 more than frames) |
| cca_busy | 230 | 24 |
| rx_overruns | 0 | 0 |
| block_cycles_max | 30,377 | was 21,916 |
| spinel.hdlc_errors / rx_dropped / replies_lost / tx_rejected | 0 / 0 / 0 / 0 | 0 |

The 4 unacknowledged frames match the 4 "did not ACK" warnings at 01:01:07-08, so no frame failed for lack of
an ACK inside the soak window.

### Things to look at

1. **Some of our ACKs are not heard.** The host dropped 70 frames from the plug as repeats of a network frame
   counter it had just accepted (4 to 13 an hour, arriving 2 to 6 ms after the original), plus one duplicate
   APS frame from the sensor. The board logged every ACK as on time, so the likely reading is that the plug
   missed about 1.5 % of our ACKs and retransmitted. Nothing was lost. Transmit level and ACK waveform are
   uncalibrated; this is the number to improve.
   *Note, 2026-12-26: superseded by `M8-missed-acks.md`. Counted against unicast frames only, the rate is about
   2.6 %, not 1.5 %. The likely reading is no longer a weakness of our ACK: under generated traffic most misses fall in
   a slot that recurs every 104 ms and probably comes from the plug. That the overnight repeats had the same cause
   is not shown.*
2. **54 transmit retries in 3,933 frames** (1.4 %), all of which then succeeded apart from the 4 at 01:01.
3. **`block_cycles_max` reached 30,377**, about twice the 15,360-cycle budget for one 64 us block, at least once.
   `rx_overruns` stayed 0, so no samples were lost, but the cause is unknown.
4. **Route discovery to the coordinator's own address.** At 05:00:53 and 09:01:58 (4 h and 8 h after the stack
   started) the host asked Ziggurat to send to 0x0000; Ziggurat held the frame and ran six route discoveries,
   10 s each, which all expired. This is host software, not the radio, and had no visible effect on either
   device. Which request triggers it has not been identified.
5. 990 connections to Ziggurat's WebSocket port from 127.0.0.1 closed before the handshake, one every 30 s.
   Not investigated; it looks like a health probe.

### State after the run

Ziggurat app stopped (the Supervisor shows `error` because the service exited on SIGTERM, code 143); its boot
setting is still `auto`. Bridge stopped and port 6638 closed; `caffeinate` exited with it. Board still flashed
with `firmware/rcp` and plugged into the Mac. Both Zigbee devices will show as unavailable in Home Assistant
until the coordinator runs again.
