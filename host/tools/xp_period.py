#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Look for a periodic slot in the losses of a link experiment (serial_bridge.py --tap files).

    xp_period.py captures/run.rx.tap
    xp_period.py captures/run.rx.tap --period-ms 103.9548     no scan, fold at this period

Records, trials, misses, the unwrapping of t and the sessions are those of xp_analyze.py. The phase of a
slot is lost at a restart, so every session is analysed alone.

Events, each at the first chip of what the peer had to receive
  frame   our first attempts (XD r=1, outcome not x). Lost: outcome q and the strongest block of the ACK
          window below -88 dBm. Start = t - (psdu + 6) * 32 us. An attempt that failed in another way is
          counted as sent, not as lost.
  ack     trials of xp_analyze.py. Lost: followed by a MAC retry. Start = t + 192 us + offset of the arm.

Statistics
  z       Rayleigh: |sum of exp(2 pi i t / P)|^2 / n. Without a period P(z > x) = exp(-x) at one period.
  p       for the largest excess x of a scan: N sqrt(x) exp(-x), an upper bound (Davies), with N = span x width
          of the frequency range = number of independent periods. The scan has 5 steps per 1 / span.
  excess  z after removing what the rhythm of the traffic gives: |S - n S_all / n_all|^2 / n with S the sum
          over the losses and S_all over all transmissions. Peaks are ranked and p computed from it.
  thinned the largest z of a scan over as many transmissions drawn at random, lost or not: a control.
  period  a narrow slot gives high z at P/2, P/3 ... too, but not at multiples of P. The period is the
          largest multiple of the strongest peak that keeps half of its excess.
  centre  from the starts of all losses within --window-s, without the event itself: their circular mean
          if there are 12 with z >= 6, then twice the mean of those less than 6 ms from it. The losses
          outside the slot would shift the circular mean alone by about 1 ms at random.
