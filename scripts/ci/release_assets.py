#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Turn a finished build of firmware/rcp into the files of a firmware release, and check them.

    scripts/ci/release_assets.py --check-version VERSION [--tag TAG]
    scripts/ci/release_assets.py --version VERSION [--tag TAG] --build-dir DIR --sdkconfig FILE
                                 --sbom FILE --app-sboms DIR --out DIR

Called by scripts/ci/release-build.sh. This file is the one place that defines what a release contains;
the Home Assistant app reads exactly this layout, so change both together.

  DIR/dist/     what gets attached to the release, nothing else:
      esphazigbeegw-manifest.json      schema 1, see manifest()
      esphazigbeegw-rcp-<v>.bin        the application image, the only file the app writes to a board
      esphazigbeegw-factory-<v>.zip    boot loader, partition table, OTA data, application, flash_args, README.txt
      esphazigbeegw-source-<v>.tar.gz  this repository at the commit, the radio driver at its pinned commit,
                                       the generated sdkconfig, build instructions
      esphazigbeegw-<v>.elf.gz         for decoding crashes
      esphazigbeegw-rcp-<v>.cdx.json   bill of materials of the firmware, CycloneDX (scripts/ci/sbom/sbom.py)
      esphazigbeegw-update-app-<arch>.cdx.json   the same for the update app's image, for aarch64 and amd64
      sdkconfig  LICENSE  THIRD-PARTY-NOTICES.txt  SHA256SUMS
  DIR/report/   release-notes.md (the text of the release), summary.md (for the job summary)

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
import io
import json
import os
import pathlib
import re
import struct
import subprocess
import sys
import tarfile
import zipfile

ROOT = pathlib.Path(__file__).resolve().parents[2]
PROJECT = "esphazigbeegw"
REPOSITORY = os.environ.get("GITHUB_REPOSITORY", "ConorShore/esphazigbeegw")
URL = f"https://github.com/{REPOSITORY}"
TAG_PREFIX = "fw-v"
# The version in the image that the pipeline builds with; check() compares it with what the firmware says of itself.
ESP_IDF = re.search(r"^FROM espressif/idf:(v[0-9.]+)@", (ROOT / "scripts/ci/images/esp-idf/Dockerfile").read_text(), re.M).group(1)
CHIP, CHIP_ID = "esp32s3", 9
BOARD = "waveshare-esp32-s3-lcd-1.28"
FLASH_SIZES = {"16MB": 16 * 1024 * 1024}
APP_NAME = "rcp"
APP_SLOT = 3 * 1024 * 1024          # ota_0 and ota_1 in firmware/rcp/partitions.csv
MIN_UPDATER_VERSION = "0.1.0"
ABOVE = "0.1.0"                     # every release is above the version of a development build
# The partition table every board in the field has. An update over the serial link cannot change it, so a
# release with another table must say Requires-cable-flash: yes.
PARTITION_TABLE_SHA256 = "76765979e8593645be428978883e4eca2c09b98043abd86f0c7282897838cebc"
APP_ARCHITECTURES = ("aarch64", "amd64")    # as in host/gateway_firmware/config.yaml
NOMODEM_URL = "https://github.com/jonathanmuller/NoModem"
NOMODEM_DIR = ROOT / "third_party/_fetched/NoModem"
# The parts of the driver's repository that the image is built from, and their licence files.
NOMODEM_PATHS = ["LICENSE", "README.md", "components/esp_sdr", "components/sdr_os", "third_party/README.md",
                 "third_party/esp-sdr"]

SEMVER = re.compile(r"(0|[1-9]\d*)\.(0|[1-9]\d*)\.(0|[1-9]\d*)"
                    r"(?:-((?:0|[1-9]\d*|\d*[A-Za-z-][0-9A-Za-z-]*)(?:\.(?:0|[1-9]\d*|\d*[A-Za-z-][0-9A-Za-z-]*))*))?")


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


def check_version(version, tag=None):
    need(SEMVER.fullmatch(version), f"version {version!r} is not SemVer without build metadata")
    need(len(version) <= 16, f"version {version!r} is longer than the 16 characters the firmware reports")
    need(precedence(version) > precedence(ABOVE), f"version {version} is not above {ABOVE}")
    if tag is not None:
        need(tag == TAG_PREFIX + version, f"tag {tag!r} is not {TAG_PREFIX}{version}")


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


