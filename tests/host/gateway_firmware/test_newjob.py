# SPDX-License-Identifier: AGPL-3.0-or-later
"""The job "Install on a new board" as a whole: in the guard, in the service and from the command line."""
import dataclasses
import json
import re

import pytest
from conftest import ROOT
from fwfakes import MAC, make_image
from gateway_firmware import __main__ as cli
from gateway_firmware import board as boards
from gateway_firmware import factory, feed, flashproc, image, job, mqtt, newjob, newproc, port, service, signature
from gateway_firmware.profile import ESP32, S3
from newfakes import CONTENTS, NewFakeBoard, add_to_github, files_of, flash_with, make_release, package, rom_boot
from svcfakes import HWADDR, Death, FakeClock, FakeSupervisor, Points, PointStore
from test_feed import SERVER, Setup
from test_mqtt import FakeClient

GOOD = package().flash()
MODEL = "Waveshare ESP32-S3-LCD-1.28"
WHEN = r"\d{1,2} \w{3}, \d\d:\d\d"
DONE = (rf'Firmware 0\.2\.0 is installed on the new board \.\.\.0001 and passed the check on {WHEN}\. Next: set "New '
        r'board" back to "none", then install or start the Zigbee app\.')
APP = ROOT / "host/gateway_firmware"
INSTALL, ERASE = "homeassistant/button/esphazigbeegw_new_board/config", "homeassistant/button/esphazigbeegw_erase_board/config"


def proof_of_the_release():
    """What a child process has to get for a signed 0.2.0, whoever has asked for the installation."""
    files = files_of("0.2.0")
    return {"statement": files[signature.STATEMENT].decode(), "signature": files[signature.SIGNATURE].decode()}


def installed(board):
    """The new firmware runs, and besides it the flash holds only what the boot loader itself writes at its first start."""
    flash = bytearray(board.flash_data)
    flash[0xD000:0xF000] = b"\xff" * 0x2000
    return flash == GOOD and board.version == "0.2.0"


class World:
    """The guard with a board of the given contents. The Zigbee app is not installed, as for a new user."""

    def __init__(self, folder, contents="blank", *, points=None, stop_at=None, chosen=S3, state=None, supervisor=True,
                 stored=None, **options):
        self.folder, self.clock = folder, FakeClock()
        self.points = points or Points()
        self.supervisor = FakeSupervisor(self.clock, state=state or "stopped", points=self.points) if supervisor else None
        if self.supervisor:
            self.supervisor.installed = state is not None
        self.board = NewFakeBoard(flash_with(contents), self.clock, self.supervisor, points=self.points, **options)
        self.start, self.chosen, self.stop_at = bytes(self.board.flash_data), chosen, stop_at
        (folder / "release").mkdir()
        for name, data in files_of("0.2.0").items():
            (folder / "release" / name).write_bytes(data)
        if stored:
            job.Store(folder).update(**stored)
        self.new_process()

    def new_process(self):
        self.store = PointStore(self.folder, self.points)
        self.guard = newjob.Guard(self.store, self.board, self.supervisor, clock=self.clock, boot="b",
                                  new_board=self.chosen, stop_at=self.stop_at, die=self._die)

    @staticmethod
    def _die(status):
        assert status == flashproc.STOPPED
        raise Death

    def source(self, progress):
        progress(0.5)
        return factory.load(self.folder / "release", S3)

    def run(self, token=None, **options):
        assert self.guard.claim()
        self.guard.run_new(options.pop("source", self.source), token, **options)
        assert not self.guard.busy and not self.guard.journal and not self.store.get("start_zigbee")
        assert self.supervisor is None or not self.supervisor.calls  # it never starts or stops anything
        return self.guard.result_text

    @property
    def token(self):
        return self.guard.pending.token

    def unchanged(self):
        return self.board.flash_data == self.start and not self.board.in_loader

    def restart(self):
        """The app after a crash."""
        self.stop_at = None
        self.points.at = None
        self.new_process()
        self.guard.recover()
        assert self.guard.claim(last=True)
        self.guard.resume()
        return self.guard.result_text


@pytest.fixture
def world(tmp_path):
    made = []

    def make(*arguments, **options):
        folder = tmp_path / str(len(made))
        folder.mkdir()
        made.append(World(folder, *arguments, **options))
        return made[-1]
    yield make
    for w in made:
        w.clock.close()


# ---- the way it should go ----------------------------------------------------------------------------------------------

def test_blank_board(world):
    w = world()
    assert re.fullmatch(DONE, w.run())
    assert installed(w.board) and len(w.board.new_requests) == 1 and not w.board.requests
    assert w.board.new_timeouts == [newjob.NEW_LIMIT]
    assert w.store.get("board") == {"hwaddr": HWADDR, "mac": MAC} and w.store.get("previous") is None
    assert w.store.get("reading")["version"] == "0.2.0"
    assert w.store.stages == ["preparing", "preparing", "asking", "examining", "erasing", "testing", "starting",
                              "journal,start_zigbee,result"]
    assert set(newjob.STAGES) == {s for s in w.store.stages if "," not in s}


@pytest.mark.parametrize("contents, words", [
    ("no_loader", "data but no firmware that can start, as after an unfinished installation"),
    ("other", "other firmware (factory_demo 1.0)"), ("unknown", "unknown contents")])
