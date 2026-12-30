# SPDX-License-Identifier: AGPL-3.0-or-later
"""The writer for a new board: its rules, the order of its writes, the real esptool against a simulated loader, the child
process, and a cut at every step."""
import dataclasses
import hashlib
import io
import json
import pathlib
import subprocess
import sys

import bootmodel
import pytest
from conftest import ROOT
from fakeloader import FakeEsp32Loader, FakeLoader
from fwfakes import MAC, PowerLoss, make_flash, make_image
from gateway_firmware import board, flashproc, image, newboard, newproc, signature
from gateway_firmware.newboard import Permit, check_part, check_piece
from gateway_firmware.profile import ESP32, S3
from newfakes import (CONTENTS, PIECE, FakeWholeFlash, files_of, flash_with, make_bootloader, make_release, package,
                      rom_boot)
from sigfakes import ExchangeAfterCheck, Key, proof

PACKAGE = package()
PERMIT = Permit(MAC, "blank", PACKAGE)
LOADER, APP = PACKAGE.bootloader, PACKAGE.application
SLOW = (115200,)


def session(fake, **options):
    return newboard.NewBoard(fake if callable(fake) else lambda _speed: fake, S3, **options)


def yes(_permit):
    return True


def install(flash, confirmed=None, go=yes, **options):
    fake = FakeWholeFlash(flash, **options)
    with session(fake) as b:
        return b.install(PACKAGE, confirmed, go), fake


def fingerprint(flash):
    with session(FakeWholeFlash(flash)) as b:
        return b.examine().fingerprint(MAC)


# ---- rules ---------------------------------------------------------------------------------------------------------

def test_the_updates_cannot_reach_it():
    """board.py and flashproc.py do not know the new modules, and only the job for a new board starts their process."""
    folder = pathlib.Path(board.__file__).parent
    for path in folder.glob("*.py"):
        text = path.read_text()
        if path.name not in ("newboard.py", "newproc.py", "newjob.py"):
            assert "newboard" not in text, path.name
        if path.name not in ("newproc.py", "newjob.py", "__main__.py"):
            assert "newproc" not in text.replace("only newproc.py", ""), path.name
    assert "newproc.COMMAND" not in (folder / "__main__.py").read_text()
    assert not {"new", "examine"} & set(flashproc.OPS)
    assert "Permit(" not in "".join(p.read_text().replace("class Permit", "") for p in folder.glob("*.py")
                                    if p.name != "newboard.py")


def test_flashproc_refuses_the_new_job():
    out = io.StringIO()
    flashproc.serve(io.StringIO('{"op": "new", "port": "x"}\n'), out, io.StringIO(), lambda *_: pytest.fail("opened"))
    assert json.loads(out.getvalue())["code"] == "internal"


def test_what_an_update_may_write_is_unchanged():
    for address in range(0, S3.flash_size, 4096):
        good = address in S3.otadata or any(a <= address < a + S3.slot_size for a in S3.slots)
        if good:
            board.check_write(address, 4096, S3)
        else:
            with pytest.raises(board.WriteNotAllowed):
                board.check_write(address, 4096, S3)


def test_pieces():
    for address in range(0, S3.flash_size, PIECE):
        check_piece(PERMIT, MAC, address)
    for bad in (-PIECE, 4096, S3.flash_size, S3.flash_size + PIECE, 0.0, True, None, "0"):
        with pytest.raises(newboard.NotPermitted):
            check_piece(PERMIT, MAC, bad)


def test_parts():
    for address, data in PACKAGE.parts:
        check_part(PERMIT, MAC, address, data)
        check_part(PERMIT, MAC, address, data[:4096])
    check_part(PERMIT, MAC, 4096, LOADER[4096:])
    check_part(PERMIT, MAC, 0x11000, APP[4096:12288])
    for address, data in ((0, APP), (0x10000, LOADER), (0x20000, APP), (0x310000, APP), (0, b""), (0, LOADER[:100]),
                          (0, LOADER + b"\xff"), (0x10000, APP[:-1] + b"\0"), (0x11000, APP), (0xD000, b"\xff" * 4096),
                          (100, LOADER[100:]), (0x9000, bytes(4096)), (-4096, LOADER), (None, LOADER)):
        with pytest.raises(newboard.NotPermitted):
            check_part(PERMIT, MAC, address, data)


