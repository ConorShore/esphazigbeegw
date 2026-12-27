#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Source this file (sh, bash or zsh) to get the ESP-IDF 6.1.1 toolchain:  . scripts/env.sh
# SSL_CERT_FILE: the python.org Python for macOS ships without a configured CA bundle.
export SSL_CERT_FILE="${SSL_CERT_FILE:-/etc/ssl/cert.pem}"
export IDF_PATH="${IDF_PATH:-$HOME/esp/esp-idf-v6.1.1}"
# shellcheck source=/dev/null
. "$IDF_PATH/export.sh" >/dev/null
# ESPPORT: kept if set, otherwise the only USB device with the ID of the board's CH343P bridge. Building
# needs no board, so a failed search is only reported. Same rule as host/tools/find_port.py, repeated
# here because a sourced POSIX script cannot tell where it is. pyserial comes with ESP-IDF.
if [ -z "${ESPPORT:-}" ]; then
    if ESPPORT=$(python -c '
import sys
from serial.tools import list_ports
found = [p.device for p in list_ports.comports() if (p.vid, p.pid) == (0x1A86, 0x55D3)]
if len(found) != 1:
    sys.exit("env.sh: ESPPORT not set: %s found (USB ID 1A86:55D3). Set it yourself before flashing."
             % ("no board" if not found else "%d boards" % len(found)))
print(found[0])'); then
        export ESPPORT
    else
        unset ESPPORT
    fi
fi
