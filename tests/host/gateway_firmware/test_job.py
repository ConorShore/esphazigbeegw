# SPDX-License-Identifier: AGPL-3.0-or-later
"""The guard: results, texts, and what is left behind when it is stopped at any point."""
import json
import re

import bootmodel
import pytest
from fwfakes import MAC, make_esp32_image, make_flash, make_image
from gateway_firmware import feed, flashproc, image, job, port, supervisor
from gateway_firmware.profile import ESP32, S3, record
import sigfakes
from svcfakes import HWADDR, Death, FakeBoard, FakeClock, FakeSupervisor, Points, PointStore, file_source

OLD, NEW, OTHER = make_image("0.1.0"), make_image("0.2.0"), make_image("0.0.9")
SAME = make_image("0.1.0", fill=b"\x12\x34\x56")  # another build with the same version and date
IMAGES = {S3: (OLD, NEW, OTHER), ESP32: tuple(map(make_esp32_image, ("0.1.0", "0.2.0", "0.0.9")))}
on_both_boards = pytest.mark.parametrize("world", [S3, ESP32], indirect=True, ids=lambda p: p.chip)
WHEN = r"\d{1,2} [A-Z][a-z]{2}, \d\d:\d\d"


class World:
    """One Home Assistant host with a board. start() begins a new process on the same /data."""

    def __init__(self, folder, *, flash=None, faults=None, points=None, stored=None, was="started",
                 profile=S3, **zigbee):
        self.folder, self.clock, self.points = folder, FakeClock(), points or Points()
        self.supervisor = FakeSupervisor(self.clock, state=was, points=self.points, **zigbee)
        self.board_profile, (self.old, self.new, self.other) = profile, IMAGES[profile]
        flash = flash(self) if callable(flash) else flash or make_flash(self.old, self.other, (1, None), profile)
        self.board = FakeBoard(flash, self.clock, self.supervisor, faults=faults, points=self.points, profile=profile)
        self.boot = "boot 1"
        if stored and "board" in stored:
            stored = {**stored, "board": {**stored["board"], **record(profile)}}
        if stored and "previous" in stored:
            stored = {**stored, "previous": {**stored["previous"], "sha256": image.load(self.other, profile=profile).sha256}}
        if stored:
            job.Store(folder).update(**stored)
        self.start()

    def start(self, **options):
        self.store = PointStore(self.folder, self.points)
        self.guard = job.Guard(self.store, self.board, self.supervisor, clock=self.clock, boot=self.boot, **options)
        return self.guard

    def run(self, op="install", data=None, source=None):
        if source is None and op in ("install", "rehearse"):
            source = file_source(self.folder / "new.bin", data or self.new)
        assert self.guard.claim()
        self.guard.run(op, source)
        assert not self.guard.busy and self.guard.percent is None
        return self.guard.result_text

    def come_back(self):
        """What the service does at its start."""
        self.start()
        if self.guard.journal or self.store.get("unverified"):
            self.guard.recover()
        else:
            self.guard.read_at_start()
        if self.guard.journal or self.store.get("start_zigbee"):
            assert self.guard.claim()
            self.guard.resume()
        assert not self.guard.journal

    def slots(self):
        """Versions of the images in both slots."""
        return [image.load(self.board.flash_data[at:at + 0x20000], profile=self.board.profile).version
                for at in self.board.profile.slots]

    def check(self, was="started", dead=None):
        """Zigbee is as before, the board runs a firmware that works, the books are closed. dead: the firmware
        that was dead before may still be there."""
        assert (self.supervisor.state in supervisor.RUNNING) == (was in supervisor.RUNNING)
        assert self.store.get("journal") is None and not self.store.get("start_zigbee")
        assert not self.store.get("unverified")
        assert self.board.works or self.board.version == dead, self.board.version
        assert bootmodel.boot(bytearray(self.board.flash_data), self.board.chip) == self.board.slot
        reading = self.store.get("reading")
        if reading:
            assert reading["version"] == self.board.version


@pytest.fixture
def world(tmp_path, request):
    """Makes a World; with @on_both_boards for each board in turn."""
    made, profile = [], getattr(request, "param", S3)

    def make(**options):
        folder = tmp_path / str(len(made))
        folder.mkdir()
        made.append(World(folder, **{"profile": profile, **options}))
        return made[-1]
    yield make
    for w in made:
        w.clock.close()


# ---- results -------------------------------------------------------------------------------------------

def test_install(world):
    w = world()
    text = w.run()
    assert re.fullmatch(rf"Updated to 0\.2\.0 on {WHEN}\. Zigbee is running again\.", text)
    w.check()
    assert w.board.version == "0.2.0" and w.supervisor.calls == ["stop", "start"]
    assert w.store.stages == ["preparing", "preparing", "stopping", "stopped", "board,previous,reading", "stopped",
                              "loader", "writing", "writing", "switching", "verifying", "starting",
                              "journal,start_zigbee,result"]
    assert w.store.get("board") == {"hwaddr": HWADDR, "mac": MAC}
    assert w.store.get("previous") == {"slot": 0, "version": "0.1.0", "sha256": image.load(OLD).sha256}
    assert w.board.requests[0]["bound_mac"] == MAC


def test_the_journal_is_written_before_every_step(world):
    """What is on disk at the moment something outside changes."""
    w = world()
    seen = []

    def disk():
        return json.loads((w.folder / "state.json").read_text())

    def look(name):
        stored = disk()
        seen.append((name, (stored.get("journal") or {}).get("stage"), stored.get("start_zigbee")))
    for target, names in ((w.supervisor, ("stop", "start")), (w.board, ("flash",))):
        for name in names:
            def wrapped(*args, _real=getattr(target, name), _name=name, **options):  # noqa: B008  bound now on purpose
                look(_name)
                if _name == "flash":
                    options["on_switch"] = lambda record, real=options["on_switch"]: (real(record), look("go"))[0]
                return _real(*args, **options)
            setattr(target, name, wrapped)
    w.run()
    assert seen == [("stop", "stopping", True), ("flash", "loader", True), ("go", "switching", True),
                    ("start", "starting", True)]