@pytest.mark.parametrize("permit, mac", [
    (None, MAC), (PERMIT, "020000000002"), (PERMIT, ""), (PERMIT, None), (Permit("", "blank", PACKAGE), ""),
    (Permit(MAC, "please", PACKAGE), MAC), (True, MAC)])
def test_nothing_without_a_permit_for_this_chip(permit, mac):
    with pytest.raises(newboard.NotPermitted):
        check_piece(permit, mac, 0)
    with pytest.raises(newboard.NotPermitted):
        check_part(permit, mac, 0, LOADER)


def test_the_rules_stop_before_esptool(monkeypatch):
    calls = []

    class Esp:
        def read_mac(self):
            return bytes.fromhex(MAC)
    device = newboard.FactoryFlash(Esp(), S3)
    monkeypatch.setattr(device, "_write_flash", lambda address, data, progress: calls.append((address, len(data))))
    other = Permit("020000000002", "blank", PACKAGE)
    for call in (lambda: device.blank_piece(None, 0), lambda: device.blank_piece(other, 0), lambda: device.blank_piece(PERMIT, 5),
                 lambda: device.write_part(PERMIT, 0, APP), lambda: device.write_part(other, 0, LOADER),
                 lambda: device.write(0, LOADER)):
        with pytest.raises(board.BoardError):
            call()
    assert not calls
    device.blank_piece(PERMIT, PIECE)
    device.write_part(PERMIT, 0, LOADER)
    assert calls == [(PIECE, PIECE), (0, len(LOADER))]


# ---- what is on the flash -------------------------------------------------------------------------------------------

@pytest.mark.parametrize("kind", CONTENTS)
def test_contents(kind):
    flash = flash_with(kind)
    before = bytes(flash)
    with session(FakeWholeFlash(flash)) as b:
        found = b.examine()
    assert found.kind == kind and flash == before
    assert (found.name, found.version) == {"other": ("factory_demo", "1.0"), "gateway": ("rcp", "0.1.0")}.get(kind, ("", ""))
    assert kind in newboard.KINDS


@pytest.mark.parametrize("address", [0, 4095, 0x8000, 0x9000, PIECE - 1, PIECE, 5 * PIECE + 12345, S3.flash_size - 1])
def test_a_single_bit_makes_the_flash_not_blank(address):
    flash = flash_with("blank")
    flash[address] = 0xFE
    before = bytes(flash)
    (found, written), fake = install(flash, go=lambda _: pytest.fail("asked"))
    assert found.kind != "blank" and not written and flash == before and not fake.writes and not fake.blanked


def test_hostile_names():
    head = make_image("\x1b[31m<b>\"x'", project="a" * 32, marker=False)
    flash = flash_with("other")
    flash[0x10000:0x10000 + len(head)] = head
    with session(FakeWholeFlash(flash)) as b:
        found = b.examine()
    assert found.name == "a" * 24 and found.version == "[31mbx"
    flash[0x8000:0x8C00] = b"\xaa\x50\0\0" + b"\xff" * (0xC00 - 4)  # a partition outside the flash
    with session(FakeWholeFlash(flash)) as b:
        assert b.examine().kind == "unknown"


def test_fingerprint():
    """Bound to the chip and to what is on it, but not to data that the firmware there may write."""
    flash = flash_with("other")
    first = fingerprint(flash)
    flash[0x9100] = 0
    flash[0x900000] = 0
    assert fingerprint(flash) == first
    flash[0x100] ^= 1
    assert fingerprint(flash) != first
    c = newboard.Contents("other", "x", "1", "")
    assert c.fingerprint(MAC) != c.fingerprint("020000000002")


# ---- installing ------------------------------------------------------------------------------------------------------

def check_installed(flash):
    assert flash == PACKAGE.flash() and rom_boot(bytearray(flash)) == 0


def test_blank():
    flash = flash_with("blank")
    permits = []
    (found, written), fake = install(flash, go=lambda p: permits.append(p) or True)
    assert found.kind == "blank" and written and not fake.blanked and fake.resets == 1
    check_installed(flash)
    # the application first, then the table, then the boot loader, and of that the first sector last
    assert fake.writes == [(0x10000, len(APP)), (0x8000, 3072), (0x1000, len(LOADER) - 4096), (0, 4096)]
    assert permits == [Permit(MAC, "blank", PACKAGE)] and MAC not in repr(permits)


