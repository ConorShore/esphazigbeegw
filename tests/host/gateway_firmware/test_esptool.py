# SPDX-License-Identifier: AGPL-3.0-or-later
"""EsptoolFlash with the real esptool 5.7.0, against loaders simulated on a pseudo-terminal. What this
cannot show: entering the loader through DTR and RTS, speeds, the real stub."""
import importlib.metadata
import inspect

import bootmodel
import pytest
from fakeloader import FakeEsp32Loader, FakeLoader
from fwfakes import MAC, SIZE, SLOTS, make_esp32_image, make_flash, make_image, session, yes
from gateway_firmware import board, image, port
from gateway_firmware.profile import ESP32, S3

pytest.importorskip("esp_pylib")
board._capture_esptool()  # before anything imports esptool
OLD, NEW = make_image("0.1.0", fill=b"\x01\x02\x03"), make_image("0.2.0", fill=b"\x04\x05\x06")
SLOW = (115200,)  # a pseudo-terminal of macOS takes only POSIX rates


def opener(loader):
    return lambda speed: board.EsptoolFlash.open(loader.path, speed)


def test_versions():
    assert importlib.metadata.version("esptool") == "5.7.0"
    assert importlib.metadata.version("pyserial") == "3.5"


def test_names_and_signatures():
    from esptool import cmds
    assert list(inspect.signature(cmds.detect_chip).parameters)[:2] == ["port", "baud"]
    assert "connect_attempts" in inspect.signature(cmds.detect_chip).parameters
    source = inspect.getsource(cmds.write_flash)
    assert 'kwargs.get("skip_flashed"' in source and 'kwargs.get("compress"' in source
    assert "range(1, esp.WRITE_FLASH_ATTEMPTS + 1)" in source


def test_install_and_switch_back():
    flash = make_flash(OLD, None, (1, None))
    boot_area = bytes(flash[:0x9000])
    answered = image.load(OLD).ncp_version
    progress = []
    with FakeLoader(flash) as loader:
        with session(opener(loader), bound_mac=MAC, speeds=SLOW, report=lambda *a: progress.append(a)) as b:
            done = b.install(NEW, answered, yes)
            assert b.identity == board.Identity("ESP32-S3", 0, 0, SIZE, MAC, False)
        assert bootmodel.boot(flash) == 1 and flash[SLOTS[1]:][:len(NEW)] == NEW
        assert loader.writes == [(SLOTS[1], len(NEW)), (0xE000, 4096)]
        assert any(stage == "write" and 0 < n <= total for stage, n, total in progress)
        with session(opener(loader), speeds=SLOW) as b:
            assert b.switch_back(done.switch).outcome == "switched_back"
        assert bootmodel.boot(flash) == 0 and flash[0xE000:0xF000] == b"\xff" * 4096
    assert flash[:0x9000] == boot_area


def test_esp32():
    """The other chip: no security info, another way to the MAC, no revision of the eFuse block, slots elsewhere."""
    old, new = make_esp32_image("0.1.0", fill=b"\x01\x02\x03"), make_esp32_image("0.2.0", fill=b"\x04\x05\x06")
    flash = make_flash(old, None, (1, None), ESP32)
    boot_area = bytes(flash[:0x9000])
    answered = image.load(old, profile=ESP32).ncp_version
    with FakeEsp32Loader(flash) as loader:
        with session(opener(loader), bound_mac=MAC, speeds=SLOW) as b:
            done = b.install(new, answered, yes)
            assert b.identity == board.Identity("ESP32", 300, 0, 4 << 20, MAC, False) and b.profile is ESP32
        assert bootmodel.boot(flash, bootmodel.ESP32) == 1 and flash[0x200000:][:len(new)] == new
        assert loader.writes == [(0x200000, len(new)), (0xE000, 4096)]
        with session(opener(loader), speeds=SLOW) as b:
            assert b.switch_back(done.switch).outcome == "switched_back"
        assert bootmodel.boot(flash, bootmodel.ESP32) == 0
    assert flash[:0x9000] == boot_area
    assert loader.flash_size == 4 << 20


def test_esp32_boot_loader_is_put_back_unchanged():
    """It begins at 0x1000 on this chip, where esptool may look into what it writes."""
    old, new = make_esp32_image("0.1.0"), make_esp32_image("0.2.0")
    flash = make_flash(old, None, (1, None), ESP32)
    flash[0x1000:0x1000 + len(old[:20000])] = old[:20000]
    good = bytes(flash[:0x9000])
    with FakeEsp32Loader(flash) as loader:
        def damage(stage, *_):
            if stage == "verify":
                flash[0x1100] = flash[0x1100] ^ 0xFF
        with session(opener(loader), speeds=SLOW, report=damage) as b, pytest.raises(board.BoardError) as e:
            b.install(new, image.load(old, profile=ESP32).ncp_version, yes)
    assert e.value.code == "boot_area_restored" and flash[:0x9000] == good and loader.writes[-1] == (0x1000, 4096)


@pytest.mark.parametrize("options, code", [
    ({"flash_id": 0x1840C8}, "wrong_chip"), ({"crypt_count": 1}, "wrong_chip"), ({"abs_done": 1 << 4}, "wrong_chip"),
    ({"abs_done": 1 << 5}, "wrong_chip"), ({"mac": "020000000002"}, "different_board")])
def test_wrong_esp32(options, code):
    with FakeEsp32Loader(make_flash(make_esp32_image("0.1.0"), profile=ESP32), **options) as loader:
        with session(opener(loader), speeds=SLOW, bound_mac=MAC) as b, pytest.raises(board.BoardError) as e:
            b.probe()
        assert e.value.code == code and not loader.writes


