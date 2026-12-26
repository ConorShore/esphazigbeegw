# SPDX-License-Identifier: AGPL-3.0-or-later
"""xp_analyze.py against synthetic tap files whose events are known."""
import math
import os
import random
import struct
import sys

import pytest

sys.path.insert(0, os.path.dirname(__file__))
import xp_analyze as xp  # noqa: E402
from spinel_probe import RxFrame, add_fcs, hdlc_encode, pack_uint  # noqa: E402

PLUG, PLUG_EUI = 0x1A2B, 0x00124B0011223344
ARMS = "0:7:0,0:7:0,0:7:0,-30:7:0,-10:7:0,10:7:0,30:7:0,100:7:0,0:5:0,0:3:0,0:7:1,0:7:2"
XP = f"XP mode=1 trim=0 arms={ARMS} ver=test-1"


def psdu(seq, counter, src=PLUG, ack=True, payload=b"payload!"):
    """802.15.4 data frame with a secured Zigbee NWK frame (extended nonce) inside."""
    mac = struct.pack("<HBHHH", 0x8841 | 0x20 * ack, seq, 0x1A62, 0x0000, src)
    nwk = struct.pack("<HHHBB", 0x0248, 0x0000, src, 30, counter & 0xFF)
    aux = struct.pack("<BIQB", 0x28, counter, PLUG_EUI, 0)
    return add_fcs(mac + nwk + aux + payload)


def spinel(prop, value):
    return hdlc_encode(b"\x80\x06" + pack_uint(prop) + value)


class Builder:
    """Writes the tap as the firmware does: one n for all kinds, 32-bit t in the records."""

    def __init__(self, n=0, t=1_000_000):
        self.out, self.n, self.t = bytearray(), n, t

    def text(self, line):
        self.out += spinel(0x70, line.encode() + b"\0")

    def record(self, kind, t, fields, drop=False):
        if not drop:
            self.text(f"{kind} n={self.n & 0xFFFF} t={t & 0xFFFFFFFF} {fields}")
        self.n += 1

    def raw(self, frame, end):
        self.out += spinel(0x71, struct.pack("<H", len(frame)) + frame + struct.pack(
            "<bbHHBBQHBHBI", -50, -128, 0, 10, 15, 200, end - (1 + len(frame)) * 32, 1, 0, 5, 0, 0))

    def ack(self, frame, arm=0, x=1, drop=False, raw=True, **more):
        f = dict(k=100, e=5, w=95000, d=40, i=-50, v=200, c=12, p=-80) | more
        src, = struct.unpack_from("<H", frame, 7)
        if raw and x != 2:
            self.raw(frame, self.t)
        self.record("XA", self.t, f"a={src:04x} q={frame[2]} l={len(frame)} "
                    f"f={int.from_bytes(frame[-2:], 'little'):04x} m={arm} x={x} new=1 "
                    + " ".join(f"{k}={v}" for k, v in f.items()), drop)

    def repeat(self, frame, gap=1200, **kw):
        self.t += gap + (6 + len(frame)) * 32
        self.ack(frame, **kw)


def run(tmp_path, *builders, **kw):
    path = tmp_path / "x.tap"
    path.write_bytes(b"".join(b.out for b in builders))
    return xp.analyse([path], perm=500, **kw)


# ---- statistics --------------------------------------------------------------------------------

def test_wilson_by_hand():
    # 10 of 100: z^2 = 3.841459. centre = (0.1 + 3.841459/200) / 1.03841459 = 0.1147974
    # half = 1.959964 * sqrt(0.1*0.9/100 + 3.841459/40000) / 1.03841459 = 0.0595683
    assert xp.wilson(10, 100) == pytest.approx((0.0552291, 0.1743657), abs=2e-7)
    # 0 of n: 0 to z^2 / (n + z^2)
    assert xp.wilson(0, 20) == pytest.approx((0, 3.841459 / 23.841459), abs=1e-6)
    assert xp.wilson(0, 0) == (0, 1)


def test_permutation_by_hand():
    # One block, 3 of 3 against 0 of 3. C(6,3) = 20 ways to place the misses; all in the arm: 1,
    # none in the arm: 1, both 1.5 from the mean. p = 2/20.
    assert xp.stratified_test([(3, 3, 3, 0)]) == pytest.approx(0.1)
    # Two blocks, each 2 of 2 against 0 of 2: C(4,2) = 6 per block. p = 2/36.
    assert xp.stratified_test([(2, 2, 2, 0)] * 2) == pytest.approx(2 / 36)
    # Unequal groups: 1 of 1 against 1 of 3. The arm's miss count is 1 or 0, each 2 of 4 ways. p = 1.
    assert xp.stratified_test([(1, 1, 3, 1)]) == pytest.approx(1)
    # Blocks without both labels or without a miss say nothing.
    assert xp.stratified_test([(3, 3, 3, 0), (5, 4, 0, 0), (0, 0, 9, 2), (4, 0, 4, 0)]) == pytest.approx(0.1)


