#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Analyse a link experiment (firmware option SDR_RADIO_LINK_EXP) from serial_bridge.py --tap files.

    xp_analyze.py captures/run1.tap
    xp_analyze.py captures/run2.tap --blocks A:0-300,B:300-600,A:600-900,B:900-1200

Definitions
  repeat    an XA whose previous XA from the same address ended less than 100 ms earlier and carried
            the identical PSDU (same sequence number, length and FCS; the octets too when both
            received frames are in the tap). That is a MAC retry: the peer did not get our ACK.
  trial     an XA with x=1 (ACK sent) that is not itself a repeat and whose next record number n is
            in the tap. A lost record therefore removes a trial, whatever its outcome was.
  miss      a trial whose next XA from the same address is a repeat of it.
  control   the arms with the same settings as arm 0; arms 0, 1 and 2 in mode 0 or without an XP line.
  session   records between two restarts of the firmware. Minute blocks are counted per session. A jump
            of the record time is a gap in one session (its records count as missing) if the 64-bit
            time of the received frames or up= in the XP line goes on after it.
Sessions are pooled only if their XP lines are equal; otherwise each build is reported separately.

Retry gaps (only if XD records carry h, the extra wait before a retry after a missing ACK)
  frame     the XD records of one frame of ours, attempts 1, 2, ... without a hole. An attempt fails unless
            its outcome is k. Frames with outcome x (switched off) are left out.
  ended     a frame whose last attempt is known: acknowledged, or followed by another frame with no record
            missing between. Attempts per frame and "never acknowledged" count these only.
  delay     from the start of the first attempt to the end of the acknowledged attempt (our frame, not the
            ACK). Backoffs before the first attempt are not in it, nor are frames never acknowledged.
  The gap is drawn before the first attempt, so frames and first-attempt failures must not depend on it.
  If they do, the run is rejected.

Verdict
  REJECT    a validity check failed.
  accepted  the share of missing records, the arm counts and A/A (if there are several control arms) were
            all evaluated and passed, the arm settings are known and the received frames are in the tap.
  otherwise "not enough data to judge", with the checks that could not be made.

Statistics
  interval  Wilson score interval, 95 %.
  p         permutation test, exact: the arm labels of the trials of this arm and of the control are
            permuted within minute blocks, so the arm's miss count is a sum of independent
            hypergeometric counts, whose distribution is computed. p is the probability of a count at
            least as far from its mean as the observed one (both sides).
  p corr    Holm correction of p for the number of arms compared with the control.
Tests marked (sampled) draw --perm random permutations from --seed: p = (hits + 1) / (perm + 1).
"""
import argparse
import bisect
import collections
import itertools
import math
import os
import random
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from spinel_probe import (IS, LAST_STATUS, STREAM_DEBUG, STREAM_RAW, HdlcDecoder,  # noqa: E402
                          ProbeError, RxFrame, unpack_uint)

Z95 = 1.959963984540054
REPEAT_US = 100_000
NEAR_US = 5_000
BLOCK_US = 60_000_000
BACK_US = 500_000            # records are not strictly in time order, but never this far off
QUIET_US = 60_000_000
DEAF_US = 192 + 352 + 61     # turnaround + our ACK + longest switch back to receive
ACK_WAIT_US = 864            # ZB_ACK_WAIT_US
CYC_US = 240
FRESH_US = 35_000_000        # an XP line comes every 30 s
NOT_MEASURED = (127, -128)   # XP_NONE and ZB_DBM_INVALID in the firmware
# g is the END of the block with the most energy. The peer's ACK is on air from 192 to 544 us after our
# frame and a block lasts 64 us.
ACK_BLOCK_END_US = (192, 610)
MISSING_LIMIT, AA_LIMIT, JOIN_LIMIT = 0.005, 0.01, 0.95
SHORT_LEAD, LONG_TAIL = 1, 2

HEX = {"a", "f"}
REQUIRED = {"XA": "ntaqlfmx", "XD": "ntaqlrmy", "XB": "nt", "XF": "nt"}
OUTCOMES = "kbmoseqx"


# ---- statistics ------------------------------------------------------------------------------

def wilson(k, n, z=Z95):
    if not n:
        return 0.0, 1.0
    p, zz = k / n, z * z / n
    centre, half = p + zz / 2, z * math.sqrt(p * (1 - p) / n + zz / (4 * n))
    return max(0.0, (centre - half) / (1 + zz)), min(1.0, (centre + half) / (1 + zz))


def stratified_test(strata):
    """strata: (group size, group events, other size, other events) per block. Returns p, two-sided
    and exact, for the group's event count with the labels permuted within each block."""
    dist, low, seen, mean = [1.0], 0, 0, 0.0
    for na, ka, nb, kb in strata:
        n, k = na + nb, ka + kb
        seen += ka
        if not (na and nb and k):
            low += ka
            mean += ka
            continue
        mean += na * k / n
        first, last, total = max(0, k - nb), min(na, k), math.comb(n, k)
        pmf = [math.comb(na, i) * math.comb(nb, k - i) / total for i in range(first, last + 1)]
        new = [0.0] * (len(dist) + len(pmf) - 1)
        for i, x in enumerate(dist):
            if x:
                for j, y in enumerate(pmf):
                    new[i + j] += x * y
        dist, low = new, low + first
    limit = abs(seen - mean) - 1e-9
    return min(1.0, sum(x for i, x in enumerate(dist) if abs(low + i - mean) >= limit))


def holm(ps):
    out, worst = [0.0] * len(ps), 0.0
    for rank, i in enumerate(sorted(range(len(ps)), key=ps.__getitem__)):
        worst = max(worst, min(1.0, (len(ps) - rank) * ps[i]))
        out[i] = worst
    return out


def chi2_sf(x, df):
    """P(chi-square with df degrees of freedom > x)."""
    if x <= 0:
        return 1.0
    a, x = df / 2, x / 2
    scale = math.exp(a * math.log(x) - x - math.lgamma(a))
    if x < a + 1:                              # series for the lower tail
        term = total = 1 / a
        k = a
        while term > total * 1e-16:
            k += 1
            term *= x / k
            total += term
        return max(0.0, 1 - scale * total)
    b, c = x + 1 - a, 1e300                    # continued fraction for the upper tail
    d = h = 1 / b
    for i in range(1, 10000):
        an = -i * (i - a)
        b += 2
        d = 1 / (an * d + b)
        c = b + an / c
        h *= d * c
        if abs(d * c - 1) < 1e-15:
            break
    return scale * h


def homogeneity_test(blocks, rng, perm):
    """blocks: per minute a list of (arm, missed). Sampled test that all arms miss alike:
    sum over arms of (misses - expected)^2 / expected, labels permuted within blocks."""
    sizes, arms, seen = collections.Counter(), [], collections.Counter()
    for block in blocks:
        sizes.update(a for a, _ in block)
        seen.update(a for a, miss in block if miss)
        misses = sum(miss for _, miss in block)
        if misses:
            arms.append(([a for a, _ in block], misses))
    total = sum(seen.values())
    if len(sizes) < 2 or not total:
        return None
    expect = {a: total * n / sum(sizes.values()) for a, n in sizes.items()}

    def stat(count):
        return sum((count[a] - e) ** 2 / e for a, e in expect.items())

    limit, hits = stat(seen) - 1e-9, 0
    for _ in range(perm):
        count = collections.Counter()
        for labels, misses in arms:
            count.update(rng.sample(labels, misses))
        hits += stat(count) >= limit
    return (hits + 1) / (perm + 1)


