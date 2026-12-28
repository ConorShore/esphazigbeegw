#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Build one firmware target and write its size report:  scripts/ci/firmware-build.sh <target>
#   rcp            firmware/rcp, the product
#   xp0 xp1 xp3    link-experiment images through scripts/build-xp.sh, which fails if fewer than 3,000 bytes
#                  stay free below the radio banks. Mode 2 is refused here: it transmits above the tested power.
#   bringup, bringup_coex   the bring-up projects
#   bringup_esp32  the bring-up project for the original ESP32, which does not use the fetched radio driver
#   rcp_esp32      the RCP firmware for the original ESP32, with that chip's own radio driver; as built here it
#                  does not transmit (CONFIG_SDR_RADIO_ESP32_TX_CHANNEL is 0)
#   target_check   tests/host/target_check, the pure C components compiled for the chip
# Needs ESP-IDF v6.1.1 active (idf.py on PATH). Builds only: no board, no port, nothing is flashed.
#
# Report: build/ci-report/firmware/<target>/ with summary.md (also appended to $GITHUB_STEP_SUMMARY if set),
# size.json, size.txt, size-archives.txt, map-excerpt.txt and build.log; for rcp also the bill of materials,
# esphazigbeegw-rcp.cdx.json (scripts/ci/sbom/sbom.py). Text only. The image itself
# (.bin, .elf) stays in the build directory and is never copied there: see .github/workflows/firmware.yml.
set -eu
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
cd "$ROOT"
TARGET=${1:-}
BANKS=0x3fcb0000 # the capture hardware owns 192 KiB from here (docs/DEVELOPMENT.md section 11)
DEPS=1           # the fetched radio driver is needed
MIN_FREE=3000    # the gate of scripts/build-xp.sh, repeated for the report
case $TARGET in
rcp) DIR=firmware/rcp; NAME=rcp; RADIO=1 ;;
xp0 | xp1 | xp3) DIR=build/$TARGET; NAME=rcp; RADIO=1 ;;
bringup | bringup_coex) DIR=firmware/$TARGET; NAME=$TARGET; RADIO=1 ;;
# The ESP32's capture area is 64 KiB at another address (docs/research/09-esp32-wroom-32e.md).
bringup_esp32 | rcp_esp32) DIR=firmware/$TARGET; NAME=$TARGET; RADIO=1; DEPS=0; BANKS=0x3ffe8000 ;;
target_check) DIR=tests/host/target_check; NAME=zb_target_check; RADIO=0 ;;
xp2) echo "Mode 2 is not built in CI: it transmits above the highest power step tried (scripts/build-xp.sh)" >&2; exit 2 ;;
*) echo "usage: $0 <rcp|rcp_esp32|xp0|xp1|xp3|bringup|bringup_coex|bringup_esp32|target_check>" >&2; exit 2 ;;
esac
B=$DIR/build
command -v idf.py >/dev/null || { echo "ESP-IDF is not active: run  . scripts/env.sh  first" >&2; exit 1; }
unset XP_ALLOW_HIGH_POWER
# Warnings in our own code are errors, and a compiler the code has not been made clean with stops the
# configuration with a message that says so (firmware/warnings/README.md). ZB_WERROR=off to look around.
export ZB_WERROR="${ZB_WERROR:-on}"
[ -z "${GITHUB_OUTPUT:-}" ] || echo "build_dir=$B" >> "$GITHUB_OUTPUT"
R=$ROOT/build/ci-report/firmware/$TARGET
rm -rf "$R"
mkdir -p "$R"

[ $RADIO = 0 ] || [ $DEPS = 0 ] || scripts/fetch-deps.sh
STATUS=0
case $TARGET in
xp*) scripts/build-xp.sh "${TARGET#xp}" > "$R/build.log" 2>&1 || STATUS=$? ;;
*) idf.py -C "$DIR" -DZB_WERROR="$ZB_WERROR" build > "$R/build.log" 2>&1 || STATUS=$? ;;
esac
# The whole log is in the report; the console gets the end, where an error or the size line is.
tail -n 40 "$R/build.log"

