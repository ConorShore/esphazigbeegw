# Logs of M16

Output of `host/tools/spinel_probe.py` and of two scripts that use its classes, with the ESP32-DevKitC-V4
and an ESP32-S3 board, both with the RCP firmware, 2026-12-28. Lines starting with `RCP:`
are the counters that the firmware of the sending side reports every 30 s. Per-frame lines are left out.

| File | Content |
|---|---|
| `run1-energy-scan.log` | energy scan of all channels with each board |
| `run2-listen-and-sniff.log` | 62 s on channel 18 before transmitting; the ESP32 sniffing 500 frames of the S3 |
| `run3-frames-to-the-s3.log` | 200 frames from the ESP32 to the S3 without acknowledgement request |
| `run4-acknowledged-both-ways.log` | frames with acknowledgement request in both directions, two builds |
| `run5-spectrum.log`, `run5-spectrum.csv` | spectrum of the ESP32's signal from raw snapshots of the S3 |
| `run6-level-steps.log` | the tone level raised in steps, level at the S3 after each |
| `run7-gain-steps.log` | the gain pair raised in steps, and the check of the reading's ceiling |
| `run8-acknowledged-raised-level.log` | frames with acknowledgement request both ways at the level chosen |
| `run9-first-pairing.log` | Zigbee2MQTT with the ESP32 as radio: start, a device joining, joining closed |
| `run10-three-hours.log` | the same network three hours later: the actions that arrived from the device |