def test_permutation_against_simulation():
    # The minute with many misses also has many trials of the arm: a pooled test would be fooled.
    strata = [(30, 12, 10, 5), (10, 1, 40, 2), (15, 2, 15, 4)]
    seen, mean = 15, 30 * 17 / 40 + 10 * 3 / 50 + 15 * 6 / 30
    rng, hits, runs = random.Random(3), 0, 40000
    for _ in range(runs):
        k = sum(sum(i < na for i in rng.sample(range(na + nb), ka + kb)) for na, ka, nb, kb in strata)
        hits += abs(k - mean) >= abs(seen - mean) - 1e-9
    assert xp.stratified_test(strata) == pytest.approx(hits / runs, abs=0.01)


def test_other_statistics():
    assert xp.holm([0.01, 0.04, 0.03]) == pytest.approx([0.03, 0.06, 0.06])
    assert xp.holm([0.5, 0.9]) == [1, 1]
    assert xp.chi2_sf(5, 2) == pytest.approx(math.exp(-2.5))           # closed form for 2 df
    assert xp.chi2_sf(0.5, 2) == pytest.approx(math.exp(-0.25))
    assert xp.chi2_sf(3.841459, 1) == pytest.approx(0.05, abs=1e-6)    # table values
    assert xp.chi2_sf(24.72497, 11) == pytest.approx(0.01, abs=1e-6)
    assert xp.chi2_sf(1e4, 11) < 1e-300 or xp.chi2_sf(1e4, 11) == 0
    # 1,2,3 against 4,5,6: U = 0, mean 4.5, variance 9*7/12 = 5.25, z = 1.9640
    assert xp.rank_sum_test([1, 2, 3], [4, 5, 6]) == pytest.approx(math.erfc(4.5 / math.sqrt(10.5)))
    assert xp.rank_sum_test([1, 1], [1, 1]) == 1
    assert xp.quantile([4, 1, 3, 2], .5) == 2.5
    rng = random.Random(1)
    # 2 + 2 blocks: 6 assignments, two of them as extreme as the observed one
    assert xp.block_test([.1, .2], [.3, .4], rng, 9) == (pytest.approx(-.2), pytest.approx(2 / 6), True)
    assert xp.block_test([0] * 12, [1] * 12, rng, 999)[1:] == (1 / 1000, False)
    # Blocks of 10 trials with 0 and 10 misses: expected 5 each, X^2 = 10, 1 df
    index, p = xp.dispersion_test([(10, 0), (10, 10)], rng, 999)
    assert index == 10 and p == 1 / 1000
    assert xp.dispersion_test([(10, 1), (10, 1)], rng, 99) == (0, 1)


def test_homogeneity():
    rng = random.Random(1)
    # The three arms 1 of 2, 1 of 2, 1 of 2: nothing can be less extreme
    assert xp.homogeneity_test([[(a, i == 0) for a in range(3) for i in range(2)]], rng, 99) == 1
    # Arm 0 misses 6 of 6, the others never: C(18,6) = 18564 placements, 3 that extreme
    assert xp.homogeneity_test([[(a, a == 0) for a in range(3) for _ in range(6)]], rng, 999) < 0.01
    # The same misses, but arm 0 is alone in its minute: no evidence
    blocks = [[(0, True)] * 6, [(1, False)] * 6 + [(2, False)] * 6]
    assert xp.homogeneity_test(blocks, rng, 99) == 1


# ---- frames ------------------------------------------------------------------------------------

def frame_of(data):
    return xp.Frame(RxFrame(struct.pack("<H", len(data)) + data + struct.pack("<bbHHBBQ", -40, -128, 0, 10, 15, 9, 777)))


def test_frame_headers():
    f = frame_of(psdu(9, 0x01020304))
    assert (f.src, f.dst, f.seq, f.ack_request) == (PLUG, 0, 9, True)
    assert (f.nwk_src, f.nwk_seq, f.counter, f.device) == (PLUG, 4, 0x01020304, PLUG_EUI)
    assert f.end == 777 + 32 * (1 + len(f.psdu))
    # NWK destination and source EUI-64 and a source route with two relays before the auxiliary header
    nwk = struct.pack("<HHHBB", 0x1E48, 0, PLUG, 30, 5) + bytes(16) + b"\x02\x01" + bytes(4)
    f = frame_of(add_fcs(struct.pack("<HBHHH", 0x8861, 1, 0x1A62, 0, PLUG) + nwk + struct.pack("<BI", 0x08, 77)))
    assert (f.counter, f.device) == (77, PLUG)
    # Extended source without PAN ID compression, MAC command: no NWK header
    f = frame_of(add_fcs(struct.pack("<HBHHHQB", 0xC823, 7, 0x1A62, 0, 0x1A62, PLUG_EUI, 4)))
    assert (f.src, f.seq, f.counter) == (PLUG_EUI, 7, None)
    for n in range(3, 40):                      # truncated anywhere: no exception
        frame_of(psdu(9, 5)[:n])


# ---- the whole path ------------------------------------------------------------------------------

