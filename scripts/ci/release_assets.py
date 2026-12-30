#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Turn finished builds of the product firmware into the files of a firmware release, and check them.

    scripts/ci/release_assets.py --check-version VERSION [--tag TAG]
    scripts/ci/release_assets.py --list-targets [--all-targets]
    scripts/ci/release_assets.py --version VERSION [--tag TAG | --all-targets] --app-sboms DIR --out DIR

Called by scripts/ci/release-build.sh. This file is the one place that defines what a release contains;
the Home Assistant app reads exactly this layout, so change both together.

  DIR/dist/     what gets attached to the release, nothing else:
      esphazigbeegw-manifest.json      schema 1, see manifest()
      esphazigbeegw-rcp-<v>.bin        the application image, the only file the app writes to a gateway
      esphazigbeegw-factory-<v>.zip    boot loader, partition table, OTA data, application, flash_args, README.txt.
                                       The app installs it on a new board, so its members are fixed, too
      esphazigbeegw-source-<v>.tar.gz  this repository at the commit, the radio driver at its pinned commit,
                                       the generated sdkconfig, build instructions
      esphazigbeegw-<v>.elf.gz         for decoding crashes
      esphazigbeegw-rcp-<v>.cdx.json   bill of materials of the firmware, CycloneDX (scripts/ci/sbom/sbom.py)
      esphazigbeegw-update-app-<arch>.cdx.json   the same for the update app's image, for aarch64 and amd64
      sdkconfig  LICENSE  THIRD-PARTY-NOTICES.txt  SHA256SUMS
      esphazigbeegw-release.json       the statement: version, commit and the SHA-256 of every file above, SHA256SUMS included
  The release gets one more file, which is not made here: esphazigbeegw-release.sig, the signature of the statement
  (scripts/ci/sign-release.sh). SHA256SUMS is for finding damage, and does not name these two. Whether the files are from
  this project is what the app finds out from the signature.
  DIR/report/   release-notes.md (the text of the release), summary.md (for the job summary)

Targets. One tag and one version cover every board; TARGETS lists them. The names above are those of the first
target, the Waveshare ESP32-S3-LCD-1.28: installed apps fetch esphazigbeegw-manifest.json, so they never change.
Every other target adds its own manifest, image, factory archive, ELF file, bill of materials and sdkconfig, with
the board in the name:
      esphazigbeegw-manifest-<board>.json      esphazigbeegw-rcp-<board>-<v>.bin
      esphazigbeegw-factory-<board>-<v>.zip    esphazigbeegw-<board>-<v>.elf.gz
      esphazigbeegw-rcp-<board>-<v>.cdx.json   sdkconfig-<board>
The source archive (with the sdkconfig of each target), the licence files, the lists of the update app and
SHA256SUMS, the statement and its signature are shared.

A release contains only the targets with released=True. The ESP32-DevKitC-V4 has released=False: its transmit level is
not cleared for release, and its default build transmits on no channel (CONFIG_SDR_RADIO_ESP32_TX_CHANNEL is 0), so it
could not serve a network. --all-targets, for dry runs only, builds, packages and checks it with the same rules.

Input, for each target, in DIR: the build directory, the sdkconfig and the bill of materials, under the names that
--list-targets prints as "project build-directory sdkconfig bill-of-materials", one target a line. "-" in the last
place: scripts/ci/sbom/sbom.py cannot make the list of that target yet. A dry run goes without it; a target without
one cannot be released.

Without --tag this is a dry run: the same files and checks, with a placeholder summary. With --tag the tag
must be annotated, must be fw-v<version> and must point at HEAD. Its message supplies the text:
    first line                    the manifest's summary, at most 160 characters
    the rest                      "what changed" in the release notes
    Requires-cable-flash: yes     optional trailer: this release changes the partition table
    Min-updater-version: X.Y.Z    optional trailer, default 0.1.0
