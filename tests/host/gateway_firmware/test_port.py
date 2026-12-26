# SPDX-License-Identifier: AGPL-3.0-or-later
"""port.py on a pseudo-terminal. Modem lines need real hardware: here only the order of the calls."""
import errno
import os
import signal
import subprocess
import sys
import termios
import threading
import time
import tty

import pytest
from gateway_firmware import port


def _honoured():
    """Pseudo-terminals of macOS store TIOCEXCL and ignore it for ordinary users; on Linux it does not stop a
    process with CAP_SYS_ADMIN."""
    master, slave = os.openpty()
    port.set_exclusive(slave)
    try:
        os.close(os.open(os.ttyname(slave), os.O_RDWR | os.O_NOCTTY))
        return False
    except OSError:
        return True
    finally:
        os.close(master)
        os.close(slave)


exclusive = pytest.mark.skipif(not _honoured(), reason="TIOCEXCL has no effect on this pseudo-terminal")


@pytest.fixture
def pty():
    master, slave = os.openpty()
    tty.setraw(slave)
    yield master, os.ttyname(slave)
    for fd in (master, slave):
        os.close(fd)


@exclusive
def test_exclusive_and_busy(pty):
    _, path = pty
    assert not port.is_held(path)
    first = port.open_port(path)
    with pytest.raises(OSError) as e:
        os.open(path, os.O_RDWR | os.O_NOCTTY)
    assert e.value.errno == errno.EBUSY
    assert port.is_held(path)
    start = time.monotonic()
    with pytest.raises(port.PortBusy) as e:
        port.open_port(path, wait=0.4)
    assert 0.4 <= time.monotonic() - start < 3 and path not in str(e.value)
    first.close()


def test_exclusive_without_help_of_the_system(pty, monkeypatch):
    """What must hold everywhere: the ioctl is made at every open, EBUSY means held."""
    _, path = pty
    calls, ioctl = [], port.fcntl.ioctl
    monkeypatch.setattr(port.fcntl, "ioctl", lambda fd, request, *a: (calls.append(request), ioctl(fd, request, *a))[1])
    p = port.open_port(path)
    p.close()
    p.open()
    p.close()
    assert calls.count(termios.TIOCEXCL) == 2
    calls.clear()
    assert port.is_held(path) is False and not calls  # the test itself sets nothing

    def busy(*_):
        raise OSError(errno.EBUSY, "busy", path)
    monkeypatch.setattr(port.os, "open", busy)
    assert port.is_held(path) is True
    with pytest.raises(port.PortBusy) as e:
        port.open_port(path)
    assert path not in str(e.value)


def test_close_gives_up_the_exclusive_use(pty, monkeypatch):
    """The pty fixture keeps the terminal open, as a program that had the port before us would. Linux then keeps
    TIOCEXCL after our close, and the next open fails, unless close() clears it."""
    _, path = pty
    calls, ioctl = [], port.fcntl.ioctl
    monkeypatch.setattr(port.fcntl, "ioctl", lambda fd, request, *a: (calls.append(request), ioctl(fd, request, *a))[1])
    def ours():  # pyserial uses the same fcntl for the modem lines
        return [c for c in calls if c in (termios.TIOCEXCL, termios.TIOCNXCL)]
    p = port.open_port(path)
    p.close()
    assert ours() == [termios.TIOCEXCL, termios.TIOCNXCL]
    p.close()  # closed already: no second ioctl on a descriptor that may belong to someone else by now
    assert ours() == [termios.TIOCEXCL, termios.TIOCNXCL]
    assert not port.is_held(path)
    os.close(os.open(path, os.O_RDWR | os.O_NOCTTY))
    port.open_port(path).close()


def test_close_of_an_unplugged_port(pty, monkeypatch):
    _, path = pty
    p = port.open_port(path)
    ioctl = port.fcntl.ioctl

    def gone(fd, request, *a):
        if request == termios.TIOCNXCL:
            raise OSError(errno.ENXIO, "Device not configured")
        return ioctl(fd, request, *a)
    monkeypatch.setattr(port.fcntl, "ioctl", gone)
    p.close()
    assert not p.is_open


def test_flock_of_a_program_without_tiocexcl(pty):
    import fcntl
    _, path = pty
    fd = os.open(path, os.O_RDWR | os.O_NOCTTY)
    fcntl.flock(fd, fcntl.LOCK_EX)
    with pytest.raises(port.PortBusy):
        port.open_port(path)
    os.close(fd)
    port.open_port(path).close()


