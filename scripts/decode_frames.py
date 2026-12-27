#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Decode the 802.15.4 MAC header of 'F ...' lines in a bring-up log:  decode_frames.py LOG..."""
import collections, re, sys

TYPE = ["beacon", "data", "ack", "mac-cmd", "rsv4", "multipurpose", "fragment", "extended"]
CMD = {1: "assoc-req", 2: "assoc-rsp", 3: "disassoc", 4: "data-req", 5: "panid-conflict",
       6: "orphan", 7: "beacon-req", 8: "coord-realign", 9: "gts-req"}
def hx(b): return b[::-1].hex()
def decode(m):
    fcf = m[0] | m[1] << 8
    t, sec, pend, ar, pc = fcf & 7, fcf >> 3 & 1, fcf >> 4 & 1, fcf >> 5 & 1, fcf >> 6 & 1
    dm, ver, sm = fcf >> 10 & 3, fcf >> 12 & 3, fcf >> 14 & 3
    out = [f"{TYPE[t]} seq={m[2]} sec={sec} pend={pend} ackreq={ar} ver={ver}"]
    p, pan = 3, None
    if ver < 2 and t < 4:
        if dm:
            n = 8 if dm == 3 else 2
            pan = hx(m[p:p + 2]); out.append(f"dst={pan}/{hx(m[p + 2:p + 2 + n])}"); p += 2 + n
        if sm:
            n = 8 if sm == 3 else 2
            if not pc: pan = hx(m[p:p + 2]); p += 2
            out.append(f"src={pan}/{hx(m[p:p + n])}"); p += n
        if t == 3 and not sec and p < len(m) - 2: out.append(CMD.get(m[p], hex(m[p])))
        if t == 0: out.append("superframe+payload=" + m[p:-2].hex())
    return " ".join(out)

seen = collections.Counter()
for path in sys.argv[1:]:
    with open(path, errors="replace") as f:
        lines = f.readlines()  # not splitlines(): that also splits at control characters
    for line in lines:
        r = re.match(r"F t=(\d+) ch=(\d+) .*?q=(\d+) pol=(\d) pwr=([-\d.]+)dB gain=(\d+) crc=(\w+) ([0-9a-f]+)$", line.strip())
        if not r: continue
        t, ch, q, pol, pwr, gain, crc, h = r.groups()
        seen[ch, crc] += 1
        print(f"{int(t) / 1e6:10.4f} ch{ch} q={q} pol={pol} {pwr}dB g{gain} {crc}: "
              + (decode(bytes.fromhex(h)) if crc == "ok" else "(bad FCS, header not trusted) " + h))
print("frames:", dict(seen) or "none")
