# SPDX-License-Identifier: AGPL-3.0-or-later
"""Firmware updates for the ESP32-S3 and ESP32 Zigbee gateways while they stay plugged in."""
import re

__version__ = "0.1.5"  # also the "version" of config.yaml; compared with min_updater_version

_ADDRESS = re.compile(r"(?<![0-9A-Fa-f])(?:[0-9A-Fa-f]{2}([:-]))(?:[0-9A-Fa-f]{2}\1){4,6}[0-9A-Fa-f]{2}"
                      r"(?![0-9A-Fa-f])")
_BARE = re.compile(r"(?<![0-9A-Fa-f])(?:[0-9A-Fa-f]{16}|[0-9A-Fa-f]{12})(?![0-9A-Fa-f])")
_DEVICE = re.compile(r"/dev/[^\s'\",;:)\]]+")


def last4(address):
    """The last 4 hexadecimal digits of a MAC, HWADDR or serial number: all that may be logged."""
    text = address.hex() if isinstance(address, (bytes, bytearray)) else re.sub(r"[:-]", "", str(address))
    return text[-4:].lower()


def redact(text):
    """Text for a log: addresses cut to their last 4 digits, device paths removed (the names of USB
    serial ports contain the serial number of the bridge)."""
    text = _DEVICE.sub("<port>", str(text))
    text = _ADDRESS.sub(lambda m: "..." + last4(m.group()), text)
    return _BARE.sub(lambda m: "..." + last4(m.group()), text)
