# SPDX-License-Identifier: AGPL-3.0-or-later
import os
import random
import re
import signal
import subprocess
import sys

import pytest
from conftest import ROOT
from gateway_firmware import spinel

sys.path.insert(0, str(ROOT / "host/tools"))
import spinel_probe  # noqa: E402

SIM = os.environ.get("RCP_SIM") or str(ROOT / "build/host/rcp_sim/rcp_sim")
SIM_VERSION = "ESPHAZIGBEEGW-SIM/0.1.0; HOST"
SIM_HWADDR = bytes.fromhex("024553503353494d")


# ---- same frames as host/tools/spinel_probe.py ----

def payloads():
    rng = random.Random(1)
    yield from (b"", b"\x81\x02\x02", b"\x7e\x7d\x11\x13\xf8", bytes(range(256)))
    for _ in range(300):
        yield rng.randbytes(rng.randrange(1, 300))


def test_frames_are_identical():
    ours, theirs = spinel.HdlcDecoder(), spinel_probe.HdlcDecoder()
    for payload in payloads():
        wire = spinel.hdlc_encode(payload)
        assert wire == spinel_probe.hdlc_encode(payload)
        assert list(ours.feed(wire)) == list(theirs.feed(wire)) == ([payload] if payload else [])
    assert ours.errors == theirs.errors


def test_noise_is_decoded_alike():
    rng = random.Random(2)
    ours, theirs = spinel.HdlcDecoder(), spinel_probe.HdlcDecoder()
    for payload in payloads():
        wire = bytearray(b"ESP-ROM:esp32s3\r\n" + spinel.hdlc_encode(payload))
        wire[rng.randrange(len(wire))] ^= 1 << rng.randrange(8)
        assert list(ours.feed(wire)) == list(theirs.feed(wire))
    assert ours.errors == theirs.errors > 0


def test_integers_and_numbers_are_identical():
    for value in (0, 1, 127, 128, 0x1303, 0x3CF0, 0x1FFFFF):
        packed = spinel.pack_uint(value)
        assert packed == spinel_probe.pack_uint(value)
        assert spinel.unpack_uint(packed + b"x") == spinel_probe.unpack_uint(packed + b"x") == (value, b"x")
    for name in ("NOOP RESET GET SET IS LAST_STATUS NCP_VERSION HWADDR PHY_ENABLED SCAN_STATE SCAN_MASK "
                 "SCAN_PERIOD SCAN_RESULT STREAM_DEBUG").split():
        assert getattr(spinel, name) == getattr(spinel_probe, name), name


class Recorder:
    def __init__(self):
        self.sent = b""

    def write(self, data):
        self.sent += data

    def read(self, _timeout):
        return b""


def test_client_sends_the_same():
    a, b = Recorder(), Recorder()
    for module, transport in ((spinel, a), (spinel_probe, b)):
        rcp = module.Rcp(transport)
        for i in range(20):
            rcp.send(module.GET, module.pack_uint(module.NCP_VERSION))
            rcp.send(module.SET, module.pack_uint(module.SCAN_MASK) + bytes((i,)))
    assert a.sent == b.sent


def test_endless_noise_does_not_fill_the_memory():
    decoder = spinel.HdlcDecoder()
    assert not list(decoder.feed(b"\x7e" + b"x" * 100000))
    assert decoder.frame is None and decoder.errors == 1
    assert list(decoder.feed(spinel.hdlc_encode(b"abc"))) == [b"abc"]


# ---- against a scripted firmware ----

class Firmware:
    """Answers like the firmware, with one fault."""

    def __init__(self, fault=None, version="ESPHAZIGBEEGW/0.2.0; ESP32S3; Jan  2 2027", hwaddr=bytes(7) + b"\x01"):
        self.fault, self.version, self.hwaddr = fault, version, hwaddr
        self.out, self.asked, self.reads = b"ESP-ROM boot text \x7e\x12", 0, 0
        self.decoder = spinel.HdlcDecoder()
        self.emit(0, spinel.LAST_STATUS, bytes((113,)))  # the reset we caused

    def emit(self, tid, prop, value):
        self.out += spinel.hdlc_encode(bytes((0x80 | tid, spinel.IS)) + spinel.pack_uint(prop) + value)

    def write(self, data):
        for frame in self.decoder.feed(data):
            tid, command = frame[0] & 15, frame[1]
            if self.fault == "mute":
                continue
            if command == spinel.RESET:
                self.emit(0, spinel.LAST_STATUS, bytes((116 if self.fault == "crash at reset" else 114,)))
                continue
            prop, value = spinel.unpack_uint(frame[2:])
            if prop == spinel.NCP_VERSION:
                self.asked += 1
                if self.fault == "loses one" and self.asked == 50:
                    continue
                if self.fault == "restarts" and self.asked == 50:
                    self.emit(0, spinel.LAST_STATUS, bytes((116,)))
                value = self.version.encode() + b"\0"
            elif prop == spinel.HWADDR:
                value = self.hwaddr
            self.emit(tid, prop, value)
            if prop == spinel.SCAN_STATE and self.fault != "no scan":
                self.emit(0, spinel.SCAN_RESULT, bytes((15, 0xA6)))
                self.emit(0, spinel.SCAN_STATE, b"\0")
                if self.fault == "late crash":
                    self.reads = -8

    def read(self, _timeout):
        out, self.out = self.out, b""
        if self.reads < 0:
            self.reads += 1
            if self.reads == 0:
                self.emit(0, spinel.LAST_STATUS, bytes((120,)))
        return out

    def close(self):
        pass


