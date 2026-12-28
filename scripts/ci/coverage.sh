#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Which lines and branches of the firmware's portable C code the host tests reach, and of the update app if its tests
# ran in parts:
#   scripts/ci/coverage.sh [c|sdr_radio|app <parts> [folder]|summary|all|docker|self-test]
#   c          zb_phy, zb_mac and spinel, by ctest of tests/host, the replay of the fuzz corpora included
#   sdr_radio  sdr_radio/src, by its host test as product and in link-experiment mode 1
#   app 4      the update app, from the data of all four parts "SHARD=1/4 COVERAGE=1 scripts/ci/host-tests.sh app" to
#              4/4. The folder has to hold data.1 to data.4 and no other part, or it fails: with a part missing the
#              number would be too small and look right. Default: build/ci-report/app-coverage-data. The source
#              and the version of Python have to be those of the parts: which lines count depends on both. Without
#              SHARD host-tests.sh does all of it by itself
#   summary    the tables, also of the update app if it was measured
#   docker     c and sdr_radio in a container that is removed afterwards. For a Mac: Apple's gcov has no JSON output
#   self-test  does "app" notice missing and surplus parts? Needs nothing and measures nothing
# "all" is c and sdr_radio. These two need Linux, GCC with its gcov, cmake, Ninja and python3; "app" needs only python3
# and coverage.py, which it installs into build/ci-coverage/venv. No limit is checked: what fails this script is a
# failing test or a measurement that cannot be made.
# Results: build/ci-report/coverage/*.json. JOBS: parallel ctest jobs, default 2.
# Compiler warnings are errors here too, and a compiler the code has not been made clean with stops the build
# (firmware/warnings/README.md). ZB_WERROR=off to look around with another version of GCC.
set -eu
export ZB_WERROR="${ZB_WERROR:-on}" # read by the sdr_radio host test
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
cd "$ROOT"
WHAT=${1:-all}
REPORT=$ROOT/build/ci-report/coverage
OUT=$ROOT/build/ci-coverage
KEEP=-fkeep-inline-functions
mkdir -p "$REPORT"

need_gcc() {
    if [ "$(uname -s)" != Linux ] || ! command -v gcc > /dev/null || ! command -v gcov > /dev/null; then
        echo "coverage: needs Linux with gcc and gcov. Without them: $0 docker" >&2
        exit 1
    fi
}

do_c() {
    need_gcc
    rm -rf "$OUT/host" # counters of an earlier run would be added
    # Without optimisation, or lines vanish; without sanitizers, whose checks would count as branches. $KEEP: a static
    # inline function that nothing calls counts as not reached instead of vanishing.
    CC=gcc cmake -S tests/host -B "$OUT/host" -G Ninja -DCMAKE_BUILD_TYPE=None -DZB_SANITIZE= -DZB_WERROR="$ZB_WERROR" \
        -DCMAKE_C_FLAGS="-O0 -g $KEEP --coverage -fprofile-update=atomic" > "$REPORT/c-build.log"
    cmake --build "$OUT/host" >> "$REPORT/c-build.log" || { cat "$REPORT/c-build.log"; exit 1; }
    # The two that need .venv or Node are left out, so that the number is the same everywhere. They add nothing to it
    # (docs/measurements/M14-coverage.md).
    ctest --test-dir "$OUT/host" -E '^rcp_sim_(probe|zoh)$' --no-tests=error --output-on-failure -j "${JOBS:-2}" \
        --output-log "$REPORT/c-ctest.log"
    python3 scripts/ci/coverage_report.py gcov c "$REPORT/c.json" zb_phy,zb_mac,spinel "$OUT/host"
}

do_sdr_radio() {
    need_gcc
    rm -rf "$OUT/sdr_radio" "$OUT/sdr_radio-xp1"
    mkdir -p "$OUT"
    # run.sh compiles the sources of sdr_radio one by one with -c, and the test with its simulated hardware together with
    # the link. Only the former are measured: the simulation spends its time in short loops, which counting makes slow.
    cat > "$OUT/cc" << EOF
#!/bin/sh
case " \$* " in
*" -c "*) exec gcc "\$@" -O0 $KEEP -fno-sanitize=all --coverage ;;
*) exec gcc "\$@" -lgcov ;;
esac
EOF
    chmod +x "$OUT/cc"
    T=firmware/components/sdr_radio/host_test/run.sh
    CC=$OUT/cc "$T" "$OUT/sdr_radio" > "$REPORT/sdr_radio.log" 2>&1 & product=$!
    CC=$OUT/cc "$T" "$OUT/sdr_radio-xp1" 1 > "$REPORT/sdr_radio-xp1.log" 2>&1 & xp1=$!
    failed=
    wait "$product" || failed="$failed sdr_radio"
    wait "$xp1" || failed="$failed sdr_radio-xp1"
    for name in $failed; do
        cat "$REPORT/$name.log"
        echo "coverage: the host test failed: $name" >&2
    done
    [ -z "$failed" ] || exit 1
    python3 scripts/ci/coverage_report.py gcov sdr_radio "$REPORT/sdr_radio.json" sdr_radio \
        "$OUT/sdr_radio" "$OUT/sdr_radio-xp1"
}

