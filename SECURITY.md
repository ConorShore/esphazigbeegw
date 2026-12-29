# Security

## Reporting a finding

Please report it privately through GitHub: on the page of this repository open **Security**, then **Report a vulnerability**
([direct link](https://github.com/ConorShore/esphazigbeegw/security/advisories/new)). Do not open a public issue for it. If the button is
missing, private reporting is not switched on; then open an issue that says only that you have something to report, without the details.

Useful in a report: the version or commit, what an attacker needs (radio range, access to the host, control of a server), the frame,
byte stream or file that shows it, and what happens. An input for one of the [fuzz targets](docs/DEVELOPMENT.md#9-tests) is ideal.
Leave out network keys, hardware addresses and other people's radio traffic.

This is a hobby project in the state of a proof of concept. There is no promised time for an answer and no reward.

A published vulnerability in somebody else's code that the project uses (ESP-IDF, Python packages, the base image of the update app) is
watched for separately: [docs/VULNERABILITIES.md](docs/VULNERABILITIES.md).

## Supported versions

Only the newest firmware release, the newest version of the update app, and the branch `main`.

## In scope

| Input | Who controls it | Code |
|---|---|---|
| Radio frames | anyone within radio range, without pairing | `firmware/components/zb_phy`, `zb_mac`, `sdr_radio` |
| Bytes on the serial port | the host and whatever runs on it | `firmware/components/spinel`, `board`, `firmware/rcp` |
| Release list, manifest and firmware file | GitHub, or someone between | `host/gateway_firmware`: `feed`, `image`, `job` |
| MQTT commands and answers of the Supervisor | the local Home Assistant | `host/gateway_firmware`: `mqtt`, `service`, `supervisor` |

Of interest above all: memory errors; a frame or a command that stops the gateway until it is restarted by hand; an acknowledgement for
a frame that was not for us; and anything that makes the update app write something other than the firmware file of the release, or
overwrite the only working firmware.

## Known limits, not findings

- **The radio can be jammed.** Interference on the channel stops any Zigbee network.
- **Address filtering is not authentication.** At this level sender addresses can be forged. Encryption and authentication of Zigbee are the task of
  the Zigbee stack on the host (Ziggurat, Zigbee2MQTT and others); please report faults there to those projects.
- **Whoever can open the serial port owns the gateway.** The link has no login, and the chip's boot loader accepts new firmware over it.
- **Firmware releases are not signed.** The update app checks SHA-256 sums that come from the same GitHub repository as the file. Someone who can
  publish releases there can publish firmware. Secure boot and flash encryption are not used.

## What is tested

Fuzz targets cover the code that reads these inputs: `zb_phy`, `zb_mac`, `spinel`, `sdr_radio`, `board` and `firmware/rcp`, and the update app's `feed`, `image`, `mqtt`, `service` and
`supervisor` ([how to run them](docs/DEVELOPMENT.md#9-tests), [results](docs/measurements/M12-fuzzing.md)). The workflow
[`fuzz.yml`](.github/workflows/fuzz.yml) runs them on pull requests that touch this code and every night.

**Not covered:** all of it runs on a computer, with a simulated receive engine, DAC and UART in place of the chip's. Timing, the hardware and its interrupts
are not tested in this way. The radio loop of the experimental ESP32 firmware (`firmware/components_esp32/sdr_radio`) has no target.
