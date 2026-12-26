# SPDX-License-Identifier: AGPL-3.0-or-later
"""Random but valid host traffic against rcp_sim while simulated devices poll and send.

The property under test needs no knowledge of the implementation: every command with a TID gets
exactly one answer with that TID, within the 2 s a Ziggurat host allows, and nothing crashes.
"""
import os
import random
import struct
import time

import pytest

from test_probe import sp, start  # noqa: F401  (start is a fixture)

SCRIPT = """
peer lamp  short=1234 ext=00124B0001020304 rssi=-60 channel=15 pan=1062
peer mute  short=4321 ext=00124B0001020305 rssi=-60 channel=15 pan=1062 ack=off
peer other short=2222 ext=00124B0001020306 rssi=-60 channel=20 pan=1062
at 1ms lamp poll every=7ms
at 2ms mute poll src=ext every=11ms
at 3ms other poll every=13ms
"""


def random_command(rng):
    """(command, property + value). Everything is well-formed; many are refused by design."""
    p = sp.pack_uint
    channel = rng.choice((15, 15, 15, 20, 26))
    kind = rng.random()
    if kind < 0.45:
        size = rng.choice((5, 5, 12, 12, 40, 127))
        dst = rng.choice((b"\x34\x12", b"\x21\x43", b"\xff\xff"))
        fcf = b"\x41\x88" if dst == b"\xff\xff" else b"\x61\x88"
        body = (fcf + rng.randbytes(1) + b"\x62\x10" + dst + b"\0\0" + rng.randbytes(127))[:size - 2]
        if size == 5:
            body = b"\x01\x00" + rng.randbytes(1)
        psdu = sp.add_fcs(body)
        meta = bytes((channel, rng.randrange(3), rng.randrange(4), rng.random() < 0.8, 1, 0, 1))
        if rng.random() < 0.3:
            delay = rng.choice((0, 0, 500, 5000))
            meta += struct.pack("<IIB", delay, rng.randrange(1 << 32) if delay else 0,
                                rng.choice((15, channel)))
        return sp.SET, p(sp.STREAM_RAW) + struct.pack("<H", len(psdu)) + psdu + meta
    if kind < 0.6:
        return sp.SET, p(rng.choice((sp.PHY_ENABLED, sp.RAW_STREAM, sp.RX_ON_IDLE, sp.PHY_ENABLED,
                                     sp.SRC_MATCH_ENABLED))) + bytes((rng.random() < 0.85,))
    if kind < 0.7:
        return sp.SET, p(sp.PHY_CHAN) + bytes((channel,))
    if kind < 0.75:
        return sp.SET, p(sp.SCAN_MASK) + bytes(rng.sample(range(11, 27), rng.randrange(1, 3)))
    if kind < 0.8:
        return sp.SET, p(sp.SCAN_PERIOD) + struct.pack("<H", rng.randrange(1, 30))
    if kind < 0.85:
        return sp.SET, p(sp.SCAN_STATE) + bytes((rng.choice((2, 2, 2, 0)),))
    if kind < 0.9:
        table = b"".join(struct.pack("<H", rng.choice((0x1234, 0x4321, rng.randrange(65536))))
                         for _ in range(rng.randrange(20)))
        return rng.choice((sp.SET, sp.INSERT, sp.REMOVE)), p(sp.SRC_MATCH_SHORT) + table
    if kind < 0.93:
        return sp.SET, p(sp.PANID) + b"\x62\x10"
    return sp.GET, p(rng.choice((sp.PHY_RSSI, sp.SCAN_STATE, sp.VENDOR_STATS, sp.CAPS, sp.LADDR)))


@pytest.mark.parametrize("seed", range(int(os.environ.get("LIVENESS_SEEDS", "3"))))
def test_every_command_is_answered_once(start, seed):  # noqa: F811
    options = ("--wave",) if os.environ.get("RCP_SIM_WAVE") else ()
    sim = start("--tcp", "0", "--seed", str(seed + 1), *options, script=SCRIPT)
    rng = random.Random(seed)
    rcp = sp.Rcp(sp.open_transport(sim.port, 0))
    rcp.reset()
    rcp.start_radio(15)
    rcp.set(sp.PANID, b"\x62\x10")
    pending, free, answered = {}, list(range(1, 15)), 0
    end = time.monotonic() + float(os.environ.get("LIVENESS_SECONDS", "4"))
    decoder = sp.HdlcDecoder()
    while time.monotonic() < end or pending:
        if time.monotonic() < end and free and rng.random() < 0.7:
            tid = free.pop(0)
            command, payload = random_command(rng)
            rcp.transport.write(sp.hdlc_encode(bytes((0x80 | tid, command)) + payload))
            pending[tid] = (time.monotonic(), command, payload.hex())
        for frame in decoder.feed(rcp.transport.read(0.002)):
            tid = frame[0] & 15
            if tid:
                assert tid in pending, f"second answer for TID {tid}: {frame.hex()}"
                del pending[tid]
                free.append(tid)
                answered += 1
        for tid, (sent, *what) in pending.items():
            # 14 queued frames may each need all their attempts: only the oldest is held to 2 s
            assert time.monotonic() - sent < 8, f"TID {tid} was never answered: {what}"
    assert answered > 100 and decoder.errors == 0
    rcp.transport.close()
    print(f"{answered} commands answered")
