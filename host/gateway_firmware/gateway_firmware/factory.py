# SPDX-License-Identifier: AGPL-3.0-or-later
"""The factory package of a release: everything that a new board needs. Pure functions.

Nothing in the archive decides where something is written: the addresses are those of the board's profile, and an archive
that names others is refused. What is checked against what:
- manifest, archive and application against SHA256SUMS of the release;
- the application against the manifest, as for an update, and the partition table against the manifest and the profile;
- the boot loader against SHA256SUMS only, through the archive, because the manifest does not name it, and against itself:
  chip, checksum, hash, size, and the settings of the flash that flash_args asks esptool for;
- manifest, SHA256SUMS and archive against the signed statement of the release (signature.py). SHA256SUMS finds damage. Only
  the signature says who made the files.
scripts/ci/release_assets.py makes the archive, and runs these checks on it before a release (check-factory).
"""
import dataclasses
import hashlib
import io
import logging
import pathlib
import re
import struct
import zipfile
import zlib

from . import __version__, image as images, profile as profiles, signature as signatures

log = logging.getLogger("gateway_firmware")

SUMS = "SHA256SUMS"
SUMS_LIMIT, ARCHIVE_LIMIT, TEXT_LIMIT = 64 * 1024, 4 * 1024 * 1024, 64 * 1024
SECTOR = 4096
PARTITION_TABLE_AT, PARTITION_TABLE_SIZE = 0x8000, 3072
OTADATA_SIZE = 2 * SECTOR
BOOTLOADER, TABLE, OTADATA, ARGUMENTS, README = (
    "bootloader.bin", "partition-table.bin", "ota_data_initial.bin", "flash_args", "README.txt")
_SUM = re.compile(r"([0-9a-f]{64})  ([A-Za-z0-9._-]+)")
_MODES, _SIZES = ("qio", "qout", "dio", "dout"), ("1MB", "2MB", "4MB", "8MB", "16MB")
_FREQUENCIES = {0: "40m", 1: "26m", 2: "20m", 15: "80m"}  # of the ESP32 and the ESP32-S3


@dataclasses.dataclass(frozen=True)
class Package:
    """What belongs on a new board. The OTA data is not in it: it is blank, like the erased flash."""
    image: images.Image
    bootloader: bytes = dataclasses.field(repr=False)
    table: bytes = dataclasses.field(repr=False)
    application: bytes = dataclasses.field(repr=False)

    @property
    def profile(self):
        return self.image.profile

    @property
    def version(self):
        return self.image.version

    @property
    def parts(self):
        """((address, octets), ...)"""
        return ((self.profile.bootloader_at, self.bootloader), (PARTITION_TABLE_AT, self.table),
                (self.profile.slots[0], self.application))

    def flash(self, bootloader=True):
        """The whole flash as it should be, also without the boot loader."""
        whole = bytearray(b"\xff" * self.profile.flash_size)
        for address, data in self.parts[0 if bootloader else 1:]:
            whole[address:address + len(data)] = data
        return whole


@dataclasses.dataclass(frozen=True)
class Release:
    """A checked factory package and what another process needs to check it again."""
    package: Package
    manifest: str       # its text
    sha256: str         # of the archive
    path: pathlib.Path  # of the archive
    proof: signatures.Proof | None = None  # None: proven() has not seen it, and no process installs it


def _damaged(message):
    return images.ImageError("damaged", message)


def parse_sums(text):
    """{file name: SHA-256} of SHA256SUMS."""
    try:
        lines = bytes(text).decode("ascii").split("\n")
    except ValueError:
        raise _damaged("SHA256SUMS is not text") from None
    if len(text) > SUMS_LIMIT or lines.pop() != "" or not lines:
        raise _damaged("SHA256SUMS is incomplete")
    found = {}
    for line in lines:
        parts = _SUM.fullmatch(line)
        if not parts or parts[2] in found:
            raise _damaged("SHA256SUMS has a bad line")
        found[parts[2]] = parts[1]
    return found


def _members(data, limits):
    """{name: octets} of the archive, which must hold exactly the names in limits, none larger than its limit."""
    try:
        with zipfile.ZipFile(io.BytesIO(data)) as archive:
            entries = archive.infolist()
            if sorted(e.filename for e in entries) != sorted(limits):
                raise _damaged("the archive does not hold the files that it should")
            places = {e.header_offset for e in entries}
            if len(places) != len(entries) or max(places) >= archive.start_dir:  # zipfile may warn first
                raise _damaged("files in the archive overlap")
            found = {}
            for entry in entries:
                limit = limits[entry.filename]
                if entry.flag_bits & 1 or entry.compress_type not in (zipfile.ZIP_STORED, zipfile.ZIP_DEFLATED):
                    raise _damaged("the archive is packed in an unexpected way")
                with archive.open(entry) as file:  # not read(): the size in the entry may be a lie
                    octets = file.read(limit + 1)
                if len(octets) > limit or len(octets) != entry.file_size:
                    raise _damaged("a file in the archive has the wrong size")
                found[entry.filename] = octets
            return found
    except images.ImageError:
        raise
    except (zipfile.BadZipFile, zlib.error, struct.error, EOFError, OSError, ValueError, LookupError, RuntimeError,
            OverflowError) as e:  # NotImplementedError is a RuntimeError
        raise _damaged(f"the archive cannot be read ({type(e).__name__})") from None