VERSION = "ESPHAZIGBEEGW/0.2.0; ESP32S3; Jan  2 2027"
QUICK = {"answer_within": 0.3, "quiet": 0.2}


def test_verify_accepts():
    found = spinel.verify(spinel.Rcp(Firmware(), 0.1), VERSION, bytes(7) + b"\x01", **QUICK)
    assert found.ncp_version == VERSION and found.firmware_version == "0.2.0"
    assert "hwaddr" not in repr(found)


@pytest.mark.parametrize("firmware, kind, version", [
    (Firmware("mute"), "no_answer", None),
    (Firmware(version=VERSION.replace("0.2.0", "0.1.0")), "wrong_version", VERSION.replace("0.2.0", "0.1.0")),
    (Firmware(version=VERSION + "x"), "wrong_version", VERSION + "x"),
    (Firmware(hwaddr=bytes(8)), "wrong_board", VERSION),
    (Firmware("loses one"), "lost_requests", VERSION),
    (Firmware("restarts"), "restarted", VERSION),
    (Firmware("no scan"), "scan", VERSION),
    (Firmware("crash at reset"), "restarted", VERSION),
    (Firmware("late crash"), "restarted", VERSION)])
def test_verify_refuses(firmware, kind, version):
    with pytest.raises(spinel.VerifyError) as e:
        spinel.verify(spinel.Rcp(firmware, 0.1), VERSION, bytes(7) + b"\x01", **QUICK)
    assert (e.value.kind, e.value.version) == (kind, version)


@pytest.mark.parametrize("after", [0, 50])
def test_a_lost_connection_is_no_verdict(after):
    class Unplugged(Firmware):
        def write(self, data):
            if self.asked >= after:
                raise OSError(6, "Device not configured")
            super().write(data)
    firmware = Unplugged()
    firmware.asked = -1  # Rcp() writes at once
    rcp = spinel.Rcp(firmware, 0.1)
    firmware.asked = 0
    with pytest.raises(spinel.VerifyError) as e:
        spinel.verify(rcp, VERSION, bytes(7) + b"\x01", **QUICK)
    assert e.value.kind == "port"


def test_version_of_other_firmware():
    assert spinel.Identity("OPENTHREAD/1.3; NRF52840; Jan 1 2025", bytes(8)).firmware_version is None


# ---- against rcp_sim: the real Spinel component of the firmware ----

@pytest.fixture(params=["--tcp", "--pty"])
def simulator(request, tmp_path):
    if not os.access(SIM, os.X_OK):
        pytest.skip("rcp_sim is not built: cmake --build build/host")
    option = [request.param, "0" if request.param == "--tcp" else str(tmp_path / "port")]
    process = subprocess.Popen([SIM, "--announce", "--log", str(tmp_path / "log"), *option],
                               stdout=subprocess.PIPE, text=True)
    found = re.search(r"tcp://\S+|serial port (\S+)", process.stdout.readline())
    yield found.group(1) or found.group(0)
    process.send_signal(signal.SIGTERM)
    process.communicate(timeout=10)
    assert process.returncode == 0


def test_simulator(simulator):
    with spinel.open_rcp(simulator, 115200) as rcp:
        found = spinel.read_identity(rcp)
        assert found == spinel.Identity(SIM_VERSION, SIM_HWADDR)
        assert -110 < spinel.energy_scan(rcp) < 0
        assert spinel.verify(rcp, SIM_VERSION, SIM_HWADDR, quiet=0.5) == found
        with pytest.raises(spinel.VerifyError) as e:
            spinel.verify(rcp, VERSION, SIM_HWADDR, quiet=0.5)
        assert e.value.kind == "wrong_version" and e.value.version == SIM_VERSION


def test_no_connection():
    with pytest.raises(spinel.SpinelError):
        spinel.open_rcp("tcp://127.0.0.1:1")
