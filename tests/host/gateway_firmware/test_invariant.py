# SPDX-License-Identifier: AGPL-3.0-or-later
"""A slot whose firmware passes the test is overwritten only if the other one passed it, too, and no text says
what is not true: for every state of the board, with one disturbance at each place where the board is asked."""
import re

import pytest
from fwfakes import make_flash
from gateway_firmware import image, job, port, spinel
from svcfakes import HWADDR
from test_job import MAC, NEW, OLD, OTHER, world  # noqa: F401

PREVIOUS = {"slot": 1, "version": "0.0.9", "sha256": image.load(OTHER).sha256}
STORED = {"board": {"hwaddr": HWADDR, "mac": MAC}, "previous": PREVIOUS}


class Disturbed:
    """The link of the fake board, with one failure at number `at` of the questions and resets."""

    def __init__(self, board, at, how):
        self.board, self.at, self.how, self.count = board, at, how, 0
        self._link, self._reset = board.link, board.reset
        board.link, board.reset = self.link, self.reset

    def _now(self):
        self.count += 1
        return self.count - 1 == self.at

    def reset(self):
        if self._now() and self.how == "port":
            raise port.PortError(6, "gone")
        self._reset()

    def link(self, baud):
        link = self._link(baud)
        identity, verify = link.identity, link.verify

        def ask(within):
            if self._now():
                self.board.clock.sleep(within)
                if self.how == "port":
                    raise port.PortError(6, "gone")
                return None
            return identity(within)

        def test(*arguments):
            if self._now():
                if self.how == "silence":
                    raise spinel.VerifyError("no_answer", "simulated")
                raise spinel.VerifyError(self.how if self.how in ("port", "slow") else "lost_requests", "simulated",
                                         link._answer())
            return verify(*arguments)
        link.identity, link.verify = ask, test
        return link


def check_text(w, text, before):
    version = w.board.version
    for pattern in (r"Updated to ([\d.]+\d)", r"so ([\d.]+\d) was restored", r"(?:is running|now runs) ([\d.]+\d)",
                    r"Returned to ([\d.]+\d)", r"([\d.]+\d) keeps running"):
        found = re.search(pattern, text)
        assert not found or found[1] == version, text
    if "Updated" in text or "passed" in text:
        assert w.board.works, text
    if "Nothing was changed" in text:
        assert bytes(w.board.flash_data[0x10000:]) == before[0x10000:] and version == "0.1.0", text
    if "The old firmware is running" in text:
        assert version == "0.1.0" and w.board.works, text
    if "does not answer" in text:
        assert not w.board.version or w.board.faults.get(w.board.version) == "mute", text
    found = re.match(r"([\d.]+\d) did not start correctly", text)
    assert not found or found[1] in w.board.faults, text


def slots(w):
    return {w.slots()[0], w.slots()[1]}


@pytest.mark.parametrize("op", ["install", "return", "rehearse"])
@pytest.mark.parametrize("running", [None, "scan", "mute", "stuck"])
@pytest.mark.parametrize("other", [None, "scan", "mute"])
def test_the_only_good_firmware_survives(world, op, running, other):  # noqa: F811
    faults = {"0.2.0": "scan"}
    if running in ("scan", "mute"):
        faults["0.1.0"] = running
    if other:
        faults["0.0.9"] = other
    good = {"0.1.0", "0.0.9"} - set(faults)
    for how in ("port", "failure", "silence", "slow"):
        at = 0
        while True:
            w = world(flash=make_flash(OLD, OTHER, (1, None)), faults=faults, stored=STORED)
            w.board.in_loader = running == "stuck"  # left there by a session that was killed; any reset helps
            before = bytes(w.board.flash_data)
            disturbed = Disturbed(w.board, at, how)
            text = w.run(op)
            where = f"{how} at {at}: {text}"
            assert not good or good & slots(w), where
            if op == "return":
                assert slots(w) == {"0.1.0", "0.0.9"}, where
            check_text(w, text, before)
            previous = w.store.get("previous")
            assert not previous or previous["version"] not in faults or previous == PREVIOUS, where
            ended = disturbed.count <= at
            if op == "install" and good:  # whatever is left: the next one is safe as well
                disturbed.at = -1
                w.run("install", NEW)
                w.run("install", NEW)  # the first may only have finished the test
                assert good & slots(w) and w.board.works, where
            w.clock.close()
            if ended:
                break
            at += 1
        assert at >= 2


