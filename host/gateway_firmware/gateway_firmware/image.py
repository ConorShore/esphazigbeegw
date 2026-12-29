# SPDX-License-Identifier: AGPL-3.0-or-later
"""Application images and release manifests: parse them, refuse everything that does not fit the board.

load() applies the rules of the boot loader, check_firmware() those for a file we are asked to
install, parse_manifest() those for the manifest of a release. All take the profile of the board; the default is
the ESP32-S3 board, and an image or a manifest for another one is then refused.
"""
import dataclasses
import functools
import hashlib
import json
import re
import struct

from . import __version__
from . import profile as profiles
from .profile import S3

PROJECT, MARKER = "esphazigbeegw", b"ESPHAZIGBEEGW/"
SIZE_MIN = 64 * 1024  # the largest is the size of a slot
VERSION_MAX, SUMMARY_MAX = 16, 160
MANIFEST_SCHEMA = 1

HEADER = struct.Struct("<BBBBIB3sHBHH4sB")  # esp_image_header_t, 24 octets
SEGMENT = struct.Struct("<II")
DESCRIPTOR = struct.Struct("<II8s32s32s16s16s32s32sHHB")  # start of esp_app_desc_t
DESCRIPTOR_AT, DESCRIPTOR_MAGIC = HEADER.size + SEGMENT.size, 0xABCD5432
SEGMENTS_MAX, MMU_PAGE = 16, 0x10000


class ImageError(ValueError):
    """kind "damaged": incomplete or altered. kind "wrong": intact, but not for this gateway."""

    def __init__(self, kind, message):
        self.kind = kind
        super().__init__(message)


class ManifestError(ValueError):
    """kind "invalid": damaged or malformed. "wrong": for something else. "newer_app": this app is too
    old. "cable": must be installed by cable. "no_release": there is none for this board.
    "signature": not shown to be a release of this project, see signature.py."""

    def __init__(self, kind, message):
        self.kind = kind
        super().__init__(message)


# ---- versions ----------------------------------------------------------------------------------

_NUMBER = r"(?:0|[1-9][0-9]*)"
_SEMVER = re.compile(rf"({_NUMBER})\.({_NUMBER})\.({_NUMBER})(?:-([0-9A-Za-z-]+(?:\.[0-9A-Za-z-]+)*))?")


@functools.total_ordering
@dataclasses.dataclass(frozen=True, eq=False)
class Version:
    """SemVer 2.0.0 without build metadata, ordered by precedence."""
    core: tuple
    pre: tuple = ()  # identifiers, int or str

    @classmethod
    def parse(cls, text):
        """ValueError if it is not one."""
        found = _SEMVER.fullmatch(text) if isinstance(text, str) else None
        if not found:
            raise ValueError("not a semantic version without build metadata")
        pre = found[4].split(".") if found[4] else []
        if any(p.isdigit() and len(p) > 1 and p[0] == "0" for p in pre):
            raise ValueError("leading zero in a pre-release number")
        return cls(tuple(map(int, found.group(1, 2, 3))), tuple(int(p) if p.isdigit() else p for p in pre))

    @property
    def is_prerelease(self):
        return bool(self.pre)

    def _key(self):
        return self.core, not self.pre, tuple((isinstance(p, str), p) for p in self.pre)

    def __eq__(self, other):
        return isinstance(other, Version) and self._key() == other._key()

    def __lt__(self, other):
        return self._key() < other._key() if isinstance(other, Version) else NotImplemented

    def __hash__(self):
        return hash(self._key())

    def __str__(self):
        return ".".join(map(str, self.core)) + ("-" + ".".join(map(str, self.pre)) if self.pre else "")


# ---- images --------------------------------------------------------------------------------------

@dataclasses.dataclass(frozen=True)
class Image:
    size: int            # octets, appended SHA-256 included
    sha256: str          # of all octets, as in the manifest
    md5: str
    hash_appended: bool
    project_name: str
    version: str
    date: str
    time: str
    idf_version: str
    elf_sha256: str
    has_marker: bool     # contains "ESPHAZIGBEEGW/"
    profile: profiles.Profile  # of the board that it was checked for

    @property
    def ncp_version(self):
        """What this firmware answers to NCP_VERSION: the format and the cuts of firmware/rcp/main/main.c."""
        return f"ESPHAZIGBEEGW/{self.version[:16]}; {self.profile.tag}; {self.date[:16]}"

    @property
    def is_gateway(self):
        return self.project_name == self.profile.project_name and self.has_marker


