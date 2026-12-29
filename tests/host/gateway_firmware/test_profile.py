# SPDX-License-Identifier: AGPL-3.0-or-later
"""Two kinds of board: how the app tells them apart, and that nothing meant for one reaches the other.
The power-loss tests and those with the real esptool run for both boards in their own files."""
import hashlib
import json
import types

import bootmodel
import fwfakes
import pytest
from conftest import built
from fwfakes import MAC, FakeFlash, make_esp32_image, make_flash, make_image, session, yes
from gateway_firmware import __main__ as cli
from gateway_firmware import board, feed, image, job, profile, service, signature
from gateway_firmware.profile import ESP32, S3
from sigfakes import signed
from svcfakes import HWADDR, FakeBoard, FakeClock, FakeSupervisor, file_source
from test_feed import DOWNLOAD, LIST, SERVER, Setup, asked
from test_feed import manifest as s3_manifest
from test_mqtt import FakeClient

MAKE = {S3: make_image, ESP32: make_esp32_image}
CHIPS = {S3: bootmodel.S3, ESP32: bootmodel.ESP32}
OTHER = {S3: ESP32, ESP32: S3}
both = pytest.mark.parametrize("p", [S3, ESP32], ids=lambda p: p.chip)
OLD, NEW = make_esp32_image("0.1.0"), make_esp32_image("0.2.0")
ANSWER = "ESPHAZIGBEEGW/0.1.0; ESP32; Jan  2 2027"


def manifest(version, data, **changes):
    """Of a release for the ESP32 board."""
    m = s3_manifest(version, data, chip="esp32", chip_id=0, board="esp32-devkitc-v4", flash_size=4194304,
                    partition_table_sha256=ESP32.partition_table_sha256)
    m["application"].update(file=f"esphazigbeegw-rcp-esp32-devkitc-v4-{version}.bin", project_name="rcp_esp32")
    return {**m, **changes}


# ---- the table ----------------------------------------------------------------------------------------------

def test_what_boards_can_be_told_apart():
    for key in ("board", "chip_id", "chip_name", "tag", "manifest_file", "image_file"):
        assert len({getattr(p, key) for p in profile.PROFILES.values()}) == len(profile.PROFILES), key


@both
def test_table_agrees_with_the_firmware_and_the_model(p):
    table = fwfakes.partition_table(p)
    assert hashlib.sha256(table).hexdigest() == p.partition_table_sha256
    rows = [line.split(",") for line in (fwfakes.ROOT / "firmware" / fwfakes.FOLDERS[p] / "partitions.csv")
            .read_text().splitlines() if line.startswith("ota")]
    places = {r[0].strip(): int(r[3].strip(), 0) for r in rows}
    assert p.otadata == (places["otadata"], places["otadata"] + 4096) and p.slots == (places["ota_0"], places["ota_1"])
    assert (p.chip_id, p.mapped, p.slots, p.slot_size) == CHIPS[p]
    assert p.slots[0] + p.slot_size <= p.slots[1] and p.slots[1] + p.slot_size <= p.flash_size


@both
def test_synthetic_partition_table_is_the_real_one(p):
    assert fwfakes.partition_table(p) == built("partition_table/partition-table.bin", fwfakes.FOLDERS[p])


@pytest.mark.parametrize("chip, size, found", [
    ("ESP32-S3", 16, S3), ("ESP32", 4, ESP32), ("ESP32-S3", 4, None), ("ESP32", 16, None), ("ESP32", 0, None),
    ("ESP32-C6", 4, None), ("ESP32-S2", 4, None), ("", 0, None)])
def test_detection(chip, size, found):
    assert profile.detect(chip, size << 20) is found
    data = make_flash(profile=found or ESP32)
    fake = FakeFlash(data, identity=board.Identity(chip, 300, 0, size << 20, MAC, False), profile=found or ESP32)
    with session(fake) as b:
        if found:
            b.probe()
            assert b.profile is found
        else:
            with pytest.raises(board.BoardError) as e:
                b.probe()
            assert e.value.code == "wrong_chip" and b.profile is None
    assert not fake.writes


@pytest.mark.parametrize("text, found", [
    ("ESPHAZIGBEEGW/0.1.0; ESP32S3; Dec 26 2026", S3), ("ESPHAZIGBEEGW/0.0.0-fault; ESP32S3; Dec 26 2026", S3),
    (ANSWER, ESP32), ("ESPHAZIGBEEGW/0.1.0; ESP32C6; Dec 26 2026", None), ("ESPHAZIGBEEGW/0.1.0; ESP32", None),
    ("ESPHAZIGBEEGW-SIM/0.1.0; HOST", None), ("OPENTHREAD/1; ESP32; Dec 26 2026", None), ("", None), (None, None)])
