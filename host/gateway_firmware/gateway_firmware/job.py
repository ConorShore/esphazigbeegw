# SPDX-License-Identifier: AGPL-3.0-or-later
"""The guard: runs one job at a time, keeps the journal and makes sure that Zigbee comes back.

Whatever happens to a job, two things must hold at its end: the board runs a firmware that answered, and
the Zigbee app is in the state it had before. Both follow from what is on disk before each step:
- "journal" says how far the job got. recover() continues from there, in this process after an unexpected
  error or SIGTERM, or in the next one after a crash or a power failure.
- "start_zigbee" is set before the Zigbee app is stopped, and cleared only after it was seen running again.
- "unverified" is set if a switch was made but the firmware could not be tested or switched back, because the
  port was missing or busy or time ran out. The test is then made up for at the next start, when the service
  finds the board again, or in place of the next job.

Journal stages, each written before the step it names:
  preparing       download, checks; Zigbee still runs
  stopping        the Zigbee app is being stopped
  stopped         the board is ours and is asked for its version; before "install", "rehearse" and
                  "return" the firmware that runs is tested like a new one
  loader          a flash session; the slot that runs is not written
  writing         the other slot is being written
  switching       the choice of the slot may change from here on; "switch" holds what to undo
  verifying       the firmware that was selected is being tested
  switching_back  the switch is being undone
  starting        the result is known; the Zigbee app is being started

A slot is written only if the firmware in the other one passed the test in this job, or if its own firmware
cannot start or failed. "Failed" takes two failures, the second after a reset; for silence two, both after a
reset, as the chip may have been left in its loader. The same holds for a new firmware and for one returned to,
with one exception: a new firmware that reports a crash of its own is given up at once if the old one passed.
A port that fails, answers that come too slowly and a test that SIGTERM cut short say nothing about a firmware:
no slot is written because of them, and no text calls the firmware faulty.
"""
import errno
import json
import logging
import math
import os
import pathlib
import tempfile
import threading
import time

from . import board as boards, feed as feeds
from . import flashproc, image as images, last4, port as serial_port, profile as profiles, redact, spinel
from .supervisor import RUNNING, SupervisorError

log = logging.getLogger("gateway_firmware")

STAGES = ("preparing", "stopping", "stopped", "loader", "writing", "switching", "verifying",
          "switching_back", "starting")
OPS = ("install", "read", "probe", "rehearse", "return")
STOP_LIMIT, OPEN_LIMIT, OPEN_LIMIT_RECOVERY = 40, 15, 30
READ_LIMIT, ANSWER_LIMIT, START_READ_LIMIT = 5, 15, 6
TEST_LIMIT, TEST_LEAST = 30, 8  # a test after the first answer; a healthy board needs 5.3, a slow host more
FLASH_LIMIT = 200
# After SIGTERM, in seconds from the signal. s6 kills the process at 170 (timeout-kill).
STOP_BOARD, STOP_END = 120, 150  # no more work on the board; no more waiting for the Zigbee app
RESERVE_TEST, RESERVE_BACK = 70, 35  # kept for test and switch-back; for the switch-back alone
# Those, TEST_LIMIT and FLASH_LIMIT are for the S3 board with an image of 250 kB. For other boards Guard._times() and
# Guard._session_limit() work them out from what a session reads at 115200 baud, the lowest speed.
SLOWEST = 11000          # octets per second, a little less than the 11,520 of the line
LOADER_TIME, GO_TIME = 6, 10  # to enter the loader and start the stub; from "go" to the end of the session
BACK_MOST = STOP_BOARD - GO_TIME - 25  # a switch-back gets no more, or no time would be left for the test before it
RECHECKS, RECHECK_FIRST = 5, 10  # attempts of the service to make up for a test, RETRY_START apart
SWITCHED = ("switching", "verifying", "switching_back")
START_AT = (0, 5, 15, 30, 60)  # seconds; afterwards the service tries every RETRY_START
START_PATIENCE = 30            # after the last attempt
RETRY_START = 300
BOOT_GRACE = 90   # after a restart of the host the Supervisor starts the Zigbee app itself
HELD_LIMIT, HELD_EVERY = 120, 5
STOP_WATCH = 60   # a stop that failed may still take effect
BACK_ATTEMPTS = 3
TEXT_MAX = 255


# ---- world -------------------------------------------------------------------------------------------

class Call:
    """A function running in the background."""

    def __init__(self):
        self.done, self.error = False, None

    def run(self, function):
        try:
            function()
        except Exception as e:  # noqa: BLE001  the caller reads .error
            self.error = e
        self.done = True


class Clock:
    """Time and threads, in one place so that tests can replace them together."""
    monotonic = staticmethod(time.monotonic)
    sleep = staticmethod(time.sleep)
    time = staticmethod(time.time)  # last: it hides the module in this class

    def background(self, function):
        call = Call()
        threading.Thread(target=call.run, args=(function,), daemon=True).start()
        return call


class Store:
    """state.json: a dictionary that survives every kind of stop. Holds addresses: never publish it."""

    def __init__(self, directory):
        self.directory = pathlib.Path(directory)
        self._path = self.directory / "state.json"
        self._lock = threading.RLock()
        self._data = {}
        try:
            data = json.loads(self._path.read_text(encoding="utf-8"))
            if not isinstance(data, dict):
                raise ValueError("not an object")
            self._data = data
        except FileNotFoundError:
            pass
        except (OSError, ValueError) as e:
            log.error("the stored state cannot be read and is ignored (%s)", type(e).__name__)

    def get(self, key):
        with self._lock:
            return self._data.get(key)

    def update(self, strict=True, **changes):
        """Change keys and write the file atomically. In memory the change holds even if writing fails, which
        raises OSError if strict and is only logged otherwise."""
        with self._lock:
            self._data = {**self._data, **changes}
            try:
                self._write(json.dumps(self._data, indent=1))
            except OSError as e:
                if strict:
                    raise
                log.error("the state cannot be stored: %s", os.strerror(e.errno or 0))

    def _write(self, text):
        handle, temporary = tempfile.mkstemp(dir=self.directory, prefix=".state-")  # mode 0600
        try:
            with os.fdopen(handle, "w", encoding="utf-8") as f:
                f.write(text)
                f.flush()
                os.fsync(f.fileno())
            os.replace(temporary, self._path)
        except BaseException:
            pathlib.Path(temporary).unlink(missing_ok=True)
            raise
        directory = os.open(self.directory, os.O_RDONLY)
        try:
            os.fsync(directory)
        finally:
            os.close(directory)


