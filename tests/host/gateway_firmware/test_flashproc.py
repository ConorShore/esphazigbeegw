# SPDX-License-Identifier: AGPL-3.0-or-later
import hashlib
import io
import json
import os
import pathlib
import signal
import subprocess
import sys
import threading
import time

import bootmodel
import pytest
from fwfakes import MAC, SLOTS, FakeFlash, make_flash, make_image
from gateway_firmware import board, flashproc, image
from sigfakes import KEY, ExchangeAfterCheck, Key, proof, proof_of, statement

HERE = pathlib.Path(__file__).parent
OLD, NEW = make_image("0.1.0"), make_image("0.2.0")
ANSWERED = image.load(OLD).ncp_version


@pytest.fixture
def setup(tmp_path):
    flash, new = tmp_path / "flash", tmp_path / "new.bin"
    flash.write_bytes(make_flash(OLD, None, (1, None)))
    new.write_bytes(NEW)
    request = {"op": "install", "port": "/dev/fake-0123456789abcdef", "answered": ANSWERED, "image": str(new),
               "image_sha256": hashlib.sha256(NEW).hexdigest(), "bound_mac": MAC,
               "proof": proof_of(image.load(NEW), NEW).as_dict(),
               "boot_area_dir": str(tmp_path)}

    def command(*args):
        return [sys.executable, str(HERE / "fakechild.py"), str(flash), str(tmp_path / "log"), *map(str, args)]

    def slot():
        return bootmodel.boot(bytearray(flash.read_bytes()))
    return request, command, slot, tmp_path


def test_install_through_a_child(setup):
    request, command, slot, folder = setup
    lines, records, left = [], [], []

    def on_switch(record):
        assert slot() == 0
        records.append(record)
        return True
    done = flashproc.run(request, on_progress=lines.append, on_left=left.append, on_switch=on_switch,
                         command=command())
    assert done.ok and done.code is None and done.go_sent and not done.needs_reset and done.returncode == 0
    assert slot() == 1
    assert done.fields["outcome"] == "switched" and done.fields["switch"] == records[0]
    assert len(left) == 1 and left[0]["slot"] == 0 and left[0]["sha256"] == image.load(OLD).sha256
    assert done.fields["mac"] == MAC and MAC not in repr(done)
    percents = [line["percent"] for line in lines]
    assert percents == sorted(percents) and percents[0] == 20 and percents[-1] == 78
    assert {"stage", "done", "total", "percent"} == set(lines[0])
    assert {line["stage"] for line in lines} == {"connect", "boot_area", "read_slot", "write", "verify", "switching"}
    saved = folder / f"bootarea-{MAC}.bin"
    assert saved.read_bytes() == (folder / "flash").read_bytes()[:0x9000] and saved.stat().st_mode & 0o777 == 0o600

    back = flashproc.run({"op": "switch_back", "port": "x", "switch": records[0]}, command=command())
    assert back.ok and back.fields["outcome"] == "switched_back" and slot() == 0


@pytest.mark.parametrize("answer", [None, lambda record: False])
def test_switch_needs_permission(setup, answer):
    request, command, slot, folder = setup
    done = flashproc.run(request, on_switch=answer, command=command())
    assert done.code == "cancelled" and done.cancelled and not done.go_sent and not done.needs_reset
    assert slot() == 0 and (folder / "log").read_text().split() == ["0x310000"]


def test_cancel_and_timeout_kill_before_the_switch(setup):
    request, command, slot, _ = setup
    cancel = threading.Event()
    done = flashproc.run(request, on_switch=lambda r: True, cancel=cancel, command=command(0.02),
                         on_progress=lambda line: line["stage"] == "write" and cancel.set())
    assert done.cancelled and done.code == "cancelled" and done.needs_reset and done.returncode == -9
    assert slot() == 0
    start = time.monotonic()
    done = flashproc.run(request, on_switch=lambda r: True, timeout=1.0, command=command(0.1))
    assert done.timed_out and done.code == "timeout" and time.monotonic() - start < 5 and slot() == 0


def test_cancel_after_the_permission_does_nothing(setup):
    request, command, slot, _ = setup
    cancel = threading.Event()
    done = flashproc.run(request, on_switch=lambda r: True, cancel=cancel, command=command(0.02),
                         on_progress=lambda line: line["stage"] == "switching" and cancel.set())
    assert done.ok and slot() == 1


