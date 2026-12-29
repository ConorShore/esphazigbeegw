# SPDX-License-Identifier: AGPL-3.0-or-later
"""The Home Assistant app: starts jobs on command, looks for releases, keeps the entities up to date.

One loop in the main thread. The guard's jobs, checks for releases and slow requests to the Supervisor run in
the background; the MQTT client only puts events into the queue.
"""
import logging
import queue
import threading

from . import job, mqtt, redact
from . import feed as feeds
from .supervisor import SupervisorError

log = logging.getLogger("gateway_firmware")

READY_LIMIT, READY_LIMIT_RECOVERY = 20, 110  # the Supervisor waits 120 s per stage of the start
FIRST_PROGRESS, PROGRESS_EVERY = 1, 2
REPEAT_AFTER = 2  # Home Assistant takes in a new announcement in the background and then clears the summary
MQTT_RETRY, MQTT_RETRY_LATER, MQTT_PATIENCE = 5, 60, 300
WATCHDOG_EVERY = 3600
TICK = 0.25
OFFER_NOTE = " Zigbee pauses for about a minute during the update."
MISSING_TEXT = 'The board is not connected. Plug it in, or check the option "Gateway board" of this app.'
NEW_TEXT = ('Press "{}" to put firmware on a new {}. The app can check the chip and the size of its flash, but not which '
            "board it is.")
WATCHDOG_TEXT = "Switch on Watchdog for this app, so that an interrupted update can recover."


