#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Fuzzing of the code that reads data from outside (docs/DEVELOPMENT.md section 9):
#   scripts/ci/fuzz.sh regress             replay the committed corpora with the sanitizers, and check that the seeds
#                                          agree with the unit tests. Any C compiler; also part of host-tests.sh ctest
#   scripts/ci/fuzz.sh build               the C targets with libFuzzer. Needs LLVM's clang (CC, default clang);
#                                          Apple's has no libFuzzer
#   scripts/ci/fuzz.sh run <seconds> [target...]
#                                          each C target for that long, JOBS (default 2) at a time; builds first.
#                                          A crash is minimised and the exit code is 1
#   scripts/ci/fuzz.sh reduce [target...]  keep only as many of the found inputs as reach the same code; after "run"
#   scripts/ci/fuzz.sh python <seconds>    the parsers of the update app, for that long
#   scripts/ci/fuzz.sh coverage            lines and branches of the firmware's sources that the corpora reach, those
#                                          of earlier runs included. Needs llvm-profdata and llvm-cov
#   scripts/ci/fuzz.sh summary             what the logs so far say, as Markdown (for the job summary)
# Targets: mac_rx hdlc spinel demod rcp_sim sdr_radio board rcp_main. New inputs collect in build/ci-fuzz-corpus and are used by the next run.
# Logs go to build/ci-report/fuzz, crashes to build/ci-report/fuzz/crashes. To keep a crash as a regression test, copy
# it to tests/host/fuzz/corpus/<target>/regress-<what>. FUZZ_SEED: seed of the Python run, default the time.
# Compiler warnings are errors, and a compiler the code has not been checked with stops the configuration
# (firmware/warnings/README.md). ZB_WERROR=off to go on with another version of LLVM.
set -eu
export ZB_WERROR="${ZB_WERROR:-on}"
cd "$(dirname "$0")/../.."
ROOT=$(pwd)
WHAT=${1:-}
REPORT=$ROOT/build/ci-report/fuzz
FUZZ=$ROOT/tests/host/fuzz
FOUND=$ROOT/build/ci-fuzz-corpus
ALL="mac_rx hdlc spinel demod rcp_sim sdr_radio board rcp_main"
CC=${CC:-clang}
mkdir -p "$REPORT"

programs() { # the --target options for all fuzz programs
    for t in $ALL; do printf -- '--target fuzz_%s ' "$t"; done
}

do_regress() {
    cmake -S tests/host -B build/ci-fuzz-replay -G Ninja -DZB_WERROR="$ZB_WERROR" > "$REPORT/regress-build.log"
    # shellcheck disable=SC2046  # a list of words
    cmake --build build/ci-fuzz-replay $(programs) >> "$REPORT/regress-build.log" ||
        { cat "$REPORT/regress-build.log"; exit 1; }
    ctest --test-dir build/ci-fuzz-replay -R '^fuzz_' --no-tests=error --output-on-failure
}

do_build() {
    cmake -S tests/host -B build/ci-fuzz -G Ninja -DCMAKE_C_COMPILER="$CC" -DZB_FUZZ=ON \
        -DZB_WERROR="$ZB_WERROR" > "$REPORT/build.log"
    # shellcheck disable=SC2046  # a list of words
    cmake --build build/ci-fuzz $(programs) >> "$REPORT/build.log" || { cat "$REPORT/build.log"; exit 1; }
}

run_one() { # <target> <seconds>
    program=$ROOT/build/ci-fuzz/fuzz/fuzz_$1
    crashes=$REPORT/crashes/$1
    mkdir -p "$FOUND/$1" "$crashes"
    dict=$FUZZ/dict/$1.dict
    case $1 in rcp_sim | rcp_main) dict=$FUZZ/dict/spinel.dict ;; esac
    set -- "$1" "$2" -max_len=2048 -timeout=20 -rss_limit_mb=1024
    [ ! -f "$dict" ] || set -- "$@" "-dict=$dict"
    target=$1 seconds=$2
    shift 2
    if "$program" "$@" "-max_total_time=$seconds" -print_final_stats=1 "-artifact_prefix=$crashes/" \
        "$FOUND/$target" "$FUZZ/corpus/$target" > "$REPORT/$target.log" 2>&1; then
        rmdir "$crashes"
        echo "fuzz_$target: no crash"
        return 0
    fi
    echo "fuzz_$target: CRASH"
    tail -n 60 "$REPORT/$target.log"
    for input in "$crashes"/crash-* "$crashes"/oom-* "$crashes"/timeout-*; do
        [ -f "$input" ] || continue
        # Stops by itself when it finds nothing smaller; its exit code says nothing.
        "$program" "$@" -minimize_crash=1 -max_total_time=60 "-exact_artifact_path=$crashes/minimised-${input##*/}" \
            "$input" > "$REPORT/$target-minimise.log" 2>&1 || true
    done
    return 1
}

do_run() { # <seconds> [target...]
    seconds=$1
    shift
    case $seconds in '' | *[!0-9]* | 0) echo "fuzz.sh run: seconds?" >&2; exit 2 ;; esac
    # shellcheck disable=SC2086  # a list of words
    [ $# -gt 0 ] || set -- $ALL
    for t in "$@"; do
        case " $ALL " in *" $t "*) ;; *) echo "fuzz.sh: unknown target $t" >&2; exit 2 ;; esac
    done
    do_build
    rm -rf "$REPORT/crashes"
    # xargs runs them side by side and fails if one of them does.
    printf '%s\n' "$@" | xargs -P "${JOBS:-2}" -I '{}' "$ROOT/scripts/ci/fuzz.sh" run-one '{}' "$seconds"
}

