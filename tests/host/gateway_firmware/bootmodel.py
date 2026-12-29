# SPDX-License-Identifier: AGPL-3.0-or-later
"""Model of what the ESP-IDF 6.1.1 boot loader does with our partition tables and sdkconfigs: no factory
or test partition, no rollback, no anti-rollback, no secure boot, validation always on.

Written from the C source and on purpose without using the package under test. Line numbers are those of
components/bootloader_support/src at tag v6.1.1. The constants are those of the ESP32-S3 board; every function takes
the Chip for another one.
"""
import hashlib
import struct
import typing
import zlib

OTADATA, SLOTS, SLOT_SIZE = 0xD000, (0x10000, 0x310000), 0x300000


class Chip(typing.NamedTuple):
    chip_id: int
    mapped: tuple  # should_map(): SOC_DROM_LOW to _HIGH, SOC_IROM_LOW to _HIGH
    slots: tuple
    slot_size: int


S3 = Chip(9, ((0x3C000000, 0x3E000000), (0x42000000, 0x44000000)), SLOTS, SLOT_SIZE)
ESP32 = Chip(0, ((0x3F400000, 0x3F800000), (0x400D0000, 0x40400000)), (0x10000, 0x200000), 0x1F0000)


def _crc(seq):  # bootloader_common_loader.c:73-76; esp_rom_crc32_le(UINT32_MAX, ...) inverts in and out
    return zlib.crc32(seq.to_bytes(4, "little"), 0xFFFFFFFF)


def _invalid(entry):  # bootloader_common_loader.c:78-81
    seq, state, _ = entry
    return seq == 0xFFFFFFFF or state in (3, 4)


def first_choice(flash):
    """bootloader_utility.c:375, bootloader_utility_get_selected_boot_partition(): (index to begin with,
    ota_has_initial_contents). -1 is FACTORY_INDEX."""
    entries = []
    for i in range(2):  # bootloader_common_read_otadata()
        raw = flash[OTADATA + 4096 * i:OTADATA + 4096 * i + 32]
        entries.append((*struct.unpack("<I20xII", raw),))
    good_crc = [e[0] != 0xFFFFFFFF and e[2] == _crc(e[0]) for e in entries]
    if all(map(_invalid, entries)):
        return 0, not any(good_crc)
    valid = [not _invalid(e) and e[2] == _crc(e[0]) for e in entries]  # :83-86
    if valid[0] and valid[1]:  # bootloader_common_select_otadata(), :151-175
        active = 0 if entries[0][0] >= entries[1][0] else 1
    elif valid[0] or valid[1]:
        active = 0 if valid[0] else 1
    else:
        return -1, False
    return ((entries[active][0] - 1) & 0xFFFFFFFF) % 2, False


def image_ok(flash, slot, chip=S3):
    """esp_image_format.c image_load() with ESP_IMAGE_LOAD, for an application partition."""
    slot_size = chip.slot_size
    part = memoryview(flash)[chip.slots[slot]:chip.slots[slot] + slot_size]
    magic, count = part[0], part[1]
    if magic != 0xE9 or struct.unpack_from("<H", part, 12)[0] != chip.chip_id or count > 16:  # verify_image_header()
        return False
    at, xor = 24, 0
    for i in range(count):  # process_segments()
        if at + 8 > slot_size:
            return False
        address, length = struct.unpack_from("<II", part, at)
        at += 8
        if length % 4 or at + length > slot_size:  # verify_segment_header()
            return False
        mapped = any(low <= address < high for low, high in chip.mapped)
        if mapped and at % 0x10000 != address % 0x10000:
            return False
        for (word,) in struct.iter_unpack("<I", part[at:at + length]):
            xor ^= word
        at += length
    check = 0xEF
    for octet in xor.to_bytes(4, "little"):
        check ^= octet
    end = at + 1 + (-(at + 1) % 16)  # process_checksum()
    if end + 32 > slot_size or part[end - 1] != check:
        return False
    # process_appended_hash_and_sig(), verify_simple_hash()
    return part[23] == 0 or hashlib.sha256(part[:end]).digest() == bytes(part[end:end + 32])


def boot(flash, chip=S3):
    """bootloader_utility.c:575, bootloader_utility_load_boot_image(): the slot that starts, or None.
    flash is a bytearray; like the boot loader this repairs blank otadata (:487, set_actual_ota_seq)."""
    start, initial = first_choice(flash)
    order = [*range(start, -1, -1), *range(start + 1, 2)]  # backwards first, then forwards
    for slot in order:
        if image_ok(flash, slot, chip):
            if initial and start >= 0:
                entry = struct.pack("<I20sII", slot + 1, b"\xff" * 20, 2, _crc(slot + 1))
                flash[OTADATA:OTADATA + 4096] = entry.ljust(4096, b"\xff")
            return slot
    return None
