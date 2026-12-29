# SPDX-License-Identifier: AGPL-3.0-or-later
"""The job "Install on a new board": the one that writes a whole flash, with its own rules.

- It exists only for a board that somebody has chosen (the option "new_board"), because no chip knows which board it is on.
- It never stops or starts another app. If one uses the board, or may use it, the job ends.
- A board that answers, as a gateway or as another radio of this kind, is left alone. No confirmation changes that.
- A flash that is not blank is written only after a confirmation that names the board and what is on it. The confirmation
  is a random token: for this chip and these contents, valid once and for CONFIRM_TIME, and gone when the app restarts,
  the board is unplugged or another job runs.
- After a crash nothing is written. The next start only looks whether the board works.

Journal stages, each written before the step it names:
  preparing  owner of the port, download, checks
  asking     the board is asked for its version, with resets
  examining  a session with the ROM loader that reads
  erasing    from here on the board may be unable to start
  testing    everything is written, and the firmware is tested like a new one after an update
  starting   the result is known; the name is that of the other jobs, which start the Zigbee app then
"""
import dataclasses
import hmac
import logging
import secrets

from . import flashproc, job, last4, mqtt, newproc, profile as profiles, redact
from . import port as serial_port
from .supervisor import SupervisorError

log = logging.getLogger("gateway_firmware")

OP = "new"
STAGES = ("preparing", "asking", "examining", "erasing", "testing", "starting")
NEW_LIMIT = 1200  # seconds for the session. A real one took 42 with a blank flash and 47 with another (M19)
CONFIRM_TIME = 600
INSTALL = mqtt.NEW_LABEL

_PRESS = f' Press "{INSTALL}" to try again.'
_TEXTS = {
    "ok": "Firmware {version} is installed on the new board ...{last4} and passed the check on {moment}. Next: set \"New "
          "board\" back to \"none\", then install or start the Zigbee app.",
    "confirm": "Nothing was changed. The board ...{last4} holds {what}. Installing {version} erases all of it for good. To "
               "go on, press \"Erase board ...{last4}\" within 10 minutes.",
    "expired": "Nothing was changed. The board ...{last4} holds {what}. To erase it, press \"" + INSTALL + "\" and then the "
               "button that appears.",
    "blank": "The board ...{last4} is empty. Nothing was changed.",
    "contents": "The board ...{last4} holds {what}. Nothing was changed.",
    "answers": "Not installed: this board already runs gateway firmware {running}. Nothing was changed. Use the update "
               "card.",
    "other_radio": "Not installed: this board answers as a radio with other firmware. Nothing was changed. To replace it, "
                   "install by cable.",
    "zigbee_uses": "Not installed: the Zigbee app uses this device. Stop it first. Nothing was changed.",
    "zigbee_waits": "Not installed: the Zigbee app has not been started again since an earlier job. Start it, or wait. "
                    "Nothing was changed.",
    "supervisor": "Not installed: the Home Assistant Supervisor gave no usable answer about the Zigbee app. Nothing was "
                  "changed." + _PRESS,
    "port_busy": "Not installed: another program is using the board. Stop it first. Nothing was changed.",
    "missing": "Not installed: the board is not connected. Plug it in, or check the option \"Gateway board\" of this app.",
    "wrong_device": "Not installed: the device under \"Gateway board\" is not a {model}: it has another USB bridge. It was not "
                    "touched.",
    "wrong_chip": "Not installed: this is not a {model}. It has another chip or flash size, or is protected by secure boot "
                  "or flash encryption. Nothing was changed.",
    "not_released": "Not installed: this app has no firmware for that board. Nothing was changed.",
    "no_release": "Not installed: there is no release for this board. Nothing was changed.",
    "offline": "Not installed: GitHub could not be reached. Nothing was changed. Check the internet connection and try "
               "again.",
    "bad_download": "Not installed: the downloaded file is damaged or incomplete. Nothing was changed." + _PRESS,
    "wrong_file": "Not installed: the release is not for this board. Nothing was changed.",
    "newer_app": "Not installed: the newest release needs a newer \"Zigbee Gateway Firmware\" app. Update that app first.",
    "cable": "Not installed: the newest release must be installed by cable from a computer. See the release page.",
    "signature": 'Not installed: the newest release has no valid signature of this project. Nothing was changed. Update the '
                 '"Zigbee Gateway Firmware" app and try again. If that does not help, report it.',
    "connection": "Not installed: the connection to the board broke. Nothing was changed." + _PRESS,
    "loader": "Not installed: the board could not be switched to update mode. Nothing was changed. Hold BOOT, press and "
              "release RESET, release BOOT, then press \"" + INSTALL + "\" again.",
    "different_board": "Not installed: another board is plugged in than the one that was to be erased. Nothing was changed."
                       + _PRESS,
    "failed": "Not installed: the board could not be examined. Nothing was changed." + _PRESS,
    "interrupted": "The installation was stopped before anything was changed." + _PRESS,
    "unfinished": "The installation was not finished, and the board does not work. Leave it plugged in and press \"" + INSTALL
                  + "\" again.",
    "faulty": "Firmware {version} was written, but the board does not pass the check. Make sure that it is a {model}. Then "
              "press \"" + INSTALL + "\" again.",
    "untested": "Firmware {version} was written, but could not be checked. Press \"" + INSTALL + "\" again: if the firmware "
                "answers, the app says so and erases nothing.",
}
# On a command line there are no buttons and no cards
_COMMAND_TEXTS = {
    "ok": "Firmware {version} is installed on the new board ...{last4} and passed the check on {moment}.",
    "confirm": "Nothing was changed yet. The board ...{last4} holds {what}. Installing {version} erases all of it for good. "
               "The option --erase {last4} allows that.",
    "expired": "Nothing was changed. The board ...{last4} holds {what}. The command \"new\" with --erase {last4} erases it.",
    "answers": "Not installed: this board already runs gateway firmware {running}. Nothing was changed. Use the command "
               "\"update\".",
    "missing": "Not installed: the board is not connected. Plug it in, or check --port.",
    "wrong_device": "Not installed: the device given with --port is not a {model}: it has another USB bridge. It was not "
                    "touched.",
}
_COMMAND_WORDS = ((f'Press "{INSTALL}" to', 'Give the command "new" to'),
                  (f'press "{INSTALL}" again', 'give the command "new" again'),
                  (f'Press "{INSTALL}" again', 'Give the command "new" again'))