def test_tag_in_the_version(text, found):
    assert profile.of_version(text) is found


def test_stored_profile():
    for entry in (None, {}, {"hwaddr": HWADDR, "mac": MAC}, {"profile": "x"}):
        assert profile.stored(entry) is S3
    assert profile.record(S3) == profile.record(None) == {}  # as an app stores it that knows one board
    assert profile.stored({"hwaddr": HWADDR, **profile.record(ESP32)}) is ESP32


# ---- images and manifests --------------------------------------------------------------------------------------

@both
def test_images(p):
    data = MAKE[p]("0.2.0")
    found = image.load(data, profile=p)
    assert found.profile is p and found.ncp_version == f"ESPHAZIGBEEGW/0.2.0; {p.tag}; Jan  2 2027"
    assert found.is_gateway and image.profile_of(data) is p
    assert image.check_firmware(data, profile=p) == found
    assert bootmodel.image_ok(make_flash(data, profile=p), 0, CHIPS[p])
    assert image.image_size(lambda at, n: data[at:at + n], profile=p) == len(data)
    for call in (image.load, image.check_firmware):
        with pytest.raises(image.ImageError) as e:
            call(data, profile=OTHER[p])
        assert e.value.kind == "wrong"


@pytest.mark.parametrize("options", [
    {"project": "rcp"}, {"marker": False}, {"hashed": False}, {"version": ""}, {"size": 30000},
    {"segments": [(0x3C000020, bytes(70000))]}, {"segments": [(0x3F400000, bytes(70000))]},  # S3 address; not aligned
    {"segments": [(0x3F400020, bytes(70000)), (0x400AA000, bytes(8))]}, {"size": 0x1F0010}])
def test_refused_esp32_images(options):
    with pytest.raises(image.ImageError):
        image.check_firmware(make_esp32_image(**{"version": "0.2.0", **options}), profile=ESP32)


def test_memory_of_the_esp32():
    first = (0x3F400020, NEW[32:33000])
    for address in (0x3FFAE000, 0x40080000, 0x4009FFF8, 0x400C0000, 0x3FF80000, 0x50000030, 0):
        image.load(make_esp32_image(segments=[first, (address, bytes(8))]), profile=ESP32)
    for address in (0x3FF90000, 0x3FFFFFFC, 0x40070000, 0x400C2000, 0x50001FFC, 0x3FC98000, 0x60000000):
        with pytest.raises(image.ImageError, match="load address"):
            image.load(make_esp32_image(segments=[first, (address, bytes(8))]), profile=ESP32)


def test_esp32_revisions():
    data = make_esp32_image(min_rev=100, block=(1, 1))
    image.load(data, 300, 0, profile=ESP32)  # its boot loader does not compare the eFuse block
    for chip in (0, 400):
        with pytest.raises(image.ImageError):
            image.load(data, chip, profile=ESP32)


def test_real_builds(rcp_bin, rcp_esp32_bin):
    for p, data in ((S3, rcp_bin), (ESP32, rcp_esp32_bin)):
        found = image.check_firmware(data, profile=p)
        assert found.is_gateway and found.size == len(data) and image.profile_of(data) is p
        for call in (image.load, image.check_firmware):
            with pytest.raises(image.ImageError):
                call(data, profile=OTHER[p])


def test_manifests():
    texts = {S3: json.dumps(s3_manifest("0.2.0", make_image("0.2.0"))), ESP32: json.dumps(manifest("0.2.0", NEW))}
    for p, text in texts.items():
        assert image.manifest_profile(text) is p
        m = image.parse_manifest(text, "fw-v0.2.0", profile=p)
        assert m.profile is p and m.file == p.image_file.format("0.2.0")
        assert image.check_firmware(MAKE[p]("0.2.0"), m).profile is p
        with pytest.raises(image.ImageError):
            image.check_firmware(MAKE[OTHER[p]]("0.2.0"), m)
        with pytest.raises(image.ManifestError) as e:
            image.parse_manifest(text, profile=OTHER[p])
        assert e.value.kind == "wrong"
    with pytest.raises(image.ManifestError):
        image.parse_manifest(texts[ESP32])  # the default is the S3 board
    for text in (b"", b"[]", b"{}", b"\xff", '{"board": []}', '{"board": "x"}', "[" * 100000):
        assert image.manifest_profile(text) is S3


