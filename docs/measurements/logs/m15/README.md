# Logs of M15

Console output of `firmware/bringup_esp32` on the ESP32-DevKitC-V4, 2026-12-27, second session and later.
The first session was not logged.

Removed before committing: the per-frame lines (`F ...`: frames of other people's networks), the boot
messages and the start-up banner. Everything else is as the board printed it; lines starting with `>` are the
commands sent.

| File | Content | Build |
|---|---|---|
| `run2-gains-ch12.log` | gain sweep on channel 26 (not usable), then 3 x 20 s on channel 12 | default |
| `run3-survey.log` | 20 s on each of the 16 channels | default |
| `run4-survey60.log` | 3 x 20 s on channels 13, 14, 15, 17, 18 | default |
| `run5-p1.log` | demodulator cost and lateness | one search phase |
| `run6-p1.log` | the same with the statistics moved out of frames | one search phase |
| `run7-gains-ch15.log` | gain sweep on channel 15, calibrated and narrowest filter, 32 snapshots per step | default |
| `run8-uart-rxtest.log` | `scripts/uart_rxtest.py`, host-to-board bytes. Ends where the port dropped | default |
| `run9-uart-rxtest.log` | the same, complete, with the board on a port of the host | default |
| `run10-soak-ch21.log` | 90 x 20 s of continuous receive on channel 21 | default |