@pytest.fixture
def story():
    """Every event class once or twice, with n wrapping, t wrapping, and a restart."""
    b = Builder(n=65530, t=2**32 - 1_000_000)
    b.text(XP)
    b.text("some other firmware text")
    seq = counter = 0

    def fresh():
        nonlocal seq, counter
        seq, counter, b.t = seq + 1, counter + 1, b.t + 200_000
        return psdu(seq, counter)

    for arm in range(12):                       # 12 accepted, n wraps after 6, t after 5
        b.ack(fresh(), arm)
    f = fresh()                                 # arm 3 missed, one repeat; neighbours on both sides
    b.record("XF", b.t - 1000, "a=ffff q=1 l=30 r=0 i=-70")
    b.ack(f, 3, p=-60, c=99)
    b.record("XB", b.t + 2000, "l=20 v=90")
    b.repeat(f, gap=2000, arm=0)
    f = fresh()                                 # arm 7 missed, two repeats
    b.ack(f, 7, p=-62, c=97, k=130, d=71, e=-300)
    b.repeat(f, gap=900, arm=1)
    b.repeat(f, gap=1500, arm=2)
    b.ack(fresh(), 4)                           # resent above the MAC: accepted, class (b)
    seq += 1
    b.repeat(psdu(seq, counter), gap=3000, arm=5)
    b.ack(fresh(), 6)                           # unrelated frame soon after, class (c)
    seq, counter = seq + 1, counter + 1
    b.repeat(psdu(seq, counter), gap=5000, arm=8)
    f = fresh()                                 # the repeat's record is lost: not a trial
    b.ack(f, 9)
    b.repeat(f, drop=True)
    f = fresh()                                 # ACK withheld: its repeat proves nothing
    b.ack(f, 10, x=2, k=0, e=0, w=0, p=127)    # as the firmware writes it
    b.repeat(f, gap=1000, arm=11)
    b.ack(fresh(), 10, k=17)                    # short lead: small slack is by design
    f = fresh()                                 # same source, sequence and length, other FCS
    b.ack(f, 0)
    b.repeat(psdu(seq, counter, payload=b"PAYLOAD!"), arm=1)
    for r, y, arm, more in ((1, "k", 0, "u=3400 j=3 p=-50 g=300 i=-51 v=210"),
                            (1, "k", 0, "u=3432 j=5 p=-50 g=300 i=-51 v=210"),
                            (1, "q", 9, "u=0 j=9 p=-95 g=0 i=127 v=0"),
                            (2, "e", 9, "u=0 j=7 p=-55 g=400 i=127 v=0"),
                            (3, "e", 8, "u=0 j=7 p=-55 g=800 i=127 v=0"),
                            (3, "e", 8, "u=0 j=7 p=-55 g=608 i=127 v=0"),
                            (4, "x", 0, "u=0 j=1 p=-99 g=0 i=127 v=0")):
        b.t += 50_000
        b.record("XD", b.t, f"a=1a2b q=7 l=45 r={r} m={arm} y={y} {more}")

    again = Builder(n=0, t=300_000)             # restarted: n and t begin again
    again.text(XP)
    again.ack(psdu(200, 900), 0)
    again.t += 200_000
    again.ack(psdu(201, 901), 1)                # the last record: outcome unknown, not a trial
    return b, again