def dispersion_test(blocks, rng, perm):
    """blocks: (trials, misses) per minute. Returns the index of dispersion (X^2 / df, 1 = Poisson)
    and a sampled one-sided p: the misses are scattered at random over all trials."""
    blocks = [b for b in blocks if b[0]]
    n, k = sum(b[0] for b in blocks), sum(b[1] for b in blocks)
    if len(blocks) < 2 or not k:
        return None, None
    expect = [b[0] * k / n for b in blocks]
    ends = list(itertools.accumulate(b[0] for b in blocks))

    def stat(counts):
        return sum((c - e) ** 2 / e for c, e in zip(counts, expect))

    seen, hits = stat([b[1] for b in blocks]), 0
    for _ in range(perm):
        counts = [0] * len(blocks)
        for i in rng.sample(range(n), k):
            counts[bisect.bisect_right(ends, i)] += 1
        hits += stat(counts) >= seen - 1e-9
    return seen / (len(blocks) - 1), (hits + 1) / (perm + 1)


def rank_sum_test(a, b):
    """Mann-Whitney, two-sided, normal approximation with tie correction."""
    n, m = len(a), len(b)
    if not n or not m:
        return None
    ca, cb = collections.Counter(a), collections.Counter(b)
    below = u = ties = 0
    for v in sorted(ca.keys() | cb.keys()):
        u += ca[v] * (below + cb[v] / 2)
        below += cb[v]
        t = ca[v] + cb[v]
        ties += t ** 3 - t
    size = n + m
    var = n * m / 12 * (size + 1 - ties / (size * (size - 1)))
    return 1.0 if var <= 0 else math.erfc(abs(u - n * m / 2) / math.sqrt(2 * var))


def block_test(a, b, rng, perm):
    """Difference of the means of two lists of block rates. All assignments of the blocks to the two
    labels are tried; above 200,000 of them, perm are sampled. Returns difference, p, exact."""
    pool, n = a + b, len(a)
    total = sum(pool)

    def diff(part):
        s = sum(part)
        return s / n - (total - s) / len(b)

    seen = diff(a)
    limit = abs(seen) - 1e-12
    count = math.comb(len(pool), n)
    if count <= 200_000:
        return seen, sum(abs(diff(c)) >= limit for c in itertools.combinations(pool, n)) / count, True
    hits = sum(abs(diff(rng.sample(pool, n))) >= limit for _ in range(perm))
    return seen, (hits + 1) / (perm + 1), False


def quantile(values, q):
    """Linear interpolation between order statistics."""
    values = sorted(values)
    pos = q * (len(values) - 1)
    i = int(pos)
    return values[i] + (pos - i) * (values[min(i + 1, len(values) - 1)] - values[i])


def spread(values):
    """n, minimum, quartiles and maximum, or None."""
    values = [v for v in values if v is not None]
    if not values:
        return None
    return dict(n=len(values), min=min(values), q1=quantile(values, .25), median=quantile(values, .5),
                q3=quantile(values, .75), max=max(values))


# ---- frames ----------------------------------------------------------------------------------

class Frame:
    """Received frame: MAC header, and the plain part of a Zigbee NWK and auxiliary header."""

    def __init__(self, raw):
        psdu = self.psdu = raw.psdu
        self.time = raw.timestamp                    # end of the SFD
        self.end = raw.timestamp + (1 + len(psdu)) * 32
        self.src = self.seq = self.dst = self.device = None
        self.nwk_src = self.nwk_seq = self.counter = None
        self.ack_request = False
        try:
            self._mac(psdu[:-2])
        except (IndexError, struct.error):
            pass
        self.fcs = int.from_bytes(psdu[-2:], "little")

    def _mac(self, d):
        fcf, = struct.unpack_from("<H", d)
        self.ack_request = bool(fcf & 0x20)
        dst_mode, src_mode, version = fcf >> 10 & 3, fcf >> 14, fcf >> 12 & 3
        if version > 1 or fcf & 7 == 2:              # 2015 format; ACK
            return
        self.seq, at = d[2], 3
        if dst_mode:
            size = 8 if dst_mode == 3 else 2
            self.dst = int.from_bytes(d[at + 2:at + 2 + size], "little")
            at += 2 + size
        if src_mode:
            at += 0 if fcf & 0x40 and dst_mode else 2
            size = 8 if src_mode == 3 else 2
            if len(d) < at + size:
                return
            self.src = int.from_bytes(d[at:at + size], "little")
            at += size
        self.device = self.src
        if fcf & 7 == 1 and not fcf & 8:
            self._nwk(d[at:])

    def _nwk(self, d):
        fcf, _, src, _, seq = struct.unpack_from("<HHHBB", d)
        if fcf & 3 > 1 or fcf >> 2 & 15 != 2:        # data or command, Zigbee PRO
            return
        self.nwk_src, self.nwk_seq, at = src, seq, 8
        at += 8 * (fcf >> 11 & 1) + 8 * (fcf >> 12 & 1) + (fcf >> 8 & 1)
        if fcf & 0x400:
            at += 2 + 2 * d[at]
        if fcf & 0x200:
            control, counter = struct.unpack_from("<BI", d, at)
            self.counter = counter
            if control & 0x20 and len(d) >= at + 13:  # the device that secured this hop
                self.device = int.from_bytes(d[at + 5:at + 13], "little")


# ---- tap file -> sessions ----------------------------------------------------------------------

class Record:
    def __init__(self, kind, fields):
        self.kind, self.f = kind, fields
        self.n, self.t = fields["n"], fields["t"]
        self.next_ok = False       # record n + 1 is in the tap
        self.frame = None
        self.repeat = None         # for XA: the repeat that followed
        self.retry = 0             # for XA: 0 = not a repeat

    def __getitem__(self, key):
        return self.f.get(key)


class Config:
    def __init__(self, fields=None):
        fields = fields or {}
        self.known = bool(fields)
        self.mode, self.trim, self.ver = (fields.get(k, "?") for k in ("mode", "trim", "ver"))
        self.text = fields.get("arms", "")
        try:
            self.arms = [tuple(int(v, 0) for v in arm.split(":")) for arm in self.text.split(",")]
            if any(len(arm) != 3 for arm in self.arms):
                raise ValueError
        except ValueError:
            self.arms = []
        gaps = fields.get("gaps", "")
        self.gaps = [int(v) for v in gaps.split(",") if v.isdecimal()]
        self.key = (self.mode, self.trim, self.text, self.ver, gaps)

    def arm(self, m):
        return self.arms[m] if m is not None and 0 <= m < len(self.arms) else (0, None, 0)

    def control(self):
        if self.mode == "0" or not self.arms:
            return [0, 1, 2]
        return [i for i, arm in enumerate(self.arms) if arm == self.arms[0]]


