#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Put badge files on the branch "badges", where shields.io reads them (docs/DEVELOPMENT.md, section 15):
#   scripts/ci/publish-badges.sh <folder with *.json> <remote> <commit that was measured>
# The branch has a history of its own and holds nothing but these files and a README. It is made if it does not exist,
# and a commit is added only if a file differs. No other branch is written. Nothing is published if "main" on the
# remote has moved on from the measured commit: an old run that is repeated must not bring back old numbers.
# GH_TOKEN: a token that may push. A credential helper hands it to git, so it is in no address and no argument.
set -eu
[ $# -eq 3 ] || { echo "usage: $0 <folder> <remote> <commit>" >&2; exit 2; }
FROM=$(cd "$1" && pwd)
REMOTE=$2
COMMIT=$3
ls "$FROM"/*.json > /dev/null

WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
cd "$WORK"
git init -q
git config user.name "github-actions[bot]"
git config user.email "github-actions[bot]@users.noreply.github.com"
# shellcheck disable=SC2016  # expanded by the shell that git starts, not by this one
git config credential.helper '!f() { echo username=x-access-token; echo "password=$GH_TOKEN"; }; f'

# Not in a pipe: a remote that does not answer has to end this script, not to look like a missing branch.
refs=$(git ls-remote "$REMOTE" refs/heads/main refs/heads/badges)
case $refs in
*"$COMMIT"*refs/heads/main*) ;;
*) echo "badges: $COMMIT is no longer the tip of main: nothing published"; exit 0 ;;
esac
case $refs in
*refs/heads/badges*)
    git fetch -q --depth 1 "$REMOTE" refs/heads/badges
    git checkout -q -b badges FETCH_HEAD ;;
*) git checkout -q --orphan badges ;;
esac
cp "$FROM"/*.json .
cat > README.md << 'EOF'
Written by the workflow "Host tests" after a push to `main`; do not edit. shields.io reads these files for the coverage
badges in the project's README. How the numbers come about: `docs/DEVELOPMENT.md`, section 15, on `main`.
EOF
git add -- *.json README.md
if git diff --cached --quiet; then
    echo "badges: unchanged"
    exit 0
fi
git commit -q -m "Coverage of $COMMIT"
git push -q "$REMOTE" HEAD:refs/heads/badges
echo "badges: published"