def test_failing_callback_kills_the_child(setup):
    request, command, slot, _ = setup

    def broken(_record):
        raise RuntimeError("journal")
    with pytest.raises(RuntimeError):
        flashproc.run(request, on_switch=broken, command=command())
    assert slot() == 0


@pytest.mark.parametrize("stage", flashproc.STAGES)
def test_stop_at_every_stage(setup, stage):
    request, command, slot, _ = setup
    done = flashproc.run({**request, "stop_at": stage}, on_switch=lambda r: True, command=command())
    if stage in ("select", "switching_back"):  # not part of this job
        assert done.ok and slot() == 1
    else:
        assert done.code == "died" and done.returncode == flashproc.STOPPED and done.needs_reset and slot() == 0


def test_parent_dies(setup):
    """Its pipes close: the child must not switch, and must restart the board."""
    request, command, slot, folder = setup
    child = subprocess.Popen(command(0.005), stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                             stderr=subprocess.PIPE, text=True)
    child.stdin.write(json.dumps(request) + "\n")
    child.stdin.flush()
    child.stdout.readline()
    child.stdout.close()
    child.stdin.close()
    assert "cancelled" in child.stderr.read()
    assert child.wait(20) == 1 and slot() == 0
    child.stderr.close()


def test_hanging_orphan_releases_the_port(setup):
    """The parent is killed while the child waits for the board: nothing closes the child's output here, so
    only its own watch can end it."""
    request, command, slot, _ = setup
    code = ("import subprocess, sys, time\n"
            "child = subprocess.Popen(sys.argv[2:], stdin=subprocess.PIPE, start_new_session=True, text=True)\n"
            "child.stdin.write(sys.argv[1] + chr(10)); child.stdin.flush()\n"
            "print(child.pid, flush=True); time.sleep(60)")
    parent = subprocess.Popen([sys.executable, "-c", code, json.dumps(request), *command(1000)],
                              stdout=subprocess.PIPE, text=True)
    pid = int(parent.stdout.readline())
    time.sleep(0.5)
    os.kill(pid, 0)
    parent.kill()
    parent.wait()
    for _ in range(100):
        try:
            os.kill(pid, 0)
        except ProcessLookupError:
            break
        time.sleep(0.1)
    else:
        os.kill(pid, signal.SIGKILL)
        pytest.fail("the orphan still runs")
    parent.stdout.close()
    assert slot() == 0


def test_child_that_dies_or_talks_nonsense():
    done = flashproc.run({}, command=[sys.executable, "-c", "print('hello'); raise SystemExit(3)"])
    assert done.code == "died" and done.returncode == 3 and done.needs_reset


def test_real_child_without_a_port(tmp_path):
    """The real entry point and the real esptool path, as far as a missing port lets them go."""
    logs = []
    done = flashproc.run({"op": "probe", "port": str(tmp_path / "ttyACM-secret")}, on_log=logs.append)
    assert done.code == "port" and not done.needs_reset
    assert "secret" not in json.dumps(done.fields) + "".join(logs)


# ---- in this process ----

def serve(request, fake=None, answers="go\n", **changes):
    out, err = io.StringIO(), io.StringIO()
    text = request if isinstance(request, str) else json.dumps({**request, **changes})
    status = flashproc.serve(io.StringIO(text + "\n" + answers), out, err, lambda path, speed: fake)
    lines = [json.loads(line) for line in out.getvalue().splitlines()]
    assert ["result" in line for line in lines] == [False] * (len(lines) - 1) + [True]
    assert status == (lines[-1]["result"] != "ok")
    return lines[-1], lines[:-1], err.getvalue()


