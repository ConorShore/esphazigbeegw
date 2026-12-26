#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Fetch pinned third-party sources that are NOT vendored in this repository.
#   scripts/fetch-deps.sh [local-NoModem-clone]
# The optional argument (or $NOMODEM_SRC) is a local clone to copy from instead of GitHub.
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
DEST="$ROOT/third_party/_fetched/NoModem"
URL=https://github.com/jonathanmuller/NoModem.git
REV=894ad5ba5fbcc533729b2a003d1a88e1adf56fc5
SRC=${1:-${NOMODEM_SRC:-$URL}}

if [ "$(git -C "$DEST" rev-parse --show-toplevel 2>/dev/null || true)" = "$DEST" ] &&
   [ "$(git -C "$DEST" rev-parse HEAD)" = "$REV" ]; then
    if [ -n "$(git -C "$DEST" status --porcelain)" ]; then
        echo "error: $DEST has local modifications" >&2; exit 1
    fi
    echo "NoModem $REV already present"; exit 0
fi
if [ -e "$DEST" ]; then
    echo "error: $DEST exists but is not NoModem at $REV; move it away first" >&2; exit 1
fi
mkdir -p "$DEST"
git -C "$DEST" init -q
git -C "$DEST" fetch -q --depth 1 "$SRC" "$REV"
git -C "$DEST" checkout -q --detach FETCH_HEAD
[ "$(git -C "$DEST" rev-parse HEAD)" = "$REV" ] || { echo "error: wrong revision" >&2; exit 1; }
echo "NoModem $REV fetched into $DEST"
