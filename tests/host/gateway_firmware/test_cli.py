# SPDX-License-Identifier: AGPL-3.0-or-later
"""The command line, and the service as a real process with a Supervisor over HTTP, on the simulator of the
firmware's serial side (no hardware)."""
import io
import json
import logging
import os
import pathlib
import re
import signal
import subprocess
import sys
import time

import bootmodel
import pytest
from conftest import ROOT
from fakesupervisor import FakeSupervisor
from fwfakes import MAC, make_flash
from gateway_firmware import __main__ as cli
from gateway_firmware import feed, flashproc, image, job
from svcfakes import FakeBoard, FakeClock
from test_feed import make_image, manifest
from test_spinel import SIM

HERE = pathlib.Path(__file__).parent
ENVIRONMENT = {**os.environ, "PYTHONPATH": str(ROOT / "host/gateway_firmware"), "PYTHONUNBUFFERED": "1"}


# ---- check --------------------------------------------------------------------------------------------------

def release(folder, version="0.2.0", data=None, name=None, **changes):
    data = data or make_image(version)
    (folder / feed.MANIFEST).write_text(json.dumps(manifest(version, data, **changes)))
    file = folder / (name or f"esphazigbeegw-rcp-{version}.bin")
    file.write_bytes(data)
    return ["check", "--manifest", str(folder / feed.MANIFEST), "--file", str(file)]


def test_check(tmp_path, capsys):
    assert cli.main(release(tmp_path)) == 0
    assert capsys.readouterr().out == f"ok: 0.2.0, {len(make_image('0.2.0'))} octets\n"
    assert cli.main(release(tmp_path) + ["--tag", "fw-v0.2.0"]) == 0
    capsys.readouterr()
    assert cli.main(release(tmp_path, requires_cable_flash=True, partition_table_sha256="0" * 64)) == 0
    assert "by cable" in capsys.readouterr().out


@pytest.mark.parametrize("options, extra, reason", [
    ({}, ["--tag", "fw-v0.2.1"], "tag and version differ"), ({"partition_table_sha256": "0" * 64}, [], "layout"),
    ({"data": make_image("0.2.1")}, [], "version"), ({"name": "other.bin"}, [], "must be called"),
    ({"requires_cable_flash": True, "chip": "esp32c6"}, [], "hardware"),
    ({"min_updater_version": "9.0.0"}, [], "newer"),
    ({"requires_cable_flash": True, "data": make_image("0.2.0", project="x")}, [], "not the gateway firmware")])
def test_check_refuses(tmp_path, capsys, options, extra, reason):
    assert cli.main(release(tmp_path, **options) + extra) == 1
    out = capsys.readouterr().out
    assert out.startswith("refused: ") and out.count("\n") == 1 and reason in out


def test_check_missing_file(tmp_path, capsys):
    assert cli.main(["check", "--manifest", str(tmp_path / "m"), "--file", "f"]) == 1
    out = capsys.readouterr().out
    assert out == "refused: m: No such file or directory\n"


def test_check_as_a_process(tmp_path):
    done = subprocess.run([sys.executable, "-m", "gateway_firmware", *release(tmp_path)], env=ENVIRONMENT,
                          capture_output=True, text=True, timeout=30, check=False)
    assert done.returncode == 0 and done.stdout.startswith("ok: 0.2.0")


# ---- jobs --------------------------------------------------------------------------------------------------------

@pytest.fixture
def board(tmp_path, monkeypatch):
    clock = FakeClock()
    fake = FakeBoard(make_flash(make_image("0.1.0"), None, (1, None)), clock)
    monkeypatch.setattr(cli.job, "Hardware", lambda path, folder: fake)
    monkeypatch.setattr(cli.job, "Clock", lambda: clock)
    monkeypatch.setattr(cli.signal, "signal", lambda *_: None)

    def run(command, *more, version=None):
        if version:
            (tmp_path / "rcp.bin").write_bytes(make_image(version))
            more = ("--file", str(tmp_path / "rcp.bin"), *more)
        return cli.main([command, "--port", "/dev/x", "--data", str(tmp_path / "state"), *more])
    yield fake, run
    clock.close()


def test_a_missing_port_is_reported_at_once(board, capsys):
    """Such as a mistyped path."""
    fake, run = board
    fake.plugged, begin = False, fake.clock.now
    assert run("info") == 1 and job.NO_ANSWER in capsys.readouterr().out
    assert fake.clock.now - begin < 1


