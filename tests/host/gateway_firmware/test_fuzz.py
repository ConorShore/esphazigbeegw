# SPDX-License-Identifier: AGPL-3.0-or-later
"""Seeded mutation fuzzing of everything that the app reads from the network or from the board's OTA data.

Two rules: no input raises anything but the errors that a module documents, and no input makes the app write to the
board, except the genuine firmware file. For the job on a new board the second one is: the flash stays as it is unless it
was blank and the button was pressed, or the exact confirmation was sent; and then it holds nothing but the genuine
factory package. Standard library only.

Without settings every campaign runs a fixed number of cases from a fixed seed, as part of the normal tests.
    FUZZ_SECONDS  run for this long instead, divided among the campaigns   (scripts/ci/fuzz.sh python)
    FUZZ_SEED     start of all random numbers, default 1
    FUZZ_CASE     only this case of each selected campaign, to repeat a failure
    FUZZ_CRASHES  folder for a file that describes a failure
An input that once failed becomes an ordinary test at the end of this file.
"""
import copy
import dataclasses
import gc
import hashlib
import io
import itertools
import json
import logging
import os
import pathlib
import random
import re
import struct
import time
import types
import urllib.parse

import bootmodel
import pytest
from fwfakes import make_esp32_image, make_flash, make_image
from gateway_firmware import factory, feed, image, mqtt, otadata, signature, supervisor
from gateway_firmware.profile import ESP32, S3
from newfakes import CONTENTS, add_to_github, files_of, flash_with, make_archive, package
from sigfakes import KEY, Key, signed, statement
from svcfakes import START, FakeSupervisor
from test_feed import DOWNLOAD, LIST, SERVER, Answer, Setup, manifest
from test_profile import manifest as esp32_manifest
from test_newjob import App as NewApp
from test_service import App

SEED = int(os.environ.get("FUZZ_SEED", "1"))
SECONDS = float(os.environ.get("FUZZ_SECONDS", "0"))
SHARES = {"manifest": 2, "manifest_esp32": 1, "image": 3, "image_esp32": 2, "feed": 3, "otadata": 1, "supervisor": 1, "broker": 2, "commands": 1, "install": 4, "package": 3, "proof": 2,
          "new_board": 4}
GOOD = make_image("0.2.0")
ESP32_GOOD = make_esp32_image("0.2.0")
both_boards = pytest.mark.parametrize("suffix, profile", [("", S3), ("_esp32", ESP32)], ids=["esp32s3", "esp32"])
ONLY_CASE = os.environ.get("FUZZ_CASE")


def campaign(name, cases, one):
    """one(rng) -> a word for what happened. The number of each is printed."""
    seen, count, begin = {}, 0, time.monotonic()
    collected = begin
    limit = SECONDS * SHARES[name] / sum(SHARES.values())
    numbers = [int(ONLY_CASE)] if ONLY_CASE else itertools.count() if SECONDS else range(cases)
    for number in numbers:
        if not ONLY_CASE and SECONDS and time.monotonic() - begin > limit:
            break
        if time.monotonic() - collected > 5:  # Python counts objects, and one simulated board is a few with megabytes
            gc.collect()
            collected = time.monotonic()
        try:
            what = one(random.Random(f"{SEED}/{name}/{number}"))
        except Exception as e:
            text = f"{name}: FUZZ_SEED={SEED} FUZZ_CASE={number}: {type(e).__name__}: {str(e)[:500]}"
            if folder := os.environ.get("FUZZ_CRASHES"):
                (pathlib.Path(folder) / f"{name}.txt").write_text(text + "\n")
            raise AssertionError(text) from e
        seen[what] = seen.get(what, 0) + 1
        count += 1
    print(f"\nfuzz {name}: {count} cases in {time.monotonic() - begin:.0f} s, seed {SEED}: "
          + ", ".join(f"{n} {what}" for what, n in sorted(seen.items(), key=lambda s: -s[1])))
    return seen


@pytest.fixture(autouse=True)
def errors():
    """The texts that the app logs as errors, and nothing for pytest, which holds every record until the test ends. A record
    with a traceback holds all that its frames do, here a whole simulated board, and long runs ran out of memory."""
    texts, log = [], logging.getLogger("gateway_firmware")

    def take(record):
        text = record.getMessage()
        if record.levelno >= logging.ERROR:
            texts.append(text)
        return False  # a filter: no handler gets it, not even one that pytest adds by itself
    log.addFilter(take)
    yield texts
    log.removeFilter(take)


# ---- mutations ----------------------------------------------------------------------------------------------

class Raw(str):
    """Text that goes into the JSON as it is."""