def test_not_running_before(world):
    w = world(was="stopped")
    assert re.fullmatch(rf"Updated to 0\.2\.0 on {WHEN}\.", w.run())
    w.check("stopped")
    assert w.supervisor.calls == []


@pytest.mark.parametrize("op, pattern", [
    ("read", rf"The board runs firmware 0\.1\.0, read on {WHEN}\. Zigbee is running again\."),
    ("probe", rf"The connection test passed with firmware 0\.1\.0 on {WHEN}\. Zigbee is running again\."),
    ("rehearse", rf"The rehearsal with 0\.2\.0 passed\. 0\.1\.0 keeps running\. Finished on {WHEN}\. Zigbee .*")])
def test_other_jobs(world, op, pattern):
    previous = {"slot": 1, "version": "0.0.9", "sha256": image.load(OTHER).sha256}
    w = world(stored={"previous": previous, "board": {"hwaddr": HWADDR, "mac": MAC}})
    before = bytes(w.board.flash_data)
    assert re.fullmatch(pattern, w.run(op))
    w.check()
    assert w.board.version == "0.1.0"
    assert (bytes(w.board.flash_data) == before) == (op != "rehearse")
    assert w.store.get("previous") == (None if op == "rehearse" else previous)


def test_return_and_back_again(world):
    w = world()
    assert w.run("return") == "There is no earlier firmware on the board to return to."
    assert w.supervisor.calls == []
    w.run()
    assert re.fullmatch(rf"Returned to 0\.1\.0 on {WHEN}\. Zigbee is running again\.", w.run("return"))
    w.check()
    assert w.board.version == "0.1.0" and w.store.get("previous")["version"] == "0.2.0"
    w.run("return")
    assert w.board.version == "0.2.0"
    w.run("rehearse")
    assert w.run("return") == job.NO_PREVIOUS


@pytest.mark.parametrize("fault", ["mute", "wrong", "scan"])
@pytest.mark.parametrize("was", ["started", "stopped"])
def test_bad_firmware_is_switched_back(world, fault, was):
    w = world(faults={"0.2.0": fault}, was=was)
    assert w.run() == "0.2.0 did not start correctly, so 0.1.0 was restored. Please report this."
    w.check(was)
    assert w.board.version == "0.1.0"


def test_heal_first(world):
    """The running firmware is dead and the other slot is good: it must not be overwritten."""
    w = world(faults={"0.1.0": "mute"})
    text = w.run()
    assert text.startswith("Updated to 0.2.0 on")
    w.check()
    assert [r["heal"] for r in w.board.requests] == [True, False]
    assert w.board.slot == 0 and w.store.get("previous")["version"] == "0.0.9"


def test_heal_fails_and_the_new_firmware_works(world):
    w = world(faults={"0.1.0": "mute", "0.0.9": "mute"})
    assert w.run().startswith("Updated to 0.2.0 on")
    w.check()
    assert [r["op"] for r in w.board.requests] == ["install", "switch_back", "install"]
    assert w.board.requests[2]["answered"] is None and w.board.slot == 1
    # Seen on the board: the dead firmware in the other slot was offered as the one to return to
    assert w.store.get("previous") is None and w.run("return") == job.NO_PREVIOUS


def test_return_from_a_dead_firmware_does_not_offer_it_again(world):
    previous = {"slot": 1, "version": "0.0.9", "sha256": image.load(OTHER).sha256}
    w = world(faults={"0.1.0": "mute"}, stored={"previous": previous, "board": {"hwaddr": HWADDR, "mac": MAC}})
    assert w.run("return").startswith("Returned to 0.0.9 on")
    w.check()
    assert w.board.version == "0.0.9" and w.store.get("previous") is None


@pytest.mark.parametrize("new, text", [
    ("mute", "0.2.0 did not start correctly, so 0.0.9 was restored. Please report this."), (None, "Updated to 0.2.0 on")])
def test_healed_firmware_that_only_answers_is_not_overwritten(world, new, text):
    """The running firmware is mute; the other one answers, but fails the test. It is all there is."""
    w = world(faults={"0.1.0": "mute", "0.0.9": "scan", **({"0.2.0": new} if new else {})})
    assert w.run().startswith(text)
    assert w.slots() == ["0.2.0", "0.0.9"] and w.board.version == ("0.0.9" if new else "0.2.0")
    assert [r["op"] for r in w.board.requests] == ["install", "install"] + ["switch_back"] * bool(new)
    assert w.board.requests[1]["answered"] == image.load(OTHER).ncp_version


# ---- the running firmware answers, but fails the test ----

def test_heal_from_a_firmware_that_fails_the_test(world):
    """Seen on the board: a running firmware without a working radio was taken for good, the last good one was
    overwritten and the faulty one was kept as the previous one."""
    w = world(faults={"0.1.0": "scan"})
    assert w.run().startswith("Updated to 0.2.0 on")
    w.check()
    assert w.slots() == ["0.2.0", "0.0.9"] and w.board.slot == 0
    assert [(r["heal"], r["failed"]) for r in w.board.requests] == [(True, True), (False, False)]
    assert w.store.get("previous") == {"slot": 1, "version": "0.0.9", "sha256": image.load(OTHER).sha256}


def test_the_new_firmware_fails_after_healing(world):
    w = world(faults={"0.1.0": "scan", "0.2.0": "scan"})
    assert w.run() == "0.2.0 did not start correctly, so 0.0.9 was restored. Please report this."
    w.check()
    assert w.slots() == ["0.2.0", "0.0.9"] and w.store.get("previous") is None