class Session:
    def __init__(self, source, reason, config):
        self.source, self.reason, self.config = source, reason, config
        self.records, self.frames = [], []
        self.missing = self.duplicates = 0
        self.last_t = self.last_raw = None    # 32-bit and 64-bit device time
        self.time = 0                         # unwrapped time of the last record
        self.xp_since = 0
        self.up = self.refused = 0            # from the XP line: seconds since boot, channel 13 refusals
        self.offset = 0.0                     # seconds from the first record of the first session
        self.clock = None                     # last 64-bit device time seen (received frame, XP up=)
        self.shift = None                     # 64-bit device time - unwrapped record time, once known
        self.jump = None                      # (time step, step of n) if it began with a jump of the time

    def align(self, clock=None):
        """Find the multiple of 2^32 us that the 32-bit record times lack."""
        if clock is not None:
            self.clock = clock
        if self.shift is None and self.clock is not None and self.records:
            self.shift = max(0, round((self.clock - self.time) / 2**32)) << 32

    def continues(self, before):
        """Did the device clock go on from the session before? None if nothing tells."""
        if self.shift is None:
            return None
        return self.shift + self.records[0].t >= (before.shift or 0) + before.time - BACK_US

    def append(self, other):
        """Take in the session that began with a jump of the time although the firmware ran on."""
        step, step_n = other.jump
        gap = step % 2**32
        if self.shift is not None:            # may be longer than the 71 min of the 32-bit time
            gap = other.shift + other.records[0].t - self.shift - self.time
        move = self.time + gap - other.records[0].t
        if step_n == 1:
            self.records[-1].next_ok = True
        self.missing += (step_n - 1 & 0xFFFF) + other.missing
        self.duplicates += other.duplicates
        for frame in other.frames:
            frame.pos += len(self.records)
        for record in other.records:
            record.t += move
        self.records += other.records
        self.frames += other.frames
        self.time = other.time + move
        self.shift = other.shift - move
        self.refused = max(self.refused, other.refused)

    def seconds(self, record):
        return self.offset + (record.t - self.records[0].t) / 1e6


def parse_line(text):
    """(kind, fields) of a record line, None for other text. ValueError if damaged."""
    kind, _, rest = text.strip().partition(" ")
    if kind != "XP" and kind not in REQUIRED:
        return None
    fields = dict(item.split("=", 1) for item in rest.split() if "=" in item)
    if kind == "XP":
        return kind, fields
    out = {}
    for key, value in fields.items():
        try:
            out[key] = value if key == "y" else int(value, 16 if key in HEX else 10)
        except ValueError:
            if key in REQUIRED[kind]:
                raise
    if any(key not in out for key in REQUIRED[kind]):
        raise ValueError("field missing")
    return kind, out


class Tap:
    def __init__(self):
        self.sessions = []
        self.hdlc_errors = self.damaged = self.bad_frames = self.resets = 0

    def _start(self, reason, config=None):
        source = self.sessions[-1].source if self.sessions else ""
        if config is None:
            config = self.sessions[-1].config if self.sessions else Config()
        self.sessions.append(Session(source, reason, config))

    def load(self, path):
        self.sessions.append(Session(path, "start of file", Config()))
        decoder = HdlcDecoder()
        with open(path, "rb") as f:
            while data := f.read(1 << 16):
                for frame in decoder.feed(data):
                    self._frame(frame)
        self.hdlc_errors += decoder.errors

    def _frame(self, frame):
        if len(frame) < 3 or frame[0] != 0x80 or frame[1] != IS:
            return
        try:
            prop, value = unpack_uint(frame[2:])
            if prop == STREAM_RAW:
                self._raw(Frame(RxFrame(value)))
            elif prop == LAST_STATUS:
                self.resets += 112 <= unpack_uint(value)[0] <= 120
            elif prop == STREAM_DEBUG:
                for line in value.rstrip(b"\0").decode("utf-8", "replace").splitlines():
                    self._line(line)
        except ProbeError:
            self.bad_frames += 1

    def _raw(self, frame):
        s = self.sessions[-1]
        if s.last_raw is not None and frame.time < s.last_raw - BACK_US:
            self._start("received frame time went back")
            s = self.sessions[-1]
        s.last_raw = frame.time
        s.align(frame.time)
        frame.pos = len(s.records)
        s.frames.append(frame)

    def _line(self, text):
        try:
            parsed = parse_line(text)
        except ValueError:
            self.damaged += 1          # its n counts as missing
            return
        if not parsed:
            return
        kind, fields = parsed
        s = self.sessions[-1]
        if kind == "XP":
            config = Config(fields)
            up, refused = (int(fields.get(k, "0")) if fields.get(k, "0").isdecimal() else 0
                           for k in ("up", "refused"))
            if up < s.up:
                self._start("XP line shows a restart")
                s = self.sessions[-1]
            if not s.config.known:
                s.config = config
            elif config.key != s.config.key:
                self._start("XP line changed", config)
            s = self.sessions[-1]
            s.xp_since += 1
            s.up, s.refused = up, refused
            if "up" in fields:
                s.align(up * 1_000_000)
            return
        t = fields["t"]
        if s.last_t is not None:
            step = ((t - s.last_t + 0x80000000) & 0xFFFFFFFF) - 0x80000000
            step_n = (fields["n"] - s.records[-1].n) & 0xFFFF
            # After more than 36 min a restart looks like a jump forward. A true pause has an XP line
            # every 30 s; accept half of them.
            if step < -BACK_US or (step > QUIET_US and step_n != 1 and s.xp_since < step / 60e6):
                # finish() joins the two again if the 64-bit device time shows that there was no restart.
                # It may have come just before this record, or comes later.
                clock = s.clock
                self._start("record time went back" if step < 0 else "record time jumped")
                s = self.sessions[-1]
                s.jump = step, step_n
                if clock is not None and (t - clock + FRESH_US) & 0xFFFFFFFF < 2 * FRESH_US:
                    s.clock = clock
        if s.last_t is None:
            s.time = t
        else:
            s.time += step
            if step_n == 1:
                s.records[-1].next_ok = True
            elif step_n == 0:
                s.duplicates += 1
            else:
                s.missing += step_n - 1
        s.last_t, s.xp_since = t, 0
        fields["t"] = s.time
        s.records.append(Record(kind, fields))
        s.align()

    def finish(self):
        sessions = []
        for s in self.sessions:
            if s.jump:
                before = sessions[-1]
                on = s.continues(before)
                if on and s.config.key == before.config.key:
                    before.append(s)
                    continue
                if on is not None or s.jump[0] < 0:
                    s.jump = None              # a restart
            sessions.append(s)
        self.sessions = [s for s in sessions if s.records or s.frames]
        end = 0.0
        for s in self.sessions:
            s.offset = end
            if s.records:
                end = max(s.seconds(r) for r in s.records)
            join(s)
            link_repeats(s)
        return self


def join(session):
    """Give each XA its received frame: same source, sequence number, length and FCS. First by time
    (both clocks are the same), then the nearest in file order within 200 records."""
    index = collections.defaultdict(list)
    for frame in session.frames:
        if frame.src is not None:
            index[frame.src & 0xFFFF, frame.seq, len(frame.psdu), frame.fcs].append(frame)
    acks = [(i, r) for i, r in enumerate(session.records) if r.kind == "XA"]

    def candidates(r):
        key, f = (r["a"], r["q"], r["l"]), r["f"]
        # The octet order in which f is printed is not specified: accept both.
        return index.get(key + (f,)) or index.get(key + (f >> 8 | (f & 255) << 8,)) or []

    for by_time in (True, False):
        for i, r in acks:
            found = [] if r.frame else candidates(r)
            pairs = []
            for frame in found:
                off = abs(((frame.end - r.t + 0x80000000) & 0xFFFFFFFF) - 0x80000000)
                distance = off if by_time else abs(frame.pos - i)
                if distance <= (500 if by_time else 200):
                    pairs.append((distance, frame.time, frame))
            if pairs:
                r.frame = min(pairs, key=lambda p: p[:2])[2]
                found.remove(r.frame)