"""
import argparse
import bisect
import cmath
import collections
import math
import os
import random
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import xp_analyze as xp  # noqa: E402

NOISE_DBM = -88              # the plug's ACK reads about -77, noise about -95
LATE_US = 185
OVERSAMPLE = 5
SIGNIFICANT = 0.01
CANDIDATES, SHOWN = 20, 5
MIN_LOSSES = 8               # below this exp(-z) is no use after correction: z cannot exceed n
CENTRE_N, CENTRE_Z = 12, 6
TRIM_US, TRIM_N = 6000, 5
EDGE, INSIDE = 12, 4         # bins of 1 ms: table from -12 to 11, slot from -4 to 3
PAIR_US, PAIR_BINS = 20e6, 16
KINDS = ("frame", "ack")

Event = collections.namedtuple("Event", "t kind lost u air")   # u: delay of the peer's ACK; air: us


def session_events(session):
    """Events in time order, and what became of the first attempts and the ACKs."""
    out, tally = [], collections.Counter()
    for r in session.records:
        if r.kind == "XD" and r["r"] == 1:
            y, p = r["y"], r["p"]
            if y == "x":
                tally["aborted"] += 1
                continue
            noise = y == "q" and p is not None and p not in xp.NOT_MEASURED and p < NOISE_DBM
            tally["acked" if y == "k" else "lost" if noise else "other"] += 1
            air = (r["l"] + 6) * 32
            out.append(Event(r.t - air, "frame", noise, r["u"] / 16 if y == "k" and r["u"] else None, air))
        elif xp.is_trial(r):
            out.append(Event(r.t + 192 + session.config.arm(r["m"])[0], "ack", r.repeat is not None,
                             None, 352))
    out.sort(key=lambda e: e.t)
    return out, tally


# ---- period ------------------------------------------------------------------------------------

def vector(times, period):
    w = 2j * math.pi / period
    return sum(cmath.exp(w * (t % period)) for t in times)


def rayleigh(times, period):
    return abs(vector(times, period)) ** 2 / len(times) if times else 0.0


def excess(lost, sent, period):
    """Rayleigh z of the losses beyond that of random ones among all transmissions."""
    n = len(lost)
    return abs(vector(lost, period) - n * vector(sent, period) / len(sent)) ** 2 / n


def independent(span, low, high):
    return max(1.0, span * (1 / low - 1 / high))


def corrected(z, n):
    """Upper bound for the chance that the largest of n independent z, scanned finely, reaches z."""
    return min(1.0, n * math.sqrt(max(z, 1)) * math.exp(-z))


def scan(times, low, high, span, count=5):
    """The highest peaks (z, period), at least 3 / span apart in frequency."""
    first, step = 1 / high, 1 / (OVERSAMPLE * span)
    steps = int((1 / low - first) / step) + 1
    t0 = times[0]
    now = [cmath.exp(2j * math.pi * (t - t0) * first) for t in times]
    turn = [cmath.exp(2j * math.pi * (t - t0) * step) for t in times]
    power = []
    for _ in range(steps + 1):
        power.append(abs(sum(now)) ** 2)
        now = [a * b for a, b in zip(now, turn)]
    top = sorted((i for i in range(len(power))
                  if power[i] >= max(power[max(0, i - 1):i + 2])), key=power.__getitem__, reverse=True)
    peaks = []
    for i in top:
        if all(abs(i - j) >= 3 * OVERSAMPLE for j in peaks):
            peaks.append(i)
            if len(peaks) == count:
                break
    return sorted((refine([times], 1 / (first + i * step), span) for i in peaks), reverse=True)


def refine(classes, period, span):
    """Largest sum of z within one scan step of the period, in steps of 1 / (100 span)."""
    return max((sum(rayleigh(t, p) for t in classes), p)
               for p in (1 / (1 / period + k / (100 * span)) for k in range(-20, 21)))


def fundamental(times, sent, period, high):
    """Largest multiple of the period, up to high, that keeps half of its excess."""
    z, best = excess(times, sent, period), period
    span = times[-1] - times[0]
    for k in range(2, int(high / period) + 1):
        pk = refine([times], k * period, span)[1]
        if excess(times, sent, pk) >= z / 2:
            best = pk
    return best


# ---- slot --------------------------------------------------------------------------------------

def apart(t, centre, period):
    return (t - centre + period / 2) % period - period / 2


class Centres:
    """Position of the slot modulo the period, from the losses near an instant."""

    def __init__(self, losses, period, window):
        self.times, self.period, self.window = sorted(losses), period, window
        self.unit = [cmath.exp(2j * math.pi * (t % period) / period) for t in self.times]
        self.sums = [0j]
        for u in self.unit:
            self.sums.append(self.sums[-1] + u)

    def at(self, t, itself=False):
        """(centre, number of losses used, standard error) or None."""
        i = bisect.bisect_left(self.times, t - self.window)
        j = bisect.bisect_right(self.times, t + self.window)
        total, near = self.sums[j] - self.sums[i], self.times[i:j]
        if itself:
            k = bisect.bisect_left(self.times, t)
            total -= self.unit[k]
            del near[k - i]
        if len(near) < CENTRE_N or abs(total) ** 2 / len(near) < CENTRE_Z:
            return None
        centre = cmath.phase(total) * self.period / (2 * math.pi)
        for _ in range(2):
            off = [d for d in (apart(x, centre, self.period) for x in near) if abs(d) < TRIM_US]
            if len(off) < TRIM_N:
                return None
            shift = sum(off) / len(off)
            centre += shift
        var = sum((d - shift) ** 2 for d in off) / (len(off) - 1)
        return centre % self.period, len(off), math.sqrt(var / len(off))


def slot_table(events, centres):
    """Per kind and 1 ms bin: sent, lost, ACKs of the peer, late ones. And events without a centre."""
    table = {k: [[0, 0, 0, 0] for _ in range(2 * EDGE)] for k in KINDS}
    without = {k: [0, 0] for k in KINDS}
    for e in events:
        c = centres.at(e.t, e.lost)
        if c is None:
            row = without[e.kind]
        else:
            b = math.floor(apart(e.t, c[0], centres.period) / 1000)
            row = table[e.kind][max(-EDGE, min(EDGE - 1, b)) + EDGE]
            if e.u is not None:
                row[2] += 1
                row[3] += e.u > LATE_US
        row[0] += 1
        row[1] += e.lost
    return table, without


def inside_outside(rows, inside=INSIDE):
    """((sent, lost) inside, (sent, lost) outside); the same for the peer's ACKs."""
    middle, rest = rows[EDGE - inside:EDGE + inside], rows[:EDGE - inside] + rows[EDGE + inside:]
    return [tuple(sum(r[k] for r in part) for k in range(4)) for part in (middle, rest)]