def test_every_operation(setup):
    request = setup[0]
    fake = FakeFlash(make_flash(OLD, None, (1, None)))
    assert serve(request, fake, op="probe")[0]["outcome"] == "probed"
    assert serve(request, fake, op="rehearse", answers="")[0]["outcome"] == "rehearsed"
    final, lines, _ = serve(request, fake)
    assert final["outcome"] == "switched" and final["speed"] == 921600 and final["reset"]
    assert [line["stage"] for line in lines].count("switch_ready") == 1
    new = image.load(NEW)
    final, _, _ = serve(request, fake, op="return", previous_sha256=new.sha256, answered=new.ncp_version)
    assert final["code"] == "no_previous"
    final, _, _ = serve(request, fake, op="return", previous_sha256=image.load(OLD).sha256,
                        answered=new.ncp_version)
    assert final["outcome"] == "switched" and bootmodel.boot(fake.flash) == 0
    final, _, _ = serve(request, fake, op="switch_back", switch=final["switch"])
    assert final["outcome"] == "switched_back" and bootmodel.boot(fake.flash) == 1


def test_heal_reports_its_own_outcome(setup):
    fake = FakeFlash(make_flash(OLD, NEW, (1, None)))
    final, lines, _ = serve(setup[0], fake, answered=None)
    assert final["outcome"] == "healed" and final["switch"]["ncp_version"] == image.load(NEW).ncp_version
    assert fake.writes == [(0xE000, 4096)]
    final, lines, _ = serve(setup[0], FakeFlash(make_flash(OLD, NEW, (1, None))), failed=True)
    assert final["outcome"] == "healed"


@pytest.mark.parametrize("bad", ["", "[]", "{}", "nonsense", '{"op": "erase", "port": "x"}', '{"op": "probe"}',
                                 '{"op": "probe", "port": "x", "stop_at": "never"}'])
def test_bad_requests(bad):
    final, _, _ = serve(bad)
    assert final["code"] == "internal" and final["reset"]


def test_bad_arguments(setup):
    fake = FakeFlash(make_flash(OLD, None, (1, None)))
    assert serve(setup[0], fake, image_sha256="0" * 64)[0]["code"] == "refused"
    assert serve(setup[0], fake, op="switch_back", switch={"sector": 7})[0]["code"] == "refused"
    assert serve(setup[0], fake, speeds=[2304000])[0]["code"] == "refused"
    assert not fake.writes and not fake.steps


EVIL = make_image("0.2.0", fill=b"evil")
NAME = "esphazigbeegw-rcp-0.2.0.bin"
TEXT = statement("0.2.0", {NAME: NEW})
BAD_PROOFS = {
    "none": None, "empty": {}, "text": "unsigned", "unsigned: false": {"unsigned": False}, "number": {"statement": 1, "signature": 2},
    "both forms": {"unsigned": True, "statement": None, "signature": None},
    "no files": {"statement": None, "signature": None}, "no signature": {"statement": TEXT.decode(), "signature": None},
    "another key": proof("0.2.0", {NAME: NEW}, Key()).as_dict(), "another image": proof("0.2.0", {NAME: OLD}).as_dict(),
    "another name": proof("0.2.0", {"x.bin": NEW}).as_dict(), "another version": proof("0.3.0", {NAME: NEW}).as_dict(),
    "newer format": proof("0.2.0", {NAME: NEW}, schema=2).as_dict(),
    "altered": {"statement": TEXT.decode() + " ", "signature": KEY.line(TEXT).decode()}}


def never(*_):
    raise AssertionError("the port was opened")


def serve_without_a_board(request):
    out = io.StringIO()
    assert flashproc.serve(io.StringIO(json.dumps(request) + "\ngo\n"), out, io.StringIO(), never) == 1
    lines = [json.loads(line) for line in out.getvalue().splitlines()]
    assert len(lines) == 1 and lines[0]["reset"]
    return lines[0]


@pytest.mark.parametrize("op", ["install", "rehearse"])
@pytest.mark.parametrize("what", [*BAD_PROOFS, "missing"])
def test_no_proof_no_connection(setup, op, what):
    request = {**setup[0], "op": op, "proof": BAD_PROOFS.get(what)}
    if what == "missing":
        del request["proof"]
    assert serve_without_a_board(request)["code"] == "refused"


def test_the_octets_that_are_written_are_the_ones_that_are_checked(setup):
    """Whoever could change the file, or the request with it, does not get past the signature."""
    request, folder = setup[0], setup[3]
    (folder / "new.bin").write_bytes(EVIL)
    assert "has changed" in serve_without_a_board(request)["message"]
    request["image_sha256"] = hashlib.sha256(EVIL).hexdigest()
    assert "not the file of the release" in serve_without_a_board(request)["message"]
    (folder / "new.bin").write_bytes(b"x")
    assert serve_without_a_board({**request, "image_sha256": hashlib.sha256(b"x").hexdigest()})["code"] == "refused"
    fake = FakeFlash(make_flash(OLD, None, (1, None)))
    (folder / "new.bin").write_bytes(EVIL)
    assert serve(request, fake, proof={"unsigned": True})[0]["outcome"] == "switched"  # asked for on the command line