Needs IDF_PATH (for the licence texts of ESP-IDF) and git. Standard library only.
"""
import argparse
import datetime
import gzip
import hashlib
import importlib.util
import io
import json
import os
import pathlib
import re
import struct
import subprocess
import sys
import tarfile
import typing
import zipfile

ROOT = pathlib.Path(__file__).resolve().parents[2]
PROJECT = "esphazigbeegw"
REPOSITORY = os.environ.get("GITHUB_REPOSITORY", "ConorShore/esphazigbeegw")
URL = f"https://github.com/{REPOSITORY}"
TAG_PREFIX = "fw-v"
# The version in the image that the pipeline builds with; check() compares it with what the firmware says of itself.
ESP_IDF = re.search(r"^FROM espressif/idf:(v[0-9.]+)@", (ROOT / "scripts/ci/images/esp-idf/Dockerfile").read_text(), re.M).group(1)
STATEMENT = f"{PROJECT}-release.json"  # and what is in it: gateway_firmware/signature.py reads it
TRUST = ROOT / "host/gateway_firmware/gateway_firmware/trust.py"
WORKFLOW = ROOT / ".github/workflows/release.yml"
APP_NAME = "rcp"                    # in the names of the files, for every target
MIN_UPDATER_VERSION = "0.1.0"
ABOVE = "0.1.0"                     # every release is above the version of a development build
APP_ARCHITECTURES = ("aarch64", "amd64")    # as in host/gateway_firmware/config.yaml
NOMODEM_URL = "https://github.com/jonathanmuller/NoModem"
NOMODEM_DIR = ROOT / "third_party/_fetched/NoModem"
# The parts of the driver's repository that the image is built from, and their licence files.
NOMODEM_PATHS = ["LICENSE", "README.md", "components/esp_sdr", "components/sdr_os", "third_party/README.md",
                 "third_party/esp-sdr"]

SEMVER = re.compile(r"(0|[1-9]\d*)\.(0|[1-9]\d*)\.(0|[1-9]\d*)"
                    r"(?:-((?:0|[1-9]\d*|\d*[A-Za-z-][0-9A-Za-z-]*)(?:\.(?:0|[1-9]\d*|\d*[A-Za-z-][0-9A-Za-z-]*))*))?")


class Target(typing.NamedTuple):
    """A board the firmware is built for."""
    released: bool                  # attached to releases; False: built and checked by dry runs with --all-targets only
    listed: bool                    # scripts/ci/sbom/sbom.py can make its bill of materials
    suffix: str                     # in the names of its files: "" for the first target, "-<board>" for the others
    project: str                    # folder of the ESP-IDF project
    project_name: str               # as the project and its image call themselves
    chip: str
    chip_id: int                    # in the image header
    board: str
    flash: str                      # as in flasher_args.json
    flash_size: int
    slot: int                       # size of ota_0 and of ota_1 in the project's partitions.csv
    # The partition table every board in the field has. An update over the serial link cannot change it, so a
    # release with another table must say Requires-cable-flash: yes.
    partition_table_sha256: str
    name: str                       # for people
    module: str                     # the chip or module on the board, for people
    baud: int                       # for flashing over the cable
    cable_note: str = ""            # in README.txt of the factory archive

    def file(self, kind, version, extension):
        """Name of a file of the release; kind: "rcp", "factory" or "" for the ELF file."""
        return f"{PROJECT}{'-' + kind if kind else ''}{self.suffix}-{version}{extension}"

    @property
    def manifest(self):
        return f"{PROJECT}-manifest{self.suffix}.json"

    @property
    def sdkconfig(self):
        return f"sdkconfig{self.suffix}"

    @property
    def build(self):
        return f"build{self.suffix}"

    @property
    def sbom(self):
        return f"firmware{self.suffix}.cdx.json"


TARGETS = (
    Target(
        released=True,
        listed=True,
        suffix="",
        project="firmware/rcp",
        project_name="rcp",
        chip="esp32s3",
        chip_id=9,
        board="waveshare-esp32-s3-lcd-1.28",
        flash="16MB",
        flash_size=16 * 1024 * 1024,
        slot=3 * 1024 * 1024,
        partition_table_sha256="76765979e8593645be428978883e4eca2c09b98043abd86f0c7282897838cebc",
        name="Waveshare ESP32-S3-LCD-1.28",
        module="ESP32-S3R2",
        baud=921600,
        cable_note="""
