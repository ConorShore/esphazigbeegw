#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""The Spinel requests Ziggurat relies on, made against an RCP with host/tools/spinel_probe.py.

    rcp_check.py PORT [-c CHANNEL]                      the checks; nothing is transmitted
    rcp_check.py PORT -c 15 --listen 30 --pending 1234  then answer as 0x0000 and show frame flags

With --listen the RCP SENDS ACKs for frames addressed to it. Use only a channel you may use.
Property numbers and values as in ziggurat/crates/ziggurat-phy-spinel. See README.md here.
"""
import argparse
import os
import struct
import sys
import time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "tools"))
import spinel_probe as sp  # noqa: E402

FULL = b"\x02"


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    p.add_argument("port", help="serial device (through the bridge: tcp://127.0.0.1:6638)")
    p.add_argument("-b", "--baud", type=int, default=921600)
    p.add_argument("-c", "--channel", type=sp.channel_arg, default=15)
    p.add_argument("--pan", type=lambda s: int(s, 16), default=0x1062)
    p.add_argument("--listen", type=float, metavar="S", help="seconds; transmits ACKs")
    p.add_argument("--pending", action="append", default=[], metavar="HEX",
                   help="short address (4 hex digits) with data pending; repeatable")
    a = p.parse_args(argv)

    rcp = sp.Rcp(sp.open_transport(a.port, a.baud))
    failures, slowest = 0, 0.0

    def check(name, action):
        nonlocal failures, slowest
        start = time.monotonic()
        try:
            detail, ok = action(), True
        except (sp.ProbeError, AssertionError) as e:
            detail, ok = str(e) or "unexpected answer", False
        took = time.monotonic() - start
        slowest = max(slowest, took)
        failures += not ok
        print(f"{'ok  ' if ok else 'FAIL'} {name:44} {took * 1000:7.1f} ms  {detail or ''}")

    def echo(prop, value):
        def action():
            got = rcp.set(prop, value)
            assert got == value, f"echoed {got.hex()}, sent {value.hex()}"
        return action

    def table(prop, value):
        def action():
            got, _ = rcp.wait(rcp.send(sp.SET, sp.pack_uint(prop) + value))
            assert got in (prop, sp.LAST_STATUS), f"answered property 0x{got:x}"
        return action

    def hwaddr():
        value = rcp.get(sp.HWADDR)
        assert len(value) == 8, f"{len(value)} bytes"
        return value.hex(":")

    def energy():
        rcp.set(sp.SCAN_MASK, bytes((a.channel,)))
        rcp.set(sp.SCAN_PERIOD, struct.pack("<H", 100))
        rcp.events.clear()
        got, _ = rcp.wait(rcp.send(sp.SET, sp.pack_uint(sp.SCAN_STATE) + b"\x02"))
        assert got == sp.SCAN_STATE, f"start answered with property 0x{got:x}"
        event = rcp.next_event(0.1 + 2, sp.SCAN_RESULT)
        assert event, "no result within period + 2 s"
        channel, dbm = struct.unpack("<Bb", event[1])
        assert channel == a.channel, f"result for channel {channel}"
        rcp.set(sp.PHY_CHAN, bytes((a.channel,)))
        return f"{dbm} dBm"

    check("startup: HWADDR", hwaddr)
    check("RESET stack announces itself (2 s)",
          lambda: sp.STATUS[rcp.reset(kind=2, timeout=2.0)])
    check("PHY_ENABLED", echo(sp.PHY_ENABLED, b"\x01"))
    check("PHY_CHAN", echo(sp.PHY_CHAN, bytes((a.channel,))))
    check("PROMISCUOUS off", echo(sp.PROMISCUOUS, b"\x00"))
    check("LADDR", echo(sp.LADDR, rcp_ext := bytes.fromhex("0200000000000001")))
    check("SADDR 0x0000", echo(sp.SADDR, b"\x00\x00"))
    check("PANID", echo(sp.PANID, struct.pack("<H", a.pan)))
    check("RX_ON_WHEN_IDLE", echo(sp.RX_ON_IDLE, b"\x01"))
    check("RAW_STREAM", echo(sp.RAW_STREAM, b"\x01"))
    check("SRC_MATCH_ENABLED", echo(sp.SRC_MATCH_ENABLED, b"\x01"))
    shorts = b"".join(struct.pack("<H", 0x1000 + i) for i in range(32))
    check("SRC_MATCH_SHORT replace, 32 entries", table(sp.SRC_MATCH_SHORT, shorts))
    check("SRC_MATCH_EXT replace, 32 entries",
          table(sp.SRC_MATCH_EXT, b"".join(rcp_ext[:7] + bytes((i,)) for i in range(32))))
    check("SRC_MATCH_SHORT replace with empty list", table(sp.SRC_MATCH_SHORT, b""))
    check("SRC_MATCH_EXT replace with empty list", table(sp.SRC_MATCH_EXT, b""))
    check("PHY_TX_POWER 8 dBm (Ziggurat's default)", echo(sp.PHY_TX_POWER, b"\x08"))
    check("energy scan, one channel", energy)
    check("PROMISCUOUS full, then off",
          lambda: (echo(sp.PROMISCUOUS, FULL)(), echo(sp.PROMISCUOUS, b"\x00")()) and None)
    print(f"{failures} failed, slowest {slowest * 1000:.0f} ms (Ziggurat's limit: 2000 ms)")

    if a.listen:
        pending = b"".join(struct.pack("<H", int(x, 16)) for x in a.pending)
        rcp.set(sp.SRC_MATCH_SHORT, pending)
        rcp.events.clear()
        print(f"listening {a.listen:g} s on channel {a.channel}, PAN {a.pan:04x}, as 0000")
        end = time.monotonic() + a.listen
        while time.monotonic() < end:
            event = rcp.next_event(max(0.0, end - time.monotonic()), sp.STREAM_RAW)
            if event:
                f = sp.RxFrame(event[1])
                fp = "ACKED_FP" if f.flags & sp.FLAG_ACKED_FP else "        "
                print(f"flags {f.flags:04x} {fp} rssi {f.rssi} lqi {f.lqi} t {f.timestamp} "
                      f"{f.psdu.hex()}", flush=True)

    rcp.reset()
    rcp.transport.close()
    return 1 if failures else 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except sp.ProbeError as e:
        sys.exit(f"rcp_check: {e}")
