# SPDX-License-Identifier: AGPL-3.0-or-later
"""python -m gateway_firmware: the Home Assistant app ("service") and the same jobs from a command line."""
import argparse
import contextlib
import fcntl
import json
import logging
import os
import pathlib
import signal
import sys
import threading

from . import __version__, feed as feeds, flashproc, image as images, job, last4, profile as profiles, redact
from .service import Service
from .supervisor import Supervisor

STOP_AT = tuple(dict.fromkeys(flashproc.STAGES + tuple(s for s in job.STAGES if s != "switching")))
DEFAULTS = {"zigbee_app": "3ccd9485_ziggurat",
            "feed_url": "https://api.github.com/repos/ConorShore/esphazigbeegw/releases",
            "include_prereleases": False, "check_hours": 6}


class _Redacted(logging.Formatter):
    """No address and no device path reaches the log, wherever it comes from."""

    def format(self, record):
        return redact(super().format(record))


def _log_to_stderr(level):
    handler = logging.StreamHandler()
    handler.setFormatter(_Redacted("%(asctime)s %(levelname)s %(message)s", "%Y-%m-%d %H:%M:%S"))
    logging.basicConfig(level=level, handlers=[handler], force=True)


class InUse(Exception):
    """Another process works with the same directory."""


@contextlib.contextmanager
def _only_one(directory):
    """Create the directory and hold a lock on it, which ends with the process at the latest. Two processes with
    one journal would each take the job of the other for one that was interrupted. The flash process does not
    inherit the lock."""
    directory.mkdir(parents=True, exist_ok=True)
    handle = os.open(directory, os.O_RDONLY)
    try:
        try:
            fcntl.flock(handle, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            raise InUse("another command, or the app, is running with the same data directory. Wait until it has "
                        "finished.") from None
        yield
    finally:
        os.close(handle)


# ---- command line ----------------------------------------------------------------------------------------

def _state_directory():
    base = os.environ.get("XDG_STATE_HOME") or pathlib.Path.home() / ".local/state"
    return pathlib.Path(base) / "esphazigbeegw"


def _read_file(args):
    """(path, Image) of --file after all checks."""
    path = pathlib.Path(args.file).resolve()
    data, manifest = path.read_bytes(), None
    if args.manifest:
        text = pathlib.Path(args.manifest).read_bytes()
        manifest = images.parse_manifest(text, profile=images.manifest_profile(text))
    return path, images.check_firmware(data, manifest, profile=None if manifest else images.profile_of(data))


def _print_board(guard):
    for slot in (guard.probed or {}).get("slots") or ():
        runs = " (runs)" if slot["slot"] == guard.probed["running_slot"] else ""
        print(f"slot {slot['slot']}: " + (slot["ncp_version"] if slot["valid"] else slot["problem"]) + runs)
    if guard.probed:
        print(f"chip revision {guard.probed['chip_revision']}, {guard.probed['speed']} baud")


def board_command(args, hardware=None, clock=None):
    """info, probe, rehearse, update, return. Exit status 0 if it succeeded."""
    op = {"info": "read", "update": "install"}.get(args.command, args.command)
    source = None
    if op in ("install", "rehearse"):
        try:
            _read_file(args)
        except (OSError, images.ImageError, images.ManifestError) as e:
            print(f"refused: {e.strerror if isinstance(e, OSError) else e}", file=sys.stderr)
            return 1

        def source(_progress):
            return _read_file(args)
    directory = pathlib.Path(args.data) if args.data else _state_directory()
    with _only_one(directory):
        return _run_job(args, op, source, directory, hardware, clock)


def _run_job(args, op, source, directory, hardware, clock):
    guard = job.Guard(job.Store(directory), hardware or job.Hardware(args.port, str(directory)), clock=clock,
                      accept_board=True)
    signal.signal(signal.SIGTERM, lambda *_: guard.terminate())
    signal.signal(signal.SIGINT, lambda *_: guard.terminate())
    if guard.journal or guard.store.get("unverified"):
        guard.recover()
        guard.finish()
        print("Earlier job: " + guard.result_text)
    guard.stop_at = args.stop_at
    if not guard.claim():
        return 1
    guard.run(op, source)
    _print_board(guard)
    board = guard.store.get("board")
    if op == "read" and board and guard.store.get("result")["kind"] == "ok":
        print(f"HWADDR ...{last4(board['hwaddr'])}")
    print(guard.result_text)
    return 0 if guard.store.get("result")["kind"] == "ok" else 1


def check_command(args):
    """The release pipeline's check of a manifest and an image: one line, exit status 0 or 1. The manifest
    names the board."""
    try:
        text = pathlib.Path(args.manifest).read_bytes()
        by_cable, profile = False, images.manifest_profile(text)
        try:
            manifest = images.parse_manifest(text, args.tag, profile=profile)
        except images.ManifestError as e:
            if e.kind != "cable":
                raise
            # A correct release all the same: check the rest of it as if the flash layout were ours
            by_cable = True
            manifest = images.parse_manifest(json.dumps({
                **json.loads(text), "requires_cable_flash": False,
                "partition_table_sha256": profile.partition_table_sha256}), args.tag, profile=profile)
        if pathlib.Path(args.file).name != manifest.file:
            raise images.ManifestError("invalid", f"the file must be called {manifest.file}")
        image = images.check_firmware(pathlib.Path(args.file).read_bytes(), manifest)
    except OSError as e:
        print(f"refused: {pathlib.Path(e.filename or '').name}: {e.strerror}")
        return 1
    except (images.ManifestError, images.ImageError) as e:
        print(f"refused: {e}")
        return 1
    print(f"ok: {image.version}, {image.size} octets" + (", to be installed by cable" if by_cable else ""))
    return 0


# ---- service -----------------------------------------------------------------------------------------------

def _options(directory):
    try:
        found = json.loads((directory / "options.json").read_text(encoding="utf-8"))
    except FileNotFoundError:
        found = {}
    return {**DEFAULTS, **found}


def service_command(args):
    development = args.fake_supervisor is not None
    if not development and (args.port or args.release_dir):
        print("--port and --release-dir need --fake-supervisor", file=sys.stderr)
        return 2
    if development and not (args.port and args.data):
        print("--fake-supervisor needs --port and --data", file=sys.stderr)
        return 2
    directory = pathlib.Path(args.data or "/data")
    with _only_one(directory):
        return _run_service(args, directory)


def _run_service(args, directory):
    development = args.fake_supervisor is not None
    # Not removed when s6 restarts the process: a missing file makes the container unhealthy, and the
    # Watchdog could then end it in the middle of a recovery
    ready_file = directory / "updater-ready" if development else pathlib.Path("/run/updater-ready")
    options = _options(directory)
    device = args.port or options.get("device")
    if not device:
        print("no device is configured", file=sys.stderr)
        return 1
    if development:
        supervisor = Supervisor(options["zigbee_app"], url=args.fake_supervisor)
    else:
        supervisor = Supervisor(options["zigbee_app"], os.environ.get("SUPERVISOR_TOKEN", ""))
    logging.info("Zigbee Gateway Firmware %s", __version__)
    store, clock = job.Store(directory), job.Clock()
    feed = feeds.Feed(options["feed_url"], store, directory / "cache", clock,
                      profile=lambda: profiles.stored(store.get("board")),
                      prereleases=options["include_prereleases"], check_hours=options["check_hours"],
                      http=feeds.LocalRelease(args.release_dir) if args.release_dir else None)
    guard = job.Guard(store, job.Hardware(device, str(directory)), supervisor, clock=clock)
    service = Service(store, guard, feed, supervisor, clock=clock, ready=ready_file.touch)
    stopping = threading.Event()

    def stop(*_):
        stopping.set()
        guard.terminate()
    signal.signal(signal.SIGTERM, stop)
    signal.signal(signal.SIGINT, stop)
    service.start()
    service.run(stopping)
    return 0


# ---- arguments ---------------------------------------------------------------------------------------------

def parser():
    top = argparse.ArgumentParser(prog="python -m gateway_firmware", description=__doc__)
    commands = top.add_subparsers(dest="command", required=True)
    for name, text in (("info", "which firmware runs"),
                       ("probe", "test the way into the ROM loader; reads only"),
                       ("rehearse", "write the slot that does not run, without switching to it"),
                       ("update", "install a file"),
                       ("return", "go back to the firmware before the last update")):
        p = commands.add_parser(name, help=text)
        p.add_argument("--port", required=True, help="serial device of the board")
        p.add_argument("--data", metavar="DIR", help="where to keep the journal (default: the user's state "
                       "directory). Contains hardware addresses")
        p.add_argument("--stop-at", choices=STOP_AT, metavar="STAGE",
                       help="end the process hard at a stage, for tests: " + ", ".join(STOP_AT))
        if name in ("rehearse", "update"):
            p.add_argument("--file", required=True, help="application image, such as firmware/rcp/build/rcp.bin")
            p.add_argument("--manifest", help="check the file against this manifest")
        p.set_defaults(run=board_command)
    p = commands.add_parser("check", help="check a release: exit status 0 or 1 and one line")
    p.add_argument("--manifest", required=True)
    p.add_argument("--file", required=True)
    p.add_argument("--tag", help="also compare with this Git tag")
    p.set_defaults(run=check_command)
    p = commands.add_parser("service", help="the Home Assistant app")
    p.add_argument("--fake-supervisor", metavar="URL", help="development: use this instead of the Supervisor")
    p.add_argument("--port", help="development: serial device of the board")
    p.add_argument("--data", metavar="DIR", help="instead of /data")
    p.add_argument("--release-dir", metavar="DIR", help="development: offer the release in this directory")
    p.set_defaults(run=service_command)
    return top


def main(arguments=None):
    args = parser().parse_args(arguments)
    _log_to_stderr(logging.INFO)
    try:
        return args.run(args)
    except InUse as e:
        print(f"refused: {e}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
