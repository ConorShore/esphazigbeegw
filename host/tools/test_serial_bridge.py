"""serial_bridge.py against a PTY pair: no hardware. A PTY has no line rate, so these tests check
the byte stream and the timing of the writes, not what a CH343 does with them."""
import os
import pty
import select
import signal
import socket
import subprocess
import sys
import threading
import time
import tty

import pytest

sys.path.insert(0, os.path.dirname(__file__))
import serial_bridge  # noqa: E402

BAUD = 115200  # macOS rejects custom rates such as 921600 on a PTY


class Rig:
    def __init__(self):
        self.master, slave = pty.openpty()
        tty.setraw(slave)
        self.port = serial_bridge.open_serial(os.ttyname(slave), BAUD)
        os.close(slave)
        self.writes = []                      # (time, length) of each serial write
        real = self.port.write

        def write(data):
            self.writes.append((time.perf_counter(), len(data)))
            return real(data)

        self.port.write = write
        listener = socket.create_server(("127.0.0.1", 0))
        self.address = listener.getsockname()
        self.bridge = serial_bridge.Bridge(self.port, listener)
        self.thread = threading.Thread(target=self.bridge.run)
        self.thread.start()

    def connect(self):
        before = self.bridge.stats["clients"]
        sock = socket.create_connection(self.address, timeout=3)
        wait(lambda: self.bridge.stats["clients"] > before)
        return sock

    def device_read(self, n, timeout=5):
        data, end = b"", time.time() + timeout
        while len(data) < n and time.time() < end:
            if select.select([self.master], [], [], 0.1)[0]:
                data += os.read(self.master, 4096)
        return data

    def close(self):
        self.bridge.stop()
        self.thread.join(5)
        assert not self.thread.is_alive()
        self.port.close()
        os.close(self.master)


def wait(condition, timeout=3):
    end = time.time() + timeout
    while not condition():
        assert time.time() < end, "timed out"
        time.sleep(0.005)


def recv_exactly(sock, n):
    data = b""
    while len(data) < n:
        part = sock.recv(n - len(data))
        assert part, "connection closed"
        data += part
    return data


@pytest.fixture
def rig():
    r = Rig()
    yield r
    r.close()


def test_both_directions_are_byte_exact(rig):
    client = rig.connect()
    blob = bytes(range(256)) * 8
    client.sendall(blob)
    assert rig.device_read(len(blob)) == blob
    for i in range(0, len(blob), 256):
        os.write(rig.master, blob[i:i + 256])
        assert recv_exactly(client, 256) == blob[i:i + 256]
    client.close()


def test_pacing_limits_bytes_in_flight(rig):
    client = rig.connect()
    blob = os.urandom(3000)
    start = time.perf_counter()
    client.sendall(blob)
    assert rig.device_read(len(blob)) == blob
    assert max(n for _, n in rig.writes) <= 192
    # Model the wire: it drains BAUD/10 bytes per second from whatever has been written.
    queued, last, peak = 0.0, rig.writes[0][0], 0.0
    for t, n in rig.writes:
        queued = max(0.0, queued - (t - last) * BAUD / 10) + n
        last, peak = t, max(peak, queued)
    assert peak <= 192 + 1, peak
    # All but the last chunk must have had their wire time before the data was complete.
    assert rig.writes[-1][0] - start >= (len(blob) - 192) * 10 / BAUD
    client.close()


def test_device_bytes_flow_while_a_write_is_being_paced(rig):
    client = rig.connect()
    client.sendall(bytes(8000))              # about 0.7 s on the wire
    wait(lambda: rig.writes)
    os.write(rig.master, b"urgent")
    assert recv_exactly(client, 6) == b"urgent"
    assert rig.bridge.stats["to_device"] < 8000
    assert len(rig.device_read(8000)) == 8000
    client.close()


def test_second_client_refused_then_reconnect(rig):
    first = rig.connect()
    second = socket.create_connection(rig.address, timeout=3)
    assert second.recv(10) == b""
    second.close()
    first.sendall(b"one")
    assert rig.device_read(3) == b"one"
    first.close()
    wait(lambda: rig.bridge.client is None)
    os.write(rig.master, b"stale")           # nobody listening: must not reach the next client
    wait(lambda: rig.bridge.stats["dropped_no_client"] >= 5)
    third = rig.connect()
    os.write(rig.master, b"fresh")
    assert recv_exactly(third, 5) == b"fresh"
    third.close()


def test_immediate_reconnect(rig):
    for i in range(20):
        client = socket.create_connection(rig.address, timeout=3)
        client.sendall(b"x%02d" % i)
        assert rig.device_read(3) == b"x%02d" % i
        client.close()
    assert rig.bridge.stats["rejected"] == 0


@pytest.mark.parametrize("sig", [signal.SIGINT, signal.SIGTERM])
def test_command_line_shuts_down_cleanly(sig):
    master, slave = pty.openpty()
    tty.setraw(slave)
    script = os.path.join(os.path.dirname(__file__), "serial_bridge.py")
    proc = subprocess.Popen([sys.executable, script, os.ttyname(slave), "--baud", str(BAUD),
                             "--port", "0"], stderr=subprocess.PIPE, text=True)
    try:
        first = proc.stderr.readline()
        port = int(first.rsplit(":", 1)[1])
        with socket.create_connection(("127.0.0.1", port), timeout=3) as client:
            client.sendall(b"hi")
            assert select.select([master], [], [], 3)[0] and os.read(master, 2) == b"hi"
            proc.send_signal(sig)
            rest = proc.communicate(timeout=5)[1]
        assert proc.returncode == 0, rest
        assert "to_device=2" in rest
    finally:
        proc.kill()
        os.close(master)
        os.close(slave)