def identical(a, b):
    if any(a[k] != b[k] for k in "qlf"):
        return False
    return not (a.frame and b.frame) or a.frame.psdu == b.frame.psdu


def link_repeats(session):
    """Classify consecutive XA of one address less than 100 ms apart."""
    session.pairs = []
    last = {}
    for r in session.records:
        if r.kind != "XA":
            continue
        before, last[r["a"]] = last.get(r["a"]), r
        if not before or not 0 < r.t - before.t < REPEAT_US:
            continue
        if identical(before, r):
            before.repeat, r.retry, kind = r, before.retry + 1, "a"
        elif not (before.frame and r.frame):
            kind = "unknown"
        elif (r.frame.counter is not None and r.frame.counter == before.frame.counter
              and r.frame.device == before.frame.device and r["q"] != before["q"]):
            kind = "b"
        else:
            kind = "c"
        session.pairs.append((kind, before, r))


# ---- analysis ----------------------------------------------------------------------------------

def is_trial(r):
    return r.kind == "XA" and r["x"] == 1 and not r.retry and r.next_ok


def strata(items, group, control):
    """items: (block, label, event). Per-block counts of labels in group and in control."""
    out = collections.defaultdict(lambda: [0, 0, 0, 0])
    for block, label, event in items:
        at = 0 if label in group else 2 if label in control else None
        if at is not None:
            out[block][at] += 1
            out[block][at + 1] += bool(event)
    return [tuple(v) for _, v in sorted(out.items())]


def compare(items, groups, control):
    """Rows for the control and each group: n, events, rate, interval, difference, p, corrected p."""
    rows = []
    for group in [control] + groups:
        events = [e for _, label, e in items if label in group]
        n, k = len(events), sum(map(bool, events))
        rows.append(dict(group=group, n=n, k=k, rate=k / n if n else None, ci=wilson(k, n),
                         diff=None, p=None, p_corr=None))
    base = rows[0]["rate"]
    tested = [r for r in rows[1:] if r["n"] and base is not None]
    for r in tested:
        r["diff"] = r["rate"] - base
        r["p"] = stratified_test(strata(items, r["group"], control))
    for r, p in zip(tested, holm([r["p"] for r in tested])):
        r["p_corr"] = p
    return rows


def neighbours(session, trials):
    """Per trial and record kind: neighbours up to 5 ms before and after the end of the frame."""
    out = {}
    for kind in ("XF", "XB", "XD"):
        records = sorted((r for r in session.records if r.kind == kind), key=lambda r: r.t)
        times = [r.t for r in records]
        for trial in trials:
            low = bisect.bisect_left(times, trial.t - NEAR_US)
            mid = bisect.bisect_right(times, trial.t)
            high = bisect.bisect_right(times, trial.t + NEAR_US)
            out[trial, kind] = records[low:mid], records[mid:high]
    return out


def tx_rows(records, label):
    """Outcome counts of XD records by label(record); success = k / (all but x)."""
    rows = collections.defaultdict(collections.Counter)
    for r in records:
        rows[label(r)][r["y"]] += 1
    out = []
    for key, count in sorted(rows.items(), key=lambda kv: (kv[0] is None, kv[0])):
        n = sum(count.values()) - count["x"]
        out.append(dict(key=key, count=count, n=n, rate=count["k"] / n if n else None,
                        ci=wilson(count["k"], n)))
    return out


def verdict(res, records):
    """Reasons to reject the run, and the validity checks that could not be made."""
    reject, unchecked = [], []
    if res["missing_share"] > MISSING_LIMIT:
        reject.append(f"{100 * res['missing_share']:.2f} % of the records are missing "
                      f"(limit {100 * MISSING_LIMIT:g} %)")
    elif res["jumps"]:
        unchecked.append("missing records: loss or restart at a jump of the record time")
    elif (records + res["missing"]) * MISSING_LIMIT < 1:
        unchecked.append(f"missing records: {records} records, {math.ceil(1 / MISSING_LIMIT)} needed")
    if res["uneven_p"] is None:
        unchecked.append(f"arm counts: {sum(res['drawn'])} ACKs, {5 * len(res['drawn'])} needed")
    elif res["uneven_p"] < 0.001:
        reject.append(f"arm counts are uneven (p = {res['uneven_p']:.2g})")
    arms = len(res["control"])
    if res["aa_p"] is not None and res["aa_p"] < AA_LIMIT:
        reject.append(f"the control arms differ from each other (p = {res['aa_p']:.2g})")
    elif arms > 1:
        # All k misses in one of the arms has p = arms^(1 - k): with fewer, the check cannot fail
        need = next(k for k in itertools.count(2) if arms ** (1 - k) < AA_LIMIT)
        misses = res["arms"][0]["k"]
        if res["aa_p"] is None or misses < need:
            unchecked.append(f"A/A: {misses} misses in the control arms, {need} needed")
    if not res["config"].known:
        unchecked.append("arm settings: no XP line")
    joined, acks = res["joined"]
    if joined < JOIN_LIMIT * acks:
        unchecked.append(f"received frames: only {joined} of {acks} XA have theirs in the tap "
                         f"({100 * JOIN_LIMIT:g} % needed)")
    return reject, unchecked


class Sent:
    """One frame of ours: its XD records, attempts 1, 2, ... as far as they follow without a hole."""

    def __init__(self, first):
        self.records, self.gap = [first], first["h"]
        self.holed = False          # a later attempt was seen, but not all before it
        self.ended = first["y"] == "k"

    def takes(self, r):
        return all(self.records[0][k] == r[k] for k in "aqlh")

    @property
    def start(self):                # of the first attempt on air
        return self.records[0].t - (6 + self.records[0]["l"]) * 32

    @property
    def acked(self):
        return self.records[-1]["y"] == "k"


def sent_frames(session):
    """The frames of ours whose first attempt is in the tap and says which gap it had."""
    out, current, whole = [], None, True
    for r in session.records:
        if r.kind == "XD":
            if r["r"] != 1 and current and current.takes(r):
                if r["r"] == current.records[-1]["r"] + 1 and not current.holed:
                    current.records.append(r)
                    current.ended = r["y"] == "k"
                else:
                    current.holed = True
            else:
                if current and whole and not current.holed:
                    current.ended = True
                current = Sent(r) if r["r"] == 1 and r["h"] is not None else None
                if current:
                    out.append(current)
            whole = True
        whole = whole and r.next_ok
    return [f for f in out if all(r["y"] != "x" for r in f.records)]