def test_story(tmp_path, story):
    tap, (res,) = run(tmp_path, *story)
    assert (tap.hdlc_errors, tap.damaged, tap.bad_frames) == (0, 0, 0)
    assert [s.reason for s in tap.sessions] == ["start of file", "received frame time went back"]
    assert res["kinds"] == {"XA": 29, "XF": 1, "XB": 1, "XD": 7}
    assert res["missing"] == 1 and res["missing_share"] == pytest.approx(1 / 39)
    assert res["x"] == {1: 28, 2: 1}
    assert res["pairs"] == {"a": 4, "b": 1, "c": 2}
    assert sorted(res["gaps"]) == [900, 1000, 1500, 2000]
    # XA with x=1: 28, minus 4 repeats = 24 first copies, minus the lost successor and the last record
    assert res["originals"] == 24 and len(res["trials"]) == 22
    assert [(r["m"], r["n"]) for r in res["misses"]] == [(3, 7), (7, 10)]
    rows = {tuple(r["group"]): r for r in res["arms"]}
    assert {g: (r["n"], r["k"]) for g, r in rows.items()} == {
        (0, 1, 2): (6, 0), (3,): (2, 1), (4,): (2, 0), (5,): (2, 0), (6,): (2, 0), (7,): (2, 1),
        (8,): (2, 0), (9,): (1, 0), (10,): (2, 0), (11,): (1, 0)}
    assert rows[3,]["diff"] == 0.5
    # In the first minute 5 control trials without a miss: 2 and 5 with one miss, C = 7, mean 2/7.
    # The miss falls into the arm in 2 of 7 cases; the other outcome is nearer to the mean.
    assert rows[3,]["p"] == pytest.approx(2 / 7)
    assert rows[3,]["p_corr"] == 1
    assert res["repeats"] == [(1, 3, 1), (2, 1, 0)]
    assert (rows[0, 1, 2]["repeat_acks"], rows[0, 1, 2]["repeat_misses"]) == (3, 1)
    assert res["joined"] == (28, 28)
    assert res["minutes"] == [(21, 2), (1, 0)]
    assert res["contrast"]["p"][1]["median"] == -61 and res["contrast"]["p"][2]["median"] == -80
    assert res["contrast"]["c"][1]["n"] == 2 and res["contrast"]["c"][2]["n"] == 20
    assert res["timing"]["k"]["max"] == 130 and res["timing"]["k"]["min"] == 100
    assert list(res["outliers"].values()) == [1, 0, 1, 1, 1]
    near = {(kind, side): (k, m) for kind, side, k, m, _ in res["near_rows"]}
    assert near == {("XF", "before"): (1, 0), ("XF", "after"): (0, 0), ("XF", "either"): (1, 0),
                    ("XB", "before"): (0, 0), ("XB", "after"): (1, 0), ("XB", "either"): (1, 0),
                    ("XD", "before"): (0, 0), ("XD", "after"): (0, 0), ("XD", "either"): (0, 0)}
    # Deaf until 605 us + offset; the shortest gap is 900 us, so only +100 is within 200 us of it
    assert res["deaf"] == [(100, 705)]
    assert {r["key"]: (r["n"], r["count"]["k"]) for r in res["tx"]["attempt"]} == {
        1: (3, 2), 2: (1, 0), 3: (2, 0), 4: (0, 0)}
    assert {r["key"]: r["n"] for r in res["tx"]["step, attempt 1"]} == {3: 1, 7: 2}
    assert [r["key"] for r in res["tx"]["PSDU length, attempt 1"]] == [40]
    assert res["u"]["median"] == 213.5
    assert res["j"]["k"]["max"] == 5 and res["j"]["not k or x"]["max"] == 9
    assert res["g"][0]["n"] == 3 and res["g"][1] == 2
    assert res["timing"]["k"]["n"] == 26           # 29 without two of the short lead (arm 10) and x=2
    assert (res["timing"]["e"]["n"], res["timing"]["w"]["n"]) == (28, 26)
    assert res["reject"] == ["2.56 % of the records are missing (limit 0.5 %)"]
    # Equal counters: 4 logged repeats (1 without its original's frame, so 3), the lost record's
    # frame, the resend (b), and the frame that differs only in its payload.
    assert xp.stack_duplicates(tap.sessions) == {PLUG_EUI: [29, 6, 29, 6]}


def test_printed_numbers(tmp_path, story, capsys):
    path = tmp_path / "x.tap"
    path.write_bytes(b"".join(b.out for b in story))
    argv = [str(path), "--perm", "200", "--blocks", "A:0-1,B:1-3,A:3-4,B:4-9"]
    assert xp.main(argv) == 0
    text = capsys.readouterr().out
    for line in ("tap: 2 sessions, 29 received frames, 0 damaged HDLC frames",
                 "124b0011223344: 6 of 29; with ACK request 6 of 29",
                 "records XA=29 XB=1 XD=7 XF=1; missing n: 1 = 2.56 % of all numbers",
                 "REJECT THE RUN: 2.56 % of the records are missing (limit 0.5 %)",
                 "ACKs sent to first copies: 24, of these with record n + 1 present: 22 trials, 2 misses",
                 "ACKs to repeat number 1: 3, followed by another repeat: 1",
                 "retry: 4   (b) same NWK frame counter, new MAC sequence number: 1   (c) neither: 2",
                 "n=4 min 900 | quartiles 975 1250 1625 | max 2000",
                 "per 320 us: 640:1 960:1 1280:1 1920:1",
                 "WARNING: arms with offset +100 us are deaf until 705 us",
                 "XF before  missed 1 of 2 (50.00 %)  accepted 0 of 20 (0.00 %)",
                 "k above 125 us (short-lead arms left out): 1",
                 "median - 192 = +21.50",
                 "the block with the most energy ended 192-610 us after our frame in 2 of 3",
                 "(consistent with an ACK that we did not decode",
                 "a=1a2b q=13 m=3 gap=2000 p=-60 c=99 XF@-1000 XB@+2000",
                 "a=1a2b q=14 m=7 gap=900 p=-62 c=97"):
        assert line in text, line
    arm3 = next(line for line in text.splitlines() if line.startswith("  3 "))
    assert arm3.split() == "3 -30 us step 7 2 1 50.00 9.45-90.55 +50.00 0.2857 1.0000 0 of 0".split()
    assert xp.main(argv) == 0
    assert capsys.readouterr().out == text       # deterministic


def test_blocks(tmp_path):
    b = Builder()
    b.text(XP)
    for i in range(400):                         # 4 blocks of 20 s: misses 10 %, 0, 20 %, 0
        f = psdu(i & 255, i)
        b.ack(f, i % 12)
        t = b.t
        if i // 100 in (0, 2) and i % 100 < (10 if i < 100 else 20):
            b.repeat(f)
        b.t = t + 200_000
    tap, _ = run(tmp_path, b)
    blocks = xp.parse_blocks("on:0-20,off:20-40,on:40-60,off:60-79.8")
    rows, tests = xp.analyse_blocks(tap.sessions, blocks, random.Random(1), 100)["missed ACKs"]
    assert [r[3:] for r in rows] == [(100, 10), (100, 0), (100, 20), (99, 0)]
    (a, c, na, nc, diff, p, exact), = tests
    assert (a, c, na, nc, exact) == ("off", "on", 2, 2, True)
    assert diff == pytest.approx(-0.15) and p == pytest.approx(2 / 6)
    for bad in ("A:5-1", "A", "A:0-10,B:5-20", ":0-1", "A:x-2"):
        with pytest.raises(ValueError):
            xp.parse_blocks(bad)