def test_commands(board, capsys):
    fake, run = board
    assert run("info") == 0
    out = capsys.readouterr()
    assert "The board runs firmware 0.1.0" in out.out and "HWADDR ...0001" in out.out
    assert run("probe") == 0
    out = capsys.readouterr().out
    assert "slot 0: ESPHAZIGBEEGW/0.1.0; ESP32S3; Jan  2 2027 (runs)" in out and "slot 1: not an ESP image" in out
    assert run("return") == 1
    assert "no earlier firmware" in capsys.readouterr().out
    assert run("rehearse", version="0.2.0") == 0 and fake.version == "0.1.0"
    assert run("update", version="0.2.0") == 0 and fake.version == "0.2.0"
    assert re.search(r"Updated to 0\.2\.0 on .*\d\.\n$", capsys.readouterr().out)
    assert run("return") == 0 and fake.version == "0.1.0"
    fake.faults["0.3.0"] = "mute"
    assert run("update", version="0.3.0") == 1 and fake.version == "0.1.0"
    everything = capsys.readouterr()
    assert MAC not in everything.out + everything.err


def test_file_is_checked_first(board, tmp_path, capsys):
    fake, run = board
    (tmp_path / "bad.bin").write_bytes(make_image("0.2.0")[:-1])
    assert run("update", "--file", str(tmp_path / "bad.bin")) == 1
    assert run("update", "--file", str(tmp_path / "missing.bin")) == 1
    release(tmp_path, "0.4.0")
    assert run("update", "--manifest", str(tmp_path / feed.MANIFEST), version="0.2.0") == 1
    assert capsys.readouterr().err.count("refused: ") == 3 and not fake.bauds and not fake.requests


@pytest.mark.parametrize("stage", cli.STOP_AT)
def test_stop_at(board, monkeypatch, capsys, stage):
    """The process ends at the stage, and the next command cleans up."""
    fake, run = board

    class Exit(BaseException):
        pass

    def die(status):
        assert status == flashproc.STOPPED
        raise Exit
    real, guard = fake.flash, job.Guard
    monkeypatch.setattr(cli.job, "Guard", lambda *a, **k: guard(*a, **k, die=die))
    ended = []

    def flash(request, **options):
        if "stop_at" not in request:
            return real(request, **options)

        def progress(line):
            if line["stage"] == request["stop_at"]:
                ended.append(1)
                raise KeyboardInterrupt
            options["on_progress"](line)
        try:
            # without "stop_at": the child's code would end this process
            return real({k: v for k, v in request.items() if k != "stop_at"}, **{**options, "on_progress": progress})
        except KeyboardInterrupt:
            fake.restart()
            return flashproc.Result({}, returncode=flashproc.STOPPED)
    fake.flash = flash
    fake.faults["0.2.0"] = "mute"
    try:
        run("update", "--stop-at", stage, version="0.2.0")
        exited = False
    except Exit:
        exited = True
    assert exited == (stage not in ("select", "switch_ready", "switching_back") or bool(ended)), stage
    assert run("info") == 0 and fake.version == "0.1.0"
    assert ("Earlier job: " in capsys.readouterr().out) == exited


def test_only_one_process_works_with_a_directory(board, tmp_path, capsys):
    """A second one would take the job of the first for one that was interrupted."""
    fake, run = board
    code = "import sys, pathlib; from gateway_firmware import __main__ as m\n" \
           "with m._only_one(pathlib.Path(sys.argv[1])): print('locked', flush=True); sys.stdin.read()"
    folder = tmp_path / "state"
    other = subprocess.Popen([sys.executable, "-c", code, str(folder)], env=ENVIRONMENT, stdin=subprocess.PIPE,
                             stdout=subprocess.PIPE, text=True)
    try:
        assert other.stdout.readline() == "locked\n"
        assert run("info") == run("probe") == run("return") == 1
        assert run("update", version="0.2.0") == run("rehearse", version="0.2.0") == 1
        assert cli.main(["service", "--fake-supervisor", "http://127.0.0.1:1", "--port", "/dev/x", "--data",
                         str(folder)]) == 1
        assert capsys.readouterr().err.count("refused: another command, or the app, is running with the same data "
                                             "directory. Wait until it has finished.") == 6
        assert not fake.bauds and not fake.requests and not list(folder.iterdir())
        other.kill()  # the lock ends with the process
        other.wait(10)
        assert run("info") == 0 and run("info") == 0
    finally:
        other.kill()
        other.communicate()


