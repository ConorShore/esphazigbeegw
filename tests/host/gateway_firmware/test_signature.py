# SPDX-License-Identifier: AGPL-3.0-or-later
"""The signature of a release: what is accepted, and everything that is not. All keys are made here."""
import base64
import hashlib
import json
import sys

import pytest
from conftest import SHIPPED
from cryptography.hazmat.primitives.asymmetric import ec, ed25519
from cryptography.hazmat.primitives.serialization import Encoding, PublicFormat
from fwfakes import make_esp32_image, make_image
from gateway_firmware import image, signature
from gateway_firmware.profile import ESP32, S3
from gateway_firmware.signature import SIGNATURE, STATEMENT, UNSIGNED, Proof, Trust
from newfakes import files_of
from sigfakes import KEY, Key, proof, signed, statement

MANIFEST, ARCHIVE, APP = S3.manifest_file, S3.factory_file.format("0.2.0"), S3.image_file.format("0.2.0")
FILES = {name: data for name, data in files_of("0.2.0").items() if name not in (STATEMENT, SIGNATURE)}
TEXT = statement("0.2.0", FILES)
FW1, FW2 = Key("fw-1"), Key("fw-2")


def refused(checked, version="0.2.0", files=None, kind="signature", match=None):
    with pytest.raises(image.ManifestError, match=match) as e:
        checked.check(version, FILES if files is None else files)
    assert e.value.kind == kind


def trusting(monkeypatch, *keys, releases=None):
    monkeypatch.setattr(signature, "DEFAULT", Trust({key.name: key.public for key in keys}, releases or {}))


def test_good():
    good = proof("0.2.0", FILES)
    assert good.check("0.2.0", FILES) == "signed with test"
    for name, data in FILES.items():
        assert good.check("0.2.0", {name: data})
    assert Proof.from_dict(json.loads(json.dumps(good.as_dict()))) == good
    assert KEY.public not in repr(good) and "Proof(unsigned=False)" == repr(good)


def test_nothing_to_check_is_a_mistake_of_the_caller():
    for checked in (proof("0.2.0", FILES), UNSIGNED):
        with pytest.raises(ValueError, match="nothing to check"):
            checked.check("0.2.0", {})


def test_another_key():
    refused(proof("0.2.0", FILES, Key("other")), match="does not list")
    refused(proof("0.2.0", FILES, Key()), match="the signature is wrong")  # under the name of ours


@pytest.mark.parametrize("name", sorted(FILES))
def test_an_altered_file(name):
    data = FILES[name]
    for bad in (data[:-1], data + b"\n", b"", data[:50] + bytes((data[50] ^ 1,)) + data[51:]):
        refused(proof("0.2.0", FILES), files={**FILES, name: bad}, match="is not the file")


def almost(digest):
    """The SHA-256 with one other digit, for each of its places."""
    return [digest[:i] + f"{int(digest[i], 16) ^ 1:x}" + digest[i + 1:] for i in range(64)]


def test_the_whole_hash_is_compared(tmp_path, monkeypatch):
    """Otherwise somebody could search for an altered file whose hash has the same beginning."""
    digests = {name: hashlib.sha256(data).hexdigest() for name, data in FILES.items()}
    folder = write(tmp_path / "a", FILES)
    for bad in almost(digests[APP]):
        text = json.dumps(altered(files={**digests, APP: bad})).encode()
        refused(Proof(text, KEY.line(text)), match=f"{APP} is not the file")
        write(folder, {STATEMENT: text, SIGNATURE: KEY.line(text)})
        with pytest.raises(image.ManifestError, match=f"{APP} is not the file"):
            signature.check_folder(folder, Trust({"test": KEY.public}, {}))
    for bad in almost(digests[APP]):
        trusting(monkeypatch, releases={"0.2.0": {**digests, APP: bad}})
        refused(Proof(None, None), match=f"{APP} is not the file")


def test_a_file_that_the_statement_does_not_name():
    refused(proof("0.2.0", FILES), files={**FILES, "more.bin": b""}, match="not part of the release")