def slot_middle(rows, reach=6):
    """Centre of the slot in ms, from the loss rates per bin above the rate outside it. Unlike the losses
    themselves it does not depend on how many transmissions fell into each bin."""
    _, (n, k, _, _) = inside_outside(rows, reach)
    base = k / n if n else 0.0
    rates = [(b + .5, r[1] / r[0] - base) for b, r in enumerate(rows, -EDGE) if -reach <= b < reach and r[0]]
    total = sum(r for _, r in rates)
    return sum(b * r for b, r in rates) / total if total > 0 else None


def drift(centres, start, end):
    """Centres in windows that do not overlap: (time, centre unwrapped, n, error). And the straight
    line through them by weighted least squares: slope in ppm, its error, chi2, df."""
    points, t = [], start + centres.window
    while t < end:
        c = centres.at(t)
        if c:
            y = c[0]
            if points:
                y = points[-1][1] + apart(y, points[-1][1], centres.period)
            points.append((t, y, c[1], max(c[2], 1.0)))
        t += 2 * centres.window
    if len(points) < 3:
        return points, None
    w = [1 / p[3] ** 2 for p in points]
    mt = sum(a * p[0] for a, p in zip(w, points)) / sum(w)
    my = sum(a * p[1] for a, p in zip(w, points)) / sum(w)
    stt = sum(a * (p[0] - mt) ** 2 for a, p in zip(w, points))
    slope = sum(a * (p[0] - mt) * (p[1] - my) for a, p in zip(w, points)) / stt
    chi2 = sum(a * (p[1] - my - slope * (p[0] - mt)) ** 2 for a, p in zip(w, points))
    return points, (slope * 1e6, 1e6 / math.sqrt(stt), chi2, len(points) - 2)


def pair_differences(first, second, period):
    """Start differences modulo the period, second - first, of pairs up to 20 s apart. If both lists are
    the same one, each pair once, later - earlier."""
    same, out = first is second, []
    for i, a in enumerate(first):
        low = i + 1 if same else bisect.bisect_left(second, a - PAIR_US)
        for b in second[low:bisect.bisect_right(second, a + PAIR_US)]:
            out.append(apart(b, a, period))
    return out


def half_ms(differences):
    count = collections.Counter(math.floor(d / 500) for d in differences)
    return [count[i] for i in range(-PAIR_BINS, PAIR_BINS)]


# ---- report ------------------------------------------------------------------------------------

def share(k, n, digits=2):
    return f"{k} of {n} = {100 * k / n:.{digits}f} %" if n else f"{k} of 0"


def row(label, cells):
    print(f"  {label:<12}" + "".join(f"{c:>6}" for c in cells))


def percent(k, n):
    return f"{100 * k / n:.1f}" if n else "-"


def find_period(sent, lost, low, high, seed):
    """Print the scan. Returns the period in us, or None if no class has a significant one."""
    rng, found = random.Random(seed), []
    for kind in KINDS:
        times = lost[kind]
        if len(times) < MIN_LOSSES:
            print(f"  {kind}: {len(times)} lost, {MIN_LOSSES} needed for a scan")
            continue
        span = times[-1] - times[0]
        n = independent(span, low, high)
        peaks = sorted(((excess(times, sent[kind], p), z, p)
                        for z, p in scan(times, low, high, span, CANDIDATES)), reverse=True)[:SHOWN]
        thin = scan(sorted(rng.sample(sent[kind], len(times))), low, high, span, 1)[0]
        level = next(z / 10 for z in range(10, 10000) if corrected(z / 10, n) <= SIGNIFICANT)
        print(f"  {kind}: n={len(times)}, span {span / 1e6:.1f} s, N = {n:.0f} independent periods, "
              f"p = {SIGNIFICANT} at {level:.1f}; thinned traffic: largest z {thin[0]:.1f} "
              f"at {thin[1] / 1e3:.4f} ms")
        other = KINDS[kind == "frame"]
        for beyond, z, p in peaks:
            print(f"    {p / 1e3:10.4f} ms  z {z:6.1f}  excess {beyond:6.1f}  p {corrected(beyond, n):8.2g}   "
                  f"z of lost {other}s {rayleigh(lost[other], p):6.1f}   "
                  f"z of all {len(sent[kind])} {kind}s {rayleigh(sent[kind], p):6.1f}")
        beyond, z, p = peaks[0]
        if corrected(beyond, n) <= SIGNIFICANT:
            base = fundamental(times, sent[kind], p, high)
            print(f"    period: {base / 1e3:.4f} ms (z {rayleigh(times, base):.1f}), "
                  f"{base / p:.2f} x the strongest peak")
            found.append((beyond, base))
        else:
            print("    no significant period")
    if not found:
        return None
    classes = [lost[k] for k in KINDS if lost[k]]
    both = sorted(t for c in classes for t in c)
    return refine(classes, max(found)[1], both[-1] - both[0])[1]