@pytest.mark.parametrize("kind", CONTENTS[1:])
def test_not_blank_needs_the_right_confirmation(kind):
    flash = flash_with(kind)
    before, good = bytes(flash), fingerprint(flash)
    for wrong in (None, "", "0" * 64, fingerprint(flash_with("other", "0.2.0")) if kind != "other" else "x"):
        (found, written), fake = install(flash, wrong, go=lambda _: pytest.fail("asked"))
        assert not written and found.kind == kind and flash == before and not fake.writes and not fake.blanked
    permits = []
    (_, written), fake = install(flash, good, go=lambda p: permits.append(p.reason) or True)
    assert written and permits == ["confirmed"] and fake.blanked[0] == 0
    check_installed(flash)


def test_no_answer_to_the_question():
    flash = flash_with("other")
    before = bytes(flash)
    with pytest.raises(board.BoardError) as e:
        install(flash, fingerprint(flash), go=lambda _: False)
    assert e.value.code == "cancelled" and flash == before


@pytest.mark.parametrize("identity, bound, code", [
    ({"flash_size": 8 << 20}, None, "wrong_chip"), ({"chip": "ESP32-C6"}, None, "wrong_chip"),
    ({"chip": "ESP32", "flash_size": 4 << 20}, None, "wrong_chip"), ({"revision": 100}, None, "wrong_chip"),
    ({"protected": True}, None, "wrong_chip"),
    ({}, "020000000002", "different_board")])
def test_wrong_board(identity, bound, code):
    flash = flash_with("blank")
    good = board.Identity("ESP32-S3", 2, 103, S3.flash_size, MAC, False)
    fake = FakeWholeFlash(flash, identity=dataclasses.replace(good, **identity))
    with session(fake, bound_mac=bound) as b, pytest.raises(board.BoardError) as e:
        b.install(PACKAGE, None, yes)
    assert e.value.code == code and flash == flash_with("blank") and not fake.writes


def test_another_board_after_the_connection_was_lost():
    first, second = flash_with("blank"), flash_with("blank")
    devices = [FakeWholeFlash(second, mac="020000000002"), FakeWholeFlash(first, stop_at=60, mode="link")]
    with session(lambda _: devices.pop()) as b, pytest.raises(board.BoardError) as e:
        b.install(PACKAGE, None, yes)
    assert e.value.code == "different_board" and second == flash_with("blank")


def test_a_package_for_another_board():
    class Other:
        profile = ESP32
    with session(FakeWholeFlash(flash_with("blank"))) as b, pytest.raises(board.BoardError) as e:
        b.install(Other, None, yes)
    assert e.value.code == "refused"


@pytest.mark.parametrize("address", [0x20, 0x1100, 0x8010, 0x10100, 0xD000, 0x500000, S3.flash_size - 1])
def test_damage_during_the_writing_is_noticed(address):
    """Whatever changes in the flash is found, and everything is written again. Before the first sector of the boot loader is
    written, unless that is the damaged one: until then nothing can start."""
    flash = flash_with("blank")
    fakes = []

    def open_device(_speed):
        fakes.append(FakeWholeFlash(flash))
        if len(fakes) == 1:
            def damage(at, _length):
                if at == (0x1000 if address == 0x1100 else 0 if address == 0x20 else 0x8000):
                    flash[address] ^= 1
            fakes[0].after_write = damage
        return fakes[-1]
    with session(open_device) as b:
        b.install(PACKAGE, None, yes)
    assert len(fakes) == 2 and (0, 4096) in fakes[1].writes
    assert ((0, 4096) in fakes[0].writes) == (address == 0x20)
    check_installed(flash)


START = {"blank": flash_with("blank"), "other": flash_with("other"), "gateway": flash_with("gateway")}


def steps(kind):
    counted = FakeWholeFlash(bytearray(START[kind]))
    with session(counted) as b:
        b.install(PACKAGE, fingerprint(START[kind]), yes)
    return counted.steps


