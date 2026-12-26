#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Host-to-device UART integrity against the bring-up firmware's "rxtest" command.
  uart_rxtest.py [--bauds 115200,460800,921600] [--sizes 128,256,512,2048] [--chunk N] [--repeat 3]
The port is $ESPPORT, else the board is found by its USB ID.
--chunk N paces: write N bytes, wait until they have left the wire. 0 = one write() call.
"""
import argparse, os, re, sys, time, serial
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "host", "tools"))
from find_port import find_port
a = argparse.ArgumentParser()
a.add_argument("--bauds", default="115200,460800,921600"); a.add_argument("--sizes", default="128,256,320,512,1024,2048")
a.add_argument("--chunk", type=int, default=0); a.add_argument("--repeat", type=int, default=3)
o = a.parse_args()
s = serial.Serial(find_port(), 115200, timeout=0.05, exclusive=True)
def until(rx, t):
    end, b = time.time() + t, b""
    while time.time() < end:
        b += s.read(4096)
        m = re.search(rx, b)
        if m: return m
for baud in map(int, o.bauds.split(",")):
    for size in map(int, o.sizes.split(",")):
        d = bytes((k * 7 + (k >> 8) * 13 + 5) & 255 for k in range(size)); res = []
        for _ in range(o.repeat):
            s.reset_input_buffer(); s.write(f"rxtest {size} {baud}\n".encode())
            if not until(rb"rxtest go", 2): res.append("no-go"); time.sleep(3); continue
            time.sleep(0.01); s.baudrate = baud; time.sleep(0.05)
            c = o.chunk or size
            for k in range(0, size, c):
                p = d[k:k + c]; s.write(p)
                if o.chunk: time.sleep(len(p) * 10 / baud + 0.001)
            time.sleep(size * 10 / baud + 0.25); s.baudrate = 115200
            m = until(rb"got=(\d+) bad=(\d+) first_bad=(-?\d+)", 3)
            res.append("got %s bad %s first %s" % tuple(x.decode() for x in m.groups()) if m else "no reply")
        print(f"baud {baud} size {size} chunk {o.chunk or 'all'}: " + " | ".join(res), flush=True)
