# Firmware components

| Directory | What | ESP-IDF needed | Core |
|---|---|---|---|
| `zb_phy/` | chips, FCS, modulator, streaming demodulator, energy | no | 1 (rendering: either) |
| `zb_mac/` | radio boundary types, frame filter, ACK decision, source match, TX queue, CSMA and retries | no | 1, with writers on 0 |
| `spinel/` | HDLC-lite, Spinel codec, RCP property handling | no | 0 |
| `sdr_radio/` | real-time loop on esp_sdr, implements `rcp_radio_ops_t` | yes | 1 |
| `board/` | UART transport, LCD, pins | yes | 0 |

The first three are pure C11 and build both ways from the same `CMakeLists.txt`. Contract:
`docs/INTERFACES.md` and the headers. Sources marked `STUB` are not implemented yet.

Host build and tests (from the repository root):

    cmake -S tests/host -B build/host -G Ninja && cmake --build build/host
    ctest --test-dir build/host --output-on-failure

`-DZB_SANITIZE=thread` checks the lock-free code, `-DZB_SANITIZE=` builds without sanitizers.

ESP32-S3 compile check, without a board:

    . scripts/env.sh && idf.py -C tests/host/target_check build

`zb_phy`, `sdr_radio` (`src/sdr_rt.c`), `firmware/bringup` and `firmware/bringup_coex` include code
adapted from `daniloc/esp32s3-zigbee-sdr` (MIT, Copyright (c) 2026 Danilo Campos); see the notice below
and in the file headers.

> Permission is hereby granted, free of charge, to any person obtaining a copy of this software and
> associated documentation files (the "Software"), to deal in the Software without restriction,
> including without limitation the rights to use, copy, modify, merge, publish, distribute,
> sublicense, and/or sell copies of the Software, and to permit persons to whom the Software is
> furnished to do so, subject to the following conditions: The above copyright notice and this
> permission notice shall be included in all copies or substantial portions of the Software.
> THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT
> NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
> NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM,
> DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT
> OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