def test_write_of_the_same_contents_is_skipped():
    with FakeLoader(make_flash(OLD, NEW, (1, None))) as loader:
        with session(opener(loader), speeds=SLOW) as b:
            b.install(NEW, image.load(OLD).ncp_version, yes)
        assert loader.writes == [(0xE000, 4096)]


def test_damage_on_the_line_is_noticed_and_repeated():
    flash = make_flash(OLD, None, (1, None))
    with FakeLoader(flash, corrupt_block=1) as loader:
        with session(opener(loader), speeds=SLOW) as b:
            b.install(NEW, image.load(OLD).ncp_version, yes)
    assert loader.writes == [(SLOTS[1], len(NEW))] * 2 + [(0xE000, 4096)] and bootmodel.boot(flash) == 1


@pytest.mark.parametrize("options, code", [
    ({"flash_id": 0x1740C8}, "wrong_chip"), ({"crypt_count": 1}, "wrong_chip"),
    ({"chip_id": 5}, "wrong_chip"), ({"mac": "020000000002"}, "different_board")])
def test_wrong_board(options, code):
    with FakeLoader(make_flash(OLD), **options) as loader:
        with session(opener(loader), speeds=SLOW, bound_mac=MAC) as b, pytest.raises(board.BoardError) as e:
            b.probe()
        assert e.value.code == code and not loader.writes


def test_boot_area_is_put_back():
    flash = make_flash(OLD, None, (1, None))
    good = bytes(flash[:0x9000])
    with FakeLoader(flash) as loader:
        def damage(stage, *_):
            if stage == "verify":
                flash[0x7003] = flash[0x7003] ^ 0xFF
        with session(opener(loader), speeds=SLOW, report=damage) as b, pytest.raises(board.BoardError) as e:
            b.install(NEW, image.load(OLD).ncp_version, yes)
    assert e.value.code == "boot_area_restored" and flash[:0x9000] == good
    assert loader.writes[-1] == (0x7000, 4096)


@pytest.mark.parametrize("profile", [S3, ESP32], ids=lambda p: p.chip)
def test_allowlist_stops_before_esptool_is_called(monkeypatch, profile):
    from esptool import cmds
    calls = []
    monkeypatch.setattr(cmds, "write_flash", lambda *a, **k: calls.append((a[1], k)))
    device = board.EsptoolFlash(None, profile)
    good = {0xD000, 0xE000, *(range(0x10000, 0x610000, 4096) if profile is S3 else range(0x10000, 0x3F0000, 4096))}
    for address in range(0, SIZE, 4096):
        if address in good:
            device.write(address, bytes(4096))
            assert calls.pop() == ([(address, bytes(4096))], {"compress": True, "skip_flashed": True})
        else:
            with pytest.raises(board.WriteNotAllowed):
                device.write(address, bytes(4096))
        if address >= 0x9000:
            with pytest.raises(board.WriteNotAllowed):
                device.restore_boot_sector(address, bytes(4096))
    for address, size in ((0x1000, 100), (0x1001, 4096), (-4096, 4096), (0, 0x9000)):
        with pytest.raises(board.WriteNotAllowed):
            device.restore_boot_sector(address, bytes(size))
    with pytest.raises(board.WriteNotAllowed):  # a chip that no profile has
        board.EsptoolFlash(None, None).write(0x10000, bytes(4096))
    assert not calls


def test_nothing_else_writes_flash():
    """board.py is the only module that reaches a writing function of esptool, in one place."""
    import pathlib
    folder = pathlib.Path(board.__file__).parent
    for path in folder.glob("*.py"):
        text = path.read_text()
        for word in ("write_flash(self.esp", "erase_flash", "erase_region", "flash_begin", "flash_defl"):
            wanted = 1 if path.name == "board.py" and word == "write_flash(self.esp" else 0
            assert text.count(word) == wanted, (path.name, word)
        assert path.name == "board.py" or "import esptool" not in text and "from esptool" not in text


def test_no_answer(monkeypatch, capsys):
    """A device that says nothing: LinkError, port released, nothing printed, no path in the message."""
    import os
    import tty
    master, slave = os.openpty()
    tty.setraw(slave)
    path = os.ttyname(slave)
    try:
        with pytest.raises(board.LinkError) as e:
            board.EsptoolFlash.open(path, 115200)
        assert path not in str(e.value)
        port.open_port(path).close()
        with pytest.raises(port.PortError):
            board.EsptoolFlash.open("/dev/does-not-exist", 115200)
    finally:
        os.close(master)
        os.close(slave)
    out = capsys.readouterr()
    assert out.out == out.err == ""


def test_log_is_redacted():
    from esptool.logger import log
    ours = board._capture_esptool()
    assert board._capture_esptool() is ours
    for write in (log.print, log.warn, log.err, log.note, log.warning, log.error):
        write("MAC: 02:00:00:00:12:34 on /dev/ttyACM0")
        assert ours.lines[-1] == "MAC: ...1234 on <port>"


def test_change_of_speed(monkeypatch):
    """With a POSIX rate instead of ours, for macOS."""
    monkeypatch.setattr(board, "SPEEDS", (230400, 115200))
    flash = make_flash(OLD, None, (1, None))
    with FakeLoader(flash) as loader:
        with session(opener(loader), speeds=(230400, 115200)) as b:
            b.install(NEW, image.load(OLD).ncp_version, yes)
            assert b._device.esp._port.baudrate == 230400
        assert loader.bauds == [230400]