@pytest.mark.parametrize("changes, kind", [
    ({"chip": "esp32s3"}, "wrong"), ({"chip_id": 9}, "wrong"), ({"chip_id": False}, "wrong"), ({"chip_id": None}, "wrong"),
    ({"board": "waveshare-esp32-s3-lcd-1.28"}, "wrong"), ({"flash_size": 16777216}, "wrong"),
    ({"partition_table_sha256": S3.partition_table_sha256}, "wrong"), ({"schema": 2}, "newer_app"),
    ({"application": {"project_name": "rcp"}}, "wrong"),
    ({"application": {"file": "esphazigbeegw-rcp-0.2.0.bin"}}, "invalid"),
    ({"application": {"size": 0x1F0001}}, "invalid"), ({"application": {"size": 0x1F0000}}, None)])
def test_esp32_manifest_rules(changes, kind):
    m = manifest("0.2.0", NEW)
    m = {**m, **changes, "application": {**m["application"], **changes.get("application", {})}}
    if kind is None:
        image.parse_manifest(json.dumps(m), profile=ESP32)
        return
    with pytest.raises(image.ManifestError) as e:
        image.parse_manifest(json.dumps(m), profile=ESP32)
    assert e.value.kind == kind


def test_check_command_takes_the_board_from_the_manifest(tmp_path, capsys):
    def check(data=NEW, name="esphazigbeegw-rcp-esp32-devkitc-v4-0.2.0.bin", **changes):
        (tmp_path / "m.json").write_text(json.dumps(manifest("0.2.0", data, **changes)))
        (tmp_path / name).write_bytes(data)
        return cli.main(["check", "--manifest", str(tmp_path / "m.json"), "--file", str(tmp_path / name),
                         "--tag", "fw-v0.2.0"]), capsys.readouterr().out
    assert check() == (0, f"ok: 0.2.0, {len(NEW)} octets\n")
    status, out = check(requires_cable_flash=True, partition_table_sha256="0" * 64)
    assert status == 0 and "by cable" in out
    assert check(partition_table_sha256=S3.partition_table_sha256)[0] == 1
    assert check(board=S3.board)[0] == 1 and check(make_image("0.2.0"))[0] == 1 and check(name="other.bin")[0] == 1


# ---- writing ------------------------------------------------------------------------------------------------------

def test_allowlist_of_the_esp32():
    def allowed(address, length, p=ESP32):
        try:
            board.check_write(address, length, p)
            return True
        except board.WriteNotAllowed:
            return False
    good = {0xD000, 0xE000, *range(0x10000, 0x3F0000, 4096)}
    for address in range(0, 0x700000, 4096):
        assert allowed(address, 4096) == (address in good), hex(address)
        assert not allowed(address, 4096, None)
    assert allowed(0x10000, 0x1F0000) and allowed(0x200000, 0x1F0000)
    for address, length in ((0x10000, 0x1F0001), (0x1FF000, 8192), (0x200000, 0x1F0001), (0x3EF000, 8192), (0xD000, 8192),
                            (0x310000, 0x100000), (0x10000, 0x300000), (0x3F0000, 1), (0x10001, 4096)):
        assert not allowed(address, length), hex(address)


@both
@pytest.mark.parametrize("rehearse", [False, True])
def test_image_for_the_other_board_is_not_written(p, rehearse):
    flash = make_flash(MAKE[p]("0.1.0"), None, (None, None), p)  # blank otadata: a job that goes on would write it
    before, fake = bytes(flash), FakeFlash(flash, profile=p)
    with session(fake) as b, pytest.raises(board.BoardError) as e:
        b.install(MAKE[OTHER[p]]("0.2.0"), image.load(MAKE[p]("0.1.0"), profile=p).ncp_version, yes, rehearse=rehearse)
    assert e.value.code == "wrong_image" and not fake.writes and flash == before and fake.resets == 1