@exclusive
def test_wait_until_the_port_is_free(pty):
    """Held by another process that is then killed, like a stuck flash session."""
    _, path = pty
    code = ("import sys, time; sys.path.insert(0, sys.argv[1]); from gateway_firmware import port\n"
            "p = port.open_port(sys.argv[2]); print('open', flush=True); time.sleep(30)")
    folder = os.path.dirname(os.path.dirname(port.__file__))
    child = subprocess.Popen([sys.executable, "-c", code, folder, path], stdout=subprocess.PIPE, text=True)
    assert child.stdout.readline() == "open\n"
    assert port.is_held(path)
    child.send_signal(signal.SIGKILL)
    child.wait()
    child.stdout.close()
    # The test keeps the terminal open, so the kernel keeps the flag; a USB port has its last close here.
    fd = os.open(path, os.O_RDWR | os.O_NOCTTY) if not port.is_held(path) else None
    if fd is None:
        pytest.skip("this system keeps TIOCEXCL while the terminal is open elsewhere")
    os.close(fd)
    port.open_port(path, wait=5).close()


def test_hupcl_is_cleared_again_after_a_reopen(pty):
    _, path = pty
    p = port.open_port(path)
    for _ in range(2):
        attr = termios.tcgetattr(p.fd)
        assert not attr[2] & termios.HUPCL
        attr[2] |= termios.HUPCL
        termios.tcsetattr(p.fd, termios.TCSANOW, attr)
        p.close()
        p.open()
    p.baudrate = 57600  # pyserial configures the port again
    assert not termios.tcgetattr(p.fd)[2] & termios.HUPCL
    p.close()


def test_paced_write(pty, monkeypatch):
    master, path = pty
    p = port.open_port(path, 57600)
    data = bytes(range(256)) * 4
    sizes, write = [], port.serial.Serial.write
    monkeypatch.setattr(port.serial.Serial, "write", lambda self, part: (sizes.append(len(part)), write(self, part))[1])
    got = bytearray()

    def reader():
        while len(got) < len(data):
            got.extend(os.read(master, 4096))
    thread = threading.Thread(target=reader, daemon=True)
    thread.start()
    start = time.perf_counter()
    assert p.write(data) == len(data)
    elapsed = time.perf_counter() - start
    thread.join(5)
    assert sizes == [192] * 5 + [64] and got == data
    assert elapsed >= len(data) * 10 / 57600 + 6 * port.MARGIN
    p.close()


def test_missing_or_wrong_device(tmp_path):
    missing = str(tmp_path / "02-secret-serial-number")
    for call in (port.open_port, port.is_held, port.device_number, port.reset_board):
        with pytest.raises(port.PortError) as e:
            call(missing)
        assert "secret" not in str(e.value) and not isinstance(e.value, port.PortBusy)
        assert e.value.errno == errno.ENOENT
    plain = tmp_path / "file"
    plain.write_text("")
    for call in (port.open_port, port.device_number):
        with pytest.raises(port.PortError):
            call(str(plain))


def test_device_number_follows_links(pty, tmp_path):
    _, path = pty
    link = tmp_path / "by-id"
    link.symlink_to(path)
    assert port.device_number(str(link)) == port.device_number(path) != port.device_number("/dev/null")


def test_reset_pulse():
    class Lines:
        def __init__(self):
            self.log = []

        def __setattr__(self, name, value):
            if name != "log":
                self.log.append((name, value, time.monotonic()))
            object.__setattr__(self, name, value)
    lines = Lines()
    port.pulse_reset(lines)
    assert [e[:2] for e in lines.log] == [("dtr", False), ("rts", True), ("rts", False)]
    assert lines.log[2][2] - lines.log[1][2] >= 0.1


def test_timeouts_leave_the_line_alone(pty, monkeypatch):
    """esptool sets the timeout while data arrives. Setting the line parameters then garbles it on macOS."""
    master, path = pty
    p = port.open_port(path)
    monkeypatch.setattr(p, "_reconfigure_port", lambda *_a, **_k: pytest.fail("the line was set again"))
    p.timeout = 0.3
    start = time.monotonic()
    assert p.timeout == 0.3 and p.read(1) == b"" and 0.25 <= time.monotonic() - start < 2
    p.timeout = 5
    os.write(master, b"x")
    assert p.read(1) == b"x"
    p.close()