def test_a_board_left_in_its_loader_is_read(world):  # noqa: F811
    for op in ("read", "probe", "rehearse", "install"):
        w = world()
        w.board.in_loader = True
        assert "0.1.0" in w.run(op) or op == "install" and w.board.version == "0.2.0"
        assert w.board.resets == 1
        w.check()


@pytest.mark.parametrize("failure", ["died late", "switch_failed"])
def test_a_switch_that_may_not_have_happened_condemns_nobody(world, failure):  # noqa: F811
    """The running firmware is dead. The session that should select the other one ends after "go" without having
    done it: the silence afterwards is not that of the other firmware."""
    w = world(faults={"0.1.0": "mute", "0.2.0": "mute"})
    real = w.board.flash

    def flash(request, **options):
        done = real(request, **options)
        if len(w.board.requests) == 1:
            w.board.flash_data[0xE000:0xF000] = b"\xff" * 4096
            w.board.restart()
            done.fields = {} if failure == "died late" else {"result": "error", "code": failure, "reset": True}
        return done
    w.board.flash = flash
    assert w.run() == job.NO_ANSWER
    assert w.slots() == ["0.1.0", "0.0.9"]
    assert w.run() == "0.2.0 did not start correctly, so 0.0.9 was restored. Please report this."
    assert w.slots() == ["0.2.0", "0.0.9"]


def test_no_slot_is_written_after_a_reset_that_failed(world):  # noqa: F811
    w = world(faults={"0.1.0": "mute", "0.0.9": "scan"})

    def reset():
        raise port.PortError(6, "gone")
    w.board.reset = reset
    assert w.run() == job.NO_ANSWER and not w.board.requests


def test_open_test_of_the_other_firmware_is_made_up_for(world):  # noqa: F811
    """The connection broke while it was tested: nothing is overwritten, and the next run goes on safely."""
    w = world(faults={"0.1.0": "scan", "0.2.0": "scan"})
    w.board.test_errors = [None, None, "port", "port"]
    before = bytes(w.board.flash_data[0x10000:])
    assert w.run() == job._FAILURES["untested"]  # the board answers when it is asked once more
    assert bytes(w.board.flash_data[0x10000:]) == before and w.store.get("unverified")["heal"]
    w.come_back()
    assert w.guard.result_text == "The update was interrupted. The gateway is running 0.0.9. Press Install to try again."
    w.check()
    assert w.run().startswith("0.2.0 did not start correctly, so 0.0.9 was restored")
    assert w.slots() == ["0.2.0", "0.0.9"]


FAILURES = ["lost_requests", "scan", "restarted", "crashed", "no_answer", "port", "slow"]


@pytest.mark.parametrize("running", [None, "scan", "mute", "wrong"])
@pytest.mark.parametrize("failure", FAILURES)
def test_one_failure_does_not_end_a_return(world, running, failure):  # noqa: F811
    """The good firmware was left again for the dead one, and could not be returned to a second time."""
    w = world(faults={"0.1.0": running} if running else None, stored=STORED)
    fail_at_the_other(w, [failure])
    assert w.run("return").startswith("Returned to 0.0.9 on")
    w.check()


@pytest.mark.parametrize("failure", [f for f in FAILURES if f != "crashed"])
def test_one_failure_of_a_new_firmware_is_no_verdict(world, failure):  # noqa: F811
    w = world()
    fail_at_the_other(w, [failure])
    assert w.run().startswith("Updated to 0.2.0 on")
    w.check()


def test_a_new_firmware_that_crashed_gets_no_second_chance(world):  # noqa: F811
    """No cable and no computer can cause that, and the old firmware passed."""
    w = world()
    fail_at_the_other(w, ["crashed"])
    assert w.run() == "0.2.0 did not start correctly, so 0.1.0 was restored. Please report this."
    w.check()
    assert w.slots() == ["0.1.0", "0.2.0"]