@both
def test_version_that_does_not_fit_the_loader(p):
    """The firmware says one board, the ROM loader the other."""
    flash = make_flash(MAKE[p]("0.1.0"), MAKE[p]("0.0.9"), (None, None), p)
    before, fake = bytes(flash), FakeFlash(flash, profile=p)
    answered = image.load(MAKE[OTHER[p]]("0.1.0"), profile=OTHER[p]).ncp_version
    for call in (lambda b: b.install(MAKE[p]("0.2.0"), answered, yes), lambda b: b.probe(answered),
                 lambda b: b.return_to_previous("0" * 64, answered, yes)):
        with session(fake) as b, pytest.raises(board.BoardError) as e:
            call(b)
        assert e.value.code == "wrong_firmware"
    assert not fake.writes and flash == before


@both
def test_layout_of_the_other_board(p):
    flash = make_flash(MAKE[p]("0.1.0"), profile=p)
    flash[0x8000:0x8C00] = fwfakes.partition_table(OTHER[p])
    fake = FakeFlash(flash, profile=p)
    with session(fake) as b, pytest.raises(board.BoardError) as e:
        b.install(MAKE[p]("0.2.0"), None, yes)
    assert e.value.code == "layout" and not fake.writes


# ---- the feed ---------------------------------------------------------------------------------------------------------

def add(github, version, *, s3=True, esp32=True):
    """A release for one board or for both, as the pipeline makes it."""
    data = make_esp32_image(version)
    if s3:
        github.add(version)
    else:
        github.releases.append({"tag_name": "fw-v" + version, "draft": False, "prerelease": False, "assets": []})
    if esp32:
        place = f"{SERVER}fw-v{version}/"
        both_boards = {url[len(place):]: page.getvalue() for url, page in github.pages.items() if url.startswith(place)
                       and not url.endswith((signature.STATEMENT, signature.SIGNATURE))}
        files = signed(version, {**both_boards, ESP32.manifest_file: json.dumps(manifest(version, data)).encode(),
                                 ESP32.image_file.format(version): data})
        for name, body in files.items():
            url = f"{DOWNLOAD}fw-v{version}/{name}"
            github.releases[-1]["assets"].append({"name": name})
            github.pages[url] = feed_answer(302, headers={"Location": f"{SERVER}fw-v{version}/{name}"})
            github.pages[f"{SERVER}fw-v{version}/{name}"] = feed_answer(200, body)


def feed_answer(*args, **options):
    from test_feed import Answer
    return Answer(*args, **options)


def test_feed_for_each_board(tmp_path):
    s = Setup(tmp_path)
    add(s.github, "0.2.0")
    add(s.github, "0.3.0", esp32=False)
    add(s.github, "0.4.0", s3=False)
    assert s.feed.check().version == "0.3.0"
    assert s.github.requests == [LIST, *asked("0.3.0", signature.STATEMENT, signature.SIGNATURE, S3.manifest_file)]
    assert s.store.get("feed")["source"] == [LIST.partition("?")[0], False, feed.__version__]  # as before the profiles
    s.github.requests.clear()
    s.profile = ESP32
    assert s.feed.offer is None and s.feed.due()  # what was found for the other board is void
    offer = s.feed.check()
    name = "esphazigbeegw-manifest-esp32-devkitc-v4.json"
    assert offer == s.feed.offer and offer.version == "0.4.0"
    assert s.github.requests == [LIST, *asked("0.4.0", signature.STATEMENT, signature.SIGNATURE, name)]
    path, found, _ = s.feed.fetch(offer)
    assert found.profile is ESP32 and path.name == "esphazigbeegw-rcp-esp32-devkitc-v4-0.4.0.bin"
    s.profile = S3
    assert s.feed.offer is None and s.feed.due()


@pytest.mark.parametrize("fails", [False, True])
def test_board_changes_during_a_check(tmp_path, fails):
    s = Setup(tmp_path)
    add(s.github, "0.2.0")
    real = s.github.get

    def get(*args):
        s.profile = ESP32
        if fails:
            raise OSError
        return real(*args)
    s.github.get = get
    try:
        s.feed.check()
    except feed.FeedError:
        assert fails
    assert s.feed.offer is None and s.feed.due()


def test_local_release_for_the_esp32(tmp_path):
    for name, octets in signed("0.2.0", {ESP32.manifest_file: json.dumps(manifest("0.2.0", NEW)).encode(),
                                         ESP32.image_file.format("0.2.0"): NEW}).items():
        (tmp_path / name).write_bytes(octets)
    s = Setup(tmp_path / "..")
    s.github = feed.LocalRelease(tmp_path)
    s.make()
    s.profile = ESP32
    assert s.feed.fetch(s.feed.check())[1].version == "0.2.0"


