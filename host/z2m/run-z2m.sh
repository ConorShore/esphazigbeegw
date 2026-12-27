#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Run Zigbee2MQTT (adapter: zoh) from this folder's node_modules with Node 24.
#
#   ./run-z2m.sh                                   real board, data in host/z2m-data
#   RCP_PORT=tcp://127.0.0.1:PORT ./run-z2m.sh     simulator/bridge, data in host/z2m-data/tcp
#
# env: RCP_PORT, MQTT_SERVER, Z2M_DATA, NODE_DIR, START_ATTEMPTS (default 3)
set -eu
umask 077 # the data folder holds the network key (zoh.save, database, logs)
HERE=$(cd "$(dirname "$0")" && pwd)
# shellcheck source=env.sh
. "$HERE/env.sh"
[ -d "$HERE/node_modules/zigbee2mqtt" ] || { echo "Run first: cd $HERE && PATH=$NODE_DIR:\$PATH npm ci" >&2; exit 1; }

if [ -z "${Z2M_DATA:-}" ]; then
    Z2M_DATA="$HERE/../z2m-data"
    case "${RCP_PORT:-}" in tcp://*) Z2M_DATA="$Z2M_DATA/tcp" ;; esac
fi
mkdir -p "$Z2M_DATA"
Z2M_DATA=$(cd "$Z2M_DATA" && pwd)
"$NODE" "$HERE/init-config.mjs" "$Z2M_DATA"

# Start the embedded broker if the config points at localhost and nothing is listening there.
BROKER_PID=""
if grep -Eq '^[[:space:]]+server:[[:space:]]*mqtt://(127\.0\.0\.1|localhost):1883[[:space:]]*$' "$Z2M_DATA/configuration.yaml" &&
    ! nc -z 127.0.0.1 1883 >/dev/null 2>&1; then
    (cd "$HERE" && exec "$NODE" broker.mjs 1883) &
    BROKER_PID=$!
    sleep 1
fi

# GIT_DIR: without it Z2M compares the current git commit with its build hash and, if this project
# is a git repository, tries to rebuild itself with pnpm.
export GIT_DIR=/dev/null
export ZIGBEE2MQTT_DATA="$Z2M_DATA"
export Z2M_ONBOARD_NO_SERVER=1
trap 'STOP=1; [ -z "$Z2M_PID" ] || kill -INT "$Z2M_PID" 2>/dev/null || true' INT TERM
trap '[ -z "$BROKER_PID" ] || kill "$BROKER_PID" 2>/dev/null || true' EXIT

# Retry a failed start: opening the port may reset the board, and zoh gives up after one 10 s
# timeout. (Z2M_WATCHDOG does not help: it only acts after a first successful start.)
ATTEMPTS="${START_ATTEMPTS:-3}"
STOP=0
Z2M_PID=""
N=1
while :; do
    "$NODE" "$HERE/node_modules/zigbee2mqtt/index.js" &
    Z2M_PID=$!
    STATUS=0
    while :; do
        if wait "$Z2M_PID"; then STATUS=0; else STATUS=$?; fi
        kill -0 "$Z2M_PID" 2>/dev/null || break # wait also returns when a trap fires
    done
    if [ "$STATUS" -eq 0 ] || [ "$STOP" -eq 1 ] || [ "$N" -ge "$ATTEMPTS" ]; then break; fi
    N=$((N + 1))
    echo "Zigbee2MQTT exited with status $STATUS; attempt $N of $ATTEMPTS in 3 s" >&2
    sleep 3
    [ "$STOP" -eq 0 ] || break
done
exit "$STATUS"
