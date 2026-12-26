# M7: overnight soak (started 2026-12-26 01:06:05 UTC)

## Setup at start

- Board on the development Mac, `firmware/rcp` as flashed by the verifier (rcp.bin sha1 eadf82cc...), repo at `0eaacf3`.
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

## Results

(to be filled in)
