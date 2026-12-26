# SPDX-License-Identifier: AGPL-3.0-or-later
"""The two otadata sectors: which slot the boot loader starts, and how to change that. Pure functions.

Rules from ESP-IDF 6.1.1, components/bootloader_support/src: an entry counts only if its sequence
number is not 0xFFFFFFFF, its state is neither INVALID nor ABORTED and its CRC is right
(bootloader_common_loader.c:73-86). The highest sequence number wins, the first entry if equal
(:151-175), and starts slot (seq - 1) % 2 (bootloader_utility.c). Without such an entry the boot
loader begins with slot 0. If the image it wants is bad, it starts the other slot.
"""
import binascii
import dataclasses
import struct

SECTOR = 4096
SLOTS = 2
ENTRY = struct.Struct("<I20sII")  # esp_ota_select_entry_t: ota_seq, seq_label, ota_state, crc
BLANK = 0xFFFFFFFF
INVALID, ABORTED = 3, 4           # esp_ota_img_states_t
ERASED = b"\xff" * SECTOR


class OtadataError(ValueError):
    """No sequence number is left, or an argument is wrong."""


@dataclasses.dataclass(frozen=True)
class Entry:
    seq: int
    state: int
    crc: int

    @property
    def valid(self):
        return self.seq != BLANK and self.state not in (INVALID, ABORTED) and self.crc == crc(self.seq)

    @property
    def slot(self):
        """The slot this entry selects, if it is the active one."""
        return ((self.seq - 1) & 0xFFFFFFFF) % SLOTS


def crc(seq):
    return binascii.crc32(struct.pack("<I", seq), 0xFFFFFFFF)


def parse(sector):
    """The Entry at the start of an otadata sector."""
    seq, _label, state, check = ENTRY.unpack_from(sector)
    return Entry(seq, state, check)


def active(sectors):
    """Index of the sector whose entry the boot loader uses, or None."""
    entries = [parse(s) for s in sectors]
    usable = [i for i, e in enumerate(entries) if e.valid]
    return max(usable, key=lambda i: (entries[i].seq, -i)) if usable else None


def selected_slot(sectors):
    """The slot the boot loader tries first."""
    index = active(sectors)
    return 0 if index is None else parse(sectors[index]).slot


def selects(sectors, slot):
    """True if a valid entry names this slot. (Blank otadata starts slot 0, but does not name it.)"""
    index = active(sectors)
    return index is not None and parse(sectors[index]).slot == slot


def build(seq):
    """The 4,096 octets of a sector that hold this one entry."""
    if not 0 < seq < BLANK:
        raise OtadataError("sequence number out of range")
    return ENTRY.pack(seq, b"\xff" * 20, BLANK, crc(seq)).ljust(SECTOR, b"\xff")


def plan(sectors, slot):
    """What to write so that the boot loader takes this slot: (index of the sector, seq, 4,096 octets).
    Never the sector of the active entry: a torn write then leaves the old choice in force."""
    if slot not in range(SLOTS):
        raise OtadataError("no such slot")
    index = active(sectors)
    seq = 1 if index is None else parse(sectors[index]).seq + 1
    while ((seq - 1) & 0xFFFFFFFF) % SLOTS != slot:
        seq += 1
    return (0 if index is None else 1 - index), seq, build(seq)
