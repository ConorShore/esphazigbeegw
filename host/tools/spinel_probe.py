#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Talk to an 802.15.4 RCP (Spinel over HDLC-lite) without a Zigbee stack.

PORT is a serial device or tcp://host:port. Examples:

    spinel_probe.py PORT info
    spinel_probe.py PORT scan --channels 11-26 --period 200
    spinel_probe.py PORT sniff -c 15 -w - | wireshark -k -i -
    spinel_probe.py PORT beacon -c 11-26
    spinel_probe.py PORT soak -t 60

"send" and "beacon" transmit. Do that only on a channel you may use.

Serial lines: DTR and RTS drive the reset circuit of the Waveshare board; DTR off with RTS on holds
it in reset. This tool never sequences them: both stay asserted, as the operating system sets them
when it opens the port, and are left asserted on exit. Opening the port may still reset the board,
hence --settle.
"""
import argparse
import collections
import os
import random
import select
import socket
import struct
import sys
import time

# Spinel numbers, see firmware/components/spinel/include/spinel_proto.h
NOOP, RESET, GET, SET, INSERT, REMOVE, IS = range(7)
LAST_STATUS, PROTOCOL_VERSION, NCP_VERSION, INTERFACE_TYPE = 0, 1, 2, 3
CAPS, HWADDR = 0x05, 0x08
PHY_ENABLED, PHY_CHAN, PHY_CCA, PHY_TX_POWER, PHY_RSSI, PHY_SENS = 0x20, 0x21, 0x24, 0x25, 0x26, 0x27
SCAN_STATE, SCAN_MASK, SCAN_PERIOD, SCAN_RESULT = 0x30, 0x31, 0x32, 0x39
LADDR, SADDR, PANID, RAW_STREAM, PROMISCUOUS, RX_ON_IDLE = 0x34, 0x35, 0x36, 0x37, 0x38, 0x3B
STREAM_DEBUG, STREAM_RAW, API_VERSION, MIN_HOST_API = 0x70, 0x71, 0xB0, 0xB1
SRC_MATCH_ENABLED, SRC_MATCH_SHORT, SRC_MATCH_EXT, VENDOR_STATS = 0x1303, 0x1304, 0x1305, 0x3CF0

STATUS = {0: "OK", 1: "FAILURE", 2: "UNIMPLEMENTED", 3: "INVALID_ARGUMENT", 4: "INVALID_STATE",
          5: "INVALID_COMMAND", 6: "INVALID_INTERFACE", 7: "INTERNAL_ERROR", 9: "PARSE_ERROR",
          11: "NOMEM", 12: "BUSY", 13: "PROP_NOT_FOUND", 14: "DROPPED", 17: "NO_ACK",
          18: "CCA_FAILURE", 20: "ITEM_NOT_FOUND", 112: "RESET_POWER_ON", 113: "RESET_EXTERNAL",
          114: "RESET_SOFTWARE", 115: "RESET_FAULT", 116: "RESET_CRASH", 117: "RESET_ASSERT",
          118: "RESET_OTHER", 119: "RESET_UNKNOWN", 120: "RESET_WATCHDOG"}
RADIO_STATS = ("rx_good rx_bad_fcs rx_filtered rx_dropped ack_sent ack_late ack_suppressed "
               "ack_slack_min_us tx_attempts tx_ok tx_no_ack tx_cca_failure cca_busy rx_overruns "
               "block_cycles_max").split()
RCP_STATS = ("hdlc_frames hdlc_errors commands rx_sent rx_dropped replies_lost tx_accepted "
             "tx_rejected").split()
FLAG_ACKED_FP = 0x0010
LINKTYPE_IEEE802_15_4_WITHFCS = 195


class ProbeError(Exception):
    pass


class SpinelError(ProbeError):
    def __init__(self, status):
        self.status = status
        super().__init__(f"RCP answered {STATUS.get(status, status)}")


# ---- framing ---------------------------------------------------------------------------------

def crc16(data, crc):
    for octet in data:
        crc ^= octet
        for _ in range(8):
            crc = (crc >> 1) ^ 0x8408 if crc & 1 else crc >> 1
    return crc


def add_fcs(psdu):
    """802.15.4 FCS."""
    return psdu + struct.pack("<H", crc16(psdu, 0))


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
    raise ProbeError("bad packed integer")


# ---- transports ------------------------------------------------------------------------------

class TcpTransport:
    may_reset = False

    def __init__(self, address):
        host, sep, port = address.rpartition(":")
        if not sep or not port.isdigit():
            raise ProbeError("expected tcp://host:port")
        self.sock = socket.create_connection((host.strip("[]"), int(port)), timeout=5)
        self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)

    def read(self, timeout):
        if not select.select([self.sock], [], [], timeout)[0]:
            return b""
        data = self.sock.recv(65536)
        if not data:
            raise ProbeError("connection closed by the RCP")
        return data

    def write(self, data):
        self.sock.sendall(data)

    def close(self):
        self.sock.close()


class SerialTransport:
    may_reset = True

    def __init__(self, path, baud):
        try:
            import serial
        except ImportError:
            raise ProbeError("pyserial is missing: pip install -r host/tools/requirements.txt") from None
        # No rtscts/dsrdtr, and dtr/rts are not mentioned at all: pyserial then asserts both.
        self.port = serial.Serial(path, baud, timeout=0, write_timeout=5, rtscts=False,
                                  dsrdtr=False, xonxoff=False)
        try:  # keep the lines as they are when the port is closed
            import termios
            attr = termios.tcgetattr(self.port.fd)
            attr[2] &= ~termios.HUPCL
            termios.tcsetattr(self.port.fd, termios.TCSANOW, attr)
        except (ImportError, OSError, termios.error):
            pass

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


def open_transport(port, baud):
    try:
        if port.startswith("tcp://"):
            return TcpTransport(port[6:].rstrip("/"))
        return SerialTransport(port, baud)
    except OSError as e:  # includes serial.SerialException
        raise ProbeError(f"{port}: {e}") from e


# ---- Spinel ------------------------------------------------------------------------------------

class RxFrame:
    """Value of a STREAM_RAW indication."""

    def __init__(self, value):
        try:
            n, = struct.unpack_from("<H", value)
            self.psdu = value[2:2 + n]
            self.rssi, _, self.flags = struct.unpack_from("<bbH", value, 2 + n)
            self.channel, self.lqi, self.timestamp = struct.unpack_from("<BBQ", value, 8 + n)
        except struct.error:
            raise ProbeError(f"malformed received frame: {value.hex()}") from None


class Rcp:
    def __init__(self, transport, timeout=2.0):
        self.transport = transport
        self.timeout = timeout
        self.decoder = HdlcDecoder()
        self.tid = 0
        self.replies = {}                    # TID -> (property, value)
        self.events = collections.deque()    # unsolicited (property, value)
        self.transport.write(b"\x7e")        # end whatever was on the line

    def poll(self, timeout):
        """Read once, sort what arrives. Debug text goes to stderr."""
        for frame in self.decoder.feed(self.transport.read(timeout)):
            if len(frame) < 3 or frame[0] & 0xF0 != 0x80 or frame[1] != IS:
                continue
            prop, value = unpack_uint(frame[2:])
            if frame[0] & 0x0F:
                self.replies[frame[0] & 0x0F] = (prop, value)
            elif prop == STREAM_DEBUG:
                print("RCP:", value.rstrip(b"\0").decode("utf-8", "replace"), file=sys.stderr)
            else:
                self.events.append((prop, value))

    def send(self, command, payload=b""):
        """Send a command and return its TID, 1 to 14 in turn."""
        self.tid = self.tid % 14 + 1
        self.replies.pop(self.tid, None)
        self.transport.write(hdlc_encode(bytes((0x80 | self.tid, command)) + payload))
        return self.tid

    def wait(self, tid, timeout=None):
        """Value of the reply. LAST_STATUS other than OK raises SpinelError."""
        deadline = time.monotonic() + (timeout or self.timeout)
        while tid not in self.replies:
            left = deadline - time.monotonic()
            if left <= 0:
                raise ProbeError("no answer from the RCP")
            self.poll(left)
        prop, value = self.replies.pop(tid)
        if prop == LAST_STATUS:
            status, _ = unpack_uint(value)
            if status:
                raise SpinelError(status)
        return prop, value

    def get(self, prop):
        got, value = self.wait(self.send(GET, pack_uint(prop)))
        if got != prop:
            raise ProbeError(f"asked for property 0x{prop:x}, got 0x{got:x}")
        return value

    def set(self, prop, value):
        """Set and return the value echoed (empty for the address tables)."""
        got, echo = self.wait(self.send(SET, pack_uint(prop) + value))
        return echo if got == prop else b""

    def next_event(self, timeout, *props):
        """Next unsolicited update of one of these properties, or None. Others are dropped,
        but an unexpected reset is an error."""
        deadline = time.monotonic() + timeout
        while True:
            while self.events:
                prop, value = self.events.popleft()
                if prop in props:
                    return prop, value
                if prop == LAST_STATUS and 112 <= unpack_uint(value)[0] <= 120:
                    raise ProbeError(f"the RCP restarted: {STATUS[unpack_uint(value)[0]]}")
            left = deadline - time.monotonic()
            if left <= 0:
                return None
            self.poll(left)

    def reset(self, kind=2, timeout=5.0):
        """RESET and wait for its announcement; returns the status code."""
        self.events.clear()
        tid = self.send(RESET, bytes((kind,)))
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if tid in self.replies:
                self.wait(tid)
            found = self.reset_seen()
            if found:
                return found
            self.poll(0.05)
        raise ProbeError("no reset announcement")

    def reset_seen(self):
        while self.events:
            prop, value = self.events.popleft()
            if prop == LAST_STATUS and 112 <= unpack_uint(value)[0] <= 120:
                return unpack_uint(value)[0]
        return None

    def start_radio(self, channel, promiscuous=False):
        self.set(PHY_ENABLED, b"\x01")
        self.set(PHY_CHAN, bytes((channel,)))
        self.set(PROMISCUOUS, b"\x02" if promiscuous else b"\x00")
        self.set(RX_ON_IDLE, b"\x01")
        self.set(RAW_STREAM, b"\x01")

    def stop_radio(self):
        self.set(PROMISCUOUS, b"\x00")
        self.set(PHY_ENABLED, b"\x00")
        self.set(RAW_STREAM, b"\x00")

    def transmit(self, psdu, channel, csma=True, backoffs=4, retries=3):
        """Send a PSDU that includes its FCS. Returns (status, reply after the status)."""
        value = (struct.pack("<H", len(psdu)) + psdu +
                 bytes((channel, backoffs, retries, csma, True, False, True)))
        prop, reply = self.wait_raw(self.send(SET, pack_uint(STREAM_RAW) + value))
        if prop != LAST_STATUS:
            raise ProbeError(f"unexpected answer to a transmit: 0x{prop:x}")
        return unpack_uint(reply)

    def wait_raw(self, tid):
        deadline = time.monotonic() + self.timeout
        while tid not in self.replies:
            left = deadline - time.monotonic()
            if left <= 0:
                raise ProbeError("no transmit result from the RCP")
            self.poll(left)
        return self.replies.pop(tid)

    def stats(self):
        """Our vendor property: {name: count}, or None if the RCP does not have it."""
        try:
            value = self.get(VENDOR_STATS)
        except SpinelError:
            return None
        n_radio, n_rcp = value[0], value[1]
        words = struct.unpack_from(f"<{n_radio + n_rcp}I", value, 2)
        out = dict(zip(RADIO_STATS, words[:n_radio]))
        out.update({"spinel." + k: v for k, v in zip(RCP_STATS, words[n_radio:])})
        out["ack_slack_min_us"] = struct.unpack("<i", struct.pack("<I", out["ack_slack_min_us"]))[0]
        return out


# ---- 802.15.4 ------------------------------------------------------------------------------------

def beacon_request(seq):
    return add_fcs(bytes((0x03, 0x08, seq, 0xFF, 0xFF, 0xFF, 0xFF, 0x07)))


def describe_beacon(frame):
    """One line about a beacon with a 16-bit or 64-bit source, or None for other frames."""
    p = frame.psdu[:-2]
    if len(p) < 9 or p[0] & 7 != 0:
        return None
    pan, = struct.unpack_from("<H", p, 3)
    mode = p[1] >> 6
    size = {2: 2, 3: 8}.get(mode)
    if size is None or len(p) < 5 + size + 4:
        return None
    source = p[5:5 + size][::-1].hex()
    at = 5 + size
    superframe, = struct.unpack_from("<H", p, at)
    gts = p[at + 2]
    at += 3 + (1 + 3 * (gts & 7) if gts & 7 else 0)
    if len(p) <= at:
        return None
    at += 1 + 2 * (p[at] & 7) + 8 * (p[at] >> 4 & 7)
    text = (f"ch {frame.channel}  pan 0x{pan:04x}  from 0x{source}  rssi {frame.rssi}  "
            f"lqi {frame.lqi}  joining {'open' if superframe & 0x8000 else 'closed'}")
    payload = p[at:]
    if len(payload) >= 15 and payload[0] == 0:
        text += (f"  zigbee profile {payload[1] & 15}  extended pan 0x{payload[3:11][::-1].hex()}"
                 f"  update id {payload[14]}")
    return text


def pcap_header():
    return struct.pack("<IHHiIII", 0xA1B2C3D4, 2, 4, 0, 0, 127, LINKTYPE_IEEE802_15_4_WITHFCS)


def pcap_record(time_us, psdu):
    return struct.pack("<IIII", time_us // 1000000, time_us % 1000000, len(psdu), len(psdu)) + psdu


# ---- commands --------------------------------------------------------------------------------------

def cmd_reset(rcp, args):
    print(STATUS[rcp.reset(1 if args.platform else 2)])


def cmd_info(rcp, _args):
    major, rest = unpack_uint(rcp.get(PROTOCOL_VERSION))
    print(f"protocol       {major}.{unpack_uint(rest)[0]}")
    print(f"version        {rcp.get(NCP_VERSION).rstrip(bytes(1)).decode('utf-8', 'replace')}")
    print(f"interface type {unpack_uint(rcp.get(INTERFACE_TYPE))[0]}")
    for name, prop in (("RCP API", API_VERSION), ("min host API", MIN_HOST_API)):
        print(f"{name:14} {unpack_uint(rcp.get(prop))[0]}")
    caps, rest = [], rcp.get(CAPS)
    while rest:
        cap, rest = unpack_uint(rest)
        caps.append(str(cap))
    print(f"capabilities   {' '.join(caps)}")
    print(f"EUI-64         {rcp.get(HWADDR).hex(':')}")
    print(f"PHY            {'on' if rcp.get(PHY_ENABLED)[0] else 'off'}, "
          f"channel {rcp.get(PHY_CHAN)[0]}")
    for name, prop in (("tx power", PHY_TX_POWER), ("sensitivity", PHY_SENS),
                       ("CCA threshold", PHY_CCA), ("RSSI now", PHY_RSSI)):
        dbm = int.from_bytes(rcp.get(prop), signed=True)
        print(f"{name:14} {f'{dbm} dBm' if dbm != -128 else 'not available'}")


def cmd_channel(rcp, args):
    if args.channel is not None:
        rcp.set(PHY_CHAN, bytes((args.channel,)))
    print(rcp.get(PHY_CHAN)[0])


def cmd_stats(rcp, _args):
    stats = rcp.stats()
    if stats is None:
        raise ProbeError("this RCP has no statistics property")
    for name, value in stats.items():
        print(f"{name:22} {value}")


def cmd_scan(rcp, args):
    rcp.reset()
    rcp.set(PHY_ENABLED, b"\x01")
    rcp.set(SCAN_MASK, bytes(args.channels))
    rcp.set(SCAN_PERIOD, struct.pack("<H", args.period))
    rcp.set(SCAN_STATE, b"\x02")
    wanted = set(args.channels)
    while True:
        event = rcp.next_event(args.period / 1000 + 2, SCAN_RESULT, SCAN_STATE)
        if event is None:
            raise ProbeError("the scan did not finish")
        prop, value = event
        if prop == SCAN_STATE:
            break
        dbm = struct.unpack("b", value[1:2])[0]
        print(f"ch {value[0]}  {dbm:4d} dBm  {'#' * max(0, (dbm + 110) // 2)}", flush=True)
        wanted.discard(value[0])
    rcp.set(PHY_ENABLED, b"\x00")
    if wanted:
        raise ProbeError(f"no result for {sorted(wanted)}")


def cmd_sniff(rcp, args):
    out = None
    if args.write == "-":
        out = os.fdopen(os.dup(sys.stdout.fileno()), "wb")
    elif args.write:
        out = open(args.write, "wb")  # noqa: SIM115  closed below
    count, offset = 0, None
    end = time.monotonic() + args.time if args.time else None
    try:
        if out:
            out.write(pcap_header())
            out.flush()
        rcp.reset()
        rcp.start_radio(args.channel, promiscuous=True)
        print(f"listening on channel {args.channel}", file=sys.stderr, flush=True)
        while (not args.count or count < args.count) and (not end or time.monotonic() < end):
            wait = min(1.0, max(0.0, end - time.monotonic())) if end else 1.0
            event = rcp.next_event(wait, STREAM_RAW)
            if event is None:
                continue
            frame = RxFrame(event[1])
            count += 1
            if offset is None:  # radio clock -> wall clock
                offset = time.time_ns() // 1000 - frame.timestamp
            if out:
                out.write(pcap_record(offset + frame.timestamp, frame.psdu))
                out.flush()
            if args.write != "-":
                print(f"{frame.timestamp / 1e6:12.6f}  {frame.rssi:4d} dBm  lqi {frame.lqi:3d}  "
                      f"{frame.psdu.hex()}", flush=True)
        rcp.stop_radio()
    except KeyboardInterrupt:
        rcp.stop_radio()
    except BrokenPipeError:  # Wireshark was closed
        rcp.stop_radio()
        out = None
    finally:
        if out:
            out.close()
        print(f"{count} frames, {rcp.decoder.errors} damaged on the serial link", file=sys.stderr)


def cmd_send(rcp, args):
    psdu = args.psdu if args.fcs_included else add_fcs(args.psdu)
    if not 5 <= len(psdu) <= 127:
        raise ProbeError(f"a frame has 5 to 127 octets including the FCS, not {len(psdu)}")
    rcp.reset()
    rcp.start_radio(args.channel)
    status, rest = rcp.transmit(psdu, args.channel, not args.no_csma, args.backoffs, args.retries)
    text = STATUS.get(status, str(status))
    if status == 0 and len(rest) > 2:
        ack = RxFrame(rest[2:])
        if ack.psdu:
            text += f", acknowledged, pending {rest[0]}, rssi {ack.rssi} dBm, lqi {ack.lqi}"
    print(text)
    rcp.stop_radio()
    return 0 if status == 0 else 1


def cmd_beacon(rcp, args):
    rcp.reset()
    rcp.start_radio(args.channels[0])
    seen = set()
    for channel in args.channels:
        rcp.set(PHY_CHAN, bytes((channel,)))
        status, _ = rcp.transmit(beacon_request(random.randrange(256)), channel)
        if status:
            print(f"ch {channel}: beacon request not sent, {STATUS.get(status, status)}")
        end = time.monotonic() + args.wait
        while time.monotonic() < end:
            event = rcp.next_event(max(0.0, end - time.monotonic()), STREAM_RAW)
            if event is None:
                break
            frame = RxFrame(event[1])
            text = describe_beacon(frame)
            key = (frame.channel, frame.psdu[3:5], frame.psdu[5:7])
            if text and key not in seen:
                seen.add(key)
                print(text, flush=True)
    rcp.stop_radio()
    print(f"{len(seen)} networks or routers", file=sys.stderr)


def cmd_soak(rcp, args):
    """Commands whose answers are fully known, several at a time, with random contents. The radio
    stays off. SET LADDR echoes 8 random octets; a source match table is 256 octets one way;
    the version string is the bulk of the other way."""
    rcp.reset()
    rng = random.Random(args.seed)
    version = rcp.get(NCP_VERSION)
    before = rcp.stats()
    pending = collections.OrderedDict()  # TID -> (expected property, value, time sent)
    latencies, lost, wrong, sent, octets = [], 0, 0, 0, 0
    start = time.monotonic()
    end = start + args.time
    while True:
        now = time.monotonic()
        if now >= end and not pending:
            break
        while now < end and len(pending) < args.window:
            kind = rng.randrange(4)
            if rcp.tid % 14 + 1 in pending:
                break
            if kind == 0:
                payload = pack_uint(SRC_MATCH_EXT) + rng.randbytes(256)
                expected = (LAST_STATUS, b"\x00")
            elif kind == 1:
                payload, expected = pack_uint(NCP_VERSION), (NCP_VERSION, version)
            else:
                special = bytes(rng.choice(b"\x7e\x7d\x11\x13\xf8\x00\xff") for _ in range(8))
                value = special if kind == 2 else rng.randbytes(8)
                payload, expected = pack_uint(LADDR) + value, (LADDR, value)
            tid = rcp.send(GET if kind == 1 else SET, payload)
            pending[tid] = (*expected, time.monotonic())
            sent += 1
            octets += len(payload) + len(expected[1])
        rcp.poll(0.02)
        now = time.monotonic()
        for tid in list(pending):
            prop, value, t = pending[tid]
            if tid in rcp.replies:
                wrong += rcp.replies.pop(tid) != (prop, value)
                latencies.append(now - t)
                del pending[tid]
            elif now - t > rcp.timeout:
                lost += 1
                del pending[tid]
    elapsed = time.monotonic() - start
    restarts = 1 if rcp.reset_seen() else 0
    after = rcp.stats()
    rcp_errors = after["spinel.hdlc_errors"] - before["spinel.hdlc_errors"] if before and after else 0
    lost_replies = after["spinel.replies_lost"] - before["spinel.replies_lost"] if before and after else 0
    rcp.reset()
    latencies.sort()
    print(f"{sent} commands in {elapsed:.1f} s, {sent / elapsed:.0f}/s, "
          f"{octets / elapsed / 1000:.1f} kB/s of payload")
    if latencies:
        at = lambda q: latencies[min(len(latencies) - 1, int(q * len(latencies)))] * 1000
        print(f"latency ms: median {at(0.5):.2f}, 99 % {at(0.99):.2f}, max {latencies[-1] * 1000:.2f}")
    print(f"lost {lost}, wrong {wrong}, restarts {restarts}; damaged frames: {rcp.decoder.errors} "
          f"from the RCP, {rcp_errors} to the RCP; replies the RCP could not send: {lost_replies}")
    return 1 if lost or wrong or restarts or rcp.decoder.errors or rcp_errors or not latencies else 0


# ---- command line ------------------------------------------------------------------------------------

def channel_arg(text):
    value = int(text)
    if not 11 <= value <= 26:
        raise argparse.ArgumentTypeError("channels are 11 to 26")
    return value


def channels_arg(text):
    out = []
    for part in text.split(","):
        first, _, last = part.partition("-")
        out += range(channel_arg(first), channel_arg(last or first) + 1)
    if not out:
        raise argparse.ArgumentTypeError("no channel")
    return sorted(set(out))


def positive(text):
    value = float(text)
    if value <= 0:
        raise argparse.ArgumentTypeError("must be above 0")
    return value


def parse_args(argv):
    top = argparse.ArgumentParser(description=__doc__,
                                  formatter_class=argparse.RawDescriptionHelpFormatter)
    top.add_argument("port", help="serial device or tcp://host:port")
    top.add_argument("-b", "--baud", type=int, default=921600, help="default 921600")
    top.add_argument("--settle", type=float, default=1.5, metavar="S",
                     help="longest wait for a board that resets when its port is opened (default "
                          "1.5; serial only; 0 = none)")
    top.add_argument("--timeout", type=positive, default=2.0, metavar="S",
                     help="for each answer (default 2)")
    sub = top.add_subparsers(dest="command", required=True)

    p = sub.add_parser("reset", help="reset the stack")
    p.add_argument("--platform", action="store_true", help="restart the whole chip")
    p.set_defaults(run=cmd_reset)
    sub.add_parser("info", help="versions, capabilities, radio state").set_defaults(run=cmd_info)
    p = sub.add_parser("channel", help="show or set the channel")
    p.add_argument("channel", nargs="?", type=channel_arg)
    p.set_defaults(run=cmd_channel)
    sub.add_parser("stats", help="counters of this project's firmware").set_defaults(run=cmd_stats)
    p = sub.add_parser("scan", help="energy per channel")
    p.add_argument("-c", "--channels", type=channels_arg, default=list(range(11, 27)),
                   help="such as 11-26 or 11,15,20 (default all)")
    p.add_argument("-p", "--period", type=int, default=100, help="ms per channel (default 100)")
    p.set_defaults(run=cmd_scan)
    p = sub.add_parser("sniff", help="receive everything on a channel")
    p.add_argument("-c", "--channel", type=channel_arg, required=True)
    p.add_argument("-w", "--write", metavar="FILE", help="pcap for Wireshark; - = stdout")
    p.add_argument("-n", "--count", type=int, help="stop after so many frames")
    p.add_argument("-t", "--time", type=positive, help="stop after so many seconds")
    p.set_defaults(run=cmd_sniff)
    p = sub.add_parser("send", help="TRANSMIT one frame")
    p.add_argument("-c", "--channel", type=channel_arg, required=True)
    p.add_argument("psdu", type=bytes.fromhex, help="MAC frame in hexadecimal, without FCS")
    p.add_argument("--fcs-included", action="store_true", help="the last two octets are the FCS")
    p.add_argument("--no-csma", action="store_true")
    p.add_argument("--backoffs", type=int, default=4, choices=range(6))
    p.add_argument("--retries", type=int, default=3, choices=range(8))
    p.set_defaults(run=cmd_send)
    p = sub.add_parser("beacon", help="TRANSMIT beacon requests, list the answers")
    p.add_argument("-c", "--channels", type=channels_arg, required=True)
    p.add_argument("--wait", type=positive, default=0.5, metavar="S", help="per channel")
    p.set_defaults(run=cmd_beacon)
    p = sub.add_parser("soak", help="load test of the serial link; resets the RCP")
    p.add_argument("-t", "--time", type=positive, default=10.0, help="seconds (default 10)")
    p.add_argument("-w", "--window", type=int, default=8, choices=range(1, 15),
                   help="commands under way at once (default 8)")
    p.add_argument("--seed", type=int, default=1)
    p.set_defaults(run=cmd_soak)
    return top.parse_args(argv)


def settle(rcp, seconds):
    """Opening a serial port may have reset the board. Ask until it answers."""
    end = time.monotonic() + seconds
    while True:
        try:
            rcp.wait(rcp.send(NOOP), 0.2)
            break
        except ProbeError:
            if time.monotonic() >= end:
                break  # the command itself will report the problem
    rcp.events.clear()
    rcp.decoder.errors = 0  # boot messages are not damage


def main(argv=None):
    args = parse_args(argv)
    if args.command == "scan" and not 1 <= args.period <= 65535:
        print("spinel_probe: the period is 1 to 65535 ms", file=sys.stderr)
        return 2
    transport = None
    try:
        transport = open_transport(args.port, args.baud)
        rcp = Rcp(transport, args.timeout)
        if transport.may_reset:
            settle(rcp, args.settle)
        return args.run(rcp, args) or 0
    except (ProbeError, OSError) as e:  # OSError: link lost, unplugged, or output not writable
        print(f"spinel_probe: {e}", file=sys.stderr)
        return 1
    except KeyboardInterrupt:
        return 130
    finally:
        if transport:
            transport.close()


if __name__ == "__main__":
    sys.exit(main())