# ---- jobs ----------------------------------------------------------------------------------------------------------------

class World:
    """The whole app with a board of either kind; the feed learns the board as in __main__.py."""

    def __init__(self, folder, p=ESP32, *, was="started", stored=None, faults=None, slot1=None):
        self.setup = Setup(folder)
        self.clock, self.github, self.store = self.setup.clock, self.setup.github, self.setup.store
        add(self.github, "0.2.0")
        self.supervisor = FakeSupervisor(self.clock, state=was)
        flash = make_flash(MAKE[p]("0.1.0"), slot1 and MAKE[p](slot1), (1, None), p)
        self.before = bytes(flash)
        self.board = FakeBoard(flash, self.clock, self.supervisor, faults=faults, profile=p)
        if stored:
            self.store.update(**stored)
        self.feed = feed.Feed(LIST.partition("?")[0], self.store, folder / "cache", self.clock, http=self.github,
                              profile=lambda: profile.stored(self.store.get("board")))
        self.guard = job.Guard(self.store, self.board, self.supervisor, clock=self.clock, boot="boot 1")
        self.client = FakeClient()
        self.service = service.Service(self.store, self.guard, self.feed, self.supervisor, clock=self.clock,
                                       ready=lambda: None, make_client=lambda _: self.client)
        self.service.start()
        self.steps(1)
        self.client.connect()
        self.steps(1)

    def steps(self, seconds):
        for _ in range(int(seconds * 2)):
            self.service.step()
            self.clock.sleep(0.5)

    def do(self, topic, payload="PRESS"):
        self.client.receive(topic, payload)
        self.steps(1)
        for _ in range(500):
            if not self.guard.busy:
                return self.steps(3)
            self.steps(1)
        raise AssertionError("still busy")

    def press(self, name):
        self.do(f"esphazigbeegw/button/{name}/command")

    def install(self, version="0.2.0"):
        self.do("esphazigbeegw/update/command", "install:" + version)

    @property
    def status(self):
        return self.client.last("esphazigbeegw/status")

    @property
    def card(self):
        return self.client.last("esphazigbeegw/update/state")


@pytest.fixture
def world(tmp_path):
    made = []

    def make(*args, **options):
        made.append(World(tmp_path, *args, **options))
        return made[-1]
    yield make
    for w in made:
        w.clock.close()


def requested(w):
    names = [r.rpartition("/")[2] for r in w.github.requests if r.startswith(DOWNLOAD)]
    return [name for name in names if name not in (signature.STATEMENT, signature.SIGNATURE)]


def shown(w):
    config = w.client.last("homeassistant/update/esphazigbeegw_fw/config")
    return config["title"], config["device"]["manufacturer"], config["device"]["model"]


SHOWN = {S3: ("ESP32-S3 Zigbee gateway", "Waveshare", "ESP32-S3-LCD-1.28"),
         ESP32: ("ESP32 Zigbee gateway", "Espressif", "ESP32-DevKitC-V4")}


@both
def test_a_board_that_was_not_read_is_taken_for_the_s3(world, p):
    w = world(p)
    assert w.status == "Version 0.2.0 is available." and w.card["installed_version"] == "not read yet"
    assert shown(w) == SHOWN[S3] and requested(w) == [S3.manifest_file]
    w.press("read")
    assert shown(w) == SHOWN[p] and w.card["latest_version"] == "0.2.0"
    assert requested(w) == [S3.manifest_file] + [ESP32.manifest_file] * (p is ESP32)
    w.install()
    assert w.status.startswith("Updated to 0.2.0 on") and w.board.version == "0.2.0"
    assert w.board.flash_data[p.slots[1]:][:66000] == MAKE[p]("0.2.0")[:66000]
    assert w.store.get("board") == {"hwaddr": HWADDR, "mac": MAC, **({"profile": p.board} if p is ESP32 else {})}
    w.press("return")
    assert w.status.startswith("Returned to 0.1.0 on") and w.board.version == "0.1.0"


@pytest.mark.parametrize("known", [False, True])
def test_silent_s3_is_repaired_from_the_card(world, known):
    w = world(S3, faults={"0.1.0": "mute"}, stored={"board": {"hwaddr": HWADDR, "mac": MAC}} if known else None)
    w.install()
    assert w.status.startswith("Updated to 0.2.0 on") and w.board.version == "0.2.0"


