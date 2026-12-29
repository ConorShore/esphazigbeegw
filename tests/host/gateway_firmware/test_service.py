# SPDX-License-Identifier: AGPL-3.0-or-later
"""The app as a whole: fake Supervisor, board, GitHub, MQTT client and clock."""
import re
import threading

import pytest
from fwfakes import make_flash
from gateway_firmware import job, mqtt, service, signature
from svcfakes import HWADDR, Death, FakeBoard, FakeSupervisor
from test_feed import LIST, SERVER, Setup, make_image
from test_job import WHEN
from test_mqtt import FakeClient

INSTALL = "esphazigbeegw/update/command"
NOTE = " Zigbee pauses for about a minute during the update."


class App:
    def __init__(self, folder, *, was="started", stored=None, faults=None, boot="boot 1", releases=("0.2.0",),
                 slot1="0.0.9", **zigbee):
        self.setup = Setup(folder)
        self.clock, self.github, self.store = self.setup.clock, self.setup.github, self.setup.store
        for version in releases:
            self.github.add(version)
        self.supervisor = FakeSupervisor(self.clock, state=was, **zigbee)
        self.board = FakeBoard(make_flash(make_image("0.1.0"), make_image(slot1), (1, None)), self.clock,
                               self.supervisor, faults=faults)
        if stored:
            self.store.update(**stored)
        self.boot, self.client, self.logins, self.ready = boot, None, [], []
        self.new_process()

    def new_process(self):
        self.store = self.setup.store = job.Store(self.setup.folder)
        self.feed = self.setup.make()
        self.guard = job.Guard(self.store, self.board, self.supervisor, clock=self.clock, boot=self.boot)
        self.service = service.Service(self.store, self.guard, self.feed, self.supervisor, clock=self.clock,
                                       ready=lambda: self.ready.append(self.clock.now), make_client=self._client)

    def _client(self, login):
        self.logins.append(login)
        self.client = FakeClient()
        return self.client

    def begin(self):
        self.service.start()
        self.steps(1)
        if self.client:
            self.client.connect()
            self.steps(1)
        return self

    def steps(self, seconds):
        for _ in range(int(seconds * 2)):
            self.service.step()
            self.clock.sleep(0.5)

    def until_idle(self, limit=400):
        for _ in range(limit):
            self.steps(1)
            if not self.guard.busy:
                return self.steps(1)
        raise AssertionError("still busy")

    def press(self, name):
        self.client.receive(f"esphazigbeegw/button/{name}/command", "PRESS")
        self.service.step()

    @property
    def state(self):
        return self.client.last("esphazigbeegw/update/state")

    @property
    def status(self):
        return self.client.last("esphazigbeegw/status")

    @property
    def discovery(self):
        return self.client.last("homeassistant/update/esphazigbeegw_fw/config")


@pytest.fixture
def app(tmp_path):
    made = []

    def make(**options):
        made.append(App(tmp_path, **options))
        return made[-1]
    yield make
    for a in made:
        a.clock.close()


# ---- the card -----------------------------------------------------------------------------------------------

def test_first_start_with_ziggurat_running(app):
    a = app().begin()
    assert a.state == {"installed_version": "not read yet", "latest_version": "0.2.0",
                       "release_summary": "What 0.2.0 brings." + NOTE,
                       "release_url": "https://github.com/ConorShore/esphazigbeegw/releases/tag/fw-v0.2.0",
                       "in_progress": False, "update_percentage": None}
    assert a.discovery["payload_install"] == "install:0.2.0"
    assert a.discovery["device"]["identifiers"] == ["esphazigbeegw_default"]
    assert a.status == "Version 0.2.0 is available."
    assert a.supervisor.calls == [] and a.board.bauds == []