def _within(ranges, start, end):
    return any(low <= start and end <= high for low, high in ranges)


def _text(field):
    raw = field.split(b"\0", 1)[0]
    if not all(0x20 <= c < 0x7F for c in raw):
        raise ImageError("damaged", "unreadable text in the application descriptor")
    return raw.decode("ascii")


def _header(raw, profile):
    fields = HEADER.unpack(raw)
    if fields[0] != 0xE9:
        raise ImageError("wrong", "not an ESP image")
    if fields[7] != profile.chip_id:
        raise ImageError("wrong", f"image for chip ID {fields[7]}, not {profile.chip_id}")
    if not 0 < fields[1] <= SEGMENTS_MAX:
        raise ImageError("damaged", f"{fields[1]} segments")
    return fields


def _walk(read, limit, profile):
    """Yield (offset of the data, load address, length) per segment, then the total image size."""
    header = _header(read(0, HEADER.size), profile)
    at = HEADER.size
    segments = []
    for _ in range(header[1]):
        if at + SEGMENT.size > limit:
            raise ImageError("damaged", "a segment ends outside the image")
        address, length = SEGMENT.unpack(read(at, SEGMENT.size))
        at += SEGMENT.size
        if length % 4 or length > limit - at:
            raise ImageError("damaged", "a segment ends outside the image")
        segments.append((at, address, length))
        at += length
    size = (at + 16) & ~15  # one octet of checksum at the end of a 16-octet block
    if header[12]:
        size += 32
    if size > limit:
        raise ImageError("damaged", "the image is incomplete")
    return header, segments, at, size


def image_size(read, limit=None, *, profile=S3):
    """Size of the image that read(offset, length) -> bytes gives access to, from its headers only. limit: at most
    so many octets, a slot if not given."""
    return _walk(read, profile.slot_size if limit is None else limit, profile)[3]


def profile_of(data):
    """The profile that the chip ID in the header names, for a file about which nothing else is known. Without a
    known chip ID that of the ESP32-S3 board: load() then says what is wrong."""
    named = len(data) >= HEADER.size and profiles.by_chip_id(HEADER.unpack_from(data)[7])
    return named or S3


def _check_sums(data, header, segments, end, size):
    """The checksum, and the SHA-256 if one is appended, of the image that _walk() went through."""
    word = 0
    for at, _address, length in segments:
        part = data[at:at + length]
        word ^= functools.reduce(lambda a, b: a ^ b, struct.unpack(f"<{length // 4}I", part), 0)
    check = 0xEF ^ (word & 0xFF) ^ (word >> 8 & 0xFF) ^ (word >> 16 & 0xFF) ^ (word >> 24)
    checksum_at = ((end + 16) & ~15) - 1
    if data[checksum_at] != check:
        raise ImageError("damaged", "the checksum is wrong")
    if header[12] and hashlib.sha256(data[:checksum_at + 1]).digest() != data[size - 32:size]:
        raise ImageError("damaged", "the appended SHA-256 is wrong")


def check_bootloader(data, profile):
    """ImageError unless these octets are one whole boot loader for the chip of this profile. It has no application
    descriptor, so load() does not take it."""
    data = bytes(data)
    header, segments, end, size = _walk(lambda at, n: data[at:at + n].ljust(n, b"\0"), len(data), profile)
    _check_sums(data, header, segments, end, size)
    if any(_within(profile.mapped, address, address) for _at, address, _length in segments):
        raise ImageError("wrong", "not a boot loader: it has segments that a boot loader would map")
    if size != len(data):
        raise ImageError("damaged", "octets after the end of the boot loader")
    if not header[12]:
        raise ImageError("wrong", "the boot loader has no appended SHA-256")


