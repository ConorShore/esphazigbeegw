#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Cheap checks on every tracked file:  scripts/ci/lint.sh [shell|python|node|warnings|details|all]
#   shell    sh -n on *.sh and on files that start with a sh or bash "#!" line; self-test of scripts/ci/coverage.sh
#   python   compile every *.py, warnings as errors (nothing is written, nothing is imported or run); self-tests of
#            scripts/ci/changed.py, coverage_report.py, pins.py, sbom/sbom.py and sbom/scan.py; pins that have to
#            agree with each other, and a Dependabot entry for each (scripts/ci/pins.py --consistent)
#   node     node --check on *.mjs and *.js
#   warnings no build file or source of ours escapes the compiler warning rule (firmware/warnings/check.py),
#            preceded by that script's self-test
#   details  no home directories, LAN addresses, USB serial numbers, scratch paths or e-mail addresses
#            in the tree (scripts/ci/check_local_details.py), preceded by that script's self-test
# Needs git, python3 and, for "node", node. Prints every failure before it exits with 1.
set -eu
cd "$(dirname "$0")/../.."
WHAT=${1:-all}
FAIL=0
LIST=$(mktemp)
trap 'rm -f "$LIST"' EXIT

lint_shell() {
    git ls-files > "$LIST"
    n=0
    while IFS= read -r f; do
        [ -f "$f" ] || continue
        case $f in
        *.sh) sh='sh' ;;
        *)
            case $(head -c 64 "$f" 2>/dev/null | head -n 1 | tr -d '\0') in
            '#!'*bash*) sh='bash' ;;
            '#!'*/sh* | '#!'*' sh'*) sh='sh' ;;
            *) continue ;;
            esac ;;
        esac
        n=$((n + 1))
        $sh -n "$f" || { echo "shell: syntax error in $f" >&2; FAIL=1; }
    done < "$LIST"
    echo "shell: $n file(s) parsed"
    scripts/ci/coverage.sh self-test || FAIL=1
}

lint_python() {
    git ls-files -z '*.py' | python3 -c '
import sys
import warnings
warnings.simplefilter("error")  # a SyntaxWarning (an invalid escape, "is" with a literal) fails too
paths = [p for p in sys.stdin.buffer.read().decode().split("\0") if p]
bad = 0
for path in paths:
    try:
        with open(path, "rb") as f:
            compile(f.read(), path, "exec", dont_inherit=True)
    except (SyntaxError, ValueError, Warning) as e:
        print(f"python: {path}: {e}", file=sys.stderr)
        bad += 1
print(f"python: {len(paths)} file(s) compiled with Python {sys.version.split()[0]}")
sys.exit(1 if bad else 0)' || FAIL=1
    python3 scripts/ci/changed.py --self-test || FAIL=1
    python3 scripts/ci/pins.py --self-test || FAIL=1
    python3 scripts/ci/pins.py --consistent || FAIL=1
    python3 scripts/ci/sbom/sbom.py --self-test || FAIL=1
    python3 scripts/ci/sbom/scan.py --self-test || FAIL=1
    python3 scripts/ci/coverage_report.py --self-test || FAIL=1
}

lint_node() {
    git ls-files '*.mjs' '*.js' > "$LIST"
    n=0
    while IFS= read -r f; do
        n=$((n + 1))
        node --check "$f" || { echo "node: syntax error in $f" >&2; FAIL=1; }
    done < "$LIST"
    echo "node: $n file(s) checked with Node $(node --version)"
}

lint_warnings() {
    python3 firmware/warnings/check.py --self-test || FAIL=1
    python3 firmware/warnings/check.py || FAIL=1
}

lint_details() {
    python3 scripts/ci/check_local_details.py --self-test || FAIL=1
    python3 scripts/ci/check_local_details.py || FAIL=1
}

case $WHAT in
shell) lint_shell ;;
python) lint_python ;;
node) lint_node ;;
warnings) lint_warnings ;;
details) lint_details ;;
all) lint_shell; lint_python; lint_node; lint_warnings; lint_details ;;
*) echo "usage: $0 [shell|python|node|warnings|details|all]" >&2; exit 2 ;;
esac
exit $FAIL
