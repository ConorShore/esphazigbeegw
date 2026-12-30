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

from . import __version__, factory as factories, feed as feeds, flashproc, image as images, job, last4, newjob, newproc
from . import profile as profiles, redact, signature
from .service import Service
from .supervisor import Supervisor

STOP_AT = tuple(dict.fromkeys(flashproc.STAGES + tuple(s for s in job.STAGES if s != "switching")))
DEFAULTS = {"zigbee_app": "3ccd9485_ziggurat",
            "feed_url": "https://api.github.com/repos/ConorShore/esphazigbeegw/releases",
            "include_prereleases": False, "check_hours": 6, "new_board": "none"}
NEW_STOP_AT = tuple(dict.fromkeys(newproc.STAGES + newjob.STAGES))
NOT_CHECKED = "The signature is not checked (--unsigned)."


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
    """(path, Image, Proof) of --file after all checks."""
    path = pathlib.Path(args.file).resolve()
    data, manifest = path.read_bytes(), None
    if args.manifest:
        text = pathlib.Path(args.manifest).read_bytes()
        manifest = images.parse_manifest(text, profile=images.manifest_profile(text))
    image = images.check_firmware(data, manifest, profile=None if manifest else images.profile_of(data))
    if args.unsigned:
        return path, image, signature.UNSIGNED
    if not manifest:
        raise images.ManifestError("signature", "this file has no signature. Give --manifest with the files of the release "
                                   "next to it, or --unsigned for a build of your own.")
    proof = signature.read(pathlib.Path(args.manifest).parent, image.version)
    proof.check(image.version, {image.profile.manifest_file: text, manifest.file: data})
    return path, image, proof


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
        if args.unsigned:
            print(NOT_CHECKED, flush=True)

        def source(_progress):
            return _read_file(args)
    directory = pathlib.Path(args.data) if args.data else _state_directory()
    with _only_one(directory):
        return _run_job(args, op, source, directory, hardware, clock)


def _run_job(args, op, source, directory, hardware, clock):
    store = job.Store(directory)
    # An installation on a new board that was cut off is finished by its own rules, whatever comes next, and the guard for
    # it remembers why a board is silent
    new = newjob.OP in ((store.get("journal") or {}).get("op"), (store.get("result") or {}).get("op"))
    make, options = (newjob, {"command_line": True}) if new else (job, {})
    guard = make.Guard(store, hardware or make.Hardware(args.port, str(directory)), clock=clock, accept_board=True, **options)
    _begin(guard)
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


def _begin(guard):
    """Signals, and what an earlier command has left unfinished."""
    signal.signal(signal.SIGTERM, lambda *_: guard.terminate())
    signal.signal(signal.SIGINT, lambda *_: guard.terminate())
    if guard.journal or guard.store.get("unverified"):
        guard.recover()
        guard.finish()
        print("Earlier job: " + guard.result_text)


def new_command(args, hardware=None, clock=None):
    """new, examine. Exit status 0 if the firmware was installed, or the board could be examined."""
    profile = profiles.new_board(args.board)
    if not profile:
        known = profiles.PROFILES.get(args.board)
        reason = f"releases do not contain firmware for the {known.model}" if known else \
            "there is no such board. Known: " + ", ".join(p.board for p in profiles.PROFILES.values() if p.released)
        print(f"refused: {reason}", file=sys.stderr)
        return 1
    source = None
    if args.command == "new":
        try:
            factories.load(args.release_dir, profile, args.unsigned)
        except (OSError, images.ImageError, images.ManifestError) as e:
            print(f"refused: {_reason(e)}", file=sys.stderr)
            return 1
        if args.unsigned:
            print(NOT_CHECKED, flush=True)

        def source(_progress):
            return factories.load(args.release_dir, profile, args.unsigned)
    directory = pathlib.Path(args.data) if args.data else _state_directory()
    with _only_one(directory):
        guard = newjob.Guard(job.Store(directory), hardware or newjob.Hardware(args.port, str(directory)), clock=clock,
                             accept_board=True, new_board=profile, command_line=True)
        _begin(guard)
        guard.stop_at = args.stop_at
        return _run_new(guard, source, getattr(args, "erase", None))