def test_a_release_without_a_signature_on_the_card(app):
    text = ('Not installed: this release has no valid signature of this project. Nothing was changed. Update the "Zigbee '
            'Gateway Firmware" app and try again. If that does not help, report it.')
    a = app()
    place = SERVER + "fw-v0.2.0/" + signature.SIGNATURE
    good = a.github.pages.pop(place)
    a.begin()
    assert a.state["latest_version"] == "0.2.0" and a.state["release_summary"] == text
    a.client.receive(INSTALL, "install:0.2.0")
    a.steps(5)
    a.press("rehearse")
    a.steps(5)
    assert not a.guard.busy and not a.board.requests and a.supervisor.calls == [] and a.board.version == "0.1.0"
    # Signed when it was offered, but not any more when it is loaded
    a.github.pages[place] = good
    a.press("check")
    a.steps(5)
    assert a.state["release_summary"].startswith("What 0.2.0 brings.")
    del a.github.pages[place]
    a.client.receive(INSTALL, "install:0.2.0")
    a.until_idle()
    assert a.status == text and not a.board.requests and a.supervisor.calls == [] and a.board.version == "0.1.0"


def test_install_from_the_card(app):
    a = app().begin()
    a.client.sent.clear()
    begin = a.clock.now
    a.client.receive(INSTALL, "install:0.2.0")
    times, seen = [], 0
    while a.guard.busy or not times:
        a.service.step()
        states = [p for t, p in a.client.sent if t == mqtt.UPDATE_STATE]
        if len(states) > seen:
            times.append(a.clock.now - begin)
            seen = len(states)
            if a.guard.busy:
                assert a.state["in_progress"] is True
        a.clock.sleep(0.5)
    a.service.step()
    assert times[0] == 1 and all(b - a <= 2 for a, b in zip(times, times[1:]))
    import json
    percents = [json.loads(p)["update_percentage"] for t, p in a.client.sent if t == mqtt.UPDATE_STATE][:-1]
    assert percents == sorted(percents) and percents[-1] <= 100
    assert re.fullmatch(rf"Updated to 0\.2\.0 on {WHEN}\. Zigbee is running again\.", a.state["release_summary"])
    assert a.state["in_progress"] is False and a.state["update_percentage"] is None
    assert a.state["installed_version"] == a.state["latest_version"] == "0.2.0"
    assert a.status == a.state["release_summary"]
    # the device keeps the identifier it was first announced with
    assert a.discovery["device"]["identifiers"] == ["esphazigbeegw_default"]
    assert a.discovery["device"]["sw_version"] == "0.2.0"


def test_identifier_from_hwaddr(app):
    a = app(was="stopped").begin()
    assert a.discovery["device"]["identifiers"] == ["esphazigbeegw_" + HWADDR]
    assert a.state["installed_version"] == "0.1.0"


def test_commands_that_do_nothing(app):
    a = app().begin()
    for topic, payload, retain in ((INSTALL, "install:0.2.0", True), (INSTALL, "install:0.1.0", False),
                                   (INSTALL, "install:", False), (INSTALL, "", False), (INSTALL, "PRESS", False),
                                   ("esphazigbeegw/button/read/command", "", False),
                                   ("esphazigbeegw/button/read/command", "PRESS", True)):
        a.client.receive(topic, payload, retain)
        a.steps(2)
    assert a.supervisor.calls == [] and not a.guard.busy
    a.client.receive(INSTALL, "install:0.2.0")
    a.client.receive(INSTALL, "install:0.2.0")  # pressed twice
    a.service.step()
    a.press("read")
    a.until_idle()
    a.client.receive(INSTALL, "install:0.2.0")  # late: this version runs already
    a.steps(5)
    assert a.supervisor.calls == ["stop", "start"] and len(a.board.requests) == 1


def test_downgrade_is_not_offered(app):
    a = app(was="stopped", slot1="0.3.0-dev", releases=["0.2.0"])
    a.store.update(reading={"version": "0.3.0-dev", "at": 0, "connection": None})
    a.supervisor.set("started")
    a.begin()
    assert a.state["latest_version"] == a.state["installed_version"] == "0.3.0-dev"
    assert a.state["release_summary"] == ""
    assert a.state["release_url"] == "https://github.com/ConorShore/esphazigbeegw/releases"
    a.client.receive(INSTALL, "install:0.2.0")
    a.steps(2)
    assert not a.guard.busy and a.supervisor.calls == []


