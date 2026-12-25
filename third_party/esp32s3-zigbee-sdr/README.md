# esp32s3-zigbee-sdr (vendored excerpt)

- Origin: https://github.com/daniloc/esp32s3-zigbee-sdr
- Commit: `c87432a5798fa311e536ee1fff9355253b175e5c`
- Licence: MIT, see `LICENSE`
- Files: `src/phy.h`, `src/live.h`, `src/uplink.h`, `src/radio.h`, unmodified.

These are the reference copies. `phy.h` is included directly. `live.h`, `uplink.h` and `radio.h`
are Arduino code and are not compiled; adapted versions live in our own source tree (for example
`firmware/bringup/main/zrx.h`) and carry an attribution header.

The radio driver these files call (`esp_sdr`) is not part of this excerpt and is not MIT; see
`scripts/fetch-deps.sh`.