@pytest.mark.parametrize("other", ["mute", "scan", "wrong"])
@pytest.mark.parametrize("new", [None, "mute"])
def test_no_firmware_on_the_board_passes(world, other, new):
    """The one that ran is kept, as it answers at least, and the new one takes the other slot."""
    w = world(faults={"0.1.0": "scan", "0.0.9": other, **({"0.2.0": new} if new else {})})
    text = w.run()
    assert w.slots() == ["0.1.0", "0.2.0"] and w.store.get("previous") is None
    assert [r["op"] for r in w.board.requests] == ["install", "switch_back", "install"] + ["switch_back"] * bool(new)
    if new:
        assert text == "0.2.0 did not start correctly, so 0.1.0 was restored. Please report this."
        assert w.board.version == "0.1.0"
    else:
        assert text.startswith("Updated to 0.2.0 on") and w.run("return") == job.NO_PREVIOUS
        w.check()


@pytest.mark.parametrize("fault", ["scan", "wrong"])
@pytest.mark.parametrize("other", [None, OTHER[:5000] + b"\0" + OTHER[5001:]])
def test_faulty_firmware_and_nothing_in_the_other_slot(world, fault, other):
    w = world(flash=make_flash(OLD, other, (1, None)), faults={"0.1.0": fault})
    assert w.run().startswith("Updated to 0.2.0 on")
    w.check()
    assert w.slots() == ["0.1.0", "0.2.0"] and len(w.board.requests) == 1 and w.store.get("previous") is None


def test_heal_from_a_firmware_with_another_version_than_its_image(world):
    w = world(faults={"0.1.0": "wrong"})
    assert w.run().startswith("Updated to 0.2.0 on")
    w.check()
    assert w.slots() == ["0.2.0", "0.0.9"] and w.store.get("previous")["version"] == "0.0.9"


def test_return_from_a_firmware_that_fails_the_test(world):
    previous = {"slot": 1, "version": "0.0.9", "sha256": image.load(OTHER).sha256}
    stored = {"previous": previous, "board": {"hwaddr": HWADDR, "mac": MAC}}
    w = world(faults={"0.1.0": "scan"}, stored=stored)
    assert w.run("return").startswith("Returned to 0.0.9 on")
    w.check()
    assert w.store.get("previous") is None
    w = world(faults={"0.0.9": "scan"}, stored=stored)  # and one that fails now is not offered again
    assert w.run("return") == "0.0.9 did not start correctly, so 0.1.0 was restored. Please report this."
    w.check()
    assert w.store.get("previous") is None


def test_one_failed_test_of_the_running_firmware_is_repeated_after_a_reset(world):
    w = world()
    w.board.test_errors = ["restarted"]
    assert w.run().startswith("Updated to 0.2.0 on")
    w.check()
    assert w.board.resets == 1 and w.slots() == ["0.1.0", "0.2.0"]
    assert w.store.get("previous")["version"] == "0.1.0"


def test_running_firmware_dies_during_its_test(world):
    w = world()
    real = w.board.link

    def link(baud):
        if len(w.board.bauds) == 1:
            w.board.faults["0.1.0"] = "mute"
        return real(baud)
    w.board.link = link
    assert w.run().startswith("Updated to 0.2.0 on")
    w.check()
    assert w.slots() == ["0.2.0", "0.0.9"]
    assert [(r["answered"], r["failed"]) for r in w.board.requests] == [
        (None, True), (image.load(OTHER).ncp_version, False)]


@pytest.mark.parametrize("op", ["install", "return"])
@pytest.mark.parametrize("errors, tests, text", [
    ([None] + [port.PortError(2, "missing")] * 1000, [], job.NO_ANSWER),
    ([None] + [port.PortBusy(16, "busy")] * 100, [], "{}another program is using the board. Nothing was changed."),
    ([], ["port", "port"], "{}the connection to the board broke. Nothing was changed.{}"),
    ([], ["wrong_board"], job.DIFFERENT_BOARD)])
def test_port_errors_are_no_verdict_about_the_running_firmware(world, op, errors, tests, text):
    w = world(stored=PREVIOUS)
    before = bytes(w.board.flash_data)
    w.board.link_errors, w.board.test_errors = list(errors), list(tests)
    assert w.run(op) == text.format(job._NOT[op], job.AGAIN if op == "install" else " Try again.")
    w.check()
    assert not w.board.requests and bytes(w.board.flash_data) == before
    assert w.store.get("previous") == PREVIOUS["previous"]


def test_other_jobs_do_not_test_the_running_firmware_first(world):
    for op in ("read", "probe"):  # they write nothing
        w = world()
        w.run(op)
        names = w.points.names
        assert "verify" not in names[:names.index("flash") if "flash" in names else None], op


def test_nothing_answers(world):
    w = world(faults={"0.1.0": "mute", "0.0.9": "mute", "0.2.0": "mute"})
    assert w.run() == job.NO_ANSWER
    assert w.supervisor.state == "started" and w.store.get("reading") is None
    for op in ("read", "probe", "rehearse"):
        assert w.run(op) == job.NO_ANSWER