def test_board_with_something_on_it(world, contents, words):
    w = world(contents)
    text = w.run()
    assert text == (f"Nothing was changed. The board ...0001 holds {words}. Installing 0.2.0 erases all of it for good. "
                    'To go on, press "Erase board ...0001" within 10 minutes.')
    assert w.unchanged() and w.guard.pending.label == "Erase board ...0001 and install 0.2.0"
    assert MAC not in repr(w.guard.pending) and w.token not in repr(w.guard.pending)
    token = w.token
    assert re.fullmatch(DONE, w.run(token))
    assert installed(w.board) and w.guard.pending is None and not w.guard.may_erase(token)


def test_a_silent_gateway_is_named(world):
    w = world("gateway", faults={"0.1.0": "mute"})
    assert "holds gateway firmware 0.1.0 that does not answer." in w.run() and w.unchanged()


def test_every_text_is_complete(world):
    """And fits into a state of Home Assistant, with the longest names."""
    longest = {"last4": "0001", "model": MODEL, "version": "10.20.30-alpha.1", "running": "10.20.30-alpha.1", "at": 0,
               "what": newjob.describe({"kind": "other", "name": "n" * 24, "version": "v" * 24}),
               "op": "new", "zigbee": "off"}
    w = world()
    w.guard._pending = newjob.Pending("t", MAC, "f", "1", w.clock.monotonic() + 9, w.board.connection())
    assert set(newjob._COMMAND_TEXTS) < set(newjob._TEXTS)
    for w.guard._command_line in (True, False):
        for kind in newjob._TEXTS:
            w.store.update(result={**longest, "kind": kind})
            text = w.guard.result_text
            assert len(text) <= 255 and not text.endswith("...") and "{" not in text and "?" not in text, (kind, len(text))
            for word in ("Install on a new board", "Erase board", "card", "New board", "Gateway board"):
                assert not w.guard._command_line or word not in text, kind
    w.store.update(result={**longest, "kind": "of another version"})
    assert w.guard.result_text == ""


def test_every_text_is_documented():
    documented = (APP / "DOCS.md").read_text()
    values = {"last4": "0001", "model": MODEL, "version": "0.2.0", "running": "0.1.0", "moment": "29 Dec, 14:05",
              "what": "other firmware (factory_demo 1.0)"}
    for kind, text in newjob._TEXTS.items():
        assert f"`{text.format(**values)}`" in documented, kind
    assert f"`{service.NEW_TEXT.format(newjob.INSTALL, MODEL)}`" in documented
    for kind in CONTENTS[1:]:
        assert newjob.describe({"kind": kind, "name": "factory_demo", "version": "1.0" if kind == "other" else "0.1.0"}) \
            in documented, kind


# ---- refusals: nothing is changed, whatever is on the board ---------------------------------------------------------------

def refused(w, words, **options):
    text = w.run(**options)
    assert words in text and w.unchanged(), text
    assert w.guard.pending is None and w.store.get("result")["kind"] != "ok"
    return text


def test_a_gateway_that_answers_is_never_erased(world):
    w = world("gateway")
    assert refused(w, "already runs gateway firmware 0.1.0") and not w.board.new_requests
    assert w.store.get("reading")["version"] == "0.1.0" and w.store.get("board")["hwaddr"] == HWADDR


def test_not_even_with_a_confirmation(world):
    """It was silent when the question was asked, and answers now."""
    w = world("gateway", faults={"0.1.0": "mute"})
    w.run()
    token = w.token
    w.board.faults.clear()
    refused(w, "already runs gateway firmware 0.1.0", token=token)


def test_another_radio_that_answers(world):
    w = world("gateway")
    w.board.answer = "OPENTHREAD/1.0; EFR32; Jan 1 2025"
    refused(w, "answers as a radio with other firmware")
    assert w.store.get("board") is None and not w.board.new_requests


@pytest.mark.parametrize("identity", [{"flash_size": 8 << 20}, {"chip": "ESP32-C6"}, {"protected": True},
                                      {"chip": "ESP32", "flash_size": 4 << 20}])
def test_wrong_chip_or_flash_size(world, identity):
    w = world()
    w.board.identity = dataclasses.replace(boards.Identity("ESP32-S3", 2, 103, S3.flash_size, MAC, False), **identity)
    refused(w, "this is not a Waveshare ESP32-S3-LCD-1.28")


def test_wrong_usb_device_is_not_touched(world):
    w = world()
    w.board.usb = "1cf1:0030"
    refused(w, "has another USB bridge. It was not touched")
    assert not w.board.bauds and not w.board.resets and not w.board.new_requests
    refused(w, "has another USB bridge", source=lambda _progress: pytest.fail("downloaded"))
    refused(w, "has another USB bridge", examine=True)
    assert not w.board.bauds and not w.board.resets and not w.board.new_requests
    w.board.usb = ""  # cannot be told: the chip still has to fit
    assert re.fullmatch(DONE, w.run())


def test_held_by_another_program(world):
    w = world()
    w.board.busy_until = w.clock.now + 1e6
    refused(w, "another program is using the board")
    assert not w.board.resets
    refused(w, "another program is using the board", source=lambda _progress: pytest.fail("downloaded"))
    refused(w, "another program is using the board", examine=True)
    assert not w.board.resets and not w.board.new_requests
    w = world()  # it comes while the board is being asked
    w.board.link_errors = [port.PortBusy(16, "busy")] * 100
    refused(w, "another program is using the board")
    w = world()
    w.board.new_fail = ["port_busy"]
    refused(w, "another program is using the board")


