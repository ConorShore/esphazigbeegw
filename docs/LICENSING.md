# Licensing, third-party code and releases

Copyright (C) 2026 ConorShore.

This program is free software: you can redistribute it and/or modify it under the terms of the GNU
Affero General Public License as published by the Free Software Foundation, either version 3 of the
License, or (at your option) any later version. It is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A
PARTICULAR PURPOSE. See [LICENSE](../LICENSE).

This covers the source in this repository and any firmware built from it, except the four unmodified
files in `third_party/esp32s3-zigbee-sdr`, which stay under the MIT licence.

- The firmware links the `esp_sdr` radio driver (GPL-3.0-or-later) and the `sdr_os` shim
  (AGPL-3.0-or-later) from `jonathanmuller/NoModem`. Neither is stored here; `scripts/fetch-deps.sh`
  fetches them at build time.
- The PHY, the radio loop (`sdr_radio`) and the bring-up firmware include code adapted from
  `daniloc/esp32s3-zigbee-sdr` (MIT, Copyright (c) 2026 Danilo Campos). Its notice is kept in [firmware/components/README.md](../firmware/components/README.md) and
  [third_party/esp32s3-zigbee-sdr/LICENSE](../third_party/esp32s3-zigbee-sdr/LICENSE).
- If you run a modified version as a network service, the AGPL requires you to offer its source to
  the users of that service.

## Releases and their source

- Firmware builds are published as [GitHub releases](https://github.com/ConorShore/esphazigbeegw/releases) with tags that start
  with `fw-v`. Each contains:

  | File | Content |
  |---|---|
  | `esphazigbeegw-rcp-<version>.bin` | the application image, which the update app installs |
  | `esphazigbeegw-manifest.json` | version, checksums and source commits, read by the update app |
  | `esphazigbeegw-factory-<version>.zip` | everything for flashing a board by cable, with instructions |
  | `esphazigbeegw-source-<version>.tar.gz` | the complete corresponding source: this repository at the exact commit, NoModem at its pinned commit, the `sdkconfig` and build instructions |
  | `sdkconfig`, `LICENSE`, `THIRD-PARTY-NOTICES.txt`, `SHA256SUMS`, `esphazigbeegw-<version>.elf.gz` | build configuration, licence texts, checksums, debug symbols |

- To rebuild a release, unpack its source archive, install the ESP-IDF version named in the build instructions and follow them. The
  image contains its build date, so a rebuild is not identical byte for byte. If you distribute a build yourself, you must provide the
  same things for it: complete source, ESP-IDF version, sdkconfig and third-party notices.
- **Open question.** The image also links Espressif's closed PHY libraries. Whether that is compatible with distributing a
  binary covered by the GPL and AGPL has not been settled. The owner of this repository intends to publish builds knowing that. Providing the
  source above does not answer the question, and anyone who passes a build on faces it too.

## Credits

| Project | Role here | Licence |
|---|---|---|
| [ESPARGOS/esp-sdr](https://github.com/ESPARGOS/esp-sdr) | Origin of the `esp_sdr` driver | GPL-3.0-or-later |
| [jonathanmuller/NoModem](https://github.com/jonathanmuller/NoModem) | The `esp_sdr` version used here, which adds transmit, and the `sdr_os` shim | `esp_sdr`: GPL-3.0-or-later; `sdr_os`: AGPL-3.0-or-later |
| [daniloc/esp32s3-zigbee-sdr](https://github.com/daniloc/esp32s3-zigbee-sdr) | Zigbee end device on the same principle; starting point for the PHY | MIT |
| [ESP-IDF](https://github.com/espressif/esp-idf) | Framework and toolchain | Apache-2.0 |
| [esptool](https://github.com/espressif/esptool) | Writes the flash; used by the update app and `scripts/flash.sh` | GPL-2.0-or-later |
| [Ziggurat](https://github.com/zigpy/ziggurat) | Zigbee stack for ZHA, run separately | Apache-2.0 |
| [Zigbee2MQTT](https://github.com/Koenkk/zigbee2mqtt) | Zigbee host, run separately | GPL-3.0 |
| [zigbee-on-host](https://github.com/Nerivec/zigbee-on-host) | Zigbee stack behind the `zoh` adapter, run separately | GPL-3.0-or-later |
