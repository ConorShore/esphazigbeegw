# SPDX-License-Identifier: AGPL-3.0-or-later
"""xp_period.py against synthetic taps with a planted slot."""
import math
import os
import random
import sys

import pytest

sys.path.insert(0, os.path.dirname(__file__))
import xp_analyze as xp  # noqa: E402
import xp_period as per  # noqa: E402
from test_xp_analyze import XP, Builder, psdu  # noqa: E402

PERIOD = 103_950.0
LENGTH = 45                  # PSDU of our frames


def make(path, seconds=400, slot=None, inside=0.0, outside=0.02, t=1_000_000, seed=1, gap=(40_000, 120_000),
         xp_line=XP, arm=None):
    """Our frames and ACKs in turn. slot(t in us from the start): distance from the centre of the slot in us,
    judged at the first chip; losses with rate inside within 2 ms of it and outside elsewhere.
    Returns the planted counts [sent, lost] per kind, inside and outside."""
    rng, b, start = random.Random(seed), Builder(t=t), t
    planted = {(k, where): [0, 0] for k in per.KINDS for where in (True, False)}
    if xp_line:
        b.text(xp_line)
    seq = 0

    def lose(kind, at):
        near = slot is not None and abs(slot(at - start)) < 2000
        lost = rng.random() < (inside if near else outside)
        planted[kind, near][0] += 1
        planted[kind, near][1] += lost
        return lost

    while b.t - start < seconds * 1e6:
        b.t += rng.randrange(*gap)
        seq += 1
        at = b.t - (LENGTH + 6) * 32
        lost = lose("frame", at)
        b.record("XD", b.t, f"a=1a2b q={seq & 255} l={LENGTH} r=1 m=0 y={'q' if lost else 'k'} "
                 f"u={0 if lost else 176 * 16} j=30 p={-95 if lost else -77} g=300 i=-80 v=255")
        b.t += rng.randrange(*gap)
        m = rng.randrange(12) if arm is None else arm
        offset = xp.Config({"arms": XP.split("arms=")[1].split()[0]}).arm(m)[0] if xp_line else 0
        frame = psdu(seq & 255, seq)
        b.ack(frame, m)
        if lose("ack", b.t + 192 + offset):
            b.repeat(frame, gap=3000)
    path.write_bytes(b.out)
    return planted


def load(path):
    tap = xp.Tap()
    tap.load(path)
    return tap.finish().sessions


def fixed(t):
    return per.apart(t, 30_000, PERIOD)


def starts(path):
    session, = load(path)
    events, tally = per.session_events(session)
    return events, tally


def test_corrected_by_hand():
    # 1000 periods, z = 16: 1000 * 4 * exp(-16) = 4.501e-4
    assert per.corrected(16, 1000) == pytest.approx(4.501e-4, rel=1e-3)
    assert per.corrected(2, 1000) == 1
    assert per.independent(400e6, 50e3, 1000e3) == pytest.approx(400 * 19)
    assert per.rayleigh([5.0, 105.0, 1005.0], 100) == pytest.approx(3)       # all in phase: z = n
    assert per.rayleigh([0, 50.0], 100) == pytest.approx(0)
    # losses that are a fair sample of rhythmic traffic have z = n but no excess
    assert per.excess([100, 200], [0, 100, 200, 300], 100) == pytest.approx(0)


def test_events(tmp_path):
    b = Builder(t=5_000_000)
    b.text(XP)
    def tx(y, p, r=1, u=0):
        b.t += 50_000
        b.record("XD", b.t, f"a=1a2b q=1 l=45 r={r} m=9 y={y} u={u} j=30 p={p} g=300 i=-80 v=255")
        return b.t - 51 * 32
    first = [tx("k", -77, u=200 * 16), tx("q", -95), tx("q", -77), tx("q", 127), tx("e", -70)]
    tx("q", -95, r=2)                       # a second attempt
    tx("x", 127)
    b.t += 50_000
    b.ack(psdu(1, 1), 7)                    # 100 us later, missed
    ack = b.t + 192 + 100
    b.repeat(psdu(1, 1), gap=3000, arm=3)   # not a trial
    b.t += 50_000
    b.ack(psdu(2, 2), 3)                    # 30 us earlier, accepted
    early = b.t + 192 - 30
    b.record("XB", b.t + 9000, "l=20 v=90")
    path = tmp_path / "x.tap"
    path.write_bytes(b.out)
    events, tally = starts(path)
    assert [(e.t, e.kind, e.lost, e.u) for e in events] == [
        (first[0], "frame", False, 200), (first[1], "frame", True, None), (first[2], "frame", False, None),
        (first[3], "frame", False, None), (first[4], "frame", False, None),
        (ack, "ack", True, None), (early, "ack", False, None)]
    assert tally == dict(acked=1, lost=1, other=3, aborted=1)


