#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""esptool with host-to-device writes paced to the line rate.

On this setup (CH343P, macOS, hub chain) data is corrupted when more than about 320 bytes are
queued towards the bridge at once, so stock esptool dies with "Checksum error" while uploading
its stub. Writing at most CHUNK bytes and waiting for them to leave the wire avoids it.
In the other direction, long reads fail at 921600 baud ("Invalid head of packet"): esptool sets the
port's timeout for every packet, pyserial then sets the line parameters again, and macOS changes the
baud rate for a moment while data arrives. So a new timeout is only stored, which is all read() needs.
Usage: same arguments as esptool. Details: docs/measurements/M1-bringup.md
"""
import os, time
import serial

CHUNK = int(os.environ.get("PACE_CHUNK", "192"))
MARGIN = float(os.environ.get("PACE_MARGIN", "0.001"))
_write = serial.Serial.write

def paced(self, data):
    data = bytes(data)
    for i in range(0, len(data), CHUNK):
        part = data[i:i + CHUNK]
        end = time.perf_counter() + len(part) * 10 / self.baudrate + MARGIN
        _write(self, part)
        time.sleep(max(0, end - time.perf_counter()))
    return len(data)

def store_timeout(self, seconds):
    self._timeout = seconds

serial.Serial.write = paced
serial.Serial.timeout = property(lambda self: self._timeout, store_timeout)
import esptool  # noqa: E402  after the patch above
esptool._main()