class Link:
    """An open serial port with the running firmware behind it."""

    def __init__(self, rcp):
        self._rcp = rcp

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self._rcp.close()

    def identity(self, within):
        """spinel.Identity, or None if there is no answer within so many seconds. PortError, also for an answer
        that is not complete: that is no silence."""
        try:
            return spinel.read_identity(self._rcp, within)
        except (spinel.PortFailed, spinel.Incomplete) as e:
            raise serial_port.PortError(5, str(e)) from None
        except spinel.SpinelError:
            return None

    def verify(self, ncp_version, hwaddr, within=ANSWER_LIMIT, limit=TEST_LIMIT):
        """spinel.Identity or spinel.VerifyError. within: for the first answer; limit: for the rest."""
        return spinel.verify(self._rcp, ncp_version, hwaddr, answer_within=within, limit=limit)


class Hardware:
    """The board, as far as the guard needs it."""
    sysfs = pathlib.Path("/sys/dev/char")

    def __init__(self, path, boot_area_dir=None):
        self.path, self._boot_area_dir = path, boot_area_dir

    def link(self, baud):
        """Link. PortBusy, PortError."""
        try:
            return Link(spinel.open_rcp(self.path, baud))
        except spinel.SpinelError as e:
            raise serial_port.PortError(5, str(e)) from None

    def reset(self):
        serial_port.reset_board(self.path)

    def held(self):
        return serial_port.is_held(self.path)

    def is_same(self, path):
        """Whether the path leads to our device. PortError if ours is missing."""
        ours = serial_port.device_number(self.path)
        try:
            return ours == serial_port.device_number(path)
        except serial_port.PortError:
            return False

    def usb_file(self, name):
        """What the kernel says about the USB device behind the port: "idVendor", "idProduct", "devnum". OSError if there is
        none, as on macOS. The device is the nearest folder above the port that has an ID: one step up from a ttyACM, two
        from a ttyUSB, whose port has a folder of its own below the USB interface."""
        major, minor = serial_port.device_number(self.path)
        port = (self.sysfs / f"{major}:{minor}" / "device").resolve(strict=True)
        for folder in (port, *port.parents):
            if (folder / "idVendor").is_file():
                return (folder / name).read_text().strip()
        raise FileNotFoundError(errno.ENOENT, "not a USB device")

    def connection(self):
        """A text that changes when the board is unplugged and plugged in, None while it is missing.
        UNVERIFIED-HW: that the number of the USB device is found this way in a container."""
        try:
            major, minor = serial_port.device_number(self.path)
            try:
                number = self.usb_file("devnum")
            except OSError:
                number = f"inode {os.stat(self.path).st_ino}"
        except OSError:
            return None
        return f"{major}:{minor} {number}"

    def flash(self, request, timeout=FLASH_LIMIT, **options):
        """flashproc.run()"""
        return flashproc.run({"port": self.path, "boot_area_dir": self._boot_area_dir, **request},
                             timeout=timeout, **options)


def boot_id():
    """Changes at every start of the machine; "" where there is no such thing."""
    try:
        return pathlib.Path("/proc/sys/kernel/random/boot_id").read_text().strip()
    except OSError:
        return ""


# ---- texts --------------------------------------------------------------------------------------------

AGAIN = " Press Install to try again."
APP_DOWN = "the Zigbee app did not start. Open Settings, Apps, Ziggurat Zigbee Server and press Start."
ZIGBEE_DOWN = "T" + APP_DOWN[1:]
NO_ANSWER = "The board does not answer. Unplug it, plug it in again and press Install."
DIFFERENT_BOARD = 'A different board is plugged in. Press "Read version from board" to accept it.'
NOT_PREPARED = "This board has a different flash layout. It must be flashed once by cable."
NO_PREVIOUS = "There is no earlier firmware on the board to return to."

# {not_}: "Not installed: " or what fits the job. A text without it is the same for every job.
_FAILURES = {
    "bad_download": "{not_}the downloaded file is damaged or incomplete. Nothing was changed." + AGAIN,
    "offline": "{not_}GitHub could not be reached. Nothing was changed. Check the internet connection and try "
               "again.",
    "wrong_file": "{not_}this file is not firmware for this gateway. Nothing was changed.",
    "newer_app": 'Version {version} needs a newer "Zigbee Gateway Firmware" app. Update that app first.',
    "cable": "Version {version} must be installed once by cable from a computer. See the release page.",
    "signature": '{not_}this release has no valid signature of this project. Nothing was changed. Update the "Zigbee '
                 'Gateway Firmware" app and try again. If that does not help, report it.',
    "settings": "{not_}the Ziggurat app uses a different serial device than this app. Choose the same device "
                "in both apps.",
    "port_busy": "{not_}another program is using the board. Nothing was changed.",
    "loader": "{not_}the board could not be switched to update mode. The old firmware is running.",
    "write_failed": "{not_}writing the new firmware failed. The old firmware is running." + AGAIN,
    "no_answer": NO_ANSWER,
    "different_board": DIFFERENT_BOARD,
    "layout": NOT_PREPARED,
    "no_previous": NO_PREVIOUS,
    # The specification has no text for the following.
    "supervisor": "{not_}the Home Assistant Supervisor gave no usable answer about the Zigbee app. Nothing was "
                  "changed." + AGAIN,
    "not_stopped": "{not_}the Zigbee app could not be stopped. Nothing was changed." + AGAIN,
    "not_verified": "{not_}the old firmware answers, but did not pass the check afterwards.",
    "not_healthy": "{not_}the firmware that runs did not pass the check, and the other one on the board, which "
                   "would be overwritten, may be the only good one. Nothing was changed.",
    "not_newer": "{not_}the gateway runs {running}, and {version} is not newer. Nothing was changed.",
    "wrong_chip": "{not_}this is not a board that this app can update. Nothing was changed.",
    "wrong_firmware": "{not_}the firmware on the board says that it is for another kind of board than the one that is "
                      "plugged in. Nothing was changed. Flash the right firmware by cable, or report this.",
    "unrecognised": "{not_}the board runs firmware that this app does not recognise. Nothing was changed. It must be "
                    "flashed once by cable.",
    "boot_area": "The boot area of the board is damaged and could not be repaired. Leave the board plugged in: "
                 "after a power loss it will not start until it is flashed by cable.",
    "not_restored": "{version} did not start correctly, and the earlier firmware could not be restored. Press "
                    "Install to try again, or flash the board by cable.",
    "connection": "{not_}the connection to the board broke. Nothing was changed." + AGAIN,
    "slow": "{not_}the firmware could not be checked, because its answers came too slowly. Try again when this "
            "computer is less busy.",
    "slow_open": "The firmware could not be checked, because its answers came too slowly. Press \"Read version from "
                 "board\" when this computer is less busy.",
    "untested": "The firmware could not be checked, because the connection to the board broke. Press \"Read "
                "version from board\".",
    "unchecked": "The firmware could not be checked, because another program is using the board. Press \"Read "
                 "version from board\".",
}
_NOT = {"install": "Not installed: ", "read": "Version not read: ", "probe": "Connection test failed: ",
        "rehearse": "Rehearsal failed: ", "return": "Not changed: "}
