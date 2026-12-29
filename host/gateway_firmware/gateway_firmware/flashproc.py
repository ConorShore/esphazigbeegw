# SPDX-License-Identifier: AGPL-3.0-or-later
"""The child process that talks to the ROM loader, and the parent's side of it.

A separate process, because esptool can hang, and a killed process releases the port for certain.

Child: python -m gateway_firmware.flashproc
  stdin   line 1: the request, a JSON object. Later, when asked: "go" allows the switch. Anything else,
          and end of file (the parent died), cancels it.
  stdout  JSON lines: {"stage", "done", "total", "percent"} for progress; {"stage": "switch_ready",
          "switch": {...}, "left": {...} or null, ...} when it waits for "go" ("left": the facts about the
          image in the slot that is switched away from); one final {"result": "ok" | "error", ...}.
  stderr  text for the log, without addresses.
Everything before "go" can be interrupted at any point, by SIGKILL too: the old firmware stays selected.

Request: "op" ("probe", "install", "rehearse", "return", "switch_back") and "port" are required.
  "bound_mac"       12 hexadecimal digits or null
  "answered"        NCP_VERSION of the running firmware just before, or null: it did not answer
  "failed"          default false; true: it answered, but did not pass the test (install, rehearse)
  "image", "image_sha256"   path and hash of the file (install, rehearse)
  "proof"           signature.Proof.as_dict() of the release that the file is from (install, rehearse). The signature is
                    checked again here, for the octets that are written, before the port is opened. The other operations
                    use firmware that is on the board already
  "heal"            default true; see board.Board.install
  "previous_sha256" for return
  "switch"          for switch_back: the record from "switch_ready"
  "boot_area_dir"   directory for bootarea-<mac>.bin, or null
  "speeds"          subset of board.SPEEDS
  "stop_at"         end the process hard when this stage begins (interruption tests)

Final line, result "ok": the fields of board.Outcome.as_dict(). Result "error": "code" of
board.BoardError (or "internal") and "message". Both: "op", "speed", "chip_revision", "mac" (never log it), "board" (the profile,
null unless the partition table is that of the profile, too),
"reset": true if the board was restarted; if false, the parent must do it (port.reset_board).
"""
import dataclasses
import hashlib
import json
import os
import pathlib
import subprocess
import sys
import tempfile
import threading
import time

from . import board as boards
from . import image as images
from . import port as serial_port
from . import redact, signature

OPS = ("probe", "install", "rehearse", "return", "switch_back")
STOPPED = 70  # exit status after "stop_at"
ORPHANED = 71
ORPHAN_TIME = 10.0
_PERCENT = {"connect": (20, 21), "boot_area": (21, 22), "read_slot": (22, 25), "select": (25, 25),
            "write": (25, 70), "verify": (70, 75), "switch_ready": (75, 75), "switching": (75, 78),
            "switching_back": (75, 78)}  # section 5.2 of the specification: 20 to 78
STAGES = tuple(_PERCENT)


class Cancelled(Exception):
    """The parent is gone."""


def percent(stage, done, total):
    low, high = _PERCENT[stage]
    return round(low + (high - low) * min(1.0, done / total if total else 1.0))


# ---- child -----------------------------------------------------------------------------------------

class _Output:
    def __init__(self, stream, stop_at=None):
        self.stream, self.stop_at = stream, stop_at
        self.committed = False  # after "go" a lost parent no longer matters
        self.top, self.last = 0, None

    def line(self, message):
        try:
            self.stream.write(json.dumps(message) + "\n")
            self.stream.flush()
        except (OSError, ValueError):
            if not self.committed:
                raise Cancelled from None

    def progress(self, stage, done, total):
        if stage == self.stop_at:
            os._exit(STOPPED)
        if stage == "switch_ready":  # sent by _confirm(), with the switch
            return
        if stage == "switching_back":
            self.committed = True
        self.top = max(self.top, percent(stage, done, total))  # reconnecting must not move the bar back
        now = (stage, self.top, done == total)
        if now != self.last:
            self.last = now
            self.line({"stage": stage, "done": done, "total": total, "percent": self.top})


def _save_boot_area(directory):
    """Write the file once, readable only by us, never in part."""
    def save(mac, data):
        path = pathlib.Path(directory) / f"bootarea-{mac}.bin"
        if path.exists():
            return
        handle, temporary = tempfile.mkstemp(dir=directory)  # mode 0600
        try:
            with os.fdopen(handle, "wb") as f:
                f.write(data)
                f.flush()
                os.fsync(f.fileno())
            os.replace(temporary, path)
        except BaseException:
            os.unlink(temporary)
            raise
    return save