def test_a_file_that_changes_after_the_check(setup):
    """The file is read once: what is written is what was checked."""
    request, path = setup[0], setup[3] / "new.bin"
    fake, log = FakeFlash(make_flash(OLD, None, (1, None))), ExchangeAfterCheck(path, EVIL)
    assert flashproc.serve(io.StringIO(json.dumps(request) + "\ngo\n"), io.StringIO(), log, lambda *_: fake) == 0
    assert log.done and path.read_bytes() == EVIL != NEW and bootmodel.boot(fake.flash) == 1
    assert fake.flash[SLOTS[1]:SLOTS[1] + len(NEW)] == NEW


def test_a_bad_proof_through_a_child(setup):
    request, command, slot, folder = setup
    logs = []
    before = (folder / "flash").read_bytes()
    done = flashproc.run({**request, "proof": BAD_PROOFS["another key"]}, on_switch=lambda _: True, on_log=logs.append, command=command())
    assert done.code == "refused" and not done.go_sent and not done.needs_reset
    assert (folder / "flash").read_bytes() == before and (folder / "log").read_text() == ""
    assert flashproc.run(request, on_switch=lambda _: True, on_log=logs.append, command=command()).ok and slot() == 1
    assert "flash session: signature: signed with test" in logs


def test_the_real_child_trusts_only_what_the_app_lists(setup):
    """Without any code of the tests in it: the key of the tests is unknown there, and this is not the real 0.2.0."""
    done = flashproc.run(setup[0], on_switch=never)
    assert done.code == "refused" and "not the file of the release" in done.fields["message"]
    data = make_image("0.3.0")
    (setup[3] / "new.bin").write_bytes(data)
    done = flashproc.run({**setup[0], "image_sha256": hashlib.sha256(data).hexdigest(),
                          "proof": proof_of(image.load(data), data).as_dict()}, on_switch=never)
    assert done.code == "refused" and "does not list" in done.fields["message"]


def test_errors_carry_no_address(setup):
    fake = FakeFlash(make_flash(OLD, None, (1, None)), mac="0200000012ab")
    final, _, text = serve(setup[0], fake)
    assert final["code"] == "different_board"
    final.pop("mac", None)
    for output in (json.dumps(final), text):
        assert "0200000012ab" not in output and "0123456789abcdef" not in output


def test_boot_area_is_saved_once(tmp_path):
    save = flashproc._save_boot_area(tmp_path)
    save(MAC, b"first")
    save(MAC, b"second")
    assert [p.read_bytes() for p in tmp_path.iterdir()] == [b"first"]


def test_percent_covers_every_stage_of_the_board():
    source = (pathlib.Path(board.__file__)).read_text()
    import re
    assert set(re.findall(r'_report\("(\w+)"', source)) == set(flashproc.STAGES)
    assert flashproc.percent("write", 0, 10) == 25 and flashproc.percent("write", 10, 10) == 70
    assert SLOTS == (0x10000, 0x310000)


def test_time_left_ends_a_session_after_go(setup):
    """Unlike `cancel`: after SIGTERM the parent has only so long."""
    request, command, slot, folder = setup
    (folder / "flash").write_bytes(make_flash(OLD, NEW, (1, 2)))
    request.update(op="return", previous_sha256=image.load(OLD).sha256, answered=image.load(NEW).ncp_version)
    cancel, end = threading.Event(), []

    def on_switch(_record):
        end.append(time.monotonic() + 1)
        threading.Timer(0.3, cancel.set).start()  # after "go"
        return True
    done = flashproc.run(request, on_switch=on_switch, command=command(5), cancel=cancel,  # 5 s for each change
                         time_left=lambda: end[0] - time.monotonic() if end else None)
    assert done.go_sent and done.code == "timeout" and not done.cancelled and done.needs_reset
    assert 0 <= time.monotonic() - end[0] < 4 and slot() in (0, 1)