@pytest.mark.parametrize("connects", [None, 20])
def test_the_zigbee_app_uses_the_device(world, connects):
    """Also if it has not opened it yet. It is never stopped."""
    w = world(state="started")
    w.supervisor.connects = connects
    refused(w, "the Zigbee app uses this device. Stop it first")
    refused(w, "the Zigbee app uses this device. Stop it first", source=lambda _progress: pytest.fail("downloaded"))
    refused(w, "the Zigbee app uses this device. Stop it first", examine=True)
    assert not w.board.bauds and not w.board.resets


def test_the_zigbee_app_is_started_during_the_download(world):
    w = world(state="stopped")

    def source(progress):
        w.supervisor.set("started")
        return w.source(progress)
    refused(w, "the Zigbee app uses this device", source=source)


def test_the_zigbee_app_is_started_while_the_board_is_asked(world, monkeypatch):
    """It has the port then. The other jobs would stop it."""
    w = world(state="stopped")
    first_answer = w.guard._first_answer

    def asking():
        w.supervisor.connects = 0
        w.supervisor.set("started")
        return first_answer()
    monkeypatch.setattr(w.guard, "_first_answer", asking)
    refused(w, "another program is using the board")
    assert w.supervisor.calls == [] and w.supervisor.state == "started" and not w.board.new_requests


@pytest.mark.parametrize("options", [{"device": "/dev/other"}, {"network_address": "host:1"}, {"device": None}])
def test_the_zigbee_app_with_another_device(world, options):
    w = world(state="started")
    w.supervisor.connects = None
    w.supervisor.options.update(options)
    assert re.fullmatch(DONE, w.run()) and w.supervisor.state == "started"


def test_no_answer_from_the_supervisor(world):
    w = world(state="stopped")
    w.supervisor.down = True
    refused(w, "Supervisor gave no usable answer")
    w = world(state="started")
    w.supervisor.info = lambda: {"state": "started"}
    refused(w, "the Zigbee app uses this device")


def test_an_earlier_job_has_not_started_the_zigbee_app(world):
    w = world(state="stopped", stored={"start_zigbee": True, "boot_id": "b"})
    assert w.guard.claim()
    w.guard.run_new(w.source)
    assert "has not been started again since an earlier job" in w.guard.result_text and w.unchanged()
    assert w.supervisor.calls == ["start"]  # which that job still owed


def test_no_board(world):
    w = world()
    w.board.plugged = False
    refused(w, "the board is not connected")


@pytest.mark.parametrize("chosen", [None, ESP32])
def test_only_a_released_board_that_was_chosen(world, chosen):
    w = world(chosen=chosen)
    refused(w, "this app has no firmware for that board")
    assert not w.board.bauds


def test_problems_with_the_release(world):
    def failing(error):
        def source(_progress):
            raise error
        return source
    for error, words in ((feed.FeedError("x"), "GitHub could not be reached"),
                         (image.ImageError("damaged", "x"), "damaged or incomplete"),
                         (image.ImageError("wrong", "x"), "not for this board"),
                         (image.ManifestError("invalid", "x"), "damaged or incomplete"),
                         (image.ManifestError("wrong", "x"), "not for this board"),
                         (image.ManifestError("newer_app", "x"), "needs a newer"),
                         (image.ManifestError("cable", "x"), "by cable"),
                         (image.ManifestError("signature", "x"), "the newest release has no valid signature of this "
                                                                 "project. Nothing was changed."),
                         (image.ManifestError("no_release", "x"), "no release for this board")):
        w = world()
        refused(w, words, source=failing(error))
        assert not w.board.bauds and not w.board.new_requests


def test_a_package_that_changes_after_the_check(world):
    w = world()

    def source(progress):
        release = w.source(progress)
        release.path.write_bytes(release.path.read_bytes()[:-1])
        return release
    refused(w, "could not be examined", source=source)


def test_the_child_refuses_a_package_that_the_signature_does_not_cover(world):
    """The last line of defence: the source of the job is wrong, and nothing is written."""
    other = make_release(app=make_image("0.2.0", fill=b"other"))
    w = world()

    def source(progress):
        return dataclasses.replace(w.source(progress), proof=signature.Proof(other[signature.STATEMENT], other[signature.SIGNATURE]))
    refused(w, "could not be examined", source=source)
    assert [r["proof"]["statement"] for r in w.board.new_requests] == [other[signature.STATEMENT].decode()]


@pytest.mark.parametrize("code, words", [("no_loader", "Hold BOOT"), ("link", "connection to the board broke"),
                                         ("internal", "could not be examined"), ("port", "connection to the board broke")])
def test_sessions_that_fail(world, code, words):
    w = world()
    w.board.new_fail = [code]
    refused(w, words)


def test_a_connection_that_breaks_while_asking(world):
    w = world()
    w.board.link_errors = [port.PortError(6, "gone")] * 1000
    refused(w, "connection to the board broke")


# ---- the confirmation ----------------------------------------------------------------------------------------------------------

def test_a_confirmation_ends(world):
    w = world("other")
    for spoil in (lambda: w.clock.sleep(newjob.CONFIRM_TIME), lambda: setattr(w.board, "number", w.board.number + 1),
                  w.new_process, lambda: (w.guard.claim(), w.guard.run("read"))):
        w.run()
        token = w.token
        assert w.guard.may_erase(token)
        spoil()
        assert w.guard.pending is None and not w.guard.may_erase(token)
        asked = w.run(token)  # asks once more instead
        assert "To go on, press" in asked and w.unchanged() and w.token != token
    w.clock.sleep(newjob.CONFIRM_TIME)
    assert w.guard.result_text == (
        "Nothing was changed. The board ...0001 holds other firmware (factory_demo 1.0). To erase it, press \"Install on a "
        'new board" and then the button that appears.')


