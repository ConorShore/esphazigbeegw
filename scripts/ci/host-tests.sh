#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# The host tests of docs/DEVELOPMENT.md section 9, as continuous integration runs them:
#   scripts/ci/host-tests.sh [setup|ctest|tsan|clang|sdr_radio [variant...]|z2m|pytest|app|summary|all]
#   setup      .venv with host/tools/requirements.txt, and npm ci in host/z2m
#   ctest      tests/host with address and undefined-behaviour sanitizers; fails if a test that depends on
#              .venv or on Node 24 was left out
#   tsan       tests/host again with the thread sanitizer, in its own build directory
#   clang      tests/host and the sdr_radio host test (product and link-experiment mode 1) built and run with
#              clang ($CLANG, default "clang"), without sanitizers: the second compiler the code must be
#              clean with, the one with -Weverything. Needs no "setup"
#   sdr_radio  the real-time layer. Variants: product, retry-gap-3000 (RETRY_GAP_US=3000), xp0, xp1, xp3
#              (link-experiment modes). Without a variant: all five, one after the other
#   z2m        Zigbee2MQTT of host/z2m against a fake RCP: start-up, a network, shutdown, the sniffer (smoke.mjs)
#   pytest     host/tools
#   (every pytest run treats a Python warning as an error: firmware/warnings/README.md, "Python")
#   app        tests/host/gateway_firmware, the update app, in a venv of its own (build/ci-host-app/venv)
#              with the app's pinned and hashed requirements plus pytest. Builds rcp_sim for the tests
#              that talk to it, so it needs cmake, Ninja and a C compiler; it does not need "setup".
#              Tests that want an ESP-IDF build (firmware/*/build) are skipped where there is none.
#              SHARD=2/4 runs the second quarter of them only (tests/host/gateway_firmware/conftest.py);
#              the pipeline runs four such parts side by side. Without SHARD: all of them
#              COVERAGE=1: also measure which lines and branches of the app they reach, with coverage.py
#              (scripts/ci/coverage). The result goes to build/ci-report/coverage; coverage.sh summary shows it.
#              With SHARD=2/4 there is no result, because a part reaches less than all tests together: the raw data
#              goes to build/ci-report/app-coverage-data/data.2, and "coverage.sh app 4" combines the four
#   summary    what the logs so far say, as Markdown (for the job summary)
# No board, no ESP-IDF. Build output goes to build/ci-host*, logs to build/ci-report/host.
# NODE: the Node 24 binary, default the first "node" on PATH. tests/host looks only in Homebrew's folders,
# so it is handed over as ZB_NODE. JOBS: parallel ctest jobs, default 1 (rcp_sim_probe runs in real time).
# Compiler warnings are errors, and a compiler the code has not been made clean with stops the build with a
# message that says so (firmware/warnings/README.md). ZB_WERROR=off to look around with another compiler.
set -eu
export ZB_WERROR="${ZB_WERROR:-on}"
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
cd "$ROOT"
WHAT=${1:-all}
REPORT=$ROOT/build/ci-report/host
mkdir -p "$REPORT"
PY=$ROOT/.venv/bin/python
NODE=${NODE:-$(command -v node || true)}

do_setup() {
    [ -x "$PY" ] || python3 -m venv .venv
    "$PY" -m pip install --quiet --disable-pip-version-check -r host/tools/requirements.txt
    case $("$NODE" --version 2>/dev/null || true) in
    v24.*) ;;
    *) echo "Node 24 needed for rcp_sim_zoh (host/README.md); found: ${NODE:-none}. Set NODE." >&2; exit 1 ;;
    esac
    # No install scripts: serialport ships prebuilt binaries and the test loads zigbee-on-host only.
    (cd host/z2m && PATH=$(dirname "$NODE"):$PATH npm ci --ignore-scripts --no-audit --no-fund)
}

run_ctest() { # <build dir> <sanitizer> <log name>
    cmake -S tests/host -B "$1" -G Ninja -DZB_SANITIZE="$2" -DZB_WERROR="$ZB_WERROR" ${NODE:+-DZB_NODE="$NODE"}
    cmake --build "$1" -- -k 0 # every compile error in one run, not only the first
    ctest --test-dir "$1" -N > "$REPORT/$3-list.txt"
    for t in rcp_sim_probe rcp_sim_zoh source_rules; do
        grep -q " $t\$" "$REPORT/$3-list.txt" ||
            { echo "ctest: $t is not registered: run '$0 setup' first" >&2; exit 1; }
    done
    ctest --test-dir "$1" --output-on-failure -j "${JOBS:-1}" --output-junit "$REPORT/$3-junit.xml" \
        --output-log "$REPORT/$3.log"
}