def test_arguments(capsys):
    for bad in ([], ["update", "--port", "x"], ["info"], ["info", "--port", "x", "--stop-at", "never"]):
        with pytest.raises(SystemExit):
            cli.main(bad)
    assert cli.main(["service", "--port", "x"]) == 2
    assert cli.main(["service", "--fake-supervisor", "http://127.0.0.1:1"]) == 2


def test_the_log_has_no_addresses():
    stream = io.StringIO()
    handler = logging.StreamHandler(stream)
    handler.setFormatter(cli._Redacted("%(message)s"))
    handler.emit(logging.makeLogRecord({"msg": "board %s on %s, 020000fffe000001",
                                        "args": ("02:00:00:00:00:01", "/dev/serial/by-id/usb-ABC123")}))
    assert stream.getvalue() == "board ...0001 on <port>, ...0001\n"


# ---- whole jobs through the real child process ----------------------------------------------------------------------

def test_update_through_the_child_process(tmp_path):
    """The guard with the real flashproc.run(); behind the child is a flash file."""
    file, new = tmp_path / "flash", tmp_path / "new.bin"
    file.write_bytes(make_flash(make_image("0.1.0"), None, (1, None)))
    new.write_bytes(make_image("0.2.0"))
    clock = FakeClock()

    class Board(FakeBoard):
        def flash(self, request, **options):
            done = flashproc.run({"port": "/dev/x", **request}, **{**options, "timeout": 60},
                                 command=[sys.executable, str(HERE / "fakechild.py"), str(file)])
            self.flash_data = bytearray(file.read_bytes())
            self.restart()
            return done
    board = Board(bytearray(file.read_bytes()), clock, faults={"0.3.0": "mute"})
    guard = job.Guard(job.Store(tmp_path), board, clock=clock)
    for version, text in (("0.2.0", "Updated to 0.2.0"), ("0.3.0", "0.3.0 did not start correctly, so 0.2.0")):
        new.write_bytes(make_image(version))
        assert guard.claim()
        guard.run("install", lambda _: (new, image.check_firmware(new.read_bytes())))
        assert guard.result_text.startswith(text)
    assert bootmodel.boot(bytearray(file.read_bytes())) == 1
    assert guard.store.get("previous") is None


# ---- on the simulator ------------------------------------------------------------------------------------------------

@pytest.fixture
def simulator(tmp_path):
    if not os.access(SIM, os.X_OK):
        pytest.skip("rcp_sim is not built: cmake --build build/host")
    process = subprocess.Popen([SIM, "--announce", "--log", str(tmp_path / "log"), "--pty", str(tmp_path / "port")],
                               stdout=subprocess.PIPE, text=True)
    process.stdout.readline()
    yield str(tmp_path / "port")
    process.terminate()
    process.communicate(timeout=10)


def test_info_on_the_simulator(simulator, tmp_path, monkeypatch, capsys):
    monkeypatch.setattr(cli.signal, "signal", lambda *_: None)
    monkeypatch.setattr(cli.job.spinel, "BAUD", 115200)  # pseudo-terminals of macOS refuse 921600
    assert cli.main(["info", "--port", simulator, "--data", str(tmp_path / "state")]) == 0
    out = capsys.readouterr().out
    assert "firmware that is not from this project" in out and "HWADDR ...494d" in out


def test_service_process(simulator, tmp_path):
    """Start, reading of the version before Ziggurat runs, SIGTERM. The feed is a directory."""
    folder, files = tmp_path / "data", tmp_path / "release"
    files.mkdir()
    release(files)
    with FakeSupervisor(simulator, state="stopped") as supervisor:
        supervisor.options["baudrate"] = "115200"  # see above
        process = subprocess.Popen(
            [sys.executable, "-m", "gateway_firmware", "service", "--fake-supervisor", supervisor.url, "--port",
             simulator, "--data", str(folder), "--release-dir", str(files)],
            env=ENVIRONMENT, stderr=subprocess.PIPE, text=True)
        try:
            deadline = time.monotonic() + 30
            while time.monotonic() < deadline:
                store = job.Store(folder) if folder.exists() else None
                if store and store.get("offer") and (folder / "updater-ready").exists():
                    break
                time.sleep(0.1)
        finally:
            process.send_signal(signal.SIGTERM)
            log = process.communicate(timeout=30)[1]
    assert process.returncode == 0, log
    assert store.get("offer")["version"] == "0.2.0"
    assert store.get("board")["hwaddr"] == "024553503353494d"
    assert "024553503353494d" not in log and simulator not in log
    assert ("GET", "/services/mqtt") in supervisor.requests
    assert not [r for r in supervisor.requests if r[0] == "POST"]