@pytest.mark.parametrize("token", ["", "x", "\ud800", "erase"])
def test_wrong_tokens(world, token):
    w = world("other")
    w.run()
    assert not w.guard.may_erase(token)
    assert "To go on, press" in w.run(token) and w.unchanged()


def test_confirmed_for_other_contents_or_another_board(world):
    w = world("other")
    w.run()
    w.board.flash_data[0x100] ^= 1
    w.start = bytes(w.board.flash_data)
    assert "To go on, press" in w.run(w.token) and w.unchanged()
    w.board.mac = "020000000002"
    refused(w, "another board is plugged in", token=w.token)


def test_confirmed_for_another_version(world):
    w = world("other")
    w.run()
    w.guard._pending = dataclasses.replace(w.guard.pending, version="0.1.9")
    assert "To go on, press" in w.run(w.token) and w.unchanged()


def test_a_confirmed_board_that_is_blank_by_now(world):
    w = world("other")
    w.run()
    w.board.flash_data[:] = flash_with("blank")
    assert re.fullmatch(DONE, w.run(w.token))


# ---- interruptions -------------------------------------------------------------------------------------------------------------

UNFINISHED = 'The installation was not finished, and the board does not work. Leave it plugged in and press "Install on a ' \
             'new board" again.'
STOPPED = 'The installation was stopped before anything was changed. Press "Install on a new board" to try again.'


def again(w):
    """The second run, with the question if there is one."""
    text = w.run()
    if w.guard.pending:
        text = w.run(w.token)
    assert re.fullmatch(DONE, text) and installed(w.board), text


@pytest.mark.parametrize("contents", ["blank", "other"])
def test_a_crash_at_every_point(world, contents):
    """The process dies at each place where it touches anything. The next start writes nothing, and a second run always ends
    with a gateway."""
    def begin(points):
        w = world(contents, points=points)
        if contents != "blank":
            w.run()
        points.names.clear()
        return w, w.guard.pending and w.token

    counted = Points()
    w, token = begin(counted)
    w.run(token)
    names = list(counted.names)
    assert len(names) > 30

    def die(_name):
        raise Death
    seen = set()
    for at, name in enumerate(names):
        points = Points()
        w, token = begin(points)
        points.at, points.act = at, die
        with pytest.raises(Death):
            w.run(token)
        before = bytes(w.board.flash_data)
        w.board.in_loader = w.board.in_loader or rom_boot(bytearray(before)) is None
        text = w.restart()
        after = bytes(w.board.flash_data)
        where = f"{contents}, {at}, {name}: {text}"
        assert not w.board.devices or len(w.board.devices) <= (2 if token else 1), where  # no session of the recovery
        assert after == before or installed(w.board), where  # the boot loader of the new firmware fills in the OTA data
        if text in ("", STOPPED) or text.startswith("Nothing was changed."):  # that of the question before
            assert before == w.start, where
        elif text == UNFINISHED:
            assert w.board.version is None, where
        else:
            assert re.fullmatch(DONE, text) and installed(w.board), where
        seen.add(text[:20])
        if not installed(w.board):
            again(w)
    assert len(seen) >= 3


@pytest.mark.parametrize("stage", ["blank", "write", "compare", "boot_loader", "first_sector", "go"])
@pytest.mark.parametrize("contents", ["blank", "other"])
def test_a_session_that_dies_after_the_beginning(world, contents, stage):
    w = world(contents)
    token = None
    if contents != "blank":
        w.run()
        token = w.token
    w.board.new_fail = [("died", stage)]
    w.store.update(previous={"version": "0.0.9"}, reading={"version": "0.1.0", "at": 0, "connection": "c"})
    assert w.run(token) == UNFINISHED
    assert w.store.get("reading") is None and w.store.get("previous") is None
    again(w)


@pytest.mark.parametrize("stage", ["connect", "examine"])
def test_a_session_that_dies_before(world, stage):
    w = world("blank")
    w.board.new_fail = [("died", stage)]
    refused(w, "could not be examined")
    again(w)


def test_told_to_stop(world):
    """SIGTERM ends the job before the first change, and does not afterwards."""
    w = world()
    w.board.new_fail = [("cancel", "examine")]
    assert w.run() == STOPPED and w.unchanged()
    w = world()
    w.guard.terminate()
    assert not w.guard.claim()
    w = world()
    w.board.new_fail = [("cancel", "write")]
    assert re.fullmatch(DONE, w.run()) and installed(w.board)
    w = world(faults={"0.2.0": "mute"})  # there is little time for the test then, but it is not given up
    w.board.new_fail = [("cancel", "write")]
    assert "0.2.0 was written, but could not be checked" in w.run()


def test_told_to_stop_and_out_of_time(world):
    w = world()

    def look(name):
        if name == "child write":
            w.guard.terminate()
            w.clock.now += job.STOP_BOARD + 1
    w.points.at, w.points.act = None, None
    w.board.points = look
    assert w.run() == UNFINISHED
    w.board.points = lambda name: None
    w.new_process()
    again(w)


