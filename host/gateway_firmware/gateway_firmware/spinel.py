# SPDX-License-Identifier: AGPL-3.0-or-later
"""Spinel over HDLC-lite, as far as an update needs it: version, HWADDR, echo, energy scan.

The framing and the client are copied from host/tools/spinel_probe.py, because the container holds only
this folder. test_spinel.py checks that both produce the same frames.
"""
import collections
import dataclasses
import select
import socket
import struct
import time

from . import port as serial_port

# Spinel numbers, see firmware/components/spinel/include/spinel_proto.h
NOOP, RESET, GET, SET, INSERT, REMOVE, IS = range(7)
LAST_STATUS, NCP_VERSION, HWADDR, PHY_ENABLED = 0, 2, 0x08, 0x20
SCAN_STATE, SCAN_MASK, SCAN_PERIOD, SCAN_RESULT, STREAM_DEBUG = 0x30, 0x31, 0x32, 0x39, 0x70
RESET_FIRST, RESET_LAST = 112, 120
CRASHES = (115, 116, 117, 120)  # RESET_FAULT, _CRASH, _ASSERT, _WATCHDOG
BAUD = 921600
# Seconds that a request may wait for its reply, about 2000 times what it takes. As long as the first answer may
# take (job.ANSWER_LIMIT): a firmware that answers within that time must not fail later because of the same delay.
PATIENCE = 15.0


class SpinelError(Exception):
    """No usable answer from the firmware."""


class StatusError(SpinelError):
    def __init__(self, status):
        self.status = status
        super().__init__(f"the firmware answered with status {status}")


class PortFailed(SpinelError):
    """The connection broke, which says nothing about the firmware."""


class VerifyError(SpinelError):
    """kind: "no_answer", "wrong_version", "wrong_board", "lost_requests", "scan", "restarted",
    "crashed" (restarted, and the firmware itself says that the cause was a crash);
    no verdict about the firmware are "port", if the connection broke, and "slow", if time ran out. version:
    what answered, or None."""

    def __init__(self, kind, message, version=None):
        self.kind, self.version = kind, version
        super().__init__(message)


# ---- framing ---------------------------------------------------------------------------------

def crc16(data, crc):
    for octet in data:
        crc ^= octet
        for _ in range(8):
            crc = (crc >> 1) ^ 0x8408 if crc & 1 else crc >> 1
    return crc


def hdlc_encode(payload):
    body = payload + struct.pack("<H", crc16(payload, 0xFFFF) ^ 0xFFFF)
    out = bytearray(b"\x7e")
    for octet in body:
        if octet in (0x7E, 0x7D, 0x11, 0x13, 0xF8):
            out += bytes((0x7D, octet ^ 0x20))
        else:
            out.append(octet)
    return bytes(out + b"\x7e")


class HdlcDecoder:
    LIMIT = 4096  # octets; boot text and noise have no flags

    def __init__(self):
        self.frame = None  # None: no flag seen yet
        self.escaped = False
        self.errors = 0

    def feed(self, data):
        """Yield the payload of every good frame."""
        for octet in data:
            if octet in (0x11, 0x13):
                continue
            if octet == 0x7E:
                frame, bad = self.frame, self.escaped
                self.frame, self.escaped = bytearray(), False
                if not frame and not bad:
                    continue
                if bad or len(frame) < 3 or crc16(frame, 0xFFFF) != 0xF0B8:
                    self.errors += 1
                else:
                    yield bytes(frame[:-2])
            elif self.frame is None:
                continue
            elif len(self.frame) >= self.LIMIT:
                self.frame, self.escaped = None, False
                self.errors += 1
            elif octet == 0x7D:
                self.escaped = True
            else:
                self.frame.append(octet ^ 0x20 if self.escaped else octet)
                self.escaped = False


def pack_uint(value):
    out = bytearray()
    while value >= 0x80:
        out.append(value & 0x7F | 0x80)
        value >>= 7
    return bytes(out + bytes((value,)))