def check_image(manifest, image):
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
    need(manifest["chip"] == CHIP and manifest["chip_id"] == CHIP_ID and manifest["board"] == BOARD,
         "manifest: wrong chip or board")
    for value in (manifest["partition_table_sha256"], app["sha256"], app["elf_sha256"], source["sdkconfig_sha256"]):
        need(re.fullmatch(r"[0-9a-f]{64}", value), "manifest: a SHA-256 is not 64 hexadecimal digits")
    need(re.fullmatch(r"[0-9a-f]{40}", source["commit"]) and re.fullmatch(r"[0-9a-f]{40}", source["nomodem_commit"]),
         "manifest: a commit is not 40 hexadecimal digits")
    need(manifest["requires_cable_flash"] or manifest["partition_table_sha256"] == PARTITION_TABLE_SHA256,
         "the partition table differs from the one in the field, and the release does not say Requires-cable-flash: yes")
    need(app["file"] == f"{PROJECT}-{APP_NAME}-{manifest['version']}.bin", "manifest: wrong application file name")
    need(app.get("size") == len(image) and len(image) <= APP_SLOT, "the application size is wrong or exceeds the slot")
    need(app["sha256"] == sha256(image), "the application does not have the SHA-256 in the manifest")
    desc = app_descriptor(image)
    need(desc["chip_id"] == manifest["chip_id"], f"the image is for chip id {desc['chip_id']}")
    need(desc["version"] == manifest["version"],
         f"the image says version {desc['version']!r}, the manifest {manifest['version']!r}")
    need(desc["project_name"] == app["project_name"] == APP_NAME, f"the image is project {desc['project_name']!r}")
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

def notices(driver):
    idf = pathlib.Path(os.environ["IDF_PATH"])
    parts = [f"""Third-party notices for the {PROJECT} firmware image

Assembled by scripts/ci/release_assets.py from the licence files of the sources the image is built from.
The image as a whole is distributed under the GNU Affero General Public License, version 3 or later: see
the file LICENSE next to this one. The complete corresponding source is in {PROJECT}-source-<version>.tar.gz
and, for ESP-IDF, at https://github.com/espressif/esp-idf/tree/{ESP_IDF}.
"""]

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


def factory_zip(version, commit, files, flasher, when):
    """Flat archive for esptool; names and offsets as flasher_args.json gives them."""
    names = {"bootloader": "bootloader.bin", "partition-table": "partition-table.bin",
             "otadata": "ota_data_initial.bin", "app": f"{PROJECT}-{APP_NAME}-{version}.bin"}
    lines = [" ".join(flasher["write_flash_args"])] + [f"{flasher[role]['offset']} {names[role]}" for role in names]
    readme = f"""{PROJECT} {version}: factory files for the Waveshare ESP32-S3-LCD-1.28 (ESP32-S3R2, 16 MB flash)

Only for flashing a board for the first time over its USB cable, or for repairing one. Updates of a
working gateway do not use this archive. It replaces the boot loader, the partition table, the OTA data
and the application, and so also whatever firmware the board came with.

Check the archive against SHA256SUMS of the release, unpack it, and in the unpacked folder run

    esptool --chip {CHIP} -p PORT -b 921600 write-flash @flash_args

On macOS stock esptool fails on this board's USB bridge with checksum errors. Use scripts/esptool_paced.py
from the source of this release with the same arguments (docs/DEVELOPMENT.md, section 5).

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


def source_tarball(version, commit, driver, sdkconfig, when):
    """One tree that builds without the network: the repository, the driver where the build expects it, the
    sdkconfig of this build and how to repeat it."""
    top = f"{PROJECT}-{version}"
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
"""
    out = io.BytesIO()
    with gzip.GzipFile(fileobj=out, mode="wb", mtime=0) as zipped, tarfile.open(fileobj=zipped, mode="w") as tar:
        for cwd, prefix, paths in ((ROOT, top, []), (NOMODEM_DIR, f"{top}/third_party/_fetched/NoModem", NOMODEM_PATHS)):
            archive = git("archive", "--format=tar", f"--prefix={prefix}/", "HEAD", "--", *paths, cwd=cwd)
            with tarfile.open(fileobj=io.BytesIO(archive)) as part:
                for member in part:
                    tar.addfile(member, part.extractfile(member) if member.isfile() else None)
        for name, data in ((f"{top}/release/BUILDING.md", building.encode()), (f"{top}/release/sdkconfig", sdkconfig)):
            info = tarfile.TarInfo(name)
            info.size, info.mtime, info.mode = len(data), int(when.timestamp()), 0o644
            tar.addfile(info, io.BytesIO(data))
    return out.getvalue()


