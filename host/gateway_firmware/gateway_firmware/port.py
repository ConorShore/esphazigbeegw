# SPDX-License-Identifier: AGPL-3.0-or-later
"""The serial port of the board: exclusive use, paced writes, reset pulse, "is it held" test.

The reset circuit of the ESP32-S3 board (docs/research/03-waveshare-board.md): RTS asserted with DTR deasserted
holds the chip in reset, DTR asserted with RTS deasserted pulls GPIO0 low, both equal do nothing.
Opening a port asserts both, which is neutral. The ESP32-DevKitC-V4 has the same kind of circuit behind another
USB bridge (CP2102N), and nothing here was tried on it. Nothing here depends on the board, which is not known before
its ROM loader was entered.

UNVERIFIED-HW, because a pseudo-terminal has no modem lines and no USB driver behind it: the effect of
pulse_reset(), of clearing HUPCL, and of opening and closing the port in is_held(). On Linux a process
with CAP_SYS_ADMIN (root outside a container, a privileged container) ignores TIOCEXCL and always sees
a port as free; an ordinary Home Assistant app does not have that capability. On macOS root ignores it.
"""
import errno
import fcntl
import os
import stat
import termios
import time

import serial

CHUNK = 192     # octets at once: above about 320 the CH343P loses data (docs/measurements/M1-bringup.md)
MARGIN = 0.001  # seconds added to the wire time of each piece
RESET_HOLD = 0.1
_BUSY = (errno.EBUSY, errno.EAGAIN, errno.EWOULDBLOCK)


class PortError(OSError):
    """The port cannot be used: missing, unplugged, no permission. The message has no device path."""


class PortBusy(PortError):
    """Another program holds the port."""


def _error(e, what):
    code = getattr(e, "errno", None)
    if code in _BUSY:
        return PortBusy(code, "the serial port is used by another program")
    return PortError(code or errno.EIO, f"{what}: {os.strerror(code) if code else type(e).__name__}")


def set_exclusive(fd):
    """TIOCEXCL: every later open() of the device fails with EBUSY, in other containers too. pyserial's
    exclusive=True is only an flock."""
    fcntl.ioctl(fd, termios.TIOCEXCL)


def clear_hupcl(fd):
    """Leave DTR and RTS as they are when the port is closed."""
    attr = termios.tcgetattr(fd)
    attr[2] &= ~termios.HUPCL
    termios.tcsetattr(fd, termios.TCSANOW, attr)


class GatewayPort(serial.Serial):
    """serial.Serial that sets TIOCEXCL and clears HUPCL at every open(), as esptool may reopen the port,
    clears TIOCEXCL again at every close(), and paces its writes to the line rate."""

    def open(self):
        super().open()
        try:
            set_exclusive(self.fd)
            clear_hupcl(self.fd)
        except (OSError, termios.error):
            self.close()
            raise

    def close(self):
        """Give up the exclusive use, then close. Linux keeps TIOCEXCL for as long as anyone has the device
        open, also after our close: a program that had it open before us would keep everyone else out, us
        included. The tests showed it on Linux only, where they hold the pseudo-terminal open themselves."""
        if self.is_open and self.fd is not None:
            try:
                fcntl.ioctl(self.fd, termios.TIOCNXCL)
            except (OSError, termios.error):
                pass  # unplugged: there is nothing left to give up
        super().close()

    @property
    def timeout(self):
        return self._timeout

    @timeout.setter
    def timeout(self, seconds):
        """Only store it, which is all that read() needs. pyserial also sets the line parameters again, and at
        its non-POSIX speeds macOS then changes the baud rate for a moment. esptool sets the timeout for every
        packet, while the next ones arrive: long flash reads failed at 921600 and 460800 baud."""
        self._timeout = seconds

    def write(self, data):
        data = bytes(data)
        for i in range(0, len(data), CHUNK):
            part = data[i:i + CHUNK]
            end = time.perf_counter() + len(part) * 10 / self.baudrate + MARGIN
            super().write(part)
            time.sleep(max(0, end - time.perf_counter()))
        return len(data)


def open_port(path, baud=115200, wait=0.0):
    """Open the port for us alone and return the GatewayPort: DTR and RTS asserted (pyserial's
    default), no timeout for reads. While it is busy, try again for `wait` seconds. PortBusy, PortError."""
    deadline = time.monotonic() + wait
    while True:
        try:
            return GatewayPort(path, baud, timeout=0, write_timeout=5, exclusive=True)
        except (OSError, termios.error, ValueError) as e:  # OSError includes serial.SerialException
            if isinstance(e, termios.error) and e.args:
                e = OSError(*e.args)
            failure = _error(e, "the serial port cannot be opened")
        if not isinstance(failure, PortBusy) or time.monotonic() >= deadline:
            raise failure from None  # the original message names the device
        time.sleep(min(0.25, max(0.0, deadline - time.monotonic())))


def pulse_reset(port, hold=RESET_HOLD):
    """Restart the board into its application. Ends with both lines deasserted."""
    try:
        port.dtr = False
        port.rts = True
        time.sleep(hold)
        port.rts = False
    except OSError as e:
        raise _error(e, "the board cannot be reset") from None


def reset_board(path, wait=0.0):
    """Open the port, pulse the reset, close it: after a flash session that was killed."""
    port = open_port(path, wait=wait)
    try:
        pulse_reset(port)
    finally:
        port.close()


def is_held(path):
    """True if another program has the port open with TIOCEXCL, as Ziggurat does. Sets nothing and closes
    at once. PortError if there is no such device."""
    try:
        fd = os.open(path, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
    except OSError as e:
        if e.errno == errno.EBUSY:
            return True
        raise _error(e, "the serial port cannot be tested") from None
    os.close(fd)
    return False


def device_number(path):
    """(major, minor) of the device behind the path, for comparing two paths. PortError if it is none."""
    try:
        info = os.stat(path)
    except OSError as e:
        raise _error(e, "no serial port") from None
    if not stat.S_ISCHR(info.st_mode):
        raise PortError(errno.ENOTTY, "not a serial port")
    return os.major(info.st_rdev), os.minor(info.st_rdev)