On macOS stock esptool fails on this board's USB bridge with checksum errors. Use scripts/esptool_paced.py
from the source of this release with the same arguments (docs/DEVELOPMENT.md, section 5).
"""),
    Target(
        released=False,             # see "Targets" above before changing this
        listed=True,
        suffix="-esp32-devkitc-v4",
        project="firmware/rcp_esp32",
        project_name="rcp_esp32",
        chip="esp32",
        chip_id=0,
        board="esp32-devkitc-v4",
        flash="4MB",
        flash_size=4 * 1024 * 1024,
        slot=0x1F0000,
        partition_table_sha256="34e04cbdd359dc4d3cfc3b0237762da1d3a0d8cf8aa729280eecfbaae9fb9ddb",
        name="ESP32-DevKitC-V4",
        module="ESP32-WROOM-32E",
        baud=460800),
)


class Refused(Exception):
    """A rule of the release pipeline is broken."""


def need(condition, message):
    if not condition:
        raise Refused(message)


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def git(*args, cwd=ROOT):
    return subprocess.run(["git", "-C", str(cwd), *args], check=True, capture_output=True).stdout


def precedence(version):
    """Sort key of a SemVer version."""
    m = SEMVER.fullmatch(version)
    pre = [(0, int(p), "") if p.isdigit() else (1, 0, p) for p in m.group(4).split(".")] if m.group(4) else None
    return (int(m.group(1)), int(m.group(2)), int(m.group(3)), pre is None, pre or [])


def release_keys():
    """The public keys that the update app lists: {name: key}."""
    spec = importlib.util.spec_from_file_location("trust", TRUST)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module.KEYS


def signing_names():
    """Names of the keys that the job "sign" of the workflow gives to scripts/ci/sign-release.sh."""
    lines = [line for line in WORKFLOW.read_text(encoding="utf-8").splitlines() if "sign-release.sh release/dist " in line]
    return re.findall(r'"([^"=]*)=\$', lines[0]) if len(lines) == 1 else []


def check_version(version, tag=None):
    need(SEMVER.fullmatch(version), f"version {version!r} is not SemVer without build metadata")
    need(len(version) <= 16, f"version {version!r} is longer than the 16 characters the firmware reports")
    need(precedence(version) > precedence(ABOVE), f"version {version} is not above {ABOVE}")
    if tag is not None:
        need(tag == TAG_PREFIX + version, f"tag {tag!r} is not {TAG_PREFIX}{version}")
        keys, names = release_keys(), signing_names()
        need(keys, "the update app lists no release key, see docs/DEVELOPMENT.md")
        need(names, f"no name of a key was found where {WORKFLOW.name} calls sign-release.sh")
        for name in names:
            need(name in keys, f"{WORKFLOW.name} signs with {name}, which the update app does not list, see docs/DEVELOPMENT.md")


# ---- the image ----------------------------------------------------------------------------------------

def app_descriptor(image):
    """Fields of esp_app_desc_t, which follows the image header (24 octets) and the first segment header (8)."""
    need(len(image) > 32 + 256 and image[0] == 0xE9, "the application is not an ESP image")
    chip_id, = struct.unpack_from("<H", image, 12)
    magic, = struct.unpack_from("<I", image, 32)
    need(magic == 0xABCD5432, "the application has no app descriptor")

    def text(offset, length):
        return image[32 + offset:32 + offset + length].split(b"\0")[0].decode("ascii")
    return {"chip_id": chip_id, "version": text(16, 32), "project_name": text(48, 32), "idf_ver": text(112, 32),
            "elf_sha256": image[32 + 144:32 + 176].hex(), "hash_appended": image[23] == 1}


def check_image(target, manifest, image):
    """What the updater checks before it writes an image, from the manifest and the file alone."""
    keys = {"schema": int, "project": str, "version": str, "prerelease": bool, "released": str, "chip": str,
            "chip_id": int, "board": str, "flash_size": int, "min_updater_version": str,
            "requires_cable_flash": bool, "partition_table_sha256": str, "application": dict, "summary": str,
            "notes_url": str, "source": dict}
    for key, kind in keys.items():
        need(type(manifest.get(key)) is kind, f"manifest: {key} is missing or not {kind.__name__}")
    need(set(manifest) == set(keys), f"manifest: unexpected keys {sorted(set(manifest) - set(keys))}")
    app, source = manifest["application"], manifest["source"]
    for key in ("file", "sha256", "project_name", "elf_sha256"):
        need(isinstance(app.get(key), str), f"manifest: application.{key} is missing")
    for key in ("commit", "nomodem_commit", "esp_idf", "sdkconfig_sha256"):
        need(isinstance(source.get(key), str), f"manifest: source.{key} is missing")
    need(manifest["schema"] == 1 and manifest["project"] == PROJECT, "manifest: wrong schema or project")
    check_version(manifest["version"])
    need(manifest["prerelease"] == ("-" in manifest["version"]), "manifest: prerelease does not fit the version")
    need(SEMVER.fullmatch(manifest["min_updater_version"]), "manifest: min_updater_version is not SemVer")
    need(0 < len(manifest["summary"]) <= 160 and manifest["summary"].isprintable(),
         "manifest: the summary must be 1 to 160 printable characters on one line")
    need(manifest["chip"] == target.chip and manifest["chip_id"] == target.chip_id and
         manifest["board"] == target.board and manifest["flash_size"] == target.flash_size,
         "manifest: wrong chip, board or flash size")
    for value in (manifest["partition_table_sha256"], app["sha256"], app["elf_sha256"], source["sdkconfig_sha256"]):
        need(re.fullmatch(r"[0-9a-f]{64}", value), "manifest: a SHA-256 is not 64 hexadecimal digits")
    need(re.fullmatch(r"[0-9a-f]{40}", source["commit"]) and re.fullmatch(r"[0-9a-f]{40}", source["nomodem_commit"]),
         "manifest: a commit is not 40 hexadecimal digits")
    need(manifest["requires_cable_flash"] or manifest["partition_table_sha256"] == target.partition_table_sha256,
         "the partition table differs from the one in the field, and the release does not say Requires-cable-flash: yes")
    need(app["file"] == target.file(APP_NAME, manifest["version"], ".bin"), "manifest: wrong application file name")
    need(app.get("size") == len(image) and len(image) <= target.slot, "the application size is wrong or exceeds the slot")
    need(app["sha256"] == sha256(image), "the application does not have the SHA-256 in the manifest")
    desc = app_descriptor(image)
    need(desc["chip_id"] == manifest["chip_id"], f"the image is for chip id {desc['chip_id']}")
    need(desc["version"] == manifest["version"],
         f"the image says version {desc['version']!r}, the manifest {manifest['version']!r}")
    need(desc["project_name"] == app["project_name"] == target.project_name, f"the image is project {desc['project_name']!r}")
    need(desc["elf_sha256"] == app["elf_sha256"], "the ELF hash inside the image is not the one in the manifest")
    need(desc["idf_ver"] == source["esp_idf"] == ESP_IDF, f"the image was built with ESP-IDF {desc['idf_ver']!r}")
    need(desc["hash_appended"] and image[-32:] == hashlib.sha256(image[:-32]).digest(),
         "the hash at the end of the image is missing or wrong")


# ---- inputs -------------------------------------------------------------------------------------------

def tag_text(tag, version):
    """(summary, what changed, requires_cable_flash, min_updater_version) from an annotated tag at HEAD."""
    ref = f"refs/tags/{tag}"
    kind = git("for-each-ref", "--format=%(objecttype)", ref).decode().strip()
    need(kind == "tag", f"{tag} must be an annotated tag (git tag -a): its message is the text of the release")
    need(git("rev-parse", f"{ref}^{{commit}}") == git("rev-parse", "HEAD"), f"{tag} does not point at the commit built")
    summary = git("for-each-ref", "--format=%(contents:subject)", ref).decode().strip()
    body, cable, updater = [], False, MIN_UPDATER_VERSION
    for line in git("for-each-ref", "--format=%(contents:body)", ref).decode().splitlines():
        m = re.fullmatch(r"(Requires-cable-flash|Min-updater-version):\s*(\S+)\s*", line, re.I)
        if not m:
            body.append(line)
        elif m.group(1).lower() == "requires-cable-flash":
            need(m.group(2).lower() in ("yes", "no", "true", "false"), "Requires-cable-flash: yes or no")
            cable = m.group(2).lower() in ("yes", "true")
        else:
            need(SEMVER.fullmatch(m.group(2)), "Min-updater-version is not SemVer")
            updater = m.group(2)
    need(0 < len(summary) <= 160, f"the first line of the tag message is the summary: 1 to 160 characters, not {len(summary)}")
    return summary, "\n".join(body).strip(), cable, updater


def check_sdkconfig(text):
    on = set(re.findall(r"^(CONFIG_\w+)=y$", text, re.M))
    need("CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE" not in on,
         "CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE is set: releases are built without boot-loader rollback")
    skip = sorted(o for o in on if o.startswith("CONFIG_BOOTLOADER_SKIP_VALIDATE"))
    need(not skip, f"{', '.join(skip)} set: the boot loader must validate the image at every start")
    fault = sorted(o for o in on if o.startswith("CONFIG_RCP_TEST_FAULT_") and o != "CONFIG_RCP_TEST_FAULT_NONE")
    need(not fault, f"{', '.join(fault)} set: a build with a deliberate test fault is never released")
    need("CONFIG_RCP_TEST_FAULT_NONE" in on, "CONFIG_RCP_TEST_FAULT_NONE is not set: a release has no test fault")


def pinned_driver():
    rev = re.search(r"^REV=([0-9a-f]{40})$", (ROOT / "scripts/fetch-deps.sh").read_text(), re.M).group(1)
    need(git("rev-parse", "HEAD", cwd=NOMODEM_DIR).decode().strip() == rev and
         not git("status", "--porcelain", cwd=NOMODEM_DIR), "the radio driver is not the unmodified pinned commit")
    return rev


# ---- outputs ------------------------------------------------------------------------------------------

def notices(driver, targets):
    idf = pathlib.Path(os.environ["IDF_PATH"])
    parts = [f"""Third-party notices for the {PROJECT} firmware image

