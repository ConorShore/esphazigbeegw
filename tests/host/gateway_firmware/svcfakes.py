# SPDX-License-Identifier: AGPL-3.0-or-later
"""The world around the guard: a clock that nobody waits for, a Supervisor with a Zigbee app, a board with
the boot loader model in it, and points at which a test can end the process."""
import hashlib
import json
import threading

import bootmodel
from fwfakes import MAC, FakeFlash
from gateway_firmware import flashproc, image, job, port, spinel
from gateway_firmware.profile import ESP32, S3
from gateway_firmware.supervisor import RUNNING, SupervisorError
from sigfakes import proof_of

HWADDR = "020000fffe000001"
START = 1_798_293_900.0


class Death(BaseException):
    """The process ends here: no handler of the package may see it as an error."""


class FakeClock:
    """The thread that made it is the driver: its sleep() moves the time, and returns when every other thread
    has ended or sleeps beyond the new time. All other threads really wait for that."""

    def __init__(self):
        self.now, self._driver = START, threading.get_ident()
        self._changed = threading.Condition()
        self._sleeping, self._threads, self._closed = {}, set(), False

    def time(self):
        return self.now

    def monotonic(self):
        return self.now - START + 1000

    def sleep(self, seconds):
        me = threading.get_ident()
        with self._changed:
            if me == self._driver:
                self.now += seconds
                self._changed.notify_all()
                self._settle()
            else:
                self._sleeping[me] = until = self.now + seconds
                self._changed.notify_all()
                self._changed.wait_for(lambda: self.now >= until or self._closed)
                del self._sleeping[me]
                if self._closed:
                    raise SystemExit

    def _settle(self):
        assert self._changed.wait_for(
            lambda: all(self._sleeping.get(t, 0) > self.now for t in self._threads), 20), "a thread hangs"

    def background(self, function):
        call = job.Call()
        started = threading.Event()

        def run():
            me = threading.get_ident()
            with self._changed:
                self._threads.add(me)
            started.set()
            try:
                call.run(function)
            except SystemExit:
                pass  # the test is over
            finally:
                with self._changed:
                    self._threads.discard(me)
                    self._changed.notify_all()
        threading.Thread(target=run, daemon=True).start()
        started.wait()
        if threading.get_ident() == self._driver:
            with self._changed:
                self._settle()
        return call

    def close(self):
        with self._changed:
            self._closed = True
            self._changed.notify_all()


class Points:
    """Counts the places that a job passes; act(name) is called at number `at`."""

    def __init__(self, at=None, act=None):
        self.at, self.act, self.names = at, act, []
        self._driver = threading.get_ident()

    def __call__(self, name):
        if threading.get_ident() != self._driver:
            return
        self.names.append(name)
        if len(self.names) - 1 == self.at:
            self.act(name)


class PointStore(job.Store):
    def __init__(self, directory, points):
        super().__init__(directory)
        self.points, self.stages = points, []

    def update(self, strict=True, **changes):
        stage = (changes.get("journal") or {}).get("stage") or ",".join(changes)
        self.points("before " + stage)
        super().update(strict, **changes)
        self.stages.append(stage)
        self.points("after " + stage)


class FakeSupervisor:
    """starts, stops: how the calls end, one entry each, the last one for all later calls:
    "ok", "error", "hang" (no answer, no effect), "late" (no answer within the limit, but an effect), or a
    number of seconds that the call takes. "dies": the app starts and ends at once."""

    def __init__(self, clock, *, state="started", starts=("ok",), stops=("ok",), connects=20, device="/dev/ours",
                 options=None, points=lambda name: None):
        self.clock, self.points = clock, points
        self._state, self._since = state, clock.now - 1000
        self.starts, self.stops, self.connects = list(starts), list(stops), connects
        self.options = {"device": device, "baudrate": "921600", "flow_control": "none", **(options or {})}
        self.calls, self.down, self.installed = [], False, True
        self.broker, self.watchdog = {"host": "broker", "port": 1883, "username": "u", "password": "p"}, True

    @property
    def state(self):
        if self._state == "startup" and self.clock.now - self._since >= 5:
            return "started"
        return self._state

    def set(self, state):
        if (state in RUNNING) != (self.state in RUNNING):
            self._since = self.clock.now
        self._state = state

    @property
    def holds_port(self):
        """Ziggurat opens the port only when Home Assistant connects."""
        return self.state in RUNNING and self.connects is not None and \
            self.clock.now - self._since >= self.connects

    def is_installed(self):
        if self.down:
            raise SupervisorError("no answer")
        return self.installed

    def info(self):
        self.points("info")
        if self.down:
            raise SupervisorError("no answer")
        return {"state": self.state, "options": self.options}

    def _call(self, name, plan, state):
        self.calls.append(name)
        how = plan.pop(0) if len(plan) > 1 else plan[0]
        if how == "error":
            raise SupervisorError("refused", 400)
        if how in ("hang", "late"):
            self.clock.sleep(60)
            if how == "late":
                self.set(state)
            raise SupervisorError("no answer")
        if how == "dies":
            self.set("error")
            return
        if name == "start":
            self.set(state)
        if not isinstance(how, str):
            self.clock.sleep(how)
        self.set(state if name == "stop" else self.state)

    def stop(self):
        self._call("stop", self.stops, "stopped")

    def start(self):
        if self.state in RUNNING:
            self.calls.append("start")
            return
        self._call("start", self.starts, "startup")

    def self_info(self):
        return {"watchdog": self.watchdog}

    def mqtt(self):
        if not self.broker:
            raise SupervisorError("no service", 400)
        return self.broker


