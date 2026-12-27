#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Validate the raw I/Q path with BLE advertising (ch 39 = 2480 MHz = Zigbee ch 26; ch 38 = 2426 MHz).

Reads "DUMP" blocks from a bring-up log, demodulates LE 1M and reports CRC-24 results only.
Addresses and payloads are deliberately not printed.
  ble_check.py LOG [BLE_CHANNEL]
"""
import math, re, sys

ch = int(sys.argv[2]) if len(sys.argv) > 2 else 39
AA = 0x8E89BED6
pre = [(AA >> k) & 1 for k in range(32)]

def words(path):
    cur = None
    with open(path, errors="replace") as f:
        lines = f.readlines()  # not splitlines(): that also splits at control characters
    for line in lines:
        line = line.strip()  # noqa: PLW2901
        if line.startswith("DUMP ch"): cur = []
        elif line.startswith("DUMP end"):
            if cur: yield cur
            cur = None
        elif cur is not None and re.fullmatch("[0-9a-f]+", line):
            cur += [int(line[k:k + 7], 16) for k in range(0, len(line), 7)]

def s10(v): return v - 1024 if v & 512 else v
def whiten(bits):
    r = [1] + [(ch >> (5 - k)) & 1 for k in range(6)]
    out = []
    for b in bits:
        o = r[6]; out.append(b ^ o)
        r = [o, r[0], r[1], r[2], r[3] ^ o, r[4], r[5]]
    return out
def crc(bits):
    s = 0x555555   # LFSR, position 0 = bit 0
    s = int(f"{s:024b}"[::-1], 2)
    for b in bits:
        f = (s & 1) ^ b; s >>= 1
        if f: s ^= 0xDA6000
    return s

total = good = 0
for n, w in enumerate(words(sys.argv[1])):
    I = [s10((x >> 10) & 1023) for x in w]; Q = [s10(x & 1023) for x in w]
    mi = sum(I) / len(I); mq = sum(Q) / len(Q)
    # 8-sample boxcar, then phase step over 8 samples
    fi, fq, a, b = [], [], 0, 0
    for k in range(len(w)):
        a += I[k] - mi; b += Q[k] - mq
        if k >= 8: a -= I[k - 8] - mi; b -= Q[k - 8] - mq
        fi.append(a); fq.append(b)
    d = [0] * 8 + [fq[k] * fi[k - 8] - fi[k] * fq[k - 8] for k in range(8, len(w))]
    result = "no access address"
    for inv in (0, 1):
        for p in range(16):
            bits = [(1 if x > 0 else 0) ^ inv for x in d[p::16]]
            for k in range(len(bits) - 32 - 40):
                if sum(x != y for x, y in zip(bits[k:k + 32], pre)) > 1: continue
                body = whiten(bits[k + 32:])
                ln = sum(body[8 + j] << j for j in range(8))
                need = 16 + 8 * ln
                if ln > 37 or len(body) < need + 24: continue
                got = sum(body[need + j] << j for j in range(24))
                ok = crc(body[:need]) == got
                if ok or not result.startswith("CRC"):
                    amp = math.sqrt(sum(fi[k * 16 + p + j * 16] ** 2 + fq[k * 16 + p + j * 16] ** 2 for j in range(32)) / 32) / 8
                    result = f"CRC {'ok' if ok else 'BAD'} pdu_len={ln} inverted={inv} amplitude={amp:.1f} LSB"
                if ok: break
            if result.startswith("CRC ok"): break
        if result.startswith("CRC ok"): break
    total += 1; good += result.startswith("CRC ok")
    g, track = [(x >> 20) & 127 for x in w], []
    for k, v in enumerate(g):
        if not track or track[-1][1] != v: track.append((k, v))
    gains = " ".join(f"{v}@{k / 16:.0f}us" for k, v in track[:14]) + (" ..." if len(track) > 14 else "")
    print(f"burst {n}: {len(w)} samples, gain {gains}, dc {mi:.1f},{mq:.1f}: {result}")
print(f"{good}/{total} bursts contain a BLE advertising packet with a valid CRC-24")