def analyse_gaps(sessions, block, cfg, rng, perm):
    """Results per retry gap, or None if no XD record has h."""
    frames = [f for s in sessions for f in sent_frames(s)]
    if not frames:
        return None
    gaps = sorted({f.gap for f in frames} | set(cfg.gaps))
    control, others = [gaps[0]], [[g] for g in gaps[1:]]

    def table(chosen, event):
        return compare([(block[f.records[0]], f.gap, event(f)) for f in chosen], others, control)

    def failed(r):
        return r["y"] != "k"

    res = dict(gaps=gaps, frames=len(frames))
    res["count"] = [sum(f.gap == g for f in frames) for g in gaps]
    res["uneven_p"] = None
    if len(gaps) > 1 and len(frames) >= 5 * len(gaps):
        share = len(frames) / len(gaps)
        res["uneven_p"] = chi2_sf(sum((n - share) ** 2 for n in res["count"]) / share, len(gaps) - 1)
    res["first"] = table(frames, lambda f: failed(f.records[0]))
    by_block = collections.defaultdict(list)
    for f in frames:
        by_block[block[f.records[0]]].append((f.gap, failed(f.records[0])))
    res["first_p"] = homogeneity_test(by_block.values(), rng, perm)
    retried = [f for f in frames if len(f.records) > 1]
    res["second"] = table(retried, lambda f: failed(f.records[1]))
    ended = [f for f in frames if f.ended]
    res["never"] = table(ended, lambda f: not f.acked)
    res["rows"] = []
    for g in gaps:
        mine = [f for f in ended if f.gap == g]
        acked = [f for f in mine if f.acked]
        apart = [f.records[1].t - f.records[0].t for f in retried if f.gap == g]
        # The end of the first attempt, the wait for its ACK and the gap come before attempt 2 can start.
        # The two times are rounded to 1 us each.
        early = sum(f.records[1].t - f.start < 2 * (6 + f.records[0]["l"]) * 32 + ACK_WAIT_US + g - 2
                    for f in retried if f.gap == g)
        delays = {name: [f.records[-1].t - f.start for f in acked if not again or len(f.records) > 1]
                  for name, again in (("all", False), ("retried", True))}
        res["rows"].append(dict(
            gap=g, attempts=collections.Counter(len(f.records) for f in mine), ended=len(mine),
            open=sum(f.gap == g for f in frames) - len(mine),
            single=sum(len(f.records) == 1 and not f.acked for f in mine),
            apart=spread(apart), early=early,
            delay={name: dict(n=len(d), median=quantile(d, .5), p90=quantile(d, .9), p99=quantile(d, .99),
                              mean=sum(d) / len(d)) if d else None for name, d in delays.items()}))
    res["reject"] = []
    if res["uneven_p"] is not None and res["uneven_p"] < 0.001:
        res["reject"].append(f"the retry gaps were drawn unevenly (p = {res['uneven_p']:.2g})")
    if res["first_p"] is not None and res["first_p"] < AA_LIMIT:
        res["reject"].append(f"first attempts fail differently per retry gap (p = {res['first_p']:.2g})")
    early = sum(row["early"] for row in res["rows"])
    if early:
        res["reject"].append(f"{early} second attempts started before their retry gap was over")
    return res