def test_a_full_disk_at_the_moment_of_the_journal(world, monkeypatch):
    w = world("other")
    w.run()
    token = w.token
    write = w.store._write

    def full(text):
        if '"erasing"' in text:
            raise OSError(28, "full")
        write(text)
    monkeypatch.setattr(w.store, "_write", full)
    assert w.run(token) == STOPPED and w.unchanged()


def test_firmware_that_does_not_pass_the_check(world):
    for fault, words in (("mute", "does not pass the check. Make sure that it is a Waveshare ESP32-S3-LCD-1.28"),
                         ("scan", "does not pass the check"), ("slow", "could not be checked")):
        w = world(faults={"0.2.0": fault})
        text = w.run()
        assert words in text and w.store.get("reading") is None and w.board.flash_data[0x8000:0xC000] == GOOD[0x8000:0xC000]
    w.board.faults.clear()  # as the text says
    assert "already runs gateway firmware 0.2.0" in w.run() and w.store.get("reading")["version"] == "0.2.0"


def test_the_first_test_is_disturbed(world):
    w = world()
    w.board.test_errors = ["lost_requests"]
    assert re.fullmatch(DONE, w.run())
    w = world()
    w.board.test_errors = ["port", "port"]
    assert "could not be checked" in w.run()


@pytest.mark.parametrize("state", [None, "stopped", "started"])
def test_a_board_that_is_silent_since_an_unfinished_installation(world, state):
    """Reading the version finds silence, which is no news: the advice stays the one that helps."""
    w = world(supervisor=state is not None, state=state and "stopped")
    w.board.new_fail = [("died", "write")]
    assert w.run() == UNFINISHED
    if state:
        w.supervisor.set(state)
    for _ in range(2):
        assert w.guard.claim()
        w.guard.run("read")
        assert w.guard.result_text == UNFINISHED and w.store.get("reading") is None
        assert not w.store.get("start_zigbee")
    if state:
        w.supervisor.set("stopped")
        w.supervisor.calls.clear()
    again(w)
    w.board.faults["0.2.0"] = "mute"  # later, and for another reason
    assert w.guard.claim()
    w.guard.run("read")
    assert w.guard.result_text.startswith(job.NO_ANSWER)


def test_faulty_firmware_that_is_silent_later(world):
    w = world(faults={"0.2.0": "mute"}, supervisor=False)
    text = w.run()
    assert "does not pass the check" in text and w.guard.claim()
    w.guard.run("read")
    assert w.guard.result_text == text


def test_the_steps_of_the_session_are_logged(world, caplog):
    caplog.set_level("INFO")
    world().run()
    steps = [r.getMessage()[7:] for r in caplog.records if r.getMessage().startswith("board: ")]
    assert steps == ["connect", "examine", "blank", "write", "compare", "boot loader", "first sector"]


def test_two_errors_in_the_recovery(world, monkeypatch):
    w = world()
    w.board.new_fail = [("died", "write")]
    monkeypatch.setattr(w.guard, "_prove", lambda certain: 1 / 0)
    assert w.run() == UNFINISHED


def test_the_other_jobs_are_as_before(world, tmp_path):
    w = world("gateway", state="started")
    assert w.guard.claim()
    w.guard.run("read")
    assert w.guard.result_text.startswith("The board runs firmware 0.1.0") and w.supervisor.calls == ["stop", "start"]
    w.supervisor.set("started")
    w.store.update(journal={"op": "read", "stage": "stopped"}, start_zigbee=True)
    assert w.restart().startswith("Reading the version was interrupted. The gateway is running 0.1.0.")


# ---- hardware ------------------------------------------------------------------------------------------------------------------

def test_hardware(monkeypatch, tmp_path):
    seen = {}
    monkeypatch.setattr(newjob.flashproc, "run", lambda request, **options: seen.update(request=request, **options))
    h = newjob.Hardware("/dev/x", str(tmp_path))
    h.flash_new({"op": "new"}, timeout=5)
    assert seen == {"request": {"port": "/dev/x", "op": "new"}, "timeout": 5, "command": list(newproc.COMMAND)}
    seen.clear()
    h.flash({"op": "probe"})
    assert seen["request"]["op"] == "probe" and "command" not in seen  # that of the updates
    assert h.usb_id() == ""


def usb_tree(top, name, ids, inner):
    """What /sys looks like for a serial port behind a USB hub, with the kernel's links. inner: the folder of the port below
    the USB interface, which only the drivers of ttyUSB devices make. Not copied from a machine: after the kernel's sources
    and pyserial's list_ports_linux.py."""
    hub = top / "devices/pci0000:00/usb1/1-1"
    device = hub / "1-1.2"
    port = device / "1-1.2:1.0" / inner
    tty = port / "tty" / name
    tty.mkdir(parents=True)
    for folder, vendor, product, number in ((hub.parent, "1d6b", "0002", "1"), (hub, "2109", "3431", "2"),
                                            (device, *ids, "7")):
        for file, text in (("idVendor", vendor), ("idProduct", product), ("devnum", number)):
            (folder / file).write_text(text + "\n")
    (tty / "device").symlink_to(port)
    (top / "dev/char").mkdir(parents=True)
    (top / "dev/char/166:0").symlink_to(tty)
    return top / "dev/char"