def _load(request, note):
    """The octets of the image, after the check of where they are from. No board is needed for it."""
    data = pathlib.Path(request["image"]).read_bytes()
    if hashlib.sha256(data).hexdigest() != request["image_sha256"]:
        raise boards.BoardError("refused", "the image file has changed")
    try:
        proof = signature.Proof.from_dict(request.get("proof"))
        name = version = ""  # Board.install() checks the contents
        if not proof.unsigned:
            image = images.check_firmware(data, profile=images.profile_of(data))
            version, name = image.version, image.profile.image_file.format(image.version)
        note(f"signature: {proof.check(version, {name: data})}")
    except (images.ManifestError, images.ImageError) as e:
        raise boards.BoardError("refused", f"unusable image: {e}") from None
    return data


def _operate(board, request, data, confirm):
    op, answered = request["op"], request.get("answered")
    if op == "probe":
        return board.probe(answered)
    if op in ("install", "rehearse"):
        return board.install(data, answered, confirm, heal=request.get("heal", True),
                             rehearse=op == "rehearse", failed=request.get("failed", False))
    if op == "return":
        return board.return_to_previous(request["previous_sha256"], answered, confirm)
    return board.switch_back(boards.Switch.from_dict(request["switch"]))


def serve(stdin, stdout, stderr=sys.stderr, open_device=None):
    """Handle one request. open_device(path, speed) -> FlashDevice; tests pass a fake. Returns the exit
    status: 0 if the result was "ok"."""
    out = _Output(stdout)
    final = {"result": "error", "op": None, "code": "internal", "message": ""}
    board, path = None, None
    try:
        request = json.loads(stdin.readline())
        final["op"] = op = request["op"]
        path = request["port"]
        if op not in OPS:
            raise ValueError("unknown operation")
        out.stop_at = request.get("stop_at")
        if out.stop_at is not None and out.stop_at not in STAGES:
            raise ValueError("unknown stage")

        def confirm(switch):
            left = [s for s in board.known_slots() if s["slot"] == switch.from_slot]
            out.line({"stage": "switch_ready", "done": 0, "total": 1, "percent": percent("switch_ready", 0, 1),
                      "switch": switch.as_dict(), "left": left[0] if left else None})
            if stdin.readline().strip() != "go":
                return False
            out.committed = True
            return True

        def note(text):
            print(redact(f"flash session: {text}"), file=stderr, flush=True)

        data = _load(request, note) if op in ("install", "rehearse") else None
        directory = request.get("boot_area_dir")
        opener = open_device or boards.EsptoolFlash.open
        board = boards.Board(lambda speed: opener(path, speed), bound_mac=request.get("bound_mac"),
                             speeds=request.get("speeds") or boards.SPEEDS, report=out.progress,
                             save_boot_area=_save_boot_area(directory) if directory else None, note=note)
        with board:
            outcome = _operate(board, request, data, confirm)
        final = {"result": "ok", "op": op, **outcome.as_dict()}
    except boards.BoardError as e:
        final.update(code=e.code, message=redact(e))
    except Cancelled:
        final.update(code="cancelled", message="the parent process is gone")
    except Exception as e:  # noqa: BLE001  report every failure of ours in the one final line
        final.update(code="internal", message=redact(f"{type(e).__name__}: {e}"))
    if board:
        if not board.reset_done and open_device is None:
            try:
                serial_port.reset_board(path)
                board.reset_done = True
            except OSError:
                pass
        final.update(speed=board.speed, reset=board.reset_done)
        if board.identity:
            final.update(mac=board.identity.mac, chip_revision=board.identity.revision, board=board.profile.board if board.recognised else None)
    else:
        final.update(speed=None, reset=True)  # the board was not touched
    if final["result"] == "error":
        print(f"flash session: {final['code']}: {final['message']}", file=stderr)
    out.committed = True  # nothing left to cancel
    out.line(final)
    return 0 if final["result"] == "ok" else 1


def _end_when_orphaned(parent):
    """A child that hangs after its parent died would keep the port from the parent's successor. It gets
    ORPHAN_TIME to finish a switch by itself; the successor checks the board anyway."""
    while os.getppid() == parent:
        time.sleep(0.5)
    time.sleep(ORPHAN_TIME)
    os._exit(ORPHANED)


