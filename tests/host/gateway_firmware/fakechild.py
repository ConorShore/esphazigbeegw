# SPDX-License-Identifier: AGPL-3.0-or-later
"""flashproc's child on a fake flash: python fakechild.py FLASH_FILE [WRITE_LOG [DELAY]]. The file holds the
whole flash and is written back after every change, so that it survives a kill."""
import os
import pathlib
import sys
import time

sys.path[:0] = [str(pathlib.Path(__file__).parent),
                str(pathlib.Path(__file__).resolve().parents[3] / "host/gateway_firmware")]
from fwfakes import FakeFlash  # noqa: E402
from gateway_firmware import flashproc, signature  # noqa: E402

signature.DEFAULT = signature.Trust({"test": os.environ["ZBGW_TEST_RELEASE_KEY"]}, {})  # made by sigfakes.py

path = pathlib.Path(sys.argv[1])
log = open(sys.argv[2], "a") if len(sys.argv) > 2 else None  # noqa: SIM115  open until the process ends
delay = float(sys.argv[3]) if len(sys.argv) > 3 else 0


class Flash(FakeFlash):
    def _change(self, address, torn, new):
        super()._change(address, torn, new)
        with open(path, "r+b") as f:
            f.seek(address)
            f.write(self.flash[address:address + len(new)])
        time.sleep(delay)

    def write(self, address, data, progress=None):
        print(f"0x{address:x}", file=log, flush=True)
        super().write(address, data, progress)


flashproc.ORPHAN_TIME = 0.2
print("this must not reach the parent as JSON")
os.write(1, b'{"result": "ok"}\n') if os.environ.get("STRAY") else None
sys.exit(flashproc.main(lambda _path, _speed: Flash(bytearray(path.read_bytes()))))
