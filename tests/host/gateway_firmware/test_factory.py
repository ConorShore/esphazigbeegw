# SPDX-License-Identifier: AGPL-3.0-or-later
"""The factory package: what is taken from a release for a new board, and what is refused."""
import hashlib
import io
import json
import struct
import zipfile

import pytest
from conftest import built
from fwfakes import make_esp32_image, make_image
from gateway_firmware import __main__ as cli
from gateway_firmware import factory, feed, image, profile, signature
from gateway_firmware.profile import ESP32, S3
from newfakes import add_to_github, files_of, make_archive, make_bootloader, make_release, package, release_assets
from sigfakes import KEY, Key, signed
from test_feed import DOWNLOAD, SERVER, Answer, Setup, manifest

MANIFEST, ARCHIVE, SUMS = S3.manifest_file, S3.factory_file.format("0.2.0"), "SHA256SUMS"
APP = "esphazigbeegw-rcp-0.2.0.bin"


def check(files, **options):
    return factory.check(files[MANIFEST], files[SUMS], files[ARCHIVE], S3, **options)


def unpack(archive, **changes):
    return factory.unpack(archive, image.parse_manifest(json.dumps(manifest("0.2.0", make_image("0.2.0"), **changes))))


def packed(change=None, method=zipfile.ZIP_DEFLATED):
    """The good archive, packed again after change(members)."""
    with zipfile.ZipFile(io.BytesIO(files_of("0.2.0")[ARCHIVE])) as z:
        members = [(n, z.read(n)) for n in z.namelist()]
    members = change(dict(members)) if change else members
    out = io.BytesIO()
    with zipfile.ZipFile(out, "w", method) as z:
        for name, data in members.items() if isinstance(members, dict) else members:
            z.writestr(name, data)
    return out.getvalue()


def test_the_profiles_agree_with_the_release_pipeline():
    targets = {t.board: t for t in release_assets.TARGETS}
    assert set(targets) == set(profile.PROFILES)
    for board, p in profile.PROFILES.items():
        assert p.released == targets[board].released
        assert p.factory_file.format("1.2.3") == targets[board].file("factory", "1.2.3", ".zip")
        assert profile.new_board(board) is (p if p.released else None)
    assert [p.board for p in profile.PROFILES.values() if p.released] == ["waveshare-esp32-s3-lcd-1.28"]
    for bad in ("none", "", None, 7, "esp32-devkitc-v4", []):
        assert profile.new_board(bad) is None


def test_a_good_package():
    release = check(files_of("0.2.0"), tag="fw-v0.2.0")
    p = release.package
    assert p == package() and p.version == "0.2.0" and p.profile is S3
    assert [(at, len(data)) for at, data in p.parts] == [(0, len(make_bootloader())), (0x8000, 3072),
                                                         (0x10000, len(make_image("0.2.0")))]
    whole = p.flash()
    assert len(whole) == S3.flash_size and whole[:2] == b"\xe9\x02" and whole[0xD000:0xF000] == b"\xff" * 8192
    assert p.flash(bootloader=False)[:0x8000] == b"\xff" * 0x8000


def test_the_esp32_package_is_understood_but_not_offered(tmp_path):
    app = make_esp32_image("0.2.0")
    m = manifest("0.2.0", app, chip="esp32", chip_id=0, board="esp32-devkitc-v4", flash_size=4 << 20,
                 partition_table_sha256=ESP32.partition_table_sha256)
    m["application"].update(file="esphazigbeegw-rcp-esp32-devkitc-v4-0.2.0.bin", project_name="rcp_esp32")
    parsed = image.parse_manifest(json.dumps(m), profile=ESP32)
    assert factory.unpack(make_archive(app=app, target=1), parsed).parts[0][0] == 0x1000
    with pytest.raises(image.ManifestError) as e:
        factory.load(tmp_path, ESP32)
    assert e.value.kind == "no_release"


def swap(name, data):
    return lambda members: {**members, name: data}


def torn(data, at):
    return data[:at] + bytes((data[at] ^ 1,)) + data[at + 1:]


