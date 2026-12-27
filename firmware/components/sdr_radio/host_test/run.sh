#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Build and run the host test of sdr_radio:  firmware/components/sdr_radio/host_test/run.sh [builddir [mode]]
# RETRY_GAP_US=3000 run.sh ... builds with that CONFIG_SDR_RADIO_RETRY_GAP_US (default 0).
# The analysers read the same files with a copy of these flags: scripts/ci/analysis/CMakeLists.txt.
# mode 0, 1 or 3: with the link experiment (CONFIG_SDR_RADIO_LINK_EXP) in that mode. Without it: the product.
# shellcheck disable=SC2086  # $F, $INC, $SIM, $OBJ and $XPSRC are lists of words
set -eu
cd "$(dirname "$0")"
C=../..
B=${1:-../../../../build/host-sdr_radio}
X=${2:-}
XP=
XPSRC=
case $X in
"") ;;
0 | 1 | 3)
    XP="-DCONFIG_SDR_RADIO_LINK_EXP=1 -DCONFIG_SDR_RADIO_LINK_EXP_MODE=$X -DZB_DEMOD_CARRIER=1"
    XPSRC=../src/sdr_exp.c ;;
*) echo "mode 0, 1 or 3 (2 is not built: see Kconfig)" >&2; exit 2 ;;
esac
mkdir -p "$B"
INC="-I mock -I ../include -I ../src -I $C/zb_mac/include -I $C/zb_phy/include"
# Warnings: the lists of firmware/warnings, and errors by the rule of zb_warnings.cmake (ZB_WERROR=auto, on
# or off; firmware/warnings/README.md). ZB_WARNINGS_EXTRA adds flags for a trial.
W=../../../warnings
case $(${CC:-cc} --version) in
*"Apple clang"*) ID=AppleClang; LISTS="c-common c-clang" ;;
*clang*) ID=Clang; LISTS="c-common c-clang" ;;
*) ID=GNU; LISTS="c-common c-gcc" ;;
esac
MAJOR=$(${CC:-cc} -dumpversion | cut -d. -f1)
if [ $ID = GNU ]; then
    [ "$MAJOR" -lt 14 ] || LISTS="$LISTS c-gcc14"
    [ "$MAJOR" -lt 15 ] || LISTS="$LISTS c-gcc15"
fi
for l in $LISTS; do
    [ -r "$W/$l.flags" ] || { echo "$W/$l.flags is missing" >&2; exit 1; }
done
WARN="$(for l in $LISTS; do grep '^-' "$W/$l.flags"; done | tr '\n' ' ') ${ZB_WARNINGS_EXTRA:-}"
CHECKED=$(sed -n 's/^set(ZB_CHECKED_COMPILERS \(.*\) CACHE INTERNAL "")$/\1/p' "$W/zb_warnings.cmake")
[ -n "$CHECKED" ] || { echo "cannot read ZB_CHECKED_COMPILERS from $W/zb_warnings.cmake" >&2; exit 1; }
case ${ZB_WERROR:-auto} in
off) ;;
auto | on)
    case $CHECKED in
    *"\"$ID $MAJOR\""*) WARN="$WARN -Werror" ;;
    *)
        echo "The compiler '$ID $MAJOR' is not one the code has been made clean with ($CHECKED):" >&2
        if [ "${ZB_WERROR:-auto}" = on ]; then
            echo "ZB_WERROR=on stops here. See firmware/warnings/README.md, \"A new compiler version\"." >&2
            exit 1
        fi
        echo "its warnings are shown and are not errors. See firmware/warnings/README.md." >&2 ;;
    esac ;;
*) echo "ZB_WERROR is '$ZB_WERROR': auto, on or off" >&2; exit 2 ;;
esac
# SANITIZE= (empty) builds without the undefined-behaviour sanitizer, for a compiler without its runtime.
SAN=${SANITIZE-undefined}
F="-std=gnu11 -O2 -g $WARN ${SAN:+-fsanitize=$SAN -fno-sanitize-recover=$SAN} $XP ${RETRY_GAP_US:+-DCONFIG_SDR_RADIO_RETRY_GAP_US=$RETRY_GAP_US}"
SIM="-include mock/mock.h -Dzb_demod_feed=cost_demod_feed -Dzb_mod_patch=cost_mod_patch -Dzb_mod_render=cost_mod_render"
OBJ=
for s in ../src/sdr_rt.c ../src/sdr_render.c ../src/sdr_ops.c $XPSRC; do
    ${CC:-cc} $F $INC $SIM -c "$s" -o "$B/$(basename "$s" .c).o"
    OBJ="$OBJ $B/$(basename "$s" .c).o"
done
${CC:-cc} $F $INC -include mock/mock.h -o "$B/sdr_test" sdr_test.c $OBJ \
    $C/zb_mac/src/*.c $C/zb_phy/src/*.c -lpthread -lm
if [ -n "$XP" ]; then # sign and scale of the carrier offset, against an independent modulator
    R=../../../../tests/host/zb_phy
    ${CC:-cc} $F -I "$R" -I "$R/.." -I $C/zb_phy/include -o "$B/carrier_test" carrier_test.c $R/refmod.c \
        $C/zb_phy/src/*.c -lm
    "$B/carrier_test"
fi
exec "$B/sdr_test"