class _Kill(BaseException):
    pass


class SlowFlash(FakeFlash):
    """Takes the time of a real session at `speed` octets per second; look() is called all the while."""

    def __init__(self, flash, clock, speed, look, **options):
        super().__init__(flash, **options)
        self.clock, self.speed, self.look = clock, speed, look

    def _wait(self, seconds):
        while seconds > 0:
            self.look()
            self.clock.sleep(min(1, seconds))
            seconds -= 1
        self.look()

    def identify(self):
        self._wait(5)  # reset, synchronisation, stub
        return super().identify()

    def read(self, address, length):
        self._wait(length / self.speed)
        return super().read(address, length)

    def md5(self, address, length):
        self._wait(length / 1e6)  # the board does it
        return hashlib.md5(self.flash[address:address + length]).hexdigest()

    def write(self, address, data, progress=None):
        self._wait(len(data) * 0.7 / self.speed)  # compressed
        super().write(address, data, progress)


class FakeBoard:
    """job.Hardware with a flash chip and the boot loader model. faults: version -> "mute", "wrong" (answers with
    another version than its image has), "scan" (answers, but has no radio) or "slow" (every answer as late as possible)."""
    window = 0x20000  # octets of a slot that hold the whole image

    def __init__(self, flash, clock, supervisor=None, *, faults=None, points=lambda name: None, hwaddr=HWADDR,
                 mac=MAC, profile=S3):
        self.flash_data, self.clock, self.supervisor = flash, clock, supervisor
        self.faults, self.points = dict(faults or {}), points
        self.hwaddr, self.mac, self.profile = hwaddr, mac, profile
        self.chip = {S3: bootmodel.S3, ESP32: bootmodel.ESP32}[profile]
        self.answer = None   # an NCP_VERSION to give instead of that of the image
        self.plugged, self.busy_until, self.number = True, 0, 1
        self.in_loader, self.requests, self.resets, self.bauds = False, [], 0, []
        self.fail = {}       # operation -> list of failures: a code of BoardError, "died", "timeout", "died late",
        #                      "hang" (after "go", until it is killed)
        self.speed = None      # octets per second of the link in a flash session, None: takes no time
        self.session_time = 0  # seconds that every flash session takes
        self.link_errors = []  # what the next calls of link() raise; None: nothing
        self.test_errors = []  # kinds of VerifyError that the next calls of verify() raise; None: nothing
        self.slot = bootmodel.boot(self.flash_data, self.chip)

    def restart(self):
        self.slot, self.in_loader = bootmodel.boot(self.flash_data, self.chip), False

    @property
    def firmware(self):
        """The image that runs, or None."""
        if self.slot is None or self.in_loader:
            return None
        base = self.chip.slots[self.slot]
        return image.load(self.flash_data[base:base + self.window], profile=self.profile)

    @property
    def version(self):
        return self.firmware and self.firmware.version

    @property
    def works(self):
        return self.firmware is not None and self.version not in self.faults

    def _check(self):
        if not self.plugged:
            raise port.PortError(2, "missing")
        if self.held():
            raise port.PortBusy(16, "busy")

    def held(self):
        if not self.plugged:
            raise port.PortError(2, "missing")
        return bool(self.supervisor and self.supervisor.holds_port) or self.clock.now < self.busy_until

    def is_same(self, path):
        if not self.plugged:
            raise port.PortError(2, "missing")
        return path == "/dev/ours"

    def connection(self):
        return f"166:0 {self.number}" if self.plugged else None

    def reset(self):
        self.points("reset")
        self._check()
        self.resets += 1
        self.restart()

    def link(self, baud):
        self.points("link")
        error = self.link_errors.pop(0) if self.link_errors else None
        if error:
            raise error
        self._check()
        self.bauds.append(baud)
        return FakeLink(self)

    def flash(self, request, *, on_progress, on_left, on_switch, on_log, cancel, time_left,
              timeout=job.FLASH_LIMIT):
        """flashproc.run() with the child's code in this process. After "go" the child ends its work even if
        the parent dies, as the real one does."""
        self.points("flash")
        self.requests.append(request)
        result, board, late = flashproc.Result({}), self, []
        try:
            self._check()
        except port.PortError as e:  # the child reports it
            result.fields = {"result": "error", "reset": True,
                             "code": "port_busy" if isinstance(e, port.PortBusy) else "port"}
            return result
        self.clock.sleep(self.session_time)
        plan = self.fail.get(request["op"])
        failure = plan.pop(0) if plan else None

        class Stdin:
            answer = None

            def readline(self):
                if self.answer is None:
                    self.answer = "stop"
                    return json.dumps({**request, "port": "/dev/ours"})
                return self.answer

        stdin = Stdin()

        class Stdout:
            def flush(self):
                pass

            def write(self, text):
                line = json.loads(text)
                if "result" in line:
                    result.fields = line
                    return
                if late:
                    return
                try:
                    if line["stage"] == "switch_ready":
                        on_left(line["left"])
                        if on_switch(line["switch"]) and not (cancel and cancel.is_set()):
                            result.go_sent, stdin.answer = True, "go"
                        else:
                            result.cancelled = True
                    else:
                        board.points(f"child {line['stage']}")
                        on_progress(line)
                except BaseException as e:  # noqa: BLE001  raised again, now or below
                    if not result.go_sent:
                        raise _Kill(e) from None
                    late.append(e)
                if not result.go_sent and cancel and cancel.is_set():
                    result.cancelled = True
                    raise _Kill(None)
                if failure in ("died", "timeout") and line["stage"] == "write":
                    result.timed_out = failure == "timeout"
                    raise _Kill(None)
                if failure == "hang" and line["stage"] in ("switching", "switching_back"):
                    begin = board.clock.now
                    while board.clock.now - begin < timeout and (time_left() is None or time_left() > 0):
                        board.clock.sleep(1)
                    result.timed_out = True
                    raise _Kill(None)

        self.in_loader = True
        if failure and failure not in ("died", "timeout", "died late", "hang"):
            self.restart()
            result.fields = {"result": "error", "code": failure, "reset": True}
            return result
        fake, begin = FakeFlash(self.flash_data, mac=self.mac, profile=self.profile), self.clock.now

        def look():
            """What flashproc.run() watches."""
            left = time_left()
            result.timed_out = self.clock.now - begin >= timeout or left is not None and left <= 0
            result.cancelled = bool(cancel and cancel.is_set() and not result.go_sent)
            if result.timed_out or result.cancelled:
                raise _Kill(None)
        if self.speed:
            fake = SlowFlash(self.flash_data, self.clock, self.speed, look, mac=self.mac, profile=self.profile)
        try:
            flashproc.serve(stdin, Stdout(), open_device=lambda _path, _speed: fake)
        except _Kill as e:
            self.in_loader = True  # killed: nobody restarted the board
            if e.args[0] is not None:
                raise e.args[0] from None
            return result
        if result.fields.get("reset"):
            self.restart()
        if late:
            raise late[0]
        if failure == "died late":
            result.fields = {}
        return result


