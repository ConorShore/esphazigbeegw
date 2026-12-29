#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Sign the files of a firmware release:
#   scripts/ci/sign-release.sh DIST NAME=KEYFILE [NAME=KEYFILE]...
#   DIST      folder with all files of the release and nothing else, as scripts/ci/release_assets.py makes it
#   NAME      name of the key in host/gateway_firmware/gateway_firmware/trust.py, for example fw-1
#   KEYFILE   private Ed25519 key as "openssl genpkey" writes it. Up to four keys, for the time in which one is replaced
#
# First every file is compared with the statement, esphazigbeegw-release.json, both ways. Then the statement is signed, and
# DIST/esphazigbeegw-release.sig gets one line for each key: its name and the signature in base64. Each signature is
# checked with the public half of its key before anything is written.
# Only the job "sign" of .github/workflows/release.yml runs this with the real key. The tests, the dry run of the pipeline
# and you can run it with a throwaway key. Nothing of a private key is ever printed: keep "set -x" out of this file.
# Needs OpenSSL 3 or later (macOS has LibreSSL in /usr/bin), jq, and sha256sum or shasum.
set -eu
umask 077
STATEMENT=esphazigbeegw-release.json
SIGNATURE=esphazigbeegw-release.sig

fail() {
    echo "sign-release: $*" >&2
    exit 1
}

[ $# -ge 2 ] && [ $# -le 5 ] || { echo "usage: $0 DIST NAME=KEYFILE [NAME=KEYFILE]..." >&2; exit 2; }
command -v openssl > /dev/null || fail "openssl is missing"
command -v jq > /dev/null || fail "jq is missing"
FOUND=$(openssl version)
case $FOUND in
"OpenSSL "[012].*) fail "$FOUND is too old: OpenSSL 3 or later is needed" ;;
"OpenSSL "*) ;;
*) fail "OpenSSL 3 or later is needed, and the openssl that was found is $FOUND" ;;
esac
if command -v sha256sum > /dev/null; then SUM=sha256sum; else SUM='shasum -a 256'; fi

DIST=$1
shift
[ -f "$DIST/$STATEMENT" ] || fail "$DIST has no $STATEMENT"
[ ! -e "$DIST/$SIGNATURE" ] || fail "$DIST has a $SIGNATURE already"
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

# The statement names every other file, and every file is the one that it names.
jq -e '.type == "esphazigbeegw-release" and .schema == 1 and (.files | length > 0)
       and all(.files | to_entries[]; (.key | test("\\A[A-Za-z0-9._-]+\\z")) and (.value | test("\\A[0-9a-f]{64}\\z")))' \
    "$DIST/$STATEMENT" > /dev/null || fail "$STATEMENT is not the statement of a release"
jq -r '.files | to_entries[] | "\(.value)  \(.key)"' "$DIST/$STATEMENT" > "$WORK/sums"
{ jq -r '.files | keys[]' "$DIST/$STATEMENT"; echo "$STATEMENT"; } | LC_ALL=C sort > "$WORK/named"
find "$DIST" -mindepth 1 -maxdepth 1 -exec basename {} \; | LC_ALL=C sort > "$WORK/there"
cmp -s "$WORK/named" "$WORK/there" || {
    diff "$WORK/named" "$WORK/there" >&2 || true
    fail "the files in $DIST are not those that $STATEMENT names"
}
(cd "$DIST" && $SUM -c "$WORK/sums" > "$WORK/checked" 2>&1) || {
    grep -v ': OK$' "$WORK/checked" >&2 || true
    fail "a file is not the one that $STATEMENT names"
}

: > "$WORK/signature"
for pair; do
    name=${pair%%=*}
    key=${pair#*=}
    case $name in
    "$pair" | '' | *[!a-z0-9-]*) fail "give each key as NAME=KEYFILE, the name in a-z, 0-9 and -" ;;
    esac
    [ ${#name} -le 32 ] || fail "the name of a key has at most 32 characters"
    ! grep -q "^$name " "$WORK/signature" || fail "two keys with the name $name"
    [ -s "$key" ] || fail "there is no key for $name"
    openssl pkey -in "$key" -pubout -out "$WORK/public.pem" 2> /dev/null || fail "the file for $name is not a private key"
    openssl pkey -pubin -in "$WORK/public.pem" -noout -text | grep -qi '^ED25519 Public-Key' ||
        fail "the key $name is not an Ed25519 key"
    openssl pkeyutl -sign -rawin -inkey "$key" -in "$DIST/$STATEMENT" -out "$WORK/raw" || fail "signing with $name failed"
    openssl pkeyutl -verify -rawin -pubin -inkey "$WORK/public.pem" -sigfile "$WORK/raw" -in "$DIST/$STATEMENT" > /dev/null ||
        fail "the signature by $name is wrong"
    [ "$(wc -c < "$WORK/raw")" -eq 64 ] || fail "the signature by $name does not have 64 octets"
    echo "$name $(openssl base64 -A -in "$WORK/raw")" >> "$WORK/signature"
    echo "signed with $name, public key $(sed -n 2p "$WORK/public.pem")"
done
cp "$WORK/signature" "$DIST/$SIGNATURE"
chmod 644 "$DIST/$SIGNATURE"
echo "$(wc -l < "$WORK/sums" | tr -d ' ') files, $(jq -r '"version \(.version), commit \(.commit)"' "$DIST/$STATEMENT")"
