#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Source this file to get the ESP-IDF 6.1.1 toolchain:  . scripts/env.sh
# SSL_CERT_FILE: the python.org Python on this Mac ships without a configured CA bundle.
export SSL_CERT_FILE="${SSL_CERT_FILE:-/etc/ssl/cert.pem}"
export IDF_PATH="${IDF_PATH:-$HOME/esp/esp-idf-v6.1.1}"
export ESPPORT="${ESPPORT:-/dev/cu.usbmodemXXXX}"
. "$IDF_PATH/export.sh" >/dev/null