def experiment(rates, mode=1, count=6000, seed=5):
    """Random arms with the given miss probability per arm (default 2 %), one frame per 150 ms."""
    rng, b = random.Random(seed), Builder()
    b.text(XP.replace("mode=1", f"mode={mode}"))
    for i in range(count):
        f, arm = psdu(i & 255, i), rng.randrange(12)
        b.ack(f, arm, raw=False)
        t = b.t
        if rng.random() < rates.get(arm, 0.02):
            b.repeat(f, arm=rng.randrange(12), raw=False)
        b.t = t + 150_000
    return b


def test_a_planted_effect_is_found_and_nothing_else(tmp_path):
    _, (res,) = run(tmp_path, experiment({7: 0.12}))
    assert res["reject"] == [] and res["missing"] == 0
    rows = {tuple(r["group"]): r for r in res["arms"]}
    assert rows[7,]["p_corr"] < 0.001
    assert all(r["p_corr"] > 0.05 for g, r in rows.items() if g not in ((0, 1, 2), (7,)))
    assert res["joined"][0] == 0                 # classified without the received frames
    assert res["dispersion_p"] > 0.01


def test_invalid_runs_are_rejected(tmp_path):
    _, (res,) = run(tmp_path, experiment({1: 0.2}, mode=0, count=3000))
    assert any("control arms differ" in r for r in res["reject"])
    b = Builder()
    b.text(XP)
    for i in range(240):
        b.ack(psdu(i & 255, i), i % 6)           # half of the arms never drawn
        b.t += 200_000
    _, (res,) = run(tmp_path, b)
    assert any("uneven" in r for r in res["reject"])


def test_mode_3_pools_equal_arms(tmp_path):
    b = Builder()
    b.text("XP ver=z arms=0:7:0,-20:7:0,0:7:0,-20:7:0 mode=3 trim=5")
    for i in range(40):
        b.ack(psdu(i, i), i % 4)
        b.t += 200_000
    _, (res,) = run(tmp_path, b)
    assert [(r["group"], r["n"]) for r in res["arms"]] == [([0, 2], 20), ([1, 3], 19)]


def test_sessions(tmp_path):
    def some(t, n=0, raw=True):
        b = Builder(n, t)
        for i in range(5):
            b.ack(psdu(i, i), 0, raw=raw)
            b.t += 200_000
        return b

    late, xp_line = 3_000_000_000, Builder()
    xp_line.text(XP)
    # A restart after 50 minutes looks like a forward jump of the 32-bit time
    tap, _ = run(tmp_path, some(late, 100, raw=False), xp_line, some(500_000, raw=False))
    assert [s.reason for s in tap.sessions] == ["start of file", "record time jumped"]
    # The 64-bit time of a received frame shows it as well
    tap, _ = run(tmp_path, some(late, 100), some(500_000))
    assert [s.reason for s in tap.sessions] == ["start of file", "received frame time went back"]
    assert sum(s.missing for s in tap.sessions) == 0
    # A quiet two minutes with XP lines and lost records is not a restart
    tap, _ = run(tmp_path, some(1_000_000), xp_line, xp_line, xp_line, some(120_000_000, 8))
    assert [s.missing for s in tap.sessions] == [3]
    # n falling back to a small value alone is a wrap, not a restart
    tap, _ = run(tmp_path, some(1_000_000, 65533), some(2_000_000, 65538))
    assert [s.missing for s in tap.sessions] == [0]
    # The uptime in the XP line, where the firmware gives it
    up = [Builder(), Builder()]
    up[0].text(XP + " up=90 refused=0")
    up[1].text(XP + " up=0 refused=3")
    tap, _ = run(tmp_path, up[0], some(1_000_000, raw=False), up[1], some(3_000_000, raw=False))
    assert [(s.reason, s.refused, len(s.records)) for s in tap.sessions] == [
        ("start of file", 0, 5), ("XP line shows a restart", 3, 5)]
    # Another build: reported separately
    other = Builder()
    other.text(XP.replace("trim=0", "trim=500"))
    tap, groups = run(tmp_path, xp_line, some(1_000_000), other, some(5_000_000))
    assert [g["config"].trim for g in groups] == ["0", "500"]


