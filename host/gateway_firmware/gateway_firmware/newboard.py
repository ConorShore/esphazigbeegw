# SPDX-License-Identifier: AGPL-3.0-or-later
"""A new board in its ROM loader: is it empty, what is on it, and the first installation.

This is the only module that writes outside the application slots and otadata. Updates cannot get here: board.py does not
know this module, and only newproc.py, a process of its own that only the job "new" starts, uses it. The rules:
- check_piece() and check_part() allow whole pieces of the flash to be blanked, and octets of the checked factory package
  at the address where they belong. Nothing else, whoever asks.
- Both need a Permit, which only NewBoard.install() makes: either every octet of the flash was found to be 0xFF in this
  session, or a person has confirmed what is on this chip (Contents.fingerprint). FactoryFlash compares the permit with
  the chip before every write.
- The boot loader is written last and its first sector, which the chip's ROM looks for, at the very end. Until then
  nothing can start, and wherever it is cut off, the ROM loader is still there for another attempt.

Blanking is a write of 0xFF, for which the stub loader erases first; there is no other way to erase in this package.
"""
import dataclasses
import hashlib
import json
import struct

from . import board as boards, factory, image as images
from .board import BoardError, LinkError, SECTOR

PIECE = 1 << 20  # octets that are compared and blanked at once
BLANK = b"\xff" * PIECE
BLANK_MD5 = hashlib.md5(BLANK).hexdigest()  # noqa: S324  the checksum that the loader computes
TABLE_ENTRY = struct.Struct("<HBBII16sI")
NAME_MAX = 24
KINDS = ("blank", "no_loader", "gateway", "other", "unknown")


@dataclasses.dataclass(frozen=True)
class Contents:
    """What is on the flash. kind:
    "blank"      nothing: every octet is 0xFF
    "no_loader"  something, but no boot loader, so nothing that could start. An installation that was cut off leaves this
    "gateway"    the flash layout of a gateway and gateway firmware in a slot, which did not answer
    "other"      other firmware with a name
    "unknown"    anything else"""
    kind: str
    name: str = ""         # of the firmware, short and printable
    version: str = ""
    boot_area: str = ""    # SHA-256 of the first BOOT_AREA_SIZE octets

    def fingerprint(self, mac):
        """What a confirmation is for: these contents on this chip. Not the whole flash, because the firmware on it may
        write its own data between two sessions."""
        return hashlib.sha256(json.dumps([mac, *dataclasses.astuple(self)]).encode()).hexdigest()


@dataclasses.dataclass(frozen=True)
class Permit:
    """To blank and write one chip."""
    mac: str = dataclasses.field(repr=False)
    reason: str  # "blank" or "confirmed"
    package: factory.Package


class NotPermitted(BoardError):
    def __init__(self, message):
        super().__init__("refused", message)


def check_piece(permit, mac, address):
    """NotPermitted unless this is the start of a whole piece of the flash of the board that the permit is for."""
    _check_permit(permit, mac)
    if type(address) is not int or address not in range(0, permit.package.profile.flash_size, PIECE):
        raise NotPermitted("not a piece of the flash")


def check_part(permit, mac, address, data):
    """NotPermitted unless the package has exactly these octets at this address: a part from a sector boundary on, up to
    another one or to its end."""
    _check_permit(permit, mac)
    if type(address) is int and address % SECTOR == 0 and data:
        for start, part in permit.package.parts:
            at = address - start
            if 0 <= at and part[at:at + len(data)] == data and (len(data) % SECTOR == 0 or at + len(data) == len(part)):
                return
    raise NotPermitted("these octets do not belong at this address")


def _check_permit(permit, mac):
    if type(permit) is not Permit or permit.reason not in ("blank", "confirmed") or not mac or permit.mac != mac:
        raise NotPermitted("there is no permission to write this chip")


class FactoryFlash(boards.EsptoolFlash):
    """The device for NewBoard."""

    def mac(self):
        with boards._link_errors(self.log):
            return bytes(self.esp.read_mac()).hex()

    def blank_piece(self, permit, address):
        check_piece(permit, self.mac(), address)
        self._write_flash(address, BLANK, None)

    def write_part(self, permit, address, data, progress=None):
        data = bytes(data)
        check_part(permit, self.mac(), address, data)
        self._write_flash(address, data, progress)


# ---- what is on it ---------------------------------------------------------------------------------------------

def _plain(raw):
    """A short name for a status and a log, whatever a foreign flash has there."""
    text = raw.split(b"\0", 1)[0].decode("ascii", "replace")
    return "".join(c for c in text if c.isascii() and c.isprintable() and c not in "<>&\"'`")[:NAME_MAX].strip()


def _applications(table):
    """Addresses of the application partitions in a partition table."""
    for at in range(0, len(table) - TABLE_ENTRY.size + 1, TABLE_ENTRY.size):
        magic, kind, _subtype, address, _size, _name, _flags = TABLE_ENTRY.unpack_from(table, at)
        if magic != 0x50AA:
            return
        if kind == 0:
            yield address