@pytest.mark.parametrize("kind", START)
@pytest.mark.parametrize("mode", ["raise", "link", "silent"])
def test_a_cut_at_every_step(kind, mode):
    """After it the board has what it had, or starts nothing, or starts exactly the new firmware; and a second run makes a
    gateway of it."""
    confirmed, total = fingerprint(START[kind]), steps(kind)
    assert total > 150
    after = set()
    # Most steps are sectors of the application: of those every fifth, of all others each one
    for stop in [n for n in range(1, total + 1) if n < 60 or n > total - 60 or n % 5 == 0]:
        flash = bytearray(START[kind])
        devices, asked = [FakeWholeFlash(flash, stop_at=stop, mode=mode)], []

        def open_device(_speed):
            return devices.pop() if devices else FakeWholeFlash(flash)
        try:
            with session(open_device) as b:
                finished = b.install(PACKAGE, confirmed, lambda p: asked.append(p) or True)[1]
        except (PowerLoss, board.BoardError):
            finished = False
        where = f"{kind}, {mode}, step {stop}"
        assert mode != "raise" or not finished, where
        assert mode != "link" or finished, where
        slot = rom_boot(bytearray(flash))
        if finished:
            assert flash == PACKAGE.flash() and slot == 0, where
        elif not asked:
            assert flash == START[kind], where
        elif slot is not None and flash != PACKAGE.flash():  # the first step of erasing did nothing yet
            assert flash == START[kind], where
        after.add("new" if flash == PACKAGE.flash() else "old" if flash == START[kind] else "nothing starts")
        if mode == "raise":
            with session(FakeWholeFlash(flash)) as b:
                assert b.install(PACKAGE, fingerprint(flash), yes)[1], where
            assert flash == PACKAGE.flash(), where
    if mode == "raise":
        assert after == {"new", "old", "nothing starts"}


# ---- the real esptool --------------------------------------------------------------------------------------------------

def opener(loader):
    pytest.importorskip("esp_pylib")
    board._capture_esptool()
    return lambda speed: newboard.FactoryFlash.open(loader.path, speed)


@pytest.mark.parametrize("kind", ["blank", "other"])
def test_with_esptool(kind):
    flash = flash_with(kind)
    flash[S3.flash_size - 5] = 0xFF if kind == "blank" else 0
    with FakeLoader(flash) as loader:
        with session(opener(loader), speeds=SLOW) as b:
            confirmed = b.examine().fingerprint(MAC)
        with session(opener(loader), speeds=SLOW) as b:
            found, written = b.install(PACKAGE, confirmed, yes)
        assert written and found.kind == kind
        erased = [] if kind == "blank" else [(at * PIECE, PIECE) for at in (0, 3, 15)]
        assert loader.writes == [*erased, (0x10000, len(APP)), (0x8000, 3072), (0x1000, len(LOADER) - 4096), (0, 4096)]
    check_installed(flash)


def test_a_line_that_damages_what_is_written():
    flash = flash_with("blank")
    with FakeLoader(flash, corrupt_block=1) as loader:
        with session(opener(loader), speeds=SLOW) as b:
            assert b.install(PACKAGE, None, yes)[1]
    check_installed(flash)


@pytest.mark.parametrize("options, code", [
    ({"flash_id": 0x1740C8}, "wrong_chip"), ({"crypt_count": 1}, "wrong_chip"), ({"chip_id": 5}, "wrong_chip")])
def test_wrong_board_with_esptool(options, code):
    flash = flash_with("blank")
    with FakeLoader(flash, **options) as loader:
        with session(opener(loader), speeds=SLOW) as b, pytest.raises(board.BoardError) as e:
            b.install(PACKAGE, None, yes)
        assert e.value.code == code and not loader.writes


def test_the_other_known_chip_with_esptool():
    with FakeEsp32Loader(bytearray(b"\xff" * ESP32.flash_size)) as loader:
        with session(opener(loader), speeds=SLOW) as b, pytest.raises(board.BoardError) as e:
            b.examine()
        assert e.value.code == "wrong_chip" and "ESP32" in str(e.value) and not loader.writes


# ---- the child process ----------------------------------------------------------------------------------------------------

@pytest.fixture
def request_(tmp_path):
    files = files_of("0.2.0")
    archive = tmp_path / "factory.zip"
    archive.write_bytes(files[S3.factory_file.format("0.2.0")])
    return {"op": "new", "port": "/dev/fake-0123456789abcdef", "board": S3.board, "package": str(archive),
            "package_sha256": hashlib.sha256(archive.read_bytes()).hexdigest(),
            "manifest": files[S3.manifest_file].decode(),
            "proof": signature.Proof(files[signature.STATEMENT], files[signature.SIGNATURE]).as_dict()}