def test_damaged_input(tmp_path):
    b = Builder()
    b.text(XP)
    b.ack(psdu(1, 1))
    b.t += 200_000
    b.text(f"XA n={b.n} t={b.t} a=1a2b q=2 l=")  # cut off: counts as missing
    b.n += 1
    b.t += 200_000
    b.ack(psdu(3, 3))
    b.t += 200_000
    b.text(f"XA x=1 zz m=0 f=0000 l=30 q=4 a=1a2b n={b.n} t={b.t}")   # any order, no optional keys
    whole = bytes(b.out)
    b.out = bytearray(b"garbage \x7d\x7e") + whole + hdlc_encode(b"\x80\x06\x71\x01")[:-3] + b"\x7e" + whole[:20]
    tap, (res,) = run(tmp_path, b)
    assert (tap.hdlc_errors, tap.damaged) == (1, 1)
    assert res["missing"] == 1 and len(res["trials"]) == 1
    assert xp.main([str(tmp_path / "x.tap"), "--perm", "10"]) == 0
    (tmp_path / "empty").write_bytes(b"")
    assert xp.main([str(tmp_path / "empty")]) == 1
    assert xp.main([str(tmp_path / "absent")]) == 1


def test_fcs_octets_in_either_order(tmp_path):
    b = Builder()
    f = psdu(1, 1)
    b.raw(f, b.t)
    b.record("XA", b.t, f"a=1a2b q=1 l={len(f)} f={f[-2:].hex()} m=0 x=1")
    _, (res,) = run(tmp_path, b)
    assert res["joined"] == (1, 1)


def plain(count, b=None, arms=12, **more):
    """count accepted ACKs, 200 ms apart, arms in turn."""
    b = b or Builder()
    for i in range(count):
        b.ack(psdu(i & 255, i), i % arms, **more)
        b.t += 200_000
    return b


def verdict_lines(tmp_path, capsys, *builders):
    path = tmp_path / "v.tap"
    path.write_bytes(b"".join(b.out for b in builders))
    assert xp.main([str(path), "--perm", "500"]) == 0
    text = capsys.readouterr().out
    return text[text.index("VALIDITY"):text.index("MISSED ACKS")]


def test_verdict(tmp_path, capsys):
    def start(line=XP):
        b = Builder()
        b.text(line)
        return b

    # No XA at all
    b = start()
    for i in range(4):
        b.record("XD", b.t + i * 50_000, "a=1a2b q=7 l=45 r=1 m=0 y=k u=3400 j=3 p=-50 g=300")
    text = verdict_lines(tmp_path, capsys, b)
    assert "run accepted" not in text
    assert ("not enough data to judge (checks not run: missing records: 4 records, 200 needed; arm counts: "
            "0 ACKs, 60 needed; A/A: 0 misses in the control arms, 6 needed)") in text
    # Enough ACKs, but the control arms cannot be compared without misses
    text = verdict_lines(tmp_path, capsys, plain(240, start()))
    assert "(checks not run: A/A: 0 misses in the control arms, 6 needed)" in text

    def missing_ack(b, raw=True):               # 2 misses in each control arm and 240 accepted ACKs
        plain(240, b, raw=raw)
        for i in range(6):
            f = psdu(i, 1000 + i)
            b.ack(f, i % 3, raw=raw)
            b.repeat(f, arm=3 + i, raw=raw)
            b.t += 200_000
        return b

    assert verdict_lines(tmp_path, capsys, missing_ack(start())).endswith("  run accepted\n\n")
    text = verdict_lines(tmp_path, capsys, missing_ack(Builder()))
    assert "(checks not run: arm settings: no XP line)" in text
    text = verdict_lines(tmp_path, capsys, missing_ack(start(), raw=False))
    assert "(checks not run: received frames: only 0 of 252 XA have theirs in the tap (95 % needed))" in text
    # Mode 3 has one control arm
    text = verdict_lines(tmp_path, capsys, plain(240, start("XP mode=3 trim=0 arms=0:7:0,10:7:0 ver=z"), arms=2))
    assert "A/A does not apply: mode 3 has one control arm" in text and "run accepted" in text


def test_outage_is_not_a_restart(tmp_path, capsys):
    def part(n, t, raw, up=None):
        b = Builder(n, t)
        if up is not None:
            b.text(XP + f" up={up} refused=0")
        return plain(5, b, raw=raw)

    minute, wrap = 60_000_000, 2**32
    # 5 records, 500 lost in 70 s, 5 records: the received frames show that the clock went on
    first = part(0, minute, True)
    for second in (part(505, first.t + 70_000_000, True),
                   part(505, first.t + 70_000_000, False, up=131)):          # or the uptime does
        tap, (res,) = run(tmp_path, first, second)
        assert [(s.reason, len(s.records), s.missing) for s in tap.sessions] == [("start of file", 10, 500)]
        assert "98.04 % of the records are missing" in res["reject"][0] and not res["jumps"]
        s, = tap.sessions
        assert s.seconds(s.records[5]) == pytest.approx(71)                  # the pause is in the clock
        assert res["joined"][0] == (10 if second.out.count(b"\x80\x06\x71") else 5)
    # The received frame follows its record instead
    late = Builder(505, first.t + 70_000_000)
    late.ack(psdu(9, 9), raw=False)
    late.raw(psdu(9, 9), late.t)
    tap, _ = run(tmp_path, first, late)
    assert [(len(s.records), s.missing) for s in tap.sessions] == [(6, 500)]
    # 50 min and 80 min: the 32-bit time goes back, or has wrapped
    for pause in (50 * minute, 80 * minute):
        tap, _ = run(tmp_path, first, part(505, first.t + pause, True))
        assert [(len(s.records), s.missing) for s in tap.sessions] == [(10, 500)]
        s, = tap.sessions
        assert s.seconds(s.records[5]) == pytest.approx(1 + pause / 1e6)
    # A real restart, seen by the uptime after the record: nothing to warn of
    old, new = part(100, 3_000_000_000, False, up=3000), part(0, 500_000, False)
    new.text(XP + " up=2 refused=0")
    tap, (res,) = run(tmp_path, old, new)
    assert [s.reason for s in tap.sessions] == ["start of file", "record time jumped"]
    assert not res["jumps"] and res["missing"] == 0
    # Nothing tells: two sessions and a warning, and the run is not accepted
    first, second = part(0, minute, False), part(505, 2 * minute + 11_000_000, False)
    text = verdict_lines(tmp_path, capsys, first, second)
    assert "WARNING: the record time jumped by 70.2 s and n by 501" in text
    assert "500 more records are missing" in text
    assert "missing records: loss or restart at a jump of the record time" in text and "accepted" not in text