def analyse_group(sessions, rng, perm):
    """All results for sessions with one configuration."""
    cfg = sessions[0].config
    records = [r for s in sessions for r in s.records]
    acks = [r for r in records if r.kind == "XA"]
    block = {r: (i, (r.t - s.records[0].t) // BLOCK_US)
             for i, s in enumerate(sessions) for r in s.records}
    trials = [r for r in acks if is_trial(r)]
    misses = [r for r in trials if r.repeat]
    items = [(block[r], r["m"], r.repeat is not None) for r in trials]
    control = cfg.control()
    arms = range(max([len(cfg.arms) or 3] + [r["m"] + 1 for r in acks]))
    groups = collections.defaultdict(list)       # treatments with equal settings belong together
    for m in arms:
        if m not in control:
            groups[m if cfg.mode == "0" or m >= len(cfg.arms) else cfg.arms[m]].append(m)
    res = dict(config=cfg, sessions=sessions, trials=trials, misses=misses, control=control)
    res["kinds"] = collections.Counter(r.kind for r in records)
    res["x"] = collections.Counter(r["x"] for r in acks)
    res["originals"] = sum(r["x"] == 1 and not r.retry for r in acks)
    res["arms"] = compare(items, list(groups.values()), control)

    # ACKs to repeats, by how often the frame had already been repeated
    res["repeats"] = []
    for retry in sorted({r.retry for r in acks} - {0}):
        sent = [r for r in acks if r.retry == retry and r["x"] == 1 and r.next_ok]
        res["repeats"].append((retry, len(sent), sum(r.repeat is not None for r in sent)))
    for row in res["arms"]:
        sent = [r for r in acks if r.retry and r["x"] == 1 and r.next_ok and r["m"] in row["group"]]
        row["repeat_acks"], row["repeat_misses"] = len(sent), sum(r.repeat is not None for r in sent)

    # Validity
    missing = sum(s.missing for s in sessions)
    res["missing"], res["missing_share"] = missing, missing / max(1, missing + len(records))
    res["duplicates"] = sum(s.duplicates for s in sessions)
    drawn = collections.Counter(r["m"] for r in acks if r["x"] != 2)
    res["drawn"] = [drawn[m] for m in (range(len(cfg.arms)) if cfg.arms else arms)]
    if any(m >= len(res["drawn"]) for m in drawn):
        res["drawn"] = [drawn[m] for m in arms]
    total, count = sum(res["drawn"]), len(res["drawn"])
    res["uneven_p"] = None
    if count > 1 and total >= 5 * count:
        chi2 = sum((d - total / count) ** 2 for d in res["drawn"]) * count / total
        res["uneven_p"] = chi2_sf(chi2, count - 1)
    by_block = collections.defaultdict(list)
    for b, m, miss in items:
        by_block[b].append((m, miss))
    res["aa"] = compare(items, [[m] for m in control], [])[1:]
    res["aa_p"] = homogeneity_test([[x for x in v if x[0] in control] for v in by_block.values()],
                                   rng, perm)
    joinable = [r for r in acks if r["x"] != 2]
    res["joined"] = sum(r.frame is not None for r in joinable), len(joinable)
    res["jumps"] = [s.jump for s in sessions if s.jump]
    res["reject"], res["unchecked"] = verdict(res, len(records))
    res["retry"] = analyse_gaps(sessions, block, cfg, rng, perm)
    if res["retry"]:
        res["reject"] += res["retry"]["reject"]

    # Clustering
    minutes = [(len(v), sum(m for _, m in v)) for v in by_block.values()]
    res["minutes"] = minutes
    rate = len(misses) / len(trials) if trials else 0
    top = max([m for _, m in minutes], default=0)
    res["poisson"] = [(k, sum(m == k for _, m in minutes),
                       sum(math.exp(-n * rate) * (n * rate) ** k / math.factorial(k) for n, _ in minutes))
                      for k in range(top + 1)] if top <= 150 else []
    res["dispersion"], res["dispersion_p"] = dispersion_test(minutes, rng, perm)

    # Missed against accepted
    res["contrast"] = {}
    for key, name in (("p", "post-ACK energy, dBm"), ("c", "carrier offset, kHz"), ("i", "RSSI, dBm")):
        got = [[r[key] for r in trials if (r.repeat is not None) == missed
                and r[key] is not None and (key == "c" or r[key] not in NOT_MEASURED)]
               for missed in (True, False)]
        left_out = len(misses) - len(got[0]), len(trials) - len(misses) - len(got[1])
        res["contrast"][key] = (name, spread(got[0]), spread(got[1]), rank_sum_test(*got), left_out)

    # Timing of the ACKs. The firmware writes 0 for what it did not measure: k, e and w of a withheld
    # ACK (x=2), k and w if the front end failed or channel 13 was refused, e if nothing was armed (x=0).
    sent = [r for r in acks if r["x"] == 1]
    normal = [r for r in acks if not cfg.arm(r["m"])[2] & SHORT_LEAD and r["x"] != 2
              and (r["x"] == 1 or r["k"] or r["w"])]
    values = res["timing"] = {"k": spread(r["k"] for r in normal), "e": spread(r["e"] for r in sent),
                              "d": spread(r["d"] for r in acks)}
    tails = collections.defaultdict(list)
    for r in sent:
        if r["w"] is not None:
            tails[bool(cfg.arm(r["m"])[2] & LONG_TAIL)].append(r["w"])
    for long_tail, got in sorted(tails.items()):
        values["w long tail" if long_tail else "w"] = spread(got)

    def number(rows, key, bad):
        return sum(r[key] is not None and bad(r[key]) for r in rows)

    res["outliers"] = {
        "k above 125 us (short-lead arms left out)": number(normal, "k", lambda v: v > 125),
        "k below 0 us (short-lead arms left out)": number(normal, "k", lambda v: v < 0),
        "d below 0 or above 70 us": number(acks, "d", lambda v: not 0 <= v <= 70),
        "e beyond +-240 cycles (1 us)": number(sent, "e", lambda v: abs(v) > 240),
        "x not 1": sum(r["x"] != 1 for r in acks),
    }

    # Repeat gap
    pairs = [p for s in sessions for p in s.pairs]
    res["pairs"] = collections.Counter(kind for kind, _, _ in pairs)
    res["gaps"] = [r.t - before.t - (6 + r["l"]) * 32 for kind, before, r in pairs if kind == "a"]
    res["deaf"] = []
    if res["gaps"]:
        for offset in sorted({cfg.arm(m)[0] for m in arms}):
            if DEAF_US + offset + 200 > min(res["gaps"]):
                res["deaf"].append((offset, DEAF_US + offset))

    # Neighbours
    near = {}
    for s in sessions:
        near.update(neighbours(s, [r for r in s.records if is_trial(r)]))
    res["near"], res["near_rows"] = near, []
    for kind in ("XF", "XB", "XD"):
        for name, sides in (("before", (0,)), ("after", (1,)), ("either", (0, 1))):
            has = {r: any(near[r, kind][i] for i in sides) for r in trials}
            hit = [sum(has[r] for r in trials if (r.repeat is not None) == missed)
                   for missed in (True, False)]
            p = stratified_test(strata([(block[r], has[r], r.repeat) for r in trials], [True], [False]))
            res["near_rows"].append((kind, name, hit[0], hit[1], p))

    # Our data frames
    data = [r for r in records if r.kind == "XD" and r["y"] in OUTCOMES]
    first = [r for r in data if r["r"] == 1]
    res["tx"] = {
        "attempt": tx_rows(data, lambda r: r["r"]),
        "step, attempt 1": tx_rows(first, lambda r: cfg.arm(r["m"])[1]),
        "PSDU length, attempt 1": tx_rows(first, lambda r: r["l"] // 20 * 20),
    }
    res["tx_other"] = res["kinds"]["XD"] - len(data)
    steps = {cfg.arm(m)[1] for m in arms} - {None, cfg.arm(0)[1]}
    res["tx_steps"] = compare([(block[r], cfg.arm(r["m"])[1], r["y"] != "k")
                               for r in first if r["y"] != "x"],
                              [[v] for v in sorted(steps)], [cfg.arm(0)[1]])
    res["u"] = spread(r["u"] / 16 for r in data if r["y"] == "k" and r["u"])
    if res["u"]:
        u = [r["u"] / 16 for r in data if r["y"] == "k" and r["u"]]
        res["u"].update(p1=quantile(u, .01), p99=quantile(u, .99))
    res["j"] = {name: spread(r["j"] for r in data if r["y"] in ys)
                for name, ys in (("k", "k"), ("not k or x", "bmoseq"))}
    g = [r["g"] for r in data if r["y"] == "e" and r["g"] is not None]
    res["g"] = spread(g), sum(ACK_BLOCK_END_US[0] <= v <= ACK_BLOCK_END_US[1] for v in g)
    return res


def stack_duplicates(sessions):
    """Frames a host would drop as 'frame counter equal to the last one accepted from that device'.
    device -> [received, dropped, received with ACK request, dropped with ACK request]."""
    last, out = {}, collections.defaultdict(lambda: [0, 0, 0, 0])
    for s in sessions:
        for frame in s.frames:
            if frame.counter is None:
                continue
            dropped = last.get(frame.device) == frame.counter
            last[frame.device] = frame.counter
            row = out[frame.device]
            for at in (0, 2) if frame.ack_request else (0,):
                row[at] += 1
                row[at + 1] += dropped
    return dict(out)


def analyse(paths, seed=1, perm=10000):
    tap = Tap()
    for path in paths:
        tap.load(path)
    tap.finish()
    rng = random.Random(seed)
    groups = collections.defaultdict(list)
    for s in tap.sessions:
        if s.records:
            groups[s.config.key].append(s)
    return tap, [analyse_group(g, rng, perm) for g in groups.values()]


def parse_blocks(text):
    out = []
    for item in text.split(","):
        label, sep, span = item.strip().rpartition(":")
        try:
            start, end = map(float, span.split("-"))
        except ValueError:
            sep = ""
        if not sep or not label or not start < end:
            raise ValueError(f"expected label:start-end, got {item!r}")
        out.append((label, start, end))
    spans = sorted(b[1:] for b in out)
    if any(a[1] > b[0] for a, b in zip(spans, spans[1:])):
        raise ValueError("blocks overlap")
    return out


def analyse_blocks(sessions, blocks, rng, perm):
    """Per metric: rows (label, start, end, n, events) and comparisons of every two labels."""
    acks, sends = [], []
    for s in sessions:
        for r in s.records:
            if is_trial(r):
                acks.append((s.seconds(r), r.repeat is not None))
            elif r.kind == "XD" and r["r"] == 1 and r["y"] in OUTCOMES and r["y"] != "x":
                sends.append((s.seconds(r), r["y"] != "k"))
    out = {}
    for name, items in (("missed ACKs", acks), ("our first attempts without ACK", sends)):
        rows, rates = [], collections.defaultdict(list)
        for label, start, end in blocks:
            got = [e for t, e in items if start <= t < end]
            rows.append((label, start, end, len(got), sum(got)))
            if got:
                rates[label].append(sum(got) / len(got))
        tests = [(a, b, len(rates[a]), len(rates[b])) + block_test(rates[a], rates[b], rng, perm)
                 for a, b in itertools.combinations(sorted(rates), 2)]
        out[name] = rows, tests
    return out


# ---- report ------------------------------------------------------------------------------------

def pct(x):
    return "-" if x is None else f"{100 * x:.2f}"


def pval(p):
    return "-" if p is None else f"{p:.4f}" if p >= 0.0001 else f"{p:.1e}"


def span(s, digits=0):
    if not s:
        return "none"
    v = [f"{s[k]:.{digits}f}" for k in ("min", "q1", "median", "q3", "max")]
    return f"n={s['n']} min {v[0]} | quartiles {v[1]} {v[2]} {v[3]} | max {v[4]}"


def arm_names(cfg, group):
    names = ",".join(map(str, group))
    offset, step, flags = cfg.arm(group[0])
    if step is None:
        return names, "?"
    text = f"{offset:+d} us step {step}"
    return names, text + " short lead" * bool(flags & SHORT_LEAD) + " long tail" * bool(flags & LONG_TAIL)


def print_compare(cfg, rows, extra=False):
    print(f"  {'arms':<12}{'setting':<26}{'n':>7}{'miss':>6}{'%':>7}  {'95 % interval':<15}{'diff %':>7}"
          f"{'p':>9}{'p corr':>9}" + (f"{'to repeats':>13}" if extra else ""))
    for r in rows:
        name, setting = arm_names(cfg, r["group"])
        diff = "" if r["diff"] is None else f"{100 * r['diff']:+.2f}"
        ps = ("", "") if r["p"] is None else (pval(r["p"]), pval(r["p_corr"]))
        interval = f"{pct(r['ci'][0])}-{pct(r['ci'][1])}"
        line = (f"  {name:<12}{setting:<26}{r['n']:>7}{r['k']:>6}{pct(r['rate']):>7}  {interval:<15}{diff:>7}"
                f"{ps[0]:>9}{ps[1]:>9}")
        if extra:
            line += f"{r['repeat_misses']:>6} of {r['repeat_acks']:<4}"
        print(line.rstrip())


def print_gaps(res):
    def table(rows, what):
        print(f"    {'gap us':<8}{'n':>7}{what:>10}{'%':>8}  {'95 % interval':<15}{'diff %':>8}{'p':>9}{'p corr':>9}")
        for r in rows:
            interval = f"{pct(r['ci'][0])}-{pct(r['ci'][1])}" if r["n"] else "-"
            line = f"    {r['group'][0]:<8}{r['n']:>7}{r['k']:>10}{pct(r['rate']):>8}  {interval:<15}"
            if r["p"] is not None:
                line += f"{100 * r['diff']:>+8.2f}{pval(r['p']):>9}{pval(r['p_corr']):>9}"
            print(line.rstrip())

    print("\nRETRY GAPS (extra wait after an attempt without ACK; p: exact, within minutes, against gap "
          f"{res['gaps'][0]}, corrected by Holm)")
    print(f"  frames per gap: {' '.join(f'{g}:{n}' for g, n in zip(res['gaps'], res['count']))}; chi-square "
          f"against equal shares: p = {pval(res['uneven_p'])}")
    print("  check, attempt 1 without ACK: must not depend on the gap; all gaps against each other within "
          f"minutes (sampled): p = {pval(res['first_p'])}")
    table(res["first"], "failed")
    print("  attempt 2 without ACK, of the frames that made one")
    table(res["second"], "failed")
    print("  frames never acknowledged, of those whose last attempt is known")
    table(res["never"], "lost")
    print("  attempts per frame, of those whose last attempt is known")
    for r in res["rows"]:
        counts = " ".join(f"{k}:{n}" for k, n in sorted(r["attempts"].items())) or "none"
        print(f"    gap {r['gap']}: {counts}; given up after one attempt on air: {r['single']}; "
              f"last attempt not known: {r['open']}")
    print("  start of attempt 1 to end of the acknowledged attempt, us")
    for name, title in (("all", "all acknowledged frames"), ("retried", "acknowledged after a retry")):
        print(f"   {title}\n    {'gap us':<8}{'n':>7}{'median':>9}{'90 %':>9}{'99 %':>9}{'mean':>9}")
        for r in res["rows"]:
            d = r["delay"][name]
            print(f"    {r['gap']:<8}" + (f"{d['n']:>7}{d['median']:>9.0f}{d['p90']:>9.0f}{d['p99']:>9.0f}"
                                          f"{d['mean']:>9.0f}" if d else f"{0:>7}"))
    print("  start of attempt 1 to start of attempt 2, us")
    base = res["rows"][0]["apart"]
    for r in res["rows"]:
        print(f"    gap {r['gap']}: {span(r['apart'])}"
              + (f" | median {r['apart']['median'] - base['median']:+.0f} against gap {res['gaps'][0]}"
                 if r["apart"] and base and r is not res["rows"][0] else "")
              + f"; sooner than the gap allows: {r['early']}")


def print_group(res):
    cfg, trials, misses = res["config"], res["trials"], res["misses"]
    print(f"\n=== mode={cfg.mode} trim={cfg.trim} ver={cfg.ver} ===")
    if not cfg.known:
        print("WARNING: no XP line, so the arm settings are unknown; arms 0, 1, 2 are taken as control")
    for s in res["sessions"]:
        end = max(s.seconds(r) for r in s.records)
        print(f"session {s.offset:.1f}-{end:.1f} s, {len(s.records)} records, began: {s.reason} ({s.source})")

    print("\nVALIDITY")
    print("  records " + " ".join(f"{k}={v}" for k, v in sorted(res["kinds"].items()))
          + f"; missing n: {res['missing']} = {pct(res['missing_share'])} % of all numbers"
          + (f"; repeated n: {res['duplicates']}" if res["duplicates"] else ""))
    print(f"  ACK draws per arm: {' '.join(map(str, res['drawn']))}; chi-square against equal shares: "
          f"p = {pval(res['uneven_p'])}")
    if len(res["control"]) > 1:
        print(f"  A/A, control arms against each other within minutes (sampled): p = {pval(res['aa_p'])}; "
              + ", ".join(f"arm {r['group'][0]}: {r['k']} of {r['n']}" for r in res["aa"]))
    else:
        print(f"  A/A does not apply: mode {cfg.mode} has one control arm")
    for step, step_n in res["jumps"]:
        print(f"  WARNING: the record time jumped by {step / 1e6:.1f} s and n by {step_n}, and nothing tells a restart "
              f"from an outage. If it was an outage, {step_n - 1 & 0xFFFF} more records are missing. The --blocks "
              "clock leaves the jump out")
    checks = "checks not run: " + "; ".join(res["unchecked"])
    if res["reject"]:
        print("  REJECT THE RUN: " + "; ".join(res["reject"]))
        if res["unchecked"]:
            print("  " + checks)
    elif res["unchecked"]:
        print(f"  not enough data to judge ({checks})")
    else:
        print("  run accepted")

    refused = sum(s.refused for s in res["sessions"])
    if refused:
        print(f"  transmissions refused on channel 13: {refused}")

    print("\nMISSED ACKS (first copies only; the last column is ACKs to repeats, not in the test)")
    print(f"  ACKs sent to first copies: {res['originals']}, of these with record n + 1 present: "
          f"{len(trials)} trials, {len(misses)} misses")
    print_compare(cfg, res["arms"], extra=True)
    for retry, n, k in res["repeats"]:
        print(f"  ACKs to repeat number {retry}: {n}, followed by another repeat: {k}")

    print("\nCONSECUTIVE FRAMES of one MAC source, ACK requested, ends less than 100 ms apart")
    p = res["pairs"]
    print(f"  (a) identical PSDU, MAC retry: {p['a']}   (b) same NWK frame counter, new MAC sequence number: "
          f"{p['b']}   (c) neither: {p['c']}   received frame not in the tap: {p['unknown']}")
    print(f"  XA (x not 2) with their received frame in the tap: {res['joined'][0]} of {res['joined'][1]}")

    print("\nREPEAT GAP (end of a frame to start of its MAC retry, us)")
    print(f"  {span(spread(res['gaps']))}")
    bins = collections.Counter(g // 320 * 320 for g in res["gaps"])
    print("  per 320 us: " + (" ".join(f"{b}:{n}" for b, n in sorted(bins.items())) or "none"))
    for offset, deaf in res["deaf"]:
        print(f"  WARNING: arms with offset {offset:+d} us are deaf until {deaf} us, within 200 us of the "
              "shortest gap (or past it): repeats may be invisible and flatter these arms")

    print("\nCLUSTERING (minutes with k misses; expected = sum of Poisson(trials in the minute x overall rate))")
    for k, seen, expected in res["poisson"]:
        if seen or expected >= 0.05:
            print(f"  {k:>3} misses: {seen} minutes, expected {expected:.1f}")
    if res["dispersion"] is not None:
        print(f"  index of dispersion {res['dispersion']:.2f} (1 = Poisson), p (sampled, one-sided) = "
              f"{pval(res['dispersion_p'])}")

    print("\nMISSED AGAINST ACCEPTED (p: Mann-Whitney, normal approximation, not by minute)")
    for name, missed, accepted, p, left_out in res["contrast"].values():
        print(f"  {name}: p = {pval(p)}\n    missed   {span(missed)}\n    accepted {span(accepted)}")
        if any(left_out):
            print(f"    not measured, left out: missed {left_out[0]}, accepted {left_out[1]}")

    print("\nNEIGHBOURS within 5 ms of the end of the frame (share of trials with at least one)")
    print("  Records after the frame can be a result of the miss; judge a cause by 'before'."
          "\n  p: exact, within minutes, as for the arms")
    accepted = len(trials) - len(misses)
    for kind, side, k, m, p in res["near_rows"]:
        print(f"  {kind} {side:<7} missed {k} of {len(misses)} ({pct(k / len(misses) if misses else None)} %)"
              f"  accepted {m} of {accepted} ({pct(m / accepted if accepted else None)} %)  p = {pval(p)}")

    print("\nACK TIMING (k slack us, e late cycles, d END delay us, w arming to DONE cycles; k without the ACKs"
          "\n  that never got to it, e and w of sent ACKs only)")
    for key, value in res["timing"].items():
        print(f"  {key}: {span(value)}")
    for name, n in res["outliers"].items():
        print(f"  {name}: {n}")
    print("  x: " + " ".join(f"{k}:{v}" for k, v in sorted(res["x"].items())))

    print("\nOUR DATA FRAMES (success = k / all but x)")
    for name, rows in res["tx"].items():
        print(f"  by {name}")
        for r in rows:
            key = f"{r['key']}-{r['key'] + 19}" if "length" in name else r["key"]
            counts = " ".join(f"{y}={r['count'][y]}" for y in OUTCOMES)
            print(f"    {str(key):<8} {counts}  success {pct(r['rate'])} % "
                  f"({pct(r['ci'][0])}-{pct(r['ci'][1])})")
    if res["tx_other"]:
        print(f"  XD records with another outcome, left out: {res['tx_other']}")
    for r in res["tx_steps"][1:]:
        if r["p"] is not None:
            print(f"  attempt 1 without ACK, step {r['group'][0]} against step {res['tx_steps'][0]['group'][0]}: "
                  f"{100 * r['diff']:+.2f} %, p = {pval(r['p'])}, corrected {pval(r['p_corr'])}")
    if res["u"]:
        u = res["u"]
        print(f"  u, end of our frame to start of the peer's ACK, us: {span(u, 2)} | 1-99 % {u['p1']:.2f}-"
              f"{u['p99']:.2f} | median - 192 = {u['median'] - 192:+.2f}")
    for name, value in res["j"].items():
        print(f"  j, worst seam error, cycles, outcome {name}: {span(value)}")
    if res["g"][0]:
        low, high = ACK_BLOCK_END_US
        print(f"  outcome e: the block with the most energy ended {low}-{high} us after our frame in {res['g'][1]} of "
              f"{res['g'][0]['n']}\n    (consistent with an ACK that we did not decode, but any other signal then "
              f"counts too); g, block end, us: {span(res['g'][0])}")

    if res["retry"]:
        print_gaps(res["retry"])

    print("\nMISSES (time s, record, source, sequence, arm, repeat gap us, post-ACK dBm, carrier kHz, "
          "neighbours as kind@us)")
    where = {r: s for s in res["sessions"] for r in s.records}
    for r in misses:
        near = [x for kind in ("XF", "XB", "XD") for side in res["near"][r, kind] for x in side]
        text = " ".join(f"{x.kind}@{x.t - r.t:+d}" for x in sorted(near, key=lambda x: x.t))
        print(f"  {where[r].seconds(r):.3f} n={r.n} a={r['a']:04x} q={r['q']} m={r['m']} "
              f"gap={r.repeat.t - r.t - (6 + r.repeat['l']) * 32} p={r['p']} c={r['c']} {text}".rstrip())


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("files", nargs="+", metavar="FILE", help="written by serial_bridge.py --tap")
    p.add_argument("--blocks", metavar="LABEL:START-END,...",
                   help="compare block means; seconds from the first record. After a restart the clock goes "
                        "on where the session before it ended")
    p.add_argument("--seed", type=int, default=1)
    p.add_argument("--perm", type=int, default=10000, help="permutations in the sampled tests")
    a = p.parse_args(argv)
    try:
        blocks = parse_blocks(a.blocks) if a.blocks else None
    except ValueError as e:
        p.error(str(e))
    if a.perm < 1:
        p.error("--perm must be positive")
    try:
        tap, groups = analyse(a.files, a.seed, a.perm)
    except OSError as e:
        print(f"xp_analyze: {e}", file=sys.stderr)
        return 1
    print(f"tap: {len(tap.sessions)} sessions, {sum(len(s.frames) for s in tap.sessions)} received frames, "
          f"{tap.hdlc_errors} damaged HDLC frames, {tap.bad_frames} malformed Spinel frames, "
          f"{tap.damaged} damaged records, {tap.resets} reset announcements")
    if not groups:
        print("no XA, XB, XD or XF record found", file=sys.stderr)
        return 1
    duplicates = stack_duplicates(tap.sessions)
    print("frames a host would drop (NWK frame counter equal to the last one from that device):")
    for device, (n, k, n_ack, k_ack) in sorted(duplicates.items()):
        print(f"  {device:04x}: {k} of {n}; with ACK request {k_ack} of {n_ack}")
    if not duplicates:
        print("  no frame with NWK security in the tap")
    if len(groups) > 1:
        print(f"NOTE: {len(groups)} different XP configurations in the input, reported one by one")
    for res in groups:
        print_group(res)
    if blocks:
        print("\n=== blocks (all configurations) ===")
        for name, (rows, tests) in analyse_blocks(tap.sessions, blocks, random.Random(a.seed), a.perm).items():
            print(name)
            for label, start, end, n, k in rows:
                print(f"  {label:<12}{start:g}-{end:g} s: {k} of {n} ({pct(k / n if n else None)} %)")
            for x, y, nx, ny, diff, prob, exact in tests:
                smallest = (2 if nx == ny else 1) / math.comb(nx + ny, nx)
                least = f", exact, smallest possible {pval(min(1, smallest))}" if exact else " (sampled)"
                print(f"  mean of {nx} {x} blocks - mean of {ny} {y} blocks: {100 * diff:+.2f} %, "
                      f"p = {pval(prob)}{least}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