def main(open_device=None):
    """Child process entry. Only JSON may reach the real stdout: whatever else prints goes to stderr."""
    threading.Thread(target=_end_when_orphaned, args=(os.getppid(),), daemon=True).start()
    private = os.fdopen(os.dup(1), "w", encoding="utf-8")
    os.dup2(2, 1)
    return serve(sys.stdin, private, sys.stderr, open_device)


# ---- parent ------------------------------------------------------------------------------------------

@dataclasses.dataclass(repr=False)
class Result:
    """How the child ended. fields: its final line, {} if there is none. It contains the MAC: do not log."""
    fields: dict
    timed_out: bool = False
    cancelled: bool = False        # by `cancel`, or because on_switch refused
    go_sent: bool = False          # the switch was allowed: verify, or switch back
    returncode: int | None = None

    @property
    def ok(self):
        return self.fields.get("result") == "ok"

    @property
    def code(self):
        """None if ok, else the code of the final line, "timeout", "cancelled" or "died"."""
        if self.ok:
            return None
        if self.fields:
            return self.fields.get("code", "internal")
        return "timeout" if self.timed_out else "cancelled" if self.cancelled else "died"

    @property
    def needs_reset(self):
        """The board may still be in its loader: call port.reset_board()."""
        return not self.fields.get("reset", False)

    def __repr__(self):
        return f"Result(ok={self.ok}, code={self.code!r}, go_sent={self.go_sent})"


def run(request, *, on_progress=None, on_left=None, on_switch=None, on_log=None, timeout=200.0, cancel=None,
        time_left=None, command=None):
    """Run one request in a child process and wait for it. Returns a Result, raises nothing for failures of
    the child.

    on_progress(line): every progress line, a dict.
    on_left(slot): just before on_switch, the entry of "slots" for the firmware that is left, or None.
    on_switch(record) -> bool: called before the switch; store the record durably, then return True to allow
      it. Without on_switch the switch is refused.
    on_log(text): a line of the child's stderr.
    cancel: threading.Event; when set, the child is killed unless the switch was allowed.
    time_left() -> seconds or None: asked all the time; at 0 the child is killed like at the end of `timeout`,
      after the switch was allowed too.
    An exception from a callback kills the child and is raised.
    """
    environment = dict(os.environ)
    root = str(pathlib.Path(__file__).resolve().parent.parent)
    environment["PYTHONPATH"] = os.pathsep.join(filter(None, (root, environment.get("PYTHONPATH"))))
    child = subprocess.Popen(command or [sys.executable, "-m", "gateway_firmware.flashproc"], env=environment,
                             stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                             text=True, encoding="utf-8", start_new_session=True)  # Ctrl-C is for us alone
    result = Result({})
    lock, finished = threading.Lock(), threading.Event()  # lock: kill for `cancel` or send "go", not both
    deadline = time.monotonic() + timeout

    def watch():
        while not finished.wait(0.1):
            left = time_left() if time_left else None
            with lock:
                if time.monotonic() >= deadline or left is not None and left <= 0:
                    result.timed_out = True
                elif cancel is not None and cancel.is_set() and not result.go_sent:
                    result.cancelled = True
                else:
                    continue
                child.kill()
                return

    def log():
        for text in child.stderr:
            if on_log:
                on_log(redact(text.rstrip()))

    def send(text):
        try:
            child.stdin.write(text + "\n")
            child.stdin.flush()
        except OSError:
            pass  # it died; the end of its output tells

    threads = [threading.Thread(target=t, daemon=True) for t in (watch, log)]
    for t in threads:
        t.start()
    try:
        send(json.dumps(request))
        for text in child.stdout:
            try:
                line = json.loads(text)
            except ValueError:
                continue
            if "result" in line:
                result.fields = line
            elif line.get("stage") == "switch_ready":
                if on_left:
                    on_left(line.get("left"))
                allowed = bool(on_switch and on_switch(line["switch"]))
                with lock:
                    if allowed and not result.cancelled and not result.timed_out and \
                            not (cancel is not None and cancel.is_set()):
                        result.go_sent = True
                    else:
                        result.cancelled = True
                send("go" if result.go_sent else "stop")
            elif on_progress:
                on_progress(line)
        result.returncode = child.wait()
    finally:
        finished.set()
        if child.poll() is None:
            child.kill()
            child.wait()
        for t in threads:
            t.join(5)
        for stream in (child.stdin, child.stdout, child.stderr):
            try:
                stream.close()
            except OSError:
                pass
    return result


if __name__ == "__main__":
    sys.exit(main())