def test_install_before_the_first_reading_does_not_downgrade(app):
    """Seen in Home Assistant: the version was not read yet, and an older one was installed."""
    a = app(releases=("0.0.9",), slot1="0.0.8").begin()
    assert a.state["installed_version"] == "not read yet" and a.state["latest_version"] == "0.0.9"
    a.client.receive(INSTALL, "install:0.0.9")
    a.until_idle()
    assert a.status == ("Not installed: the gateway runs 0.1.0, and 0.0.9 is not newer. Nothing was changed.")
    assert a.board.version == "0.1.0" and not a.board.requests and a.supervisor.state == "started"
    assert a.state["installed_version"] == a.state["latest_version"] == "0.1.0"


def test_missing_board_is_reported_without_a_button(app):
    a = app(was="stopped")
    a.board.plugged = False
    a.begin()
    a.steps(1)
    assert a.status == "Version 0.2.0 is available. " + service.MISSING_TEXT
    a.board.plugged = True
    a.steps(11)
    assert a.status == "Version 0.2.0 is available."
    a.board.plugged = False
    a.steps(11)
    assert a.status.endswith(service.MISSING_TEXT)


def test_new_release_changes_the_payload(app):
    a = app().begin()
    a.github.add("0.3.0")
    a.press("check")
    a.steps(1)
    assert a.discovery["payload_install"] == "install:0.3.0" and a.state["latest_version"] == "0.3.0"
    a.client.receive(INSTALL, "install:0.2.0")
    a.steps(2)
    assert not a.guard.busy


@pytest.mark.parametrize("changes, text", [
    ({"min_updater_version": "9.0.0"},
     'Version 0.3.0 needs a newer "Zigbee Gateway Firmware" app. Update that app first.'),
    ({"requires_cable_flash": True},
     "Version 0.3.0 must be installed once by cable from a computer. See the release page.")])
def test_release_that_the_app_cannot_install(app, changes, text):
    a = app()
    a.github.add("0.3.0", **changes)
    a.begin()
    assert "command_topic" not in a.discovery and a.state["release_summary"] == text
    assert a.state["latest_version"] == "0.3.0"
    a.client.receive(INSTALL, "install:0.3.0")
    a.press("rehearse")
    a.steps(2)
    assert a.supervisor.calls == [] and a.status == "There is no release to rehearse with."


def test_result_stays_until_the_next_action(app):
    a = app(faults={"0.2.0": "mute"}).begin()
    a.client.receive(INSTALL, "install:0.2.0")
    a.until_idle()
    result = "0.2.0 did not start correctly, so 0.1.0 was restored. Please report this."
    assert a.state["release_summary"] == f"{result} What 0.2.0 brings.{NOTE}" and a.status == result
    a.new_process()
    a.begin()
    assert a.status == result
    a.press("check")
    a.steps(1)
    assert a.state["release_summary"] == "What 0.2.0 brings." + NOTE
    assert a.status == "Version 0.2.0 is available."


def test_long_summaries_are_cut(app):
    a = app(releases=[], connects=None)
    a.github.add("0.2.0", summary="word " * 31 + "words")
    a.begin()
    a.client.receive(INSTALL, "install:0.2.0")
    a.until_idle()
    a.github.add("0.3.0", summary="word " * 31 + "words")
    a.feed.check()
    a.steps(1)
    assert len(a.state["release_summary"]) <= 255 and a.state["release_summary"].endswith("...")


def test_every_button(app):
    a = app().begin()
    for name, start in (("read", "The board runs firmware 0.1.0"), ("probe", "The connection test passed"),
                        ("return", "There is no earlier firmware"), ("rehearse", "The rehearsal with 0.2.0 passed")):
        a.press(name)
        a.until_idle()
        assert a.status.startswith(start)
    a.client.receive(INSTALL, "install:0.2.0")
    a.until_idle()
    a.press("return")
    a.until_idle()
    assert a.status.startswith("Returned to 0.1.0 on")
    assert a.state["latest_version"] == "0.2.0" and a.state["installed_version"] == "0.1.0"  # offered again


