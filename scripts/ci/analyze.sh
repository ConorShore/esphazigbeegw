#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Static analysis, as continuous integration runs it:  scripts/ci/analyze.sh [c|python|shell|actions|all]
#   c        cppcheck, clang-tidy and GCC's -fanalyzer on what scripts/ci/analysis/CMakeLists.txt compiles: the pure C
#            components, their tests, the simulator, and sdr_radio against its simulated hardware
#   python   ruff on every *.py outside docs
#   shell    shellcheck on *.sh and on files that start with a sh or bash "#!" line
#   actions  actionlint (with shellcheck for the "run" steps) and zizmor on .github
#   summary  what the logs so far say, as Markdown (for the job summary)
# Every finding fails. Before a tool reads the project it has to find a planted defect, so that a tool that finds
# nothing because it is set up wrongly does not pass.
#
# On Linux "c" needs cmake, ninja, cppcheck and gcc-14 from the distribution (Ubuntu 24.04: apt-get install cmake
# ninja-build cppcheck gcc-14). The other tools are fetched into build/analysis/tools at the versions and hashes in
# scripts/ci/analysis. On a Mac python, shell and actions run as they are; for "c", or for everything in the same
# environment as the pipeline, use Docker:
#   scripts/ci/analyze.sh docker [c|python|shell|actions|all]
# It copies the files that git knows, as they are on disk, into a container that is removed afterwards.
# Configuration: .clang-tidy, tests/host/.clang-tidy, ruff.toml, .shellcheckrc, scripts/ci/analysis.
# Logs: build/ci-report/analysis. JOBS: parallel processes, default 4.
set -eu
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
cd "$ROOT"
WHAT=${1:-all}
JOBS=${JOBS:-4}
CONF=$ROOT/scripts/ci/analysis
OUT=$ROOT/build/analysis
TOOLS=$OUT/tools
REPORT=$ROOT/build/ci-report/analysis
GCC=${GCC:-gcc-14}
# ubuntu:24.04. The packages apt installs into it are whatever the distribution has on the day.
IMAGE=ubuntu:24.04@sha256:541f4bc68ba6724c7bbf055e3f8e9fd1be134f690a5521a22e7904249ed82f09
FAIL=0

# ---- tools ---------------------------------------------------------------------------------------------

wheels() { # clang-tidy, ruff, zizmor
    cmp -s "$CONF/requirements.txt" "$TOOLS/venv/installed.txt" && return
    rm -rf "$TOOLS/venv"
    python3 -m venv "$TOOLS/venv"
    "$TOOLS/venv/bin/python" -m pip install --quiet --disable-pip-version-check --require-hashes \
        --only-binary :all: -r "$CONF/requirements.txt"
    cp "$CONF/requirements.txt" "$TOOLS/venv/installed.txt"
}

fetch() { # <name in downloads.txt>: the program becomes $TOOLS/bin/<name>
    line=$(grep "^$1 $(uname -s)-$(uname -m) " "$CONF/downloads.txt") ||
        { echo "analyze: no $1 for $(uname -s)-$(uname -m) in scripts/ci/analysis/downloads.txt" >&2; exit 1; }
    [ "$(cat "$TOOLS/$1.installed" 2>/dev/null)" = "$line" ] && return
    sum=$(echo "$line" | cut -d ' ' -f 3)
    rm -rf "${TOOLS:?}/$1"
    mkdir -p "$TOOLS/$1" "$TOOLS/bin"
    curl -sSfL --retry 3 -o "$TOOLS/$1/archive.tar.gz" "$(echo "$line" | cut -d ' ' -f 4)"
    python3 -c 'import hashlib, sys
sys.exit(hashlib.sha256(open(sys.argv[1], "rb").read()).hexdigest() != sys.argv[2])' "$TOOLS/$1/archive.tar.gz" "$sum" ||
        { echo "analyze: the SHA-256 of $1 is not the one in downloads.txt" >&2; exit 1; }
    tar -xzf "$TOOLS/$1/archive.tar.gz" -C "$TOOLS/$1"
    find "$TOOLS/$1" -type f -name "$1" -exec mv {} "$TOOLS/bin/$1" \;
    "$TOOLS/bin/$1" --version > /dev/null
    echo "$line" > "$TOOLS/$1.installed"
}

# ---- running them ----------------------------------------------------------------------------------------

planted() { # <tool> <what its report must contain> <command...>: the tool must fail on a planted defect
    tool=$1
    want=$2
    shift 2
    if "$@" > "$OUT/planted.log" 2>&1 || ! grep -q -e "$want" "$OUT/planted.log"; then
        cat "$OUT/planted.log"
        echo "analyze: $tool did not report the planted defect ($want): it is not set up correctly" >&2
        exit 1
    fi
}

