# SPDX-License-Identifier: AGPL-3.0-or-later
"""The signature of a release: is this firmware from this project?

A release has two files for this. The statement, esphazigbeegw-release.json, names the version, the commit and the SHA-256
of every other file of the release. The signature, esphazigbeegw-release.sig, has one line for each key that signed the
statement: the name of the key and an Ed25519 signature over the exact octets of the statement.

Proof.check() is called three times on the way to a board: when a release is offered, after the download, and once more in
the child process that writes, on the very octets that it writes. Nothing here falls back to "not checked": whatever goes
wrong is a refusal. scripts/ci/release_assets.py writes the statement and scripts/ci/sign-release.sh the signature.
"""
import base64
import binascii
import dataclasses
import hashlib
import json
import logging
import pathlib
import re

from . import image as images, trust as listed

log = logging.getLogger("gateway_firmware")

STATEMENT, SIGNATURE = "esphazigbeegw-release.json", "esphazigbeegw-release.sig"
STATEMENT_LIMIT, SIGNATURE_LIMIT = 64 * 1024, 1024
TYPE, SCHEMA = "esphazigbeegw-release", 1
SIGNATURES_MAX = 4
KEY_NAME = re.compile(r"[a-z0-9-]{1,32}")
# 64 octets in base64. The last character carries only two of their bits. b64decode() ignores the others, so they have to be 0:
# there is one way only to write a signature.
_LINE = re.compile(r"([a-z0-9-]{1,32}) ([A-Za-z0-9+/]{85}[AQgw]==)")
_FILE = re.compile(r"[A-Za-z0-9._-]+")
_PUBLIC_KEY = re.compile(r"-----BEGIN PUBLIC KEY-----\n([A-Za-z0-9+/=]{60})\n-----END PUBLIC KEY-----\n?")


@dataclasses.dataclass(frozen=True)
class Trust:
    """keys and releases as in trust.py."""
    keys: dict
    releases: dict


DEFAULT = Trust(listed.KEYS, listed.RELEASES)  # looked up at every call, so that the tests can put their own key here


def _refused(message):
    return images.ManifestError("signature", message)


def _text(octets, limit, name):
    if octets is None:
        raise _refused(f"the release has no {name}")
    if len(octets) > limit:
        raise _refused(f"{name} is too large")
    try:
        return octets.decode("ascii")
    except ValueError:
        raise _refused(f"{name} is not ASCII text") from None


def _signatures(octets):
    """{name of the key: 64 octets}"""
    lines = _text(octets, SIGNATURE_LIMIT, SIGNATURE).split("\n")
    if lines.pop() != "" or not 1 <= len(lines) <= SIGNATURES_MAX:
        raise _refused(f"{SIGNATURE} does not have 1 to {SIGNATURES_MAX} whole lines")
    found = {}
    for line in lines:
        parts = _LINE.fullmatch(line)
        if not parts or parts[1] in found:
            raise _refused(f"{SIGNATURE} has a bad line")
        try:
            found[parts[1]] = base64.b64decode(parts[2], validate=True)
        except binascii.Error:
            raise _refused(f"{SIGNATURE} has a bad line") from None
    return found


def _is_valid(key, signature, statement):
    """key: as in trust.KEYS."""
    try:
        from cryptography.exceptions import InvalidSignature
        from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PublicKey
        from cryptography.hazmat.primitives.serialization import load_der_public_key
        public = load_der_public_key(base64.b64decode(key, validate=True))
        if not isinstance(public, Ed25519PublicKey):
            raise ValueError("not an Ed25519 key")
    except Exception as e:  # noqa: BLE001  without a working check nothing is installed, whatever the reason
        log.error("signatures cannot be checked: %s: %s", type(e).__name__, e)
        raise _refused("the signature cannot be checked by this app") from None
    try:
        public.verify(signature, statement)
    except InvalidSignature:
        return False
    return True


def _signer(trust, statement, signature):
    """Name of the listed key that signed the statement."""
    _text(statement, STATEMENT_LIMIT, STATEMENT)
    known = {name: octets for name, octets in _signatures(signature).items() if name in trust.keys}
    if not known:
        raise _refused("signed with a key that this app does not list")
    valid = [name for name, octets in known.items() if _is_valid(trust.keys[name], octets, statement)]
    if not valid:
        raise _refused("the signature is wrong")
    return valid[0]


def _hex(value, digits):
    return isinstance(value, str) and re.fullmatch(f"[0-9a-f]{{{digits}}}", value) is not None


def _parse(statement):
    """The statement as a dictionary. Only for one whose signature is valid."""
    try:
        found = json.loads(statement)
    except (ValueError, RecursionError):
        raise _refused(f"{STATEMENT} is not JSON") from None
    if not isinstance(found, dict) or found.get("type") != TYPE or type(found.get("schema")) is not int:
        raise _refused(f"{STATEMENT} is not the statement of a release")
    if found["schema"] > SCHEMA:
        raise images.ManifestError("newer_app", "a newer format of the statement")
    files = found.get("files")
    if found["schema"] != SCHEMA or set(found) != {"type", "schema", "version", "commit", "files"} or \
            not isinstance(found["version"], str) or not _hex(found["commit"], 40) or \
            not isinstance(files, dict) or not files or \
            not all(_FILE.fullmatch(name) and _hex(value, 64) for name, value in files.items()):
        raise _refused(f"{STATEMENT} is malformed")
    return found


