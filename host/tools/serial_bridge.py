#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""TCP <-> serial bridge that paces host-to-device writes.

On macOS, host-to-device data through the board's CH343P is corrupted when more than about
320 bytes are queued at once (docs/research/08-ch343-macos-corruption.md). Run this bridge and
point Zigbee2MQTT or Ziggurat at tcp://127.0.0.1:PORT instead of the serial device.

    serial_bridge.py /dev/cu.usbmodemXXXX --baud 921600 --port 6638

Device-to-host bytes are forwarded as they arrive (and dropped while no client is connected).
Host-to-device bytes are written like scripts/esptool_paced.py does it: at most --chunk bytes,
then wait until they have left the wire. One client at a time. Stop with Ctrl-C or SIGTERM.

--tap FILE and --tap-tx FILE append the raw bytes read from and written to the device (for
xp_analyze.py). They hold network traffic, and the network key if a device joins meanwhile: keep them
in captures/ (git-ignored), never commit them, and do not permit joining while a tap is on.

DTR and RTS drive the reset circuit of the Waveshare board, so they are never touched here: both
stay asserted, as the operating system sets them on open. Opening may still reset the board.
"""
import argparse
import collections
import os
import select
import signal
import socket
import stat
import sys
import threading
import time

import serial

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from find_port import find_port  # noqa: E402

MAX_CHUNK = 192
MARGIN = 0.001          # seconds added per chunk, as in scripts/esptool_paced.py
QUEUE_LIMIT = 4096      # stop reading the client above this, so TCP pushes back


def log(text):
    print(f"serial_bridge: {text}", file=sys.stderr, flush=True)


def open_serial(path, baud):
    # Like host/tools/spinel_probe.py: no flow control, dtr/rts not mentioned.
    port = serial.Serial(path, baud, timeout=0, write_timeout=5, rtscts=False, dsrdtr=False,
                         xonxoff=False, exclusive=True)
    try:  # do not drop DTR/RTS when the port is closed
        import termios
        attr = termios.tcgetattr(port.fd)
        attr[2] &= ~termios.HUPCL
        termios.tcsetattr(port.fd, termios.TCSANOW, attr)
    except (ImportError, OSError, termios.error):
        pass
    return port


class Tap:
    """Appends raw bytes to a file, unbuffered. A write error ends the tap, never the bridge.
    Each tap is used by one thread only."""

    def __init__(self, path):
        fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_APPEND, 0o600)
        self.path, self.file = path, os.fdopen(fd, "ab", buffering=0)
        if stat.S_ISREG(os.fstat(fd).st_mode):
            os.fchmod(fd, 0o600)         # also when the file already existed

    def write(self, data):
        if not self.file:
            return
        try:
            view = memoryview(data)
            while view:
                view = view[self.file.write(view):]
        except OSError as e:
            log(f"tap {self.path} disabled: {e}")
            self.close()

    def close(self):
        file, self.file = self.file, None
        if file:
            try:
                file.close()
            except OSError:
                pass


class Bridge:
    def __init__(self, port, listener, chunk=MAX_CHUNK, margin=MARGIN, tap=None, tap_tx=None):
        if not 1 <= chunk <= MAX_CHUNK:
            raise ValueError(f"chunk must be 1..{MAX_CHUNK}")
        self.serial, self.listener, self.chunk, self.margin = port, listener, chunk, margin
        self.tap, self.tap_tx = tap, tap_tx
        self.client = None
        self.pending = collections.deque()   # host-to-device chunks not yet written
        self.queued = 0
        self.lock = threading.Condition()
        self.stopping = False
        self.error = None
        self.stats = dict(clients=0, rejected=0, to_device=0, to_host=0, dropped_no_client=0,
                          chunks=0)

    def stop(self, *_):
        self.stopping = True

    # ---- host to device (own thread, so pacing never delays the other direction) ----

    def _writer(self):
        try:
            while True:
                with self.lock:
                    while not self.pending and not self.stopping:
                        self.lock.wait(0.2)
                    if not self.pending:
                        return
                    part = self.pending.popleft()
                    self.queued -= len(part)
                end = time.perf_counter() + len(part) * 10 / self.serial.baudrate + self.margin
                self.serial.write(part)
                self.stats["to_device"] += len(part)
                self.stats["chunks"] += 1
                if self.tap_tx:          # within the wait below; can only delay the next chunk
                    self.tap_tx.write(part)
                time.sleep(max(0, end - time.perf_counter()))
        except (OSError, serial.SerialException) as e:
            self.error = f"serial write failed: {e}"
            self.stopping = True

    def _queue(self, data):
        with self.lock:
            for i in range(0, len(data), self.chunk):
                self.pending.append(data[i:i + self.chunk])
            self.queued += len(data)
            self.lock.notify()

    # ---- clients and device to host ----

    def _drop_client(self, why):
        if self.client:
            self.client.close()
            self.client = None
            log(f"client gone ({why})")

    def _from_client(self):
        try:
            data = self.client.recv(4096)
        except OSError as e:
            return self._drop_client(e)
        if not data:
            return self._drop_client("closed")
        self._queue(data)

    def _accept(self):
        conn, address = self.listener.accept()
        if self.client:
            # A reconnect may overtake the old connection's EOF: look before refusing.
            if select.select([self.client], [], [], 0)[0]:
                try:
                    if not self.client.recv(1, socket.MSG_PEEK):
                        self._drop_client("closed")
                except OSError as e:
                    self._drop_client(e)
        if self.client:
            conn.close()
            self.stats["rejected"] += 1
            log(f"refused {address[0]}:{address[1]}: already serving a client")
            return
        conn.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        conn.settimeout(2)       # a client that stops reading is dropped
        try:
            self.serial.reset_input_buffer()     # nothing stale for the new client
        except (OSError, serial.SerialException):
            pass
        self.client = conn
        self.stats["clients"] += 1
        log(f"client {address[0]}:{address[1]} connected")

    def _from_device(self):
        data = self.serial.read(4096)
        if not data:
            return
        if self.tap:
            self.tap.write(data)
        if not self.client:
            self.stats["dropped_no_client"] += len(data)
            return
        try:
            self.client.sendall(data)
            self.stats["to_host"] += len(data)
        except OSError as e:
            self._drop_client(e)

    def run(self):
        writer = threading.Thread(target=self._writer, daemon=True)
        writer.start()
        try:
            while not self.stopping:
                watch = [self.listener, self.serial.fileno()]
                if self.client and self.queued < QUEUE_LIMIT:
                    watch.append(self.client)
                timeout = 0.2 if self.queued < QUEUE_LIMIT else 0.005
                ready = select.select(watch, [], [], timeout)[0]
                if self.serial.fileno() in ready:
                    self._from_device()
                if self.client and self.client in ready:
                    self._from_client()
                if self.listener in ready:
                    self._accept()
        except (OSError, serial.SerialException) as e:
            self.error = f"serial port failed: {e}"
        finally:
            self.stopping = True
            writer.join(timeout=3)
            self._drop_client("shutting down")
            self.listener.close()


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    p.add_argument("device", nargs="?",
                   help="serial device, e.g. /dev/cu.usbmodemXXXX (default: $ESPPORT, else the board's USB ID)")
    p.add_argument("--baud", type=int, default=921600)
    p.add_argument("--port", type=int, default=6638, help="TCP port (0 = any)")
    p.add_argument("--bind", default="127.0.0.1",
                   help="address to listen on; a LAN address exposes the board, unauthenticated, to that network")
    p.add_argument("--chunk", type=int, default=MAX_CHUNK, help=f"1..{MAX_CHUNK}")
    p.add_argument("--tap", metavar="FILE", help="append all bytes from the device to FILE (mode 0600)")
    p.add_argument("--tap-tx", metavar="FILE", help="append all bytes written to the device to FILE")
    a = p.parse_args(argv)
    if not 1 <= a.chunk <= MAX_CHUNK:
        p.error(f"--chunk must be 1..{MAX_CHUNK}")
    if a.tap and a.tap_tx and os.path.realpath(a.tap) == os.path.realpath(a.tap_tx):
        p.error("--tap and --tap-tx need different files")
    a.device = a.device or find_port()
    try:
        tap = Tap(a.tap) if a.tap else None
        tap_tx = Tap(a.tap_tx) if a.tap_tx else None
        listener = socket.create_server((a.bind, a.port))
        port = open_serial(a.device, a.baud)
    except (OSError, serial.SerialException) as e:
        log(str(e))
        return 1
    bridge = Bridge(port, listener, a.chunk, tap=tap, tap_tx=tap_tx)
    signal.signal(signal.SIGINT, bridge.stop)
    signal.signal(signal.SIGTERM, bridge.stop)
    log(f"{a.device} at {a.baud} baud on tcp://{a.bind}:{listener.getsockname()[1]}")
    try:
        bridge.run()
    finally:
        port.close()
        for t in (tap, tap_tx):
            if t:
                t.close()
        log(" ".join(f"{k}={v}" for k, v in bridge.stats.items()))
    if bridge.error:
        log(bridge.error)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
