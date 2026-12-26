#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Find the serial port of the board: $ESPPORT if set, otherwise the only USB device with the vendor and
product ID of the board's CH343P bridge (1A86:55D3). Run it to print the port."""
import os
import sys

VID, PID = 0x1A86, 0x55D3


def find_port():
    """The device path. Exits with a message if no board or more than one is found."""
    if os.environ.get("ESPPORT"):
        return os.environ["ESPPORT"]
    from serial.tools import list_ports
    found = [p.device for p in list_ports.comports() if (p.vid, p.pid) == (VID, PID)]
    if len(found) != 1:
        what = "no board" if not found else f"{len(found)} boards"
        sys.exit(f"{what} found (USB ID {VID:04X}:{PID:04X}); name the serial port or set ESPPORT")
    return found[0]


if __name__ == "__main__":
    print(find_port())