do_reduce() { # [target...]
    # shellcheck disable=SC2086  # a list of words
    [ $# -gt 0 ] || set -- $ALL
    for t in "$@"; do
        [ -d "$FOUND/$t" ] || continue
        new=$FOUND/$t.new
        rm -rf "$new"
        mkdir "$new"
        "$ROOT/build/ci-fuzz/fuzz/fuzz_$t" -merge=1 -max_len=2048 -timeout=20 -rss_limit_mb=1024 "$new" \
            "$FUZZ/corpus/$t" "$FOUND/$t" > "$REPORT/$t-reduce.log" 2>&1 || { tail -n 30 "$REPORT/$t-reduce.log"; exit 1; }
        echo "fuzz_$t: $(find "$FOUND/$t" -type f | wc -l) found inputs reduced to $(find "$new" -type f | wc -l)"
        rm -rf "${FOUND:?}/$t"
        mv "$new" "$FOUND/$t"
    done
}

do_python() { # <seconds>
    d=$ROOT/build/ci-fuzz-python
    [ -x "$d/bin/python" ] || python3 -m venv "$d"
    "$d/bin/python" -m pip install --quiet --disable-pip-version-check --require-hashes \
        -r host/gateway_firmware/requirements.txt
    "$d/bin/python" -m pip install --quiet --disable-pip-version-check pytest \
        -c host/tools/requirements.txt # as in host-tests.sh
    mkdir -p "$REPORT/crashes/python"
    status=0
    FUZZ_SECONDS=$1 FUZZ_SEED=${FUZZ_SEED:-$(date +%s)} FUZZ_CRASHES=$REPORT/crashes/python \
        PYTHONWARNINGS=error "$d/bin/python" -W error -m pytest -W error tests/host/gateway_firmware/test_fuzz.py -p no:cacheprovider -s \
        > "$REPORT/python.log" 2>&1 || status=$?
    grep -E '^(fuzz |=+ .* in |E  )' "$REPORT/python.log" || true
    rmdir "$REPORT/crashes/python" 2> /dev/null || true
    return $status
}

llvm() { # the tool, also under its name with a version, as Debian and Ubuntu install it
    # shellcheck disable=SC2012  # the names are those of Ubuntu's packages
    command -v "$1" || ls /usr/bin/"$1"-[0-9]* /usr/lib/llvm-*/bin/"$1" 2> /dev/null | tail -n 1
}

do_coverage() {
    b=$ROOT/build/ci-fuzz-coverage
    profdata=$(llvm llvm-profdata)
    cov=$(llvm llvm-cov)
    [ -n "$profdata" ] && [ -n "$cov" ] || { echo "coverage: no llvm-profdata or llvm-cov" >&2; exit 1; }
    cmake -S tests/host -B "$b" -G Ninja -DCMAKE_C_COMPILER="$CC" -DZB_SANITIZE= -DZB_WERROR="$ZB_WERROR" \
        -DCMAKE_C_FLAGS="-fprofile-instr-generate -fcoverage-mapping" > "$REPORT/coverage-build.log"
    # shellcheck disable=SC2046  # a list of words
    cmake --build "$b" $(programs) >> "$REPORT/coverage-build.log" || { cat "$REPORT/coverage-build.log"; exit 1; }
    : > "$REPORT/coverage.txt"
    for t in $ALL; do
        set -- "$FUZZ/corpus/$t"
        [ ! -d "$FOUND/$t" ] || set -- "$@" "$FOUND/$t"
        LLVM_PROFILE_FILE=$b/$t.profraw "$b/fuzz/fuzz_$t" "$@" > "$b/$t.log" 2>&1 || { tail "$b/$t.log"; exit 1; }
        "$profdata" merge -sparse "$b/$t.profraw" -o "$b/$t.profdata"
        {
            echo "== fuzz_$t: $(tail -n 1 "$b/$t.log")"
            "$cov" report "$b/fuzz/fuzz_$t" "-instr-profile=$b/$t.profdata" \
                -ignore-filename-regex='tests/host|zb_mod|zb_energy|_ref\.c'
        } >> "$REPORT/coverage.txt"
        "$cov" show "$b/fuzz/fuzz_$t" "-instr-profile=$b/$t.profdata" \
            -ignore-filename-regex='tests/host' > "$REPORT/coverage-$t-lines.txt"
    done
    cat "$REPORT/coverage.txt"
}

do_summary() {
    echo "### Fuzzing"
    echo
    echo "| Target | Executions | Coverage points | Seconds | Crash |"
    echo "|---|---|---|---|---|"
    for t in $ALL; do
        [ -f "$REPORT/$t.log" ] || continue
        runs=$(sed -n 's/^stat::number_of_executed_units: *//p' "$REPORT/$t.log")
        cover=$(sed -n 's/.* cov: \([0-9]*\).*/\1/p' "$REPORT/$t.log" | tail -n 1)
        time=$(sed -n 's/^Done [0-9]* runs in \([0-9]*\) second.*/\1/p' "$REPORT/$t.log")
        crash=no
        [ ! -d "$REPORT/crashes/$t" ] || crash=YES
        echo "| $t | ${runs:-?} | ${cover:-?} | ${time:-?} | $crash |"
    done
    if [ -f "$REPORT/python.log" ]; then
        echo
        echo '```'
        grep -E '^(fuzz |=+ .* in )' "$REPORT/python.log" || true
        echo '```'
    fi
}

case $WHAT in
regress) do_regress ;;
build) do_build ;;
run) shift; do_run "$@" ;;
run-one) run_one "$2" "$3" ;; # for do_run
reduce) shift; do_reduce "$@" ;;
python) do_python "${2:-60}" ;;
coverage) do_coverage ;;
summary) do_summary ;;
*) echo "usage: $0 regress | build | run <seconds> [target...] | reduce [target...] | python <seconds> | coverage | summary" >&2; exit 2 ;;
esac
