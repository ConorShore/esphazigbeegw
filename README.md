# esphazigbeegw

A Zigbee gateway for Home Assistant on a plain ESP32-S3, which has no 802.15.4 radio: the Wi-Fi
radio is driven as a software-defined radio and Zigbee's 2.4 GHz O-QPSK waveform is generated and
decoded in software. The board acts as an OpenThread-style radio co-processor (Spinel over USB
serial); the Zigbee stack runs on the host in Zigbee2MQTT (`zoh` adapter) or ZHA (Ziggurat).

Status: experimental, under construction. See [docs/PLAN.md](docs/PLAN.md) and the research notes
in [docs/research](docs/research). The radio path uses undocumented hardware features and has had
no RF compliance testing.

Target board: Waveshare ESP32-S3-LCD-1.28.