Assembled by scripts/ci/release_assets.py from the licence files of the sources the image is built from.
The image as a whole is distributed under the GNU Affero General Public License, version 3 or later: see
the file LICENSE next to this one. The complete corresponding source is in {PROJECT}-source-<version>.tar.gz
and, for ESP-IDF, at https://github.com/espressif/esp-idf/tree/{ESP_IDF}.
"""]

    others = [t.name for t in targets if t is not TARGETS[0]]
    if others:
        parts.append(f"""This file covers the images for all boards of the release. The section on NoModem does not apply to
the image for the {', '.join(others)}, which links neither esp_sdr nor sdr_os. That image does use a
linker script from https://github.com/ESPARGOS/esp-sdr, under the licence in that section.
""")

    def section(title, about, *files):
        text = "\n\n".join(f"--- {name} ---\n\n{path.read_text(errors='replace').strip()}" for name, path in files)
        parts.append(f"{'=' * 100}\n{title}\n{'=' * 100}\n\n{about.strip()}\n\n{text}\n")

    section("esp32s3-zigbee-sdr", """
The PHY, the radio loop and the bring-up firmware include code adapted from
https://github.com/daniloc/esp32s3-zigbee-sdr (MIT).""",
            ("third_party/esp32s3-zigbee-sdr/LICENSE", ROOT / "third_party/esp32s3-zigbee-sdr/LICENSE"))
    section("NoModem: esp_sdr and sdr_os", f"""
The radio driver esp_sdr (GPL-3.0-or-later) and the operating system layer sdr_os (AGPL-3.0-or-later) are
linked unchanged from {NOMODEM_URL} at commit
{driver}. Its LICENSE file is the GNU Affero General Public License,
version 3, the same text as the file LICENSE next to this one. esp_sdr contains tables from
https://github.com/ESPARGOS/esp-sdr under the GNU General Public License, version 3:""",
            ("third_party/esp-sdr/UPSTREAM.txt", NOMODEM_DIR / "third_party/esp-sdr/UPSTREAM.txt"),
            ("third_party/esp-sdr/LICENSE", NOMODEM_DIR / "third_party/esp-sdr/LICENSE"))
    phy = idf / "components/esp_phy/lib/LICENSE"
    for wanted in (idf / "LICENSE", phy, idf / "docs/en/COPYRIGHT.rst"):
        need(wanted.is_file(), f"{wanted} is missing: the notices cannot be assembled")
    same = phy.read_bytes() == (idf / "LICENSE").read_bytes()
    section(f"ESP-IDF {ESP_IDF}", f"""
The image is built with and links ESP-IDF {ESP_IDF}, https://github.com/espressif/esp-idf. It also links
Espressif's PHY libraries, which ESP-IDF carries as binaries in components/esp_phy/lib; the LICENSE file in
that folder is {'the same text as the LICENSE of ESP-IDF below' if same else 'reproduced below'}.
ESP-IDF's own list of the third-party code it contains follows its licence.""",
            ("LICENSE", idf / "LICENSE"),
            *(() if same else (("components/esp_phy/lib/LICENSE", phy),)),
            ("docs/en/COPYRIGHT.rst", idf / "docs/en/COPYRIGHT.rst"))
    return "\n".join(parts).encode()