def test_one_crash_while_healing_is_no_verdict(world):  # noqa: F811
    """The old firmware failed, so the other one may be the only good one."""
    w = world(faults={"0.1.0": "scan", "0.2.0": "scan"})
    fail_at_the_other(w, ["crashed"])
    assert w.run().startswith("0.2.0 did not start correctly, so 0.0.9 was restored")
    assert w.slots() == ["0.2.0", "0.0.9"]


def fail_at_the_other(w, errors, act=lambda: None):
    """The tests after the first session that switches fail with these errors."""
    real = w.board.flash

    def flash(request, **options):
        done = real(request, **options)
        if done.go_sent and errors:
            w.board.test_errors = list(errors)
            errors.clear()
            act()
        return done
    w.board.flash = flash


@pytest.mark.parametrize("op", ["install", "return"])
def test_silent_after_the_switch_and_then_one_failure(world, op):  # noqa: F811
    """Silence before a reset of ours may only be a chip that did not start, so it does not count."""
    w = world(faults={"0.1.0": "scan", "0.2.0": "scan"}, stored=STORED)
    fail_at_the_other(w, ["no_answer", "lost_requests"])
    w.run(op)
    w.check()
    assert w.board.version == "0.0.9"


# ---- a computer that is too slow ----

TOO_SLOW = ("the firmware could not be checked, because its answers came too slowly. Try again when this computer is "
            "less busy.")


def always_slow(board):
    real = board.link

    def link(baud):
        found = real(baud)

        def verify(*_arguments):
            answer = found._answer()
            raise spinel.VerifyError("slow" if answer else "no_answer", "simulated", answer)
        found.verify = verify
        return found
    board.link = link


@pytest.mark.parametrize("running", [None, "scan", "wrong", "mute"])
@pytest.mark.parametrize("other", [None, "scan"])
def test_nothing_is_written_while_every_test_is_too_slow(world, running, other):  # noqa: F811
    faults = {k: v for k, v in (("0.1.0", running), ("0.0.9", other)) if v}
    w = world(faults=faults, stored=STORED)
    always_slow(w.board)
    before = bytes(w.board.flash_data[0x10000:])
    for _ in range(3):
        assert w.run() == (job._FAILURES["slow_open"] if running == "mute" else "Not installed: " + TOO_SLOW)
        assert bytes(w.board.flash_data[0x10000:]) == before
    assert w.board.version == ("0.0.9" if running == "mute" else "0.1.0")


def test_a_new_firmware_that_is_too_slow_does_not_stay(world):  # noqa: F811
    """The old one passed the test, so it is the better choice; but the new one is not called faulty."""
    w = world()
    fail_at_the_other(w, ["slow", "slow"])
    assert w.run() == "Not installed: " + TOO_SLOW
    w.check()
    assert w.board.version == "0.1.0"


def test_return_from_a_firmware_that_is_too_slow(world):  # noqa: F811
    w = world(stored=STORED)
    w.board.test_errors = ["slow", "slow"]
    assert w.run("return").startswith("Returned to 0.0.9 on")
    w.check()
    assert w.store.get("previous") is None  # it was not seen to pass


def test_return_while_every_test_is_too_slow(world):  # noqa: F811
    """It is done, as it was asked for, but the text does not say "Not changed"."""
    w = world(stored=STORED)
    always_slow(w.board)
    assert w.run("return") == job._FAILURES["slow_open"]
    assert w.board.version == "0.0.9" and w.store.get("unverified")


# ---- told to stop ----

@pytest.mark.parametrize("op, running", [("install", "scan"), ("install", "mute"), ("return", "scan"),
                                         ("return", "mute"), ("return", "wrong")])
@pytest.mark.parametrize("failure", ["lost_requests", "slow", "no_answer"])
def test_sigterm_and_one_failure_do_not_bring_the_faulty_one_back(world, op, running, failure):  # noqa: F811
    w = world(faults={"0.1.0": running, "0.2.0": "scan"}, stored=STORED)
    fail_at_the_other(w, [failure], w.guard.terminate)
    text = w.run(op)
    assert "did not start" not in text and w.board.version == "0.0.9" and w.store.get("unverified")
    w.come_back()
    w.check()
    assert w.board.version == "0.0.9" and w.slots() == ["0.1.0", "0.0.9"]


