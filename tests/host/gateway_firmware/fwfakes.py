# SPDX-License-Identifier: AGPL-3.0-or-later
"""Synthetic firmware images and a flash chip in memory that can fail at any step."""
import hashlib
import pathlib
import struct

from gateway_firmware import board, otadata
from gateway_firmware.profile import ESP32, S3

ROOT = pathlib.Path(__file__).resolve().parents[3]
MAC = "020000000001"
SIZE = 16 * 1024 * 1024
SLOTS = S3.slots
FOLDERS = {S3: "rcp", ESP32: "rcp_esp32"}


def make_image(version="0.2.0", *, project="rcp", marker=True, chip=9, date="Jan  2 2027", fill=b"\x5a\xc3\x3c",
               size=66000, hashed=True, segments=None, min_rev=0, max_rev=99, magic=0xE9, elf=b"\x11" * 32,
               block=(0, 199)):
    """A small image with valid headers, checksum and SHA-256. It is made of segments (address, octets);
    the first begins with the application descriptor."""
    descriptor = struct.pack("<II8x32s32s16s16s32s32sHHB3x72x", 0xABCD5432, 0, version.encode(),
                             project.encode(), b"12:00:00", date.encode(), b"v6.1.1", elf, *block, 16)
    if segments is None:
        body = (b"ESPHAZIGBEEGW/%.16s\0\0" if marker else b"") + (version.encode() + fill) * size
        body = body[:(size - 24 - 256 - 8) // 4 * 4]
        segments = [(0x3C000020, descriptor + body), (0x3FC98000, fill[:1] * 512)]
    out = struct.pack("<BBBBIB3sHBHH4sB", magic, len(segments), 2, 0x4F, 0x40374000, 0xEE, bytes(3), chip, 0,
                      min_rev, max_rev, bytes(4), hashed)
    check = 0xEF
    for address, data in segments:
        out += struct.pack("<II", address, len(data)) + data
        for octet in data:
            check ^= octet
    out += bytes(15 - len(out) % 16) + bytes((check,))
    return out + hashlib.sha256(out).digest() if hashed else out


def make_esp32_image(version="0.2.0", *, size=66000, fill=b"\x5a\xc3\x3c", **options):
    """The same for the ESP32 board: other addresses, chip ID, project name and revisions."""
    if "segments" not in options:
        whole = make_image(version, size=size, fill=fill, **{k: v for k, v in options.items() if k in (
            "marker", "date", "elf", "block")}, project=options.get("project", "rcp_esp32"))
        length, = struct.unpack_from("<I", whole, 28)
        options["segments"] = [(0x3F400020, whole[32:32 + length]), (0x3FFB0000, fill[:1] * 512)]
    return make_image(version, **{"chip": 0, "max_rev": 399, **options})


def partition_table(profile=S3):
    """What gen_esp32part.py makes of partitions.csv."""
    kinds = {"data": 1, "app": 0}
    subtypes = {"nvs": 2, "ota": 0, "phy": 1, "ota_0": 0x10, "ota_1": 0x11}
    out = b""
    for line in (ROOT / "firmware" / FOLDERS[profile] / "partitions.csv").read_text().splitlines():
        if line.strip() and not line.startswith("#"):
            name, kind, subtype, offset, length = (f.strip() for f in line.split(",")[:5])
            octets = int(length[:-1]) << 20 if length.endswith("M") else int(length, 0)
            out += struct.pack("<HBBII16sI", 0x50AA, kinds[kind], subtypes[subtype], int(offset, 0), octets,
                               name.encode(), 0)
    out += b"\xeb\xeb" + b"\xff" * 14 + hashlib.md5(out).digest()
    return out.ljust(0xC00, b"\xff")


def make_flash(slot0=None, slot1=None, seqs=(None, None), profile=S3):
    """The whole flash with a boot area, the given slot contents and otadata entries."""
    flash = bytearray(b"\xff" * profile.flash_size)
    loader = bytes(range(256)) * 80
    flash[0:len(loader)] = loader
    flash[0x8000:0x8C00] = partition_table(profile)
    for address, data in zip(profile.slots, (slot0, slot1)):
        if data:
            flash[address:address + len(data)] = data
    for address, seq in zip(profile.otadata, seqs):
        if seq is not None:
            flash[address:address + 4096] = otadata.build(seq)
    return flash


class PowerLoss(Exception):
    """Not a LinkError: nothing in the package may catch it and go on."""


class FakeFlash:
    """board.FlashDevice on a bytearray, which outlives the object.

    A write is made of steps: per sector one erase and four programming steps, per otadata sector one
    programming step for each 8 octets of the entry. Reads are steps too. stop_at=n ends step n half done;
    then "raise" raises PowerLoss, "link" raises board.LinkError once, "silent" ignores all later writes
    without an error. Writes outside the allowlist fail the test, whoever asks."""

    def __init__(self, flash, *, mac=MAC, stop_at=None, mode="raise", identity=None, profile=S3):
        self.flash, self.stop_at, self.mode = flash, stop_at, mode
        self.profile = profile
        self.identity = identity or board.Identity(profile.chip_name, *((2, 103) if profile is S3 else (300, 0)),
                                                   profile.flash_size, mac, False)
        self.steps, self.dead = 0, False
        self.writes = []   # (address, length)
        self.restored = []
        self.resets = self.closes = 0
        self.after_write = None  # called with (address, length): damage something

    def _step(self):
        """True if the coming step must stop half way."""
        if self.dead and self.mode == "raise":
            raise PowerLoss
        self.steps += 1
        return self.steps == self.stop_at

    def _stopped(self):
        self.dead = self.mode != "link"
        if self.mode == "raise":
            raise PowerLoss
        if self.mode == "link":
            raise board.LinkError("simulated")

    def identify(self):
        if self._step():
            self._stopped()
        return self.identity

    def read(self, address, length):
        if self._step():
            self._stopped()
        return bytes(self.flash[address:address + length])

    def md5(self, address, length):
        return hashlib.md5(self.read(address, length)).hexdigest()

    def write(self, address, data, progress=None):
        board.check_write(address, len(data), self.profile)
        self.writes.append((address, len(data)))
        self._program(address, data, progress)
        if self.after_write:
            self.after_write(address, len(data))

    def restore_boot_sector(self, address, data):
        assert address < board.BOOT_AREA_SIZE and len(data) == 4096
        self.restored.append(address)
        self._program(address, data, None)

    def _program(self, address, data, progress):
        for at in range(0, len(data), 4096):
            part = data[at:at + 4096].ljust(4096, b"\xff")
            where = address + at
            old = bytes(self.flash[where:where + 4096])
            # an interrupted erase leaves bits of the old contents, some already 1
            self._change(where, bytes(o | (0x0F if i % 3 else 0xF0) for i, o in enumerate(old)), b"\xff" * 4096)
            cuts = [0, 8, 16, 24, 28, 32, 4096] if where in self.profile.otadata else [0, 1024, 2048, 3072, 4096]
            for low, high in zip(cuts, cuts[1:]):
                middle = (low + high) // 2
                torn = part[low:middle].ljust(high - low, b"\xff")
                self._change(where + low, torn, part[low:high])
            if progress:
                progress(min(at + 4096, len(data)), len(data))

    def _change(self, address, torn, new):
        stop = self._step()
        if not self.dead:
            self.flash[address:address + len(new)] = torn if stop else new
        if stop:
            self._stopped()

    def reset(self):
        if self.dead and self.mode == "raise":
            return
        self.resets += 1

    def close(self):
        self.closes += 1


def yes(_switch):
    return True


def session(fake, **options):
    """Board on a FakeFlash, or on the devices that a function returns for each speed."""
    return board.Board(fake if callable(fake) else lambda _speed: fake, **options)