def test_an_altered_statement():
    """Anything at all: the signature covers its octets, not its meaning."""
    line = KEY.line(TEXT)
    for bad in (TEXT + b"\n", TEXT[:-1], b" " + TEXT, TEXT.replace(b'"0.2.0"', b'"0.2.1"'), json.dumps(json.loads(TEXT), indent=1).encode(),
                TEXT.replace(b"0" * 40, b"1" * 40), b"{}", b"x"):
        assert bad != TEXT
        refused(Proof(bad, line), match="the signature is wrong")


def test_another_release():
    """A genuine older release under a newer version, and files of two genuine releases mixed."""
    old = files_of("0.1.5")
    old_proof = Proof(old[STATEMENT], old[SIGNATURE])
    names = [n for n in old if n not in (STATEMENT, SIGNATURE)]
    assert old_proof.check("0.1.5", {n: old[n] for n in names})
    refused(old_proof, version="0.3.0", files={n: old[n] for n in names}, match="for another version")
    refused(old_proof)
    refused(Proof(old[STATEMENT], KEY.line(TEXT)))
    refused(Proof(TEXT, old[SIGNATURE]))
    refused(proof("0.2.0", FILES), files={MANIFEST: old[MANIFEST]})
    refused(proof("0.2.0", FILES), files={MANIFEST: FILES[MANIFEST], S3.image_file.format("0.1.5"): old[S3.image_file.format("0.1.5")]})


@pytest.mark.parametrize("signed_for, offered_as", [
    ("0.3.0-rc.1", "0.3.0"), ("0.3.0", "0.3.0-rc.1"), ("0.3.0-rc.1", "0.3.0-rc.2"), ("0.3.0-rc.1", "0.3.0-rc.10"),
    ("0.2", "0.2.0"), (" 0.2.0", "0.2.0"), ("0.2.0\n", "0.2.0"), ("", "0.2.0")])
def test_a_version_that_is_almost_the_same(signed_for, offered_as):
    """Above all a signed pre-release that is offered as the full version after it."""
    assert proof(signed_for, FILES).check(signed_for, FILES)
    refused(proof(signed_for, FILES), version=offered_as, match="for another version")


def test_the_image_of_the_other_board_under_the_name_of_this_one():
    other = make_esp32_image("0.2.0")
    both = {APP: make_image("0.2.0"), ESP32.image_file.format("0.2.0"): other}
    good = proof("0.2.0", both)
    assert good.check("0.2.0", both)
    refused(good, files={APP: other}, match="is not the file")


def test_missing_files():
    line = KEY.line(TEXT)
    refused(Proof(None, line), match="has no esphazigbeegw-release.json")
    refused(Proof(TEXT, None), match="has no esphazigbeegw-release.sig")
    refused(Proof(None, None))


def test_a_key_is_replaced(monkeypatch):
    first, both, second = (proof("0.2.0", FILES, *keys) for keys in ((FW1,), (FW1, FW2), (FW2,)))
    trusting(monkeypatch, FW1)  # the app before
    assert first.check("0.2.0", FILES) == both.check("0.2.0", FILES) == "signed with fw-1"
    refused(second, match="does not list")
    trusting(monkeypatch, FW1, FW2)
    for checked in (first, both, second):
        assert checked.check("0.2.0", FILES)
    trusting(monkeypatch, FW2)  # and in the end
    assert both.check("0.2.0", FILES) == second.check("0.2.0", FILES) == "signed with fw-2"
    refused(first, match="does not list")


def test_one_valid_signature_is_enough(monkeypatch):
    trusting(monkeypatch, FW1, FW2)
    text = TEXT
    assert Proof(text, Key("fw-1").line(text) + FW2.line(text)).check("0.2.0", FILES) == "signed with fw-2"
    refused(Proof(text, Key("fw-1").line(text) + Key("fw-2").line(text)))
    refused(Proof(text, FW1.line(text, "fw-2") + FW2.line(text, "fw-1")))  # the names exchanged