def unpack_uint(data):
    """Return value, rest."""
    value = 0
    for i, octet in enumerate(data[:3]):
        value |= (octet & 0x7F) << (7 * i)
        if not octet & 0x80:
            return value, data[i + 1:]
    raise SpinelError("bad packed integer")


# ---- transports ------------------------------------------------------------------------------

class TcpTransport:
    """For the simulator."""

    def __init__(self, address):
        host, sep, number = address.rpartition(":")
        if not sep or not number.isdigit():
            raise SpinelError("expected tcp://host:port")
        self.sock = socket.create_connection((host.strip("[]"), int(number)), timeout=5)
        self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)

    def read(self, timeout):
        if not select.select([self.sock], [], [], timeout)[0]:
            return b""
        data = self.sock.recv(65536)
        if not data:
            raise SpinelError("connection closed")
        return data

    def write(self, data):
        self.sock.sendall(data)

    def close(self):
        self.sock.close()


class SerialTransport:
    def __init__(self, port):
        self.port = port

    def read(self, timeout):
        # Not port.timeout = timeout: pyserial then sets the line parameters again, and macOS changes
        # the baud rate for a moment, which destroys what is on the wire.
        if not select.select([self.port.fileno()], [], [], timeout)[0]:
            return b""
        return self.port.read(max(1, self.port.in_waiting))

    def write(self, data):
        self.port.write(data)

    def close(self):
        self.port.close()


# ---- Spinel ------------------------------------------------------------------------------------

class Rcp:
    """SpinelError also stands for a port that failed (unplugged)."""

    def __init__(self, transport, timeout=PATIENCE):
        self.transport = transport
        self.timeout = timeout
        self.deadline = None                 # of time.monotonic(): no request waits beyond it
        self.decoder = HdlcDecoder()
        self.tid = 0
        self.replies = {}                    # TID -> (property, value)
        self.events = collections.deque(maxlen=1000)  # unsolicited (property, value)
        self._write(b"\x7e")                 # end whatever was on the line

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.close()

    def close(self):
        self.transport.close()

    def _write(self, data):
        try:
            self.transport.write(data)
        except OSError as e:
            raise PortFailed(f"the connection failed ({type(e).__name__})") from None

    def poll(self, timeout):
        """Read once, sort what arrives. Debug text of the firmware is dropped."""
        try:
            data = self.transport.read(timeout)
        except OSError as e:
            raise PortFailed(f"the connection failed ({type(e).__name__})") from None
        for frame in self.decoder.feed(data):
            if len(frame) < 3 or frame[0] & 0xF0 != 0x80 or frame[1] != IS:
                continue
            try:
                prop, value = unpack_uint(frame[2:])
            except SpinelError:
                continue
            if frame[0] & 0x0F:
                self.replies[frame[0] & 0x0F] = (prop, value)
            elif prop != STREAM_DEBUG:
                self.events.append((prop, value))

    def _until(self, seconds):
        end = time.monotonic() + seconds
        return end if self.deadline is None else min(end, self.deadline)

    def send(self, command, payload=b""):
        """Send a command and return its TID, 1 to 14 in turn."""
        self.tid = self.tid % 14 + 1
        self.replies.pop(self.tid, None)
        self._write(hdlc_encode(bytes((0x80 | self.tid, command)) + payload))
        return self.tid

    def wait(self, tid, timeout=None, about=None):
        """Property and value of the reply. LAST_STATUS other than OK raises StatusError. about: the property
        asked for; a reply about another one is a late one to an earlier request with the same TID."""
        deadline = self._until(timeout or self.timeout)
        while True:
            while tid not in self.replies:
                left = deadline - time.monotonic()
                if left <= 0:
                    raise SpinelError("no answer from the firmware")
                self.poll(left)
            prop, value = self.replies.pop(tid)
            if about is None or prop in (about, LAST_STATUS):
                break
        if prop == LAST_STATUS:
            status, _ = unpack_uint(value)
            if status:
                raise StatusError(status)
        return prop, value

    def get(self, prop, timeout=None):
        got, value = self.wait(self.send(GET, pack_uint(prop)), timeout, prop)
        if got != prop:
            raise SpinelError(f"asked for property 0x{prop:x}, got 0x{got:x}")
        return value

    def set(self, prop, value):
        """Set and return the value echoed."""
        got, echo = self.wait(self.send(SET, pack_uint(prop) + value), None, prop)
        return echo if got == prop else b""

    def next_event(self, timeout, *props):
        """Next unsolicited update of one of these properties, or None. Others are dropped,
        but an unexpected reset is an error."""
        deadline = self._until(timeout)
        while True:
            while self.events:
                prop, value = self.events.popleft()
                if prop in props:
                    return prop, value
                if _is_reset(prop, value):
                    raise _restarted(value)
            left = deadline - time.monotonic()
            if left <= 0:
                return None
            self.poll(left)

    def reset(self, kind=2, timeout=None):
        """RESET (2: the stack, 1: the chip) and wait for its announcement; returns the status code."""
        self.events.clear()
        tid = self.send(RESET, bytes((kind,)))
        deadline = self._until(timeout or self.timeout)
        while time.monotonic() < deadline:
            if tid in self.replies:
                self.wait(tid)
            while self.events:
                prop, value = self.events.popleft()
                if _is_reset(prop, value):
                    return unpack_uint(value)[0]
            self.poll(0.05)
        raise SpinelError("no reset announcement")