def is_pinned(version):
    """Whether the app knows the contents of this release and needs no signature for it."""
    return version in DEFAULT.releases


@dataclasses.dataclass(frozen=True)
class Proof:
    """What came with a release to show where it is from: the octets of the two files, None for one that is missing.
    unsigned: somebody has said on the command line that nothing is to be checked."""
    statement: bytes | None = dataclasses.field(repr=False)
    signature: bytes | None = dataclasses.field(repr=False)
    unsigned: bool = False

    def as_dict(self):
        """For the request to a child process."""
        if self.unsigned:
            return {"unsigned": True}
        return {name: None if octets is None else octets.decode("ascii", "replace")
                for name, octets in (("statement", self.statement), ("signature", self.signature))}

    @classmethod
    def from_dict(cls, given):
        """image.ManifestError unless it is exactly one of the two forms of as_dict()."""
        if isinstance(given, dict):
            if set(given) == {"unsigned"} and given["unsigned"] is True:
                return UNSIGNED
            if set(given) == {"statement", "signature"} and \
                    all(value is None or isinstance(value, str) for value in given.values()):
                return cls(*(value if value is None else value.encode("utf-8", "surrogatepass")
                             for value in (given["statement"], given["signature"])))
        raise _refused("no usable proof of where the firmware is from")

    def check(self, version, files):
        """Refuse with image.ManifestError unless all these files, {name: octets}, belong to the release `version` of
        this project. Returns how that is known, for the log. kind "signature", or "newer_app" for a statement in a
        newer format with a valid signature."""
        if not files:
            raise ValueError("nothing to check")
        if self.unsigned:
            return "not checked (--unsigned)"
        trust = DEFAULT
        if version in trust.releases:  # nothing that was downloaded with it counts
            expected, how = trust.releases[version], f"release {version}, known by its SHA-256"
        else:
            how = "signed with " + _signer(trust, self.statement, self.signature)
            found = _parse(self.statement)
            if found["version"] != version:
                raise _refused("the signature is for another version")
            expected = found["files"]
        for name, octets in files.items():
            if name not in expected:
                raise _refused(f"{name} is not part of the release")
            if hashlib.sha256(octets).hexdigest() != expected[name]:
                raise _refused(f"{name} is not the file of the release")
        return how


UNSIGNED = Proof(None, None, True)


def _read(path, limit):
    """At most one octet more than allowed: check() then refuses it. None if there is no such file."""
    try:
        with open(path, "rb") as file:
            return file.read(limit + 1)
    except FileNotFoundError:
        return None


def read(folder, version):
    """Proof from a folder with the files of a release. OSError."""
    if is_pinned(version):
        return Proof(None, None)
    folder = pathlib.Path(folder)
    return Proof(_read(folder / STATEMENT, STATEMENT_LIMIT), _read(folder / SIGNATURE, SIGNATURE_LIMIT))


def public_key(text):
    """The entry for trust.KEYS from the text of a public key file, or ValueError."""
    found = _PUBLIC_KEY.fullmatch(text)
    if not found:
        raise ValueError("not the file of an Ed25519 public key")
    return found[1]


def _signers(trust, statement, signature):
    """Names of the keys that signed the statement. Stricter than _signer(): every signature has to be valid and by a listed
    key. Otherwise a wrong second key would go unnoticed until an app comes that lists only that one."""
    _text(statement, STATEMENT_LIMIT, STATEMENT)
    given = _signatures(signature)
    if not given:  # _signatures() refuses that, too. The loop below would accept a release that nobody signed
        raise _refused("nobody signed the release")
    for name, octets in given.items():
        if name not in trust.keys:
            raise _refused(f"signed with {name}, a key that this app does not list")
        if not _is_valid(trust.keys[name], octets, statement):
            raise _refused(f"the signature by {name} is wrong")
    return list(given)


def check_folder(folder, trust, tag=None):
    """The release pipeline's check of all files of a release: the folder holds what the statement names and the two files,
    nothing else, and every signature is good. Returns (the statement as a dictionary, names of the keys). OSError,
    image.ManifestError. No release is accepted without a signature here."""
    folder = pathlib.Path(folder)
    statement = _read(folder / STATEMENT, STATEMENT_LIMIT)
    signers = _signers(trust, statement, _read(folder / SIGNATURE, SIGNATURE_LIMIT))
    found = _parse(statement)
    if tag is not None and tag != "fw-v" + found["version"]:
        raise _refused("the signature is for another version")
    there = {path.name for path in folder.iterdir()}
    expected = {*found["files"], STATEMENT, SIGNATURE}
    if there != expected:
        raise _refused("not the files of the release: " + ", ".join(sorted(there ^ expected)))
    for name, digest in found["files"].items():
        if hashlib.sha256((folder / name).read_bytes()).hexdigest() != digest:
            raise _refused(f"{name} is not the file of the release")
    return found, signers