@pytest.mark.parametrize("op", ["install", "return"])
@pytest.mark.parametrize("killed", [False, True])
def test_sigterm_and_one_failure_blame_nobody(world, op, killed):  # noqa: F811
    """The old firmware passed, so it comes back; also if the process dies during the switch back."""
    from svcfakes import Death
    w = world(stored=STORED)
    fail_at_the_other(w, ["lost_requests"], w.guard.terminate)
    if killed:
        real = w.board.flash

        def flash(request, **options):
            if request["op"] == "switch_back":
                raise Death
            return real(request, **options)
        w.board.flash = flash
        with pytest.raises(Death):
            w.run(op)
        w.board.flash = real
        w.come_back()
    else:
        w.run(op)
    assert w.guard.result_text.startswith(job._JOB[op] + " was interrupted. The gateway is running 0.1.0.")
    w.check()
    assert (w.store.get("previous") == PREVIOUS) == (op == "return")


def test_a_firmware_that_passed_is_not_tested_again_when_told_to_stop(world):  # noqa: F811
    w = world(faults={"0.1.0": "scan"})
    real = w.guard._healed

    def healed(identity):
        real(identity)
        w.guard.terminate()
        w.board.test_errors = ["scan", "scan"]
    w.guard._healed = healed
    assert w.run() == "The update was interrupted. The gateway is running 0.0.9. Press Install to try again."
    w.check()
    assert w.board.version == "0.0.9" and len(w.board.requests) == 1


# ---- texts ----

@pytest.mark.parametrize("op", ["read", "install", "return", "rehearse"])
def test_the_connection_breaks_but_the_board_answers(world, op):  # noqa: F811
    w = world(stored=STORED)
    if op == "read":
        real = w.board.link

        def link(baud):
            w.board.link = real
            found = real(baud)

            def identity(_within):
                raise port.PortError(6, "gone")
            found.identity = identity
            return found
        w.board.link = link
    else:
        w.board.test_errors = ["port", "port"]
    assert w.run(op) == (f"{job._NOT[op]}the connection to the board broke. Nothing was changed."
                         f"{job.AGAIN if op == 'install' else ' Try again.'}")
    w.check()
    assert not w.board.requests and w.store.get("previous") == PREVIOUS


def test_a_rehearsal_does_not_name_a_false_version(world):  # noqa: F811
    w = world(flash=make_flash(OLD, None, (1, None)), faults={"0.1.0": "wrong"})
    assert w.run("rehearse") == "Rehearsal failed: the old firmware answers, but did not pass the check afterwards."


def fail_questions(w, how, count=1):
    """The next questions which firmware runs fail."""
    real, left = w.board.link, [count]

    def link(baud):
        found = real(baud)
        answer = found.identity

        def identity(within):
            if not left[0]:
                return answer(within)
            left[0] -= 1
            w.clock.sleep(within)
            if how == "port":
                raise port.PortError(6, "gone")
            return None
        found.identity = identity
        return found
    w.board.link = link


@pytest.mark.parametrize("op", ["install", "return"])
@pytest.mark.parametrize("stage", ["before stopping", "after stopped", "before loader", "after loader"])
@pytest.mark.parametrize("how", ["port", "silence"])
def test_sigterm_and_one_question_that_fails(world, op, stage, how):  # noqa: F811
    from svcfakes import Points
    points = Points()
    w = world(stored=STORED, points=points)

    def act(name):
        if name == stage:
            points.at = None
            fail_questions(w, how)
            w.guard.terminate()

    class Everywhere:  # noqa: PLW1641  never hashed
        def __eq__(self, _):
            return True
    points.at, points.act = Everywhere(), act
    text = w.run(op)
    assert points.at is None and text.startswith((job._JOB[op] + " was interrupted. The gateway is running 0.1.0.",
                                                  job._NOT[op] + "the connection to the board broke. Nothing was"))
    assert w.store.get("result")["running"] == "0.1.0" and w.board.version == "0.1.0"
    w.check()