do_sdr_radio() { # [variant...]
    T=firmware/components/sdr_radio/host_test/run.sh
    [ $# -gt 0 ] || set -- product retry-gap-3000 xp0 xp1 xp3
    for name; do
        mode=
        gap=
        case $name in
        product) ;;
        retry-gap-3000) gap=3000 ;;
        xp0 | xp1 | xp3) mode=${name#xp} ;;
        *) echo "sdr_radio: unknown variant $name (mode 2 is not built: see the Kconfig)" >&2; exit 2 ;;
        esac
        echo "== sdr_radio host test: $name"
        # shellcheck disable=SC2086  # an empty mode must vanish
        if RETRY_GAP_US=$gap "$T" "$ROOT/build/ci-host-sdr_radio-$name" $mode > "$REPORT/sdr_radio-$name.log" 2>&1; then
            tail -n 3 "$REPORT/sdr_radio-$name.log"
        else
            cat "$REPORT/sdr_radio-$name.log"
            echo "sdr_radio host test failed: $name" >&2
            exit 1
        fi
    done
}

do_z2m() {
    if "$NODE" host/z2m/smoke.mjs > "$REPORT/z2m.log" 2>&1; then
        tail -n 1 "$REPORT/z2m.log"
    else
        cat "$REPORT/z2m.log"
        echo "z2m: Zigbee2MQTT does not run against the fake RCP" >&2
        exit 1
    fi
}

do_clang() {
    cc=${CLANG:-clang}
    b=$ROOT/build/ci-host-clang
    CC=$cc cmake -S tests/host -B "$b" -G Ninja -DZB_SANITIZE= -DRCP_SIM_WAVEFORM=ON -DZB_WERROR="$ZB_WERROR"
    cmake --build "$b" -- -k 0
    ctest --test-dir "$b" --output-on-failure -j "${JOBS:-1}" --output-log "$REPORT/ctest-clang.log"
    for mode in "" 1; do
        echo "== sdr_radio host test with $cc: ${mode:+mode }${mode:-product}"
        # shellcheck disable=SC2086  # an empty mode must vanish
        CC=$cc SANITIZE='' firmware/components/sdr_radio/host_test/run.sh "$ROOT/build/ci-host-clang-sdr$mode" $mode \
            > "$REPORT/sdr_radio-clang${mode:+-xp$mode}.log" 2>&1 ||
            { cat "$REPORT/sdr_radio-clang${mode:+-xp$mode}.log"; echo "sdr_radio host test with $cc failed" >&2; exit 1; }
        tail -n 1 "$REPORT/sdr_radio-clang${mode:+-xp$mode}.log"
    done
}

do_pytest() {
    # tee hides pytest's exit status in plain sh, and the summary line alone does not show a warning that
    # is raised when the session ends: keep the status. "set -e" ends the braces before a failure is written,
    # so the status of an earlier run has to go first.
    rm -f "$REPORT/pytest.log" "$REPORT/pytest.status"
    { "$PY" -W error -m pytest -W error host/tools -p no:cacheprovider --junit-xml "$REPORT/pytest-junit.xml" 2>&1
      echo $? > "$REPORT/pytest.status"; } | tee "$REPORT/pytest.log"
    [ "$(cat "$REPORT/pytest.status")" = 0 ] &&
        grep -Eq '^=+ [0-9]+ passed(, [0-9]+ (skipped|deselected|xfailed))* in ' "$REPORT/pytest.log"
}