def examine(read, blank, profile):
    """Contents. read(address, length) -> octets; blank: every piece was found blank."""
    if blank:
        return Contents("blank")
    area = read(0, boards.BOOT_AREA_SIZE)
    digest = hashlib.sha256(area).hexdigest()
    if area[profile.bootloader_at] != 0xE9:
        return Contents("no_loader", boot_area=digest)
    table = area[factory.PARTITION_TABLE_AT:][:factory.PARTITION_TABLE_SIZE]
    ours = hashlib.sha256(table).hexdigest() == profile.partition_table_sha256
    for address in list(_applications(table))[:8]:
        if address % SECTOR or address + 512 > profile.flash_size:
            continue
        head = read(address, 512)
        fields = images.DESCRIPTOR.unpack_from(head, images.DESCRIPTOR_AT)
        if head[0] != 0xE9 or fields[0] != images.DESCRIPTOR_MAGIC:
            continue
        version, name = _plain(fields[3]), _plain(fields[4])
        if ours and name == profile.project_name:
            return Contents("gateway", name, version, digest)
        if name:
            return Contents("other", name, version, digest)
    return Contents("unknown", boot_area=digest)


# ---- the board -------------------------------------------------------------------------------------------------

class NewBoard(boards.Board):
    """One session with a board that gets its first firmware. The connection, its speeds, and the comparison of chip,
    flash size, protection and MAC after every new connection are those of Board. open_device(speed) -> FactoryFlash.
    None of the operations of Board is meant for it.

    report() gets the stages "connect", "examine", "blank", "write", "compare", "boot_loader", "first_sector"."""

    def __init__(self, open_device, profile, **options):
        super().__init__(open_device, **options)
        self._wanted = profile

    def _connect(self):
        device = super()._connect()
        if self.profile is not self._wanted:
            raise BoardError("wrong_chip", f"this is an {self.profile.chip_name}, not the chosen board")
        return device

    def _look(self, device):
        """Contents, always from the beginning: after a lost connection the board may have run in between."""
        pieces, blank = self._wanted.flash_size // PIECE, True
        for n in range(pieces):
            self._report("examine", n, pieces)
            blank = device.md5(n * PIECE, PIECE) == BLANK_MD5 and blank
        found = examine(device.read, blank, self._wanted)
        self._report("examine", pieces, pieces)
        return found

    def examine(self):
        """Read-only: what is on the flash."""
        return self._run(self._look, "link")

    def install(self, package, confirmed, go):
        """Write the factory package. confirmed: the fingerprint that a person has agreed to lose, or None.
        go(Permit) -> bool is asked once, right before the first change. Returns (Contents, whether it was written).
        Not written: the flash is not blank, and what is on it was not confirmed.
        BoardError before go(): nothing was changed. Afterwards the board may be unable to start."""
        if package.profile is not self._wanted:
            raise BoardError("refused", "the package is for another board")
        found = self.examine()
        if found.kind != "blank" and (confirmed is None or found.fingerprint(self.identity.mac) != confirmed):
            return found, False
        try:
            images.load(package.application, self.identity.revision, self.identity.block_revision, profile=self._wanted)
        except images.ImageError as e:
            raise BoardError("wrong_chip", str(e)) from None
        permit = Permit(self.identity.mac, "blank" if found.kind == "blank" else "confirmed", package)
        if not go(permit):
            raise BoardError("cancelled", "stopped before the first change")
        self._run(lambda device: self._write_all(device, permit), "write_failed")
        return found, True

    def _write_all(self, device, permit):
        """All of it from the beginning, also after a lost connection. Piece 0 comes first, so that whatever was on the
        board cannot start any more."""
        package, pieces = permit.package, self._wanted.flash_size // PIECE
        for n in range(pieces):
            self._report("blank", n, pieces)
            if device.md5(n * PIECE, PIECE) != BLANK_MD5:
                device.blank_piece(permit, n * PIECE)
                if device.md5(n * PIECE, PIECE) != BLANK_MD5:
                    raise LinkError("the flash is not blank after it was erased")
        self._report("blank", pieces, pieces)

        (loader_at, loader), (table_at, table), (application_at, application) = package.parts
        self._report("write", 0, len(application))
        device.write_part(permit, application_at, application, lambda done, total: self._report("write", done, total))
        device.write_part(permit, table_at, table)
        self._compare(device, package.flash(bootloader=False), pieces)

        self._report("boot_loader", 0, 1)
        if loader[SECTOR:]:
            device.write_part(permit, loader_at + SECTOR, loader[SECTOR:])
            expected = package.flash()
            expected[loader_at:loader_at + SECTOR] = BLANK[:SECTOR]
            self._compare(device, expected, 1)
        self._report("first_sector", 0, 1)
        device.write_part(permit, loader_at, loader[:SECTOR])
        self._compare(device, package.flash(), 1)
        self._report("first_sector", 1, 1)

    def _compare(self, device, expected, pieces):
        """The first pieces of the flash with what they should hold."""
        for n in range(pieces):
            self._report("compare", n, pieces)
            wanted = hashlib.md5(expected[n * PIECE:(n + 1) * PIECE]).hexdigest()  # noqa: S324
            if device.md5(n * PIECE, PIECE) != wanted:
                raise LinkError("the flash does not hold what was written")
