# SPDX-License-Identifier: AGPL-3.0-or-later
"""Whose firmware this app installs. Data only: scripts/ci/release_assets.py loads this file by its path.

Public keys and hashes, nothing secret. A private key never belongs into this repository.
docs/DEVELOPMENT.md, "The release key", says how a key gets here and how it is replaced.
"""

# {name of a release key: base64 of its public key in DER form}, that is the one line of 60 characters between
# "BEGIN PUBLIC KEY" and "END PUBLIC KEY" of the file that openssl makes. The name is the first word of a line in
# esphazigbeegw-release.sig. A release needs one valid signature by any of these keys.
# fw-1: made on 2026-12-30. Until a release is signed with it, only the releases below can be installed.
KEYS = {
    "fw-1": "MCowBQYDK2VwAyEAsOrqoU4ZYPAqoI2hkezA3J+shkR8VeYF/pQpWmXNRWw=",
}

# {version: {name of a file: SHA-256}}: releases from before the signatures. They are known by their contents, and no
# signature makes other contents acceptable under these versions. Nothing is added here for a signed release,
# with one exception: the newest good release after its key was stolen. docs/DEVELOPMENT.md, "Replacing the key".
RELEASES = {
    "0.2.0": {
        "esphazigbeegw-manifest.json": "a5c5c9aa55a37a92ebb7f3f0a50a18562155779b4dedad27be079883fcba45ac",
        "esphazigbeegw-rcp-0.2.0.bin": "6e62d75eed4e870a28b1ff5d243dba9cc1e47d06e1ad1392133241a39168a0d8",
        "esphazigbeegw-factory-0.2.0.zip": "1b82d81eb31940a10246e9ab72e0d06b52ce361258860247f963f5ecf8ef6105",
        "SHA256SUMS": "e91e2441a7aad327a2d986d8a19b1071bfd0a11bd6648f800b0efcba55f64ef4",
    },
}
