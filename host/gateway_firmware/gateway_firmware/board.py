# SPDX-License-Identifier: AGPL-3.0-or-later
"""The board in its ROM loader: which firmware is where, writing a slot, switching slots.

This is the only module that writes the flash of a gateway, and the only one that calls esptool. (The first installation
on a new board has a module and a process of its own, with other rules.) Two rules protect the board:
- check_write() allows the two application slots and the two otadata sectors of the board, nothing else. It runs in
  Board and again in EsptoolFlash, right before esptool is called. The one exception, putting back a
  changed boot area, accepts only the octets that this Board read itself.
- A slot is written only while otadata names the other slot and that one holds a valid image, or if no
  slot holds one.

Where the slots are depends on the board: Board takes the profile that the chip and the flash size name, and nothing is
written before the partition table was found to be that of the profile.

Every step can be cut off at any moment: tests/host/gateway_firmware/test_power_loss.py stops after
each flash operation and asks a model of the boot loader what would start.
"""
import collections
import dataclasses
import hashlib
import re
from typing import Protocol

from . import image as images
from . import last4, otadata, port as serial_port, profile as profiles, redact

SECTOR = 4096
BOOT_AREA_SIZE = 0x9000  # boot loader and partition table, from address 0
PARTITION_TABLE_AT, PARTITION_TABLE_SIZE = 0x8000, 3072
STUB_START_LIMIT = 3  # seconds
SPEEDS = (921600, 460800, 115200)  # never 1152000 or 2304000: docs/research/03-waveshare-board.md


class BoardError(Exception):
    """code: one of
    "port_busy"          another program has the port
    "port"               the port is missing or failed
    "no_loader"          the ROM loader was not reached at any speed
    "link"               the loader was reached, but reading failed at every speed
    "wrong_chip"         chip and flash size are not those of a known board, or the chip is protected
    "different_board"    the chip MAC is not that of the bound board
    "wrong_firmware"     the firmware that answered says it is for another kind of board than the chip is; nothing was
                         written
    "wrong_image"        the file is for another board; nothing was written
    "layout"             another partition table
    "write_failed"       the slot could not be written; the old firmware is still selected
    "unrecognised"       the firmware answers, but no slot can be told to be the one that runs; nothing was written
    "boot_area_restored" the boot area changed during the session and was put back; before "go" nothing was
                         switched, afterwards either slot may be selected
    "boot_area_damaged"  the same, but it could not be put back, or that is not known
    "no_previous"        no valid earlier image to return to
    "switch_failed"      otadata could not be written or read back; either slot may be selected
    "not_answering"      a rehearsal would overwrite a valid image although the selected one does not answer
    "not_healthy"        the same, although the selected one answers, but failed the test
    "cancelled"          stopped before the switch, which was not done
    "refused"            a rule of this module forbids the request (a bug in the caller)
    """

    def __init__(self, code, message):
        self.code = code
        super().__init__(message)


class LinkError(Exception):
    """The connection to the loader failed. Board tries again at the next lower speed."""


class WriteNotAllowed(BoardError):
    def __init__(self, address, length):
        super().__init__("refused", f"writing {length} octets at 0x{address:x} is not allowed")


def check_write(address, length, profile):
    """WriteNotAllowed unless this is one whole otadata sector of the board, or lies within one of its slots from a
    sector boundary on. profile: None allows nothing."""
    if profile and type(address) is int and type(length) is int and length > 0:
        if address in profile.otadata and length == SECTOR:
            return
        if address % SECTOR == 0 and any(a <= address and address + length <= a + profile.slot_size
                                         for a in profile.slots):
            return
    raise WriteNotAllowed(address if type(address) is int else -1, length if type(length) is int else -1)


# ---- flash access -------------------------------------------------------------------------------

@dataclasses.dataclass(frozen=True)
class Identity:
    chip: str
    revision: int        # major * 100 + minor
    block_revision: int  # eFuse block, same format
    flash_size: int      # octets, 0 if unknown
    mac: str = dataclasses.field(repr=False)  # 12 hexadecimal digits; log only the last 4
    protected: bool      # secure boot, flash encryption or secure download mode