def test_no_key_is_listed(monkeypatch):
    """As the app is until the key exists."""
    trusting(monkeypatch)
    refused(proof("0.2.0", FILES), match="does not list")
    refused(Proof(None, None))


def test_a_pinned_release(monkeypatch):
    pinned = {n: hashlib.sha256(d).hexdigest() for n, d in FILES.items()}
    trusting(monkeypatch, FW1, releases={"0.2.0": pinned})
    strange = proof("0.2.0", {APP: b"evil"}, FW1)
    for checked in (Proof(None, None), strange, Proof(b"\xff", b"\xff")):  # what lies next to it does not matter
        assert checked.check("0.2.0", FILES) == "release 0.2.0, known by its SHA-256"
        for name in FILES:
            refused(checked, files={name: FILES[name] + b"x"}, match="is not the file")
        refused(checked, files={APP: b"evil"})
        refused(checked, files={"evil": b"evil"}, match="not part")
    refused(Proof(None, None), version="0.2.1", files=FILES)


def test_the_release_that_the_app_comes_with(monkeypatch):
    """A made-up 0.2.0 is not the real one, and a signature of the project does not change that."""
    monkeypatch.setattr(signature, "DEFAULT", Trust({"test": KEY.public}, SHIPPED.releases))
    refused(proof("0.2.0", FILES), match="is not the file")
    assert signature.is_pinned("0.2.0") and not signature.is_pinned("0.2.0-rc.2") and not signature.is_pinned("0.3.0")


def altered(**changes):
    return {**json.loads(TEXT), **changes}


def test_a_newer_format():
    """Only a valid signature makes it a reason to update the app."""
    for new in (altered(schema=2), {"type": "esphazigbeegw-release", "schema": 7, "else": 1}):
        text = json.dumps(new).encode()
        refused(Proof(text, KEY.line(text)), kind="newer_app")
        refused(Proof(text, Key().line(text)))


@pytest.mark.parametrize("bad", [
    b"", b"x", b"[]", b"7", b"null", b"[" * 60000, b'{"a":' * 10000, altered(schema=True), altered(schema=0), altered(schema="1"),
    altered(schema=1.0), altered(schema=None), altered(type="x"), altered(type=None), altered(more=1), altered(version=2),
    altered(version=None), altered(commit="0" * 39), altered(commit="A" * 40),
    altered(commit=None), altered(files={}), altered(files=[]), altered(files=None), altered(files={"a/b": "0" * 64}),
    altered(files={"": "0" * 64}), altered(files={APP: "0" * 63}), altered(files={APP: "A" * 64}), altered(files={APP: None}),
    altered(files={APP: "0" * 64 + "\n"}), altered(files={"a\n": "0" * 64}), {"type": "esphazigbeegw-release", "schema": 1}],
    ids=lambda b: str(b)[:40] if isinstance(b, bytes) else None)
def test_a_malformed_statement_with_a_valid_signature(bad):
    text = bad if isinstance(bad, bytes) else json.dumps(bad).encode()
    refused(Proof(text, KEY.line(text)), match="is not JSON|is not the statement|is malformed")


def test_sizes_and_characters_of_the_statement():
    padded = TEXT + b" " * (signature.STATEMENT_LIMIT - len(TEXT))
    assert Proof(padded, KEY.line(padded)).check("0.2.0", FILES)
    for bad in (padded + b" ", TEXT + "\u00e4".encode(), TEXT.decode().encode("utf-16")):
        refused(Proof(bad, KEY.line(bad)), match="too large|not ASCII")


LINE = KEY.line(TEXT)


@pytest.mark.parametrize("bad", [
    b"", b"\n", LINE[:-1], LINE + b"\n", b"\n" + LINE, LINE.replace(b"\n", b"\r\n"), LINE.replace(b" ", b"  "), b" " + LINE,
    LINE.replace(b" ", b"\t"), LINE[:-1] + b" \n", LINE + LINE, LINE + b"x\n", LINE.replace(b"test", b"Test"),
    LINE.replace(b"test", b"t" * 33), LINE.replace(b"test", b""), LINE[:-3] + b"\n", LINE[:-3] + b"A=\n", LINE[:-3] + b"AA\n",
    LINE.replace(b"==", b"==="), LINE[:20] + b"-" + LINE[21:], LINE[:20] + b"=" + LINE[21:], LINE[:20] + b"\xff" + LINE[21:],
    LINE + b"".join(KEY.line(TEXT, f"k{i}") for i in range(4)), LINE + b"x" * 1024, b"\0" + LINE])