@pytest.mark.parametrize("says", ["its version", "nothing", "something else"])
def test_an_esp32_that_was_not_read_refuses_the_offer_for_the_s3(world, says):
    """Its version names the board before the loader is entered; otherwise the loader does."""
    w = world(faults={"0.1.0": "mute"} if says == "nothing" else None)
    w.board.answer = "OTHER/1.0; x" if says == "something else" else None
    assert w.store.get("board") is None and requested(w) == [S3.manifest_file]
    w.install()
    assert w.status == "Not installed: this file is not firmware for this gateway. Nothing was changed."
    assert len(w.board.requests) == (says != "its version")
    assert w.board.flash_data == w.before and w.supervisor.state == "started"
    assert w.store.get("board") == {"hwaddr": HWADDR, "mac": MAC, "profile": ESP32.board}
    assert requested(w)[-1] == ESP32.manifest_file and shown(w) == SHOWN[ESP32]
    w.board.answer = None
    w.install()  # what is offered now fits
    assert w.status.startswith("Updated to 0.2.0 on") and w.board.version == "0.2.0"


def test_esp32_is_known_after_a_start_without_ziggurat(world):
    w = world(was="stopped")
    assert w.card["installed_version"] == "0.1.0" and w.card["latest_version"] == "0.2.0"
    assert "esphazigbeegw-manifest.json" not in " ".join(w.github.requests)
    w.press("probe")
    assert w.status.startswith("The connection test passed")
    w.press("rehearse")
    assert w.status.startswith("The rehearsal with 0.2.0 passed") and w.board.version == "0.1.0"


@pytest.mark.parametrize("fault", ["mute", "scan"])
def test_esp32_goes_back_from_a_bad_firmware(world, fault):
    w = world(was="stopped", faults={"0.2.0": fault}, slot1="0.0.9")
    w.install()
    assert w.status.startswith("0.2.0 did not start correctly, so 0.1.0 was restored") and w.board.version == "0.1.0"


def test_an_esp32_that_an_older_app_took_for_the_other_board(world):
    """It stored no profile. The offer is then wrong until the board answers, and must not be written."""
    w = world(stored={"board": {"hwaddr": HWADDR, "mac": MAC}})
    assert w.card["latest_version"] == "0.2.0" and w.github.requests[-1].endswith("esphazigbeegw-manifest.json")
    w.install()
    assert w.status == "Not installed: this file is not firmware for this gateway. Nothing was changed."
    assert not w.board.requests and w.board.flash_data == w.before and w.supervisor.state == "started"
    assert w.github.requests[-1].endswith(ESP32.manifest_file)
    w.install()  # what is offered now fits
    assert w.board.version == "0.2.0"


def test_a_board_of_the_other_kind_is_plugged_in(world):
    w = world(was="stopped", stored={"board": {"hwaddr": "020000fffe000009", "mac": "020000000009"}})
    w.install()
    assert "A different board is plugged in" in w.status and not w.board.requests
    w.press("read")
    assert profile.stored(w.store.get("board")) is ESP32
    w.install()
    assert w.board.version == "0.2.0"


def test_answer_and_loader_disagree(world):
    """Reading the version again would not help, so the text does not say so."""
    w = world(was="stopped")
    w.board.answer = "ESPHAZIGBEEGW/0.1.0; ESP32S3; Jan  2 2027"
    w.press("probe")
    text = "the firmware on the board says that it is for another kind of board than the one that is plugged in. Nothing was " \
           "changed. Flash the right firmware by cable, or report this."
    assert w.status == "Connection test failed: " + text and w.board.requests[-1]["op"] == "probe"
    stored = w.store.get("board")
    w.press("read")
    w.install()
    assert w.status == "Not installed: " + text and w.board.requests[-1]["op"] == "install" and w.store.get("board") == stored
    assert w.board.flash_data == w.before and w.board.version == "0.1.0"


@both
def test_other_firmware_does_not_tell_the_board(world, p):
    """The ROM loader does."""
    w = world(p, was="stopped")
    w.board.answer = "OTHER/1.0; x"
    w.store.update(board=None, reading=None)
    w.press("read")
    assert w.store.get("board") == {"hwaddr": HWADDR, "mac": MAC}
    assert w.status.startswith("The board runs firmware that is not")
    w.press("probe")
    assert profile.stored(w.store.get("board")) is p and w.card["latest_version"] == "0.2.0"


