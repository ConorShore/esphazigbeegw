#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Build the container image of the update app (host/gateway_firmware) as the Home Assistant Supervisor does on
# the machine that installs it, and start the program inside it:
#   scripts/ci/app-image.sh
# The Supervisor builds the Dockerfile in the app's folder for the machine's own architecture and passes
# BUILD_VERSION and BUILD_ARCH; this does the same with plain "docker build". The architecture is that of the
# Docker daemon: aarch64 (a Raspberry Pi, or an Apple silicon Mac) or amd64. Needs Docker and the network.
# The image, zbgw-ci-app:<arch>, is removed afterwards. Logs go to build/ci-report/app, and with them the bill of
# materials of the image, esphazigbeegw-update-app-<arch>.cdx.json (scripts/ci/sbom/sbom.py; needs python3).
set -eu
cd "$(dirname "$0")/../.."
APP=host/gateway_firmware
REPORT=build/ci-report/app
mkdir -p "$REPORT"
case $(docker version --format '{{.Server.Arch}}') in
arm64) ARCH=aarch64 ;;
amd64) ARCH=amd64 ;;
*) echo "app-image: the app is made for aarch64 and amd64 only (config.yaml)" >&2; exit 1 ;;
esac
VERSION=$(sed -n 's/^version: "\([^"]*\)".*/\1/p' "$APP/config.yaml")
IMAGE=zbgw-ci-app:$ARCH
trap 'docker image rm "$IMAGE" > /dev/null 2>&1 || true' EXIT

if ! docker build --progress plain --build-arg BUILD_VERSION="$VERSION" --build-arg BUILD_ARCH="$ARCH" -t "$IMAGE" "$APP" \
    > "$REPORT/build-$ARCH.log" 2>&1; then
    tail -n 60 "$REPORT/build-$ARCH.log"
    echo "app-image: docker build failed" >&2
    exit 1
fi
# No network and no device: --help, then what --help does not import (the flasher and MQTT are loaded late).
if ! docker run --rm --network none -w /opt/app --entrypoint sh "$IMAGE" -ec '
    python3 --version
    python3 -m gateway_firmware --help
    python3 -c "import esptool.cmds, paho.mqtt.client, serial; from gateway_firmware import board, mqtt, service"
    test -f /etc/s6-overlay/s6-rc.d/updater/run
    ' > "$REPORT/run-$ARCH.log" 2>&1; then
    cat "$REPORT/run-$ARCH.log"
    echo "app-image: the program does not start in the image" >&2
    exit 1
fi
cat "$REPORT/run-$ARCH.log"
python3 scripts/ci/sbom/sbom.py image --image "$IMAGE" --arch "$ARCH" --build-log "$REPORT/build-$ARCH.log" \
    --out "$REPORT/esphazigbeegw-update-app-$ARCH.cdx.json"
echo "app image $VERSION for $ARCH: built, and the program starts in it" | tee "$REPORT/result-$ARCH.log"