def test_a_bad_signature_file(bad):
    refused(Proof(TEXT, bad))


def test_which_check_refuses_a_signature_file():
    refused(Proof(TEXT, LINE + b"x" * signature.SIGNATURE_LIMIT), match="too large")
    for bad in (b"", LINE[:-1], LINE + b"x", LINE + LINE[:-1], LINE * 5):
        refused(Proof(TEXT, bad), match="does not have 1 to 4 whole lines")
    for bad in (b"\n", LINE + b"\n", LINE + LINE):
        refused(Proof(TEXT, bad), match="has a bad line")


def test_a_signature_is_written_in_one_way_only():
    """Found by test_fuzz.py: base64 ignores the last four bits, so 15 other texts gave the same 64 octets."""
    letters = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/"
    head, last = LINE[:-4], letters.index(chr(LINE[-4]))
    assert LINE[-3:] == b"==\n" and last % 16 == 0
    for more in range(1, 16):
        bad = head + letters[last + more].encode() + b"==\n"
        assert base64.b64decode(bad[5:-1], validate=True) == base64.b64decode(LINE[5:-1])
        refused(Proof(TEXT, bad), match="has a bad line")


def test_four_lines_are_allowed():
    assert Proof(TEXT, b"".join(KEY.line(TEXT, f"k{i}") for i in range(3)) + LINE).check("0.2.0", FILES)


def test_without_cryptography(monkeypatch, caplog):
    """It must never count as checked."""
    for missing in ("cryptography.hazmat.primitives.asymmetric.ed25519", "cryptography.exceptions"):
        with monkeypatch.context() as m:
            m.setitem(sys.modules, missing, None)
            refused(proof("0.2.0", FILES), match="cannot be checked")
    assert "signatures cannot be checked: ModuleNotFoundError" in caplog.text


def test_a_listed_key_that_is_none(monkeypatch, caplog):
    p256 = ec.generate_private_key(ec.SECP256R1()).public_key()
    x = base64.b64encode(p256.public_bytes(Encoding.DER, PublicFormat.SubjectPublicKeyInfo)).decode()
    for bad in ("", "x", "AAAA", KEY.public[:-4], x):
        monkeypatch.setattr(signature, "DEFAULT", Trust({"test": bad}, {}))
        refused(proof("0.2.0", FILES), match="cannot be checked")
    assert caplog.text.count("signatures cannot be checked") == 5


def test_unsigned():
    assert UNSIGNED.check("0.2.0", {"x": b"y"}) == "not checked (--unsigned)"
    assert UNSIGNED.as_dict() == {"unsigned": True} and Proof.from_dict({"unsigned": True}) is UNSIGNED


@pytest.mark.parametrize("bad", [
    None, {}, [], "unsigned", True, {"unsigned": False}, {"unsigned": 1}, {"unsigned": "true"}, {"unsigned": None}, {"statement": None},
    {"signature": None}, {"unsigned": True, "statement": None, "signature": None}, {"statement": 1, "signature": None},
    {"statement": None, "signature": ["x"]}, {"statement": None, "signature": None, "more": 1}])
def test_what_is_no_proof(bad):
    with pytest.raises(image.ManifestError) as e:
        Proof.from_dict(bad)
    assert e.value.kind == "signature"


def test_the_way_to_the_child_changes_nothing():
    for checked in (Proof(None, None), Proof(b"", b""), Proof(TEXT, None), Proof(TEXT, LINE)):
        assert Proof.from_dict(json.loads(json.dumps(checked.as_dict()))) == checked
    refused(Proof.from_dict(Proof(TEXT + b"\xff", LINE).as_dict()), match="not ASCII")
    refused(Proof.from_dict({"statement": "\ud800", "signature": "x"}))