LOADER = make_bootloader()
BAD = {
    "one file missing": lambda m: {k: v for k, v in m.items() if k != "flash_args"},
    "one file more": swap("evil.bin", b"x"),
    "a path": lambda m: {("../" + k if k == "README.txt" else k): v for k, v in m.items()},
    "boot loader damaged": swap("bootloader.bin", torn(LOADER, 3000)),
    "boot loader cut": swap("bootloader.bin", LOADER[:-16]),
    "boot loader longer": swap("bootloader.bin", LOADER + b"\xff" * 16),
    "boot loader too large": swap("bootloader.bin", LOADER.ljust(0x8001, b"\0")),
    "boot loader empty": swap("bootloader.bin", b""),
    "boot loader of the other chip": swap("bootloader.bin", make_bootloader(ESP32)),
    "boot loader without a hash": swap("bootloader.bin", LOADER[:23] + b"\0" + LOADER[24:-32]),
    "an application as the boot loader": swap("bootloader.bin", make_image("0.2.0", size=3000)),
    "partition table of the other board": swap("partition-table.bin", bytes(3072)),
    "partition table short": swap("partition-table.bin", b"\xff" * 100),
    "OTA data not blank": swap("ota_data_initial.bin", b"\xff" * 8191 + b"\0"),
    "OTA data short": swap("ota_data_initial.bin", b"\xff" * 4096),
    "another application": swap(APP, make_image("0.2.1")),
    "application damaged": lambda m: {**m, APP: torn(m[APP], 40000)},
    "application longer": lambda m: {**m, APP: m[APP] + b"\0"},
    "another address": lambda m: {**m, "flash_args": m["flash_args"].replace(b"0x10000", b"0x20000")},
    "other flash settings": lambda m: {**m, "flash_args": m["flash_args"].replace(b"80m", b"40m")},
    "one argument more": lambda m: {**m, "flash_args": m["flash_args"] + b"0x310000 README.txt\n"},
    "a zip bomb": swap("README.txt", bytes(20 << 20)),
}


@pytest.mark.parametrize("what", BAD)
def test_bad_archives(what):
    with pytest.raises(image.ImageError):
        unpack(packed(BAD[what]))


@pytest.mark.filterwarnings("ignore:Duplicate name")
def test_archives_packed_strangely():
    assert unpack(packed()) == unpack(packed(method=zipfile.ZIP_STORED)) == package()
    for bad in (packed(method=zipfile.ZIP_LZMA), packed(lambda m: [*m.items(), ("README.txt", b"")]), b"", b"PK",
                packed()[:-30], packed() + bytes(factory.ARCHIVE_LIMIT)):
        with pytest.raises(image.ImageError) as e:
            unpack(bad)
        assert e.value.kind == "damaged"
    data = bytearray(packed())  # says that a file is encrypted
    at = data.index(b"PK\1\2")
    struct.pack_into("<H", data, at + 8, 1)
    with pytest.raises(image.ImageError):
        unpack(bytes(data))
    data = bytearray(packed())  # a size that is not true
    struct.pack_into("<I", data, data.index(b"PK\1\2") + 24, 5)
    with pytest.raises(image.ImageError):
        unpack(bytes(data))


def test_files_that_overlap():
    """Found by the fuzz test: zipfile refuses them, too, but gives a Python warning before."""
    good = packed(method=zipfile.ZIP_STORED)
    first = good.index(b"PK\1\2")
    second = good.index(b"PK\1\2", first + 1)
    for place in (good[first + 42:first + 46], struct.pack("<I", first)):
        data = bytearray(good)
        data[second + 42:second + 46] = place  # where the second file begins
        with pytest.raises(image.ImageError):
            unpack(bytes(data))


def test_flash_settings_for_another_size():
    loader = bytearray(LOADER[:-32])
    loader[3] = 0x2F
    loader += hashlib.sha256(loader).digest()
    with pytest.raises(image.ImageError) as e:
        unpack(packed(swap("bootloader.bin", bytes(loader))))
    assert e.value.kind == "wrong"
    loader[3] = 0xFF
    with pytest.raises(image.ImageError):
        factory.flash_arguments(S3, loader, APP)


