# SPDX-License-Identifier: AGPL-3.0-or-later
"""The boards that the app can update, and everything that differs between them.

The app has no option for the board; it finds out:
- of_version() from what the running firmware answers. This decides what is offered and downloaded.
- detect() from the chip and the flash size that the ROM loader reports. This decides what is written: an image goes
  only to a board of its own profile, and a board that detect() does not know is left alone.

Only a new board has to be chosen by a person (newjob.py): it has no firmware that says which board it is, and the chip
does not know. new_board() names those that can be chosen.

A chip occurs once in the table, because by_chip_id() and by_chip_name() rely on it. A second board with the same chip
needs another way to tell the two apart.
"""
import dataclasses


@dataclasses.dataclass(frozen=True)
class Profile:
    board: str               # the key: "board" in the manifest
    maker: str               # this and the model are shown by Home Assistant
    model: str
    chip: str                # "chip" in the manifest
    chip_id: int             # in the image header and in the manifest
    chip_name: str           # what esptool calls it
    tag: str                 # in the firmware's version string
    project_name: str        # of the application, in the image and in the manifest
    flash_size: int
    slots: tuple             # addresses of ota_0 and ota_1
    slot_size: int
    otadata: tuple           # addresses of the two sectors
    partition_table_sha256: str  # of the 3,072 octets at 0x8000
    manifest_file: str       # name of the manifest in a release
    image_file: str          # name of the application image in a release, with {} for the version
    mapped: tuple            # soc.h of the chip: address ranges that the boot loader maps from flash
    loaded: tuple            # and those that it copies segments to
    block_revision: bool     # the boot loader compares the revision of the eFuse block
    bootloader_at: int       # where the chip's ROM looks for the boot loader
    factory_file: str        # name of the factory package in a release, with {} for the version
    released: bool           # releases contain it: only then it can be chosen as a new board
    usb: str                 # vendor and product of the USB bridge on the board, "" if not known

    def __repr__(self):
        return f"<{self.board}>"


S3 = Profile(
    board="waveshare-esp32-s3-lcd-1.28", maker="Waveshare", model="ESP32-S3-LCD-1.28",
    chip="esp32s3", chip_id=9, chip_name="ESP32-S3", tag="ESP32S3",
    project_name="rcp", flash_size=16 << 20, slots=(0x10000, 0x310000), slot_size=0x300000, otadata=(0xD000, 0xE000),
    partition_table_sha256="76765979e8593645be428978883e4eca2c09b98043abd86f0c7282897838cebc",
    manifest_file="esphazigbeegw-manifest.json", image_file="esphazigbeegw-rcp-{}.bin",
    mapped=((0x3C000000, 0x3E000000), (0x42000000, 0x44000000)),   # DROM, IROM
    loaded=((0x3FC88000, 0x3FD00000), (0x40370000, 0x403E0000),    # DRAM, IRAM
            (0x600FE000, 0x60100000), (0x50000000, 0x50002000)),   # RTC fast, RTC slow
    block_revision=True, bootloader_at=0, factory_file="esphazigbeegw-factory-{}.zip", released=True,
    usb="1a86:55d3")                                           # CH343P; the same on the ESP32-S3-DevKit N16R8

ESP32 = Profile(
    board="esp32-devkitc-v4", maker="Espressif", model="ESP32-DevKitC-V4",
    chip="esp32", chip_id=0, chip_name="ESP32", tag="ESP32",
    project_name="rcp_esp32", flash_size=4 << 20, slots=(0x10000, 0x200000), slot_size=0x1F0000,
    otadata=(0xD000, 0xE000),
    partition_table_sha256="34e04cbdd359dc4d3cfc3b0237762da1d3a0d8cf8aa729280eecfbaae9fb9ddb",
    manifest_file="esphazigbeegw-manifest-esp32-devkitc-v4.json",
    image_file="esphazigbeegw-rcp-esp32-devkitc-v4-{}.bin",
    mapped=((0x3F400000, 0x3F800000), (0x400D0000, 0x40400000)),   # DROM, IROM
    loaded=((0x3FFAE000, 0x40000000), (0x40080000, 0x400AA000),    # DRAM, IRAM
            (0x400C0000, 0x400C2000), (0x3FF80000, 0x3FF82000),    # RTC fast, by instruction and by data address
            (0x50000000, 0x50002000)),                             # RTC slow
    block_revision=False,  # esp_image_format.c leaves the check out for this chip
    bootloader_at=0x1000, factory_file="esphazigbeegw-factory-esp32-devkitc-v4-{}.zip",
    released=False,        # its transmit level has not been measured: docs/measurements/M16-esp32-rcp.md
    usb="")

PROFILES = {p.board: p for p in (S3, ESP32)}


def _find(**wanted):
    return next((p for p in PROFILES.values() if all(getattr(p, k) == v for k, v in wanted.items())), None)


def by_chip_id(chip_id):
    """Profile or None, like the other functions here."""
    return _find(chip_id=chip_id)


def by_chip_name(name):
    return _find(chip_name=name)


def detect(chip_name, flash_size):
    """From what the ROM loader reports."""
    return _find(chip_name=chip_name, flash_size=flash_size)


def new_board(board):
    """The profile of a board that can be chosen as a new one, or None."""
    profile = PROFILES.get(board) if isinstance(board, str) else None
    return profile if profile and profile.released else None


def of_version(ncp_version):
    """From "ESPHAZIGBEEGW/0.1.0; ESP32S3; Dec 26 2026". None for other firmware, too: it says nothing about the
    board that we could rely on."""
    parts = (ncp_version or "").split("; ")
    return _find(tag=parts[1]) if parts[0].startswith("ESPHAZIGBEEGW/") and len(parts) > 2 else None


# ---- the entry "board" of job.Store --------------------------------------------------------------------

def record(profile):
    """What to add to the entry. Nothing for the S3 board: the app knew only that one when it had no profiles. The same
    for None, a board that did not tell."""
    return {} if profile in (None, S3) else {"profile": profile.board}


def stored(entry):
    """Profile of the entry. Until the firmware or the ROM loader names another board it is the S3 board, as for the
    installations from before the profiles. That is safe: it decides only what is offered, not what is written."""
    return PROFILES.get((entry or {}).get("profile"), S3)