@pytest.mark.parametrize("code, text", [
    ("no_loader", "Not installed: the board could not be switched to update mode. The old firmware is running."),
    ("link", "Not installed: the board could not be switched to update mode. The old firmware is running."),
    ("write_failed", "Not installed: writing the new firmware failed. The old firmware is running. Press Install "
                     "to try again."),
    ("boot_area_restored", "Not installed: writing the new firmware failed. The old firmware is running. Press "
                           "Install to try again."),
    ("died", "Not installed: writing the new firmware failed. The old firmware is running. Press Install to try "
             "again."),
    ("timeout", "Not installed: writing the new firmware failed. The old firmware is running. Press Install to try "
                "again."),
    ("layout", "This board has a different flash layout. It must be flashed once by cable."),
    ("different_board", 'A different board is plugged in. Press "Read version from board" to accept it.'),
    ("port_busy", "Not installed: another program is using the board. Nothing was changed."),
    ("unrecognised", "Not installed: the board runs firmware that this app does not recognise. Nothing was changed. It "
                     "must be flashed once by cable."),
    ("internal", "Not installed: the board could not be switched to update mode. The old firmware is running."),
    ("boot_area_damaged", job._FAILURES["boot_area"])])
def test_failed_sessions(world, code, text):
    w = world()
    w.board.fail["install"] = [code]
    assert w.run() == text
    w.check()
    assert w.board.version == "0.1.0"


def test_the_child_dies_after_go(world):
    """Whether it has switched is not known: the test of the new firmware decides."""
    w = world()
    w.board.fail["install"] = ["died late"]
    assert w.run().startswith("Updated to 0.2.0 on")
    w.check()
    assert w.store.get("previous")["version"] == "0.1.0"


def test_switch_back_needs_several_attempts(world):
    w = world(faults={"0.2.0": "mute"})
    w.board.fail["switch_back"] = ["switch_failed", "died late"]
    assert "so 0.1.0 was restored" in w.run()
    w.check()
    w = world(faults={"0.2.0": "mute"})
    w.board.fail["switch_back"] = ["switch_failed"] * 3
    assert w.run() == job.NO_ANSWER
    assert w.supervisor.state == "started" and w.store.get("reading") is None


# ---- the port is lost after the switch ----------------------------------------------------------------------

MISSING, BUSY = port.PortError(2, "missing"), port.PortBusy(16, "busy")


def after_the_switch(w, act):
    """Call act() when the session that switches has ended."""
    real = w.board.flash

    def flash(request, **options):
        done = real(request, **options)
        if request["op"] == "install" and done.go_sent:
            act()
        return done
    w.board.flash = flash


@pytest.mark.parametrize("fault, version", [(None, "0.2.0"), ("mute", "0.1.0")])
@pytest.mark.parametrize("error", [MISSING, BUSY])
def test_port_is_away_for_a_moment(world, fault, version, error):
    w = world(faults={"0.2.0": fault} if fault else None)
    after_the_switch(w, lambda: w.board.link_errors.extend([error] * 5))
    assert w.run().startswith("0.2.0 did not start correctly, so 0.1.0 was restored" if fault else "Updated to 0.2.0")
    w.check()
    assert w.board.version == version


@on_both_boards
@pytest.mark.parametrize("fault, version", [(None, "0.2.0"), ("mute", "0.1.0")])
@pytest.mark.parametrize("why", ["missing", "busy"])
@pytest.mark.parametrize("then", ["start", "install", "read", "return"])
def test_the_test_is_made_up_for(world, fault, version, why, then):
    """The port stays away. Whatever happens next, the new firmware is tested before anything else."""
    w = world(faults={"0.2.0": fault} if fault else None)

    def away():
        w.board.plugged = why == "busy"
        w.board.busy_until = w.clock.now + 1000 if why == "busy" else 0
    after_the_switch(w, away)
    assert w.run() == (job.NO_ANSWER if why == "missing" else job._FAILURES["unchecked"])
    assert w.store.get("unverified") and w.store.get("reading") is None and w.store.get("journal") is None
    assert w.supervisor.state in supervisor.RUNNING and not w.store.get("start_zigbee")
    assert w.run("read") == (job.NO_ANSWER if why == "missing" else job._FAILURES["unchecked"])
    assert w.store.get("unverified")["tries"] == 1  # still open
    w.board.plugged, w.board.busy_until = True, 0
    w.board.restart()
    sessions = len(w.board.requests)
    if then == "start":
        w.come_back()
    else:
        w.run(then)
    assert w.guard.result_text.startswith(
        "0.2.0 did not start correctly, so 0.1.0 was restored" if fault else "Updated to 0.2.0")
    w.check()
    assert w.board.version == version
    assert [r["op"] for r in w.board.requests[sessions:]] == (["switch_back"] if fault else [])


@on_both_boards
def test_port_is_lost_during_the_switch_back(world):
    w = world(faults={"0.2.0": "mute"})
    real = w.board.flash

    def flash(request, **options):
        w.board.plugged = request["op"] != "switch_back"
        return real(request, **options)
    w.board.flash = flash
    assert w.run() == job.NO_ANSWER and w.board.version == "0.2.0"
    w.board.flash, w.board.plugged = real, True
    w.come_back()
    w.check()
    assert w.board.version == "0.1.0"


def test_another_board_ends_the_open_test(world):
    w = world(faults={"0.2.0": "mute"})
    after_the_switch(w, lambda: setattr(w.board, "plugged", False))
    w.run()
    w.board.plugged, w.board.hwaddr, w.board.mac = True, "020000fffe000002", "020000000002"
    before = bytes(w.board.flash_data)
    assert w.run() == job.DIFFERENT_BOARD
    assert bytes(w.board.flash_data) == before and not w.store.get("unverified")


def test_boot_area_damaged_by_the_switch_is_told(world):
    """The new firmware runs and passes, but the board would not start again."""
    w = world()
    real = w.board.flash

    def flash(request, **options):
        done = real(request, **options)
        done.fields = {"result": "error", "code": "boot_area_damaged", "reset": True}
        return done
    w.board.flash = flash
    assert w.run() == job._FAILURES["boot_area"]
    assert w.supervisor.state == "started" and w.store.get("reading")["version"] == "0.2.0"


