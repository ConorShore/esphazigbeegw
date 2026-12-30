#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Cheap checks on every tracked file:  scripts/ci/lint.sh [shell|python|node|warnings|details|all]
#   shell    sh -n on *.sh and on files that start with a sh or bash "#!" line; self-test of scripts/ci/coverage.sh
#   python   compile every *.py, warnings as errors (nothing is written, nothing is imported or run); self-tests of
#            scripts/ci/changed.py, coverage_report.py, ha_install.py, pins.py, sbom/sbom.py and sbom/scan.py; pins
#            that have to agree with each other, and a Dependabot entry for each (scripts/ci/pins.py --consistent)
#   node     node --check on *.mjs and *.js
#   warnings no build file or source of ours escapes the compiler warning rule (firmware/warnings/check.py),
#            preceded by that script's self-test
#   details  no home directories, LAN addresses, USB serial numbers, scratch paths or e-mail addresses
#            in the tree (scripts/ci/check_local_details.py), preceded by that script's self-test; and the release key
#            stays where it belongs: no private key in the tree, and no way to the secret but the one in release.yml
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
    python3 scripts/ci/ha_install.py --self-test || FAIL=1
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

# A match in the workflows, or in the tree, that must not be there: <message> <arguments of git grep>
# GitHub takes the names of secrets and environments in any case, so the workflows are searched with -i.
lint_none() {
    message=$1
    shift
    if git grep -nE "$@"; then echo "release key: $message" >&2; FAIL=1; fi
}

lint_release_key() {
    flows=':(glob).github/workflows/**'
    release=.github/workflows/release.yml
    lint_none "a pull request from a fork must never run with secrets" -i -e 'pull_request_target' -- "$flows"
    lint_none "only release.yml may name the signing key and its environment" \
        -i -e 'FIRMWARE_SIGNING_KEY|release-signing' -- "$flows" ":!$release"
    # The word "secrets" may be followed by ".NAME" and by nothing else, in comments too: GitHub looks into those of a script.
    # So "secrets: inherit", toJSON(secrets), secrets['X'] and secrets.* do not pass.
    lint_none "secrets are named one by one, as secrets.NAME" -i -e 'secrets *($|[^ .]|\. *($|[^ A-Z_]))' -- "$flows"
    n=$(grep -oiE 'secrets *\. *FIRMWARE_SIGNING_KEY' "$release" | wc -l | tr -d ' ')  # each one, not each line
    [ "$n" = 1 ] || { echo "release key: $release reads the secret in $n places, want 1" >&2; FAIL=1; }
    # The brackets keep the pattern from matching this line.
    lint_none "a private key is in the tree. If it was pushed, it is lost: replace it" -e 'BEGIN[ ][A-Z0-9 ]*PRIVATE[ ]KEY'
    echo "release key: checked"
}

case $WHAT in
shell) lint_shell ;;
python) lint_python ;;
node) lint_node ;;
warnings) lint_warnings ;;
details) lint_details; lint_release_key ;;
all) lint_shell; lint_python; lint_node; lint_warnings; lint_details; lint_release_key ;;
*) echo "usage: $0 [shell|python|node|warnings|details|all]" >&2; exit 2 ;;
esac
exit $FAIL