def nasty(rng, old):
    """Something to put in the place of a value."""
    digits = "9" * rng.choice([1, 3, 16, 17, 20, 309, 400, 4299, 4301, 9000])
    choices = [
        None, True, False, 0, 1, -1, 9, 9.0, 1.5, 2 ** 31, 2 ** 32, 2 ** 63, 2 ** 64, "", " ", "\0", "\n", "\u2028",
        "\ud800", "\U0001f600", "\u00b2", "\u0663", "..", "/", "../../x", "x" * rng.choice([15, 16, 17, 160, 161, 5000]),
        [], {}, [old], {"": old}, [[]] * 3, Raw(digits), Raw("-" + digits), Raw("1e999"), Raw("NaN"), Raw("-Infinity"),
        Raw("[" * rng.choice([10, 2000, 100000])), Raw(""), Raw("{}{}"), digits, "0.2." + digits, "0.2.0-" + digits,
        "0.2.0-rc.1", "0.3.0", "0.2.0+x", "fw-v0.2.0", "fw-v0.3.0", "fw-v" + digits + ".0.0", "0" * 64, "f" * 64,
        "https://github.com/", "https://example.com/", "sha256:", "sha256:" + "0" * 64]
    value = rng.choice(choices)
    if isinstance(old, str) and old and rng.random() < 0.4:
        at = rng.randrange(len(old) + 1)
        value = old[:at] + rng.choice(["", "\0", "\n", "/", "\ud800", "0", "A", ".", "-", "\u0660"]) + old[at + rng.randrange(2):]
    elif type(old) is int and rng.random() < 0.4:
        value = old + rng.choice([-1, 1, 4, 16, 2 ** 16, -2 ** 16, 2 ** 32])
    return value


def places(value, into):
    """All (container, key) in a JSON value."""
    items = value.items() if isinstance(value, dict) else enumerate(value) if isinstance(value, list) else ()
    for key, inner in list(items):
        into.append((value, key))
        places(inner, into)
    return into


def dumps(value):
    """JSON text with every Raw in it left as it is."""
    raw = []

    def mark(v):
        if isinstance(v, Raw):
            raw.append(v)
            return f"\1{len(raw) - 1}\1"
        if isinstance(v, dict):
            return {k: mark(x) for k, x in v.items()}
        return [mark(x) for x in v] if isinstance(v, list) else v
    text = json.dumps(mark(value))
    return re.sub(r'"\\u0001(\d+)\\u0001"', lambda m: raw[int(m[1])], text)