_BOARD_KINDS = {"port_busy": "port_busy", "port": "connection", "no_loader": "loader", "link": "connection",
                "wrong_chip": "wrong_chip", "different_board": "different_board"}


def describe(contents):
    """For the confirmation: what is on the flash, from the fields of newboard.Contents."""
    named = redact(" ".join(filter(None, (contents.get("name"), contents.get("version")))))
    return {"blank": "nothing", "no_loader": "data but no firmware that can start, as after an unfinished installation",
            "gateway": f"gateway firmware {contents.get('version')} that does not answer",
            "other": f"other firmware ({named})"}.get(contents.get("kind"), "unknown contents")


def erase_label(mac, version):
    return f"Erase board ...{last4(mac)} and install {version}"


@dataclasses.dataclass(frozen=True)
class Pending:
    """A board that is not blank, and the question whether it may be erased."""
    token: str = dataclasses.field(repr=False)
    mac: str = dataclasses.field(repr=False)
    fingerprint: str = dataclasses.field(repr=False)
    version: str
    until: float      # by Clock.monotonic()
    connection: str   # of job.Hardware: changes when the board is unplugged

    @property
    def label(self):
        return erase_label(self.mac, self.version)


class Hardware(job.Hardware):
    def flash_new(self, request, **options):
        """flashproc.run() with the other child."""
        return flashproc.run({"port": self.path, **request}, command=list(newproc.COMMAND), **options)

    def usb_id(self):
        """"1a86:55d3" of the USB device behind the port, "" if it cannot be found out, as on macOS.
        UNVERIFIED-HW: that a container shows it here."""
        try:
            return ":".join(self.usb_file(name).lower() for name in ("idVendor", "idProduct"))
        except (OSError, ValueError):
            return ""


