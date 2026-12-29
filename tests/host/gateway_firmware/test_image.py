# SPDX-License-Identifier: AGPL-3.0-or-later
import hashlib
import json
import random

import bootmodel
import fwfakes
import pytest
from fwfakes import make_flash, make_image
from gateway_firmware import image, last4, redact
from gateway_firmware.profile import S3

RCP = make_image("0.2.0")


def manifest(data=RCP, **changes):
    version = changes.get("version", "0.2.0")
    m = {"schema": 1, "project": "esphazigbeegw", "version": version, "prerelease": False,
         "released": "2027-01-10T12:00:00Z", "chip": "esp32s3", "chip_id": 9,
         "board": "waveshare-esp32-s3-lcd-1.28", "flash_size": 16777216, "min_updater_version": "0.1.0",
         "requires_cable_flash": False, "partition_table_sha256": S3.partition_table_sha256,
         "application": {"file": f"esphazigbeegw-rcp-{version}.bin", "size": len(data),
                         "sha256": hashlib.sha256(data).hexdigest(), "project_name": "rcp",
                         "elf_sha256": "11" * 32},
         "summary": "Plain words.",
         "notes_url": "https://github.com/ConorShore/esphazigbeegw/releases/tag/fw-v0.2.0",
         "source": {"commit": "0" * 40}}
    app = changes.pop("application", {})
    m.update(changes)
    if isinstance(app, dict):
        m["application"].update(app)
    else:
        m["application"] = app
    return json.dumps(m)


# ---- images ----

def test_good_image():
    found = image.check_firmware(RCP, image.parse_manifest(manifest(), "fw-v0.2.0"),
                                 "sha256:" + hashlib.sha256(RCP).hexdigest())
    assert (found.version, found.project_name, found.size) == ("0.2.0", "rcp", len(RCP))
    assert found.sha256 == hashlib.sha256(RCP).hexdigest() and found.md5 == hashlib.md5(RCP).hexdigest()
    assert found.ncp_version == "ESPHAZIGBEEGW/0.2.0; ESP32S3; Jan  2 2027"
    assert found.is_gateway


def test_ncp_version_is_cut_like_main_c():
    found = image.load(make_image("1.2.3-very.long.name.4", date="Jan  2 2027"))
    assert found.ncp_version == "ESPHAZIGBEEGW/1.2.3-very.long.; ESP32S3; Jan  2 2027"
    source = (fwfakes.ROOT / "firmware/rcp/main/main.c").read_text()
    assert '"ESPHAZIGBEEGW/%.16s; ESP32S3; %.16s", app->version, app->date' in source


def refused(data, kind, *args):
    with pytest.raises(image.ImageError) as e:
        image.check_firmware(data, *args)
    assert e.value.kind == kind, e.value


def test_real_build(rcp_bin):
    found = image.check_firmware(rcp_bin)
    assert found.project_name == "rcp" and found.size == len(rcp_bin)
    assert image.load(rcp_bin, chip_revision=2, block_revision=103) == found
    rng = random.Random(1)
    for cut in (1, 16, 32, 33, 4096, 100000):
        refused(rcp_bin[:-cut], "damaged")
    for at in [0x100, len(rcp_bin) - 1, len(rcp_bin) - 33, *(rng.randrange(300, len(rcp_bin)) for _ in range(40))]:
        broken = bytearray(rcp_bin)
        broken[at] ^= 1 << rng.randrange(8)
        refused(broken, "damaged")


def test_other_builds_of_this_repository():
    paths = [p for name in ("bringup", "bringup_coex")
             for p in (fwfakes.ROOT / "firmware" / name / "build").glob("bringup*.bin")]
    if not paths:
        pytest.skip("no bring-up build")
    for path in paths:
        refused(path.read_bytes(), "wrong")


def test_every_flipped_header_bit_and_truncation_is_refused():
    for at in range(24 + 8 + 256):
        for bit in range(8):
            broken = bytearray(RCP)
            broken[at] ^= 1 << bit
            with pytest.raises(image.ImageError):
                image.check_firmware(broken)
    for size in (*range(0, 400), *range(65536, len(RCP))):
        with pytest.raises(image.ImageError):
            image.check_firmware(RCP[:size])


@pytest.mark.parametrize("data, kind", [
    (b"", "wrong"),
    (b"<html>rate limit</html>" * 5000, "wrong"),
    (make_image(chip=0), "wrong"),
    (make_image(project="bringup"), "wrong"),
    (make_image(marker=False), "wrong"),
    (make_image(hashed=False), "wrong"),
    (make_image(version=""), "wrong"),
    (make_image(size=30000), "damaged"),
    (RCP + bytes(16), "damaged"),
    (RCP + bytes(0x300000), "wrong"),
    (make_image(segments=[(0x3C000000, bytes(70000))]), "damaged"),           # not aligned to its page
    (make_image(segments=[(0x3C000020, bytes(70000)), (0x20000000, bytes(8))]), "damaged"),
    (make_image(segments=[(0x3C000020, bytes(70000))]), "wrong"),             # no descriptor
])
def test_refused_images(data, kind):
    refused(data, kind)


def test_manifest_and_digest_are_compared():
    m = image.parse_manifest(manifest())
    refused(RCP[:-1], "damaged", m)
    refused(make_image("0.2.0", fill=b"\x01\x02\x03"), "damaged", m)
    refused(RCP, "damaged", m, "sha256:" + "0" * 64)
    other = make_image("0.3.0")
    refused(other, "wrong", image.parse_manifest(manifest(other)))
    refused(RCP, "wrong", image.parse_manifest(manifest(application={"elf_sha256": "22" * 32})))