# ---- before the stop --------------------------------------------------------------------------------------

def failing(error):
    def source(_progress):
        raise error
    return source


@pytest.mark.parametrize("error, text", [
    (feed.FeedError("x"), "Not installed: GitHub could not be reached. Nothing was changed. Check the internet "
                          "connection and try again."),
    (image.ImageError("damaged", "x"), "Not installed: the downloaded file is damaged or incomplete. Nothing was "
                                       "changed. Press Install to try again."),
    (image.ImageError("wrong", "x"), "Not installed: this file is not firmware for this gateway. Nothing was "
                                     "changed."),
    (image.ManifestError("wrong", "x"), "Not installed: this file is not firmware for this gateway. Nothing was "
                                        "changed."),
    (image.ManifestError("signature", "x"), 'Not installed: this release has no valid signature of this project. Nothing '
                                            'was changed. Update the "Zigbee Gateway Firmware" app and try again. If that '
                                            "does not help, report it."),
    (RuntimeError("x"), "The update was interrupted. Press Install to try again.")])
def test_refused_before_the_stop(world, error, text):
    w = world()
    assert w.run(source=failing(error)) == text
    w.check()
    assert w.supervisor.calls == [] and w.board.requests == [] and w.board.resets == 0


def test_the_child_refuses_a_file_that_the_signature_does_not_cover(world):
    """The last line of defence: the source of the job is wrong, and nothing is written."""
    w = world()
    before = bytes(w.board.flash_data)
    path, checked, _ = file_source(w.folder / "new.bin", w.new)(lambda _: None)
    text = w.run(source=lambda _: (path, checked, sigfakes.proof_of(checked, w.old)))
    assert text.startswith("Not installed: ") and w.board.flash_data == before and w.board.requests[0]["proof"]["statement"]
    w.check()


@pytest.mark.parametrize("options", [{"network_address": "tcp://bridge:1"}, {"device": "/dev/other"},
                                     {"device": ""}])
def test_settings_differ(world, options):
    w = world(options=options)
    assert w.run() == ("Not installed: the Ziggurat app uses a different serial device than this app. Choose the "
                       "same device in both apps.")
    assert w.supervisor.calls == []


def test_supervisor_silent_or_board_missing(world):
    w = world()
    w.supervisor.down = True
    assert w.run().startswith("Not installed: the Home Assistant Supervisor")
    w.supervisor.down, w.board.plugged = False, False
    assert w.run() == job.NO_ANSWER
    assert w.supervisor.calls == []


def test_speed_of_ziggurat_is_used(world):
    w = world(options={"baudrate": "460800"})
    w.run("read")
    assert set(w.board.bauds) == {460800}


def test_port_busy(world):
    w = world()
    w.board.busy_until = w.clock.now + 10
    assert w.run().startswith("Updated")
    w.board.busy_until = w.clock.now + 1000
    assert w.run(data=OTHER) == "Not installed: another program is using the board. Nothing was changed."


def test_ziggurat_is_started_by_somebody_during_the_job(world):
    w = world(connects=0)
    real = w.board.flash

    def flash(request, **options):
        done = real(request, **options)
        w.supervisor.set("started")
        return done
    w.board.flash = flash
    assert w.run().startswith("Updated to 0.2.0 on")
    w.check()
    assert w.supervisor.calls == ["stop", "stop", "start"]


def test_different_board(world):
    w = world()
    w.run("read")
    w.board.hwaddr, w.board.mac = "020000fffe000002", "020000000002"
    for op in ("install", "probe", "rehearse"):
        assert w.run(op) == job.DIFFERENT_BOARD
    assert w.board.requests == [] and w.supervisor.state == "started"
    assert w.store.get("board")["mac"] == MAC
    assert w.run("read").startswith("The board runs firmware 0.1.0")
    assert w.store.get("board") == {"hwaddr": "020000fffe000002", "mac": "020000000002"}


def test_mute_board_of_somebody_else(world):
    """HWADDR cannot be read, so the chip's MAC must stop the job."""
    w = world(stored={"board": {"hwaddr": HWADDR, "mac": MAC}}, faults={"0.1.0": "mute"})
    w.board.mac = "020000000002"
    before = bytes(w.board.flash_data)
    assert w.run() == job.DIFFERENT_BOARD
    assert bytes(w.board.flash_data) == before


# ---- the Zigbee app ------------------------------------------------------------------------------------------

@pytest.mark.parametrize("stops", [("error",), ("hang",), ("late",)])
def test_stop_fails(world, stops):
    w = world(stops=stops)
    assert w.run() == ("Not installed: the Zigbee app could not be stopped. Nothing was changed. Press Install to "
                       "try again.")
    w.check()
    assert w.board.requests == []


@pytest.mark.parametrize("silent", [1, 10])
def test_nothing_is_stopped_while_its_state_is_unknown(world, silent):
    """One lost answer of the Supervisor must not make us forget that Zigbee has to run again."""
    w = world(stored={"journal": {"op": "read", "stage": "loader"}, "start_zigbee": False})
    real, left = w.supervisor.info, [None] * silent

    def info():
        if left:
            left.pop()
            raise supervisor.SupervisorError("no answer")
        return real()
    w.supervisor.info = info
    w.come_back()
    w.check()
    assert w.supervisor.calls == ["stop", "start"]


def test_the_state_stays_unknown(world):
    w = world()
    real = w.supervisor.info
    asked = []

    def info():
        asked.append(1)
        return real() if len(asked) == 1 else {**real(), "state": "unknown"} if len(asked) < 60 else real()
    w.supervisor.info = info
    assert "could not be stopped" in w.run()
    assert "stop" not in w.supervisor.calls and w.supervisor.state == "started"