_JOB = {"install": "The update", "read": "Reading the version", "probe": "The connection test",
        "rehearse": "The rehearsal", "return": "The return to the previous firmware"}
_ACTIVITY = {"install": "Updating to {version}", "read": "Reading the version from the board",
             "probe": "Testing the connection to the board", "rehearse": "Rehearsing an update",
             "return": "Returning to the previous firmware"}


# Not true any more once the tool has changed to the other firmware on the board
_UNCHANGED = ("Nothing was changed.", "The old firmware is running.")
_HEALED = "The firmware that ran before was faulty, so the gateway now runs {}."


def day(when):
    return time.strftime("%d %b", time.localtime(when)).lstrip("0")


def moment(when):
    return day(when) + time.strftime(", %H:%M", time.localtime(when))


def cut(text, limit=TEXT_MAX):
    if len(text) <= limit:
        return text
    return text[:limit - 3].rsplit(" ", 1)[0].rstrip() + "..."


def render(result):
    """The text for a result: "op", "kind", "version" (of the job), "running", "at", "zigbee",
    "healed" (the job went on with the other firmware on the board, because the running one was faulty)."""
    op, kind, zigbee = result["op"], result["kind"], result.get("zigbee")
    version, running = result.get("version"), result.get("running")
    if kind == "ok":
        if zigbee == "down":
            return "The firmware is fine, but " + APP_DOWN
        if op == "install" and zigbee == "started":
            return (f"Firmware {version} is installed and the Zigbee app is running, but Home Assistant has not "
                    "reconnected yet. If devices stay unavailable, open Settings, Devices & services, Zigbee Home "
                    "Automation and choose Reload.")
        text = {"install": f"Updated to {version}", "return": f"Returned to {running}",
                "read": f"The board runs firmware {running or 'that is not from this project'}, read",
                "probe": f"The connection test passed with firmware {running}",
                "rehearse": f"The rehearsal with {version} passed. {running} keeps running. Finished",
                }[op] + f" on {moment(result['at'])}."
        return text + (" Zigbee is running again." if zigbee == "running" else "")
    if kind == "interrupted":
        text = f"{_JOB[op]} was interrupted."
        if running:
            text += f" The gateway is running {running}."
        if op == "install":
            text += AGAIN
    elif kind == "switched_back":
        text = f"{version} did not start correctly, so {running} was restored. Please report this."
    else:
        text = _FAILURES[kind].format(not_=_NOT[op], version=version, running=running)
        if result.get("healed"):
            healed = _HEALED.format(running or "the other one on the board")
            for sentence in _UNCHANGED:
                text = text.replace(sentence, healed)
            if kind == "slow":
                text = text.replace(" Try again", f" {healed} Try again")
        if op != "install" and kind != "no_answer":
            text = text.replace(AGAIN, " Try again.")
    if zigbee == "down":
        text += " " + ZIGBEE_DOWN
    return cut(text)


# ---- guard ----------------------------------------------------------------------------------------------

class Stop(Exception):
    """The job ends with this kind of result. known: extra fields of the result."""

    def __init__(self, kind, **known):
        self.kind, self.known = kind, known
        super().__init__(kind)


class Cancelled(Exception):
    """SIGTERM before the point of no return."""


_BOARD_KINDS = {"port_busy": "port_busy", "port": "no_answer", "no_loader": "loader", "link": "loader",
                "wrong_chip": "wrong_chip", "wrong_image": "wrong_file",
                "wrong_firmware": "wrong_firmware", "different_board": "different_board", "layout": "layout",
                "write_failed": "write_failed", "boot_area_restored": "write_failed",
                "boot_area_damaged": "boot_area", "unrecognised": "unrecognised", "no_previous": "no_previous",
                "not_answering": "no_answer", "not_healthy": "not_healthy"}