def test_revisions():
    data = make_image(min_rev=1, max_rev=99, block=(1, 199))
    image.load(data, 1, 103)
    for chip, block in ((0, None), (100, None), (None, 0), (None, 200)):
        with pytest.raises(image.ImageError):
            image.load(data, chip, block)
    image.load(make_image(max_rev=0xFFFF, block=(0xFFFF, 0)), 500, 500)  # fields not set


def test_load_agrees_with_the_boot_loader_model():
    rng = random.Random(2)
    data = [RCP, make_image(hashed=False), make_image(chip=5), make_image(project="other")]
    for _ in range(60):
        broken = bytearray(rng.choice(data[:2]))
        broken[rng.choice((rng.randrange(40), rng.randrange(len(broken))))] ^= 1 << rng.randrange(8)
        data.append(bytes(broken))
    for d in data:
        try:
            image.load(d.ljust(0x20000, b"\xff"))
            ours = True
        except image.ImageError:
            ours = False
        theirs = bootmodel.image_ok(make_flash(d), 0)
        assert theirs or not ours  # never call something good that the boot loader refuses
        if d in data[:4]:
            assert theirs == ours


def test_image_size_from_a_slot():
    padded = RCP.ljust(0x300000, b"\xff")
    assert image.image_size(lambda at, n: padded[at:at + n]) == len(RCP)
    with pytest.raises(image.ImageError):
        image.image_size(lambda at, n: b"\xff" * n)


# ---- manifests ----

def test_good_manifest():
    m = image.parse_manifest(manifest(), "fw-v0.2.0")
    assert (m.version, m.size, m.file) == ("0.2.0", len(RCP), "esphazigbeegw-rcp-0.2.0.bin")
    image.parse_manifest(manifest(version="0.2.0-rc.1", prerelease=True).encode(), "fw-v0.2.0-rc.1")


@pytest.mark.parametrize("changes, kind", [
    ({"schema": 2}, "newer_app"), ({"schema": 0}, "invalid"), ({"schema": True}, "invalid"),
    ({"project": "x"}, "wrong"), ({"chip": "esp32"}, "wrong"), ({"chip_id": 5}, "wrong"),
    ({"board": "x"}, "wrong"), ({"flash_size": 4194304}, "wrong"),
    ({"partition_table_sha256": "0" * 64}, "wrong"),
    ({"min_updater_version": "9.0.0"}, "newer_app"), ({"min_updater_version": "9"}, "invalid"),
    ({"min_updater_version": None}, "invalid"),
    ({"requires_cable_flash": True}, "cable"), ({"requires_cable_flash": None}, "invalid"),
    ({"requires_cable_flash": True, "partition_table_sha256": "0" * 64}, "cable"),
    ({"version": "0.2"}, "invalid"), ({"version": "0.2.0+x"}, "invalid"), ({"version": "v0.2.0"}, "invalid"),
    ({"version": "0.2.0-rc.01"}, "invalid"), ({"version": 2}, "invalid"),
    ({"version": "0.2.0-rc.1234567"}, None), ({"version": "0.2.0-rc.12345678"}, "invalid"),
    ({"application": None}, "invalid"), ({"application": {"project_name": "x"}}, "wrong"),
    ({"application": {"file": "../x.bin"}}, "invalid"),
    ({"application": {"size": 0x300001}}, "invalid"), ({"application": {"size": 1000}}, "invalid"),
    ({"application": {"size": 0x300000}}, None),
    ({"application": {"sha256": "ab"}}, "invalid"), ({"application": {"elf_sha256": 3}}, "invalid"),
    ({"summary": "x" * 161}, "invalid"), ({"summary": "x" * 160}, None), ({"summary": "a\nb"}, "invalid"),
    ({"notes_url": "http://example.org"}, "invalid"), ({"prerelease": "no"}, "invalid"),
])
def test_manifest_rules(changes, kind):
    text = manifest(**changes)
    if kind is None:
        image.parse_manifest(text)
        return
    with pytest.raises(image.ManifestError) as e:
        image.parse_manifest(text)
    assert e.value.kind == kind


def test_manifest_that_is_no_manifest():
    for text in (b"", b"[]", b"\xff\xfe", "null", "{", "{}", "[" * 100000):
        with pytest.raises(image.ManifestError):
            image.parse_manifest(text)
    for tag in ("v0.2.0", "fw-v0.2.1", ""):
        with pytest.raises(image.ManifestError):
            image.parse_manifest(manifest(), tag)


def test_version_order():
    order = ["0.1.0", "0.2.0-1", "0.2.0-2", "0.2.0-10", "0.2.0-dev", "0.2.0-rc", "0.2.0-rc.1", "0.2.0-rc.2",
             "0.2.0-rc.10", "0.2.0-rc.10.x", "0.2.0", "0.10.0", "1.0.0"]
    parsed = [image.Version.parse(v) for v in order]
    assert sorted(reversed(parsed)) == parsed and [str(v) for v in parsed] == order
    assert image.Version.parse("0.3.0-dev") < image.Version.parse("0.3.0-rc.1") < image.Version.parse("0.3.0")
    assert image.Version.parse("0.2.0-rc.1").is_prerelease and not image.Version.parse("0.2.0").is_prerelease


# ---- what the tests stand on ----

def test_synthetic_partition_table(partition_table_bin):
    assert fwfakes.partition_table() == partition_table_bin


def test_partition_table_constant():
    assert hashlib.sha256(fwfakes.partition_table()).hexdigest() == S3.partition_table_sha256


def test_redaction():
    text = redact("MAC 02:00:00:00:12:34, /dev/cu.usbmodemXXXX or 0200000000005678 and ab:cd at 0x10000")
    assert text == "MAC ...1234, <port> or ...5678 and ab:cd at 0x10000"
    assert last4(bytes(6) + b"\xab\xcd") == last4("00:00:ab:cd") == "abcd"