def factory_zip(target, version, commit, files, flasher, when):
    """Flat archive for esptool; names and offsets as flasher_args.json gives them."""
    names = {"bootloader": "bootloader.bin", "partition-table": "partition-table.bin",
             "otadata": "ota_data_initial.bin", "app": target.file(APP_NAME, version, ".bin")}
    lines = [" ".join(flasher["write_flash_args"])] + [f"{flasher[role]['offset']} {names[role]}" for role in names]
    readme = f"""{PROJECT} {version}: factory files for the {target.name} ({target.module}, {target.flash_size >> 20} MB flash)

Only for flashing a board for the first time over its USB cable, or for repairing one. Updates of a
working gateway do not use this archive. It replaces the boot loader, the partition table, the OTA data
and the application, and so also whatever firmware the board came with.

Check the archive against SHA256SUMS of the release, unpack it, and in the unpacked folder run

    esptool --chip {target.chip} -p PORT -b {target.baud} write-flash @flash_args
{target.cable_note}
This firmware is an experimental transmitter. Its power, spectrum and spurious emissions have not been
measured and it has had no RF compliance testing. Read "Safety and legal" in README.md of the source first:
{URL}/blob/{commit}/README.md#safety-and-legal
"""
    members = {"flash_args": ("\n".join(lines) + "\n").encode(), "README.txt": readme.encode(),
               **{names[role]: files[role] for role in names}}
    out = io.BytesIO()
    with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED) as z:
        for name in sorted(members):
            info = zipfile.ZipInfo(name, date_time=when.timetuple()[:6])
            info.compress_type, info.external_attr = zipfile.ZIP_DEFLATED, 0o644 << 16
            z.writestr(info, members[name])
    return out.getvalue()


