# esphazigbeegw

A Zigbee gateway for Home Assistant on a plain ESP32-S3, which has no 802.15.4 radio: the Wi-Fi
radio is driven as a software-defined radio and Zigbee's 2.4 GHz O-QPSK waveform is generated and
decoded in software. The board acts as an OpenThread-style radio co-processor (Spinel over USB
serial); the Zigbee stack runs on the host in Zigbee2MQTT (`zoh` adapter) or ZHA (Ziggurat).

Status: experimental, under construction. See [docs/PLAN.md](docs/PLAN.md) and the research notes
in [docs/research](docs/research). The radio path uses undocumented hardware features and has had
no RF compliance testing.

Target board: Waveshare ESP32-S3-LCD-1.28.

## Licence

AGPL-3.0-or-later; see [LICENSE](LICENSE). This covers the source in this repository and any firmware
built from it.

- The firmware links the `esp_sdr` radio driver (GPL-3.0-or-later) and the `sdr_os` shim
  (AGPL-3.0-or-later) from `jonathanmuller/NoModem`. Neither is stored here; `scripts/fetch-deps.sh`
  fetches them at build time.
- The PHY includes code adapted from `daniloc/esp32s3-zigbee-sdr` (MIT, Copyright (c) 2026 Danilo
  Campos). Its notice is kept in [firmware/components/README.md](firmware/components/README.md) and
  [third_party/esp32s3-zigbee-sdr/LICENSE](third_party/esp32s3-zigbee-sdr/LICENSE).
- If you run a modified version as a network service, the AGPL requires you to offer its source to
  the users of that service.
