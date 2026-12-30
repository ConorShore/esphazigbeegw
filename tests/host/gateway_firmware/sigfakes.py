# SPDX-License-Identifier: AGPL-3.0-or-later
"""A release key that exists only while the tests run, and what the release pipeline would sign with it."""
import base64
import hashlib
import io
import json

from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey
from cryptography.hazmat.primitives.serialization import Encoding, PublicFormat
from gateway_firmware import signature
from gateway_firmware.signature import SIGNATURE, STATEMENT

ENVIRONMENT = "ZBGW_TEST_RELEASE_KEY"  # the public half, for the test code in child processes; the app does not know it
NAME = "test"


class Key:
    def __init__(self, name=NAME):
        self.name, self._private = name, Ed25519PrivateKey.generate()
        der = self._private.public_key().public_bytes(Encoding.DER, PublicFormat.SubjectPublicKeyInfo)
        self.public = base64.b64encode(der).decode()

    def line(self, octets, name=None):
        return f"{name or self.name} {base64.b64encode(self._private.sign(octets)).decode()}\n".encode()


KEY = Key()


def trust(public=None):
    """No release is pinned: the made-up ones have the version 0.2.0, too."""
    return signature.Trust({NAME: public or KEY.public}, {})


def statement(version, files, **changes):
    """files: {name: octets}"""
    return (json.dumps({"type": "esphazigbeegw-release", "schema": 1, "version": version, "commit": "0" * 40,
                        "files": {n: hashlib.sha256(d).hexdigest() for n, d in files.items()}, **changes}) + "\n").encode()


def signed(version, files, *keys, **changes):
    """The files and the two that belong to them."""
    text = statement(version, files, **changes)
    return {**files, STATEMENT: text, SIGNATURE: b"".join(key.line(text) for key in keys or (KEY,))}


def proof(version, files, *keys, **changes):
    done = signed(version, files, *keys, **changes)
    return signature.Proof(done[STATEMENT], done[SIGNATURE])


def proof_of(image, data):
    """For an image.Image and its octets."""
    return proof(image.version, {image.profile.image_file.format(image.version): data})


class ExchangeAfterCheck(io.StringIO):
    """The log of a child process. As soon as it says that the signature is good, the file gets other contents."""

    def __init__(self, path, data):
        super().__init__()
        self.path, self.data, self.done = path, data, False

    def write(self, text):
        if "signature: signed with" in text:
            assert not self.done
            self.path.write_bytes(self.data)
            self.done = True
        return super().write(text)