def source_tarball(version, commit, driver, sdkconfigs, when):
    """One tree that builds without the network: the repository, the driver where the build expects it, the
    sdkconfig of each target's build and how to repeat it. sdkconfigs: {target: octets}, the first target first."""
    top = f"{PROJECT}-{version}"
    others = "".join(f"""
## {target.name}

This is also the complete source of `{target.file(APP_NAME, version, ".bin")}`, for the {target.name}. That
image is built from `{target.project}` and does not use NoModem. Its configuration is `release/{target.sdkconfig}`:

    . $IDF_PATH/export.sh
    cp release/{target.sdkconfig} {target.project}/sdkconfig
    idf.py -C {target.project} -DPROJECT_VER={version} build

The result is `{target.project}/build/{target.project_name}.bin`.
""" for target in sdkconfigs if target is not TARGETS[0])
    building = f"""# Building {PROJECT} {version} from this archive

This is the complete source of the firmware image `{PROJECT}-{APP_NAME}-{version}.bin`:

- this repository, {URL}, at commit `{commit}`;
- in `third_party/_fetched/NoModem`, the parts of {NOMODEM_URL} at commit
  `{driver}` that the image is built from (`esp_sdr`, `sdr_os`, the tables they include, and
  the licence files). `scripts/fetch-deps.sh` is not needed and, without git metadata, refuses to run here;
- `release/sdkconfig`, the configuration the image was built with. ESP-IDF generates the same one from
  `firmware/rcp/sdkconfig.defaults`.

ESP-IDF is not included. Use the tag `{ESP_IDF}` of https://github.com/espressif/esp-idf, or the
container image `espressif/idf:{ESP_IDF}`, then:

    . $IDF_PATH/export.sh
    cp release/sdkconfig firmware/rcp/sdkconfig
    idf.py -C firmware/rcp -DPROJECT_VER={version} build

The result is `firmware/rcp/build/rcp.bin`. It is not identical to the released file octet for octet: a
build records its time and some of its paths. Setup and flashing: `docs/DEVELOPMENT.md`. Licences: `LICENSE`, and `THIRD-PARTY-NOTICES.txt` of the release.
{others}"""
    out = io.BytesIO()
    with gzip.GzipFile(fileobj=out, mode="wb", mtime=0) as zipped, tarfile.open(fileobj=zipped, mode="w") as tar:
        for cwd, prefix, paths in ((ROOT, top, []), (NOMODEM_DIR, f"{top}/third_party/_fetched/NoModem", NOMODEM_PATHS)):
            archive = git("archive", "--format=tar", f"--prefix={prefix}/", "HEAD", "--", *paths, cwd=cwd)
            with tarfile.open(fileobj=io.BytesIO(archive)) as part:
                for member in part:
                    tar.addfile(member, part.extractfile(member) if member.isfile() else None)
        for name, data in ((f"{top}/release/BUILDING.md", building.encode()),
                           *((f"{top}/release/{target.sdkconfig}", data) for target, data in sdkconfigs.items())):
            info = tarfile.TarInfo(name)
            info.size, info.mtime, info.mode = len(data), int(when.timestamp()), 0o644
            tar.addfile(info, io.BytesIO(data))
    return out.getvalue()


def bills_of_materials(args, manifests):
    """The CycloneDX lists by file name. They were compared with the builds and with the schema when they were made."""
    lists = {}
    for target, manifest in manifests.items():
        name = target.file(APP_NAME, args.version, ".cdx.json")
        if not target.listed:
            need(args.tag is None, f"{name} is missing: a release has a bill of materials for every firmware image")
            print(f"dry run without {name}: scripts/ci/sbom/sbom.py does not read builds of {target.project} yet")
            continue
        data = (pathlib.Path(args.out) / target.sbom).read_bytes()
        about = json.loads(data)["metadata"]["component"]
        need(about["version"] == manifest["version"] and
             about["hashes"] == [{"alg": "SHA-256", "content": manifest["application"]["sha256"]}],
             f"{target.sbom} is not the bill of materials of this firmware image")
        lists[name] = data
    commit = next(iter(manifests.values()))["source"]["commit"]
    for arch in APP_ARCHITECTURES:
        path = pathlib.Path(args.app_sboms) / f"{PROJECT}-update-app-{arch}.cdx.json"
        if path.is_file():
            data = path.read_bytes()
            need(commit in json.loads(data)["metadata"]["component"]["purl"], f"{path.name} was made from another commit")
            lists[path.name] = data
        else:
            need(args.tag is None, f"{path} is missing: a release has a bill of materials for every architecture of the app")
            print(f"dry run without {path.name}: scripts/ci/app-image.sh makes it on a machine of that architecture")
    return lists


def statement(version, commit, assets):
    """What gets signed: the octets of the statement for these files, {name: octets}, which are all others of the release."""
    return (json.dumps({"type": f"{PROJECT}-release", "schema": 1, "version": version, "commit": commit,
                        "files": {name: sha256(data) for name, data in sorted(assets.items())}}, indent=2) + "\n").encode("ascii")


CHECKING = f"""Check downloads with `sha256sum -c SHA256SUMS`. That finds damage. Who made the files is what the update app finds
  out from the signature, `{PROJECT}-release.sig`, over `{STATEMENT}`."""


def installing(manifests):
    version = next(iter(manifests.values()))["version"]
    if len(manifests) == 1:
        (target, manifest), = manifests.items()
        return f"""- A gateway that already runs this firmware is updated with `{manifest['application']['file']}`.
- A new board is flashed over its cable with `{target.file('factory', version, '.zip')}`; instructions are inside.
- For the {target.name} only.
- {CHECKING}"""
    rows = "\n".join(f"| {target.name} | `{manifest['application']['file']}` | `{target.file('factory', version, '.zip')}` |"
                     for target, manifest in manifests.items())
    return f"""Each board has files of its own. The files for one board do not work on another.

| Board | Update of a gateway that already runs this firmware | New board, over its cable; instructions are inside |
|---|---|---|
{rows}

{CHECKING}"""