check() { # <tool> <command...>: log it, print the log only if it fails
    tool=$1
    shift
    echo "== $tool"
    if "$@" > "$REPORT/$tool.log" 2>&1; then
        echo "clean" > "$REPORT/$tool.result"
    else
        cat "$REPORT/$tool.log"
        echo "FINDINGS, or the tool failed" > "$REPORT/$tool.result"
        FAIL=1
    fi
    echo "$tool: $(cat "$REPORT/$tool.result")"
}

# shellcheck disable=SC2329  # called through check and planted
run_cppcheck() { # <arguments that name what to read...>
    cppcheck --quiet --std=c11 --enable=warning,performance,portability --check-level=exhaustive --inline-suppr \
        --suppressions-list="$CONF/cppcheck-suppressions.txt" --error-exitcode=1 \
        --template='{file}:{line}: {severity}: {message} [{id}]' "$@"
}

# shellcheck disable=SC2329  # called through check
run_gcc() { # compiles everything once without optimisation and once like the host tests: they find different things
    bad=0
    for opt in O0 O2; do
        d=$OUT/gcc-$opt
        # Not an error: "too complex", GCC's note that it gave up on part of a function. They are counted below.
        CC=$GCC cmake -S "$CONF" -B "$d" -G Ninja -DCMAKE_BUILD_TYPE=None \
            -DCMAKE_C_FLAGS="-$opt -Werror -fanalyzer -Wanalyzer-too-complex -Wno-error=analyzer-too-complex" > /dev/null
        cmake --build "$d" --clean-first -j "$JOBS" -- -k 0 > "$OUT/gcc-$opt.log" 2>&1 && ok=1 || ok=
        echo "-$opt: $(grep -c 'Wanalyzer-too-complex\]' "$OUT/gcc-$opt.log" || true) time(s) given up on part of a function"
        [ -n "$ok" ] || { grep -v 'Wanalyzer-too-complex' "$OUT/gcc-$opt.log"; bad=1; }
    done
    return "$bad"
}

do_c() {
    for t in cmake ninja cppcheck "$GCC"; do
        command -v "$t" > /dev/null || { echo "analyze: $t is missing. Without it: $0 docker c" >&2; exit 1; }
    done
    wheels
    tidy=$TOOLS/venv/bin/clang-tidy
    { cppcheck --version; "$tidy" --version | grep version; "$GCC" --version | head -n 1; } | tee "$REPORT/versions-c.txt"

    # A leak and a NULL dereference, in a folder of its own that takes the project's .clang-tidy.
    mkdir -p "$OUT/planted"
    cp .clang-tidy "$OUT/planted/.clang-tidy"
    cat > "$OUT/planted/planted.c" << 'EOF'
#include <stdlib.h>
int planted(int n);
int planted(int n)
{
    int *p = NULL;
    char *leak = malloc(4);
    if (n > 3 && leak)
        return *p;
    free(leak);
    return 0;
}
EOF
    planted cppcheck nullPointer run_cppcheck "$OUT/planted/planted.c"
    planted clang-tidy core.NullDereference "$tidy" --quiet "$OUT/planted/planted.c" -- -std=c11
    planted "$GCC" analyzer-null-dereference "$GCC" -c -o /dev/null -Werror -fanalyzer "$OUT/planted/planted.c"

    CC=$GCC cmake -S "$CONF" -B "$OUT/db" -G Ninja -DCMAKE_BUILD_TYPE=None > /dev/null # compile_commands.json
    # clang-tidy reads every file once; the headers compiled on their own are left to the files that use them.
    python3 -c 'import json, os, sys
files = {os.path.realpath(c["file"]) for c in json.load(open(sys.argv[1])) if "/header_check/" not in c["file"]}
print("\n".join(sorted(files)))' "$OUT/db/compile_commands.json" > "$OUT/files.txt"
    echo "$(wc -l < "$OUT/files.txt") C files"
    [ "$(wc -l < "$OUT/files.txt")" -gt 30 ] || { echo "analyze: too few files" >&2; exit 1; }

    check cppcheck run_cppcheck -j "$JOBS" --project="$OUT/db/compile_commands.json"
    check clang-tidy xargs -P "$JOBS" -n 1 "$tidy" --quiet -p "$OUT/db" < "$OUT/files.txt"
    check gcc-fanalyzer run_gcc
    grep "given up on" "$REPORT/gcc-fanalyzer.log"
}