def _run_new(guard, source, erase):
    token = None
    while guard.claim():
        guard.run_new(source, token, examine=source is None)
        waiting, token = guard.pending, None
        result = guard.store.get("result")
        print(guard.result_text, flush=True)
        if result["kind"] != "confirm" or not waiting:
            return 0 if result["op"] == newjob.OP and result["kind"] in ("ok", "blank", "contents") else 1
        if erase is None or erase.lower() != last4(waiting.mac):
            return 1
        print(f"--erase {last4(waiting.mac)} was given: the board is asked once more, then erased.", flush=True)
        erase, token = None, waiting.token  # once
    return 1


def _reason(e):
    return f"{pathlib.Path(e.filename or '').name}: {e.strerror}" if isinstance(e, OSError) else e


def _release_manifest(text, tag, profile):
    """(image.Manifest, whether boards in the field need a cable for this release), for the checks of the pipeline."""
    try:
        return images.parse_manifest(text, tag, profile=profile), False
    except images.ManifestError as e:
        if e.kind != "cable":
            raise
    # A correct release all the same: check the rest of it as if the flash layout were ours
    return images.parse_manifest(json.dumps({
        **json.loads(text), "requires_cable_flash": False,
        "partition_table_sha256": profile.partition_table_sha256}), tag, profile=profile), True


def check_factory_command(args):
    """The release pipeline's check of a factory package, with the one that a new board gets: one line, exit status 0 or
    1. Also for boards that are not released."""
    try:
        profile = profiles.PROFILES[args.board]
        text, sums, archive, _ = factories.read(args.release_dir, profile)
        manifest, by_cable = _release_manifest(text, None, profile)
        factories.check_sums(text, sums, archive, manifest)
        package = factories.unpack(archive, manifest, json.loads(text)["partition_table_sha256"])
    except (OSError, images.ManifestError, images.ImageError) as e:
        print(f"refused: {_reason(e)}")
        return 1
    print(f"ok: {package.version}, factory package for {profile.board}, boot loader of {len(package.bootloader)} octets"
          + (", to be installed by cable" if by_cable else ""))
    return 0


def check_command(args):
    """The release pipeline's check of a manifest and an image: one line, exit status 0 or 1. The manifest
    names the board."""
    try:
        text = pathlib.Path(args.manifest).read_bytes()
        manifest, by_cable = _release_manifest(text, args.tag, images.manifest_profile(text))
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


def _trust_key(text):
    """(name, entry for trust.KEYS) from NAME=FILE."""
    name, _, path = text.partition("=")
    try:
        if not signature.KEY_NAME.fullmatch(name):
            raise ValueError("the name of a key has 1 to 32 characters of a-z, 0-9 and -")
        return name, signature.public_key(pathlib.Path(path).read_text(encoding="ascii"))
    except OSError as e:
        raise argparse.ArgumentTypeError(f"{pathlib.Path(path).name}: {e.strerror}") from None
    except ValueError as e:  # UnicodeDecodeError, too
        raise argparse.ArgumentTypeError(str(e)) from None


