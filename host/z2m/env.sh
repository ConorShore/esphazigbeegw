# shellcheck shell=sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Sourced by the scripts in this folder: locate Node 24 without changing the default node.
NODE_DIR="${NODE_DIR:-/opt/homebrew/opt/node@24/bin}"
if [ ! -x "$NODE_DIR/node" ]; then
    echo "Node 24 not found in $NODE_DIR. Install with 'brew install node@24' or set NODE_DIR." >&2
    exit 1
fi
# shellcheck disable=SC2034  # for the script that sources this
NODE="$NODE_DIR/node"
PATH="$NODE_DIR:$PATH"
export PATH
