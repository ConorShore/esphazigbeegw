#!/bin/sh
# Build and run the host test of sdr_radio:  firmware/components/sdr_radio/host_test/run.sh [builddir]
set -eu
cd "$(dirname "$0")"
C=../..
B=${1:-../../../../build/host-sdr_radio}
mkdir -p "$B"
INC="-I mock -I ../include -I ../src -I $C/zb_mac/include -I $C/zb_phy/include"
F="-std=gnu11 -O2 -g -Wall -Wextra -fsanitize=undefined -fno-sanitize-recover=undefined"
SIM="-include mock/mock.h -Dzb_demod_feed=cost_demod_feed -Dzb_mod_patch=cost_mod_patch -Dzb_mod_render=cost_mod_render"
for s in ../src/sdr_rt.c ../src/sdr_render.c ../src/sdr_ops.c; do
    ${CC:-cc} $F $INC $SIM -c "$s" -o "$B/$(basename "$s" .c).o"
done
${CC:-cc} $F $INC -include mock/mock.h -o "$B/sdr_test" sdr_test.c "$B"/sdr_*.o \
    $C/zb_mac/src/*.c $C/zb_phy/src/*.c -lpthread
exec "$B/sdr_test"
