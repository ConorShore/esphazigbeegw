# Commit names in image labels and older notes

The history was rewritten once before publication, to remove other people's radio traffic and local details, so
every commit got a new hash. Firmware images built before that carry the old hash in their version string, and the
logs show it. Those strings are left as they were; this table says which commit of this repository they mean.
`-dirty` means the image was built with uncommitted changes on top of that commit.

| Old name | Commit in this repository | Subject | Where the old name is or was used |
|---|---|---|---|
| `2f5ea04` | `1ceeba1` | Initial plan, research notes and repo skeleton | `App version` in `logs/thermostat-sweep-1.log` and `m2-logs/`; M1 |
| `0a8124d` | `31d9aba` | Add Wi-Fi coexistence measurements (M2) and thermostat receive sweep | `App version` (`0a8124d-dirty`) in `firmware/bringup/captures/m4a/`; M4a, M4b |
| `7a69857` | `41b5467` | Add RCP gateway firmware, real-time SDR radio layer and host bridge | older notes; M6 |
| `0eaacf3` | `b4755f5` | Record radio counters and second device (mains plug) pairing | older notes; M7 |
| `a9d796e` | `c23520b` | M7: overnight soak results (8 h 17 min, no failed frames) | example version string in `firmware/components/sdr_radio/host_test/xp_cases.h` |
| `e37b8bb` | `59880d0` | Add link-experiment build, bridge tap and analyser | image `0.1.0-xp0-e37b8bb`; M8 |
| `3660aa6` | `67e4bcc` | Rewrite README for a public audience; add developer guide and contributing notes | image `0.1.0-xp1-3660aa6`; M8 |
