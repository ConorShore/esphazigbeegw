#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Compile the code that the seven targets of firmware-build.sh never see, because its build option is off
# in all of them:  scripts/ci/firmware-options.sh
#   SDR_RADIO_ACK_SELFTEST, BOARD_UART_BAUD_460800, and the four deliberate faults RCP_TEST_FAULT_*.
# Only our own components of firmware/rcp are compiled (board, sdr_radio, spinel, zb_mac, zb_phy, main), with
# the warning lists and warnings as errors (firmware/warnings/README.md). Nothing is linked: no image comes
# out of this, so none of these configurations can reach a board from here.
# Needs ESP-IDF v6.1.1 active (idf.py on PATH). Logs: build/ci-report/firmware/options/<name>.log
set -eu
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
cd "$ROOT"
command -v idf.py >/dev/null || { echo "ESP-IDF is not active: run  . scripts/env.sh  first" >&2; exit 1; }
export ZB_WERROR="${ZB_WERROR:-on}"
R=$ROOT/build/ci-report/firmware/options
rm -rf "$R"
mkdir -p "$R"
scripts/fetch-deps.sh
FAIL=0
# <name> <options, one per line>
one() {
    name=$1
    D=$ROOT/build/options/$name
    mkdir -p "$D"
    printf '%s\n' "$2" > "$D/defaults"
    rm -f "$D/sdkconfig"
    if idf.py -C firmware/rcp -B "$D/build" -DSDKCONFIG="$D/sdkconfig" -DZB_WERROR="$ZB_WERROR" \
            -DSDKCONFIG_DEFAULTS="$ROOT/firmware/rcp/sdkconfig.defaults;$D/defaults" reconfigure > "$R/$name.log" 2>&1 &&
        ( for option in $2; do
              grep -qx "$option" "$D/sdkconfig" || { echo "$option is not in the configuration" >> "$R/$name.log"; exit 1; }
          done ) &&
        ninja -C "$D/build" -k 0 __idf_board __idf_sdr_radio __idf_spinel __idf_zb_mac __idf_zb_phy __idf_main >> "$R/$name.log" 2>&1; then
        echo "$name: compiled, $(grep -c 'warning:' "$R/$name.log" || true) warning line(s)"
    else
        grep -E 'error|warning:|is not in the configuration' "$R/$name.log" | head -n 40
        echo "$name: FAILED, see $R/$name.log" >&2
        FAIL=1
    fi
}
one selftest-crash "CONFIG_SDR_RADIO_ACK_SELFTEST=y
CONFIG_BOARD_UART_BAUD_460800=y
CONFIG_RCP_TEST_FAULT_CRASH=y"
one hang "CONFIG_RCP_TEST_FAULT_HANG=y"
one radio "CONFIG_RCP_TEST_FAULT_RADIO=y"
one version "CONFIG_RCP_TEST_FAULT_VERSION=y"
exit $FAIL