def _is_reset(prop, value):
    return prop == LAST_STATUS and RESET_FIRST <= unpack_uint(value)[0] <= RESET_LAST


def _restarted(value):
    """The VerifyError for the announcement of a restart that nobody asked for."""
    crashed = unpack_uint(value)[0] in CRASHES
    return VerifyError("crashed" if crashed else "restarted", "the firmware "
                       + ("crashed" if crashed else "restarted by itself"))


def open_rcp(target, baud=BAUD, timeout=PATIENCE, wait=0.0):
    """Rcp on a serial device, or on tcp://host:port. port.PortBusy, port.PortError; for TCP SpinelError."""
    if target.startswith("tcp://"):
        try:
            return Rcp(TcpTransport(target[6:].rstrip("/")), timeout)
        except OSError as e:
            raise SpinelError(f"no connection ({type(e).__name__})") from None
    port = serial_port.open_port(target, baud, wait)
    try:
        return Rcp(SerialTransport(port), timeout)
    except BaseException:
        port.close()
        raise


# ---- what an update asks -----------------------------------------------------------------------------

@dataclasses.dataclass(frozen=True)
class Identity:
    ncp_version: str
    hwaddr: bytes = dataclasses.field(repr=False)  # 8 octets; log only the last two

    @property
    def firmware_version(self):
        """0.1.0 from "ESPHAZIGBEEGW/0.1.0; ESP32S3; Dec 26 2026", or None for other firmware. The part in the
        middle names the board: profile.of_version()."""
        name, sep, rest = self.ncp_version.partition("/")
        return rest.split(";")[0] if sep and name == "ESPHAZIGBEEGW" else None


def read_version(rcp, timeout):
    """NCP_VERSION, asked again and again until it is answered. SpinelError after `timeout` seconds; PortFailed
    if the connection failed meanwhile, as the silence then says nothing about the firmware."""
    deadline, broken = time.monotonic() + timeout, None
    while True:
        left = deadline - time.monotonic()
        try:
            return rcp.get(NCP_VERSION, max(0.05, min(0.5, left))).rstrip(b"\0").decode("utf-8", "replace")
        except SpinelError as e:
            broken = e if isinstance(e, PortFailed) else broken
            for prop, value in list(rcp.replies.values()):  # to an earlier request: slow is not silent
                if prop == NCP_VERSION:
                    return value.rstrip(b"\0").decode("utf-8", "replace")
            if time.monotonic() >= deadline:
                raise broken or SpinelError("no answer from the firmware") from None
            time.sleep(0.05)  # a port that fails returns at once