def report(session, args):
    events, tally = session_events(session)
    sent = {k: [e.t for e in events if e.kind == k] for k in KINDS}
    lost = {k: [e.t for e in events if e.kind == k and e.lost] for k in KINDS}
    print(f"\n=== session at {session.offset:.1f} s, {len(session.records)} records, began: "
          f"{session.reason}; mode={session.config.mode} ver={session.config.ver} ===")
    print("EVENTS")
    print(f"  frame: first attempts {len(sent['frame'])}: acknowledged {tally['acked']}, no ACK and only "
          f"noise {share(tally['lost'], len(sent['frame']))}, failed otherwise {tally['other']}; "
          f"aborted, left out: {tally['aborted']}")
    print(f"  ack: trials {len(sent['ack'])}, followed by a MAC retry "
          f"{share(len(lost['ack']), len(sent['ack']))}; arm offsets "
          + ("from the XP line" if session.config.arms else "unknown (no XP line), taken as 0"))
    if not lost["frame"] and not lost["ack"]:
        print("  nothing lost")
        return
    t0 = events[0].t
    print("PERIOD")
    if args.period_ms:
        period = args.period_ms * 1e3
        print(f"  given: {args.period_ms} ms, no scan; p for one period is exp(-z)")
    else:
        period = find_period(sent, lost, args.min_ms * 1e3, args.max_ms * 1e3, args.seed)
        if not period:
            return
    print(f"  used below: {period / 1e3:.4f} ms. z there and at fractions and multiples of it:")
    factors = [(f"1/{k}", 1 / k) for k in (5, 4, 3, 2)] + [(str(k), k) for k in (1, 2, 3, 4, 5, 6, 8, 10)]
    row("x period", [name for name, _ in factors])
    for name, group in (("lost", lost), ("all", sent)):
        for kind in KINDS:
            row(f"{kind} {name}", [f"{rayleigh(group[kind], f * period):.1f}" for _, f in factors])

    centres = Centres(lost["frame"] + lost["ack"], period, args.window_s * 1e6)
    table, without = slot_table(events, centres)
    print(f"SLOT: start against the local centre (losses of both kinds within {args.window_s:g} s, not the "
          f"event itself)")
    for kind in KINDS:
        print(f"  {kind}: no usable centre for {without[kind][0]} sent, {without[kind][1]} lost")
    row("from, ms", ["less"] + list(range(1 - EDGE, EDGE - 1)) + ["more"])
    for kind in KINDS:
        rows = table[kind]
        row(f"{kind} sent", [r[0] for r in rows])
        row(f"{kind} lost", [r[1] for r in rows])
        row(f"{kind} %", [percent(r[1], r[0]) for r in rows])
    rows = table["frame"]
    row("peer's ACKs", [r[2] for r in rows])
    row(f"> {LATE_US} us", [r[3] for r in rows])
    row("late %", [percent(r[3], r[2]) for r in rows])
    print(f"  inside = {-INSIDE} to {INSIDE} ms = {200e3 * INSIDE / period:.1f} % of the time")
    for kind in KINDS:
        (n, k, m, late), (n2, k2, m2, late2) = inside_outside(table[kind])
        print(f"  {kind} lost: inside {share(k, n)}, outside {share(k2, n2)}; "
              f"{share(k, k + k2, 0)} of the losses are inside")
        if kind == "frame":
            print(f"  peer's ACK late: inside {share(late, m)}, outside {share(late2, m2)}")

    middles = [slot_middle(table[kind]) for kind in KINDS]
    if None not in middles:
        print(f"  middle of the slot by loss rate: frame {middles[0]:+.2f} ms, ack {middles[1]:+.2f} ms")

    print("DRIFT of the centre against the board's clock, windows that do not overlap")
    points, fit = drift(centres, t0, events[-1].t)
    before = None
    for t, y, n, error in points:
        step = ""
        if before:
            dt = t - before[0]
            step = (f"  {1e6 * (y - before[1]) / dt:+7.1f} +- {1e6 * math.hypot(error, before[3]) / dt:.1f} ppm"
                    + ("  (after a gap: whole periods may be missing)"
                       if dt > 2.5 * centres.window else ""))
        print(f"  {(t - t0) / 1e6:7.0f} s  {y / 1e3:8.2f} +- {error / 1e3:.2f} ms  n={n:<4}{step}")
        before = t, y, n, error
    if fit:
        slope, error, chi2, df = fit
        print(f"  straight line: {slope:+.2f} +- {error:.2f} ppm, period {period * (1 + slope / 1e6) / 1e3:.4f}"
              f" ms; constant period: chi2 {chi2:.1f} for {df} df, p = {xp.chi2_sf(chi2, df):.2g}")
    else:
        print("  fewer than 3 usable windows")

    print(f"FINE STRUCTURE: differences of starts modulo the period, pairs up to {PAIR_US / 1e6:g} s apart, "
          "bins of 0.5 ms")
    print("  " + " " * 27 + "".join(f"{i / 2:>5g}" if i % 2 == 0 else " " * 5
                                    for i in range(-PAIR_BINS, PAIR_BINS)))
    f, a = lost["frame"], lost["ack"]
    middle = {}
    for label, x, y in (("frame, later - earlier", f, f), ("ack, later - earlier", a, a),
                        ("ack - frame", f, a)):
        d = pair_differences(x, y, period)
        near = [v for v in d if abs(v) < 500 * PAIR_BINS]
        print(f"  {label:<27}" + "".join(f"{c:>5}" for c in half_ms(d)))
        if near:
            middle[label] = xp.quantile(near, .5)
            print(f"  {'':<27}{len(near)} of {len(d)} pairs within {PAIR_BINS / 2:g} ms, quartiles "
                  + " ".join(f"{xp.quantile(near, q) / 1e3:+.2f}" for q in (.25, .5, .75)) + " ms")
    chance = pair_differences(f, sent["frame"], period)
    scale = len(f) / max(1, len(sent["frame"]))
    print(f"  {'any frame - lost frame':<27}" + "".join(f"{c * scale:>5.0f}" for c in half_ms(chance))
          + f"   (x {scale:.4f}: level without a slot, both orders)")
    if "ack - frame" in middle:
        extra = sum(e.air for e in events if e.kind == "frame" and e.lost) / len(f) - 352
        print(f"  ack - frame: median {middle['ack - frame'] / 1e3:+.2f} ms. Expected {extra / 2e3:+.2f} ms if any "
              f"overlap with the slot is fatal, {extra / 1e3:+.2f} ms if the end of the transmission counts")


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("file", metavar="FILE", help="written by serial_bridge.py --tap")
    p.add_argument("--min-ms", type=float, default=50)
    p.add_argument("--max-ms", type=float, default=1000)
    p.add_argument("--period-ms", type=float, help="use this period, do not scan")
    p.add_argument("--window-s", type=float, default=45, help="losses this near give the local centre")
    p.add_argument("--seed", type=int, default=1, help="for the thinned traffic")
    a = p.parse_args(argv)
    if not 0 < a.min_ms < a.max_ms or a.window_s <= 0 or (a.period_ms is not None and a.period_ms <= 0):
        p.error("0 < --min-ms < --max-ms, --window-s > 0 and --period-ms > 0 are needed")
    tap = xp.Tap()
    try:
        tap.load(a.file)
    except OSError as e:
        print(f"xp_period: {e}", file=sys.stderr)
        return 1
    tap.finish()
    sessions = [s for s in tap.sessions if any(r.kind in ("XA", "XD") for r in s.records)]
    print(f"tap: {len(sessions)} sessions with XA or XD, {tap.hdlc_errors} damaged HDLC frames, "
          f"{tap.damaged} damaged records, {sum(s.missing for s in sessions)} records missing")
    if not sessions:
        print("no XA or XD record found", file=sys.stderr)
        return 1
    for session in sessions:
        report(session, a)
    return 0


if __name__ == "__main__":
    sys.exit(main())
