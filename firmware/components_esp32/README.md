# Components for the original ESP32

Used by `firmware/rcp_esp32` only. The ESP32-S3 build does not see this directory.

| Component | What |
|---|---|
| `sdr_radio` | The radio driver for the ESP32-D0WD-V3 behind the interface of `firmware/components/sdr_radio` (`sdr_radio.h`, `rcp_radio_ops_t`). Own radio loop (`src/sdr_rt_esp32.c`) and the frame-to-tone-step module (`src/zb_msk.c`, host-tested in `tests/host/zb_msk`). The host-side operations are the S3 driver's `sdr_ops.c`, compiled unchanged |
| `board` | ESP32-DevKitC-V4: the S3 board's UART and log code with this board's pins |

Why a second driver instead of one with a chip layer: the S3 image must not change while this port is
on the bench. Merging the two loops is described in `docs/research/10-esp32-port-design.md`.