def mutate_json(rng, value, rounds=3):
    """Octets of a JSON text that is a little, or very, wrong."""
    value = copy.deepcopy(value)
    for _ in range(rng.randrange(rounds + 1)):
        where = places(value, [])
        if not where:
            break
        container, key = rng.choice(where)
        action = rng.random()
        if action < 0.15:
            del container[key]
        elif action < 0.3 and isinstance(container, list):
            container.insert(rng.randrange(len(container) + 1), copy.deepcopy(container[key]))
        else:
            container[key] = nasty(rng, container[key])
    data = dumps(value).encode("utf-8", "surrogatepass")
    if rng.random() < 0.15:
        data = mutate_octets(rng, data)
    if rng.random() < 0.05:
        data = rng.choice([b"\xef\xbb\xbf" + data, data.decode("utf-8", "replace").encode("utf-16"), data[:len(data) // 2]])
    return data


def mutate_octets(rng, data):
    data = bytearray(data)
    for _ in range(rng.randrange(1, 6)):
        at = rng.randrange(len(data) + 1)
        action = rng.randrange(6)
        if action == 0 and at < len(data):
            data[at] ^= 1 << rng.randrange(8)
        elif action == 1:
            data[at:at] = rng.randbytes(rng.randrange(1, 9))
        elif action == 2:
            del data[at:at + rng.randrange(1, 40)]
        elif action == 3:
            data[at:at + 4] = struct.pack("<I", rng.choice([0, 1, 0xFF, 0x7FFFFFFF, 0x80000000, 0xFFFFFFFF, 0xFFFFFFFC]))
        elif action == 4 and rng.random() < 0.2:
            del data[at:]
        elif action == 5:
            data[at:at] = data[at:at + rng.randrange(1, 64)]
    return bytes(data)


# ---- manifest -----------------------------------------------------------------------------------------------

MANIFEST = manifest("0.2.0", GOOD, notes_url="https://github.com/ConorShore/esphazigbeegw/releases")
MANIFEST["application"]["elf_sha256"] = "11" * 32
MANIFESTS = {S3: MANIFEST, ESP32: esp32_manifest("0.2.0", ESP32_GOOD)}
MANIFESTS[ESP32]["application"]["elf_sha256"] = "11" * 32


def check_manifest(found, tag, profile):
    """What the rest of the app relies on."""
    assert tag in (None, "fw-v" + found.version) and str(image.Version.parse(found.version)) == found.version
    assert len(found.version) <= 16 and found.file == profile.image_file.format(found.version)
    assert re.fullmatch(r"[0-9A-Za-z.-]+", found.file, re.A) and ".." not in found.file
    assert type(found.size) is int and image.SIZE_MIN <= found.size <= profile.slot_size and found.profile is profile
    assert re.fullmatch("[0-9a-f]{64}", found.sha256, re.A) and re.fullmatch("([0-9a-f]{64})?", found.elf_sha256, re.A)
    assert len(found.summary) <= 160 and found.summary.isprintable() and found.notes_url.isprintable()
    assert found.notes_url == "" or found.notes_url.startswith("https://github.com/")
    json.dumps([found.summary, found.notes_url], ensure_ascii=False).encode()  # as MQTT will send it


@both_boards
def test_manifest(suffix, profile):
    def one(rng):
        text = mutate_json(rng, MANIFESTS[profile])
        tag = rng.choice([None, "fw-v0.2.0", "fw-v0.3.0"])
        try:
            found = image.parse_manifest(text, tag, profile=profile)
        except image.ManifestError as e:
            assert e.kind in ("invalid", "wrong", "newer_app", "cable")
            return e.kind
        check_manifest(found, tag, profile)
        return "accepted"
    seen = campaign("manifest" + suffix, 4000, one)
    assert ONLY_CASE or seen["accepted"] and seen["invalid"] and seen["wrong"]


# ---- image --------------------------------------------------------------------------------------------------

def repair(data):
    """Right checksum and SHA-256 for what the header now says, so that the checks behind them are reached."""
    data = bytearray(data)
    at = 24
    check = 0xEF
    for _ in range(data[1]):
        if at + 8 > len(data):
            return bytes(data)
        length = struct.unpack_from("<I", data, at + 4)[0]
        at += 8
        for octet in data[at:at + length]:
            check ^= octet
        at += length
    if at + 48 > len(data) + 32:
        return bytes(data)
    end = (at + 16) & ~15
    data[at:] = bytes(end - at - 1) + bytes((check,))
    return bytes(data) + hashlib.sha256(data).digest() if data[23] else bytes(data)


def small_image(rng, profile):
    """Small ones are fast: load() has no lower limit but the descriptor."""
    text = rng.choice(["0.2.0", "", "1.2.3-very.long.name.for.a.version", "0.2.0-rc.1"])
    make, name, revisions = (make_image, "rcp", [99, 199, 0, 0xFFFF]) if profile is S3 else \
        (make_esp32_image, "rcp_esp32", [99, 399, 0, 0xFFFF])
    first = make(text, size=rng.choice([400, 1000, 3000]), marker=rng.random() < 0.9, hashed=rng.random() < 0.8,
                       project=rng.choice([name, name, "other"]), max_rev=rng.choice(revisions))
    return first


ADDRESSES = {S3: [0, 0x3C000020, 0x42000020, 0x3FC88000, 0x40370000, 0x50001FFF, 0xFFFFFFFF],
             ESP32: [0, 0x3F400020, 0x400D0020, 0x3FFAE000, 0x40080000, 0x50001FFF, 0xFFFFFFFF]}


def mutate_image(rng, data, profile=S3):
    data = bytearray(data)
    for _ in range(rng.randrange(1, 4)):
        action = rng.randrange(5)
        if action == 0:  # header, segment header, descriptor
            data[rng.randrange(min(len(data), 32 + 256))] = rng.choice([0, 1, 2, 16, 17, 0x7F, 0x80, 0xFF, rng.randrange(256)])
        elif action == 1:
            struct.pack_into("<I", data, 28, rng.choice([0, 1, 4, len(data), max(0, len(data) - 80), 0xFFFFFFFC, 0x7FFFFFFC]))
        elif action == 2:
            struct.pack_into("<I", data, 24, rng.choice(ADDRESSES[profile]))
        elif action == 3 and len(data) > 300:
            data = bytearray(mutate_octets(rng, bytes(data)).ljust(40, b"\0"))
        else:
            data[1] = rng.choice([0, 1, 2, 3, 16, 17, 255])
    return repair(data) if rng.random() < 0.6 else bytes(data)


@both_boards
def test_image(suffix, profile):
    good, chip = (GOOD, bootmodel.S3) if profile is S3 else (ESP32_GOOD, bootmodel.ESP32)
    expected = image.parse_manifest(json.dumps(MANIFESTS[profile]), profile=profile)
    digest = "sha256:" + hashlib.sha256(good).hexdigest()

    def one(rng):
        whole = rng.random() < 0.05  # 66,000 octets
        data = mutate_image(rng, good if whole else small_image(rng, profile), profile)
        for read_size in (len(data), profile.slot_size):  # as the board is read: always whole answers
            padded = data.ljust(64, b"\xff")
            try:
                size = image.image_size(lambda at, n: padded[at:at + n].ljust(n, b"\xff"), read_size, profile=profile)
                assert 24 < size <= read_size
            except image.ImageError as e:
                assert e.kind in ("damaged", "wrong")
        try:
            image.load(data, rng.choice([0, 2, 0xFFFF]), rng.choice([0, 103]), profile=profile)
        except image.ImageError:
            pass
        try:
            found = image.load(data, profile=profile)
        except image.ImageError as e:
            assert e.kind in ("damaged", "wrong")
            found = None
        else:
            assert found.size <= len(data) and found.sha256 == hashlib.sha256(data[:found.size]).hexdigest()
            assert found.ncp_version.isprintable() and found.ncp_version.isascii()
            flash = bytearray(b"\xff" * chip.slots[0]) + data.ljust(chip.slot_size, b"\xff")
            assert bootmodel.image_ok(flash, 0, chip)  # written from the boot loader's source, not from image.py
        for arguments in ((), (expected,), (None, digest), (expected, digest)):
            try:
                image.check_firmware(data, *arguments, profile=profile)
            except image.ImageError as e:
                assert e.kind in ("damaged", "wrong")
            else:
                assert found and found.is_gateway and found.hash_appended and found.size == len(data) >= image.SIZE_MIN
                assert not arguments or data == good
        return "bootable" if found else "refused"
    seen = campaign("image" + suffix, 1500, one)
    assert ONLY_CASE or seen["bootable"] and seen["refused"]


# ---- releases -----------------------------------------------------------------------------------------------

HEADERS = [("Retry-After", lambda r: str(nasty(r, 60))), ("x-ratelimit-reset", lambda r: str(nasty(r, int(START) + 60))),
           ("Retry-After", lambda r: r.choice(["60", "-60", "1_0", "+5", " 7 ", "9" * 308, "9" * 309, "9" * 400])),
           ("Location", lambda r: r.choice([
               SERVER + "x", "https://evil.example/x", "http://release-assets.githubusercontent.com/x", "//[", "https://[::1",
               "https://a.githubusercontent.com:99999/", "https://u@a.githubusercontent.com/", "https://githubusercontent.com/",
               "https://a.githubusercontent.com.evil.example/", "file:///etc/passwd", "", "\\\\x", "https://a\u2100.example/",
               DOWNLOAD + "fw-v0.2.0/" + feed.MANIFEST]))]


def allowed(url):
    parts = urllib.parse.urlsplit(url)
    return parts.scheme == "https" and parts.port in (None, 443) and "@" not in parts.netloc and (
        parts.hostname in ("api.github.com", "github.com") or parts.hostname.endswith(".githubusercontent.com"))


def sign_again(github):
    """As if the project itself had signed what is there now, so that the checks behind the signature are reached."""
    for tag in {url[len(SERVER):].partition("/")[0] for url in github.pages if url.startswith(SERVER)}:
        place = f"{SERVER}{tag}/"
        files = {url[len(place):]: page.getvalue() for url, page in github.pages.items() if url.startswith(place)}
        for name in (signature.STATEMENT, signature.SIGNATURE):
            files.pop(name, None)
        done = signed(tag.removeprefix("fw-v"), files)
        for name in (signature.STATEMENT, signature.SIGNATURE):
            github.pages[place + name] = Answer(200, done[name])


def mutate_github(rng, github):
    """Damage some answers of a GitHub with the release 0.2.0 on it. Nothing repairs the hash of a file in the manifest or
    in SHA256SUMS: the file that passes all checks can only be the genuine one. In some cases the damaged files are signed."""
    for url in [LIST, *github.pages]:
        if rng.random() < 0.5:
            continue
        page = github.pages.get(url)
        if url == LIST:
            page = Answer(200, mutate_json(rng, github.releases))
        elif url.endswith((feed.MANIFEST, signature.STATEMENT)) and page.status == 200:
            page = Answer(200, mutate_json(rng, json.loads(page.getvalue())))
        elif page.status == 200:
            data = page.getvalue()
            page = Answer(200, rng.choice([mutate_octets, mutate_image])(rng, data))
        if rng.random() < 0.3:
            page = Answer(rng.choice([200, 204, 301, 302, 303, 307, 308, 304, 403, 404, 429, 500, 0, -1]), page.getvalue())
            for name, value in rng.sample(HEADERS, 2):
                text = value(rng)
                del page.headers[name]
                # http.client reads headers as ISO 8859-1, line by line
                page.headers[name] = re.sub(r"[\r\n]", "", text).encode("latin-1", "ignore").decode("latin-1")
        github.pages[url] = page
    if rng.random() < 0.4:
        sign_again(github)


def test_feed(tmp_path):
    folders = iter(range(10 ** 9))

    def one(rng):
        # An empty folder for each case: the state of the one before must not matter.
        folder = tmp_path / str(next(folders) % 50)
        folder.mkdir(exist_ok=True)
        for old in folder.glob("*.json"):
            old.unlink()
        s = Setup(folder)
        s.make(prereleases=rng.random() < 0.5)
        s.github.add("0.2.0", GOOD)
        genuine = feed.Offer("0.2.0", "ok", "", "https://github.com/", rng.choice([
            "", "sha256:" + hashlib.sha256(GOOD).hexdigest()]))
        if rng.random() < 0.3:
            s.github.add("0.1.0", make_image("0.1.0"))
        mutate_github(rng, s.github)
        result = "check failed"
        offer = None
        try:
            offer = s.feed.check()
            result = "offer" if offer else "no offer"
        except feed.FeedError as e:
            str(e)
        # what the service asks afterwards, also after a restart
        for f in (s.feed, s.make()):
            assert f.due() in (True, False)
            assert f.wait_until is None or START < f.wait_until <= START + feed.LONGEST_WAIT
            assert f.offer is None or isinstance(feed.newer(f.offer, "0.1.0"), bool)
            f.started()
            assert f.unreachable_since is None
        if offer:
            json.dumps(dataclasses.asdict(offer), ensure_ascii=False).encode("utf-8", "strict" if not offer.digest else "replace")
        for wanted in filter(None, (offer, genuine)):
            try:
                path, found, _ = s.feed.fetch(wanted)
            except (feed.FeedError, image.ManifestError, image.ImageError):
                continue
            assert path.parent == folder / "cache" and path.read_bytes() in (GOOD, make_image("0.1.0"))
            assert found.version == wanted.version
            result = "fetched"
        assert all(map(allowed, s.github.requests)), s.github.requests
        return result
    seen = campaign("feed", 600, one)
    assert ONLY_CASE or seen["fetched"] and seen["check failed"] and seen["no offer"]


def test_proof():
    """Both files of the signature, also with a damaged statement that the project's key has signed. Only the genuine files
    of the release pass, whatever the two say about others."""
    name = S3.image_file.format("0.2.0")
    files = {S3.manifest_file: json.dumps(MANIFESTS[S3]).encode(), name: GOOD}
    good, stranger = statement("0.2.0", files), Key()

    def one(rng):
        text = good if rng.random() < 0.3 else mutate_json(rng, json.loads(good)) if rng.random() < 0.7 else \
            mutate_octets(rng, good)
        lines = b"".join(rng.choice([KEY, KEY, KEY, stranger]).line(rng.choice([text, text, text, good]), rng.choice(
            ["test", "test", "test", "x", "fw-1"])) for _ in range(rng.choice([0, 1, 1, 1, 1, 2, 5])))
        if rng.random() < 0.2:
            lines = mutate_octets(rng, lines or b"test")
        proof = signature.Proof(*(rng.choice([None, *[octets] * 20]) for octets in (text, lines)))
        given = {n: mutate_octets(rng, d) if rng.random() < 0.05 else d for n, d in files.items()}
        for checked in (proof, signature.Proof.from_dict(json.loads(json.dumps(proof.as_dict())))):
            try:
                checked.check("0.2.0", given)
                result = "accepted"
            except image.ManifestError as e:
                assert e.kind in ("signature", "newer_app")
                result = e.kind
            if checked is proof:
                first = result
            assert result == first  # the child process comes to the same end
        if result == "accepted":
            assert given == files and KEY.line(text) in lines
        try:
            signature.Proof.from_dict(rng.choice([json.loads(json.dumps(proof.as_dict())), nasty(rng, "x"), {
                "statement": nasty(rng, "x"), "signature": nasty(rng, "x")}, {"unsigned": nasty(rng, "x")}]))
        except image.ManifestError as e:
            assert e.kind == "signature"
        return result
    seen = campaign("proof", 3000, one)
    assert ONLY_CASE or len(seen) == 3


# ---- otadata ------------------------------------------------------------------------------------------------

def sector(rng):
    seq = rng.choice([0, 1, 2, 3, 4, 77, 0x7FFFFFFF, 0x80000000, 0xFFFFFFFC, 0xFFFFFFFD, 0xFFFFFFFE, 0xFFFFFFFF, rng.getrandbits(32)])
    state = rng.choice([0, 1, 2, 3, 4, 5, 0xFFFFFFFF, 0xFFFFFFFF, rng.getrandbits(32)])
    raw = bytearray(struct.pack("<I20sII", seq, b"\xff" * 20, state, otadata.crc(seq)).ljust(4096, b"\xff"))
    kind = rng.random()
    if kind < 0.2:
        raw[rng.randrange(32)] ^= 1 << rng.randrange(8)
    elif kind < 0.3:
        raw[:32] = rng.randbytes(32)
    elif kind < 0.4:
        raw[rng.randrange(32):] = b"\xff" * 4096
    return bytes(raw[:4096])


def test_otadata():
    def one(rng):
        sectors = (sector(rng), sector(rng))
        flash = bytearray(b"\xff" * otadata.SECTOR * 2)
        flash[:] = b"".join(sectors)
        first, _ = bootmodel.first_choice(bytes(bootmodel.OTADATA) + bytes(flash))
        index = otadata.active(sectors)
        assert otadata.selected_slot(sectors) == max(first, 0)  # no valid entry: slot 0, by either way
        slot = rng.choice([0, 1])
        try:
            where, seq, data = otadata.plan(sectors, slot)
        except otadata.OtadataError:
            assert index is not None and otadata.parse(sectors[index]).seq >= 0xFFFFFFFD
            return "no number left"
        assert where != index and len(data) == 4096 and 0 < seq < 0xFFFFFFFF
        after = [data if i == where else s for i, s in enumerate(sectors)]
        assert otadata.selects(after, slot)
        assert bootmodel.first_choice(bytes(bootmodel.OTADATA) + b"".join(after))[0] == slot
        return "planned"
    seen = campaign("otadata", 5000, one)
    assert ONLY_CASE or seen["planned"] and seen["no number left"]


# ---- the local Home Assistant ----------------------------------------------------------------------------------

def test_supervisor():
    genuine = {"result": "ok", "data": {"state": "started", "options": {"device": "/dev/x"}, "host": "broker",
                                        "port": 1883, "username": "u", "password": "p", "watchdog": True}}

    class Answers(io.BytesIO):
        status = 200

    def one(rng):
        s = supervisor.Supervisor("core_x", "token", "http://127.0.0.1:1")
        answer = Answers(mutate_json(rng, genuine, 4))
        answer.status = rng.choice([200, 200, 200, 201, 400, 500])
        # Not with monkeypatch: it would keep the objects of every case until the end of the test.
        s._opener = types.SimpleNamespace(open=lambda *_, **__: answer)
        try:
            data = rng.choice([s.info, s.self_info, s.mqtt])()
        except supervisor.SupervisorError as e:
            assert len(str(e)) < 300 and "token" not in str(e)
            return "error"
        assert isinstance(data, dict)
        return "answer"
    campaign("supervisor", 1000, one)


class DamagedSupervisor(FakeSupervisor):
    """The fake one, but what it says goes through the real client, half of the time damaged."""

    def __init__(self, clock, rng, **options):
        super().__init__(clock, **options)
        self.rng, self.damaged = rng, 0
        self.client = supervisor.Supervisor("core_x", "token", "http://127.0.0.1:1")
        self.client._opener = self  # not with monkeypatch, see test_supervisor
        self.broker["ssl"] = False

    def open(self, _request, timeout):
        body = {"result": "ok", "data": self.data}
        damage = self.rng.random() < 0.5
        self.damaged += damage
        answer = io.BytesIO(mutate_json(self.rng, body, 4) if damage else json.dumps(body).encode())
        answer.status = 200
        return answer

    def info(self):
        self.data = super().info()
        return self.client.info()

    def self_info(self):
        self.data = super().self_info()
        return self.client.self_info()

    def mqtt(self):
        self.data = super().mqtt()
        return self.client.mqtt()


def test_broker(tmp_path, errors):
    """The app with a damaged Supervisor and the real MQTT client, which connects to nothing: starting, looking for the
    broker and reading the version raise nothing, not in the background either, and write nothing to the board."""
    def one(rng):
        errors.clear()
        for old in tmp_path.glob("*.json"):
            old.unlink()
        a, clients = App(tmp_path, releases=()), []
        try:
            a.supervisor = a.board.supervisor = DamagedSupervisor(
                a.clock, rng, state=rng.choice(["started", "stopped"]))
            a.new_process()

            def make_client(login):
                clients.append(mqtt.make_client(login))
                clients[-1].loop_start = lambda: None  # no thread, no network
                return clients[-1]
            a.service._make_client = make_client
            before = bytes(a.board.flash_data)
            a.service.start()
            a.steps(12)
            a.service._event("command", "esphazigbeegw/button/read/command", "PRESS")
            a.service.step()
            a.until_idle()
            for call in (a.service._mqtt_call, a.service._watchdog_call, a.service._check_call):
                assert call.error is None, repr(call.error)
            unexpected = [text for text in errors if "job failed" in text]
            assert not unexpected, unexpected
            assert bytes(a.board.flash_data) == before and a.service.view().status
            for client in clients:
                assert 0 < client._port < 65536
                (client._host + (client._username or b"").decode()).encode()
        finally:
            a.clock.close()
        return f"{'a' if clients else 'no'} broker used"
    seen = campaign("broker", 150, one)
    assert ONLY_CASE or seen["a broker used"] and seen["no broker used"]


@pytest.fixture
def make_app(tmp_path):
    made = []

    def make(rng=None):
        for old in made:
            old.clock.close()
        made.clear()
        for old in tmp_path.glob("*.json"):
            old.unlink()
        a = App(tmp_path, releases=())
        a.github.add("0.2.0", GOOD)
        if rng:
            mutate_github(rng, a.github)
        made.append(a)
        return a.begin()
    yield make
    for a in made:
        a.clock.close()


def test_commands(make_app):
    """MQTT messages: nothing starts a job but the exact words."""
    app = make_app()
    started = []
    app.service._launch = lambda function, *args, quiet=False: started.append(args)
    topics = [mqtt.UPDATE_COMMAND, mqtt.CORE_STATUS, *mqtt.BUTTON_TOPICS, "", "esphazigbeegw/button/x/command",
              mqtt.NEW_COMMAND]  # nobody has chosen a new board: nothing on that one starts anything

    def one(rng):
        topic = rng.choice(topics)
        payload = rng.choice([b"PRESS", b"install:0.2.0", b"online", b"install:0.3.0", b"install:", b"", rng.randbytes(8),
                              b"install:" + S3.board.encode(), b"erase:", b"erase:None"])
        if rng.random() < 0.5:
            payload = mutate_octets(rng, payload)
        retain = rng.random() < 0.1
        started.clear()
        app.client.on_message(None, None, types.SimpleNamespace(topic=topic, payload=payload, retain=retain))
        app.service.step()
        exact = payload == b"install:0.2.0" if topic == mqtt.UPDATE_COMMAND else \
            payload == b"PRESS" and topic in mqtt.BUTTON_TOPICS and mqtt.BUTTON_TOPICS[topic] != "check"
        assert bool(started) == (exact and not retain), (topic, payload)
        return "started" if started else "ignored"
    campaign("commands", 1500, one)
    assert not app.board.requests


def test_install(make_app):
    """The whole app with a damaged GitHub: every button that could write is pressed. What is in the flash afterwards is
    what was there, or the genuine file."""
    before = bytes(make_flash(make_image("0.1.0"), make_image("0.0.9"), (1, None)))
    old, other = before[0x10000:0x310000], before[0x310000:0x610000]
    genuine = GOOD.ljust((len(GOOD) + 4095) // 4096 * 4096, b"\xff")

    def one(rng):
        app = make_app(rng)
        for version in {"0.2.0", app.feed.offer.version if app.feed.offer else "0.2.0"}:
            app.client.receive(mqtt.UPDATE_COMMAND, "install:" + version)
            app.service.step()
            app.until_idle()
        app.press("rehearse")
        app.until_idle()
        flash = bytes(app.board.flash_data)
        assert flash[:0xD000] == before[:0xD000] and flash[0x610000:] == before[0x610000:]
        assert app.status and json.loads(json.dumps(app.state)) and app.board.works
        if flash == before:
            return "nothing written"
        # After an installation in slot 1 the rehearsal writes the same file into slot 0.
        assert flash[0x10000:0x310000] == old or flash[0x10000:].startswith(genuine)
        assert flash[0x310000:0x610000] == other or flash[0x310000:].startswith(genuine)
        return "genuine file written"
    seen = campaign("install", 25, one)
    assert ONLY_CASE or seen["nothing written"] and seen["genuine file written"]


# ---- a new board -----------------------------------------------------------------------------------------------

def mutate_archive(rng, data):
    """Damage of the archive as a whole, or of one of its files with a right CRC and right hashes around it."""
    if rng.random() < 0.4:
        return mutate_octets(rng, data)
    role = rng.choice(["bootloader", "partition-table", "otadata", "app"])
    good = {"bootloader": package().bootloader, "partition-table": package().table, "otadata": b"\xff" * 8192,
            "app": GOOD}[role]
    bad = rng.choice([mutate_octets, mutate_image] if role != "otadata" else [mutate_octets])(rng, good)
    return make_archive(app=bad if role == "app" else GOOD, **({role: bad} if role != "app" else {}))


def test_package():
    """Only the parts that belong on the board come out of an archive, whatever is in it. A boot loader that is another one
    but whole cannot be told from the genuine one here: SHA256SUMS is there for that."""
    files, name = files_of("0.2.0"), S3.factory_file.format("0.2.0")
    text, sums, archive = files[S3.manifest_file], files[factory.SUMS], files[name]
    parsed = image.parse_manifest(text)

    def one(rng):
        data = mutate_archive(rng, archive)
        what = "refused"
        try:
            found = factory.unpack(data, parsed)
        except image.ImageError as e:
            assert e.kind in ("damaged", "wrong")
        else:
            assert (found.application, found.table) == (GOOD, package().table)
            image.check_bootloader(found.bootloader, S3)
            assert len(found.bootloader) <= 0x8000 and len(found.flash()) == S3.flash_size
            what = "unpacked"
        damaged = [mutate_json(rng, json.loads(text)) if rng.random() < 0.5 else text,
                   mutate_octets(rng, sums) if rng.random() < 0.5 else sums, data if rng.random() < 0.5 else archive]
        try:
            release = factory.check(*damaged, S3, rng.choice([None, "fw-v0.2.0"]))
        except (image.ManifestError, image.ImageError):
            return what
        assert release.package == package() and damaged[2] == archive
        return "genuine"
    seen = campaign("package", 1000, one)
    assert ONLY_CASE or seen["refused"] and seen["genuine"]


def test_new_board(tmp_path):
    """The whole app with a new board chosen, random contents of its flash, a damaged GitHub and random commands."""
    genuine = package().flash()
    folders = iter(range(10 ** 9))

    def only_genuine(flash):
        """The parts of the package, and what the boot loader writes into the OTA data at its first start."""
        return flash[:0xD000] == genuine[:0xD000] and flash[0xF000:] == genuine[0xF000:]

    def one(rng):
        folder = tmp_path / str(next(folders) % 50)
        folder.mkdir(exist_ok=True)
        for old in folder.glob("*.json"):
            old.unlink()
        kind = rng.choice([*CONTENTS, "random"])
        a = NewApp(folder, "blank" if kind == "random" else kind)
        try:
            if kind == "random":
                for _ in range(rng.randrange(1, 5)):
                    at = rng.choice([0, 0x8000, 0x10000, rng.randrange(S3.flash_size - 64)])
                    a.board.flash_data[at:at + 32] = rng.choice([rng.randbytes(32), b"\xe9" * 32, b"\xaa\x50\0\0" * 8])
            if kind == "gateway":
                a.board.faults["0.1.0"] = rng.choice(["mute", "", "wrong"])
            before = bytes(a.board.flash_data)
            blank = before == bytes(flash_with("blank"))
            if rng.random() < 0.5:
                mutate_github(rng, a.setup.github)
            if rng.random() < 0.2:
                add_to_github(a.setup.github, "0.2.0")  # the release is there twice, once whole
            pressed = confirmed = False
            for _ in range(rng.randrange(1, 5)):
                waiting = a.guard.pending
                press = b"install:" + S3.board.encode()
                right = b"erase:" + waiting.token.encode() if waiting else press
                payload = rng.choice([right, right, right, press, b"PRESS", b"erase:", b"install:0.2.0"])
                topic = rng.choice([mqtt.NEW_COMMAND] * 5 + [mqtt.UPDATE_COMMAND, *mqtt.BUTTON_TOPICS])
                if rng.random() < 0.2:
                    payload = mutate_octets(rng, payload)
                a.client.on_message(None, None, types.SimpleNamespace(topic=topic, payload=payload, retain=False))
                pressed |= topic == mqtt.NEW_COMMAND and payload == press
                confirmed |= topic == mqtt.NEW_COMMAND and bool(waiting) and payload == right
                a.service.step()
                a.until_idle()
                flash = a.board.flash_data
                if flash == before:
                    continue
                assert blank and pressed or confirmed, (kind, payload)
                assert only_genuine(flash), kind
            assert len(a.status) <= 255 and not a.guard.journal
            return "unchanged" if a.board.flash_data == before else "installed after a confirmation" if confirmed \
                else "installed on a blank board"
        finally:
            a.clock.close()
    seen = campaign("new_board", 60, one)
    assert ONLY_CASE or len(seen) == 3