class FakeLink:
    def __init__(self, board):
        self.board = board

    def __enter__(self):
        return self

    def __exit__(self, *_):
        pass

    def _answer(self):
        found, fault = self.board.firmware, self.board.faults.get(self.board.version)
        if found is None or fault == "mute":
            return None
        if self.board.answer:
            return self.board.answer
        return found.ncp_version if fault != "wrong" else found.ncp_version.replace("/", "/9.")

    def identity(self, within):
        self.board.points("identity")
        text = self._answer()
        self.board.clock.sleep(within if text is None else 0.5)
        return text and spinel.Identity(text, bytes.fromhex(self.board.hwaddr))

    def verify(self, ncp_version, hwaddr, within, limit):
        self.board.points("verify")
        assert limit >= 8  # a healthy board needs 5.3
        text = self._answer()
        self.board.clock.sleep(within if text is None else 7)
        if text is not None and self.board.faults.get(self.board.version) == "slow":
            self.board.clock.sleep(within + limit - 7)
            raise spinel.VerifyError("slow", "simulated", text)
        error = self.board.test_errors.pop(0) if self.board.test_errors else None
        if error:
            raise spinel.VerifyError(error, "simulated", text)
        if text is None:
            raise spinel.VerifyError("no_answer", "no answer")
        if text != ncp_version:
            raise spinel.VerifyError("wrong_version", "another", text)
        if hwaddr is not None and hwaddr.hex() != self.board.hwaddr:
            raise spinel.VerifyError("wrong_board", "changed", text)
        if self.board.faults.get(self.board.version) == "scan":
            raise spinel.VerifyError("scan", "no radio", text)
        return spinel.Identity(text, bytes.fromhex(self.board.hwaddr))


def file_source(path, data):
    """What the service passes to Guard.run() for "install"."""
    path.write_bytes(data)
    checked = image.check_firmware(data, profile=image.profile_of(data))
    assert checked.sha256 == hashlib.sha256(data).hexdigest()
    proof = proof_of(checked, data)

    def source(progress):
        progress(0.5)
        return path, checked, proof
    return source