@pytest.mark.parametrize("ppm", [0, 30, -30])
def test_planted_period_with_drift(tmp_path, capsys, ppm):
    path = tmp_path / "x.tap"
    make(path, slot=lambda t: per.apart(t, 30_000 + t * ppm * 1e-6, PERIOD), inside=0.8, outside=0.002)
    assert per.main([str(path), "--min-ms", "80", "--max-ms", "400"]) == 0
    text = capsys.readouterr().out
    line, = [x for x in text.splitlines() if x.startswith("  used below")]
    found = float(line.split()[2]) * 1e3
    assert found == pytest.approx(PERIOD * (1 + ppm * 1e-6), rel=6e-6)
    # folded at the period without the drift, the centre moves by the planted amount
    events, _ = starts(path)
    centres = per.Centres([e.t for e in events if e.lost], PERIOD, 45e6)
    _, (slope, error, chi2, df) = per.drift(centres, events[0].t, events[-1].t)
    assert slope == pytest.approx(ppm, abs=max(4 * error, 1)) and error < 3
    assert xp.chi2_sf(chi2, df) > 1e-3


def test_wandering_centre_is_not_a_constant_period(tmp_path):
    path = tmp_path / "x.tap"
    make(path, slot=lambda t: per.apart(t, 30_000 + 12_000 * math.sin(t / 60e6), PERIOD), inside=0.8,
         outside=0.002)
    events, _ = starts(path)
    centres = per.Centres([e.t for e in events if e.lost], PERIOD, 20e6)
    _, (_, _, chi2, df) = per.drift(centres, events[0].t, events[-1].t)
    assert xp.chi2_sf(chi2, df) < 1e-6


def test_strongest_peak_at_half_the_period(tmp_path):
    path = tmp_path / "x.tap"
    make(path, slot=fixed, inside=0.9, outside=0.0)
    events, _ = starts(path)
    lost = [e.t for e in events if e.lost]
    sent = [e.t for e in events]
    assert per.fundamental(lost, sent, PERIOD / 2, 1e6) == pytest.approx(PERIOD, rel=2e-5)
    assert per.fundamental(lost, sent, PERIOD, 1e6) == pytest.approx(PERIOD, rel=2e-5)


@pytest.mark.parametrize("seed", range(4))
def test_random_losses_have_no_period(tmp_path, capsys, seed):
    path = tmp_path / "x.tap"
    make(path, seconds=300, outside=0.03, seed=seed)
    assert per.main([str(path), "--min-ms", "80", "--max-ms", "400"]) == 0
    text = capsys.readouterr().out
    assert text.count("no significant period") == 2 and "SLOT" not in text


def test_rhythmic_traffic_is_not_a_period_of_the_losses(tmp_path, capsys):
    path = tmp_path / "x.tap"
    make(path, seconds=300, outside=0.05, gap=(50_000, 50_400), xp_line=None)
    per.main([str(path), "--min-ms", "80", "--max-ms", "400"])
    assert capsys.readouterr().out.count("no significant period") == 2


def test_false_alarm_rate_of_the_scan():
    # 60 scans of 40 random instants: p <= 0.05 should be rare, and p must not be uselessly large
    rng, hits, small = random.Random(5), 0, 0
    for _ in range(60):
        times = sorted(rng.uniform(0, 60e6) for _ in range(40))
        z, _ = per.scan(times, 80e3, 400e3, 60e6, 1)[0]
        p = per.corrected(z, per.independent(60e6, 80e3, 400e3))
        hits += p <= 0.05
        small += p <= 0.5
    assert hits <= 8 and small >= 10