check_parts() { # <folder> <parts>: are data.1 to data.<parts> there, and no other?
    case $2 in
    '' | 0* | *[!0-9]*) echo "coverage: app: how many parts? Got '$2'" >&2; return 1 ;;
    esac
    found=0
    for f in "$1"/data.*; do
        [ ! -f "$f" ] || found=$((found + 1))
    done
    missing=
    i=1
    while [ "$i" -le "$2" ]; do
        [ -f "$1/data.$i" ] || missing="$missing data.$i"
        i=$((i + 1))
    done
    [ -z "$missing" ] && [ "$found" -eq "$2" ] && return
    echo "coverage: app: expected data.1 to data.$2 in $1, found $found file(s)${missing:+, missing:$missing}" >&2
    return 1
}

do_app() { # <parts> [folder]
    parts=${1:-}
    from=${2:-$ROOT/build/ci-report/app-coverage-data}
    d=$OUT/app
    rm -rf "$d" "$REPORT/app.json" # no old result after a failure
    check_parts "$from" "$parts"
    [ -x "$OUT/venv/bin/python" ] || python3 -m venv "$OUT/venv"
    "$OUT/venv/bin/python" -m pip install --quiet --disable-pip-version-check --require-hashes \
        -r scripts/ci/coverage/requirements.txt
    mkdir -p "$d"
    export ZB_ROOT="$ROOT" COVERAGE_RCFILE="$ROOT/scripts/ci/coverage/app.coveragerc" COVERAGE_FILE="$d/data"
    set --
    i=1
    while [ "$i" -le "$parts" ]; do
        set -- "$@" "$from/data.$i"
        i=$((i + 1))
    done
    "$OUT/venv/bin/python" -m coverage combine --keep "$@" > "$d/combine.log" 2>&1 || { cat "$d/combine.log"; exit 1; }
    cat "$d/combine.log"
    # coverage.py only warns about a file that it cannot read, and skips one that is a copy of another. The line is then
    # longer, for instance "Combined 3 files, skipped 1".
    grep -Eqx "Combined $parts files?" "$d/combine.log" ||
        { echo "coverage: app: not all $parts parts could be combined" >&2; exit 1; }
    "$OUT/venv/bin/python" -m coverage json --quiet -o "$d/app.json"
    python3 scripts/ci/coverage_report.py app "$d/app.json" "$REPORT/app.json"
}

do_self_test() {
    t=$(mktemp -d)
    trap 'rm -rf "$t"' EXIT
    wrong=0
    try() { # <ok|fails> <parts>
        got=ok
        check_parts "$t" "$2" 2> /dev/null || got=fails
        [ "$got" = "$1" ] || { echo "coverage.sh self-test: $2 parts, $(ls "$t"): $got, expected $1" >&2; wrong=1; }
    }
    try fails 4 # no file at all
    try fails 0
    try fails ''
    : > "$t/data.1"
    : > "$t/data.2"
    : > "$t/data.4"
    try fails 4 # one is missing
    try fails 3 # the right number of files, but not the right ones
    : > "$t/data.3"
    try ok 4
    try fails 3 # more parts than expected
    try fails 5
    try fails 4x
    [ "$wrong" -eq 0 ] || exit 1
    echo "coverage.sh self-test: passed"
}

do_summary() {
    echo "### Coverage of the tests"
    echo
    echo "Reported only: no limit fails a check. What is counted: docs/measurements/M14-coverage.md."
    echo
    for name in c sdr_radio app; do
        [ ! -f "$REPORT/$name.json" ] || python3 scripts/ci/coverage_report.py table "$REPORT/$name.json"
    done
}

do_docker() {
    image=$(sed -n 's/^FROM //p' scripts/ci/images/analysis/Dockerfile) # one place for the pinned Ubuntu
    list=$(mktemp)
    trap 'rm -f "$list"' EXIT
    git ls-files -co --exclude-standard | while IFS= read -r f; do [ ! -f "$f" ] || echo "$f"; done > "$list"
    # COPYFILE_DISABLE: no "._" files from macOS. The container writes to standard error, and the results as a tar file.
    COPYFILE_DISABLE=1 tar -cf - -T "$list" | docker run --rm -i -m 3g -e JOBS="${JOBS:-2}" -e ZB_WERROR "$image" sh -euc '
        exec 3>&1 1>&2
        mkdir /src && cd /src && tar -xf - --no-same-owner 2> /dev/null
        export DEBIAN_FRONTEND=noninteractive
        { apt-get update && apt-get install -y --no-install-recommends python3 cmake ninja-build libc6-dev gcc; } \
            > /tmp/apt.log 2>&1 || { cat /tmp/apt.log; exit 1; }
        gcc --version | head -n 1
        scripts/ci/coverage.sh all
        tar -cf - -C build/ci-report/coverage . >&3' > "$REPORT/docker.tar"
    tar -xf "$REPORT/docker.tar" -C "$REPORT"
    rm "$REPORT/docker.tar"
}

case $WHAT in
c) do_c ;;
sdr_radio) do_sdr_radio ;;
app) shift; do_app "$@" ;;
summary) do_summary ;;
docker) do_docker ;;
self-test) do_self_test ;;
all) do_c; do_sdr_radio ;;
*) echo "usage: $0 [c|sdr_radio|app <parts> [folder]|summary|all|docker|self-test]" >&2; exit 2 ;;
esac