def flash_arguments(profile, bootloader, application):
    """The text of flash_args that fits: the addresses of the profile, and the settings that are in the header of the
    boot loader anyway. With others esptool would change that header, and this app does not."""
    mode, size_and_frequency = bootloader[2], bootloader[3]
    try:
        settings = (f"--flash-mode {_MODES[mode]} --flash-size {_SIZES[size_and_frequency >> 4]} "
                    f"--flash-freq {_FREQUENCIES[size_and_frequency & 15]}")
    except LookupError:
        raise _damaged("the boot loader has unknown flash settings") from None
    if _SIZES[size_and_frequency >> 4] != f"{profile.flash_size >> 20}MB":
        raise images.ImageError("wrong", "the boot loader is for another flash size")
    return "\n".join([settings, f"0x{profile.bootloader_at:x} {BOOTLOADER}", f"0x{PARTITION_TABLE_AT:x} {TABLE}",
                      f"0x{profile.otadata[0]:x} {OTADATA}", f"0x{profile.slots[0]:x} {application}", ""]).encode()


def unpack(data, manifest, table_sha256=None):
    """Package from the octets of the archive that belongs to this image.Manifest, or image.ImageError. table_sha256:
    for the release check only, the partition table of a release that boards in the field cannot take over."""
    profile = manifest.profile
    if len(data) > ARCHIVE_LIMIT:
        raise _damaged("the archive is too large")
    files = _members(data, {
        README: TEXT_LIMIT, ARGUMENTS: TEXT_LIMIT, BOOTLOADER: PARTITION_TABLE_AT - profile.bootloader_at,
        TABLE: PARTITION_TABLE_SIZE, OTADATA: OTADATA_SIZE, manifest.file: manifest.size})
    image = images.check_firmware(files[manifest.file], manifest)
    if hashlib.sha256(files[TABLE]).hexdigest() != (table_sha256 or profile.partition_table_sha256):
        raise _damaged("the partition table is not that of the board")
    if files[OTADATA] != b"\xff" * OTADATA_SIZE:
        raise _damaged("the OTA data is not blank")
    images.check_bootloader(files[BOOTLOADER], profile)
    if files[ARGUMENTS] != flash_arguments(profile, files[BOOTLOADER], manifest.file):
        raise _damaged("flash_args does not fit the board")
    return Package(image, files[BOOTLOADER], files[TABLE], files[manifest.file])


def check(manifest_text, sums_text, archive, profile, tag=None, updater=__version__, path=None):
    """Release, from the three files as they were downloaded. image.ManifestError, image.ImageError."""
    try:
        text = bytes(manifest_text).decode()
    except ValueError:
        raise images.ManifestError("invalid", "not UTF-8") from None
    manifest = images.parse_manifest(manifest_text, tag, updater, profile=profile)
    check_sums(manifest_text, sums_text, archive, manifest)
    package = unpack(archive, manifest)
    return Release(package, text, hashlib.sha256(archive).hexdigest(), path)


def proven(release, proof, sums_text, archive):
    """The Release with its Proof, or image.ManifestError if that does not cover all three files."""
    profile, version = release.package.profile, release.package.version
    how = proof.check(version, {profile.manifest_file: release.manifest.encode(), SUMS: bytes(sums_text),
                                profile.factory_file.format(version): bytes(archive)})
    log.info("signature of %s: %s", version, how)
    return dataclasses.replace(release, proof=proof)


def check_sums(manifest_text, sums_text, archive, manifest):
    """image.ImageError unless SHA256SUMS names all three with their hashes."""
    sums, profile = parse_sums(sums_text), manifest.profile
    for name, found in ((profile.manifest_file, hashlib.sha256(manifest_text).hexdigest()),
                        (profile.factory_file.format(manifest.version), hashlib.sha256(archive).hexdigest()),
                        (manifest.file, manifest.sha256)):
        if sums.get(name) != found:
            raise _damaged(f"{name} does not have the SHA-256 in {SUMS}")


def read(directory, profile):
    """(text of the manifest, SHA256SUMS, archive, its path) from a folder with the files of a release. OSError, and
    image.ManifestError if the manifest does not name a version."""
    folder = pathlib.Path(directory)
    text = (folder / profile.manifest_file).read_bytes()
    path = folder / profile.factory_file.format(images.manifest_version(text))
    return text, (folder / SUMS).read_bytes(), path.read_bytes(), path.resolve()


def load(directory, profile, unsigned=False):
    """Release from such a folder, after all checks. unsigned: without that of the signature."""
    if not profiles.new_board(profile.board):
        raise images.ManifestError("no_release", "releases do not contain this board")
    text, sums, archive, path = read(directory, profile)
    release = check(text, sums, archive, profile, path=path)
    proof = signatures.UNSIGNED if unsigned else signatures.read(directory, release.package.version)
    return proven(release, proof, sums, archive)