@pytest.mark.parametrize("text, good", [
    ("a" * 64 + "  x\n", True), ("", False), ("a" * 64 + "  x", False), ("a" * 64 + " x\n", False), ("A" * 64 + "  x\n", False),
    ("a" * 64 + "  x\n" + "b" * 64 + "  x\n", False), ("a" * 64 + "  ../x\n", False), ("a" * 64 + "  x\r\n", False),
    ("\u00e4\n", False), (("a" * 64 + "  x\n") * 2000, False)])
def test_sums(text, good):
    if good:
        assert factory.parse_sums(text.encode()) == {"x": "a" * 64}
    else:
        with pytest.raises(image.ImageError):
            factory.parse_sums(text.encode())


@pytest.mark.parametrize("name", [MANIFEST, ARCHIVE, APP])
def test_every_file_must_be_the_one_in_the_sums(name):
    files = dict(files_of("0.2.0"))
    lines = files[SUMS].decode().splitlines(keepends=True)
    files[SUMS] = "".join(line for line in lines if not line.endswith(f"  {name}\n")).encode()
    with pytest.raises(image.ImageError, match="SHA256SUMS"):
        check(files)


def test_manifest_that_is_not_text():
    files = files_of("0.2.0")
    with pytest.raises(image.ManifestError):
        factory.check(files[MANIFEST].decode().encode("utf-16"), files[SUMS], files[ARCHIVE], S3)
    for bad in (b"", b"[]", b"{}", b'{"version": 7}'):
        with pytest.raises(image.ManifestError):
            image.manifest_version(bad)


def test_the_real_boot_loader_and_table():
    """Of a local build of the firmware."""
    loader = built("bootloader/bootloader.bin")
    image.check_bootloader(loader, S3)
    assert factory.flash_arguments(S3, loader, "x").startswith(b"--flash-mode dio --flash-size 16MB --flash-freq 80m\n")
    assert built("ota_data_initial.bin") == b"\xff" * factory.OTADATA_SIZE


# ---- from GitHub ----------------------------------------------------------------------------------------------

@pytest.fixture
def s(tmp_path):
    setup = Setup(tmp_path)
    add_to_github(setup.github, "0.2.0")
    yield setup
    setup.clock.close()


def test_download(s):
    shares = []
    release = s.feed.factory(S3, shares.append)
    assert release.package == package() and release.path.read_bytes() == files_of("0.2.0")[ARCHIVE]
    assert release.sha256 == hashlib.sha256(files_of("0.2.0")[ARCHIVE]).hexdigest()
    assert json.loads(release.manifest)["version"] == "0.2.0" and shares[-1] == 1
    assert s.feed.offer is None and s.store.get("feed") is None  # the card is not touched
    before = len(s.github.requests)
    assert s.feed.factory(S3) == release  # from the cache, compared with the sums again
    assert not [r for r in s.github.requests[before:] if ARCHIVE in r]
    release.path.write_bytes(b"damaged")
    assert s.feed.factory(S3) == release and release.path.read_bytes() == files_of("0.2.0")[ARCHIVE]


def test_only_the_newest_release_counts(s):
    add_to_github(s.github, "0.3.0", min_updater_version="9.0.0")
    for changes, kind in (({}, "newer_app"), ({"requires_cable_flash": True}, "cable"), ({"flash_size": 1}, "wrong")):
        if changes:
            s.github.releases.pop()
            add_to_github(s.github, "0.3.0", **changes)
        with pytest.raises(image.ManifestError) as e:
            s.feed.factory(S3)
        assert e.value.kind == kind
        # The manifest is enough to refuse it: nothing else was fetched
        assert not [r for r in s.github.requests if "factory" in r or SUMS in r]
    s.github.releases.pop()
    add_to_github(s.github, "0.3.0-rc.1")
    s.github.releases[-1]["draft"] = True
    assert s.feed.factory(S3).package.version == "0.2.0"
    s.github.releases[-1]["draft"] = False
    assert s.feed.factory(S3).package.version == "0.2.0"
    assert s.make(prereleases=True).factory(S3).package.version == "0.3.0-rc.1"


