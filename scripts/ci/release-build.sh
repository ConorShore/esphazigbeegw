#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Build the product firmware as a release and assemble what a release contains:
#   scripts/ci/release-build.sh [--all-targets] <version> [tag]
#   --all-targets  dry run only: also build, package and check the targets that releases do not contain yet
#              (TARGETS in scripts/ci/release_assets.py says which and why)
#   <version>  SemVer without build metadata, at most 16 characters, above 0.1.0, for instance 0.2.0 or 0.2.0-rc.1
#   [tag]      fw-v<version>, an annotated tag at HEAD whose message is the text of the release.
#              Without it this is a dry run with the same files and checks.
# Result in build/release: dist/ (the files of the release), report/ (release notes, summary), and for each
# target its build directory, sdkconfig and log: build, sdkconfig and build.log, with -<board> for all but the first.
# The build directories and sdkconfigs in firmware/ are not touched. Needs ESP-IDF v6.1.1 active (idf.py on PATH).
# The bills of materials of the update app are taken from build/ci-report/app, where scripts/ci/app-image.sh puts the one
# of the architecture it runs on. A dry run does without them; a release needs both.
#
# This script publishes nothing and creates no tag. .github/workflows/release.yml does the publishing, and
# only for a pushed fw-v tag. What the files are and which rules they must pass: scripts/ci/release_assets.py.
set -eu
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
cd "$ROOT"
ALL=
if [ "${1:-}" = --all-targets ]; then ALL=--all-targets; shift; fi
VERSION=${1:?usage: $0 [--all-targets] <version> [tag]}
TAG=${2:-}
command -v idf.py >/dev/null || { echo "ESP-IDF is not active: run  . scripts/env.sh  first" >&2; exit 1; }
python scripts/ci/release_assets.py --check-version "$VERSION" ${TAG:+--tag "$TAG"} $ALL

D=$ROOT/build/release
rm -rf "$D"
mkdir -p "$D"
scripts/fetch-deps.sh
# A fresh build directory and a fresh sdkconfig from the project's sdkconfig.defaults alone. ESP-IDF takes another
# list of defaults from the environment, so that is cleared; the sdkconfig is named on the command line.
unset SDKCONFIG_DEFAULTS SDKCONFIG
python scripts/ci/release_assets.py --list-targets $ALL > "$D/targets"
while read -r PROJECT BUILD CONFIG SBOM <&3; do
    LOG=$D/$BUILD.log
    # Warnings are errors, and a compiler the code has not been made clean with stops the build with a message
    # that says so (firmware/warnings/README.md).
    if ! idf.py -C "$PROJECT" -B "$D/$BUILD" -DSDKCONFIG="$D/$CONFIG" -DPROJECT_VER="$VERSION" -DZB_WERROR=on build > "$LOG" 2>&1; then
        tail -n 60 "$LOG"
        echo "release build of $PROJECT failed" >&2
        exit 1
    fi
    tail -n 3 "$LOG"
    [ "$SBOM" = - ] || python scripts/ci/sbom/sbom.py firmware --build-dir "$D/$BUILD" --out "$D/$SBOM"
done 3< "$D/targets"
python scripts/ci/release_assets.py --version "$VERSION" ${TAG:+--tag "$TAG"} $ALL --app-sboms build/ci-report/app --out "$D"
[ -z "${GITHUB_STEP_SUMMARY:-}" ] || cat "$D/report/summary.md" >> "$GITHUB_STEP_SUMMARY"
ls -l "$D/dist"