do_app() {
    d=$ROOT/build/ci-host-app
    part=${SHARD:+${SHARD%%/*}}
    parts=$ROOT/build/ci-report/app-coverage-data
    # Before anything can fail: a failed run must not leave the coverage of an earlier one.
    if [ "${COVERAGE:-}" = 1 ]; then
        rm -f "$ROOT/build/ci-report/coverage/app.json"
        [ -z "$part" ] || rm -f "$parts/data.$part"
    fi
    [ -x "$d/venv/bin/python" ] || python3 -m venv "$d/venv"
    "$d/venv/bin/python" -m pip install --quiet --disable-pip-version-check --require-hashes \
        -r host/gateway_firmware/requirements.txt
    # Apart, because pip accepts no unpinned name in a --require-hashes installation.
    "$d/venv/bin/python" -m pip install --quiet --disable-pip-version-check pytest \
        -c host/tools/requirements.txt
    # shellcheck disable=SC2015  # the log is wanted whichever of the two failed
    cmake -S tests/host -B "$d/sim" -G Ninja -DZB_SANITIZE=address,undefined -DZB_WERROR="$ZB_WERROR" \
        > "$REPORT/app-sim-build.log" &&
        cmake --build "$d/sim" --target rcp_sim >> "$REPORT/app-sim-build.log" ||
        { cat "$REPORT/app-sim-build.log"; echo "app: rcp_sim did not build" >&2; exit 1; }
    rm -f "$REPORT/app.log" "$REPORT/app.status" # the status: see do_pytest
    set --
    if [ "${COVERAGE:-}" = 1 ]; then
        "$d/venv/bin/python" -m pip install --quiet --disable-pip-version-check --require-hashes \
            -r scripts/ci/coverage/requirements.txt
        rm -rf "$d/coverage"
        mkdir -p "$d/coverage" "$ROOT/build/ci-report/coverage"
        # Absolute, for the processes that the tests start in other folders.
        export ZB_ROOT="$ROOT" COVERAGE_RCFILE="$ROOT/scripts/ci/coverage/app.coveragerc" COVERAGE_FILE="$d/coverage/data"
        set -- -m coverage run
    fi
    # PYTHONWARNINGS: also in the processes the tests start.
    { RCP_SIM=$d/sim/rcp_sim/rcp_sim PYTHONWARNINGS=error "$d/venv/bin/python" -W error "$@" -m pytest -W error \
        tests/host/gateway_firmware -p no:cacheprovider \
        -rs --junit-xml "$REPORT/app-junit.xml" 2>&1
      echo $? > "$REPORT/app.status"; } | tee "$REPORT/app.log"
    [ "$(cat "$REPORT/app.status")" = 0 ] || return 1
    grep -Eq '^=+ [0-9]+ passed(, [0-9]+ (skipped|deselected|xfailed))* in ' "$REPORT/app.log" || return 1
    [ $# -gt 0 ] || return 0
    "$d/venv/bin/python" -m coverage combine --quiet
    if [ -n "$part" ]; then
        mkdir -p "$parts"
        mv "$d/coverage/data" "$parts/data.$part"
        echo "coverage: raw data of part $SHARD in build/ci-report/app-coverage-data/data.$part"
        return 0
    fi
    "$d/venv/bin/python" -m coverage json --quiet -o "$d/coverage/app.json"
    python3 scripts/ci/coverage_report.py app "$d/coverage/app.json" "$ROOT/build/ci-report/coverage/app.json"
}

do_summary() {
    echo "### Host tests on $(uname -s) $(uname -m)"
    echo
    echo '```'
    for f in "$REPORT"/ctest.log "$REPORT"/ctest-tsan.log "$REPORT"/ctest-clang.log; do
        [ -f "$f" ] && { echo "$(basename "$f" .log): $(grep -E 'tests (passed|failed)' "$f" | tail -n 1)"; }
    done
    for f in "$REPORT"/sdr_radio-*.log; do
        [ -f "$f" ] && echo "$(basename "$f" .log): $(tail -n 1 "$f")"
    done
    [ -f "$REPORT/z2m.log" ] && echo "zigbee2mqtt: $(tail -n 1 "$REPORT/z2m.log")"
    [ -f "$REPORT/pytest.log" ] && echo "pytest host/tools: $(tail -n 1 "$REPORT/pytest.log" | tr -d '=')"
    [ -f "$REPORT/app.log" ] &&
        echo "pytest update app${SHARD:+, part $SHARD}: $(tail -n 1 "$REPORT/app.log" | tr -d '=')"
    echo '```'
}

case $WHAT in
setup) do_setup ;;
ctest) run_ctest build/ci-host "address,undefined" ctest ;;
tsan) run_ctest build/ci-host-tsan thread ctest-tsan ;;
clang) do_clang ;;
sdr_radio) shift; do_sdr_radio "$@" ;;
z2m) do_z2m ;;
pytest) do_pytest ;;
app) do_app ;;
summary) do_summary ;;
all)
    do_setup
    run_ctest build/ci-host "address,undefined" ctest
    do_sdr_radio
    do_z2m
    do_pytest
    do_app ;;
*) echo "usage: $0 [setup|ctest|tsan|clang|sdr_radio [variant...]|z2m|pytest|app|summary|all]" >&2; exit 2 ;;
esac