def plug_in(w, p, *, hwaddr=HWADDR, mac=MAC, foreign=False, mute=False):
    """Another board on the same serial device. foreign: not a gateway, only the same chip."""
    flash = make_flash(MAKE[p]("0.1.0"), None, (1, None), p)
    if foreign:
        flash[0x8000:0x8C00] = b"\x5a" * 0xC00
    w.board = w.guard.hw = FakeBoard(flash, w.clock, w.supervisor, faults={"0.1.0": "mute"} if mute else None, profile=p,
                                     hwaddr=hwaddr, mac=mac)
    return bytes(flash)


@both
@pytest.mark.parametrize("mute", [False, True])
def test_a_foreign_board_of_the_other_kind_leaves_nothing_behind(world, p, mute):
    """The option points at some other device at first: a chip that we know, but no gateway, and nothing answers."""
    w = world(p)
    foreign = plug_in(w, OTHER[p], hwaddr="020000fffe000009", mac="020000000009", foreign=True, mute=True)
    w.install()
    assert w.status.startswith("Not installed: this file is not firmware" if p is S3 else job.NO_ANSWER)
    assert len(w.board.requests) == 1 and w.board.flash_data == foreign
    assert w.store.get("board") is None and shown(w) == SHOWN[S3]
    plug_in(w, p, mute=mute)
    w.install()
    if p is ESP32:  # the offer was for the S3 board
        assert w.status.startswith("Not installed: this file is not firmware") and profile.stored(w.store.get("board")) is ESP32
        w.install()
    assert w.status.startswith("Updated to 0.2.0 on") and w.board.version == "0.2.0" and shown(w) == SHOWN[p]


@pytest.mark.parametrize("foreign", [True, False])
def test_a_foreign_board_does_not_get_into_the_entry_of_ours(world, foreign):
    """The MAC of ours is not known, so the session is not bound to it."""
    entry = {"hwaddr": HWADDR, "mac": None}
    w = world(S3, stored={"board": entry})
    plug_in(w, ESP32, hwaddr="020000fffe000009", mac="020000000009", foreign=foreign, mute=True)
    w.install()
    assert w.status.startswith("Not installed: this file is not firmware") and w.store.get("board") == entry
    plug_in(w, S3)
    w.install()
    assert w.board.version == "0.2.0"


# ---- time ------------------------------------------------------------------------------------------------------------------

LARGE = 685392  # octets of the image of firmware/rcp_esp32 on 2026-12-28
LOWEST = 11000  # octets per second at 115200 baud


@pytest.fixture
def slow(world):
    """An ESP32 board with images of the real size on a link that works only at the lowest speed."""
    def make(size=LARGE, faults=None):
        w = world(was="stopped")
        images = [make_esp32_image(v, size=size) for v in ("0.1.0", "0.2.0")]
        w.board.flash_data[:] = make_flash(images[0], images[0], (1, None), ESP32)
        w.board.window, w.board.speed, w.board.faults = ESP32.slot_size, LOWEST, dict(faults or {})
        w.board.restart()
        w.supervisor.set("started")
        w.new, w.killed, real = images[1], [], w.board.flash

        def flash(request, **options):
            done = real(request, **options)
            w.killed.append(done.timed_out)
            return done
        w.board.flash = flash
        return w
    return make


def run(w, op="install"):
    assert w.guard.claim()
    w.guard.run(op, file_source(w.setup.folder / "new.bin", w.new))


def stop_at(w, place):
    """SIGTERM at the first point with this name after the switch. Returns the list that gets the time."""
    when, switched = [], []

    def point(name):
        switched.extend([1] if name == "child switching" else [])
        if switched and name == place and not when:
            when.append(w.clock.now)
            w.guard.terminate()
    w.board.points = point
    return when


@pytest.mark.parametrize("fault", ["slow", "mute", "scan"])
@pytest.mark.parametrize("place", ["child switching", "link", "verify"])
def test_sigterm_leaves_time_to_go_back(slow, fault, place):
    w = slow(faults={"0.2.0": fault})
    when = stop_at(w, place)
    run(w)
    assert when and w.clock.now - when[0] <= job.STOP_END
    assert w.board.version == "0.1.0" and not w.store.get("unverified") and w.supervisor.state in ("startup", "started")
    assert [r["op"] for r in w.board.requests] == ["install", "switch_back"] and not any(w.killed)


