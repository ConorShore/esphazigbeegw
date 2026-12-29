# SPDX-License-Identifier: AGPL-3.0-or-later
"""The child process that installs the firmware on a new board. flashproc.py, which serves the updates, does not know it.

Child: python -m gateway_firmware.newproc
  The lines are those of flashproc, and flashproc.run(command=COMMAND) is the parent's side. The line "switch_ready"
  comes before the first change; its "switch" is {"mac", "reason"}. Until "go" nothing is written, and the child can be
  killed at any point. After "go" a killed child leaves a board that cannot start and can be installed again.

Request: "op" ("new", or "examine", which reads only), "port" and "board" (the key of the profile) are required.
  "package", "package_sha256", "manifest"   path and hash of the factory package, text of its manifest ("new").
                    Everything is checked again here, before the board is touched.
  "confirmed"       the fingerprint that was confirmed, or null
  "bound_mac"       12 hexadecimal digits of the only acceptable chip, or null
  "speeds", "stop_at"   as in flashproc

Final line, result "ok": "outcome" is "installed", "not_blank" (nothing was changed; a confirmation is needed) or
"examined"; "contents" are the fields of newboard.Contents, "fingerprint" is what to confirm.
"""
import dataclasses
import hashlib
import json
import os
import pathlib
import sys
import threading

from . import board as boards, factory, flashproc, image as images, newboard
from . import port as serial_port
from . import profile as profiles, redact

COMMAND = (sys.executable, "-m", "gateway_firmware.newproc")
OPS = ("new", "examine")
_PERCENT = {"connect": (20, 21), "examine": (21, 30), "blank": (30, 55), "write": (55, 70), "compare": (70, 78),
            "boot_loader": (78, 79), "first_sector": (79, 80)}
STAGES = tuple(_PERCENT)


class _Output(flashproc._Output):
    def progress(self, stage, done, total):
        if stage == self.stop_at:
            os._exit(flashproc.STOPPED)
        low, high = _PERCENT[stage]
        self.top = max(self.top, round(low + (high - low) * min(1.0, done / total)))
        now = (stage, self.top, done == total)
        if now != self.last:
            self.last = now
            self.line({"stage": stage, "done": done, "total": total, "percent": self.top})


def _package(request, profile):
    data = pathlib.Path(request["package"]).read_bytes()
    if hashlib.sha256(data).hexdigest() != request["package_sha256"]:
        raise boards.BoardError("refused", "the factory package has changed")
    try:
        return factory.unpack(data, images.parse_manifest(request["manifest"].encode(), profile=profile))
    except (images.ManifestError, images.ImageError) as e:
        raise boards.BoardError("refused", f"unusable package: {e}") from None


def serve(stdin, stdout, stderr=sys.stderr, open_device=None):
    """Handle one request. open_device(path, speed) -> newboard.FactoryFlash; tests pass a fake. Returns the exit status:
    0 if the result was "ok"."""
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
        profile = profiles.new_board(request["board"])
        if not profile:
            raise boards.BoardError("refused", "not a board that can be chosen")
        package = _package(request, profile) if op == "new" else None

        def go(permit):
            out.line({"stage": "switch_ready", "done": 0, "total": 1, "percent": out.top,
                      "switch": {"mac": permit.mac, "reason": permit.reason}})
            if stdin.readline().strip() != "go":
                return False
            out.committed = True
            return True

        opener = open_device or newboard.FactoryFlash.open
        board = newboard.NewBoard(
            lambda speed: opener(path, speed), profile, bound_mac=request.get("bound_mac"),
            speeds=request.get("speeds") or boards.SPEEDS, report=out.progress,
            note=lambda text: print(redact(f"flash session: {text}"), file=stderr, flush=True))
        with board:
            found, written = board.install(package, request.get("confirmed"), go) if package else (board.examine(), False)
        final = {"result": "ok", "op": op, "contents": dataclasses.asdict(found),
                 "outcome": "installed" if written else "not_blank" if package else "examined",
                 "fingerprint": found.fingerprint(board.identity.mac)}
    except boards.BoardError as e:
        final.update(code=e.code, message=redact(e))
    except flashproc.Cancelled:
        final.update(code="cancelled", message="the parent process is gone")
    except Exception as e:  # noqa: BLE001  report every failure of ours in the one final line
        final.update(code="internal", message=redact(f"{type(e).__name__}: {e}"))
    final.update(speed=board and board.speed, reset=True)
    if board:
        if not board.reset_done and open_device is None:
            try:
                serial_port.reset_board(path)
                board.reset_done = True
            except OSError:
                pass
        final.update(reset=board.reset_done)
        if board.identity:
            final.update(mac=board.identity.mac, chip_revision=board.identity.revision)
    if final["result"] == "error":
        print(f"flash session: {final['code']}: {final['message']}", file=stderr)
    out.committed = True  # nothing left to cancel
    out.line(final)
    return 0 if final["result"] == "ok" else 1


def main(open_device=None):
    """Child process entry, as flashproc.main()."""
    threading.Thread(target=flashproc._end_when_orphaned, args=(os.getppid(),), daemon=True).start()
    private = os.fdopen(os.dup(1), "w", encoding="utf-8")
    os.dup2(2, 1)
    return serve(sys.stdin, private, sys.stderr, open_device)


if __name__ == "__main__":
    sys.exit(main())