def test_slow_calls(world):
    w = world(stops=(30,), starts=(120,))
    begin = w.clock.now
    assert w.run().endswith("Zigbee is running again.")
    w.check()
    assert w.clock.now - begin < 120  # nobody waited for the answer to "start"


def test_start_fails_five_times(world):
    w = world(starts=("error",))
    assert w.run() == ("The firmware is fine, but the Zigbee app did not start. Open Settings, Apps, Ziggurat Zigbee "
                       "Server and press Start.")
    assert w.supervisor.calls.count("start") == 5
    assert w.store.get("start_zigbee") and w.store.get("journal") is None
    w.supervisor.starts = ["ok"]
    assert w.guard.claim()
    w.guard.resume((0,))
    assert re.fullmatch(rf"Updated to 0\.2\.0 on {WHEN}\. Zigbee is running again\.", w.guard.result_text)
    w.check()


def test_a_job_while_the_zigbee_app_is_down_starts_it_too(world):
    w = world(starts=("error",))
    w.run()
    w.supervisor.starts = ["ok"]
    w.run("read")
    w.check()


def test_failure_and_no_start(world):
    w = world(starts=("error",), faults={"0.2.0": "mute"})
    assert w.run() == ("0.2.0 did not start correctly, so 0.1.0 was restored. Please report this. The Zigbee app did "
                       "not start. Open Settings, Apps, Ziggurat Zigbee Server and press Start.")


@pytest.mark.parametrize("starts, attempts", [(("error", "error", "ok"), 3), (("hang", "ok"), 2),
                                              (("dies", "ok"), 2)])
def test_start_works_later(world, starts, attempts):
    w = world(starts=starts)
    assert w.run().endswith("Zigbee is running again.")
    w.check()
    assert w.supervisor.calls.count("start") == attempts


def test_home_assistant_does_not_reconnect(world):
    w = world(connects=None)
    begin = w.clock.now
    assert w.run() == ("Firmware 0.2.0 is installed and the Zigbee app is running, but Home Assistant has not "
                       "reconnected yet. If devices stay unavailable, open Settings, Devices & services, Zigbee Home "
                       "Automation and choose Reload.")
    w.check()
    assert 120 <= w.clock.now - begin < 180


# ---- stopped at every point ------------------------------------------------------------------------------------

BOUND = {"board": {"hwaddr": HWADDR, "mac": MAC}, "reading": {"version": "0.1.0", "at": 0, "connection": None}}
PREVIOUS = {**BOUND, "previous": {"slot": 1, "version": "0.0.9", "sha256": image.load(OTHER).sha256}}
SCENARIOS = {
    "install": ("install", {}),
    "install, not running": ("install", {"was": "stopped"}),
    "install, first": ("install", {"flash": lambda w: make_flash(w.old, profile=w.board_profile)}),
    "install, bad": ("install", {"faults": {"0.2.0": "mute"}}),
    "install, no radio": ("install", {"faults": {"0.2.0": "scan"}}),
    "install, heal": ("install", {"faults": {"0.1.0": "mute"}}),
    "install, heal from no radio": ("install", {"faults": {"0.1.0": "scan"}}),
    "install, heal in vain": ("install", {"faults": {"0.1.0": "scan", "0.0.9": "mute"}}),
    "read": ("read", {}),
    "probe": ("probe", {}),
    "rehearse": ("rehearse", {}),
    "return": ("return", {"stored": PREVIOUS}),
    "return, bad": ("return", {"stored": PREVIOUS, "faults": {"0.0.9": "mute"}}),
}


def points_of(make, name):
    """The names of all points that the undisturbed job passes."""
    op, options = SCENARIOS[name]
    w = make(**options)
    w.run(op)
    assert set(w.store.stages) & set(job.STAGES)
    return w.points.names


@on_both_boards
@pytest.mark.parametrize("name", SCENARIOS)
@pytest.mark.parametrize("how", ["crash", "power failure", "error"])
def test_stopped_at_every_point(world, name, how):
    op, options = SCENARIOS[name]
    was = options.get("was", "started")
    names = points_of(world, name)
    stages = {n.removeprefix("before ").removeprefix("after ") for n in names} & set(job.STAGES)
    assert {"preparing", "stopping", "stopped", "starting"} <= stages
    if "bad" in name:
        assert {"switching", "verifying", "switching_back"} <= stages

    def act(point):
        raise RuntimeError("simulated") if how == "error" else Death(point)
    for at, point in enumerate(names):
        w = world(points=Points(at, act), **options)
        try:
            w.run(op)
            died = False
        except Death:
            died = True
        assert died == (how != "error"), point
        if died:
            if how == "power failure":
                w.boot = "boot 2"
                w.board.restart()
                w.supervisor.set("stopped")
            w.come_back()
            if how == "power failure" and was == "started" and w.supervisor.state == "stopped":
                w.supervisor.start()  # the Supervisor starts it at boot, whatever we do
        elif w.store.get("journal") or w.store.get("start_zigbee"):  # the error hit the very end
            w.come_back()
        w.check(was, "0.1.0" if "heal" in name else None)
        assert w.board.version in ("0.1.0", "0.2.0", "0.0.9"), point
        if name in ("read", "probe", "rehearse"):
            assert w.board.version == "0.1.0", point
        text = w.guard.result_text
        assert len(text) <= 255 and (text or point.endswith("preparing")), point
        if "heal" in name:  # the firmware that was not dead is still there, the other one is not offered
            assert name.endswith("in vain") or w.board.flash_data[w.board.profile.slots[1]:][:len(w.other)] == w.other, point
            assert (w.store.get("previous") or {}).get("version") != "0.1.0", point
            assert "did not start correctly" not in text, point
        w.clock.close()


