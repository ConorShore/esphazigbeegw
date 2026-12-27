#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Build the product firmware as a release and assemble what a release contains:
#   scripts/ci/release-build.sh <version> [tag]
#   <version>  SemVer without build metadata, at most 16 characters, above 0.1.0, for instance 0.2.0 or 0.2.0-rc.1
#   [tag]      fw-v<version>, an annotated tag at HEAD whose message is the text of the release.
#              Without it this is a dry run with the same files and checks.
# Result in build/release: dist/ (the files of the release), report/ (release notes, summary), build.log.
# firmware/rcp/build and its sdkconfig are not touched. Needs ESP-IDF v6.1.1 active (idf.py on PATH).
# The bills of materials of the update app are taken from build/ci-report/app, where scripts/ci/app-image.sh puts the one
# of the architecture it runs on. A dry run does without them; a release needs both.
#
# This script publishes nothing and creates no tag. .github/workflows/release.yml does the publishing, and
# only for a pushed fw-v tag. What the files are and which rules they must pass: scripts/ci/release_assets.py.
set -eu
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
cd "$ROOT"
VERSION=${1:?usage: $0 <version> [tag]}
TAG=${2:-}
command -v idf.py >/dev/null || { echo "ESP-IDF is not active: run  . scripts/env.sh  first" >&2; exit 1; }
python scripts/ci/release_assets.py --check-version "$VERSION" ${TAG:+--tag "$TAG"}

D=$ROOT/build/release
rm -rf "$D"
mkdir -p "$D"
scripts/fetch-deps.sh
# A fresh build directory and a fresh sdkconfig from firmware/rcp/sdkconfig.defaults alone. ESP-IDF takes another
# list of defaults from the environment, so that is cleared; the sdkconfig is named on the command line.
unset SDKCONFIG_DEFAULTS SDKCONFIG
# Warnings are errors, and a compiler the code has not been made clean with stops the build with a message
# that says so (firmware/warnings/README.md).
if ! idf.py -C firmware/rcp -B "$D/build" -DSDKCONFIG="$D/sdkconfig" -DPROJECT_VER="$VERSION" -DZB_WERROR=on build > "$D/build.log" 2>&1; then
    tail -n 60 "$D/build.log"
    echo "release build failed" >&2
    exit 1
fi
tail -n 3 "$D/build.log"
python scripts/ci/sbom/sbom.py firmware --build-dir "$D/build" --out "$D/firmware.cdx.json"
python scripts/ci/release_assets.py --version "$VERSION" ${TAG:+--tag "$TAG"} \
    --build-dir "$D/build" --sdkconfig "$D/sdkconfig" --sbom "$D/firmware.cdx.json" --app-sboms build/ci-report/app --out "$D"
[ -z "${GITHUB_STEP_SUMMARY:-}" ] || cat "$D/report/summary.md" >> "$GITHUB_STEP_SUMMARY"
ls -l "$D/dist"