def test_placeholders_are_not_measurements(tmp_path, capsys):
    b = Builder()
    b.text(XP)
    plain(20, b)
    zero = dict(k=0, e=0, w=0)
    for x, more in ((2, zero | dict(p=127)), (0, zero), (0, dict(k=-20, e=0, w=0)), (0, dict(k=90, e=700, w=120000))):
        b.t += 200_000
        b.ack(psdu(b.n, b.n), 0, x=x, **more)
    for i in range(6):                           # missed, RSSI not measured
        b.t += 200_000
        f = psdu(100 + i, 500 + i)
        b.ack(f, 0, i=-128 if i < 5 else 127)
        b.repeat(f, i=-52)
    _, (res,) = run(tmp_path, b)
    # 20 + 12 sent, 2 of them with the short lead, and the two failures after the slack was taken
    assert (res["timing"]["k"]["n"], res["timing"]["k"]["min"]) == (20 + 12 - 1 + 2, -20)
    assert res["timing"]["e"] == dict(n=32, min=5, q1=5, median=5, q3=5, max=5)
    assert res["outliers"]["k below 0 us (short-lead arms left out)"] == 1
    assert res["outliers"]["e beyond +-240 cycles (1 us)"] == 0
    _, missed, accepted, p, left_out = res["contrast"]["i"]
    assert missed is None and p is None and accepted["min"] == -50 and left_out == (6, 0)
    assert xp.main([str(tmp_path / "x.tap"), "--perm", "10"]) == 0
    assert "not measured, left out: missed 6, accepted 0" in capsys.readouterr().out


# ---- retry gaps ----------------------------------------------------------------------------------

XP3 = "XP mode=3 trim=0 arms=0:7:0,0:7:0 gaps=0,1500,3000 ver=test-3"
AIR = (6 + 45) * 32                              # a frame of 45 octets


def ours(b, seq, gap, outcomes, drop=(), wait=740, h=True):
    """One frame of ours: an XD per attempt. wait: backoff and so on after the retry gap."""
    start = b.t
    for r, y in enumerate(outcomes, 1):
        b.record("XD", start + AIR, f"a=1a2b q={seq & 255} l=45 r={r} m=0 y={y} u=0 j=9 p=-95 g=0 i=127 v=0"
                 + f" h={gap}" * h, r in drop)
        start += AIR + 864 + gap + wait
    b.t += 100_000