@on_both_boards
@pytest.mark.parametrize("name", SCENARIOS)
def test_sigterm_at_every_point(world, name):
    op, options = SCENARIOS[name]
    was = options.get("was", "started")
    names = points_of(world, name)
    for at, point in enumerate(names):
        when = []

        def act(_point):
            when.append(w.clock.now)
            w.guard.terminate()
        w = world(points=Points(at, act), **options)
        w.run(op)
        assert when and w.clock.now - when[0] < 170, point  # timeout-kill
        assert not w.guard.claim()
        if "heal" in name and w.store.get("unverified"):  # one failure and no time for a second test
            assert w.board.version == "0.0.9", point
            assert w.supervisor.state in supervisor.RUNNING and not w.store.get("start_zigbee")
            assert w.slots() == ["0.1.0", "0.0.9"], point
            w.come_back()
        w.check(was, "0.1.0" if "heal" in name else None)
        if "identity" in names and at <= names.index("identity"):
            assert not w.board.requests, point  # nothing new is begun
        if "switching" not in w.store.stages and "heal" not in name:
            assert w.board.version == "0.1.0"
        w.clock.close()


@on_both_boards
@pytest.mark.parametrize("name, hangs", [("install", ["install"]), ("install, bad", ["install"]),
                                         ("install, bad", ["switch_back"]), ("install, bad", ["switch_back"] * 3),
                                         ("install, heal", ["install"]), ("install, heal from no radio", ["install"]),
                                         ("install, heal in vain", ["install", "switch_back"]), ("return, bad", ["return", "switch_back"])])
@pytest.mark.parametrize("connects", [0, None])
def test_sigterm_while_a_session_hangs_after_go(world, name, hangs, connects):
    """s6 ends the process after 170 s: until then Zigbee must be on its way, and nothing forgotten."""
    op, options = SCENARIOS[name]
    points = [n for n in points_of(world, name) if n.startswith("child switching")]
    checked = 0
    for at in range(len(points)):
        when, seen = [], []

        def act(point):
            if point.startswith("child switching"):
                seen.append(point)
                if len(seen) == at + 1:
                    when.append(w.clock.now)
                    w.guard.terminate()
        w = world(connects=connects, **options)
        w.board.points = act
        w.board.session_time = 12
        for hang in hangs:
            w.board.fail.setdefault(hang, []).append("hang")
        w.run(op)
        if not when:  # the session hung before it came to this point
            w.clock.close()
            continue
        checked += 1
        assert w.clock.now - when[0] <= 155
        assert w.supervisor.state in supervisor.RUNNING and not w.store.get("start_zigbee")
        if not w.board.works:
            assert w.store.get("unverified") or "heal" in name
        w.board.fail.clear()
        w.board.points = lambda _name: None
        w.come_back()
        w.check(dead="0.1.0" if "heal" in name else None)
        w.clock.close()
    assert checked


@on_both_boards
def test_sigterm_and_the_zigbee_app_does_not_start(world):
    w = world(starts=("error",), faults={"0.2.0": "mute"})
    w.board.fail["install"] = ["hang"]
    when = []

    def act(point):
        if point == "child switching" and not when:
            when.append(w.clock.now)
            w.guard.terminate()
    w.board.points = act
    w.run()
    assert w.clock.now - when[0] <= 155 and w.store.get("start_zigbee")


@on_both_boards
@pytest.mark.parametrize("stage", ["write", "verify"])
def test_sigterm_while_writing(world, stage):
    def act(_point):
        w.guard.terminate()
    names = points_of(world, "install")
    w = world(points=Points(names.index(f"child {stage}"), act))
    assert w.run() == "The update was interrupted. The gateway is running 0.1.0. Press Install to try again."
    w.check()


@on_both_boards
def test_killed_twice(world):
    """The recovery itself is killed at every point, too."""
    names = points_of(world, "install, bad")
    first = max(i for i, n in enumerate(names) if n == "after switching")

    def act(point):
        raise Death(point)
    for extra in range(1, 200):
        w = world(points=Points(first, act), faults={"0.2.0": "mute"})
        with pytest.raises(Death):
            w.run()
        w.points.at = len(w.points.names) + extra - 1
        try:
            w.come_back()
            ended = True
        except Death:
            ended = False
            w.come_back()
        w.check()
        w.clock.close()
        if ended:
            break
    assert extra > 10


# ---- recovery ---------------------------------------------------------------------------------------------------

@on_both_boards
def test_new_firmware_is_kept_after_a_power_failure(world):
    names = points_of(world, "install")
    w = world(points=Points(names.index("before verifying"), lambda _: (_ for _ in ()).throw(Death())))
    with pytest.raises(Death):
        w.run()
    w.board.restart()
    w.come_back()
    assert w.guard.result_text.startswith("Updated to 0.2.0 on")
    assert w.store.get("previous")["version"] == "0.1.0"
    w.check()


def test_same_version_again_is_not_called_an_update_if_unsure(world):
    names = points_of(world, "install")
    w = world(points=Points(names.index("after switching"), lambda _: (_ for _ in ()).throw(Death())))
    with pytest.raises(Death):
        w.run(data=SAME)
    w.come_back()
    assert w.guard.result_text.startswith("The update was interrupted. The gateway is running 0.1.0.")
    w.check()


def test_the_supervisor_gets_time_to_start_ziggurat_after_a_boot(world):
    w = world(stored={"start_zigbee": True, "boot_id": "boot 0"}, was="stopped")
    begin = w.clock.now
    w.come_back()
    w.check()
    assert w.supervisor.calls == ["start"] and w.clock.now - begin >= 90
    w = world(stored={"start_zigbee": True, "boot_id": "boot 1"}, was="stopped")
    begin = w.clock.now
    w.come_back()
    assert w.clock.now - begin < 60