class Guard:
    """supervisor: None if there is no Zigbee app to stop (command line). accept_board: take whatever board is
    plugged in (command line); otherwise only the job "read" accepts another one than before.
    die(status): ends the process at stop_at."""

    def __init__(self, store, hardware, supervisor=None, *, clock=None, boot=None,
                 accept_board=False, stop_at=None, die=os._exit):
        self.store, self.hw, self.supervisor = store, hardware, supervisor
        self.clock = clock or Clock()
        self._boot = boot_id() if boot is None else boot
        self._accept_board = accept_board
        self.stop_at, self._die = stop_at, die
        self._terminate = threading.Event()
        self._stop_from = None  # monotonic time of the first terminate()
        self._interruptible = False
        self._claim = threading.Lock()
        self._stop_call = None
        self.busy = False     # a job runs or the Zigbee app is being started
        self.percent = None   # of a job; None while there is none or it is only a late start of Zigbee
        self.activity = ""
        self.probed = None    # what the last flash session of "probe" or "rehearse" found
        self._verified = None  # Identity of the firmware that passed the last test, or was gone back to
        self._doubt = None    # why None from the last _answer() does not mean silence: a kind of result
        self._image = None    # the one that the job writes
        self._newer_only = None  # the image, if it may only replace an older version
        self._damaged = False  # a session of this process left the boot area damaged

    # -- outside view --

    def terminate(self):
        """SIGTERM: back out if the firmware has not been switched, else finish within STOP_END."""
        if self._stop_from is None:
            self._stop_from = self.clock.monotonic()
        self._terminate.set()

    @property
    def result_text(self):
        result = self.store.get("result")
        if not result or result.get("zigbee") is None:
            return ""
        try:
            return render(result)
        except KeyError:  # stored by another version of the app
            return ""

    def claim(self, last=False):
        """Become busy, or return False. The caller must then call run() or resume(). After terminate() only
        with `last`, to finish what was begun."""
        with self._claim:
            if self.busy or self._terminate.is_set() and not last:
                return False
            self.busy = True
            return True

    def _release(self):
        self.percent, self.activity = None, ""
        self._interruptible = False
        self.busy = False

    def run(self, op, source=None, newer_only=False):
        """One claimed job from beginning to end. source(progress) -> (path, image.Image, signature.Proof) for "install" and
        "rehearse". newer_only: do not install over the same or a newer version. Failures end up in the result, not in an exception."""
        try:
            self.percent, self._image = 0, None
            try:
                if self.store.get("unverified"):  # first things first, whatever was asked for
                    self.activity = "Checking the firmware on the board"
                    self._take_up(result=None)
                    self._recover()
                else:
                    self._interruptible = True
                    self._work(op, source, newer_only)
            except Stop as e:
                self._conclude(e.kind, **e.known)
            except Cancelled:
                log.info("told to stop: the job is given up")
                self.recover()
            except Exception as e:  # noqa: BLE001  the Zigbee app must be started again
                log.error("the job failed: %s", redact(f"{type(e).__name__}: {e}"))
                self.recover()
            self.finish()
        finally:
            self._release()

    def resume(self, attempts=START_AT):
        """Claimed: what is left after recover(), or another attempt to start the Zigbee app."""
        try:
            self.finish(attempts)
        finally:
            self._release()

    # -- small steps --

    @property
    def journal(self):
        return self.store.get("journal") or {}

    def _stage(self, stage, strict=True, top=None, fresh=False, **changes):
        """Write the journal. strict: without it the step must not be taken. top: other keys of the store.
        fresh: forget the journal of the last job."""
        journal = {**({} if fresh else self.journal), "stage": stage, **changes}
        self.store.update(strict, journal=journal, **(top or {}))
        log.info("%s: %s", self.journal.get("op"), stage.replace("_", " "))
        if stage == self.stop_at and stage not in flashproc.STAGES:  # those end the child first
            self._die(flashproc.STOPPED)

    def _show(self, percent):
        if self.percent is not None:
            self.percent = max(self.percent, percent)

    def _left(self, reserve=0):
        """Seconds left for work on the board, less those to keep for later. None: no limit, we need not stop."""
        if self._stop_from is None:
            return None
        return max(0, self._stop_from + STOP_BOARD - reserve - self.clock.monotonic())

    def _limit(self, seconds, reserve=0):
        left = self._left(reserve)
        return seconds if left is None else min(seconds, left)

    def _times(self):
        """(seconds to keep for the switch-back, for the test and the switch-back, for a test after the first answer).
        The switch-back reads all of the firmware that it goes back to, and the boot area twice."""
        left = self.journal.get("left") or {}
        if profiles.of_version(left.get("ncp_version")) in (None, profiles.S3):
            return RESERVE_BACK, RESERVE_TEST, TEST_LIMIT
        reads = left["size"] + 2 * boards.BOOT_AREA_SIZE + 6 * boards.SECTOR
        back = min(BACK_MOST, max(RESERVE_BACK, LOADER_TIME + math.ceil(reads / SLOWEST)))
        # A test may have begun just before the signal, and still has to end in time
        return back, min(back + RESERVE_TEST - RESERVE_BACK, STOP_BOARD - GO_TIME), \
            min(TEST_LIMIT, STOP_BOARD - back - ANSWER_LIMIT - 5)

    def _session_limit(self):
        """Seconds for a flash session that we need not end early: enough to read two full slots and to write."""
        switch = self.journal.get("switch") or {}
        profile = self._image.profile if self._image else \
            profiles.of_version(switch.get("ncp_version")) or profiles.stored(self.store.get("board"))
        if profile is profiles.S3:
            return FLASH_LIMIT
        octets = 2 * profile.slot_size + (self._image.size if self._image else 0) + 8 * boards.BOOT_AREA_SIZE
        return max(FLASH_LIMIT, LOADER_TIME + 40 + math.ceil(octets / SLOWEST))

    def _over(self, begin, seconds):
        """Whether so many seconds have passed since `begin`, or no time is left."""
        return self.clock.monotonic() - begin >= seconds or self._left() == 0

    def _check_terminate(self):
        if self._interruptible and self._terminate.is_set():
            raise Cancelled

    def _sleep(self, seconds):
        self.clock.sleep(seconds)
        self._check_terminate()

    def _zigbee_state(self):
        """State of the Zigbee app, "" if the Supervisor does not say, None if there is no such app."""
        if not self.supervisor:
            return None
        try:
            return str(self.supervisor.info().get("state") or "")
        except SupervisorError as e:
            log.warning("%s", e)
            return ""

    def _link(self, within=OPEN_LIMIT):
        """The open port. While another program has it, or it is missing (the USB bridge may just be coming
        back), try again; if that is the Zigbee app, which somebody started meanwhile, stop it once more.
        PortBusy, PortError."""
        baud = self.journal.get("baud") or spinel.BAUD
        for last in (False, True):
            begin = self.clock.monotonic()
            while True:
                try:
                    return self.hw.link(baud)
                except serial_port.PortError as e:
                    if self._over(begin, within):
                        if last or not isinstance(e, serial_port.PortBusy) or self._zigbee_state() not in RUNNING:
                            raise
                        break
                self._sleep(0.5)
            self._stop_zigbee()

    def _answer(self, again=True):
        """Identity of the firmware that runs, or None. again: ask once more, after a reset, if the board is
        silent or the port fails. After None, self._doubt tells whether it was really silent (or is missing)."""
        self._doubt, silent = None, 0
        for last in (False, True) if again else (True,):
            within = self._limit(ANSWER_LIMIT)
            hurry = within < READ_LIMIT  # told to stop, and hardly any time left
            try:
                with self._link() as link:
                    identity = link.identity(max(1, within))
                if identity:
                    self._doubt = None
                    return identity
                silent += 1
                if hurry:
                    self._doubt = "interrupted"
                elif silent == 2:
                    self._doubt = None  # else as it is: silent once and a port that failed prove nothing
                if last or hurry:
                    return None
                self._reset(strict=True)
            except (serial_port.PortBusy, Stop):
                self._doubt = "unchecked"
                return None
            except serial_port.PortError as e:
                log.warning("asking the board: %s", redact(e))
                self._doubt = None if e.errno == errno.ENOENT else "untested"
                if last or hurry:
                    return None
        return None

    def _lost(self):
        """The Stop for a connection that broke before any flash session. Only a board that is silent or missing
        now, too, is said not to answer."""
        identity = self._answer()
        if identity:
            return Stop("connection", running=identity.firmware_version)
        return Stop({"unchecked": "port_busy", "untested": "connection"}.get(self._doubt, self._doubt or "no_answer"))

    def _reset(self, strict=False):
        """strict: PortBusy or PortError if it was not possible."""
        for attempt in range(3):
            try:
                return self.hw.reset()
            except serial_port.PortError as e:
                log.warning("reset: %s", redact(e))
                error = e
            self.clock.sleep(1)
        if strict:
            raise error

    # -- the Zigbee app --

    def _check_zigbee(self):
        """Its settings: (baud, runs)."""
        if not self.supervisor:
            if self.hw.connection() is None:  # a mistyped path, for instance: do not wait for it
                raise Stop("no_answer")
            return spinel.BAUD, False
        try:
            info = self.supervisor.info()
        except SupervisorError as e:
            log.error("%s", e)
            raise Stop("supervisor") from None
        options = info.get("options")
        if not isinstance(options, dict) or options.get("network_address") or not options.get("device"):
            raise Stop("settings")
        try:
            if not self.hw.is_same(str(options["device"])):
                raise Stop("settings")
        except serial_port.PortError:
            raise Stop("no_answer") from None
        try:
            baud = int(options.get("baudrate") or spinel.BAUD)
        except (TypeError, ValueError, OverflowError):
            baud = spinel.BAUD
        return baud, info.get("state") in RUNNING

    def _stop_zigbee(self):
        """Stop it, if it runs, after noting that it has to be started again. Stop("not_stopped")."""
        begin = self.clock.monotonic()
        while (state := self._zigbee_state()) not in RUNNING:
            if state in (None, "stopped", "error"):
                return
            if self._over(begin, STOP_LIMIT):  # never stop what we do not know to be running
                raise Stop("not_stopped")
            self._sleep(1)
        if not self.store.get("start_zigbee"):
            self.store.update(start_zigbee=True, boot_id=self._boot)
        call = self._stop_call = self.clock.background(self.supervisor.stop)
        begin = self.clock.monotonic()
        while True:
            state = self._zigbee_state()
            if state in ("stopped", "error"):
                return
            if call.done and call.error:
                log.error("stopping the Zigbee app: %s", redact(call.error))
                raise Stop("not_stopped")
            if self._over(begin, STOP_LIMIT):
                raise Stop("not_stopped")
            self._sleep(1)

    def finish(self, attempts=START_AT):
        """Start the Zigbee app if it ran before, see the radio come back, complete the result, clear the
        journal. After an unexpected error once more; then the service tries again later."""
        self._interruptible = False
        for attempt in range(2):
            try:
                return self._finish(attempts)
            except Exception as e:  # noqa: BLE001  tried once more, then later
                log.error("the end of the job failed: %s", redact(f"{type(e).__name__}: {e}"))

    def _finish(self, attempts):
        result = self.store.get("result")
        if self.store.get("start_zigbee"):
            failed_stop = bool(result) and result["kind"] == "not_stopped"
            zigbee = self._start_zigbee(attempts, STOP_WATCH if failed_stop else 0)
        else:
            zigbee = "off"
        self._show(100)
        changes = {"result": {**result, "zigbee": zigbee}} if result else {}
        self.store.update(strict=False, journal=None, start_zigbee=zigbee == "down", **changes)
        if result:
            log.info("%s", self.result_text)

    def _start_zigbee(self, attempts, watch):
        """"running": the app has the serial port open. "started": it runs, but has not opened it within
        HELD_LIMIT (it does so when Home Assistant connects). "unseen": it runs, and we were told to stop.
        "down": it does not run."""
        clock = self.clock

        def ended():
            return self._stop_from is not None and clock.monotonic() >= self._stop_from + STOP_END
        begin = clock.monotonic()
        while self._stop_call and not self._stop_call.done and not self._over(begin, STOP_WATCH):
            clock.sleep(1)  # or it would stop what is started here
        self._stop_call = None
        if self.store.get("boot_id") != self._boot:
            begin = clock.monotonic()
            while self._zigbee_state() not in RUNNING and clock.monotonic() - begin < BOOT_GRACE \
                    and not self._terminate.is_set():
                clock.sleep(1)
        begin, waiting = clock.monotonic(), list(attempts)
        while self._zigbee_state() not in RUNNING:
            passed = clock.monotonic() - begin
            if waiting and passed >= waiting[0]:
                waiting.pop(0)
                clock.background(self._start_call)
            elif ended() or not waiting and passed >= attempts[-1] + START_PATIENCE:
                return "down"
            clock.sleep(1)
        self._show(95)
        begin = tried = clock.monotonic()
        while True:
            now = clock.monotonic()
            state = self._zigbee_state()
            if state in ("stopped", "error"):
                if now - begin >= HELD_LIMIT or ended():
                    return "down"
                if now - tried >= 15:
                    tried = now
                    clock.background(self._start_call)
            elif self._terminate.is_set():
                return "unseen"
            elif now - begin >= HELD_LIMIT:
                return "started"
            elif state in RUNNING and now - begin >= watch and self._is_held():
                return "running"
            clock.sleep(HELD_EVERY)

    def _start_call(self):
        try:
            self.supervisor.start()
        except SupervisorError as e:
            log.warning("starting the Zigbee app: %s", e)

    def _is_held(self):
        try:
            return self.hw.held()
        except serial_port.PortError:
            return False

    # -- the board --

    def _recognise(self, identity, accept=False):
        """What to store about a firmware that answered. Stop("different_board")."""
        hwaddr, board = identity.hwaddr.hex(), self.store.get("board")
        profile = profiles.of_version(identity.ncp_version)
        changes = {}
        if not board or board["hwaddr"] != hwaddr:
            if board and not accept:
                raise Stop("different_board")
            if board:
                log.info("another board: ...%s", last4(hwaddr))
            # the firmware makes HWADDR from the chip's MAC: sdr_ops.c, factory_eui64()
            mac = hwaddr[:6] + hwaddr[10:] if hwaddr[6:10] == "fffe" else None
            changes.update(board={"hwaddr": hwaddr, "mac": mac, **profiles.record(profile)}, previous=None)
        elif profile and profile is not profiles.stored(board):
            changes["board"] = self._with_profile(board, profile)
        changes["reading"] = {"version": identity.firmware_version, "at": self.clock.time(),
                              "connection": self.hw.connection()}
        return changes

    @staticmethod
    def _with_profile(board, profile):
        return {**{k: v for k, v in board.items() if k != "profile"}, **profiles.record(profile)}

    def _flash(self, request, *, cancel=True, keep=False):
        """A flash session with the journal around it. keep: if we have to stop, keep time for the test and the
        switch-back."""
        journal = self.journal

        def progress(line):
            if cancel:
                self._show(line["percent"])
                if line["stage"] == "write" and self.journal["stage"] == "loader":
                    self._stage("writing", top={"previous": None})  # its slot is being overwritten

        def left(slot):
            self.store.update(journal={**self.journal, "left": slot})

        def switch(record):
            heal = journal["op"] == "install" and self.journal["stage"] == "loader"
            self._stage("switching", switch=record, heal=heal)
            return True

        if self.stop_at in flashproc.STAGES:
            request = {**request, "stop_at": self.stop_at}
        done = self.hw.flash({**request, "bound_mac": journal.get("mac")}, on_progress=progress, on_left=left,
                             on_switch=switch, on_log=lambda text: log.info("%s", text),
                             cancel=self._terminate if cancel else None,
                             time_left=lambda: self._left(self._times()[1] if keep else 0),
                             timeout=self._session_limit())
        if done.returncode == flashproc.STOPPED and "stop_at" in request:
            self._die(flashproc.STOPPED)
        if not done.ok:
            log.warning("flash session: %s", done.code)
        self._damaged |= done.code == "boot_area_damaged"
        if done.needs_reset:
            self._reset()
        self._learn(done, bool(request.get("answered")))
        return done

    def _learn(self, done, answered):
        """What a session found out about the board, unless it may be a stranger that is only plugged in. answered: its
        firmware did, so that the stored board, if any, is this one."""
        mac, board = done.fields.get("mac"), self.store.get("board")
        profile = profiles.PROFILES.get(done.fields.get("board"))  # only with the flash layout of a gateway
        if not mac or done.code in ("different_board", "wrong_firmware"):
            return
        if done.code == "wrong_image" and not (profile and (answered or not board or board["mac"] == mac)):
            return
        if not self.journal.get("mac"):
            self._learn_mac(mac)
        board = self.store.get("board")
        if profile and profile is not profiles.stored(board):
            # The firmware did not tell. If it never answered there is no entry yet: HWADDR as in _recognise()
            board = board or {"hwaddr": mac[:6] + "fffe" + mac[6:], "mac": mac}
            self.store.update(strict=False, board=self._with_profile(board, profile))

    def _learn_mac(self, mac):
        """The session was not bound to a chip: HWADDR did not tell its MAC, or nothing answered."""
        board = self.store.get("board")
        if board and board["mac"] and board["mac"] != mac:  # command line only
            board = None
            self.store.update(strict=False, board=None, previous=None)
        elif board and not board["mac"]:
            self.store.update(strict=False, board={**board, "mac": mac})
        self.store.update(strict=False, journal={**self.journal, "mac": mac})

    def _verify(self, ncp_version):
        """Section 5.4 of the specification: Identity, VerifyError, PortBusy or PortError."""
        hwaddr = self.journal.get("hwaddr")
        with self._link() as link:
            back, _, limit = self._times()
            return link.verify(ncp_version, bytes.fromhex(hwaddr) if hwaddr else None,
                               max(1, self._limit(ANSWER_LIMIT, back)), max(TEST_LEAST, self._limit(limit, back)))

    def _conclude(self, kind, top=None, **known):
        """The job is decided. Everything about its outcome is stored in one write. No job but the one that
        makes up for a test begins while there is an "unverified", so it ends here unless `top` has one."""
        journal = self.journal
        reading = (top or {}).get("reading") or self.store.get("reading") or {}
        result = {"op": journal.get("op", "read"), "kind": kind, "version": journal.get("version"),
                  "running": reading.get("version"), "at": self.clock.time(), "zigbee": None,
                  "healed": bool(journal.get("healed")), **known}
        self._stage("starting", strict=False, top={"unverified": None, **(top or {}), "result": result})

    def _conclude_with(self, identity, kind):
        """Conclude a job with what _answer() found: the firmware that answers now, silence, or neither."""
        if identity is None:
            # No longer known: the card then offers Install, as the text says
            return self._conclude(self._doubt or "no_answer", {"reading": None}, running=None)
        try:
            return self._conclude(kind, self._recognise(identity, self._accept_board))
        except Stop as e:
            return self._conclude(e.kind)

    # -- jobs --

    def _work(self, op, source, newer_only):
        """Ends with a conclusion or an exception."""
        self._damaged, self._doubt = False, None
        self._newer_only = None
        self.activity = _ACTIVITY[op].format(version="the new firmware")
        self._stage("preparing", top={"result": None}, fresh=True, op=op)
        previous, image = self.store.get("previous"), None
        if op == "return" and not previous:
            raise Stop("no_previous")
        request = {}
        if op in ("install", "rehearse"):
            path, image, proof = self._fetch(source)
            self._image = image
            request = {"image": str(path), "image_sha256": image.sha256, "proof": proof.as_dict()}
            self._newer_only = image if newer_only else None
            self._stage("preparing", version=image.version)
            self.activity = _ACTIVITY[op].format(version=image.version)
        elif op == "return":
            request = {"previous_sha256": previous["sha256"]}
            self._stage("preparing", version=previous["version"])
        self._show(12)
        self._check_terminate()
        baud, runs = self._check_zigbee()

        self._show(14)
        runs = runs or bool(self.store.get("start_zigbee"))  # still down since an earlier job
        self._stage("stopping", baud=baud, top={"start_zigbee": runs, "boot_id": self._boot})
        self._stop_zigbee()
        self._stage("stopped")
        self._show(16)
        identity = self._first_answer()

        known = {}
        if identity:
            known = self._recognise(identity, op == "read" or self._accept_board)
            self.store.update(**known)
        if op == "read":
            return self._conclude("ok") if identity else self._conclude_with(None, "ok")
        if not identity and op in ("probe", "rehearse"):
            return self._conclude_with(None, "ok")
        if identity:
            profile = profiles.of_version(identity.ncp_version)
            if image and profile and profile is not image.profile:
                raise Stop("wrong_file")
            self._require_older(identity)
        board = self.store.get("board") or {}
        if not identity and self._accept_board:
            board = {}  # it may be any board
        self._stage("stopped", hwaddr=board.get("hwaddr"), mac=board.get("mac"))

        request.update(op=op, answered=identity.ncp_version if identity else None)
        if op == "probe":
            return self._try_out(request)
        request["failed"] = False
        if identity:
            request.update(self._examine(identity.ncp_version))
            self._check_terminate()
        if op == "rehearse":
            return self._try_out({**request, "answered": identity.ncp_version})
        self._change(request)

    def _first_answer(self):
        """Identity of the firmware that runs. None after three times silence, twice right after a reset: once
        proves nothing, a session that was killed may have left the chip in its loader."""
        try:
            for within in (READ_LIMIT, ANSWER_LIMIT, ANSWER_LIMIT):
                if within != READ_LIMIT:
                    log.info("no answer: asking again after a reset")
                    self._reset(strict=True)
                with self._link() as link:
                    self._show(18)
                    identity = link.identity(within)
                self._check_terminate()
                if identity:
                    return identity
        except serial_port.PortBusy:
            raise Stop("port_busy") from None
        except serial_port.PortError:
            raise self._lost() from None
        return None

    def _require_older(self, identity):
        """Stop("not_newer"): the card offers only what is newer, but it may not have known the version."""
        if self._newer_only and not feeds.newer(self._newer_only, identity.firmware_version):
            raise Stop("not_newer")

    def _test(self, ncp_version, what, enough=lambda error: False):
        """Test the firmware that runs until there is a verdict: once if it passes, else again after a reset.
        Returns the verdict and the last VerifyError, or None:
        "ok"         self._verified is what answered
        "failed"     twice; silence counts only after a reset of ours. Or once, if enough(error) says so
        "slow"       twice not finished in time, which may be the fault of this computer
        "away"       the port failed twice
        "unchecked"  another program has the port
        "late"       it failed, but there is no time to ask again: we were told to stop"""
        counts, again = {"failed": 0, "slow": 0, "away": 0}, False
        while True:
            error = None
            try:
                if again:
                    self._reset(strict=True)
                self._verified = self._verify(ncp_version)
                return "ok", None
            except spinel.VerifyError as e:
                error, verdict = e, {"port": "away", "slow": "slow"}.get(e.kind, "failed")
                log.warning("test of the %s firmware: %s", what, redact(e))
                if enough(e):
                    return "failed", e
            except (serial_port.PortBusy, Stop) as e:
                log.warning("test of the %s firmware: %s", what, redact(e))
                return "unchecked", None
            except serial_port.PortError as e:
                verdict = "away"
                log.warning("test of the %s firmware: %s", what, redact(e))
            if again or verdict != "failed" or error.kind != "no_answer":
                counts[verdict] += 1
            if counts[verdict] == 2:
                return verdict, error
            self._check_terminate()
            if self._terminate.is_set():
                return "late" if verdict == "failed" else verdict, error
            again = True

    def _examine(self, answered):
        """Test the firmware that runs like a new one, before the other slot is given up for it: one that
        answers may still have no working radio. Returns "answered" and "failed" for the flash session. Without
        a verdict the job ends."""
        verdict, error = self._test(answered, "running", lambda e: e.kind == "wrong_board")
        if verdict == "ok":
            return {"answered": answered, "failed": False}
        if verdict == "failed":
            if error.kind == "wrong_board":
                raise Stop("different_board")
            return {"answered": error.version, "failed": True}
        if verdict == "slow" and self.journal["op"] == "return":
            return {"answered": answered, "failed": True}  # writes no slot, and may be the way out of slowness
        raise self._lost() if verdict == "away" else Stop("port_busy" if verdict == "unchecked" else "slow")

    def _fetch(self, source):
        def progress(share):
            self._check_terminate()
            self._show(round(10 * min(1, share)))
        try:
            return source(progress)
        except feeds.FeedError as e:
            log.warning("%s", redact(e))
            raise Stop("offline") from None
        except images.ManifestError as e:
            log.warning("manifest: %s", e)
            raise Stop({"wrong": "wrong_file", "invalid": "bad_download"}.get(e.kind, e.kind)) from None
        except images.ImageError as e:
            log.warning("firmware file: %s", e)
            raise Stop("wrong_file" if e.kind == "wrong" else "bad_download") from None

    def _failed(self, done):
        """A session that did not switch has failed: which firmware runs?"""
        writing = self.journal["stage"] == "writing"
        kind = _BOARD_KINDS.get(done.code, "write_failed" if writing else "loader")
        if kind == "different_board":
            return self._conclude(kind)
        identity = self._answer()
        if kind == "boot_area":
            return self._conclude(kind)
        if kind == "wrong_file" and not identity:  # that the board is silent is not why nothing was installed
            return self._conclude(kind, {"reading": None}, running=None)
        if writing and kind in ("port_busy", "wrong_chip", "no_answer"):
            kind = "write_failed"  # it began: "nothing was changed" is not true
        elif kind == "no_answer" and identity:
            kind = "loader"
        self._conclude_with(identity, kind)

    def _try_out(self, request):
        """"probe" and "rehearse": the old firmware must answer as before."""
        self._stage("loader", old=request["answered"])
        done = self._flash(request)
        if done.cancelled:
            raise Cancelled
        if not done.ok:
            return self._failed(done)
        self.probed = {k: done.fields.get(k) for k in ("slots", "running_slot", "speed", "chip_revision")}
        if request["op"] == "probe":
            return self._conclude_with(self._answer(), "ok")
        runs = [s for s in self.probed["slots"] or () if s["slot"] == self.probed["running_slot"]]
        if runs and runs[0].get("ncp_version") != request["answered"]:  # it reports a false version
            return self._conclude_with(self._answer(), "not_verified")
        self._stage("verifying", switch=None)
        self._show(80)
        for attempt in range(2):
            try:
                return self._conclude("ok", self._recognise(self._verify(request["answered"]), True))
            except (spinel.SpinelError, serial_port.PortError) as e:
                log.warning("the old firmware after the rehearsal: %s", redact(e))
            self._reset()
        self._conclude_with(self._answer(), "not_verified")

    def _change(self, request):
        """"install" and "return"."""
        for heal in (True, False):
            self._stage("loader", old=request["answered"], failed=request["failed"], switch=None, left=None,
                        heal=False)
            done = self._flash({**request, "heal": heal}, keep=True)
            certain = done.ok and not done.needs_reset
            if done.cancelled and not done.go_sent:
                self._stage("loader", strict=False, switch=None)  # nothing to test or to undo
                raise Cancelled
            if not done.ok and not done.go_sent:
                return self._failed(done)
            self._interruptible = False
            outcome = self._settle(certain=done.ok)
            if not self.journal["heal"] or self._damaged:
                return self._report(outcome)
            # The running firmware was mute or failed, and the other slot was tried instead of overwritten
            log.info("the other slot: %s", outcome)
            if outcome not in ("ok", "answers", "mute", "switched_back") or not certain and outcome != "ok":
                return self._report(outcome)  # if in doubt, the one that failed was not the other one
            request["failed"] = outcome != "ok"
            if outcome in ("ok", "answers"):
                request["answered"] = self.journal["switch"]["ncp_version"]
                self._healed(self._verified if outcome == "ok" else self._answer())
                if outcome == "ok":
                    self._require_older(self._verified)
            else:
                request["answered"] = self._verified.ncp_version if outcome == "switched_back" else None
            self._interruptible = True
            self._check_terminate()

    def _healed(self, identity):
        """The other firmware runs now, for good: a recovery has nothing to test or to undo."""
        known = self._recognise(identity, True) if identity else {"reading": None}
        self.store.update(strict=False, journal={**self.journal, "healed": True, "switch": None},
                          **{**known, "previous": None})

    def _settle(self, certain):
        """After a switch, or one that may have happened. Returns
        "ok"            the firmware that was switched to passed the test
        "answers"       only when healing: it failed the test, but it answers, unlike the other one. It stays
                        selected, as the last firmware that answers must not be the next to be overwritten.
                        If both answer and fail, the one that ran before stays: "switched_back"
        "old"           the switch did not happen
        "switched_back" the old firmware runs again
        "mute"          switched back to a firmware that did not answer before either
        "not_restored"  something else answers
        "different_board", "no_answer"
        one of _OPEN    not known; the test has to be made up for
        Without a verdict the board goes back only to a firmware that passed the test itself."""
        self._stage("verifying", strict=False, doubt=None)
        self._show(80)
        target, old = self.journal["switch"]["ncp_version"], self.journal.get("old")
        heal = bool(self.journal.get("heal"))

        def old_answers(e):
            return not certain and bool(e.version) and e.version == old != target

        def enough(e):  # no cable and no computer makes a firmware report a crash
            return old_answers(e) or e.kind == "crashed" and self.journal.get("op") == "install" and self._old_passed()
        verdict, error = self._test(target, "other" if heal else "new", enough)
        if verdict == "ok":
            return "ok" if certain or target != old else "old"
        if error and old_answers(error):
            return "old"
        if verdict == "failed":
            if heal and not old and error.version == target and error.kind != "wrong_board":
                return "answers"
            # "previous" can only be this firmware, which is none to return to
            self.store.update(strict=False, previous=None)
            return self._switch_back()
        if verdict in ("late", "slow") and self._old_passed():
            return self._switch_back(doubt="interrupted" if verdict == "late" else "slow")
        return verdict

    def _old_passed(self):
        """Whether the firmware that ran before the switch passed the test, with the version of its image."""
        left, old = self.journal.get("left"), self.journal.get("old")
        return bool(old and not self.journal.get("failed") and left and left.get("ncp_version") == old)

    # Outcomes that leave the firmware untested, and what they are called in the result
    _OPEN = {"away": "no_answer", "unchecked": "unchecked", "late": "interrupted", "slow": "slow_open"}

    def _switch_back(self, doubt=None):
        """doubt: the kind of result if the firmware that is left was not found faulty."""
        self._stage("switching_back", strict=False, doubt=doubt or self.journal.get("doubt"))
        self._show(85)
        switch, old = self.journal["switch"], self.journal.get("old")
        identity, code = None, None
        same = old == switch["ncp_version"]  # then an answer does not tell which of the two runs
        for attempt in range(BACK_ATTEMPTS):
            if self._left() == 0:
                break
            done = self._flash({"op": "switch_back", "switch": switch}, cancel=False)
            code = done.code
            if code == "different_board":
                return code
            final = attempt == BACK_ATTEMPTS - 1 or code in ("no_previous", "refused")
            identity = self._answer(again=old is None or final)
            if done.ok and old is None:  # it was silent before, but may answer now
                self._verified = identity
                return "switched_back" if identity else "mute"
            if identity and identity.ncp_version == old and (done.ok or not same):
                self._verified = identity
                return "switched_back"
            if code in ("no_previous", "refused"):
                break
        if identity:
            return "not_restored"
        if self._left() == 0:
            return "late"
        return {"port": "away", "port_busy": "unchecked"}.get(code, "no_answer")

    def _unverified(self):
        """What the test needs that has to be made up for."""
        return {k: v for k, v in self.journal.items() if k != "stage"}

    def _take_up(self, **top):
        """Continue with such a test: the journal is then as after a crash."""
        record = self.store.get("unverified")
        self._stage("verifying", fresh=True, top=top, **{**record, "tries": record.get("tries", 0) + 1})

    @property
    def recheck_wait(self):
        """Seconds the service should wait before run() to make up for a test. None: nothing to do."""
        record = self.store.get("unverified")
        tries = (record or {}).get("tries", 0)
        return None if not record or tries >= RECHECKS else RETRY_START if tries else RECHECK_FIRST

    def _report(self, outcome):
        """Conclude an "install" or "return" from what _settle() or _switch_back() returned."""
        doubt = self.journal.get("doubt")
        if doubt and outcome == "not_restored":
            outcome = "late"
        if outcome in self._OPEN:
            kind = "boot_area" if self._damaged else self._OPEN[outcome]
            if kind == "no_answer":  # so far only the port failed
                kind = "untested" if self._answer() else self._doubt or kind
            return self._conclude(kind,
                                  {"reading": None, "unverified": self._unverified()}, running=None)
        if outcome == "different_board":
            return self._conclude(outcome)
        if self._damaged:
            identity = self._answer()
            return self._conclude_with(identity, "boot_area") if identity else \
                self._conclude("boot_area", {"reading": None}, running=None)
        if outcome == "ok" and not self.journal.get("heal"):
            left = self.journal.get("left")
            previous = {k: left[k] for k in ("slot", "version", "sha256")} \
                if self._old_passed() and left.get("valid") and left.get("is_gateway") else None
            return self._conclude("ok", {**self._recognise(self._verified, True), "previous": previous})
        if self.journal.get("heal") and outcome in ("ok", "answers"):
            self.store.update(strict=False, previous=None)  # it can only be this one, which runs now
        kind = {"ok": "interrupted", "answers": "interrupted", "old": "interrupted",
                "mute": "no_answer"}.get(outcome, outcome)
        if doubt and kind == "switched_back":
            kind = doubt
        if self.journal.get("heal") and kind in ("switched_back", "not_restored"):
            kind = "interrupted"  # those texts are about the new firmware, which was not installed yet
        self._conclude_with(None if kind == "no_answer" else self._answer(), kind)

    # -- recovery --

    def recover(self):
        """Bring the board of an unfinished job into order, after an error, SIGTERM, a crash or a power
        failure. finish() must follow. Never raises an Exception."""
        self._interruptible = False
        for attempt in range(2):
            try:
                return self._recover()
            except Exception as e:  # noqa: BLE001  never raises, see above
                log.error("the recovery failed: %s", redact(f"{type(e).__name__}: {e}"))
        journal = self.journal
        unverified = self._unverified() if journal.get("stage") in SWITCHED and journal.get("switch") else None
        self._conclude("interrupted", {"reading": None, "unverified": unverified}, running=None)

    def _recover(self):
        if not self.journal and self.store.get("unverified"):
            self._take_up()
        journal = self.journal
        stage = journal.get("stage")
        if not journal or stage == "starting":
            return
        log.info("unfinished job: %s, %s", journal.get("op"), stage)
        if stage == "preparing":
            return self._conclude("interrupted")
        try:
            self._stop_zigbee()
        except Stop:
            log.error("the Zigbee app cannot be stopped for the recovery")
            if stage in ("stopping", "stopped"):
                return self._conclude("interrupted")
        self._wait_for_port()
        if stage in SWITCHED and journal.get("switch"):
            if stage == "switching_back":
                return self._report(self._switch_back())
            self._reset()
            return self._report(self._settle(certain=False))
        self._reset()
        self._conclude_with(self._answer(), "interrupted")

    def _wait_for_port(self):
        """A flash session of the process that died may still have the port for a moment."""
        begin = self.clock.monotonic()
        while not self._over(begin, OPEN_LIMIT_RECOVERY) and self._is_held():
            self.clock.sleep(1)

    def read_at_start(self):
        """Read the version while the Zigbee app does not run, as after a start of the host. Never disturbs
        a running one. An error keeps the old reading."""
        baud = spinel.BAUD
        if self.supervisor:
            try:
                info = self.supervisor.info()
            except SupervisorError as e:
                return log.warning("%s", e)
            if info.get("state") not in ("stopped", "error", "unknown"):
                return None
            options = info.get("options")
            try:
                baud = int(options["baudrate"])
            except (KeyError, TypeError, ValueError, OverflowError):
                pass
        try:
            with self.hw.link(baud) as link:
                identity = link.identity(START_READ_LIMIT)
        except serial_port.PortError as e:
            return log.info("the version was not read: %s", redact(e))
        if not identity:
            return log.info("the version was not read: no answer")
        result = self.store.get("result") or {}
        try:
            changes = self._recognise(identity)
            if result.get("kind") == "different_board":
                changes["result"] = None
        except Stop:
            changes = {"result": {"op": "read", "kind": "different_board", "at": self.clock.time(),
                                  "zigbee": "off"}}
        self.store.update(strict=False, **changes)
        return None