def serve(request, fake=None, answer="go", **changes):
    out, err = io.StringIO(), io.StringIO()
    status = newproc.serve(io.StringIO(json.dumps({**request, **changes}) + f"\n{answer}\n"), out, err, lambda *_: fake)
    lines = [json.loads(line) for line in out.getvalue().splitlines()]
    assert status == (lines[-1]["result"] != "ok") and not any("result" in line for line in lines[:-1])
    return lines[-1], lines[:-1], err.getvalue()


def test_serve(request_):
    flash = flash_with("other")
    final, _, _ = serve(request_, FakeWholeFlash(flash), op="examine")
    assert (final["outcome"], final["contents"]["name"]) == ("examined", "factory_demo")
    final, lines, _ = serve(request_, FakeWholeFlash(flash))
    assert final["outcome"] == "not_blank" and flash == START["other"]
    assert not any(line["stage"] == "switch_ready" for line in lines)
    assert serve(request_, FakeWholeFlash(flash), "stop", confirmed=final["fingerprint"])[0]["code"] == "cancelled"
    assert flash == START["other"]
    final, lines, text = serve(request_, FakeWholeFlash(flash), confirmed=final["fingerprint"], bound_mac=MAC)
    assert final["outcome"] == "installed" and final["reset"] and final["mac"] == MAC and MAC not in text
    check_installed(flash)
    percents = [line["percent"] for line in lines]
    assert percents == sorted(percents) and percents[0] == 20 and percents[-1] == 80
    assert [line["switch"] for line in lines if line["stage"] == "switch_ready"] == [{"mac": MAC, "reason": "confirmed"}]
    assert {line["stage"] for line in lines} == {*newproc.STAGES, "switch_ready"}


@pytest.mark.parametrize("changes, code", [
    ({"op": "install"}, "internal"), ({"board": "esp32-devkitc-v4"}, "refused"), ({"board": "none"}, "refused"),
    ({"package_sha256": "0" * 64}, "refused"), ({"manifest": "{}"}, "refused"), ({"stop_at": "never"}, "internal"),
    ({"package": "/nowhere"}, "internal"), ({"speeds": [2304000]}, "refused")])
def test_bad_requests(request_, changes, code):
    """All of it before the board is touched."""
    final, lines, _ = serve(request_, None, **changes)
    assert final["code"] == code and final["reset"] and not lines


def test_the_child_checks_the_package_itself(request_):
    path = pathlib.Path(request_["package"])
    path.write_bytes(path.read_bytes()[:-40])
    final, _, _ = serve(request_, None, package_sha256=hashlib.sha256(path.read_bytes()).hexdigest())
    assert final["code"] == "refused" and "unusable package" in final["message"]


FILES = {name: data for name, data in files_of("0.2.0").items() if name not in (signature.STATEMENT, signature.SIGNATURE)}
ARCHIVE = S3.factory_file.format("0.2.0")


@pytest.mark.parametrize("bad", [
    None, {}, {"unsigned": 1}, {"statement": None, "signature": None}, proof("0.2.0", FILES, Key()).as_dict(),
    proof("0.3.0", FILES).as_dict(), proof("0.2.0", {**FILES, ARCHIVE: b""}).as_dict(),
    proof("0.2.0", {**FILES, S3.manifest_file: b""}).as_dict(), proof("0.2.0", FILES, schema=2).as_dict()])
def test_no_proof_no_connection(request_, bad):
    final, lines, _ = serve(request_, None, proof=bad)  # None: opening the port would fail in another way
    assert final["code"] == "refused" and final["reset"] and not lines
    del request_["proof"]
    assert serve(request_, None)[0]["code"] == "refused"


def test_another_package_with_a_manifest_that_fits(request_):
    evil = make_release(app=make_image("0.2.0", fill=b"evil"))
    pathlib.Path(request_["package"]).write_bytes(evil[ARCHIVE])
    request_.update(package_sha256=hashlib.sha256(evil[ARCHIVE]).hexdigest(), manifest=evil[S3.manifest_file].decode())
    final, _, _ = serve(request_, None)
    assert final["code"] == "refused" and "not the file of the release" in final["message"]
    assert serve(request_, FakeWholeFlash(flash_with("blank")), proof={"unsigned": True})[0]["outcome"] == "installed"