def bills_of_materials(args, manifest):
    """The CycloneDX lists by file name. They were compared with the builds and with the schema when they were made."""
    data = pathlib.Path(args.sbom).read_bytes()
    about = json.loads(data)["metadata"]["component"]
    need(about["version"] == manifest["version"] and
         about["hashes"] == [{"alg": "SHA-256", "content": manifest["application"]["sha256"]}],
         "the bill of materials is not that of this firmware image")
    lists = {f"{PROJECT}-{APP_NAME}-{manifest['version']}.cdx.json": data}
    for arch in APP_ARCHITECTURES:
        path = pathlib.Path(args.app_sboms) / f"{PROJECT}-update-app-{arch}.cdx.json"
        if path.is_file():
            data = path.read_bytes()
            need(manifest["source"]["commit"] in json.loads(data)["metadata"]["component"]["purl"],
                 f"{path.name} was made from another commit")
            lists[path.name] = data
        else:
            need(args.tag is None, f"{path} is missing: a release has a bill of materials for every architecture of the app")
            print(f"dry run without {path.name}: scripts/ci/app-image.sh makes it on a machine of that architecture")
    return lists


def release_notes(manifest, changed, dry_run):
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

- A gateway that already runs this firmware is updated with `{manifest['application']['file']}`.
- A new board is flashed over its cable with `{PROJECT}-factory-{version}.zip`; instructions are inside.
- For the Waveshare ESP32-S3-LCD-1.28 only. Check downloads with `sha256sum -c SHA256SUMS`.

## Source

- This repository at commit [`{commit}`]({URL}/tree/{commit}).
- The radio driver [NoModem]({NOMODEM_URL}) at commit [`{manifest['source']['nomodem_commit']}`]({NOMODEM_URL}/tree/{manifest['source']['nomodem_commit']}), the one `scripts/fetch-deps.sh` pins.
- ESP-IDF `{manifest['source']['esp_idf']}`, with the attached `sdkconfig`.
- `{PROJECT}-source-{version}.tar.gz` holds this repository, the parts of the driver that the image is built from and
  the `sdkconfig`, with build instructions. The image
  contains GPL-3.0-or-later and AGPL-3.0-or-later code; notices are in `LICENSE` and `THIRD-PARTY-NOTICES.txt`.
- The `.cdx.json` files list the parts of the firmware and of the update app for programs that check for known
  vulnerabilities (CycloneDX). What they cannot know is in `docs/LICENSING.md`.