def load(data, chip_revision=None, block_revision=None, *, profile=S3):
    """Image, if the boot loader would start these octets (they may be followed by others), else
    ImageError. After image_load() and what it calls in ESP-IDF 6.1.1, components/bootloader_support/src/
    esp_image_format.c. A missing appended SHA-256 is accepted, as there. Not covered: segments that would
    overwrite the boot loader's own memory.
    Revisions are major * 100 + minor, of the chip and of its eFuse block; None skips that check."""
    data = bytes(data)
    if len(data) < DESCRIPTOR_AT + 256:
        raise ImageError("damaged", "too short for an image")
    header, segments, end, size = _walk(lambda at, n: data[at:at + n], len(data), profile)
    for index, (at, address, length) in enumerate(segments):
        mapped = _within(profile.mapped, address, address)
        if mapped and at % MMU_PAGE != address % MMU_PAGE:
            raise ImageError("damaged", f"segment {index} is not aligned to its address")
        if not mapped and address >= 0x10000000 and length and not _within(profile.loaded, address, address + length):
            raise ImageError("damaged", f"segment {index} has a bad load address")
    _check_sums(data, header, segments, end, size)
    for name, have, low, high in (
            ("chip", chip_revision, header[9], header[10]),
            ("eFuse block", block_revision if profile.block_revision else None,
             *struct.unpack_from("<HH", data, DESCRIPTOR_AT + 176))):
        unset = low == 0xFFFF and name != "chip"
        if have is not None and (have < low and not unset or high not in (0, 0xFFFF) and have > high):
            raise ImageError("wrong", f"the image does not support this {name} revision")
    d = DESCRIPTOR.unpack_from(data, DESCRIPTOR_AT)
    if d[0] != DESCRIPTOR_MAGIC:
        raise ImageError("wrong", "no application descriptor")
    body = data[:size]
    # MD5 because the ROM loader and esptool compare flash with it; the check against tampering is SHA-256.
    return Image(size=size, sha256=hashlib.sha256(body).hexdigest(), md5=hashlib.md5(body).hexdigest(),  # noqa: S324
                 hash_appended=bool(header[12]), version=_text(d[3]), project_name=_text(d[4]),
                 time=_text(d[5]), date=_text(d[6]), idf_version=_text(d[7]), elf_sha256=d[8].hex(),
                 has_marker=MARKER in body, profile=profile)


def check_firmware(data, manifest=None, digest=None, *, profile=None):
    """Every check of a file before the gateway is stopped. manifest: a Manifest, or None if the file was
    given by hand. digest: GitHub's "sha256:<hex>" for the file, if known. profile: default is that of the
    manifest, or else the ESP32-S3 board. Returns the Image."""
    data = bytes(data)
    profile = profile or (manifest.profile if manifest else S3)
    found = hashlib.sha256(data).hexdigest()
    if manifest and len(data) != manifest.size:
        raise ImageError("damaged", f"{len(data)} octets, the manifest says {manifest.size}")
    if manifest and found != manifest.sha256:
        raise ImageError("damaged", "the SHA-256 differs from the manifest")
    if digest and digest.lower() != "sha256:" + found:
        raise ImageError("damaged", "the SHA-256 differs from GitHub's digest")
    if data[:1] != b"\xe9":
        raise ImageError("wrong", "not an ESP image")
    if len(data) > profile.slot_size:
        raise ImageError("wrong", "too large for a slot")
    if len(data) < SIZE_MIN:
        raise ImageError("damaged", "too small for the gateway firmware")
    image = load(data, profile=profile)
    if image.size != len(data):
        raise ImageError("damaged", "octets after the end of the image")
    if not image.hash_appended:
        raise ImageError("wrong", "no appended SHA-256")
    if not image.is_gateway:
        raise ImageError("wrong", "not the gateway firmware")
    if not image.version:
        raise ImageError("wrong", "the image has no version")
    if manifest and image.version != manifest.version:
        raise ImageError("wrong", "the version differs from the manifest")
    if manifest and manifest.elf_sha256 and image.elf_sha256 != manifest.elf_sha256:
        raise ImageError("wrong", "the ELF SHA-256 differs from the manifest")
    return image


# ---- manifests -------------------------------------------------------------------------------------