@on_both_boards
def test_recovery_waits_for_the_orphaned_child(world):
    w = world(stored={"journal": {"op": "install", "stage": "writing", "version": "0.2.0"}, "start_zigbee": True,
                      "boot_id": "boot 1"}, was="stopped")
    w.board.busy_until = w.clock.now + 12
    w.come_back()
    assert w.guard.result_text.startswith("The update was interrupted. The gateway is running 0.1.0.")


@on_both_boards
def test_ziggurat_runs_although_the_board_is_unfinished(world):
    names = points_of(world, "install, bad")
    w = world(points=Points(names.index("before verifying"), lambda _: (_ for _ in ()).throw(Death())),
              faults={"0.2.0": "mute"}, connects=0)
    with pytest.raises(Death):
        w.run()
    w.supervisor.set("started")
    w.come_back()
    w.check()
    assert w.board.version == "0.1.0"


def test_journal_cannot_be_written(world, monkeypatch):
    """Disk full. Before the switch the job ends, after it the job goes on without a journal."""
    for stage in ("stopping", "loader", "switching", "verifying"):
        w = world()
        real = w.store._write

        def write(text, w=w, real=real, stage=stage):
            if (json.loads(text).get("journal") or {}).get("stage") == stage or w.full:
                w.full = True
                raise OSError(28, "No space left on device")
            real(text)
        w.full = False
        w.store._write = write
        text = w.run()
        w.check()
        assert w.board.version == ("0.2.0" if stage == "verifying" else "0.1.0"), stage
        assert ("Updated" in text) == (stage == "verifying")


@pytest.mark.parametrize("content", ["", "[]", "{", "\xff"])
def test_damaged_state_file(tmp_path, content):
    (tmp_path / "state.json").write_bytes(content.encode("latin-1"))
    store = job.Store(tmp_path)
    assert store.get("journal") is None
    store.update(a=1)
    assert job.Store(tmp_path).get("a") == 1 and (tmp_path / "state.json").stat().st_mode & 0o777 == 0o600


# ---- start of the app ------------------------------------------------------------------------------------------

@pytest.mark.parametrize("state, reads", [("stopped", True), ("error", True), ("started", False), ("startup", False)])
def test_read_at_start(world, state, reads):
    w = world(was=state)
    w.guard.read_at_start()
    assert bool(w.store.get("reading")) == reads and bool(w.board.bauds) == reads
    assert w.supervisor.calls == []


def test_read_at_start_keeps_the_old_value(world):
    w = world(was="stopped", stored=BOUND)
    w.board.busy_until = w.clock.now + 5
    w.guard.read_at_start()
    w.board.busy_until, w.board.faults = 0, {"0.1.0": "mute"}
    begin = w.clock.now
    w.guard.read_at_start()
    assert w.clock.now - begin <= 8
    w.board.plugged = False
    w.guard.read_at_start()
    w.supervisor.down = True
    w.guard.read_at_start()
    assert w.store.get("reading") == BOUND["reading"]


def test_read_at_start_does_not_accept_another_board(world):
    w = world(was="stopped", stored=BOUND)
    w.board.hwaddr = "020000fffe000002"
    w.guard.read_at_start()
    assert w.guard.result_text == job.DIFFERENT_BOARD and w.store.get("reading") == BOUND["reading"]
    w.board.hwaddr = HWADDR
    w.guard.read_at_start()
    assert w.guard.result_text == ""


# ---- command line use --------------------------------------------------------------------------------------------

def test_without_supervisor_any_board_is_taken(world):
    w = world(stored=PREVIOUS)
    w.supervisor = w.board.supervisor = None
    w.start(accept_board=True)
    w.board.hwaddr, w.board.mac = "020000fffe000002", "020000000002"
    assert re.fullmatch(rf"Updated to 0\.2\.0 on {WHEN}\.", w.run())
    assert w.store.get("board")["mac"] == "020000000002"


def test_stop_at_ends_the_process(world):
    class Exit(BaseException):
        pass

    def die(status):
        assert status == flashproc.STOPPED
        raise Exit
    for stage in job.STAGES:
        w = world(faults={"0.2.0": "mute"})
        w.start(stop_at=stage, die=die)
        w.board.supervisor = w.supervisor
        with pytest.raises(Exit):
            if stage in ("switching", "switching_back"):  # stages of the child as well: it ends by itself
                w.board.flash = lambda request, stage=stage, **_: (
                    flashproc.Result({}, returncode=70) if request["stop_at"] == stage else None)
            w.run()


# ---- texts ----------------------------------------------------------------------------------------------------------

def test_every_text_fits_and_names_no_gap():
    for op in job.OPS:
        for kind in ("ok", "interrupted", "switched_back", *job._FAILURES):
            for zigbee in ("off", "running", "started", "down"):
                text = job.render({"op": op, "kind": kind, "version": "10.20.30-rc.123", "running": "10.20.30-rc.122",
                                   "at": 0, "zigbee": zigbee})
                assert 0 < len(text) <= 255 and "None" not in text and "{" not in text
                if op != "install" and kind not in ("no_answer", "not_restored"):
                    assert "Install" not in text


def test_texts_of_the_specification():
    def text(kind, version="0.3.0"):
        return job.render({"op": "install", "kind": kind, "version": version, "running": "0.1.0", "at": 0})
    assert text("newer_app") == 'Version 0.3.0 needs a newer "Zigbee Gateway Firmware" app. Update that app first.'
    assert text("cable") == "Version 0.3.0 must be installed once by cable from a computer. See the release page."
    assert text("no_answer") == "The board does not answer. Unplug it, plug it in again and press Install."


def test_cut():
    assert job.cut("a" * 255) == "a" * 255
    text = job.cut("word " * 60)
    assert len(text) <= 255 and text.endswith("word...")