class Incomplete(SpinelError):
    """The firmware told its version, so it is not silent, but not its HWADDR."""


def read_identity(rcp, timeout=5.0):
    """Identity of the running firmware. SpinelError if it is silent, Incomplete if it is not."""
    version = read_version(rcp, timeout)
    try:
        hwaddr = rcp.get(HWADDR)
    except PortFailed:
        raise
    except SpinelError as e:
        raise Incomplete(f"no HWADDR: {e}") from None
    if len(hwaddr) != 8:
        raise Incomplete("bad HWADDR")
    return Identity(version, hwaddr)


def _own_reset(rcp):
    status = rcp.reset()
    if status in CRASHES:
        raise _restarted(pack_uint(status))


def energy_scan(rcp, channel=15, period_ms=50):
    """Receive-only scan of one channel after a RESET of the stack; returns dBm. Leaves the radio off."""
    _own_reset(rcp)
    rcp.set(PHY_ENABLED, b"\x01")
    rcp.set(SCAN_MASK, bytes((channel,)))
    rcp.set(SCAN_PERIOD, struct.pack("<H", period_ms))
    rcp.set(SCAN_STATE, b"\x02")
    dbm = None
    while True:
        event = rcp.next_event(period_ms / 1000 + rcp.timeout, SCAN_RESULT, SCAN_STATE)
        if event is None:
            raise SpinelError("the scan did not finish")
        prop, value = event
        if prop == SCAN_STATE:
            break
        if len(value) >= 2 and value[0] == channel:
            dbm = struct.unpack("b", value[1:2])[0]
    rcp.set(PHY_ENABLED, b"\x00")
    if dbm is None:
        raise SpinelError("the scan has no result")
    return dbm


def verify(rcp, ncp_version, hwaddr=None, *, answer_within=15.0, limit=30.0, requests=100, quiet=5.0,
           channel=15):
    """The test of a firmware that was just started. ncp_version: exactly what it must answer
    (image.Image.ncp_version). hwaddr: 8 octets, None if not known. Returns the Identity, or raises
    VerifyError. Takes about `quiet` + 0.3 seconds. limit: seconds for everything after the first answer;
    longer is "slow", as it may be this computer that is. A single request is given up earlier, after rcp.timeout."""
    rcp.deadline = None
    try:
        version = read_version(rcp, answer_within)
    except SpinelError as e:
        raise VerifyError("port" if isinstance(e, PortFailed) else "no_answer", str(e)) from None
    rcp.events.clear()  # the announcement of the start we caused; every later one is a crash
    kind = "no_answer"
    rcp.deadline = deadline = time.monotonic() + limit

    def in_time():
        if time.monotonic() >= deadline:
            raise SpinelError("the firmware answers too slowly")
    try:
        if version != ncp_version:
            raise VerifyError("wrong_version", "another firmware version answered")
        found = read_identity(rcp)
        if hwaddr is not None and found.hwaddr != hwaddr:
            raise VerifyError("wrong_board", "HWADDR has changed")
        kind = "lost_requests"
        for _ in range(requests):
            if rcp.get(NCP_VERSION).rstrip(b"\0").decode("utf-8", "replace") != ncp_version:
                raise VerifyError(kind, "a request was answered wrongly")
            in_time()
        for event in rcp.events:
            if _is_reset(*event):
                raise _restarted(event[1])
        kind = "scan"
        energy_scan(rcp, channel)
        _own_reset(rcp)
        kind = "restarted"
        rcp.next_event(quiet)
        in_time()
        rcp.get(NCP_VERSION)
    except VerifyError as e:
        raise VerifyError(e.kind, str(e), version) from None
    except SpinelError as e:
        kind = "port" if isinstance(e, PortFailed) else "slow" if time.monotonic() >= deadline else kind
        raise VerifyError(kind, "the firmware answers too slowly" if kind == "slow" else str(e), version) from None
    finally:
        rcp.deadline = None
    return found