@dataclasses.dataclass(frozen=True)
class Manifest:
    version: str
    prerelease: bool
    file: str
    size: int
    sha256: str
    elf_sha256: str     # "" if absent
    summary: str
    notes_url: str      # "" if absent
    released: str
    profile: profiles.Profile
    raw: dict = dataclasses.field(repr=False, compare=False)


def _hex(value, digits):
    return isinstance(value, str) and re.fullmatch(f"[0-9a-f]{{{digits}}}", value) is not None


def manifest_profile(source):
    """The profile that the manifest names as its board, for the check of a release. That of the ESP32-S3 board if
    there is none: parse_manifest() then says what is wrong."""
    try:
        m = json.loads(source)
        return profiles.PROFILES.get(m["board"], S3)
    except (ValueError, RecursionError, TypeError, KeyError):
        return S3


def manifest_version(source):
    """The version in the text of a manifest, before anything else is checked. ManifestError if there is none."""
    try:
        return str(Version.parse(json.loads(source)["version"]))
    except (ValueError, RecursionError, TypeError, KeyError):
        raise ManifestError("invalid", "the version is not a semantic version") from None


def parse_manifest(source, tag=None, updater_version=__version__, *, profile=S3):
    """Manifest from the text (bytes or str) of a release's manifest for this board, or ManifestError. tag: the
    release's Git tag, which must be "fw-v<version>"."""
    def need(condition, message, kind="invalid"):
        if not condition:
            raise ManifestError(kind, message)

    try:
        m = json.loads(source)
    except (ValueError, RecursionError) as e:
        raise ManifestError("invalid", "not JSON") from e
    need(isinstance(m, dict), "not a JSON object")
    need(m.get("project") == PROJECT, "for another project", "wrong")
    need(type(m.get("schema")) is int, "no schema number")
    need(m["schema"] <= MANIFEST_SCHEMA, "a newer manifest format", "newer_app")
    need(m["schema"] == MANIFEST_SCHEMA, "unknown manifest format")
    try:
        needed = Version.parse(m.get("min_updater_version"))
    except ValueError as e:
        raise ManifestError("invalid", "min_updater_version is not a version") from e
    need(needed <= Version.parse(updater_version), "needs a newer app", "newer_app")
    need(m.get("chip") == profile.chip and type(m.get("chip_id")) is not bool and m.get("chip_id") == profile.chip_id and
         m.get("board") == profile.board and m.get("flash_size") == profile.flash_size, "for other hardware", "wrong")

    text = m.get("version")
    try:
        Version.parse(text)
    except ValueError as e:
        raise ManifestError("invalid", "the version is not a semantic version") from e
    need(len(text) <= VERSION_MAX, f"the version has more than {VERSION_MAX} characters")
    need(tag is None or tag == "fw-v" + text, "tag and version differ")
    need(type(m.get("requires_cable_flash")) is bool, "requires_cable_flash is missing")
    need(not m["requires_cable_flash"], "must be installed by cable", "cable")
    need(m.get("partition_table_sha256") == profile.partition_table_sha256, "another flash layout", "wrong")

    app = m.get("application")
    need(isinstance(app, dict), "no application")
    need(app.get("project_name") == profile.project_name, "for another application", "wrong")
    need(app.get("file") == profile.image_file.format(text), "unexpected file name")
    need(type(app.get("size")) is int and SIZE_MIN <= app["size"] <= profile.slot_size, "size out of range")
    need(_hex(app.get("sha256"), 64), "no SHA-256")
    elf = app.get("elf_sha256", "")
    need(elf == "" or _hex(elf, 64), "bad ELF SHA-256")
    summary, notes, released = m.get("summary", ""), m.get("notes_url", ""), m.get("released", "")
    need(isinstance(summary, str) and len(summary) <= SUMMARY_MAX and summary.isprintable(), "bad summary")
    need(isinstance(notes, str) and (not notes or notes.startswith("https://github.com/")) and
         notes.isprintable(), "bad notes_url")
    need(isinstance(released, str), "bad release date")
    need(type(m.get("prerelease")) is bool, "prerelease is missing")
    return Manifest(version=text, prerelease=m["prerelease"], file=app["file"], size=app["size"],
                    sha256=app["sha256"], elf_sha256=elf, summary=summary, notes_url=notes,
                    released=released, profile=profile, raw=m)
