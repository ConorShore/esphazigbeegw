#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Build and run the Ziggurat server on this machine. See README.md in this folder.
#
#   run-ziggurat.sh                                  # RCP behind host/tools/serial_bridge.py
#   RCP_DEVICE=/dev/serial/by-id/... run-ziggurat.sh # RCP on a serial port directly (Linux)
#
# Environment: ZIGGURAT_SRC (git clone of github.com/zigpy/ziggurat), RCP_DEVICE, BAUD, LISTEN,
# LOG_LEVEL. Nothing is downloaded or installed by this script except the crates cargo fetches.
set -eu

HERE=$(cd "$(dirname "$0")" && pwd)
ZIGGURAT_SRC=${ZIGGURAT_SRC:-$HERE/../../third_party/_fetched/ziggurat}
RCP_DEVICE=${RCP_DEVICE:-tcp://127.0.0.1:6638}
BAUD=${BAUD:-921600}
LISTEN=${LISTEN:-127.0.0.1:9999}
LOG_LEVEL=${LOG_LEVEL:-info}

die() { echo "run-ziggurat: $*" >&2; exit 1; }

command -v cargo >/dev/null 2>&1 || die "cargo (the Rust toolchain) is not installed.
  Ziggurat needs Rust 1.98 or newer: https://rustup.rs
  Or do not build it here: use the Ziggurat app on Home Assistant OS (see $HERE/README.md)."

[ -f "$ZIGGURAT_SRC/Cargo.toml" ] || die "no Ziggurat source in $ZIGGURAT_SRC
  git clone https://github.com/zigpy/ziggurat \"$ZIGGURAT_SRC\"   (or set ZIGGURAT_SRC)"

case $RCP_DEVICE in
    tcp://*|socket://*) ;;
    *)
        [ -e "$RCP_DEVICE" ] || die "no such serial device: $RCP_DEVICE"
        [ "$(uname)" != Darwin ] || echo "run-ziggurat: warning: on macOS a direct serial link \
corrupts long writes; run host/tools/serial_bridge.py and leave RCP_DEVICE unset" >&2
        ;;
esac

exec cargo run --release --locked --manifest-path "$ZIGGURAT_SRC/Cargo.toml" --bin ziggurat -- \
    --device "$RCP_DEVICE" --baudrate "$BAUD" --flow-control none \
    --listen "$LISTEN" --log-level "$LOG_LEVEL"