do_python() {
    wheels
    ruff=$TOOLS/venv/bin/ruff
    "$ruff" --version | tee "$REPORT/versions-python.txt"
    printf 'import subprocess\nsubprocess.run("x " + input(), shell=True, check=True)\n' > "$OUT/planted.py"
    planted ruff S602 "$ruff" check --no-cache --config ruff.toml "$OUT/planted.py"
    check ruff "$ruff" check --no-cache --output-format concise .
}

do_shell() {
    fetch shellcheck
    "$TOOLS/bin/shellcheck" --version | grep '^version:' | sed 's/^/shellcheck /' | tee "$REPORT/versions-shell.txt"
    # shellcheck disable=SC2016  # the planted script is meant to hold an unexpanded variable
    printf '#!/bin/sh\nrm -r $1/tmp\n' > "$OUT/planted.sh"
    planted shellcheck SC2086 "$TOOLS/bin/shellcheck" "$OUT/planted.sh"
    git ls-files | while IFS= read -r f; do
        case $f in
        *.sh) echo "$f" ;;
        *) [ ! -f "$f" ] || ! head -c 64 "$f" | head -n 1 | tr -d '\0' | grep -Eq '^#!.*[/ ](ba)?sh( |$)' || echo "$f" ;;
        esac
    done > "$OUT/scripts.txt"
    echo "$(wc -l < "$OUT/scripts.txt") shell scripts"
    [ "$(wc -l < "$OUT/scripts.txt")" -gt 10 ] || { echo "analyze: too few files" >&2; exit 1; }
    check shellcheck xargs "$TOOLS/bin/shellcheck" --format gcc < "$OUT/scripts.txt"
}

do_actions() {
    wheels
    fetch shellcheck
    fetch actionlint
    zizmor=$TOOLS/venv/bin/zizmor
    { "$TOOLS/bin/actionlint" --version | sed -n '1s/^/actionlint /p'; "$zizmor" --version; } |
        tee "$REPORT/versions-actions.txt"
    # Text from outside pasted into a script: both tools know this one.
    mkdir -p "$OUT/planted/.github/workflows"
    cat > "$OUT/planted/.github/workflows/planted.yml" << 'EOF'
on: pull_request
jobs:
  planted:
    runs-on: ubuntu-24.04
    steps:
      - run: echo "${{ github.event.pull_request.title }}"
EOF
    planted actionlint untrusted "$TOOLS/bin/actionlint" "$OUT/planted/.github/workflows/planted.yml"
    planted zizmor template-injection "$zizmor" --offline "$OUT/planted/.github/workflows/planted.yml"
    check actionlint "$TOOLS/bin/actionlint" -no-color -shellcheck "$TOOLS/bin/shellcheck" -pyflakes ''
    # --offline: no token, and no answer that changes from day to day.
    check zizmor "$zizmor" --offline --no-progress --color never --persona auditor .github
}

do_docker() { # <part>
    list=$(mktemp)
    trap 'rm -f "$list"' EXIT
    git ls-files -co --exclude-standard | while IFS= read -r f; do [ ! -f "$f" ] || echo "$f"; done > "$list"
    # COPYFILE_DISABLE: no "._" files from macOS. The copy gets a repository of its own, for "git ls-files".
    COPYFILE_DISABLE=1 tar -cf - -T "$list" | docker run --rm -i -m 3g "$IMAGE" sh -euc '
        mkdir /src && cd /src && tar -xf - --no-same-owner 2> /dev/null
        export DEBIAN_FRONTEND=noninteractive
        { apt-get update && apt-get install -y --no-install-recommends ca-certificates curl git python3 python3-venv \
            cmake ninja-build libc6-dev gcc-14 cppcheck; } > /tmp/apt.log 2>&1 || { cat /tmp/apt.log; exit 1; }
        git init -q && git add -A
        scripts/ci/analyze.sh "$1"' sh "$1"
}

do_summary() {
    echo "### Static analysis"
    echo
    echo '```'
    cat "$REPORT"/versions-*.txt 2>/dev/null || true
    for f in "$REPORT"/*.result; do
        [ -f "$f" ] && echo "$(basename "$f" .result): $(cat "$f")"
    done
    echo '```'
}

case $WHAT in
docker) do_docker "${2:-all}"; exit ;;
summary) do_summary; exit ;;
esac
mkdir -p "$TOOLS" "$REPORT"
case $WHAT in
c) do_c ;;
python) do_python ;;
shell) do_shell ;;
actions) do_actions ;;
all) do_c; do_python; do_shell; do_actions ;;
*) echo "usage: $0 [c|python|shell|actions|all|summary|docker [part]]" >&2; exit 2 ;;
esac
exit $FAIL
