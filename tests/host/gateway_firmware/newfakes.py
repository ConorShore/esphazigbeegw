# SPDX-License-Identifier: AGPL-3.0-or-later
"""A new board for the job that writes a whole flash: factory packages made by the release pipeline's own code, a flash
chip that can fail at any step of blanking and writing, and a model of the chip's ROM."""
import datetime
import functools
import hashlib
import importlib.util
import json
import struct

import bootmodel
from fwfakes import ROOT, FakeFlash, make_flash, make_image, partition_table
from gateway_firmware import factory, flashproc, image, newboard, newproc, port
from gateway_firmware.profile import ESP32, S3
from sigfakes import signed
from svcfakes import FakeBoard, _Kill
from test_feed import manifest

BOARD = S3.board
PIECE = newboard.PIECE
# In the order in which a job passes them; "blank" (0xFF everywhere) first
CONTENTS = ("blank", "no_loader", "gateway", "other", "unknown")


def _release_assets():
    spec = importlib.util.spec_from_file_location("release_assets", ROOT / "scripts/ci/release_assets.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


release_assets = _release_assets()


def make_bootloader(profile=S3, size=9000, **options):
    """Like the real one: no application descriptor, flash settings DIO, 80 MHz (S3) and the size of the flash."""
    ram, code = (0x3FCE2820, 0x403CB700) if profile is S3 else (0x3FFF0030, 0x40078000)
    data = bytearray(make_image(chip=profile.chip_id, segments=[(ram, b"\x17\x2a" * (size // 4)),
                                                                (code, bytes(range(256)) * (size // 512))], **options))
    data[2:4] = b"\x02\x4f" if profile is S3 else b"\x02\x20"
    return bytes(data[:-32]) + hashlib.sha256(data[:-32]).digest()


def make_archive(version="0.2.0", app=None, target=0, **files):
    """The factory package as release_assets.py makes it. files: other octets for a role."""
    target = release_assets.TARGETS[target]
    profile = S3 if target.chip == "esp32s3" else ESP32
    at = {"bootloader": f"0x{profile.bootloader_at:x}", "partition-table": "0x8000", "otadata": "0xd000", "app": "0x10000"}
    flasher = {"write_flash_args": ["--flash-mode", "dio", "--flash-size", target.flash, "--flash-freq",
                                    "80m" if profile is S3 else "40m"], **{k: {"offset": v} for k, v in at.items()}}
    contents = {"bootloader": make_bootloader(profile), "partition-table": partition_table(profile),
                "otadata": b"\xff" * 8192, "app": app or make_image(version), **files}
    return release_assets.factory_zip(target, version, "0" * 40, contents, flasher, datetime.datetime(2027, 1, 10))


def make_release(version="0.2.0", app=None, archive=None, **changes):
    """{name: octets} of the files of a release that the job reads."""
    app = app or make_image(version)
    files = {S3.manifest_file: json.dumps(manifest(version, app, **changes)).encode(),
             S3.factory_file.format(version): archive or make_archive(version, app), S3.image_file.format(version): app}
    files["SHA256SUMS"] = "".join(f"{hashlib.sha256(d).hexdigest()}  {n}\n" for n, d in sorted(files.items())).encode()
    return signed(version, files)


@functools.lru_cache
def files_of(version):
    return make_release(version)


def add_to_github(github, version, **changes):
    """Put a whole release on test_feed.GitHub."""
    from test_feed import DOWNLOAD, SERVER, Answer
    github.add(version)
    tag, assets = "fw-v" + version, []
    for name, data in (make_release(version, **changes) if changes else files_of(version)).items():
        assets.append({"name": name, "size": len(data), "digest": "sha256:" + hashlib.sha256(data).hexdigest()})
        github.pages[DOWNLOAD + tag + "/" + name] = Answer(302, headers={"Location": SERVER + tag + "/" + name})
        github.pages[SERVER + tag + "/" + name] = Answer(200, data)
    github.releases[-1]["assets"] = assets


@functools.lru_cache
def package(version="0.2.0"):
    files = files_of(version)
    return factory.check(files[S3.manifest_file], files["SHA256SUMS"], files[S3.factory_file.format(version)], S3).package


def flash_with(kind, version="0.1.0"):
    """A flash with contents of each newboard.Contents.kind."""
    if kind == "blank":
        return bytearray(b"\xff" * S3.flash_size)
    flash = make_flash(make_image(version), make_image("0.0.9"), (1, None))
    if kind == "no_loader":
        flash[:4096] = b"\xff" * 4096
        return flash
    loader = make_bootloader(size=6000)
    flash[:0x8000] = loader.ljust(0x8000, b"\xff")
    if kind == "other":  # one application at 0x10000, another table
        flash[0x8000:0x8C00] = (struct.pack("<HBBII16sI", 0x50AA, 1, 2, 0x9000, 0x6000, b"nvs", 0) + struct.pack(
            "<HBBII16sI", 0x50AA, 0, 0, 0x10000, 0x100000, b"factory", 0)).ljust(0xC00, b"\xff")
        flash[0x10000:0x10000 + 70000] = make_image("1.0", project="factory_demo", marker=False).ljust(70000, b"\xff")
    if kind == "unknown":
        flash[0x8000:0x10200] = bytes(0x8200)
    return flash


def rom_boot(flash):
    """What starts after a reset: None, unless the chip's ROM finds a whole boot loader and that one the right table. That
    the ROM refuses a boot loader whose checksum or hash is wrong is taken from its documentation; no board has shown it
    here."""
    head = bytes(flash[:0x8000])
    try:
        size = image.image_size(lambda at, n: head[at:at + n], len(head), profile=S3)
        image.check_bootloader(head[:size], S3)
    except image.ImageError:
        return None
    if hashlib.sha256(flash[0x8000:0x8C00]).hexdigest() != S3.partition_table_sha256:
        return None
    return bootmodel.boot(flash)


class FakeWholeFlash(FakeFlash):
    """newboard.FactoryFlash on a bytearray. Every change passes the rules of newboard first, as in the real one, and
    can be torn: blanking a piece is four steps, writing as in FakeFlash. The writes of an update fail the test."""

    def __init__(self, flash, **options):
        super().__init__(flash, **options)
        self.blanked = []

    def write(self, address, data, progress=None):
        raise AssertionError("not for a new board")

    restore_boot_sector = write

    def mac(self):
        return self.identity.mac

    def md5(self, address, length):
        if self._step():
            self._stopped()
        part = bytes(self.flash[address:address + length])
        return newboard.BLANK_MD5 if part == newboard.BLANK else hashlib.md5(part).hexdigest()

    def blank_piece(self, permit, address):
        newboard.check_piece(permit, self.mac(), address)
        self.blanked.append(address)
        quarter = PIECE // 4
        for at in range(address, address + PIECE, quarter):
            half = b"\xff" * (quarter // 2) + bytes(self.flash[at + quarter // 2:at + quarter])
            self._change(at, half, b"\xff" * quarter)

    def write_part(self, permit, address, data, progress=None):
        newboard.check_part(permit, self.mac(), address, data)
        self.writes.append((address, len(data)))
        self._program(address, data, progress)
        if self.after_write:
            self.after_write(address, len(data))


class NewFakeBoard(FakeBoard):
    """FakeBoard with the ROM model and flash_new(): the child's code in this process. fail: a list of failures, one for
    each session: a code of BoardError, or ("died", STAGE) or ("cancel", STAGE), with "go" for right after "go"."""

    def __init__(self, flash, clock, supervisor=None, **options):
        super().__init__(flash, clock, supervisor, **options)
        self.usb, self.new_requests, self.new_fail, self.devices = "1a86:55d3", [], [], []
        self.identity, self.new_timeouts = None, []
        self.slot = rom_boot(self.flash_data)

    def restart(self):
        self.slot, self.in_loader = rom_boot(self.flash_data), False

    def usb_id(self):
        return self.usb

    def flash_new(self, request, *, on_progress, on_switch, on_log, cancel, time_left, timeout):
        self.points("flash_new")
        self.new_requests.append(request)
        self.new_timeouts.append(timeout)
        result, board = flashproc.Result({}), self
        try:
            self._check()
        except port.PortError as e:
            result.fields = {"result": "error", "reset": True,
                             "code": "port_busy" if isinstance(e, port.PortBusy) else "port"}
            return result
        failure = self.new_fail.pop(0) if self.new_fail else None
        if isinstance(failure, str):
            self.restart()
            result.fields = {"result": "error", "code": failure, "reset": True}
            return result
        how, where = failure or (None, None)

        class Stdin:
            lines = [json.dumps({**request, "port": "/dev/ours"})]

            def readline(self):
                return self.lines.pop()

        class Stdout:
            def flush(self):
                pass

            def write(self, text):
                line = json.loads(text)
                if "result" in line:
                    result.fields = line
                    return
                if line["stage"] == "switch_ready":
                    try:
                        allowed = on_switch(line["switch"])
                    except BaseException as e:  # noqa: BLE001  raised again below, after the child was killed
                        raise _Kill(e) from None
                    if allowed and not cancel.is_set():
                        result.go_sent, Stdin.lines = True, ["go"]
                    else:
                        result.cancelled, Stdin.lines = True, ["stop"]
                else:
                    board.points(f"child {line['stage']}")
                    on_progress(line)
                if where == line["stage"] or where == "go" and result.go_sent:
                    if how == "cancel":
                        cancel.set()
                    else:
                        raise _Kill(None)
                if cancel.is_set() and not result.go_sent:
                    result.cancelled = True
                    raise _Kill(None)
                left = time_left()
                if left is not None and left <= 0:
                    result.timed_out = True
                    raise _Kill(None)

        self.in_loader = True
        fake = FakeWholeFlash(self.flash_data, mac=self.mac, identity=self.identity)
        self.devices.append(fake)
        try:
            newproc.serve(Stdin(), Stdout(), open_device=lambda _path, _speed: fake)
        except _Kill as e:
            if e.args[0] is not None:
                raise e.args[0] from None
            result.returncode = -9
            return result  # and the board stays in its loader
        if result.fields.get("reset"):
            self.restart()
        return result
