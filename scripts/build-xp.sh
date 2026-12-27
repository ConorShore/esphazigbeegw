#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Build a link-experiment image of firmware/rcp:  scripts/build-xp.sh <mode>     (mode 0..3, see
# firmware/components/sdr_radio/Kconfig, SDR_RADIO_LINK_EXP_MODE)
#
# Result: build/xp<mode>/build, with its own sdkconfig, so the product build in firmware/rcp is not touched.
# Flash with  scripts/flash.sh build/xp<mode>  and put the product back afterwards.
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
MODE=${1:-}
MIN_FREE=3000            # bytes that must remain below the radio banks
BANKS=0x3fcb0000
case $MODE in
0 | 1 | 3) ;;
2)
    if [ "${XP_ALLOW_HIGH_POWER:-}" != 1 ]; then
        echo "Mode 2 transmits at power steps 10 and 12, above anything tried on this board, and the radio" >&2
        echo "path has had no compliance testing. Only with the owner's agreement: XP_ALLOW_HIGH_POWER=1" >&2
        exit 1
    fi ;;
*)
    echo "usage: $0 <mode 0|1|2|3>" >&2
    exit 2 ;;
esac
command -v idf.py >/dev/null || { echo "run  . scripts/env.sh  first" >&2; exit 1; }

D=$ROOT/build/xp$MODE
B=$D/build
mkdir -p "$D"
cat > "$D/defaults" <<EOF
CONFIG_SDR_RADIO_LINK_EXP=y
CONFIG_SDR_RADIO_LINK_EXP_MODE=$MODE
CONFIG_SDR_RADIO_RETRY_GAP_US=0
EOF
rm -f "$D/sdkconfig" # defaults do not change an existing one
VER=$(git -C "$ROOT" describe --always --dirty 2>/dev/null || echo unknown)
idf.py -C "$ROOT/firmware/rcp" -B "$B" -DSDKCONFIG="$D/sdkconfig" \
    -DSDKCONFIG_DEFAULTS="$ROOT/firmware/rcp/sdkconfig.defaults;$D/defaults" \
    -DPROJECT_VER="0.1.0-xp$MODE-$VER" ${ZB_WERROR:+-DZB_WERROR="$ZB_WERROR"} build

grep -qx CONFIG_SDR_RADIO_LINK_EXP=y "$D/sdkconfig"
grep -qx "CONFIG_SDR_RADIO_LINK_EXP_MODE=$MODE" "$D/sdkconfig"
END=$(awk '$2 == "_bss_end" { print $1; exit }' "$B/rcp.map")
FREE=$((BANKS - END))
echo "xp$MODE: _bss_end $END, $FREE bytes free below $BANKS, image $(wc -c < "$B/rcp.bin" | tr -d ' ') bytes"
if [ "$FREE" -lt "$MIN_FREE" ]; then
    echo "xp$MODE: less than $MIN_FREE bytes free, do not flash" >&2
    exit 1
fi