# ---- GitHub -----------------------------------------------------------------------------------------------------

def test_offline(app):
    a = app().begin()
    a.github.error = OSError()
    a.client.receive(INSTALL, "install:0.2.0")
    a.until_idle()
    assert a.status == ("Not installed: GitHub could not be reached. Nothing was changed. Check the internet "
                        "connection and try again.")
    assert a.state["latest_version"] == "0.2.0" and a.supervisor.calls == []
    a.press("check")
    a.steps(1)
    assert a.status == "GitHub could not be reached."
    for _ in range(4 * 24):
        a.clock.sleep(3600)
        a.steps(1)
    assert re.fullmatch(r"Version 0\.2\.0 is available\. GitHub could not be reached since \d+ [A-Z][a-z]{2}\.",
                        a.status)


def test_checks_come_by_themselves(app):
    a = app().begin()
    a.steps(60)
    assert a.github.requests.count(LIST) == 1
    a.clock.sleep(6 * 3600)
    a.steps(1)
    assert a.github.requests.count(LIST) == 2


def test_rate_limit_and_the_button(app):
    a = app(releases=[])
    from test_feed import START, Answer
    a.github.pages[LIST] = Answer(403, headers={"x-ratelimit-reset": str(int(START) + 1800)})
    a.begin()
    a.press("check")
    a.steps(1)
    assert re.fullmatch(rf"GitHub allows the next check on {WHEN}\.", a.status)
    assert a.github.requests.count(LIST) == 1


# ---- start, recovery, broker ----------------------------------------------------------------------------------------

def test_ready_does_not_wait_for_the_broker(app):
    a = app(was="stopped")
    a.supervisor.broker = None
    begin = a.clock.now
    a.begin()
    assert a.ready == [a.ready[0]] and a.ready[0] - begin < 20 and a.client is None
    a.steps(20)
    a.supervisor.broker = {"host": "broker", "port": "1883"}
    a.steps(6)
    assert a.client and a.client.log[0] == ("connect", "broker", 1883)


@pytest.mark.parametrize("wrong", [{"port": "\u00b2"}, {"port": 0}, {"port": 65536}, {"port": "9" * 5000}, {"port": None},
                                   {"host": ""}, {"host": "\ud800"}, {"username": "\ud800"}, {"password": "\ud800"}])
def test_broker_that_makes_no_sense(app, wrong):
    """Not used, and asked for again every 5 seconds as if there were none."""
    a = app()
    good, asked = a.supervisor.broker, []
    a.supervisor.mqtt = lambda: asked.append(a.clock.now) or a.supervisor.broker
    a.supervisor.broker = {**good, **wrong}
    a.begin()
    a.steps(20)
    assert a.client is None and 4 <= len(asked) <= 6
    a.supervisor.broker = good
    a.steps(6)
    assert a.client.log[0] == ("connect", "broker", 1883)


@pytest.mark.parametrize("was", ["started", "stopped"])
def test_baud_rate_that_makes_no_sense(app, was):
    """JSON's 1e999 is infinity in Python. The usual speed is used instead, at the start, too."""
    a = app(was=was, options={"baudrate": float("inf")}).begin()
    a.press("read")
    a.until_idle()
    assert a.state["installed_version"] == "0.1.0" and set(a.board.bauds) == {921600}


def test_ready_comes_in_time_even_if_the_start_hangs(app, monkeypatch):
    a = app(was="stopped")
    monkeypatch.setattr(service, "READY_LIMIT", 0.05)
    came = threading.Event()
    a.service._ready = came.set
    monkeypatch.setattr(a.guard, "read_at_start", lambda: came.wait(10) or pytest.fail("not ready"))
    a.service.start()
    assert came.is_set()