class Service:
    """ready(): tells the Supervisor that the start is complete. make_client(login) -> paho client. new_board: the Profile
    that was chosen for a new board, or None; guard is then a newjob.Guard with the same one."""

    def __init__(self, store, guard, feed, supervisor, *, clock, ready, make_client=mqtt.make_client, new_board=None):
        self.new_board = new_board
        self.store, self.guard, self.feed, self.supervisor = store, guard, feed, supervisor
        self.clock, self._ready, self._make_client = clock, ready, make_client
        self._events, self._wake = queue.Queue(), threading.Event()
        self._connection = None
        self._mqtt_call = self._check_call = self._watchdog_call = None
        self._mqtt_next = self._mqtt_since = 0
        self._login = None
        self._watchdog_next = 0
        self._watchdog_off = False
        self._replug_next, self._replugged, self._missing = 0, False, False
        self._start_next = self._recheck_next = None
        self._progress_next = None
        self._repeat_at = None  # when to send the state of the update entity once more
        self._note = ""    # answer to the button "Check", until the next action
        self._ready_lock, self._is_ready = threading.Lock(), False

    # -- start --

    def start(self):
        """Section 5.1 of the specification: recover or read the version, then tell that we are ready. Does
        not wait for MQTT, and not for the Zigbee app."""
        recovery = bool(self.guard.journal or self.store.get("unverified"))
        timer = threading.Timer(READY_LIMIT_RECOVERY if recovery else READY_LIMIT, self._set_ready)
        timer.daemon = True
        timer.start()
        if recovery:
            self.guard.recover()
        else:
            self.guard.read_at_start()
        timer.cancel()
        self._set_ready()
        self.feed.started()
        if self.guard.journal or self.store.get("start_zigbee"):
            self._launch(self.guard.resume, quiet=not recovery)
        self._mqtt_since = self.clock.monotonic()

    def _set_ready(self):
        with self._ready_lock:
            if not self._is_ready:
                self._is_ready = True
                self._ready()

    def _launch(self, function, *args, quiet=False):
        """Run a job of the guard in the background, unless there is one."""
        if not self.guard.claim(last=function == self.guard.resume):
            return False
        if not quiet:
            self.guard.percent = 90 if function == self.guard.resume else 0
            self._progress_next = self.clock.monotonic() + FIRST_PROGRESS
        self.clock.background(lambda: function(*args))
        return True

    # -- loop --

    def run(self, stopping):
        """Until the Event `stopping` is set and no job runs."""
        while not stopping.is_set() or self.guard.busy:
            if stopping.is_set():
                self.guard.terminate()
            try:
                self.step()
            except Exception as e:  # noqa: BLE001  must not end the process under a job
                log.error("internal error: %s", redact(f"{type(e).__name__}: {e}"))
            self._wake.wait(TICK)
            self._wake.clear()
        self.step()
        if self._connection:
            self._connection.close()

    def _event(self, *event):
        self._events.put(event)
        self._wake.set()

    def step(self):
        """One round. Never waits for anything outside the process."""
        while True:
            try:
                kind, *details = self._events.get_nowait()
            except queue.Empty:
                break
            if kind == "connected":
                log.info("connected to the MQTT broker")
                self._connection.publish_all(self.view())
                self._repeat_at = self.clock.monotonic() + REPEAT_AFTER
            elif kind == "command":
                self._command(*details)
        now = self.clock.monotonic()
        self._check_feed()
        self._check_mqtt(now)
        self._check_watchdog(now)
        self._check_replug(now)
        self._recheck(now)
        self._retry_start(now)
        self._publish(now)

    def _publish(self, now):
        if not self._connection or not self._connection.connected:
            return
        view = self.view()
        if view.percentage is None:
            self._progress_next = None
            repeat = self._repeat_at is not None and now >= self._repeat_at
            if repeat:
                self._repeat_at = None
            if self._connection.publish(view, repeat=repeat):
                self._repeat_at = now + REPEAT_AFTER
        elif self._progress_next is None or now >= self._progress_next:
            # Home Assistant clears "in progress" when its install call returns: say it later, and often
            self._progress_next = now + PROGRESS_EVERY
            self._connection.publish(view, repeat=True)
        else:
            self._connection.publish(view, update=False)

    # -- commands --

    def _command(self, topic, payload):
        name = mqtt.BUTTON_TOPICS.get(topic)
        if self.guard.busy:
            return log.info("a command was ignored: a job is running")
        if topic == mqtt.NEW_COMMAND:
            return self._command_new(payload)
        if topic == mqtt.UPDATE_COMMAND:
            offer = self.feed.offer  # once: a check in the background may replace it
            if not offer or offer.kind != "ok" or payload != "install:" + offer.version or \
                    not self._is_newer(offer):
                return log.warning("an install command was refused: it does not name the offered version")
            return self._start_job("install", offer)
        if name is None or payload != "PRESS":
            return None
        if name == "check":
            return self._check_now()
        return self._start_job(name, self.feed.offer)

    def _command_new(self, payload):
        """Only the first of the two may lead to erasing without a question, and only if the flash is blank."""
        token = payload[len("erase:"):] if payload.startswith("erase:") else None
        if not self.new_board or not (payload == "install:" + self.new_board.board if token is None else
                                      self.guard.may_erase(token)):
            return log.warning("a command for a new board was refused: it does not fit what is offered")
        self._note = ""
        return self._launch(self.guard.run_new, lambda progress: self.feed.factory(self.new_board, progress), token)

    def _start_job(self, op, offer):
        source = None
        self._note = ""
        if op in ("install", "rehearse"):
            if not offer or offer.kind != "ok":
                self.store.update(strict=False, result=None)
                self._note = "There is no release to rehearse with."
                return

            def source(progress):
                return self.feed.fetch(offer, progress)
        self._launch(self.guard.run, op, source, op == "install")  # only what is newer, as on the card

    def _check_now(self):
        self.store.update(strict=False, result=None)
        limit = self.feed.wait_until
        if limit:
            self._note = f"GitHub allows the next check on {job.moment(limit)}."
            return
        self._note = ""
        self._check_feed(now=True)

    # -- things to look after --

    def _check_feed(self, now=False):
        running = self._check_call and not self._check_call.done
        if running or self.guard.busy or not (now or self.feed.due()):
            return

        def check():
            try:
                offer = self.feed.check()
                log.info("newest release: %s", offer.version if offer else "none")
            except feeds.FeedError as e:
                log.warning("looking for releases: %s", redact(e))
                if now:
                    self._note = "GitHub could not be reached."
        self._check_call = self.clock.background(check)

    def _check_mqtt(self, now):
        """Ask the Supervisor for the broker until there is one, and again if it cannot be reached."""
        if self._mqtt_call and not self._mqtt_call.done:
            return
        if self._login:
            login, self._login = self._login, None
            if self._connection:
                self._connection.close(offline=False)
            self._connection = mqtt.Connection(
                self._make_client(login), lambda *command: self._event("command", *command),
                lambda: self._event("connected"), new_board=self.new_board is not None)
            self._connection.open(str(login["host"]), int(login["port"]))
            self._mqtt_next = now + MQTT_PATIENCE
        if self._connection and self._connection.connected:
            self._mqtt_next = now + MQTT_PATIENCE  # after that long without a connection, ask again
        if now < self._mqtt_next:
            return
        self._mqtt_next = now + (MQTT_RETRY if now - self._mqtt_since < MQTT_PATIENCE else MQTT_RETRY_LATER)

        def ask():
            try:
                login = self.supervisor.mqtt()
                if mqtt.is_usable(login):
                    self._login = login
            except SupervisorError as e:
                log.info("no MQTT broker yet: %s", e)
        self._mqtt_call = self.clock.background(ask)

    def _check_watchdog(self, now):
        if now < self._watchdog_next or self._watchdog_call and not self._watchdog_call.done:
            return
        self._watchdog_next = now + WATCHDOG_EVERY

        def ask():
            try:
                off = self.supervisor.self_info().get("watchdog") is False
            except SupervisorError as e:
                return log.warning("%s", e)
            if off and not self._watchdog_off:
                log.warning(WATCHDOG_TEXT)
            self._watchdog_off = off
        self._watchdog_call = self.clock.background(ask)

    def _check_replug(self, now):
        if now < self._replug_next or self.guard.busy:
            return
        self._replug_next = now + 10
        reading, current = self.store.get("reading") or {}, self.guard.hw.connection()
        self._missing = current is None
        self._replugged = bool(current and reading.get("connection") and current != reading["connection"])

    def _recheck(self, now):
        """A switched firmware could not be tested: do it once the board is there."""
        wait = self.guard.recheck_wait
        if self.guard.busy or wait is None:
            self._recheck_next = None
        elif self._recheck_next is None:
            self._recheck_next = now + wait
        elif now >= self._recheck_next:
            if self.guard.hw.connection() is None:
                self._recheck_next = now + job.RECHECK_FIRST
            else:
                self._launch(self.guard.run, "install")  # does the test instead

    def _retry_start(self, now):
        """The Zigbee app is still down after a job: every 5 minutes."""
        if self.guard.busy or not self.store.get("start_zigbee"):
            self._start_next = None
        elif self._start_next is None:
            self._start_next = now + job.RETRY_START
        elif now >= self._start_next and self._launch(self.guard.resume, (0,), quiet=True):
            self._start_next = None

    # -- what is shown --

    def _identifier(self):
        """The first one announced is kept for good, or a second device would appear."""
        found = self.store.get("identifier")
        if not found:
            board = self.store.get("board")
            found = "esphazigbeegw_" + (board["hwaddr"] if board else "default")
            self.store.update(strict=False, identifier=found)
        return found

    def _is_newer(self, offer):
        return feeds.newer(offer, (self.store.get("reading") or {}).get("version"))

    def view(self):
        reading, offer = self.store.get("reading") or {}, self.feed.offer
        installed, is_newer = reading.get("version"), self._is_newer(offer)
        percent = self.guard.percent
        result = "" if percent is not None else self.guard.result_text
        if percent is None and self.store.get("start_zigbee") and job.APP_DOWN not in result and \
                job.ZIGBEE_DOWN not in result:  # whatever else was shown or cleared meanwhile
            result = job.cut(f"{job.ZIGBEE_DOWN} {result}".strip())
        parts = [result]
        if is_newer:
            parts.append({"ok": offer.summary + OFFER_NOTE,
                          "newer_app": job.render({"op": "install", "kind": "newer_app",
                                                   "version": offer.version}),
                          "cable": job.render({"op": "install", "kind": "cable", "version": offer.version}),
                          }[offer.kind].strip())
        waiting = self.guard.pending if self.new_board and percent is None else None
        if self.new_board and not self.store.get("new_buttons"):  # before they are announced: they outlive this process
            self.store.update(strict=False, new_buttons=True)
        return mqtt.View(
            new_board=self.new_board.board if self.new_board else None,
            erase=(waiting.label, waiting.token) if waiting else None, remove=bool(self.store.get("new_buttons")),
            identifier=self._identifier(), installed=installed, latest=offer.version if is_newer else None,
            install=offer.version if offer and offer.kind == "ok" else None,
            summary=job.cut(" ".join(filter(None, parts))),
            url=offer.url if offer and (is_newer or offer.version == installed) else self.feed.page,
            percentage=percent, status=self._status(result, percent, installed, offer if is_newer else None),
            profile=self.feed.profile)

    def _status(self, result, percent, installed, offer):
        if percent is not None:
            return job.cut((self.guard.activity or "Starting the Zigbee app") + ".")
        since = self.feed.unreachable_since
        first = result or ("" if since else self._note)
        if not first and self.new_board and not installed:
            first = NEW_TEXT.format(mqtt.NEW_LABEL, f"{self.new_board.maker} {self.new_board.model}")
        if not first:
            first = f"Version {offer.version} is available." if offer else \
                f"Version {installed} is installed." if installed else "The version has not been read yet."
        parts = [first]
        if since:
            parts.append(f"GitHub could not be reached since {job.day(since)}.")
        if self._missing and job.NO_ANSWER not in first:
            parts.append(MISSING_TEXT)
        if self._replugged and installed:
            parts.append(f"Version {installed} was last read on {job.day(self.store.get('reading')['at'])}.")
        if self._watchdog_off:
            parts.append(WATCHDOG_TEXT)
        return job.cut(" ".join(parts))