class FlashDevice(Protocol):
    """What Board needs from a loader session. Each method raises LinkError if the connection fails."""

    def identify(self) -> Identity: ...
    def read(self, address: int, length: int) -> bytes: ...

    def write(self, address: int, data: bytes, progress=None) -> None:
        """Erase and write, only where check_write() allows it. progress(done, total)."""

    def restore_boot_sector(self, address: int, data: bytes) -> None: ...

    def md5(self, address: int, length: int) -> str:
        """Hexadecimal, computed by the board."""

    def reset(self) -> None:
        """Start the application."""

    def close(self) -> None: ...


class _Log:
    """The last lines that esptool wrote, without addresses, and a hook for its progress."""

    def __init__(self):
        self.lines = collections.deque(maxlen=20)
        self.progress = None


def _capture_esptool():
    """Replace esptool's console output for the whole process; returns the _Log. Must run before esptool is
    imported: reset.py binds the warning function at import, and its text contains the device path."""
    from esp_pylib.logger import EspLog, EspLogBase
    if hasattr(EspLog.instance, "captured"):
        return EspLog.instance.captured
    captured = _Log()

    class Logger(EspLogBase):
        def print(self, *args, **_):
            text = " ".join(map(str, args)).strip()
            if text:
                captured.lines.append(redact(text))

        err = warn = note = hint = debug = warning = error = print

        def set_verbosity(self, mode):
            pass

        def progress_bar(self, cur_iter, total_iters, prefix="", suffix="", bar_length=30):
            if captured.progress:
                captured.progress(cur_iter, total_iters)

    logger = Logger()
    logger.captured = captured
    EspLog.instance = logger
    return captured


class EsptoolFlash:
    """FlashDevice on esptool 5.7.0's Python API, with its stub loader. Checked against the source:
    cmds.py detect_chip:120, run_stub:2855, attach_flash:2035, detect_flash_size:702, write_flash:1311;
    loader.py change_baud:1629, read_flash:1679, flash_md5sum:1609, get_security_info:1252;
    targets/esp32s3.py read_mac, get_chip_revision, hard_reset; targets/esp32.py the same, without security info and
    without a revision of the eFuse block."""

    def __init__(self, esp, profile, log=None):
        self.esp, self.profile = esp, profile  # None: a chip that no profile has
        self.log = log or _Log()

    @classmethod
    def open(cls, path, speed, wait=0.0):
        """Restart the board into its loader. port.PortBusy, port.PortError, LinkError."""
        log = _capture_esptool()
        from esptool import cmds
        port = serial_port.open_port(path, 115200, wait)
        # esptool waits for the stub's greeting with the timeout that the port has; open_port() leaves 0
        port.timeout = STUB_START_LIMIT
        self = None
        try:
            with _link_errors(log):
                # detect_chip's type hint says str, but ESPLoader takes an open port (loader.py:441-485)
                esp = cmds.detect_chip(port, 115200, connect_attempts=4)
                self = cls(esp, profiles.by_chip_name(esp.CHIP_NAME), log)
                if not self.profile or esp.secure_download_mode:
                    return self  # identify() tells; nothing else works
                self.esp = esp = cmds.run_stub(esp)
                if not esp.IS_STUB:
                    raise LinkError("the stub loader did not start")
                if speed != 115200:
                    esp.change_baud(speed)
                cmds.attach_flash(esp)
                esp.flash_set_parameters(self.profile.flash_size)
                # Otherwise write_flash() reopens a lost port by itself and writes to whatever is there
                esp.WRITE_FLASH_ATTEMPTS = 1
            return self
        except BaseException:
            if port.is_open:
                try:
                    serial_port.pulse_reset(port)
                except OSError:
                    pass
                port.close()
            raise

    def identify(self):
        from esptool import cmds
        with _link_errors(self.log):
            esp = self.esp
            if not self.profile or esp.secure_download_mode:
                return Identity(esp.CHIP_NAME, 0, 0, 0, "", bool(esp.secure_download_mode))
            security = esp.get_security_info() if esp.SECURITY_INFO_SUPPORTED else None
            protected = bool(esp.get_secure_boot_enabled()) or bool(esp.get_flash_encryption_enabled())
            if security:
                protected = (protected or security["parsed_flags"]["SECURE_BOOT_EN"] or
                             security["flash_crypt_cnt"].bit_count() % 2 == 1)
            block = esp.get_blk_version_major() * 100 + esp.get_blk_version_minor() if self.profile.block_revision else 0
            size = re.fullmatch(r"(\d+)MB", cmds.detect_flash_size(esp) or "")
            return Identity(chip=esp.CHIP_NAME, revision=esp.get_chip_revision(),
                            block_revision=block,
                            flash_size=int(size[1]) << 20 if size else 0,
                            mac=bytes(esp.read_mac()).hex(), protected=protected)

    def read(self, address, length):
        with _link_errors(self.log):
            data = self.esp.read_flash(address, length)
        if len(data) != length:
            raise LinkError("a read returned the wrong length")
        return data

    def write(self, address, data, progress=None):
        data = bytes(data)
        check_write(address, len(data), self.profile)
        self._write_flash(address, data, progress)

    def restore_boot_sector(self, address, data):
        """Only for Board.restore: a sector of the boot area, with octets read in the same session."""
        if address not in range(0, BOOT_AREA_SIZE, SECTOR) or len(data) != SECTOR:
            raise WriteNotAllowed(address, len(data))
        self._write_flash(address, bytes(data), None)

    def _write_flash(self, address, data, progress):
        from esptool import cmds
        self.log.progress = progress
        try:
            with _link_errors(self.log):
                cmds.write_flash(self.esp, [(address, data)], compress=True, skip_flashed=True)
        finally:
            self.log.progress = None

    def md5(self, address, length):
        with _link_errors(self.log):
            return self.esp.flash_md5sum(address, length).lower()

    def reset(self):
        with _link_errors(self.log):
            self.esp.hard_reset()

    def close(self):
        self.esp._port.close()