def release_notes(manifests, changed, dry_run):
    manifest = next(iter(manifests.values()))
    sdkconfigs = " and ".join(f"`{target.sdkconfig}`" for target in manifests)
    readme = (ROOT / "README.md").read_text()
    found = re.search(r"^## Safety and legal\n(.*?)(?=^## )", readme, re.M | re.S)
    need(found, 'README.md has no "Safety and legal" section to quote in the release notes')
    commit, version = manifest["source"]["commit"], manifest["version"]
    warning = re.sub(r"\]\((?!https?:|#)([^)]+)\)", rf"]({URL}/blob/{commit}/\1)", found.group(1).strip())
    warning = re.sub(r"\]\((#[^)]+)\)", rf"]({URL}/blob/{commit}/README.md\1)", warning)
    return f"""{'> **Dry run.** Nothing was published.' + chr(10) + chr(10) if dry_run else ''}{manifest['summary']}

{changed or 'No further notes.'}

## Radio and compliance warning

{warning}

## Installing

{installing(manifests)}

## Source

- This repository at commit [`{commit}`]({URL}/tree/{commit}).
- The radio driver [NoModem]({NOMODEM_URL}) at commit [`{manifest['source']['nomodem_commit']}`]({NOMODEM_URL}/tree/{manifest['source']['nomodem_commit']}), the one `scripts/fetch-deps.sh` pins.
- ESP-IDF `{manifest['source']['esp_idf']}`, with the attached {sdkconfigs}.
- `{PROJECT}-source-{version}.tar.gz` holds this repository, the parts of the driver that the image is built from and
  the {'`sdkconfig`' if len(manifests) == 1 else '`sdkconfig` files'}, with build instructions. The image
  contains GPL-3.0-or-later and AGPL-3.0-or-later code; notices are in `LICENSE` and `THIRD-PARTY-NOTICES.txt`.
- The `.cdx.json` files list the parts of the firmware and of the update app for programs that check for known
  vulnerabilities (CycloneDX). What they cannot know is in `docs/LICENSING.md`.
"""


class Built(typing.NamedTuple):
    """What a finished build of a target supplies."""
    files: dict                     # octets by role: bootloader, partition-table, otadata, app
    elf: bytes
    sdkconfig: bytes
    flasher: dict                   # flasher_args.json


def read_build(target, folder, version):
    build = folder / target.build
    flasher = json.loads((build / "flasher_args.json").read_text())
    described = json.loads((build / "project_description.json").read_text())
    need(described["project_name"] == target.project_name and described["project_version"] == version and
         described["target"] == target.chip and described["git_revision"] == ESP_IDF,
         f"the build is {described['project_name']} {described['project_version']} for {described['target']} with "
         f"ESP-IDF {described['git_revision']}, not {target.project_name} {version} for {target.chip} with {ESP_IDF}")
    need(flasher["extra_esptool_args"]["chip"] == target.chip and flasher["flash_settings"]["flash_size"] == target.flash,
         "unexpected chip or flash size in flasher_args.json")
    sdkconfig = (folder / target.sdkconfig).read_bytes()
    check_sdkconfig(sdkconfig.decode())
    files = {role: (build / flasher[role]["file"]).read_bytes() for role in ("bootloader", "partition-table", "otadata", "app")}
    return Built(files, (build / f"{target.project_name}.elf").read_bytes(), sdkconfig, flasher)


def app_check(target, dist, image_file):
    """The same checks the Home Assistant app makes, of the image for an update and of the factory package for a new
    board, by its own code once that is in the tree. What was used."""
    package = ROOT / "host/gateway_firmware"
    if not (package / "gateway_firmware").is_dir():
        return "the checks of scripts/ci/release_assets.py (host/gateway_firmware is not in this tree)"
    for command, *arguments in (
            ("check", "--manifest", str(dist / target.manifest), "--file", str(dist / image_file)),
            ("check-factory", "--release-dir", str(dist), "--board", target.board)):
        done = subprocess.run([sys.executable, "-m", "gateway_firmware", command, *arguments], check=False,
                              env={**os.environ, "PYTHONPATH": str(package)})
        need(done.returncode == 0, f"python -m gateway_firmware {command} refuses {target.manifest}, see above")
    return "python -m gateway_firmware check and check-factory"


