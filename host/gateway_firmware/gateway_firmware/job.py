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
  stopped         the board is ours and is asked for its version; before "install" and "return" the
                  firmware that runs is tested like a new one
  loader          a flash session; the slot that runs is not written
  writing         the other slot is being written
  switching       the choice of the slot may change from here on; "switch" holds what to undo
  verifying       the firmware that was selected is being tested
  switching_back  the switch is being undone
  starting        the result is known; the Zigbee app is being started
"""
import json
import logging
import os
import pathlib
import tempfile
import threading
import time

from . import feed as feeds
from . import flashproc, image as images, last4, port as serial_port, redact, spinel
from .supervisor import RUNNING, SupervisorError

log = logging.getLogger("gateway_firmware")

STAGES = ("preparing", "stopping", "stopped", "loader", "writing", "switching", "verifying",
          "switching_back", "starting")
OPS = ("install", "read", "probe", "rehearse", "return")
STOP_LIMIT, OPEN_LIMIT, OPEN_LIMIT_RECOVERY = 40, 15, 30
READ_LIMIT, ANSWER_LIMIT, START_READ_LIMIT = 5, 15, 6
FLASH_LIMIT = 200
# After SIGTERM, in seconds from the signal. s6 kills the process at 170 (timeout-kill).
STOP_BOARD, STOP_END = 120, 150  # no more work on the board; no more waiting for the Zigbee app
RESERVE_TEST, RESERVE_BACK = 70, 35  # kept for test and switch-back; for the switch-back alone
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
        except Exception as e:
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
        """spinel.Identity, or None if there is no answer within so many seconds."""
        try:
            return spinel.read_identity(self._rcp, within)
        except spinel.SpinelError:
            return None

    def verify(self, ncp_version, hwaddr, within=ANSWER_LIMIT):
        """spinel.Identity or spinel.VerifyError. within: for the first answer."""
        return spinel.verify(self._rcp, ncp_version, hwaddr, answer_within=within)


class Hardware:
    """The board, as far as the guard needs it."""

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

    def connection(self):
        """A text that changes when the board is unplugged and plugged in, None while it is missing.
        UNVERIFIED-HW: that the number of the USB device is found this way in a container."""
        try:
            major, minor = serial_port.device_number(self.path)
            try:
                number = pathlib.Path(f"/sys/dev/char/{major}:{minor}/device/../devnum").read_text().strip()
            except OSError:
                number = f"inode {os.stat(self.path).st_ino}"
        except OSError:
            return None
        return f"{major}:{minor} {number}"

    def flash(self, request, **options):
        """flashproc.run()"""
        return flashproc.run({"port": self.path, "boot_area_dir": self._boot_area_dir, **request},
                             timeout=FLASH_LIMIT, **options)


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
    "wrong_chip": "{not_}this is not a board that this app can update. Nothing was changed.",
    "unrecognised": "{not_}the board runs firmware that this app does not recognise. Nothing was changed. It must be "
                    "flashed once by cable.",
    "boot_area": "The boot area of the board is damaged and could not be repaired. Leave the board plugged in: "
                 "after a power loss it will not start until it is flashed by cable.",
    "not_restored": "{version} did not start correctly, and the earlier firmware could not be restored. Press "
                    "Install to try again, or flash the board by cable.",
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


def day(when):
    return time.strftime("%d %b", time.localtime(when)).lstrip("0")


def moment(when):
    return day(when) + time.strftime(", %H:%M", time.localtime(when))


def cut(text, limit=TEXT_MAX):
    if len(text) <= limit:
        return text
    return text[:limit - 3].rsplit(" ", 1)[0].rstrip() + "..."


def render(result):
    """The text for a result: "op", "kind", "version" (of the job), "running", "at", "zigbee"."""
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
        text = _FAILURES[kind].format(not_=_NOT[op], version=version)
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
                "wrong_chip": "wrong_chip", "different_board": "different_board", "layout": "layout",
                "write_failed": "write_failed", "boot_area_restored": "write_failed",
                "boot_area_damaged": "boot_area", "unrecognised": "unrecognised", "no_previous": "no_previous", "not_answering": "no_answer"}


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
        self._verified = None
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

    def run(self, op, source=None):
        """One claimed job from beginning to end. source(progress) -> (path, image.Image) for "install" and
        "rehearse". Failures end up in the result, not in an exception."""
        try:
            self.percent = 0
            try:
                if self.store.get("unverified"):  # first things first, whatever was asked for
                    self.activity = "Checking the firmware on the board"
                    self._take_up(result=None)
                    self._recover()
                else:
                    self._interruptible = True
                    self._work(op, source)
            except Stop as e:
                self._conclude(e.kind, **e.known)
            except Cancelled:
                log.info("told to stop: the job is given up")
                self.recover()
            except Exception as e:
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

    def _answer(self, within=ANSWER_LIMIT, wait=OPEN_LIMIT):
        """Identity of the firmware that runs, or None."""
        try:
            with self._link(wait) as link:
                return link.identity(max(1, self._limit(within)))
        except (serial_port.PortError, Stop):
            return None

    def _reset(self):
        for attempt in range(3):
            try:
                return self.hw.reset()
            except serial_port.PortError as e:
                log.warning("reset: %s", redact(e))
            self.clock.sleep(1)

    # -- the Zigbee app --

    def _check_zigbee(self):
        """Its settings: (baud, runs)."""
        if not self.supervisor:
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
        except (TypeError, ValueError):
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
            except Exception as e:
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
        changes = {}
        if not board or board["hwaddr"] != hwaddr:
            if board and not accept:
                raise Stop("different_board")
            if board:
                log.info("another board: ...%s", last4(hwaddr))
            # the firmware makes HWADDR from the chip's MAC: sdr_ops.c, factory_eui64()
            mac = hwaddr[:6] + hwaddr[10:] if hwaddr[6:10] == "fffe" else None
            changes.update(board={"hwaddr": hwaddr, "mac": mac}, previous=None)
        changes["reading"] = {"version": identity.firmware_version, "at": self.clock.time(),
                              "connection": self.hw.connection()}
        return changes

    def _flash(self, request, *, cancel=True, reserve=0):
        """A flash session with the journal around it. reserve: seconds to keep if we have to stop."""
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
                             time_left=lambda: self._left(reserve))
        if done.returncode == flashproc.STOPPED and "stop_at" in request:
            self._die(flashproc.STOPPED)
        if not done.ok:
            log.warning("flash session: %s", done.code)
        self._damaged |= done.code == "boot_area_damaged"
        if done.needs_reset:
            self._reset()
        mac = done.fields.get("mac")
        if mac and not journal.get("mac") and done.code != "different_board":
            self._learn_mac(mac)
        return done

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
            return link.verify(ncp_version, bytes.fromhex(hwaddr) if hwaddr else None,
                               max(1, self._limit(ANSWER_LIMIT, RESERVE_BACK)))

    def _conclude(self, kind, top=None, **known):
        """The job is decided. Everything about its outcome is stored in one write. No job but the one that
        makes up for a test begins while there is an "unverified", so it ends here unless `top` has one."""
        journal = self.journal
        reading = (top or {}).get("reading") or self.store.get("reading") or {}
        result = {"op": journal.get("op", "read"), "kind": kind, "version": journal.get("version"),
                  "running": reading.get("version"), "at": self.clock.time(), "zigbee": None, **known}
        self._stage("starting", strict=False, top={"unverified": None, **(top or {}), "result": result})

    def _conclude_with(self, identity, kind):
        """Conclude a job that did not succeed with the firmware that answers now, or with its silence."""
        if identity is None:
            # No longer known: the card then offers Install, as the text says
            return self._conclude("no_answer", {"reading": None}, running=None)
        try:
            return self._conclude(kind, self._recognise(identity, self._accept_board))
        except Stop as e:
            return self._conclude(e.kind)

    # -- jobs --

    def _work(self, op, source):
        """Ends with a conclusion or an exception."""
        self._damaged = False
        self.activity = _ACTIVITY[op].format(version="the new firmware")
        self._stage("preparing", top={"result": None}, fresh=True, op=op)
        previous = self.store.get("previous")
        if op == "return" and not previous:
            raise Stop("no_previous")
        request = {}
        if op in ("install", "rehearse"):
            path, image = self._fetch(source)
            request = {"image": str(path), "image_sha256": image.sha256}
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
        try:
            with self._link() as link:
                self._show(18)
                identity = link.identity(READ_LIMIT)
        except serial_port.PortBusy:
            raise Stop("port_busy") from None
        except serial_port.PortError:
            raise Stop("no_answer") from None
        self._check_terminate()

        known = {}
        if identity:
            known = self._recognise(identity, op == "read" or self._accept_board)
            self.store.update(**known)
        if op == "read":
            return self._conclude("ok") if identity else self._conclude_with(None, "ok")
        if not identity and op in ("probe", "rehearse"):
            return self._conclude_with(None, "ok")
        board = self.store.get("board") or {}
        if not identity and self._accept_board:
            board = {}  # it may be any board
        self._stage("stopped", hwaddr=board.get("hwaddr"), mac=board.get("mac"))

        request.update(op=op, answered=identity.ncp_version if identity else None)
        if op in ("probe", "rehearse"):
            return self._try_out(request)
        request["failed"] = False
        if identity:
            request.update(self._examine(identity.ncp_version))
            self._check_terminate()
        self._change(request)

    def _examine(self, answered):
        """Test the firmware that runs like a new one, before the other slot is given up for it: one that
        answers may still have no working radio. If it fails, once more after a reset, as a new firmware is
        tested right after its start. Returns "answered" and "failed" for the flash session. A port that fails
        is no verdict about the firmware and ends the job."""
        for last in (False, True):
            try:
                self._verify(answered)
                return {"answered": answered, "failed": False}
            except serial_port.PortBusy:
                raise Stop("port_busy") from None
            except serial_port.PortError:
                raise Stop("no_answer") from None
            except spinel.VerifyError as e:
                log.warning("test of the running firmware: %s", redact(e))
                if e.kind == "wrong_board":
                    raise Stop("different_board") from None
                if last and e.kind == "port":
                    raise Stop("no_answer") from None
                if last:
                    return {"answered": e.version, "failed": True}
            self._check_terminate()
            self._reset()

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
            done = self._flash({**request, "heal": heal}, reserve=RESERVE_TEST)
            if done.cancelled and not done.go_sent:
                raise Cancelled
            if not done.ok and not done.go_sent:
                return self._failed(done)
            self._interruptible = False
            outcome = self._settle(certain=done.ok)
            if not self.journal["heal"] or self._damaged:
                return self._report(outcome)
            # The running firmware was mute or failed, and the other slot was tried instead of overwritten
            log.info("the other slot: %s", outcome)
            if outcome not in ("ok", "answers", "mute", "switched_back"):
                return self._report(outcome)
            if outcome != "switched_back":
                request["answered"] = None if outcome == "mute" else self.journal["switch"]["ncp_version"]
            request["failed"] = outcome != "ok"
            self._interruptible = True
            self._check_terminate()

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
        one of _OPEN    not known; the test has to be made up for"""
        self._stage("verifying", strict=False)
        self._show(80)
        target, old = self.journal["switch"]["ncp_version"], self.journal.get("old")
        try:
            self._verified = self._verify(target)
            return "ok" if certain or target != old else "old"
        except spinel.VerifyError as e:
            log.warning("test of the new firmware: %s", redact(e))
            if self.journal.get("heal") and not old and e.version == target and e.kind != "wrong_board":
                return "answers"
            if not certain and e.version and e.version == old != target:
                return "old"
            if e.kind != "port":  # "previous" can only be this firmware, which is none to return to
                self.store.update(strict=False, previous=None)
        except (serial_port.PortError, Stop) as e:
            log.warning("test of the new firmware: %s", redact(e))
            busy = isinstance(e, serial_port.PortBusy) or isinstance(e, Stop)
            return "unchecked" if busy else "away"
        return self._switch_back()

    # Outcomes that leave the firmware untested, and what they are called in the result
    _OPEN = {"away": "no_answer", "unchecked": "unchecked", "late": "interrupted"}

    def _switch_back(self):
        self._stage("switching_back", strict=False)
        self._show(85)
        switch, old = self.journal["switch"], self.journal.get("old")
        identity, code = None, None
        for attempt in range(BACK_ATTEMPTS):
            if self._left() == 0:
                break
            done = self._flash({"op": "switch_back", "switch": switch}, cancel=False)
            code = done.code
            if code == "different_board":
                return code
            if done.ok and old is None:
                return "mute"
            identity = self._answer()
            if identity and identity.ncp_version == old:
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
        if outcome in self._OPEN:
            return self._conclude("boot_area" if self._damaged else self._OPEN[outcome],
                                  {"reading": None, "unverified": self._unverified()}, running=None)
        if outcome == "different_board":
            return self._conclude(outcome)
        if self._damaged:
            identity = self._answer()
            return self._conclude_with(identity, "boot_area") if identity else \
                self._conclude("boot_area", {"reading": None}, running=None)
        if outcome == "ok" and not self.journal.get("heal"):
            left, old = self.journal.get("left"), self.journal.get("old")
            # Only a firmware that passed the test, with the version of its image, is one to return to
            tested = old and not self.journal.get("failed") and left and left.get("ncp_version") == old
            previous = {k: left[k] for k in ("slot", "version", "sha256")} \
                if tested and left.get("valid") and left.get("is_gateway") else None
            return self._conclude("ok", {**self._recognise(self._verified, True), "previous": previous})
        kind = {"ok": "interrupted", "answers": "interrupted", "old": "interrupted",
                "mute": "no_answer"}.get(outcome, outcome)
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
            except Exception as e:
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
            except (KeyError, TypeError, ValueError):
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