class _link_errors:
    """Turn whatever esptool and pyserial raise for a bad connection into LinkError."""

    def __init__(self, log):
        self.log = log

    def __enter__(self):
        return self

    def __exit__(self, kind, e, _):
        if e is None or isinstance(e, LinkError):
            return False
        import struct
        import termios
        from esptool.util import FatalError
        if isinstance(e, (FatalError, OSError, termios.error, struct.error, EOFError, IndexError,
                          NotImplementedError)):
            # FatalError is a RuntimeError; OSError includes serial.SerialException and its timeouts
            text = redact(e).strip().splitlines()
            raise LinkError(f"{kind.__name__}: {text[0] if text else ''}"[:200]) from None
        return False


# ---- results -----------------------------------------------------------------------------------------

@dataclasses.dataclass(frozen=True)
class SlotInfo:
    slot: int
    image: images.Image | None  # None: the boot loader would refuse this slot
    problem: str = ""

    @property
    def valid(self):
        return self.image is not None

    def as_dict(self):
        """{"slot", "valid"} and either "problem" or the facts about the image."""
        if not self.image:
            return {"slot": self.slot, "valid": False, "problem": self.problem}
        i = self.image
        return {"slot": self.slot, "valid": True, "version": i.version, "project_name": i.project_name,
                "ncp_version": i.ncp_version, "sha256": i.sha256, "size": i.size, "is_gateway": i.is_gateway}


@dataclasses.dataclass(frozen=True)
class Switch:
    """One change of the selected slot. Store as_dict() before allowing it: switch_back() needs it."""
    sector: int             # 0 or 1: the otadata sector that is written
    seq: int
    from_slot: int | None   # None: there is nothing to switch back to
    to_slot: int
    ncp_version: str        # what the firmware in to_slot answers

    def as_dict(self):
        return dataclasses.asdict(self)

    @classmethod
    def from_dict(cls, d):
        """BoardError "refused" if this is not a dictionary made by as_dict()."""
        try:
            s = cls(**d)
            ok = (s.sector in (0, 1) and type(s.sector) is int and type(s.seq) is int and
                  0 < s.seq < otadata.BLANK and s.to_slot in (0, 1) and s.from_slot in (None, 0, 1) and
                  s.from_slot != s.to_slot and (s.seq - 1) % 2 == s.to_slot and
                  isinstance(s.ncp_version, str))
        except TypeError:
            ok = False
        if not ok:
            raise BoardError("refused", "malformed switch record")
        return s