def test_retry_gaps_with_known_outcomes(tmp_path, capsys):
    b = Builder()
    b.text(XP3)
    # Per gap 40 frames, 20 fail at first; of these 12, 5 and 0 fail again. One is never acknowledged.
    fail_again = {0: 12, 1500: 5, 3000: 0}
    for i in range(40):
        for gap in (3000, 0, 1500):
            bad = i % 2 and i // 2 < fail_again[gap]
            ours(b, b.n, gap, "k" if i % 2 == 0 else "qqqq" if gap == 0 and i == 1 else "qek" if bad else "qk")
    ours(b, 7, 0, "k")                           # ends the last frame
    _, (res,) = run(tmp_path, b)
    got = res["retry"]
    assert got["gaps"] == [0, 1500, 3000] and got["count"] == [41, 40, 40]
    assert [(r["group"], r["n"], r["k"]) for r in got["first"]] == [([0], 41, 20), ([1500], 40, 20), ([3000], 40, 20)]
    assert got["first_p"] > 0.5 and got["reject"] == [] and got["uneven_p"] > 0.9
    second = got["second"]
    assert [(r["n"], r["k"]) for r in second] == [(20, 12), (20, 5), (20, 0)]
    assert second[0]["ci"] == xp.wilson(12, 20) and second[0]["p"] is None
    # All 12 failures on one side of 20 and 20, or all on the other
    p = 2 * math.comb(20, 12) / math.comb(40, 12)
    assert second[2]["p"] == pytest.approx(p) and second[2]["p_corr"] == pytest.approx(2 * p)
    assert second[1]["p"] == pytest.approx(sum(
        math.comb(20, k) * math.comb(20, 17 - k) for k in range(18) if abs(k - 8.5) >= 3.5) / math.comb(40, 17))
    assert [(r["n"], r["k"]) for r in got["never"]] == [(41, 1), (40, 0), (40, 0)]
    assert [r["attempts"] for r in got["rows"]] == [{1: 21, 2: 8, 3: 11, 4: 1}, {1: 20, 2: 15, 3: 5}, {1: 20, 2: 20}]
    for row in got["rows"]:
        apart = AIR + 864 + 740 + row["gap"]     # start to start
        assert row["apart"]["min"] == row["apart"]["max"] == apart and row["early"] == 0
        n = row["attempts"]
        again = n[2] + n[3]
        assert row["delay"]["retried"]["n"] == again
        assert row["delay"]["retried"]["mean"] == pytest.approx(AIR + apart * (n[2] + 2 * n[3]) / again)
        assert row["delay"]["all"]["mean"] == pytest.approx(AIR + apart * (n[2] + 2 * n[3]) / (n[1] + again))
        assert row["delay"]["all"]["p99"] == pytest.approx(AIR + apart * (2 if n[3] else 1))
        assert row["single"] == row["open"] == 0
    assert got["rows"][0]["delay"]["all"]["median"] == AIR

    assert xp.main([str(tmp_path / "x.tap"), "--perm", "200"]) == 0
    text = capsys.readouterr().out
    text = text[text.index("RETRY GAPS"):text.index("\nMISSES")]
    lines = [line.split() for line in text.splitlines()]
    assert "frames per gap: 0:41 1500:40 3000:40;" in text
    assert "3000 20 0 0.00 0.00-16.11 -60.00 4.5e-05 9.0e-05".split() in lines
    assert "gap 0: 1:21 2:8 3:11 4:1; given up after one attempt on air: 0; last attempt not known: 0" in text
    assert f"median {AIR + 864 + 740 + 1500}" not in text and "+1500 against gap 0; sooner" in text


def test_retry_gaps_with_holes(tmp_path):
    b = Builder()
    b.text(XP3)
    ours(b, 1, 0, "qqk", drop=[1])               # first attempt lost: no frame
    ours(b, 2, 0, "qqk", drop=[2])               # second lost: counts as a first attempt only
    ours(b, 3, 0, "qqk", drop=[3])               # last lost: attempts 1 and 2 count, the end is not known
    ours(b, 4, 0, "qq")                          # given up after two
    ours(b, 5, 1500, "qx")                       # switched off
    ours(b, 6, 1500, "q")                        # given up after one (the retries met a busy channel)
    ours(b, 7, 1500, "k", h=False)               # an older image
    ours(b, 7, 3000, "k")                        # the same sequence number again is another frame
    ours(b, 7, 3000, "k")
    ours(b, 8, 3000, "q")                        # the recording ends here
    _, (res,) = run(tmp_path, b)
    got = res["retry"]
    assert [(r["n"], r["k"]) for r in got["first"]] == [(3, 3), (1, 1), (3, 1)]
    assert [(r["n"], r["k"]) for r in got["second"]] == [(2, 2), (0, 0), (0, 0)]
    assert [(r["n"], r["k"]) for r in got["never"]] == [(1, 1), (1, 1), (2, 0)]
    assert [(r["open"], r["single"]) for r in got["rows"]] == [(2, 0), (0, 1), (1, 0)]
    assert got["rows"][1]["apart"] is None and got["rows"][0]["delay"]["all"] is None
    assert xp.main([str(tmp_path / "x.tap"), "--perm", "10"]) == 0


def test_retry_gap_checks(tmp_path, capsys):
    def gaps(first, share=(1, 1, 1), wait=740):
        rng, b = random.Random(4), Builder()
        b.text(XP3)
        for i in range(900):
            gap = rng.choices((0, 1500, 3000), share)[0]
            ours(b, i, gap, "qk" if rng.random() < first[gap] else "k", wait=wait)
        return run(tmp_path, b)[1][0]["retry"]["reject"]

    even = {0: .1, 1500: .1, 3000: .1}
    assert gaps(even) == []
    assert "first attempts fail differently" in gaps({0: .1, 1500: .1, 3000: .3})[0]
    assert "drawn unevenly" in gaps(even, (2, 1, 1))[0]
    assert "before their retry gap was over" in gaps(even, wait=-200)[0]

    # Without h: no section. With a single gap (modes 0 and 1): the numbers, no tests.
    b = Builder()
    b.text(XP)
    ours(b, 1, 0, "qk", h=False)
    assert run(tmp_path, b)[1][0]["retry"] is None
    assert xp.main([str(tmp_path / "x.tap"), "--perm", "10"]) == 0
    assert "RETRY GAPS" not in capsys.readouterr().out
    b = Builder()
    b.text(XP.replace(" ver=", " gaps=0 ver="))
    for i in range(40):
        ours(b, i, 0, "qk")
    got = run(tmp_path, b)[1][0]["retry"]
    assert got["gaps"] == [0] and got["first_p"] is None and got["uneven_p"] is None and got["reject"] == []
    assert xp.main([str(tmp_path / "x.tap"), "--perm", "10"]) == 0
    assert "RETRY GAPS" in capsys.readouterr().out
