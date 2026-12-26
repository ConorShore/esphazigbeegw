#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Flash an already built ESP-IDF project with paced writes:  scripts/flash.sh firmware/bringup [baud]
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
B="$(cd "$1" && pwd)/build"
cd "$B"
exec python "$HERE/esptool_paced.py" --chip esp32s3 -p "${ESPPORT:?not set. Source scripts/env.sh with one board plugged in, or set it}" \
    -b "${2:-921600}" write-flash @flash_args