@pytest.mark.parametrize("name, ids, inner", [
    ("ttyACM0", ("1A86", "55d3"), ""), ("ttyACM0", ("1a86", "55d4"), ""), ("ttyUSB0", ("10c4", "ea60"), "ttyUSB0"),
    ("ttyUSB0", ("0403", "6001"), "ttyUSB0"), ("ttyUSB0", ("1a86", "7523"), "ttyUSB0")])
def test_the_usb_device_behind_a_port(monkeypatch, tmp_path, name, ids, inner):
    monkeypatch.setattr(newjob.serial_port, "device_number", lambda path: (166, 0))
    h = newjob.Hardware(str(tmp_path))  # any path that exists
    h.sysfs = usb_tree(tmp_path, name, ids, inner)
    assert h.usb_id() == ":".join(ids).lower()
    assert (h.usb_id() == S3.usb) == (ids[1] == "55d3")
    assert h.connection() == "166:0 7"
    (tmp_path / "devices/pci0000:00/usb1/1-1/1-1.2/devnum").write_text("8\n")  # plugged in again
    assert h.connection() == "166:0 8"


def test_a_port_that_is_not_usb(monkeypatch, tmp_path):
    monkeypatch.setattr(newjob.serial_port, "device_number", lambda path: (4, 64))
    h = newjob.Hardware(str(tmp_path))
    h.sysfs = tmp_path / "dev/char"
    assert h.usb_id() == "" and h.connection().startswith("4:64 inode ")  # no such folder, as on macOS
    tty = tmp_path / "devices/platform/serial/tty/ttyS0"
    tty.mkdir(parents=True)
    (tty / "device").symlink_to(tty.parents[1])
    h.sysfs.mkdir(parents=True)
    (h.sysfs / "4:64").symlink_to(tty)
    assert h.usb_id() == "" and h.connection().startswith("4:64 inode ")


# ---- the service -----------------------------------------------------------------------------------------------------------------

class App:
    def __init__(self, folder, contents="blank", chosen=S3):
        self.setup = Setup(folder)
        self.clock, self.store = self.setup.clock, self.setup.store
        add_to_github(self.setup.github, "0.2.0")
        self.supervisor = FakeSupervisor(self.clock, state="stopped")
        self.supervisor.installed = False
        self.supervisor.info = lambda: (_ for _ in ()).throw(service.SupervisorError("App is not installed", 400))
        self.board = NewFakeBoard(flash_with(contents), self.clock, self.supervisor)
        self.start, self.client = bytes(self.board.flash_data), None
        self.new_process(chosen)

    def new_process(self, chosen=S3):
        self.guard = newjob.Guard(self.store, self.board, self.supervisor, clock=self.clock, boot="b", new_board=chosen)
        self.service = service.Service(self.store, self.guard, self.setup.make(), self.supervisor, clock=self.clock,
                                       ready=lambda: None, make_client=self._client, new_board=chosen)
        self.service.start()
        self.steps(1)
        self.client.connect()
        self.steps(1)

    def _client(self, _login):
        self.client = FakeClient()
        return self.client

    def steps(self, seconds):
        for _ in range(int(seconds * 2)):
            self.service.step()
            self.clock.sleep(0.5)

    def press(self, topic):
        """As Home Assistant does: with what was announced."""
        entity = self.client.last(topic)
        self.client.receive(entity["command_topic"], entity["payload_press"])
        self.service.step()
        self.until_idle()

    def until_idle(self):
        for _ in range(400):
            self.steps(1)
            if not self.guard.busy:
                return self.steps(1)
        raise AssertionError("still busy")

    @property
    def status(self):
        return self.client.last("esphazigbeegw/status")


@pytest.fixture
def app(tmp_path):
    made = []

    def make(*arguments, **options):
        made.append(App(tmp_path, *arguments, **options))
        return made[-1]
    yield make
    for a in made:
        a.clock.close()


def test_the_button_installs_on_a_blank_board(app):
    a = app()
    entity = a.client.last(INSTALL)
    assert entity["name"] == "Install on a new board" and entity["payload_press"] == "install:" + S3.board
    assert a.status == ('Press "Install on a new board" to put firmware on a new Waveshare ESP32-S3-LCD-1.28. The '
                        "app can check the chip and the size of its flash, but not which board it is.")
    assert a.client.last(ERASE) == ""
    a.press(INSTALL)
    assert re.fullmatch(DONE, a.status) and installed(a.board) and a.supervisor.calls == []
    assert [r["proof"] for r in a.board.new_requests] == [proof_of_the_release()]
    assert a.client.last("esphazigbeegw/update/state")["installed_version"] == "0.2.0"


def test_the_button_refuses_a_release_without_a_signature(app):
    a = app()
    a.setup.github.pages.pop(SERVER + "fw-v0.2.0/" + signature.SIGNATURE)
    a.press(INSTALL)
    assert a.status == newjob._TEXTS["signature"] and len(a.status) <= 255
    assert a.board.flash_data == a.start and not a.board.new_requests and not a.board.bauds and a.supervisor.calls == []


def test_the_button_that_erases(app):
    a = app("other")
    a.press(INSTALL)
    assert a.board.flash_data == a.start and "To go on, press" in a.status
    entity = a.client.last(ERASE)
    assert entity["name"] == "Erase board ...0001 and install 0.2.0" and 'press "Erase board ...0001"' in a.status
    a.press(ERASE)
    assert re.fullmatch(DONE, a.status) and installed(a.board) and a.client.last(ERASE) == ""
    assert [r["proof"] for r in a.board.new_requests] == [proof_of_the_release()] * 2