MAP=$B/$NAME.map
BIN=$B/$NAME.bin
if [ ! -f "$MAP" ] || [ ! -f "$BIN" ]; then
    echo "$TARGET: build failed before linking (exit $STATUS)" >&2
    printf '### %s\n\nBuild failed before linking. See build.log in the report artifact.\n' "$TARGET" > "$R/summary.md"
    [ -z "${GITHUB_STEP_SUMMARY:-}" ] || cat "$R/summary.md" >> "$GITHUB_STEP_SUMMARY"
    exit $((STATUS ? STATUS : 1))
fi

python -m esp_idf_size --format text "$MAP" > "$R/size.txt"
python -m esp_idf_size --format text --archives "$MAP" > "$R/size-archives.txt"
{
    sed -n '/^Memory Configuration/,/^\*default\*/p' "$MAP"
    echo
    echo "Symbols that bound static data and IRAM code:"
    grep -E '^ +0x[0-9a-f]+ +(_iram_start|_iram_text_end|_iram_end|_data_start|_noinit_end|_bss_start|_bss_end|_heap_start) ' "$MAP" |
        awk '{ print $1, $2 }'
} > "$R/map-excerpt.txt"

IMAGE=$(wc -c < "$BIN" | tr -d ' ')
SLOT=$(sed -n 's/.*Smallest app partition is \(0x[0-9a-f]*\) bytes.*/\1/p' "$R/build.log" | tail -n 1)
SLOT=${SLOT:+$((SLOT))}
END=$(awk '$2 == "_bss_end" { print $1; exit }' "$MAP")
if [ $RADIO = 1 ]; then
    FREE=$((BANKS - END))
    case $TARGET in
    xp*) [ "$FREE" -ge $MIN_FREE ] && GATE=pass || GATE=FAIL ;;
    *) [ "$FREE" -ge $MIN_FREE ] && GATE="not gated" || GATE="not gated, below $MIN_FREE" ;;
    esac
else
    FREE=
    GATE="no radio"
fi
[ $STATUS = 0 ] || GATE="$GATE (build script exit $STATUS)"
VERSION=$(git describe --always --dirty 2>/dev/null || echo unknown)

cat > "$R/size.json" <<EOF
{
  "target": "$TARGET",
  "commit": "$VERSION",
  "image_bytes": $IMAGE,
  "app_partition_bytes": ${SLOT:-null},
  "bss_end": "$END",
  "radio_banks": $([ $RADIO = 1 ] && echo "\"$BANKS\"" || echo null),
  "free_below_radio_banks": ${FREE:-null},
  "min_free": $([ "${TARGET#xp}" != "$TARGET" ] && echo $MIN_FREE || echo null),
  "gate": "$GATE"
}
EOF

{
    echo "### Firmware size: $TARGET"
    echo
    echo "| Target | Image | App partition | \`_bss_end\` | Free below \`$BANKS\` | RAM gate ($MIN_FREE bytes) |"
    echo "|---|---:|---:|---|---:|---|"
    echo "| \`$TARGET\` | $IMAGE bytes | ${SLOT:+$((IMAGE * 100 / SLOT)) % of $SLOT} | \`$END\` | ${FREE:+$FREE bytes} | $GATE |"
    echo
    echo "<details><summary>Memory use by type (idf.py size)</summary>"
    echo
    echo '```'
    sed '/^Note: /d' "$R/size.txt"
    echo '```'
    echo
    echo "</details>"
    echo
} > "$R/summary.md"
[ -z "${GITHUB_STEP_SUMMARY:-}" ] || cat "$R/summary.md" >> "$GITHUB_STEP_SUMMARY"
echo "$TARGET: image $IMAGE bytes, _bss_end $END${FREE:+, $FREE bytes free below $BANKS}, gate: $GATE"

# What is in the product, and a stop if the build contains a part that the list does not name.
if [ "$TARGET" = rcp ] && [ $STATUS = 0 ]; then
    python scripts/ci/sbom/sbom.py firmware --build-dir "$B" --out "$R/esphazigbeegw-rcp.cdx.json" || STATUS=$?
fi

# Nothing executable may reach the report: it is uploaded.
if find "$R" -type f \( -name '*.bin' -o -name '*.elf' -o -name '*.map' \) | grep -q .; then
    echo "$TARGET: a binary or a full map is in the report directory" >&2
    exit 1
fi
exit $STATUS