def test_no_time_left_for_a_second_question(world):  # noqa: F811
    w = world(stored=STORED)
    w.guard._stop_from = w.clock.monotonic() - job.STOP_BOARD
    for how in ("silence", "port"):
        fail_questions(w, how)
        assert w.guard._answer() is None and w.guard._doubt == {"silence": "interrupted", "port": "untested"}[how]


@pytest.mark.parametrize("failures, doubt", [
    (["port", "port"], "untested"), (["port", None], "untested"), ([None, None], None)])
def test_only_two_silences_are_silence(world, failures, doubt):  # noqa: F811
    w = world(stored=STORED)
    real = w.board.link

    def link(baud):
        found = real(baud)

        def identity(within):
            w.clock.sleep(within)
            if failures.pop(0):
                raise port.PortError(6, "gone")
        found.identity = identity
        return found
    w.board.link = link
    assert w.guard._answer() is None and w.guard._doubt == doubt
    assert not failures


def test_the_port_fails_at_the_end_of_a_job(world):  # noqa: F811
    """Nobody saw the board silent, so the text does not say so."""
    w = world(stored=STORED)
    w.board.fail["install"] = ["no_loader"]
    real = w.board.flash

    def flash(request, **options):
        done = real(request, **options)
        fail_questions(w, "port", 2)
        return done
    w.board.flash = flash
    assert w.run() == job._FAILURES["untested"]
    assert w.run("read").startswith("The board runs firmware 0.1.0, read on")


def test_silent_once_after_the_switch_back(world):  # noqa: F811
    """The port fails after two attempts, then the board is silent once: it is asked again."""
    w = world(faults={"0.2.0": "scan"}, stored=STORED)
    real, link = w.board.flash, w.board.link
    failures = ["port", "port", "silence"]

    def flash(request, **options):
        done = real(request, **options)
        if request["op"] == "switch_back" and failures:
            how = failures.pop(0)
            w.board.link = link
            fail_questions(w, how)
        return done
    w.board.flash = flash
    assert w.run() == "0.2.0 did not start correctly, so 0.1.0 was restored. Please report this."
    assert not failures
    w.check()


def test_too_slow_after_healing_names_the_firmware_that_runs(world):  # noqa: F811
    w = world(faults={"0.1.0": "scan"}, stored=STORED)
    w.board.test_errors = [None, None, None, "slow", "slow"]
    assert w.run() == ("Not installed: the firmware could not be checked, because its answers came too slowly. "
                       + HEALED + " Try again when this computer is less busy.")
    w.check()
    assert w.board.version == "0.0.9"


HEALED = "The firmware that ran before was faulty, so the gateway now runs 0.0.9."


@pytest.mark.parametrize("code, text", [
    ("port_busy", "Not installed: another program is using the board. " + HEALED),
    ("no_loader", "Not installed: the board could not be switched to update mode. " + HEALED),
    ("write_failed", "Not installed: writing the new firmware failed. " + HEALED + " Press Install to try again.")])
@pytest.mark.parametrize("fault", ["scan", "mute"])
def test_the_session_after_healing_fails(world, code, text, fault):  # noqa: F811
    w = world(faults={"0.1.0": fault}, stored=STORED)
    w.board.fail = {"install": [None, code]}
    assert w.run() == text
    w.check()
    assert w.board.version == "0.0.9" and w.store.get("previous") is None  # it is the one that runs
    assert len(job.render({**w.store.get("result"), "version": "10.20.30-rc.123", "zigbee": "off"})) <= 255


@pytest.mark.parametrize("code, text", [
    ("port", "Not installed: the board could not be switched to update mode. The old firmware is running."),
    ("not_healthy", job._FAILURES["not_healthy"].format(not_="Not installed: "))])
def test_a_board_that_answers_is_not_called_silent(world, code, text):  # noqa: F811
    w = world()
    w.board.fail["install"] = [code]
    assert w.run() == text