def test_the_times_of_the_s3_would_be_too_short(slow, monkeypatch):
    """What the test above is there for. In this case the switch-back is killed when it checks the boot area at the end."""
    monkeypatch.setattr(job.Guard, "_times", lambda self: (job.RESERVE_BACK, job.RESERVE_TEST, job.TEST_LIMIT))
    w = slow(faults={"0.2.0": "slow"})
    stop_at(w, "verify")
    run(w)
    assert w.killed == [False, True]


def test_too_large_to_go_back_in_time_is_finished_at_the_next_start(slow):
    w = slow(size=1_500_000, faults={"0.2.0": "slow"})
    when = stop_at(w, "verify")
    run(w)
    assert w.clock.now - when[0] <= job.STOP_END and w.store.get("unverified")
    w.board.points, w.board.faults = (lambda _: None), {"0.2.0": "mute"}
    w.guard = job.Guard(w.store, w.board, w.supervisor, clock=w.clock, boot="boot 1")
    w.guard.recover()
    w.guard.finish()
    assert w.board.version == "0.1.0" and not w.store.get("unverified")


@pytest.mark.parametrize("op, version", [("probe", "0.1.0"), ("install", "0.2.0")])
def test_two_full_slots_at_the_lowest_speed(slow, op, version):
    w = slow(size=ESP32.slot_size - 1000)
    begin = w.clock.now
    run(w, op)
    assert w.store.get("result")["kind"] == "ok" and w.board.version == version and w.clock.now - begin > job.FLASH_LIMIT


def test_times():
    def times(**left):
        guard = types.SimpleNamespace(journal={"left": left})
        return job.Guard._times(guard)
    s3 = (job.RESERVE_BACK, job.RESERVE_TEST, job.TEST_LIMIT)
    assert s3 == (35, 70, 30) and job.FLASH_LIMIT == 200
    assert times() == times(valid=False, problem="x") == s3
    for size in (250_000, 3_000_000):
        assert times(ncp_version="ESPHAZIGBEEGW/0.1.0; ESP32S3; Jan  2 2027", size=size) == s3
    assert times(ncp_version=ANSWER, size=LARGE) == (78, 110, 22)
    for size in range(65536, ESP32.slot_size, 65536):
        back, both_, test = times(ncp_version=ANSWER, size=size)
        assert back < both_ < job.STOP_BOARD and test >= job.TEST_LEAST
        assert job.ANSWER_LIMIT + test + back <= job.STOP_BOARD
        assert size > 770_000 or back >= job.LOADER_TIME + (size + 2 * board.BOOT_AREA_SIZE) / LOWEST


@both
def test_command_line(tmp_path, monkeypatch, capsys, p):
    clock = FakeClock()
    fake = FakeBoard(make_flash(MAKE[p]("0.1.0"), None, (1, None), p), clock, profile=p)
    monkeypatch.setattr(cli.job, "Hardware", lambda path, folder: fake)
    monkeypatch.setattr(cli.job, "Clock", lambda: clock)
    monkeypatch.setattr(cli.signal, "signal", lambda *_: None)
    before = bytes(fake.flash_data)
    for kind in (OTHER[p], p):
        file = tmp_path / f"{kind.chip}.bin"
        file.write_bytes(MAKE[kind]("0.2.0"))
        status = cli.main(["update", "--port", "/dev/x", "--data", str(tmp_path / "state"), "--file", str(file),
                           "--unsigned"])
        out = capsys.readouterr().out
        if kind is p:
            assert status == 0 and fake.version == "0.2.0"
        else:
            assert status == 1 and "this file is not firmware for this gateway" in out and fake.flash_data == before
    clock.close()


@both
def test_command_line_with_a_mute_board(tmp_path, p):
    """Nothing but the ROM loader tells the board. An image for the other one is refused there."""
    clock = FakeClock()
    fake = FakeBoard(make_flash(MAKE[p]("0.1.0"), None, (None, None), p), clock, faults={"0.1.0": "mute"}, profile=p)
    before = bytes(fake.flash_data)
    guard = job.Guard(job.Store(tmp_path), fake, clock=clock, accept_board=True)
    assert guard.claim()
    guard.run("install", file_source(tmp_path / "a.bin", MAKE[OTHER[p]]("0.2.0")))
    assert fake.requests and fake.flash_data == before
    assert guard.store.get("result")["kind"] == "wrong_file"
    assert guard.claim()
    guard.run("install", file_source(tmp_path / "b.bin", MAKE[p]("0.2.0")))
    assert fake.version == "0.2.0"
    clock.close()