def test_a_package_that_changes_after_the_check(request_):
    """The file is read once: what is written is what was checked."""
    path, flash = pathlib.Path(request_["package"]), flash_with("blank")
    evil = make_release(app=make_image("0.2.0", fill=b"evil"))[ARCHIVE]
    fake, log = FakeWholeFlash(flash), ExchangeAfterCheck(path, evil)
    assert newproc.serve(io.StringIO(json.dumps(request_) + "\ngo\n"), io.StringIO(), log, lambda *_: fake) == 0
    assert log.done and path.read_bytes() == evil
    check_installed(flash)


def test_the_real_child_trusts_only_what_the_app_lists(request_):
    done = flashproc.run(request_, command=list(newproc.COMMAND), on_switch=lambda _: pytest.fail("asked"))
    assert done.code == "refused" and "not the file of the release" in done.fields["message"]


def test_real_child_without_a_port(request_, tmp_path):
    logs = []
    done = flashproc.run({**request_, "op": "examine", "port": str(tmp_path / "ttyACM-secret")}, on_log=logs.append,
                         command=list(newproc.COMMAND))
    assert done.code == "port" and not done.needs_reset
    assert "secret" not in json.dumps(done.fields) + "".join(logs)


CHILD = """
import os, pathlib, sys, time
sys.path[:0] = [{here!r}, {app!r}]
from gateway_firmware import flashproc, newproc, signature
signature.DEFAULT = signature.Trust({{"test": os.environ["ZBGW_TEST_RELEASE_KEY"]}}, {{}})
from newfakes import FakeWholeFlash
path = pathlib.Path({flash!r})
class Flash(FakeWholeFlash):
    def _change(self, address, torn, new):
        super()._change(address, torn, new)
        with open(path, "r+b") as f:
            f.seek(address)
            f.write(self.flash[address:address + len(new)])
flashproc.ORPHAN_TIME = 0.2
print("this must not reach the parent as JSON")
sys.exit(newproc.main(lambda _path, _speed: Flash(bytearray(path.read_bytes()))))
"""


@pytest.fixture
def child(tmp_path):
    flash = tmp_path / "flash"
    flash.write_bytes(flash_with("blank"))
    code = CHILD.format(here=str(ROOT / "tests/host/gateway_firmware"), app=str(ROOT / "host/gateway_firmware"), flash=str(flash))
    return flash, [sys.executable, "-c", code]


def test_through_a_child(request_, child):
    flash, command = child
    records = []
    done = flashproc.run(request_, on_switch=lambda r: records.append(r) or True, command=command)
    assert done.ok and done.go_sent and done.fields["outcome"] == "installed" and records == [{"mac": MAC, "reason": "blank"}]
    check_installed(bytearray(flash.read_bytes()))


def test_a_bad_proof_through_a_child(request_, child):
    flash, command = child
    done = flashproc.run({**request_, "proof": proof("0.2.0", FILES, Key()).as_dict()}, on_switch=lambda _: True, command=command)
    assert done.code == "refused" and not done.go_sent and flash.read_bytes() == flash_with("blank")


@pytest.mark.parametrize("stage", newproc.STAGES)
def test_stop_at_every_stage(request_, child, stage):
    flash, command = child
    done = flashproc.run({**request_, "stop_at": stage}, on_switch=lambda _: True, command=command)
    assert done.code == "died" and done.returncode == flashproc.STOPPED and done.needs_reset
    found = bytearray(flash.read_bytes())
    assert rom_boot(bytearray(found)) is None
    assert (found == flash_with("blank")) == (stage in ("connect", "examine", "blank", "write"))


def test_no_permission_no_write(request_, child):
    flash, command = child
    assert flashproc.run(request_, command=command).code == "cancelled"
    assert flash.read_bytes() == flash_with("blank")


def test_parent_dies(request_, child):
    flash, command = child
    process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    process.stdin.write(json.dumps(request_) + "\n")
    process.stdin.close()
    process.stdout.close()
    assert "cancelled" in process.stderr.read() and process.wait(20) == 1
    process.stderr.close()
    assert flash.read_bytes() == flash_with("blank")


def test_the_models_agree():
    """A gateway made by the job is one for everything else."""
    flash = PACKAGE.flash()
    assert bootmodel.boot(flash) == 0 and image.load(flash[0x10000:0x10000 + len(APP)]).version == "0.2.0"
    assert rom_boot(make_flash(make_image("0.1.0"))) is None  # no boot loader in that one
    torn = PACKAGE.flash()
    torn[3000:4096] = b"\xff" * 1096
    assert rom_boot(torn) is None and len(make_bootloader()) > 4096