"""


def assemble(args):
    build, out = pathlib.Path(args.build_dir), pathlib.Path(args.out)
    dry_run = args.tag is None
    check_version(args.version, args.tag)
    if dry_run:
        summary, changed, cable, updater = "Dry run of the release pipeline, not a release.", "", False, MIN_UPDATER_VERSION
    else:
        need(not git("status", "--porcelain", "--untracked-files=no"), "a release is built from a clean checkout")
        summary, changed, cable, updater = tag_text(args.tag, args.version)

    flasher = json.loads((build / "flasher_args.json").read_text())
    described = json.loads((build / "project_description.json").read_text())
    need(described["project_name"] == APP_NAME and described["project_version"] == args.version and
         described["target"] == CHIP and described["git_revision"] == ESP_IDF,
         f"the build is {described['project_name']} {described['project_version']} for {described['target']} with "
         f"ESP-IDF {described['git_revision']}, not {APP_NAME} {args.version} for {CHIP} with {ESP_IDF}")
    need(flasher["extra_esptool_args"]["chip"] == CHIP and flasher["flash_settings"]["flash_size"] in FLASH_SIZES,
         "unexpected chip or flash size in flasher_args.json")
    sdkconfig = pathlib.Path(args.sdkconfig).read_bytes()
    check_sdkconfig(sdkconfig.decode())
    commit = git("rev-parse", "HEAD").decode().strip()
    when = datetime.datetime.fromtimestamp(int(git("log", "-1", "--format=%ct")), datetime.timezone.utc)
    driver = pinned_driver()
    files = {role: (build / flasher[role]["file"]).read_bytes() for role in ("bootloader", "partition-table", "otadata", "app")}
    image, elf = files["app"], (build / f"{APP_NAME}.elf").read_bytes()

    manifest = {
        "schema": 1,
        "project": PROJECT,
        "version": args.version,
        "prerelease": "-" in args.version,
        "released": datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "chip": CHIP,
        "chip_id": CHIP_ID,
        "board": BOARD,
        "flash_size": FLASH_SIZES[flasher["flash_settings"]["flash_size"]],
        "min_updater_version": updater,
        "requires_cable_flash": cable,
        "partition_table_sha256": sha256(files["partition-table"]),
        "application": {"file": f"{PROJECT}-{APP_NAME}-{args.version}.bin", "size": len(image), "sha256": sha256(image),
                        "project_name": APP_NAME, "elf_sha256": sha256(elf)},
        "summary": summary,
        "notes_url": f"{URL}/releases/tag/{TAG_PREFIX}{args.version}",
        "source": {"commit": commit, "nomodem_commit": driver, "esp_idf": ESP_IDF, "sdkconfig_sha256": sha256(sdkconfig)},
    }
    check_image(manifest, image)

    assets = {
        f"{PROJECT}-manifest.json": (json.dumps(manifest, indent=2) + "\n").encode(),
        manifest["application"]["file"]: image,
        f"{PROJECT}-factory-{args.version}.zip": factory_zip(args.version, commit, files, flasher, when),
        f"{PROJECT}-source-{args.version}.tar.gz": source_tarball(args.version, commit, driver, sdkconfig, when),
        f"{PROJECT}-{args.version}.elf.gz": gzip.compress(elf, mtime=0),
        "sdkconfig": sdkconfig,
        "LICENSE": (ROOT / "LICENSE").read_bytes(),
        "THIRD-PARTY-NOTICES.txt": notices(driver),
        **bills_of_materials(args, manifest),
    }
    assets["SHA256SUMS"] = "".join(f"{sha256(data)}  {name}\n" for name, data in sorted(assets.items())).encode()
    dist, report = out / "dist", out / "report"
    for folder in (dist, report):
        folder.mkdir(parents=True, exist_ok=True)
        need(not any(folder.iterdir()), f"{folder} is not empty")
    for name, data in assets.items():
        (dist / name).write_bytes(data)

    # The same check the Home Assistant app makes, by its own code once that is in the tree.
    package = ROOT / "host/gateway_firmware"
    if (package / "gateway_firmware").is_dir():
        checked = "python -m gateway_firmware check"
        subprocess.run([sys.executable, "-m", "gateway_firmware", "check", "--manifest", str(dist / f"{PROJECT}-manifest.json"),
                        "--file", str(dist / manifest["application"]["file"])], check=True,
                       env={**os.environ, "PYTHONPATH": str(package)})
    else:
        checked = "the checks of scripts/ci/release_assets.py (host/gateway_firmware is not in this tree)"
    check_image(json.loads((dist / f"{PROJECT}-manifest.json").read_text()), (dist / manifest["application"]["file"]).read_bytes())

    (report / "release-notes.md").write_text(release_notes(manifest, changed, dry_run))
    rows = "\n".join(f"| `{name}` | {len(data):,} | `{sha256(data)}` |" for name, data in sorted(assets.items()))
    (report / "summary.md").write_text(f"""### Firmware release {args.version}: {'DRY RUN, nothing is published' if dry_run else 'tag ' + args.tag}

{'Would be attached' if dry_run else 'Attached'} to the release `{TAG_PREFIX}{args.version}`{' (pre-release)' if manifest['prerelease'] else ''}:

| File | Octets | SHA-256 |
|---|---:|---|
{rows}

Manifest and image checked with {checked}.

<details><summary>{PROJECT}-manifest.json</summary>

```json
{json.dumps(manifest, indent=2)}
```

</details>

<details><summary>Release notes</summary>

{(report / 'release-notes.md').read_text()}
</details>
""")
    print(f"{len(assets)} files in {dist}; manifest and image checked with {checked}")


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("--check-version", metavar="VERSION")
    parser.add_argument("--version")
    parser.add_argument("--tag")
    parser.add_argument("--build-dir")
    parser.add_argument("--sdkconfig")
    parser.add_argument("--sbom")
    parser.add_argument("--app-sboms")
    parser.add_argument("--out")
    args = parser.parse_args()
    try:
        if args.check_version:
            check_version(args.check_version, args.tag)
        elif args.version and args.build_dir and args.sdkconfig and args.sbom and args.app_sboms and args.out:
            assemble(args)
        else:
            parser.error("give --check-version, or --version with --build-dir, --sdkconfig, --sbom, --app-sboms and --out")
    except Refused as refused:
        sys.exit(f"release refused: {refused}")


if __name__ == "__main__":
    main()