def assemble(args):
    out = pathlib.Path(args.out)
    dry_run = args.tag is None
    check_version(args.version, args.tag)
    if dry_run:
        summary, changed, cable, updater = "Dry run of the release pipeline, not a release.", "", False, MIN_UPDATER_VERSION
    else:
        need(not git("status", "--porcelain", "--untracked-files=no"), "a release is built from a clean checkout")
        summary, changed, cable, updater = tag_text(args.tag, args.version)

    builds = {target: read_build(target, out, args.version) for target in chosen(args)}
    commit = git("rev-parse", "HEAD").decode().strip()
    when = datetime.datetime.fromtimestamp(int(git("log", "-1", "--format=%ct")), datetime.timezone.utc)
    driver = pinned_driver()
    released = datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")

    manifests, assets = {}, {}
    for target, built in builds.items():
        image, image_file = built.files["app"], target.file(APP_NAME, args.version, ".bin")
        manifests[target] = manifest = {
            "schema": 1,
            "project": PROJECT,
            "version": args.version,
            "prerelease": "-" in args.version,
            "released": released,
            "chip": target.chip,
            "chip_id": target.chip_id,
            "board": target.board,
            "flash_size": target.flash_size,
            "min_updater_version": updater,
            "requires_cable_flash": cable,
            "partition_table_sha256": sha256(built.files["partition-table"]),
            "application": {"file": image_file, "size": len(image), "sha256": sha256(image),
                            "project_name": target.project_name, "elf_sha256": sha256(built.elf)},
            "summary": summary,
            "notes_url": f"{URL}/releases/tag/{TAG_PREFIX}{args.version}",
            "source": {"commit": commit, "nomodem_commit": driver, "esp_idf": ESP_IDF,
                       "sdkconfig_sha256": sha256(built.sdkconfig)},
        }
        check_image(target, manifest, image)
        assets.update({
            target.manifest: (json.dumps(manifest, indent=2) + "\n").encode(),
            image_file: image,
            target.file("factory", args.version, ".zip"):
                factory_zip(target, args.version, commit, built.files, built.flasher, when),
            target.file("", args.version, ".elf.gz"): gzip.compress(built.elf, mtime=0),
            target.sdkconfig: built.sdkconfig,
        })
    sdkconfigs = {target: built.sdkconfig for target, built in builds.items()}
    assets.update({
        f"{PROJECT}-source-{args.version}.tar.gz": source_tarball(args.version, commit, driver, sdkconfigs, when),
        "LICENSE": (ROOT / "LICENSE").read_bytes(),
        "THIRD-PARTY-NOTICES.txt": notices(driver, builds),
        **bills_of_materials(args, manifests),
    })
    assets["SHA256SUMS"] = "".join(f"{sha256(data)}  {name}\n" for name, data in sorted(assets.items())).encode()
    assets[STATEMENT] = statement(args.version, commit, assets)
    dist, report = out / "dist", out / "report"
    for folder in (dist, report):
        folder.mkdir(parents=True, exist_ok=True)
        need(not any(folder.iterdir()), f"{folder} is not empty")
    for name, data in assets.items():
        (dist / name).write_bytes(data)

    for target, manifest in manifests.items():
        image_file = manifest["application"]["file"]
        checked = app_check(target, dist, image_file)
        check_image(target, json.loads((dist / target.manifest).read_text()), (dist / image_file).read_bytes())

    (report / "release-notes.md").write_text(release_notes(manifests, changed, dry_run))
    rows = "\n".join(f"| `{name}` | {len(data):,} | `{sha256(data)}` |" for name, data in sorted(assets.items()))
    shown = "\n".join(f"""<details><summary>{target.manifest}</summary>

```json
{json.dumps(manifest, indent=2)}
```

</details>
""" for target, manifest in manifests.items())
    unreleased = "".join(f"\nThe files for the {target.name} are only built and checked: releases do not contain them.\n"
                         for target in manifests if not target.released)
    (report / "summary.md").write_text(f"""### Firmware release {args.version}: {'DRY RUN, nothing is published' if dry_run else 'tag ' + args.tag}

{'Would be attached' if dry_run else 'Attached'} to the release `{TAG_PREFIX}{args.version}`{' (pre-release)' if '-' in args.version else ''}:

| File | Octets | SHA-256 |
|---|---:|---|
{rows}
{unreleased}
Manifest and image checked with {checked}.

{shown}
<details><summary>Release notes</summary>

{(report / 'release-notes.md').read_text()}
</details>
""")
    print(f"{len(assets)} files in {dist}; manifest and image checked with {checked}")


def chosen(args):
    """The targets of this run."""
    need(not (args.tag and args.all_targets), "--all-targets is for dry runs: a release contains the released targets only")
    return [target for target in TARGETS if target.released or args.all_targets]


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("--check-version", metavar="VERSION")
    parser.add_argument("--list-targets", action="store_true")
    parser.add_argument("--all-targets", action="store_true", help="dry run only: also the targets that are not released")
    parser.add_argument("--version")
    parser.add_argument("--tag")
    parser.add_argument("--app-sboms")
    parser.add_argument("--out")
    args = parser.parse_args()
    try:
        if args.check_version:
            chosen(args)
            check_version(args.check_version, args.tag)
        elif args.list_targets:
            for target in chosen(args):
                print(target.project, target.build, target.sdkconfig, target.sbom if target.listed else "-")
        elif args.version and args.app_sboms and args.out:
            assemble(args)
        else:
            parser.error("give --check-version, --list-targets, or --version with --app-sboms and --out")
    except Refused as refused:
        sys.exit(f"release refused: {refused}")


if __name__ == "__main__":
    main()