@dataclasses.dataclass
class Outcome:
    """What an operation did. "outcome" is "probed", "rehearsed", "switched", "healed", "switched_back" or
    "not_needed" (switch_back() found the earlier slot selected already)."""
    outcome: str
    slots: list                      # SlotInfo of the slots that were read
    running_slot: int | None = None  # R of the specification, before the operation
    target_slot: int | None = None
    switch: Switch | None = None

    def as_dict(self):
        return {"outcome": self.outcome, "slots": [s.as_dict() for s in self.slots],
                "running_slot": self.running_slot, "target_slot": self.target_slot,
                "switch": self.switch.as_dict() if self.switch else None}


# ---- the board ------------------------------------------------------------------------------------------

def _nothing(*_):
    pass


class Board:
    """One flash session. Use it as a context manager: leaving it restarts the board.

    open_device(speed) -> FlashDevice puts the board into its loader. bound_mac: 12 hexadecimal digits of
    the only acceptable board, or None. report(stage, done, total) is called as work proceeds; what it
    raises ends the operation. save_boot_area(mac, octets) gets the boot area once. note(text) is called for
    every failure of the link, also if the next attempt succeeds.

    Operations raise BoardError. One that ends before its switch leaves the old firmware selected.
    """

    def __init__(self, open_device, *, bound_mac=None, speeds=SPEEDS, report=_nothing,
                 save_boot_area=None, note=_nothing):
        if not speeds or any(s not in SPEEDS for s in speeds):
            raise BoardError("refused", "speed not allowed")
        self._open_device, self._speeds = open_device, tuple(speeds)
        self._bound_mac = re.sub(r"[:-]", "", bound_mac).lower() if bound_mac else None
        self._report, self._save, self._note = report, save_boot_area, note
        self._device, self._level = None, 0
        self._boot_area = None  # as first read in this session
        self._boot_area_changed = False  # seen for certain, and not yet put back
        self._images = {}       # slot -> SlotInfo
        self._changed = set()   # slots written in this session
        self.identity = None
        self.profile = None     # of the board that is connected
        self.recognised = False  # its partition table is that of the profile, so it is a gateway and not just the chip
        self.speed = None
        self.reset_done = True  # False while the board is, or may be, in the loader

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.close()

    def close(self):
        """Restart the board into its application and release the port. Never raises for a failed link:
        see reset_done."""
        device, self._device = self._device, None
        if device:
            try:
                device.reset()
                self.reset_done = True
            except LinkError:
                pass
            finally:
                device.close()

    # -- connection --

    def _drop(self):
        device, self._device = self._device, None
        if device:
            device.close()

    def _connect(self):
        if self._device:
            return self._device
        self.speed = self._speeds[self._level]
        self._report("connect", 0, 1)
        untouched, self.reset_done = self.reset_done, False
        try:
            self._device = device = self._open_device(self.speed)
        except serial_port.PortError:  # nothing was opened
            self.reset_done = untouched
            raise
        found = device.identify()
        profile = profiles.detect(found.chip, found.flash_size)
        if not profile or found.protected:
            raise BoardError("wrong_chip", "not a known board, or protected by secure boot or flash encryption")
        wanted = self.identity.mac if self.identity else self._bound_mac
        if wanted and found.mac != wanted:
            raise BoardError("different_board", f"another board is connected (...{last4(found.mac)})")
        self.identity, self.profile = found, profile
        self._report("connect", 1, 1)
        return device

    def _run(self, step, code):
        """step(device), again at a lower speed when the link fails. At the lowest speed twice."""
        last = "?"
        tries = [*range(self._level, len(self._speeds)), len(self._speeds) - 1]
        for level in tries:
            if self._device is None:
                self._level = level
            try:
                return step(self._connect())
            except LinkError as e:
                last = str(e)
                self._note(f"{self.speed} baud: {last}")
                self._drop()
            except serial_port.PortBusy as e:
                raise BoardError("port_busy", str(e)) from None
            except serial_port.PortError as e:
                raise BoardError("port", str(e)) from None
        if self._boot_area_changed:
            code = "boot_area_damaged"
        raise BoardError(code if self.identity else "no_loader", last)

    # -- reading --

    def _recognise(self, table):
        self.recognised = hashlib.sha256(table).hexdigest() == self.profile.partition_table_sha256
        return self.recognised

    def _check_boot_area(self, device):
        """Read the boot area. The first time keep it and check the layout, later compare with it."""
        self._report("boot_area", 0, 1)
        found = device.read(0, BOOT_AREA_SIZE)
        if self._boot_area is None:
            if self._save:
                self._save(self.identity.mac, found)
            if not self._recognise(found[PARTITION_TABLE_AT:PARTITION_TABLE_AT + PARTITION_TABLE_SIZE]):
                raise BoardError("layout", "this board has a different flash layout")
            self._boot_area = found
        elif found != self._boot_area:
            self._restore_boot_area(device, found)
        self._boot_area_changed = False
        self._report("boot_area", 1, 1)

    def _restore_boot_area(self, device, found):
        """The only write outside the allowlist: sectors of the boot area that differ from what this
        session read at first."""
        again = device.read(0, BOOT_AREA_SIZE)
        if again == self._boot_area:
            return
        if again != found:
            raise LinkError("two reads of the boot area differ")
        self._boot_area_changed = True
        for at in range(0, BOOT_AREA_SIZE, SECTOR):
            good = self._boot_area[at:at + SECTOR]
            if again[at:at + SECTOR] != good:
                device.restore_boot_sector(at, good)
        if device.read(0, BOOT_AREA_SIZE) != self._boot_area:
            raise BoardError("boot_area_damaged", "the boot area changed and could not be put back")
        self._boot_area_changed = False
        raise BoardError("boot_area_restored", "the boot area changed and was put back")

    def _sectors(self, device):
        return [device.read(a, SECTOR) for a in self.profile.otadata]

    def _slot(self, device, slot):
        """SlotInfo, read once per session unless the slot was written."""
        if slot not in self._images:
            self._report("read_slot", slot, 2)
            base = self.profile.slots[slot]
            try:
                size = images.image_size(lambda at, n: device.read(base + at, n), profile=self.profile)
                found = images.load(device.read(base, size), self.identity.revision,
                                    self.identity.block_revision, profile=self.profile)
                self._images[slot] = SlotInfo(slot, found)
            except images.ImageError as e:
                self._images[slot] = SlotInfo(slot, None, str(e))
            self._report("read_slot", slot + 1, 2)
        return self._images[slot]

    def _find_running(self, device, answered):
        """The slot the boot loader starts, or None if no slot holds a valid image.
        answered: NCP_VERSION of the running firmware, or None. If only the slot that otadata does not
        select fits that answer, the boot loader must have refused the other one for a reason that our
        checks do not see, and the slot that answers is the good one."""
        first = otadata.selected_slot(self._sectors(device))
        order = [self._slot(device, first)]
        if not order[0].valid or answered and order[0].image.ncp_version != answered:
            order.append(self._slot(device, 1 - first))
        if answered:
            for info in order:
                if info.valid and info.image.ncp_version == answered:
                    return info.slot
        return next((info.slot for info in order if info.valid), None)

    # -- writing --

    def _write_otadata(self, device, sector, data):
        """Write one sector unless it is right already, and check both."""
        address = self.profile.otadata[sector]
        check_write(address, len(data), self.profile)
        before = self._sectors(device)
        if before[sector] != data:
            device.write(address, data)
            after = self._sectors(device)
            if after[1 - sector] != before[1 - sector]:
                raise BoardError("switch_failed", "the other otadata sector changed")
            if after[sector] != data:
                raise LinkError("otadata does not hold what was written")

    def _select_explicitly(self, device, slot):
        """Make a valid otadata entry name the slot that runs anyway."""
        sectors = self._sectors(device)
        if not otadata.selects(sectors, slot):
            self._report("select", 0, 1)
            sector, _seq, data = otadata.plan(sectors, slot)
            self._write_otadata(device, sector, data)
            if not otadata.selects(self._sectors(device), slot):
                raise BoardError("switch_failed", "otadata does not select the running slot")

    def _require_safe_target(self, device, running, target):
        """Refuse to write the slot that may be the only good one."""
        if running is None:
            if any(self._slot(device, s).valid for s in range(2) if s not in self._changed):
                raise BoardError("refused", "a slot holds a valid image")
        elif target == running or not self._slot(device, running).valid or running in self._changed or \
                not otadata.selects(self._sectors(device), running):
            raise BoardError("refused", "the running firmware is not secured")

    def _require_recognised(self, device, running, answered):
        """An answer proves that the boot loader started a slot. If the selected slot looks invalid to us and
        the other one does not fit the answer, our checks are stricter than the boot loader's, and a write
        could hit the firmware that runs."""
        if running is None or running != otadata.selected_slot(self._sectors(device)) and \
                self._slot(device, running).image.ncp_version != answered:
            raise BoardError("unrecognised", "the firmware answers, but its slot is not recognised")

    def _require_profile(self, device, answered, image=None):
        """The firmware that answered, and the image to be written, must be for the board that is connected."""
        if (profiles.of_version(answered) or self.profile) is not self.profile:
            raise BoardError("wrong_firmware", "the firmware that answered is for another board than this one")
        if image and image.profile is not self.profile:
            self._recognise(device.read(PARTITION_TABLE_AT, PARTITION_TABLE_SIZE))  # the caller wants to know
            raise BoardError("wrong_image", "the image is for another board")

    def _begin(self, answered, explicit=True, image=None):
        """Steps 1 to 6 of the specification. Returns the running slot or None. explicit: something will be
        written. image: the one that will be."""
        def step(device):
            self._require_profile(device, answered, image)
            self._check_boot_area(device)
            running = self._find_running(device, answered)
            if explicit and answered:
                self._require_recognised(device, running, answered)
            if explicit and running is not None:
                self._select_explicitly(device, running)
            return running
        return self._run(step, "link")

    def _switch(self, running, target, confirm):
        """Select the target, after confirm(Switch) returned true. Returns the Switch."""
        def prepare(device):
            info = self._slot(device, target)
            if not info.valid:
                raise BoardError("refused", "the target slot holds no valid image")
            sectors = self._sectors(device)
            if running is not None and not otadata.selects(sectors, running):
                raise BoardError("refused", "the running firmware is not selected")
            sector, seq, data = otadata.plan(sectors, target)
            return sectors, data, Switch(sector, seq, running, target, info.image.ncp_version)

        before, data, switch = self._run(prepare, "link")
        self._report("switch_ready", 0, 1)
        if not confirm(switch):
            raise BoardError("cancelled", "stopped before the switch")

        def step(device):
            keep = 1 - switch.sector
            if self._sectors(device)[keep] != before[keep]:
                raise BoardError("switch_failed", "the other otadata sector changed")
            self._report("switching", 0, 1)
            self._write_otadata(device, switch.sector, data)
            if not otadata.selects(self._sectors(device), target):
                raise BoardError("switch_failed", "otadata does not select the new slot")
            self._check_boot_area(device)  # it shares a 64 KB erase block with otadata
        self._run(step, "switch_failed")
        self._report("switching", 1, 1)
        return switch

    def known_slots(self):
        """What this session has learned about the slots so far: SlotInfo.as_dict() of each."""
        return [s.as_dict() for s in self._known()]

    def _known(self):
        return [self._images[s] for s in sorted(self._images)]

    # -- operations --

    def probe(self, answered=None):
        """Read-only: chip, layout, both slots. Outcome "probed"."""
        def step(device):
            running = self._begin_probe(device, answered)
            for slot in range(2):
                self._slot(device, slot)
            return running
        running = self._run(step, "link")
        return Outcome("probed", self._known(), running)

    def _begin_probe(self, device, answered):
        self._require_profile(device, answered)
        self._check_boot_area(device)
        return self._find_running(device, answered)

    def install(self, data, answered, confirm, *, heal=True, rehearse=False, failed=False):
        """Write the image into the slot that does not run, and switch to it unless this is a rehearsal.

        data: a file that passes image.check_firmware(). answered: the NCP_VERSION that the running firmware
        gave just before, None if it did not answer. failed: it answered, but did not pass the test.
        confirm(Switch) -> bool is asked right before the switch; False cancels.
        Outcome "switched" or "rehearsed". If the running firmware is not healthy (no answer, failed, or an
        answer that its image does not give), heal is set and the other slot holds a valid gateway image,
        nothing is installed: that slot is selected instead, outcome "healed". Verify it, and call install()
        in a new session, with its answer, or after switch_back() with heal=False. A rehearsal refuses then:
        "not_answering" or "not_healthy".
        """
        try:
            new = images.check_firmware(data, profile=images.profile_of(data))
        except images.ImageError as e:
            raise BoardError("refused", f"unusable image: {e}") from None
        running = self._begin(answered, image=new)
        healthy = running is None or answered is not None and not failed and \
            self._images[running].image.ncp_version == answered
        if not healthy and (heal or rehearse):
            other = self._run(lambda device: self._slot(device, 1 - running), "link")
            if other.valid and other.image.is_gateway:
                if rehearse:
                    raise BoardError("not_healthy" if answered else "not_answering",
                                     "the other slot may hold the last good firmware")
                switch = self._switch(running, 1 - running, confirm)
                return Outcome("healed", self._known(), running, 1 - running, switch)
        target = 0 if running is None else 1 - running
        old = self._known()

        def step(device):
            self._require_profile(device, None, new)
            self._check_boot_area(device)
            self._require_safe_target(device, running, target)
            self._report("write", 0, len(data))
            self._changed.add(target)
            self._images.pop(target, None)
            address = self.profile.slots[target]
            check_write(address, len(data), self.profile)
            device.write(address, data, lambda done, total: self._report("write", done, total))
            self._report("verify", 0, 1)
            if device.md5(address, len(data)) != new.md5:
                raise LinkError("the slot does not hold what was written")
            self._check_boot_area(device)
            self._report("verify", 1, 1)
        self._run(step, "write_failed")
        self._images[target] = SlotInfo(target, new)
        slots = [s for s in old if s.slot != target] + [self._images[target]]
        if rehearse:
            return Outcome("rehearsed", slots, running, target)
        return Outcome("switched", slots, running, target, self._switch(running, target, confirm))

    def return_to_previous(self, sha256, answered, confirm):
        """Select the slot that does not run, if its image has this SHA-256. Outcome "switched".
        BoardError "no_previous" otherwise."""
        running = self._begin(answered, explicit=False)
        other = None if running is None else self._run(lambda device: self._slot(device, 1 - running), "link")
        if not (other and other.valid and other.image.is_gateway and other.image.sha256 == sha256):
            raise BoardError("no_previous", "there is no earlier firmware on the board to return to")
        self._run(lambda device: self._select_explicitly(device, running), "link")
        return Outcome("switched", self._known(), running, 1 - running,
                       self._switch(running, 1 - running, confirm))

    def switch_back(self, switch):
        """Undo a Switch, whether it was carried out or not: blank the sector that it wrote. Outcome
        "switched_back" or "not_needed". BoardError "no_previous", with nothing written, if the earlier slot
        holds no valid image or would not start then."""
        if switch.from_slot is None:
            raise BoardError("no_previous", "there was no valid firmware before")

        def step(device):
            self._check_boot_area(device)
            sectors = self._sectors(device)
            old = self._slot(device, switch.from_slot)
            if not old.valid:
                raise BoardError("no_previous", "the earlier firmware is damaged")
            index = otadata.active(sectors)
            if index != switch.sector or otadata.parse(sectors[index]).seq != switch.seq:
                if otadata.selected_slot(sectors) == switch.from_slot:
                    return "not_needed"
                raise BoardError("refused", "otadata was changed by something else")
            blanked = list(sectors)
            blanked[switch.sector] = otadata.ERASED
            if otadata.selected_slot(blanked) != switch.from_slot:
                raise BoardError("no_previous", "the earlier firmware would not start")
            self._report("switching_back", 0, 1)
            self._write_otadata(device, switch.sector, otadata.ERASED)
            self._check_boot_area(device)
            return "switched_back"
        done = self._run(step, "switch_failed")
        self._report("switching_back", 1, 1)
        return Outcome(done, self._known(), switch.to_slot, switch.from_slot, switch)