def test_inside_and_outside_rates(tmp_path):
    path = tmp_path / "x.tap"
    planted = make(path, seconds=2000, slot=fixed, inside=0.6, outside=0.01)
    events, _ = starts(path)
    centres = per.Centres([e.t for e in events if e.lost], PERIOD, 90e6)
    table, without = per.slot_table(events, centres)
    for kind in per.KINDS:
        (n, k, _, _), (n2, k2, _, _) = per.inside_outside(table[kind], inside=2)
        # the last ACK of a tap is no trial: no record after it
        total = sum(planted[kind, w][0] for w in (True, False))
        assert total - 1 <= sum(r[0] for r in table[kind]) + without[kind][0] <= total
        real, real2 = planted[kind, True], planted[kind, False]
        # the centre is off by a fraction of a millisecond, so some events change sides
        assert n == pytest.approx(real[0], rel=0.1) and k / n == pytest.approx(real[1] / real[0], abs=0.08)
        assert k2 / n2 == pytest.approx(real2[1] / real2[0], abs=0.005)
        assert per.slot_middle(table[kind]) == pytest.approx(0, abs=0.5)
        late, late2 = per.inside_outside(table[kind])
        assert late[3] == late2[3] == 0


def test_the_event_itself_does_not_count():
    # 13 losses at one phase and one opposite: without itself the odd one is half a period off
    losses = [k * 1000.0 for k in range(13)] + [13_500.0]
    centres = per.Centres(losses, 1000.0, 1e6)
    centre, n, _ = centres.at(13_500.0, itself=True)
    assert n == 13 and per.apart(centre, 0, 1000.0) == pytest.approx(0, abs=1e-6)
    assert centres.at(0.0, itself=True)[1] == 13
    assert per.Centres(losses[:12], 1000.0, 1e6).at(0.0, itself=True) is None       # 11 left


def test_pairs():
    f, a = [0.0, 10_400.0, 40e6], [1500.0, 11_900.0]
    assert per.pair_differences(f, f, 1e4) == [pytest.approx(400)]
    assert sorted(per.pair_differences(f, a, 1e4)) == pytest.approx([1100, 1500, 1500, 1900])
    assert per.half_ms([-250, 0, 499, 500, 9000]) == [0] * 15 + [1, 2, 1] + [0] * 14


def test_time_wraps(tmp_path):
    a, b = tmp_path / "a.tap", tmp_path / "b.tap"
    late = 2**32 - 100_000_000
    make(a, slot=fixed, inside=0.8, t=1_000_000)
    make(b, slot=fixed, inside=0.8, t=late)
    x, y = starts(a)[0], starts(b)[0]
    assert y[-1].t > 2**32
    assert [(e.t - 1_000_000, e.kind, e.lost) for e in x] == [(e.t - late, e.kind, e.lost) for e in y]


def test_sessions_are_reported_alone(tmp_path, capsys):
    a, b, both = (tmp_path / n for n in ("a.tap", "b.tap", "ab.tap"))
    make(a, seconds=120, slot=fixed, inside=0.9, outside=0, t=900_000_000)
    make(b, seconds=120, slot=lambda t: per.apart(t, 80_000, PERIOD), inside=0.9, outside=0, seed=2)
    both.write_bytes(a.read_bytes() + b.read_bytes())
    assert len(load(both)) == 2
    assert per.main([str(both), "--period-ms", str(PERIOD / 1e3)]) == 0
    text = capsys.readouterr().out
    assert text.count("=== session") == text.count("DRIFT") == 2


def test_command_line_errors(tmp_path, capsys):
    empty = tmp_path / "x.tap"
    empty.write_bytes(b"")
    assert per.main([str(empty)]) == 1
    assert per.main([str(tmp_path / "none")]) == 1
    with pytest.raises(SystemExit):
        per.main([str(empty), "--min-ms", "500", "--max-ms", "100"])
