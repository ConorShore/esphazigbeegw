# rcp_sim

The RCP without the radio hardware: the real `spinel` and `zb_mac` components, a simulated radio
(`radio.c`) and scripted devices, on a TCP port (127.0.0.1 only) or a PTY.

    build/host/rcp_sim/rcp_sim --tcp 9999 --script peers.sim        # then tcp://127.0.0.1:9999
    .venv/bin/python host/tools/spinel_probe.py tcp://127.0.0.1:9999 info

| Option | Meaning |
|---|---|
| `--tcp PORT` | listen; 0 picks a free port, printed on stdout. A new client replaces the old one |
| `--pty PATH` | create a PTY and a symbolic link to it. On macOS open it with a POSIX rate (115200) |
| `--script FILE` | peers and events, below |
| `--fast` | do not wait for the wall clock; same seed and script give the same log |
| `--seed N`, `--noise DBM`, `--ack-delay US` | defaults 1, -95, 192 |
| `--announce` | announce a power-on reset at every connection, like a board reset by opening its port |
| `--log FILE` | default stderr |
| `--ideal-phy` | the default: whole frames, no samples |
| `--wave`, `--cfo HZ`, `--invert`, `--seam-garbage N` | only with `-DRCP_SIM_WAVEFORM=ON`: all frames pass through `zb_mod`, a 16 MS/s air model and `zb_demod` |

The exit code is 1 if a script expectation failed.

## Scripts

One statement per line, `#` starts a comment. Addresses are hexadecimal. Frames are given without
FCS. An `expect` counts events from its time on; without `count` it wants at least one.

    peer NAME channel=15 [short=1234] [ext=00124B0001020304] [pan=1062] [rssi=-55]
              [ack=on|off] [ack_delay=192] [cfo=0] [beacon=on|off]     # beacon: answers requests
    at 100ms NAME send HEX [retries=3]
    at 1s    NAME poll [src=short|ext] [pan=1062] [every=500ms]        # MAC Data Request to 0x0000
    at 1s    NAME join [capability=80]    # beacon request, association, polls for the response
    at 1s    NAME ack on|off
    at 1s    NAME channel 20
    at 1s    noise DBM DURATION channel=15
    at 1s    host HEX                     # Spinel payload as if from the host, spaces allowed
    at 1s    expect ack  [from=rcp|NAME] [to=rcp|NAME] [fp=0|1]        [within=1ms] [count=N]
    at 1s    expect tx   match=HEX        # start of a PSDU sent by the RCP
    at 1s    expect host match=HEX        # start of a Spinel payload to the host
    at 1s    expect peer NAME EVENT       # acked noack data nodata beacon joined joinfail
    at 9s    quit

## Tests

Every `scripts/*.sim` is a ctest. `test_probe.py` (pytest from `.venv`) runs
`host/tools/spinel_probe.py` and raw conversations, among them the start-up bytes of zigbee-on-host
and Ziggurat. `test_liveness.py` sends random valid commands and checks that each is answered once
(`LIVENESS_SEEDS`, `LIVENESS_SECONDS`, `RCP_SIM_WAVE=1`). `zoh_driver.mjs` runs the real zigbee-on-host driver if Node 24 and
`host/z2m/node_modules` are present.

## Not modelled

Core 1 load, DAC banks and staging, so an ACK here is never late unless `--ack-delay` says so. The
switching times (75 us front end, 4 ms retune) are the estimates of `docs/INTERFACES.md`.
