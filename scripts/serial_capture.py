#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Bounded, non-interactive serial capture (idf.py monitor needs a TTY).

  serial_capture.py [-p PORT] [-b BAUD] [-t SECONDS] [--reset] [-o FILE]
                    [--delay S] [--until TEXT] [-s "command"]... 

Each -s is sent with a newline. "command@2.5" waits 2.5 s AFTER sending it.
--reset pulses RTS (EN) with DTR released, the esptool hard-reset sequence.
RTS/CTS flow control is never enabled (this board uses RTS as its reset line).
"""
import argparse, os, re, sys, time
import serial

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "host", "tools"))
from find_port import find_port

a = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
a.add_argument("-p", "--port", help="default: $ESPPORT, else the board's USB ID")
a.add_argument("-b", "--baud", type=int, default=115200)
a.add_argument("-t", "--time", type=float, default=5, help="hard limit for the whole capture")
a.add_argument("--reset", action="store_true")
a.add_argument("-o", "--out")
a.add_argument("-s", "--send", action="append", default=[])
a.add_argument("--delay", type=float, default=0.3, help="seconds before the first send")
a.add_argument("--until", help="stop once this text has been received (after all sends)")
a.add_argument("--raw", action="store_true", help="do not decode, write raw bytes")
o = a.parse_args()

# pyserial's defaults assert DTR and RTS together, which leaves the chip running on this board.
s = serial.Serial(o.port or find_port(), o.baud, timeout=0.05, rtscts=False, dsrdtr=False, exclusive=True)
s.reset_input_buffer()
if o.reset:
    s.dtr = False   # GPIO0 high
    s.rts = True    # EN low
    time.sleep(0.1)
    s.rts = False   # run
f = open(o.out, "wb") if o.out else None  # noqa: SIM115  open for the whole run
start = time.time()
sends = []
for c in o.send:
    m = re.match(r"^(.*)@([\d.]+)$", c)
    sends.append((m.group(1), float(m.group(2))) if m else (c, 0.3))
due = start + o.delay
seen = b""
try:
    while time.time() - start < o.time:
        if sends and time.time() >= due:
            text, wait = sends.pop(0)
            s.write(text.encode() + b"\n")
            due = time.time() + wait
        d = s.read(4096)
        if d:
            if f:
                f.write(d); f.flush()
            sys.stdout.buffer.write(d) if o.raw else sys.stdout.write(d.decode("utf-8", "replace"))
            sys.stdout.flush()
            seen = (seen + d)[-65536:]
        if o.until and not sends and time.time() >= due and o.until.encode() in seen:
            break
finally:
    s.close()