def test_broker_that_moved(app):
    a = app().begin()
    a.client.connected = False
    a.supervisor.broker = {"host": "other", "port": 1883}
    a.steps(200)
    assert len(a.logins) == 1
    a.steps(120)
    assert len(a.logins) == 2 and a.client.log[0] == ("connect", "other", 1883)


def test_broker_restarts_during_a_job(app):
    a = app().begin()
    a.client.receive(INSTALL, "install:0.2.0")
    a.steps(5)
    a.client.connected = False
    a.steps(10)
    a.client.sent.clear()
    a.client.connect()
    a.service.step()
    topics = [t for t, _ in a.client.sent]
    assert topics[7:10] == ["esphazigbeegw/online", "esphazigbeegw/status", "esphazigbeegw/update/state"]
    assert a.state["in_progress"] is True
    a.until_idle()
    assert a.status.startswith("Updated to 0.2.0")


def test_core_restarts(app):
    a = app().begin()
    a.client.sent.clear()
    a.client.receive("homeassistant/status", "online")
    a.service.step()
    assert len(a.client.sent) == 10


def test_recovery_at_the_start_of_the_host(app):
    """Power failure between the switch and the test of the new firmware."""
    a = app().begin()
    a.steps(1)
    real = a.board.link

    def link(baud):
        if a.guard.journal.get("stage") == "verifying":
            raise Death
        return real(baud)
    a.board.link = link
    assert a.guard.claim()
    offer = a.feed.offer
    with pytest.raises(Death):
        a.guard.run("install", lambda progress: a.feed.fetch(offer, progress))
    a.board.link, a.boot = real, "boot 2"
    a.board.restart()
    a.supervisor.set("stopped")
    a.new_process()
    a.ready.clear()
    begin = a.clock.now
    a.service.start()
    assert a.ready and a.ready[0] - begin < 110 and a.supervisor.state == "stopped"
    a.steps(20)
    assert a.guard.busy and a.supervisor.calls[-1] != "start"  # left to the Supervisor for now
    a.supervisor.set("started")
    a.client.connect()
    a.until_idle()
    assert a.status.startswith("Updated to 0.2.0") and a.supervisor.state == "started"
    assert not a.store.get("start_zigbee")


def test_zigbee_app_is_started_later(app):
    a = app(starts=("error",)).begin()
    a.client.receive(INSTALL, "install:0.2.0")
    a.until_idle()
    assert a.status.startswith("The firmware is fine, but the Zigbee app did not start.")
    a.supervisor.starts = ["ok"]
    a.steps(200)
    assert a.supervisor.state == "stopped"
    a.client.sent.clear()
    a.steps(150)
    assert a.supervisor.state == "started" and a.status.startswith("Updated to 0.2.0 on")
    assert not a.store.get("start_zigbee")
    assert not any('"in_progress":true' in p for _, p in a.client.sent)


def test_the_note_about_the_zigbee_app_cannot_be_cleared(app):
    down = "The Zigbee app did not start. Open Settings, Apps, Ziggurat Zigbee Server and press Start."
    a = app(starts=("error",)).begin()
    a.client.receive(INSTALL, "install:0.2.0")
    a.until_idle()
    a.press("check")
    a.steps(3)
    assert a.status == a.state["release_summary"] == down
    a.steps(320)  # over the next attempt
    assert a.status == down
    a.new_process()
    a.begin()
    assert a.status == down
    a.supervisor.starts = ["ok"]
    a.steps(400)
    assert a.status == "Version 0.2.0 is installed." and a.supervisor.state == "started"


def test_state_is_repeated_after_an_announcement(app):
    a = app().begin()
    a.client.sent.clear()
    a.steps(10)
    assert [t for t, _ in a.client.sent] == [mqtt.UPDATE_STATE]


