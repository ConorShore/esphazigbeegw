# SPDX-License-Identifier: AGPL-3.0-or-later
"""host/tools/spinel_probe.py, and raw conversations, against rcp_sim in real time.

Run by ctest (rcp_sim_probe), or: RCP_SIM=build/host/rcp_sim/rcp_sim .venv/bin/pytest tests/host/rcp_sim
"""
import os
import pathlib
import re
import signal
import socket
import struct
import subprocess
import sys
import time

import pytest

HERE = pathlib.Path(__file__).resolve().parent
ROOT = HERE.parents[2]
PROBE = ROOT / "host/tools/spinel_probe.py"
sys.path.insert(0, str(PROBE.parent))
import spinel_probe as sp  # noqa: E402

PEERS = """
peer router short=2211 ext=00124B00AABBCCDD rssi=-48 channel=15 pan=1a62 beacon=on
peer lamp   short=1234 ext=00124B0001020304 rssi=-60 channel=15 pan=1062
peer mute   short=4321 ext=00124B0001020305 rssi=-60 channel=15 pan=1062 ack=off
"""


class Sim:
    def __init__(self, tmp_path, *options, script=PEERS):
        self.log = tmp_path / "sim.log"
        path = tmp_path / "peers.sim"
        path.write_text(script)
        self.process = subprocess.Popen(
            [os.environ["RCP_SIM"], "--script", path, "--log", self.log, *options],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        line = self.process.stdout.readline()
        found = re.search(r"tcp://\S+|serial port (\S+)", line)
        assert found, self.process.stderr.read()
        self.port = found.group(1) or found.group(0)

    def stop(self):
        self.process.send_signal(signal.SIGTERM)
        _, err = self.process.communicate(timeout=10)
        assert self.process.returncode == 0, err  # sanitizer reports end up here


@pytest.fixture
def start(tmp_path):
    sims = []

    def _start(*options, **kw):
        sims.append(Sim(tmp_path, *(options or ("--tcp", "0")), **kw))
        return sims[-1]
    yield _start
    for s in sims:
        s.stop()


def probe(sim, *args, code=0, timeout=60):
    r = subprocess.run([sys.executable, PROBE, sim.port, *args], capture_output=True, timeout=timeout,
                       check=False)
    out, err = r.stdout, r.stderr.decode()
    assert r.returncode == code, (out, err)
    return out if "-w" in args and args[args.index("-w") + 1] == "-" else out.decode(), err


def test_info_channel_reset_stats(start):
    sim = start()
    out, _ = probe(sim, "info")
    for text in ("protocol       4.3", "ESPHAZIGBEEGW-SIM", "interface type 3", "RCP API        12",
                 "min host API   4", "capabilities   24 34 64 65 513",
                 "EUI-64         02:45:53:50:33:53:49:4d", "PHY            off, channel 11",
                 "tx power       5 dBm", "RSSI now       not available"):
        assert text in out
    assert probe(sim, "channel", "17")[0] == "17\n"  # 0x11, escaped on the wire
    assert probe(sim, "channel")[0] == "17\n"  # a running device: connecting resets nothing
    assert probe(sim, "reset")[0] == "RESET_POWER_ON\n"
    assert probe(sim, "channel")[0] == "11\n"
    assert probe(sim, "reset", "--platform")[0] == "RESET_SOFTWARE\n"
    probe(sim, "channel", "27", code=2)
    out, _ = probe(sim, "stats")
    assert re.search(r"spinel.hdlc_errors +0\n", out)
    assert re.search(r"spinel.replies_lost +0\n", out)


def test_scan(start):
    sim = start(script="at 1ms noise -40 60s channel=20\n")
    out, _ = probe(sim, "scan", "--channels", "11,19-21", "--period", "20")
    assert re.findall(r"ch (\d+) +(-\d+) dBm", out) == [("11", "-95"), ("19", "-95"),
                                                       ("20", "-40"), ("21", "-95")]


def read_pcap(data):
    magic, major, minor, _, _, snap, link = struct.unpack_from("<IHHiIII", data)
    assert (magic, major, minor, link) == (0xA1B2C3D4, 2, 4, 195) and snap >= 127
    at, packets = 24, []
    while at < len(data):
        sec, usec, incl, orig = struct.unpack_from("<IIII", data, at)
        assert usec < 1000000 and incl == orig
        packets.append((sec * 1000000 + usec, data[at + 16:at + 16 + incl]))
        at += 16 + incl
    assert at == len(data)
    return packets


def test_sniff(start, tmp_path):
    # promiscuous: foreign PAN, and ACK requests that must stay unanswered
    script = PEERS + "at 1ms lamp poll every=50ms pan=7777\n"
    sim = start(script=script)
    file = tmp_path / "x.pcap"
    t0 = time.time() * 1e6
    out, err = probe(sim, "sniff", "-c", "15", "-n", "5", "-w", str(file))
    packets = read_pcap(file.read_bytes())
    assert len(packets) == 5 and "5 frames, 0 damaged" in err and out.count("-60 dBm") == 5
    for t, psdu in packets:
        assert sp.crc16(psdu, 0) == 0 and len(psdu) == 12
        assert psdu[3:5] == b"\x77\x77"
        assert t0 - 1e6 < t < t0 + 10e6
    assert packets == sorted(packets)
    piped, _ = probe(sim, "sniff", "-c", "15", "-n", "2", "-w", "-")
    assert len(read_pcap(piped)) == 2
    _, err = probe(sim, "sniff", "-c", "26", "-t", "0.3")
    assert "0 frames" in err
    assert "air   rcp" not in sim.log.read_text()  # a sniffer is passive


def test_send(start):
    sim = start()
    unicast = "6188 01 6210 {} 0000 AABB"
    out, _ = probe(sim, "send", "-c", "15", unicast.format("3412"))
    assert out == "OK, acknowledged, pending 0, rssi -60 dBm, lqi 255\n"
    out, _ = probe(sim, "send", "-c", "15", "--retries", "2", unicast.format("2143"), code=1)
    assert out == "NO_ACK\n"
    assert probe(sim, "send", "-c", "15", "--no-csma", "4188 02 6210 FFFF 0000 AABB")[0] == "OK\n"
    assert sim.log.read_text().count("ch15 618801621021430000aabb") == 3
    probe(sim, "send", "-c", "15", "01", code=1)


def test_beacon(start):
    sim = start()
    out, err = probe(sim, "beacon", "-c", "14-15", "--wait", "0.2")
    assert out == ("ch 15  pan 0x1a62  from 0x2211  rssi -48  lqi 255  joining open  zigbee profile 2"
                   "  extended pan 0x00124b00aabbccdd  update id 0\n")
    assert "1 networks" in err


def test_soak_tcp(start):
    sim = start()
    out, _ = probe(sim, "soak", "-t", "3", "-w", "14")
    print(out)
    assert "lost 0, wrong 0, restarts 0; damaged frames: 0 from the RCP, 0 to the RCP" in out


def test_serial_port(start, tmp_path):
    """pyserial on a PTY: the serial code path, though without modem lines."""
    sim = start("--pty", str(tmp_path / "tty"))
    baud = ("-b", "115200")  # macOS refuses non-POSIX rates on a PTY, which ignores them anyway
    assert "ESPHAZIGBEEGW-SIM" in probe(sim, *baud, "info")[0]
    out, _ = probe(sim, *baud, "soak", "-t", "2", "-w", "4")
    print(out)
    assert "lost 0, wrong 0" in out


def test_no_rcp():
    with socket.socket() as s:  # a port that accepts and says nothing
        s.bind(("127.0.0.1", 0))
        s.listen()
        r = subprocess.run([sys.executable, PROBE, f"tcp://127.0.0.1:{s.getsockname()[1]}",
                            "--timeout", "0.3", "info"], capture_output=True, text=True, timeout=20,
                           check=False)
    assert r.returncode == 1 and "no answer from the RCP" in r.stderr


def test_link_lost_is_a_message_not_a_traceback():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        s.listen()
        with subprocess.Popen([sys.executable, PROBE, f"tcp://127.0.0.1:{s.getsockname()[1]}", "info"],
                              stderr=subprocess.PIPE, text=True) as p:
            link, _ = s.accept()
            link.recv(100)
            link.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
            link.close()  # a TCP reset
            err = p.communicate(timeout=20)[1]
    assert p.returncode == 1 and err.startswith("spinel_probe: ") and "Traceback" not in err


# ---- raw conversations -----------------------------------------------------------------------

@pytest.fixture
def rcp(start):
    sim = start()
    link = sp.Rcp(sp.open_transport(sim.port, 0))
    link.sim = sim
    yield link
    link.transport.close()


def exchange(rcp, payload, reply):
    """One Spinel payload (or none, for an unsolicited frame) and the exact answer."""
    if payload:
        rcp.transport.write(sp.hdlc_encode(bytes.fromhex(payload)))
    want = bytes.fromhex(reply)
    end = time.monotonic() + 2
    while time.monotonic() < end:
        tid = want[0] & 15
        if tid and tid in rcp.replies:
            prop, value = rcp.replies.pop(tid)
            break
        if not tid and rcp.events:
            prop, value = rcp.events.popleft()
            break
        rcp.poll(0.05)
    else:
        pytest.fail(f"no answer to {payload}")
    assert sp.pack_uint(prop) + value == want[2:], payload


def test_zoh_start_sequence(rcp):
    """zigbee-on-host ot-rcp-driver.ts start(), formNetwork(), stop()."""
    version = b"ESPHAZIGBEEGW-SIM/0.1.0; HOST\0".hex()
    for payload, reply in (
            ("820201", "8206010403"), ("830202", "830602" + version), ("840203", "84060303"),
            ("8502B001", "8506B0010C"), ("8602B101", "8606B10104"), ("870102", "80060070"),
            ("88032001", "88062001"), ("8903210F", "8906210F"), ("8A032505", "8A062505"),
            ("8B03344D325A6E6F486F5A", "8B06344D325A6E6F486F5A"), ("8C03350000", "8C06350000"),
            ("8D0336621A", "8D0636621A"), ("8E033B01", "8E063B01"), ("81033701", "81063701"),
            ("820225", "82062505"), ("830226", "830626A1"), ("840227", "840627A4"),
            ("850224", "850624B5"), ("86032000", "86062000"), ("87033700", "87063700")):
        exchange(rcp, payload, reply)
    assert not rcp.events and not rcp.replies and not rcp.decoder.errors


def test_ziggurat_start_sequence(rcp):
    """Ziggurat ziggurat-phy-spinel/src/lib.rs: hw_eui64, reset (TID 0), apply_config,
    set_tx_power, energy_detect. A replay of its bytes, not the real server."""
    for payload, reply in (
            ("810208", "81060802455350335349 4D"), ("800102", "80060070"),
            ("82032001", "82062001"), ("8303210F", "8306210F"), ("84033800", "84063800"),
            ("85033400124B0001020304", "85063400124B0001020304"), ("8603350000", "8606350000"),
            ("8703366210", "8706366210"), ("81033B01", "81063B01"), ("82033701", "82063701"),
            ("8303832601", "8306832601"), ("84038426", "84060000"), ("85038526", "85060000"),
            ("86032508", "86062508"), ("8703311A", "8706311A"), ("8103321400", "8106321400"),
            ("82033002", "82063002"), ("", "8006391AA1"), ("", "80063000"),
            ("8303210F", "8306210F")):
        exchange(rcp, payload, reply)
    assert not rcp.events and not rcp.replies


def test_line_noise_and_flow_control(rcp):
    good = sp.hdlc_encode(bytes.fromhex("810201"))
    dirty = b"\x13".join(bytes((b,)) for b in good)  # XOFF between all octets
    broken = bytes((good[0], good[1] ^ 4)) + good[2:]
    rcp.transport.write(b"boot noise \xff\x00" + broken + b"~~~" + dirty)
    prop, value = rcp.wait(1)
    assert (prop, value) == (sp.PROTOCOL_VERSION, b"\x04\x03")
    # one octet per TCP segment
    for octet in sp.hdlc_encode(bytes.fromhex("8202B001")):
        rcp.transport.write(bytes((octet,)))
        time.sleep(0.002)
    assert rcp.wait(2) == (sp.API_VERSION, b"\x0c")
    assert rcp.stats()["spinel.hdlc_errors"] == 2  # the noise and the broken frame


def test_overlapping_transmits(rcp):
    rcp.start_radio(15)
    tids = []
    for i in range(14):
        psdu = sp.add_fcs(bytes.fromhex(f"6188{i:02x}6210{'3412' if i % 2 else '2143'}0000aabb"))
        value = struct.pack("<H", len(psdu)) + psdu + bytes((15, 1, 1, 1, 1, 0, 1)) + bytes(8) + b"\x0f"
        tids.append(rcp.send(sp.SET, bytes((sp.STREAM_RAW,)) + value))
    assert sorted(tids) == list(range(1, 15))
    order = []
    real_poll, end = rcp.poll, time.monotonic() + 3
    while len(order) < 14 and time.monotonic() < end:
        real_poll(0.05)
        order += [t for t in rcp.replies if t not in order]
    assert order == tids
    for i, tid in enumerate(tids):
        prop, value = rcp.replies[tid]
        assert prop == sp.LAST_STATUS and value[0] == (0 if i % 2 else 17)
        if i % 2:
            ack = sp.RxFrame(value[3:])
            assert ack.psdu == sp.add_fcs(bytes((2, 0, i)))


def test_new_client_replaces_old(rcp):
    rcp.set(sp.PHY_CHAN, b"\x14")
    other = sp.Rcp(sp.open_transport(rcp.sim.port, 0))
    assert other.get(sp.PHY_CHAN) == b"\x14"
    with pytest.raises(sp.ProbeError, match="closed"):
        rcp.poll(2)
    other.transport.close()


def test_announce(start):
    """--announce imitates a board that restarts when its port is opened."""
    sim = start("--tcp", "0", "--announce")
    transport = sp.open_transport(sim.port, 0)
    raw = b""
    while len(raw) < 10:
        raw += transport.read(2)
    assert raw == bytes.fromhex("117e 7e80060070ee747e")
    transport.close()


@pytest.mark.parametrize("text, message", [
    ("peer a short=1\n", "channel=11..26"),
    ("at 1ms nobody poll\n", "unknown peer"),
    ("at 1 quit\n", "bad time"),
    ("at 1ms expect tx mach=12\n", "unknown option"),
    ("peer a channel=15\nat 1ms a send 6188\n", "bad frame"),
])
def test_script_errors(tmp_path, text, message):
    path = tmp_path / "bad.sim"
    path.write_text(text)
    r = subprocess.run([os.environ["RCP_SIM"], "--fast", "--script", path], capture_output=True,
                       text=True, timeout=10, check=False)
    assert r.returncode == 2 and message in r.stderr


def test_failed_expectation_and_determinism(tmp_path):
    path = tmp_path / "x.sim"
    path.write_text(PEERS + "at 1ms lamp poll\nat 1ms expect ack within=50ms\nat 60ms quit\n")
    logs = []
    for i in range(2):
        r = subprocess.run([os.environ["RCP_SIM"], "--fast", "--seed", "5", "--script", path,
                            "--log", tmp_path / str(i)], capture_output=True, text=True, timeout=10,
                           check=False)
        assert r.returncode == 1 and "line 6: expectation failed" in r.stderr
        logs.append((tmp_path / str(i)).read_text())
    assert logs[0] == logs[1]