def check_signature_command(args):
    """The release pipeline's check of the signature and of every file that it covers: one line, exit status 0 or 1. Every
    signature has to be good, while one is enough for the app itself. The keys are those that this app lists. Only here,
    where nothing is written, others can be given."""
    keys = dict(args.trust_key) if args.trust_key else signature.DEFAULT.keys
    try:
        found, signers = signature.check_folder(args.release_dir, signature.Trust(keys, {}), args.tag)
    except (OSError, images.ManifestError) as e:
        print(f"refused: {_reason(e)}")
        return 1
    print(f"ok: {found['version']}, commit {found['commit']}, {len(found['files'])} files, signed with {', '.join(signers)}")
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
    if args.unsigned and not (development and args.release_dir):
        print("--unsigned needs --fake-supervisor and --release-dir", file=sys.stderr)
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
    trust = signature.DEFAULT
    if args.unsigned:
        logging.warning(NOT_CHECKED)
    elif trust.keys:
        logging.info("release keys: %s", ", ".join(trust.keys))
    else:
        logging.info("no release key is listed: only release %s can be installed", ", ".join(trust.releases))
    store, clock = job.Store(directory), job.Clock()
    feed = feeds.Feed(options["feed_url"], store, directory / "cache", clock,
                      profile=lambda: profiles.stored(store.get("board")),
                      prereleases=options["include_prereleases"], check_hours=options["check_hours"],
                      http=feeds.LocalRelease(args.release_dir) if args.release_dir else None, unsigned=args.unsigned)
    new_board = profiles.new_board(options["new_board"])
    if options["new_board"] != "none":
        logging.info("new board: %s", new_board.board if new_board else "not one that releases contain, ignored")
    guard = newjob.Guard(store, newjob.Hardware(device, str(directory)), supervisor, clock=clock, new_board=new_board)
    service = Service(store, guard, feed, supervisor, clock=clock, ready=ready_file.touch, new_board=new_board)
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

def _add_unsigned(p, text="install a build of your own: do not check where it is from"):
    p.add_argument("--unsigned", action="store_true", help=text)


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
            p.add_argument("--manifest", help="the manifest of the release that the file is from. The other files of the "
                           "release, with its signature, have to be next to it")
            _add_unsigned(p)
        p.set_defaults(run=board_command)
    for name, text in (("examine", "what is on the flash of a new board; reads only"),
                       ("new", "install the firmware of a release on a new board. Erases it")):
        p = commands.add_parser(name, help=text)
        p.add_argument("--port", required=True, help="serial device of the board")
        p.add_argument("--board", required=True, help="which board it is, for example " + profiles.S3.board +
                       ". Only its chip and flash size can be checked")
        p.add_argument("--data", metavar="DIR", help="as for the other commands")
        p.add_argument("--stop-at", choices=NEW_STOP_AT, metavar="STAGE",
                       help="end the process hard at a stage, for tests: " + ", ".join(NEW_STOP_AT))
        if name == "new":
            p.add_argument("--release-dir", metavar="DIR", required=True, help="folder with the manifest, SHA256SUMS, the "
                           "factory package and the signature of one release, under the names that they have there")
            _add_unsigned(p)
            p.add_argument("--erase", metavar="LAST4", help="the last 4 digits of the board's address: erase it although "
                           "there is something on it")
        p.set_defaults(run=new_command)
    p = commands.add_parser("check-factory", help="check the factory package of a release: one line, status 0 or 1. "
                            "Does not look at the signature")
    p.add_argument("--release-dir", metavar="DIR", required=True)
    p.add_argument("--board", required=True, choices=tuple(profiles.PROFILES))
    p.set_defaults(run=check_factory_command)
    p = commands.add_parser("check-signature", help="check the signature of a release and all files that it covers: one "
                            "line, status 0 or 1")
    p.add_argument("--release-dir", metavar="DIR", required=True, help="folder with all files of the release and no other")
    p.add_argument("--tag", help="also compare with this Git tag")
    p.add_argument("--trust-key", metavar="NAME=FILE", action="append", type=_trust_key,
                   help="public key file (PEM) to use instead of the keys that the app lists")
    p.set_defaults(run=check_signature_command)
    p = commands.add_parser("check", help="check a release: exit status 0 or 1 and one line. Does not look at the "
                            "signature")
    p.add_argument("--manifest", required=True)
    p.add_argument("--file", required=True)
    p.add_argument("--tag", help="also compare with this Git tag")
    p.set_defaults(run=check_command)
    p = commands.add_parser("service", help="the Home Assistant app")
    p.add_argument("--fake-supervisor", metavar="URL", help="development: use this instead of the Supervisor")
    p.add_argument("--port", help="development: serial device of the board")
    p.add_argument("--data", metavar="DIR", help="instead of /data")
    p.add_argument("--release-dir", metavar="DIR", help="development: offer the release in this directory")
    _add_unsigned(p, "development: do not check the signature of the release in --release-dir")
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