class Guard(job.Guard):
    """job.Guard, which it leaves as it is for all other jobs, and this one. new_board: the Profile that was chosen, or
    None. hardware: also with flash_new() and usb_id(). command_line: the texts name commands instead of buttons."""

    def __init__(self, *arguments, new_board=None, command_line=False, **options):
        super().__init__(*arguments, **options)
        self.new_board, self._command_line = new_board, command_line
        self._broken = None     # the result of an installation that left no working firmware, while another job runs
        self._pending = None
        self._confirmed = None  # the Pending of the job that runs, if it was confirmed
        self._only_examine = False
        self.examined = None    # what the last session found: Contents as a dictionary

    # -- outside view --

    @property
    def pending(self):
        """The Pending that can be confirmed now, or None: its time is over, or the board was unplugged since."""
        waiting = self._pending
        return waiting if waiting and self.clock.monotonic() < waiting.until and \
            self.hw.connection() == waiting.connection else None

    def may_erase(self, token):
        """Whether this is the token of a confirmation that is still open."""
        waiting = self.pending
        return bool(waiting and hmac.compare_digest(waiting.token.encode(), token.encode("utf-8", "surrogatepass")))

    @property
    def result_text(self):
        result = self.store.get("result")
        if not result or result.get("op") != OP:
            return super().result_text
        if result.get("zigbee") is None:
            return ""
        kind = "expired" if result["kind"] == "confirm" and not self.pending else result["kind"]
        fields = {"last4": "????", "what": "unknown contents", "model": "the chosen board", "running": "?", "version": "?",
                  **{k: v for k, v in result.items() if v is not None}, "moment": job.moment(result["at"])}
        text = _TEXTS.get(kind)
        if text and self._command_line:
            text = _COMMAND_TEXTS.get(kind, text)
            for button, command in _COMMAND_WORDS:
                text = text.replace(button, command)
        return job.cut(text.format(**fields)) if text else ""  # stored by another version of the app

    def run_new(self, source, token=None, examine=False):
        """The claimed job. source(progress) -> factory.Release. token: of the confirmation, or None. examine: only look
        what is on the flash; source is not used."""
        self._confirmed = self._pending if token is not None and self.may_erase(token) else None
        self._pending, self._only_examine = None, examine
        self.run(OP, source)

    # -- the job --

    def _work(self, op, source, newer_only):
        self._broken = None
        if op != OP:
            self._pending = None
            before = self.store.get("result") or {}
            if before.get("op") == OP and before.get("kind") in ("unfinished", "faulty"):
                self._broken = before
            return super()._work(op, source, newer_only)
        self._damaged, self._doubt = False, None
        self.examined = None
        self.activity = "Installing on a new board"
        profile = self.new_board
        self._stage("preparing", top={"result": None}, fresh=True, op=OP, model=profile and f"{profile.maker} {profile.model}")
        if not profile or not profile.released:
            raise job.Stop("not_released")
        if self.store.get("start_zigbee"):
            raise job.Stop("zigbee_waits")
        self._check_owner()
        request = {"op": "examine", "board": profile.board}
        if not self._only_examine:
            release = self._fetch(source)
            image = release.package.image
            request = {"op": "new", "board": profile.board, "package": str(release.path), "package_sha256": release.sha256,
                       "manifest": release.manifest, "proof": release.proof.as_dict()}
            self._stage("preparing", version=image.version, ncp_version=image.ncp_version)
            if self._confirmed and self._confirmed.version != image.version:
                self._confirmed = None  # there is a newer release by now: ask again
            self.activity = f"Installing {image.version} on a new board"
            self._show(12)
            self._check_terminate()
            self._check_owner()  # the download may have taken two minutes

        self._stage("asking")
        self._show(16)
        identity = self._first_answer()
        if identity:
            return self._leave_alone(identity)
        self._check_terminate()
        self._stage("examining")
        self._session(request)

    def _check_owner(self):
        """Stop if the device is missing, is another kind of USB device, or belongs to someone."""
        if self.hw.connection() is None:
            raise job.Stop("missing")
        usb = self.hw.usb_id()
        if usb and self.new_board.usb and usb != self.new_board.usb:
            log.warning("the USB device is %s, not %s", usb, self.new_board.usb)
            raise job.Stop("wrong_device")
        if not usb:
            log.info("the USB bridge of the board cannot be told here")
        if self.supervisor:
            try:
                uses = self.supervisor.is_installed() and self._zigbee_uses(self.supervisor.info())
                if not uses:
                    log.info("the Zigbee app does not run with this device, or is not installed")
            except SupervisorError as e:
                log.error("%s", e)
                raise job.Stop("supervisor") from None
            if uses:
                raise job.Stop("zigbee_uses")
        try:
            if self.hw.held():
                raise job.Stop("port_busy")
        except serial_port.PortError as e:
            log.warning("%s", redact(e))
            raise job.Stop("connection") from None

    def _zigbee_uses(self, info):
        """Whether the Zigbee app runs, or may run, with our device, even if it has not opened it yet."""
        options = info.get("options")
        if info.get("state") in ("stopped", "error", "unknown"):
            return False
        if not isinstance(options, dict):
            return True
        if options.get("network_address") or not options.get("device"):
            return False
        try:
            return self.hw.is_same(str(options["device"]))
        except serial_port.PortError:
            raise job.Stop("missing") from None

    def _leave_alone(self, identity):
        """It answers: never erase it. The board is taken over as with the job "read", if it is one of the chosen kind."""
        if profiles.of_version(identity.ncp_version) is None:
            raise job.Stop("other_radio")
        known = self._recognise(identity, True) if profiles.of_version(identity.ncp_version) is self.new_board else {}
        self._conclude("answers", known, running=identity.firmware_version)

    def _stop_zigbee(self):
        """job.Guard calls it when the port is busy, too."""
        if self.journal.get("op") == OP:
            raise job.Stop("port_busy")
        super()._stop_zigbee()

    def _session(self, request):
        confirmed = self._confirmed

        stages = []

        def progress(line):
            self._show(line["percent"])
            if line["stage"] not in stages:
                stages.append(line["stage"])
                log.info("board: %s", line["stage"].replace("_", " "))

        def go(record):
            mac = record["mac"]
            log.info("writing the board ...%s: %s", last4(mac), record["reason"])
            # The journal first. What was known about the firmware on the board is not true any more
            try:
                self._stage("erasing", mac=mac, hwaddr=mac[:6] + "fffe" + mac[6:],
                            top={"previous": None, "reading": None})
            except OSError:
                self._stage("examining", strict=False)
                raise
            self._interruptible = False
            return True

        if self.stop_at in newproc.STAGES:
            request = {**request, "stop_at": self.stop_at}
        done = self.hw.flash_new(
            {**request, "confirmed": confirmed and confirmed.fingerprint, "bound_mac": confirmed and confirmed.mac},
            on_progress=progress, on_switch=go, on_log=lambda text: log.info("%s", text), cancel=self._terminate,
            time_left=self._left, timeout=NEW_LIMIT)
        if done.returncode == flashproc.STOPPED and "stop_at" in request:
            self._die(flashproc.STOPPED)
        if not done.ok:
            log.warning("flash session: %s", done.code)
        if done.needs_reset:
            self._reset()
        if done.go_sent:
            return self._prove(certain=done.ok)
        self._stage("examining", strict=False)  # nothing was written, whatever go() has noted
        if done.cancelled:
            raise job.Cancelled
        if not done.ok:
            raise job.Stop(_BOARD_KINDS.get(done.code, "failed"))
        self._report_contents(done.fields)

    def _report_contents(self, fields):
        """Nothing was written."""
        self.examined = contents = fields["contents"]
        known = {"last4": last4(fields["mac"]), "what": describe(contents)}
        if fields["outcome"] == "examined":
            return self._conclude("blank" if contents["kind"] == "blank" else "contents", **known)
        version = self.journal["version"]
        self._pending = Pending(secrets.token_hex(16), fields["mac"], fields["fingerprint"], version,
                                self.clock.monotonic() + CONFIRM_TIME, self.hw.connection())
        self._conclude("confirm", **known)

    def _prove(self, certain):
        """The board was, or may have been, written: test it. certain: everything was written and compared."""
        self._stage("testing", strict=False)
        self._show(82)
        verdict, _ = self._test(self.journal["ncp_version"], "new")
        known = {"last4": last4(self.journal["mac"])}
        if verdict == "ok":
            return self._conclude("ok", {**self._recognise(self._verified, True), "previous": None}, **known)
        kind = "faulty" if verdict == "failed" else "untested"
        self._conclude(kind if certain else "unfinished", {"reading": None}, running=None, **known)

    def _conclude(self, kind, top=None, **known):
        broken, self._broken = self._broken, None
        if self.journal.get("op") == OP:
            kind = {"untested": "connection", "unchecked": "port_busy", "no_answer": "connection", "slow": "connection"}.get(
                kind, kind) if self.journal.get("stage") in ("preparing", "asking") else kind
            if kind == "interrupted" and self.journal.get("stage") in ("erasing", "testing"):
                kind = "unfinished"  # job.Guard.recover() after two errors
            known = {"model": self.journal.get("model"), **known}
        elif kind == "no_answer" and broken:
            # It is silent because of the installation. "Unplug it and press Install" would be the wrong advice
            kind = broken["kind"]
            known = {**{k: broken.get(k) for k in ("op", "version", "model", "last4")}, **known}
        super()._conclude(kind, top, **known)

    # -- recovery --

    def _recover(self):
        """Never writes. After "erasing" the board works only if everything had been written."""
        journal = self.journal
        if journal.get("op") != OP:
            return super()._recover()
        stage = journal.get("stage")
        if stage == "starting":
            return None
        log.info("unfinished job: %s, %s", OP, stage)
        if stage == "preparing":
            return self._conclude("interrupted")
        self._wait_for_port()
        self._reset()
        if stage in ("asking", "examining"):
            return self._conclude("interrupted")
        return self._prove(certain=False)