def test_no_release_for_the_board(s):
    with pytest.raises(image.ManifestError) as e:
        s.feed.factory(ESP32)
    assert e.value.kind == "no_release"


@pytest.mark.parametrize("name", [MANIFEST, SUMS, ARCHIVE])
def test_a_file_that_is_not_the_one_github_lists(s, name):
    """The files fit together, and only GitHub's digest says that one of them is another."""
    asset = next(a for a in s.github.releases[-1]["assets"] if a["name"] == name)
    good = asset["digest"]
    asset["digest"] = "sha256:" + "0" * 64
    with pytest.raises(image.ImageError, match="GitHub's digest") as e:
        s.feed.factory(S3)
    assert e.value.kind == "damaged" and not (s.folder / "cache").exists()
    asset["digest"] = good.upper().replace("SHA256", "sha256")
    assert s.feed.factory(S3).package == package()


@pytest.mark.parametrize("name", [MANIFEST, SUMS, ARCHIVE])
def test_damaged_missing_or_unreachable_files(s, name):
    page = SERVER + "fw-v0.2.0/" + name
    good = s.github.pages[page].getvalue()
    s.github.pages[page] = Answer(200, torn(good, len(good) // 2))
    with pytest.raises((image.ImageError, image.ManifestError)):
        s.feed.factory(S3)
    assets = s.github.releases[-1]["assets"]
    for asset in assets:  # without GitHub's digests the sums have to find it
        asset.pop("digest")
    with pytest.raises((image.ImageError, image.ManifestError)):
        s.feed.factory(S3)
    s.github.pages[page] = Answer(200, good + bytes(factory.ARCHIVE_LIMIT))
    with pytest.raises((image.ImageError, image.ManifestError)):
        s.feed.factory(S3)
    s.github.pages[page] = Answer(500)
    with pytest.raises(feed.FeedError):
        s.feed.factory(S3)
    s.github.pages[DOWNLOAD + "fw-v0.2.0/" + name] = Answer(302, headers={"Location": "https://evil.example/x"})
    with pytest.raises(feed.FeedError):
        s.feed.factory(S3)
    s.github.releases[-1]["assets"] = [a for a in assets if a["name"] != name]
    with pytest.raises(image.ManifestError):
        s.feed.factory(S3)
    assert not (s.folder / "cache").exists()


STATEMENT, SIGNATURE = signature.STATEMENT, signature.SIGNATURE


def put(s, files, version="0.2.0"):
    """These files instead of the ones on GitHub, whose digests would find the exchange before the signature does."""
    for asset in s.github.releases[-1]["assets"]:
        asset.pop("digest", None)
    for name, data in files.items():
        s.github.pages[f"{SERVER}fw-v{version}/{name}"] = Answer(200, data)


def evil_release():
    """Whole and fitting together, but not from this project."""
    evil = make_release(app=make_image("0.2.0", fill=b"evil"))
    return {name: data for name, data in evil.items() if name not in (STATEMENT, SIGNATURE)}


@pytest.mark.parametrize("name, loaded", [(MANIFEST, 0), (SUMS, 1), (ARCHIVE, 2), (None, 0), (STATEMENT, 0), (SIGNATURE, 0)])
def test_a_package_that_the_signature_does_not_cover(s, name, loaded):
    good = files_of("0.2.0")
    if name in (STATEMENT, SIGNATURE):
        for place in (DOWNLOAD, SERVER):
            s.github.pages.pop(f"{place}fw-v0.2.0/{name}")
    elif name is None:
        put(s, evil_release())
    else:  # the statement of a release that has another one of the three
        files = {n: d for n, d in good.items() if n not in (STATEMENT, SIGNATURE)}
        put(s, {n: d for n, d in signed("0.2.0", {**files, name: b"another"}).items() if n in (STATEMENT, SIGNATURE)})
    (s.folder / "cache").mkdir()
    (s.folder / "cache" / ARCHIVE).write_bytes(good[ARCHIVE] if loaded < 2 else b"old")
    with pytest.raises(image.ManifestError) as e:
        s.feed.factory(S3)
    assert e.value.kind == "signature" and not list((s.folder / "cache").iterdir())
    if not loaded:  # nothing large was asked for
        assert not [r for r in s.github.requests if ARCHIVE in r or SUMS in r]


def test_a_cached_package_is_checked_like_a_new_one(s):
    release = s.feed.factory(S3)
    assert release.proof == signature.Proof(files_of("0.2.0")[STATEMENT], files_of("0.2.0")[SIGNATURE])
    put(s, {SIGNATURE: Key().line(files_of("0.2.0")[STATEMENT])})
    with pytest.raises(image.ManifestError) as e:
        s.feed.factory(S3)
    assert e.value.kind == "signature" and not release.path.exists()


def test_the_newest_release_is_not_signed(s):
    add_to_github(s.github, "0.3.0")
    s.github.pages.pop(SERVER + "fw-v0.3.0/" + SIGNATURE)
    with pytest.raises(image.ManifestError) as e:
        s.feed.factory(S3)
    assert e.value.kind == "signature" and not [r for r in s.github.requests if "fw-v0.2.0" in r]
    text = files_of("0.3.0")[STATEMENT].replace(b'"schema": 1', b'"schema": 2')
    put(s, {STATEMENT: text, SIGNATURE: KEY.line(text)}, "0.3.0")
    with pytest.raises(image.ManifestError) as e:
        s.feed.factory(S3)
    assert e.value.kind == "newer_app"


def test_from_a_folder(tmp_path):
    for name, data in files_of("0.2.0").items():
        (tmp_path / name).write_bytes(data)
    release = factory.load(tmp_path, S3)
    assert release.package == package() and not release.proof.unsigned
    for name, data in evil_release().items():
        (tmp_path / name).write_bytes(data)
    with pytest.raises(image.ManifestError) as e:
        factory.load(tmp_path, S3)
    assert e.value.kind == "signature"
    (tmp_path / STATEMENT).unlink()
    with pytest.raises(image.ManifestError) as e:
        factory.load(tmp_path, S3)
    assert e.value.kind == "signature"
    assert factory.load(tmp_path, S3, unsigned=True).proof is signature.UNSIGNED


# ---- the pipeline's check ----------------------------------------------------------------------------------------

def folder(tmp_path, files):
    for name, data in files.items():
        (tmp_path / name).write_bytes(data)
    return ["check-factory", "--release-dir", str(tmp_path), "--board", S3.board]


def test_check_factory(tmp_path, capsys):
    command = folder(tmp_path, files_of("0.2.0"))
    assert cli.main(command) == 0
    assert capsys.readouterr().out.startswith("ok: 0.2.0, factory package for waveshare-esp32-s3-lcd-1.28, boot loader of ")
    (tmp_path / SUMS).write_bytes(b"")
    assert cli.main(command) == 1
    (tmp_path / ARCHIVE).unlink()
    assert cli.main(command) == 1
    out = capsys.readouterr().out
    assert out.count("refused: ") == out.count("\n") == 2 and f"{ARCHIVE}: No such file" in out


def test_check_factory_of_a_release_for_the_cable(tmp_path, capsys):
    """With a new flash layout: correct, and nothing that the app would install."""
    table = b"\xaa\x50" + bytes(3070)
    app = make_image("0.2.0")
    files = make_release(archive=make_archive(app=app, **{"partition-table": table}), requires_cable_flash=True,
                         partition_table_sha256=hashlib.sha256(table).hexdigest())
    assert cli.main(folder(tmp_path, files)) == 0
    assert "by cable" in capsys.readouterr().out
    with pytest.raises(image.ManifestError) as e:
        factory.load(tmp_path, S3)
    assert e.value.kind == "cable"