@pytest.mark.parametrize("fault, status", [(None, "Updated to 0.2.0 on"), ("mute", "0.2.0 did not start correctly")])
def test_open_test_is_made_up_for_when_the_board_returns(app, fault, status):
    a = app(faults={"0.2.0": fault} if fault else None).begin()
    real = a.board.flash

    def flash(request, **options):
        done = real(request, **options)
        a.board.plugged = request["op"] != "install"
        return done
    a.board.flash = flash
    a.client.receive(INSTALL, "install:0.2.0")
    a.until_idle()
    assert a.status == job.NO_ANSWER and a.supervisor.state == "started"
    a.steps(1000)
    assert a.supervisor.calls == ["stop", "start"]  # no outage for nothing
    a.board.plugged = True
    a.board.restart()
    a.steps(15)
    a.until_idle()
    assert a.status.startswith(status) and not a.store.get("unverified")
    assert a.supervisor.calls == ["stop", "start"] * 2


def test_open_test_is_not_tried_for_ever(app):
    a = app().begin()
    real = a.board.flash

    def flash(request, **options):
        done = real(request, **options)
        a.board.busy_until = a.clock.now + 1e6
        return done
    a.board.flash = flash
    a.client.receive(INSTALL, "install:0.2.0")
    a.until_idle()
    a.steps(6000)
    assert a.store.get("unverified")["tries"] == job.RECHECKS and a.supervisor.state == "started"


def test_the_offer_changes_behind_the_command(app, monkeypatch):
    """What is installed is what the command named, also if a check ends at that moment."""
    a = app().begin()
    a.github.add("0.3.0")
    offers = [a.feed.offer]
    a.feed.check()
    offers += [a.feed.offer] * 1000
    monkeypatch.setattr(type(a.feed), "offer", property(lambda _: offers.pop(0)))
    asked = []
    monkeypatch.setattr(a.feed, "fetch", lambda offer, progress: asked.append(offer.version) or 1 / 0)
    a.service._command(INSTALL, "install:0.2.0")
    a.until_idle()
    assert asked == ["0.2.0"]


def test_watchdog_and_replug(app):
    a = app(was="stopped")
    a.supervisor.watchdog = False
    a.begin()
    a.steps(1)
    assert a.status.endswith("Switch on Watchdog for this app, so that an interrupted update can recover.")
    a.supervisor.watchdog = True
    a.board.number += 1
    a.clock.sleep(3600)
    a.steps(12)
    assert re.fullmatch(r"Version 0\.2\.0 is available\. Version 0\.1\.0 was last read on \d+ [A-Z][a-z]{2}\.",
                        a.status)


def test_sigterm(app):
    """The loop ends only when the job has ended, and says goodbye to the broker."""
    a = app(stops=(10,)).begin()
    a.client.receive(INSTALL, "install:0.2.0")
    a.steps(3)
    assert a.guard.busy and a.guard.journal["stage"] == "stopping"
    stopping = threading.Event()
    stopping.set()
    a.service._wake.wait = lambda _timeout: a.clock.sleep(0.5)
    a.service.run(stopping)
    assert not a.guard.busy and a.supervisor.state in ("startup", "started")
    assert a.client.sent[-1] == ("esphazigbeegw/online", "offline")
    assert "interrupted" in a.status
    assert a.board.version == "0.1.0"


def test_sigterm_during_the_recovery_still_starts_zigbee(app):
    a = app(was="stopped", stored={"journal": {"op": "read", "stage": "stopped"}, "start_zigbee": True,
                                   "boot_id": "boot 1"})
    a.guard.terminate()
    a.service.start()
    stopping = threading.Event()
    stopping.set()
    a.service._wake.wait = lambda _timeout: a.clock.sleep(0.5)
    a.service.run(stopping)
    assert a.supervisor.state in ("startup", "started")


def test_an_internal_error_does_not_end_the_loop(app, monkeypatch):
    a = app().begin()
    stopping, calls = threading.Event(), []

    def step():
        calls.append(1)
        if len(calls) == 1:
            raise KeyError("bug")
        stopping.set()
    monkeypatch.setattr(a.service, "step", step)
    a.service.run(stopping)
    assert len(calls) == 3