def test_the_button_that_erases_goes_away(app):
    a = app("other")
    a.press(INSTALL)
    old = a.client.last(ERASE)
    a.steps(newjob.CONFIRM_TIME)
    assert a.client.last(ERASE) == "" and "and then the button that appears" in a.status
    a.client.receive(old["command_topic"], old["payload_press"])
    a.steps(2)
    assert not a.guard.busy and a.board.flash_data == a.start
    a.press(INSTALL)
    a.new_process()  # a restart of the app starts nothing and forgets the question
    a.steps(5)
    assert a.client.last(ERASE) == "" and not a.guard.busy and a.board.flash_data == a.start


def test_the_button_that_erases_goes_away_with_the_board(app):
    a = app("other")
    a.press(INSTALL)
    old = a.client.last(ERASE)
    a.board.number += 1  # unplugged and plugged in between two looks
    a.steps(2)
    assert a.client.last(ERASE) == "" and "and then the button that appears" in a.status
    a.client.receive(old["command_topic"], old["payload_press"])
    a.steps(2)
    assert not a.guard.busy and a.board.flash_data == a.start
    a.press(INSTALL)
    assert a.client.last(ERASE)["payload_press"] != old["payload_press"]
    a.board.plugged = False
    a.steps(2)
    assert a.client.last(ERASE) == ""


def test_nothing_without_the_option(app):
    """What an earlier run left at the broker is removed, and the commands do nothing."""
    a = app(chosen=None)
    assert not {INSTALL, ERASE} & {t for t, _ in a.client.sent}  # never there: nothing to remove
    a.new_process(S3)
    assert a.client.last(INSTALL)["name"] == "Install on a new board"
    a.new_process(None)
    assert a.client.last(INSTALL) == a.client.last(ERASE) == "" and len(a.client.subscribed) == 7
    for payload in ("install:" + S3.board, "install:none", "install:None", "erase:", "erase:None", "PRESS"):
        a.client.receive(mqtt.NEW_COMMAND, payload)
        a.steps(2)
    assert not a.guard.busy and not a.board.new_requests and a.status == "Version 0.2.0 is available."
    assert a.guard.new_board is None


def test_no_other_command_starts_it(app):
    a = app("other")
    a.press(INSTALL)
    a.board.new_requests.clear()
    for topic, payload in ((mqtt.UPDATE_COMMAND, "install:0.2.0"), *((t, "PRESS") for t in mqtt.BUTTON_TOPICS),
                           (mqtt.NEW_COMMAND, "PRESS"), (mqtt.NEW_COMMAND, "erase"), (mqtt.NEW_COMMAND, "erase:"),
                           (mqtt.NEW_COMMAND, "install:esp32-devkitc-v4"), (mqtt.NEW_COMMAND, "install:0.2.0")):
        a.client.receive(topic, payload)
        a.service.step()
        a.until_idle()
    assert not a.board.new_requests and a.board.flash_data == a.start


# ---- the command line -------------------------------------------------------------------------------------------------------------

COMMAND_DONE = rf"Firmware 0\.2\.0 is installed on the new board \.\.\.0001 and passed the check on {WHEN}\."
COMMAND_UNFINISHED = ("The installation was not finished, and the board does not work. Leave it plugged in and give the "
                      'command "new" again.')
COMMAND_STOPPED = 'The installation was stopped before anything was changed. Give the command "new" to try again.'


@pytest.fixture
def run(tmp_path, monkeypatch, capsys):
    clock = FakeClock()
    monkeypatch.setattr(cli.job, "Clock", lambda: clock)
    monkeypatch.setattr(cli.signal, "signal", lambda *_: None)
    for name, data in files_of("0.2.0").items():
        (tmp_path / name).write_bytes(data)

    def call(board, command, *more):
        monkeypatch.setattr(cli.newjob, "Hardware", lambda path, folder: board)
        monkeypatch.setattr(cli.job, "Hardware", lambda path, folder: board)
        if command in ("new", "examine"):
            more = ("--board", S3.board, *more)
        if command == "new":
            more = ("--release-dir", str(tmp_path), *more)
        status = cli.main([command, "--port", "/dev/x", "--data", str(tmp_path / "state"), *more])
        out = capsys.readouterr()
        assert MAC not in out.out + out.err
        return status, out.out + out.err
    call.clock = clock
    yield call
    clock.close()


def test_command_on_a_blank_board(run):
    board = NewFakeBoard(flash_with("blank"), run.clock)
    status, out = run(board, "examine")
    assert status == 0 and "The board ...0001 is empty. Nothing was changed.\n" in out
    assert board.flash_data == flash_with("blank")
    status, out = run(board, "new")
    assert status == 0 and re.search(COMMAND_DONE + "\n", out) and installed(board)
    assert board.new_requests[-1]["proof"] == proof_of_the_release()
    status, out = run(board, "new", "--erase", "0001")
    assert status == 1 and 'already runs gateway firmware 0.2.0. Nothing was changed. Use the command "update".' in out
    assert installed(board)
    assert run(board, "info")[0] == 0