def test_another_program_takes_the_port_and_keeps_it(world):  # noqa: F811
    w = world()
    real = w.board.flash

    def flash(request, **options):
        w.board.busy_until = w.clock.now + 60
        return real(request, **options)
    w.board.flash = flash
    assert w.run() == job._FAILURES["unchecked"]


@pytest.mark.parametrize("fault", [None, "scan", "mute"])
def test_silent_once_and_the_new_firmware_fails(world, fault):  # noqa: F811
    w = world(faults={"0.2.0": "mute", **({"0.0.9": fault} if fault else {})})
    w.board.in_loader = True
    assert w.run() == "0.2.0 did not start correctly, so 0.1.0 was restored. Please report this."
    w.check()


def test_the_old_firmware_answers_only_after_the_switch_back(world):  # noqa: F811
    """It was silent whenever it was asked before; the text must not say that it still is."""
    w = world(flash=make_flash(OLD, None, (1, None)), faults={"0.1.0": "mute", "0.2.0": "mute"})
    real = w.board.flash

    def flash(request, **options):
        if request["op"] == "switch_back":
            del w.board.faults["0.1.0"]
        return real(request, **options)
    w.board.flash = flash
    assert w.run() == "0.2.0 did not start correctly, so 0.1.0 was restored. Please report this."
    w.check()


def test_switch_back_between_equal_versions_is_not_claimed(world):  # noqa: F811
    from test_job import SAME
    w = world()
    w.board.test_errors, w.board.fail = [None, "scan", "scan"], {"switch_back": ["link"] * 3}
    assert w.run(data=SAME) == ("0.1.0 did not start correctly, and the earlier firmware could not be restored. Press "
                                "Install to try again, or flash the board by cable.")
    assert w.board.slot == 1
    w = world()
    w.board.test_errors = [None, "scan", "scan"]
    assert w.run(data=SAME) == "0.1.0 did not start correctly, so 0.1.0 was restored. Please report this."
    assert w.board.slot == 0


# ---- rehearsal, downgrade ----

@pytest.mark.parametrize("fault", ["scan", "wrong"])
def test_no_rehearsal_over_what_may_be_the_only_good_firmware(world, fault):  # noqa: F811
    w = world(faults={"0.1.0": fault}, stored=STORED)
    before = bytes(w.board.flash_data)
    assert w.run("rehearse") == ("Rehearsal failed: the firmware that runs did not pass the check, and the other one on "
                                 "the board, which would be overwritten, may be the only good one. Nothing was "
                                 "changed.")
    w.check(dead="0.1.0") if fault == "scan" else None
    assert bytes(w.board.flash_data) == before and w.store.get("previous") == PREVIOUS
    w = world(flash=make_flash(OLD, None, (1, None)), faults={"0.1.0": fault})  # nothing there to lose
    w.run("rehearse")
    assert w.slots() == ["0.1.0", "0.2.0"]


@pytest.mark.parametrize("offered", ["0.1.0", "0.0.8"])
def test_the_card_does_not_downgrade(world, offered):  # noqa: F811
    from fwfakes import make_image
    from svcfakes import file_source
    w = world(stored={"board": STORED["board"]})
    source = file_source(w.folder / "new.bin", make_image(offered))
    assert w.guard.claim()
    w.guard.run("install", source, True)
    assert w.guard.result_text == \
        f"Not installed: the gateway runs 0.1.0, and {offered} is not newer. Nothing was changed."
    w.check()
    assert not w.board.requests and w.slots() == ["0.1.0", "0.0.9"]
    assert w.run(source=source).startswith(f"Updated to {offered}")  # on purpose, from the command line


def test_the_card_does_not_downgrade_after_healing(world):  # noqa: F811
    from fwfakes import make_image
    from svcfakes import file_source
    w = world(faults={"0.1.0": "mute"})
    assert w.guard.claim()
    w.guard.run("install", file_source(w.folder / "new.bin", make_image("0.0.8")), True)
    assert w.guard.result_text == "Not installed: the gateway runs 0.0.9, and 0.0.8 is not newer. " + HEALED
    w.check()
    assert w.slots() == ["0.1.0", "0.0.9"]