def write(folder, files):
    folder.mkdir(exist_ok=True)
    for name, data in files.items():
        (folder / name).write_bytes(data)
    return folder


def test_read(tmp_path, monkeypatch):
    folder = write(tmp_path / "a", files_of("0.2.0"))
    assert signature.read(folder, "0.2.0") == proof("0.2.0", FILES) == signature.read(str(folder), "9.9.9")
    (folder / SIGNATURE).write_bytes(LINE * 100)
    assert len(signature.read(folder, "0.2.0").signature) == signature.SIGNATURE_LIMIT + 1
    (folder / STATEMENT).unlink()
    assert signature.read(folder, "0.2.0").statement is None
    trusting(monkeypatch, KEY, releases={"0.2.0": {"x": "0" * 64}})
    assert signature.read(folder, "0.2.0") == Proof(None, None)


def test_check_folder(tmp_path):
    trust = Trust({"test": KEY.public}, {"0.2.0": {}})  # pinned releases do not count
    folder = write(tmp_path / "a", signed("0.2.0", FILES))
    found, signers = signature.check_folder(folder, trust)
    assert signers == ["test"] and set(found["files"]) == set(FILES)
    assert signature.check_folder(folder, trust, "fw-v0.2.0")

    def bad(match, tag=None):
        with pytest.raises(image.ManifestError, match=match):
            signature.check_folder(folder, trust, tag)
    bad("another version", "fw-v0.2.1")
    bad("another version", "")
    (folder / "more").write_bytes(b"")
    bad("not the files of the release: more")
    (folder / "more").unlink()
    (folder / APP).write_bytes(b"x")
    bad(f"{APP} is not the file")
    (folder / APP).unlink()
    bad(f"not the files of the release: {APP}")
    (folder / SIGNATURE).unlink()
    bad("has no esphazigbeegw-release.sig")


def test_check_folder_without_a_whole_signature_or_statement(tmp_path, monkeypatch):
    """The rest of the folder is right in each case."""
    folder = write(tmp_path / "a", signed("0.2.0", FILES))

    def bad(match, signed_with, text=TEXT):
        write(folder, {STATEMENT: text, SIGNATURE: signed_with})
        with pytest.raises(image.ManifestError, match=match) as e:
            signature.check_folder(folder, Trust({"test": KEY.public}, {}))
        assert e.value.kind == "signature"
    bad("does not have 1 to 4 whole lines", b"")
    bad("has a bad line", b"\n")
    bad("does not have 1 to 4 whole lines", LINE + b"x")
    bad("esphazigbeegw-release.sig is too large", LINE + b"x" * signature.SIGNATURE_LIMIT)
    for text, match in ((TEXT.decode().encode("utf-16"), "json is not ASCII"), (b"\xef\xbb\xbf" + TEXT, "json is not ASCII"),
                        (TEXT + b" " * signature.STATEMENT_LIMIT, "json is too large")):
        # check_folder() reads one octet more than allowed, so that is what a signature could be made for
        bad(match, KEY.line(text[:signature.STATEMENT_LIMIT + 1]), text)
    (folder / STATEMENT).unlink()
    with pytest.raises(image.ManifestError, match="has no esphazigbeegw-release.json"):
        signature.check_folder(folder, Trust({"test": KEY.public}, {}))
    monkeypatch.setattr(signature, "_signatures", lambda _: {})  # whatever that function lets through
    bad("nobody signed the release", LINE)


def test_public_key():
    pem = f"-----BEGIN PUBLIC KEY-----\n{KEY.public}\n-----END PUBLIC KEY-----\n"
    assert signature.public_key(pem) == KEY.public and len(KEY.public) == 60
    raw = ed25519.Ed25519PrivateKey.generate().private_bytes_raw()
    for bad in ("", KEY.public, pem + pem, pem.replace("PUBLIC", "PRIVATE"), "x" + pem, base64.b64encode(raw).decode()):
        with pytest.raises(ValueError, match="not the file"):
            signature.public_key(bad)