def test_command_on_a_board_with_something_on_it(run):
    board = NewFakeBoard(flash_with("other"), run.clock)
    status, out = run(board, "examine")
    assert status == 0 and "The board ...0001 holds other firmware (factory_demo 1.0). Nothing was changed." in out
    for more in ((), ("--erase", "0002"), ("--erase", "")):
        status, out = run(board, "new", *more)
        assert status == 1 and "The option --erase 0001 allows that." in out and board.flash_data == flash_with("other")
        assert "was given" not in out and "press" not in out.lower()
    status, out = run(board, "new", "--erase", "0001")
    assert status == 0 and installed(board) and "press" not in out.lower()
    assert re.search(r"Nothing was changed yet\. .*\n--erase 0001 was given: the board is asked once more, then erased\.\n"
                     + COMMAND_DONE, out)


def test_command_with_a_build_of_your_own(run, tmp_path):
    for name in (signature.STATEMENT, signature.SIGNATURE):
        (tmp_path / name).unlink()
    board = NewFakeBoard(flash_with("blank"), run.clock)
    status, out = run(board, "new", "--unsigned")
    assert status == 0 and out.startswith("The signature is not checked (--unsigned).\n") and installed(board)
    assert board.new_requests[0]["proof"] == {"unsigned": True}


def test_command_refuses_before_the_port(run, tmp_path):
    board = NewFakeBoard(flash_with("blank"), run.clock)
    for bad, words in (("esp32-devkitc-v4", "releases do not contain firmware for the ESP32-DevKitC-V4"),
                       ("x", "there is no such board. Known: waveshare-esp32-s3-lcd-1.28")):
        status, out = run(board, "new", "--board", bad)
        assert status == 1 and f"refused: {words}" in out
    good = (tmp_path / signature.SIGNATURE).read_bytes()
    (tmp_path / signature.SIGNATURE).unlink()
    status, out = run(board, "new")
    assert status == 1 and "refused: the release has no esphazigbeegw-release.sig" in out and "not checked" not in out
    (tmp_path / signature.SIGNATURE).write_bytes(good.replace(b"test", b"x"))
    status, out = run(board, "new", "--erase", "0001")
    assert status == 1 and "refused: signed with a key that this app does not list" in out
    (tmp_path / "SHA256SUMS").write_text("x")
    status, out = run(board, "new", "--unsigned")
    assert status == 1 and "refused: SHA256SUMS" in out
    (tmp_path / S3.manifest_file).unlink()
    status, out = run(board, "new")
    assert status == 1 and f"refused: {S3.manifest_file}: No such file" in out
    assert not board.bauds and not board.new_requests


@pytest.mark.parametrize("stage", cli.NEW_STOP_AT)
def test_command_stopped_at_every_stage(run, monkeypatch, stage):
    """The next command, whatever it is, finds out what the board does, and a second run ends well."""
    board, guard = NewFakeBoard(flash_with("blank"), run.clock), newjob.Guard

    def die(status):
        assert status == flashproc.STOPPED
        raise Death
    monkeypatch.setattr(cli.newjob, "Guard", lambda *a, **k: guard(*a, **k, die=die))
    real = board.flash_new

    def flash_new(request, **options):
        where = request.pop("stop_at", None)
        if where:
            board.new_fail = [("died", where)]
        done = real(request, **options)
        if where:
            done.returncode = flashproc.STOPPED
        return done
    board.flash_new = flash_new
    with pytest.raises(Death):
        run(board, "new", "--stop-at", stage)
    status, out = run(board, "info")
    if stage in ("preparing", "asking", "examining", "connect", "examine"):
        assert "Earlier job: " + COMMAND_STOPPED in out and board.flash_data == flash_with("blank")
    elif stage in ("testing", "starting"):
        assert re.search("Earlier job: " + COMMAND_DONE, out) and installed(board)
    else:
        assert "Earlier job: " + COMMAND_UNFINISHED in out and not installed(board) and status == 1
        for _ in range(2):  # the last word, also of the next command, which has no job to finish
            assert status == 1 and COMMAND_UNFINISHED in out and job.NO_ANSWER not in out, out
            status, out = run(board, "info")
    if installed(board):
        assert status == 0
    else:
        status, out = run(board, "new", "--erase", "0001")
        assert status == 0 and installed(board), out


def test_a_recheck_from_an_earlier_update_comes_first(run, tmp_path):
    board = NewFakeBoard(flash_with("gateway"), run.clock)
    (tmp_path / "state").mkdir()
    ncp = image.load(make_image("0.1.0")).ncp_version
    board.busy_until = run.clock.now + 1e6
    job.Store(tmp_path / "state").update(unverified={"op": "install", "version": "0.1.0", "old": None, "switch": {
        "sector": 0, "seq": 1, "from_slot": None, "to_slot": 0, "ncp_version": ncp}})
    status, _ = run(board, "new", "--erase", "0001")
    assert status == 1 and not board.new_requests and board.flash_data == flash_with("gateway")


def test_service_options(tmp_path, monkeypatch, caplog):
    """The option reaches the job, and a value that is not known counts as none."""
    seen = []
    monkeypatch.setattr(cli, "Service", lambda *a, new_board, **k: seen.append((a[1].new_board, new_board)) or 1 / 0)
    for value, wanted in ((None, None), ("none", None), (S3.board, S3), ("esp32-devkitc-v4", None), (7, None), (None, None)):
        options = {} if value is None else {"new_board": value}
        (tmp_path / "options.json").write_text(json.dumps(options))
        with pytest.raises(ZeroDivisionError):
            cli.main(["service", "--fake-supervisor", "http://127.0.0.1:1", "--port", "/dev/x", "--data", str(tmp_path)])
        assert seen.pop() == (wanted, wanted)
