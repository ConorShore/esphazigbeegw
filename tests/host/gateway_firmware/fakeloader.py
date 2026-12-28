# SPDX-License-Identifier: AGPL-3.0-or-later
"""The ROM loaders and stubs of both chips on a pseudo-terminal, as far as esptool needs them. There are no
modem lines: they are always in the loader."""
import hashlib
import os
import select
import struct
import threading
import time
import tty
import zlib

from fwfakes import MAC

W0, CMD = 0x60002058, 0x60002000
MAC_REG, SECURE_BOOT_REG, CRYPT_REG = 0x60007044, 0x60007038, 0x60007034


class FakeLoader:
    """The ESP32-S3."""
    W0, CMD = W0, CMD

    def __init__(self, flash, *, mac=MAC, flash_id=0x1840C8, chip_id=9, crypt_count=0, corrupt_block=None):
        self.flash, self.chip_id, self.crypt_count = flash, chip_id, crypt_count
        value = int(mac, 16)
        self.registers = {MAC_REG: value & 0xFFFFFFFF, MAC_REG + 4: value >> 32}
        self.flash_id = flash_id
        self.stub, self.commands, self.writes, self.bauds, self.largest_write = False, [], [], [], 0
        self.corrupt_block = corrupt_block  # number of the compressed block to damage, over all writes
        self.blocks = 0
        self.master, slave = os.openpty()
        tty.setraw(slave)
        self.path = os.ttyname(slave)
        self._slave = slave  # keeps the terminal alive between two opens
        self._quit = os.pipe()
        self.error = None
        self.thread = threading.Thread(target=self._run, daemon=True)
        self.thread.start()

    def __enter__(self):
        return self

    def __exit__(self, *_):
        os.write(self._quit[1], b"x")
        self.thread.join(5)
        for fd in (self.master, self._slave, *self._quit):
            os.close(fd)
        if self.error:
            raise self.error

    # -- SLIP --

    def _packets(self):
        buffer = None
        while True:
            ready = select.select([self.master, self._quit[0]], [], [])[0]
            if self._quit[0] in ready:
                return
            for octet in os.read(self.master, 65536):
                if octet == 0xC0:
                    if buffer:
                        yield bytes(buffer).replace(b"\xdb\xdc", b"\xc0").replace(b"\xdb\xdd", b"\xdb")
                        buffer = None
                    else:
                        buffer = bytearray()
                elif buffer is not None:
                    buffer.append(octet)

    def _send(self, payload):
        data = b"\xc0" + payload.replace(b"\xdb", b"\xdb\xdd").replace(b"\xc0", b"\xdb\xdc") + b"\xc0"
        while data:
            data = data[os.write(self.master, data[:512]):]

    def _answer(self, op, value=0, data=b""):
        data += bytes(2 if self.stub else 4)
        self._send(struct.pack("<BBHI", 1, op, len(data), value) + data)

    # -- commands --

    def _security_info(self, op):
        self._answer(op, 0, struct.pack("<IB7xII", 0, self.crypt_count, self.chip_id, 0))

    def _run(self):
        try:
            packets = self._packets()
            for packet in packets:
                if len(packet) >= 8 and packet[0] == 0:
                    self._command(packet[1], packet[8:], packets)
        except OSError as e:
            self.error = e

    def _command(self, op, data, packets):
        self.commands.append(op)
        if op == 0x08:    # SYNC
            for _ in range(8):
                self._answer(op, 0 if self.stub else 0x20120707)
        elif op == 0x0A:  # READ_REG
            address, = struct.unpack("<I", data)
            value = self.registers.get(address, 0)
            if address == CRYPT_REG:
                value = self.crypt_count << 18
            self._answer(op, self.flash_id if address == self.W0 else 0 if address == self.CMD else value)
        elif op == 0x09:  # WRITE_REG
            address, value = struct.unpack_from("<II", data)
            self.registers[address] = value
            self._answer(op)
        elif op == 0x14:  # GET_SECURITY_INFO
            self._security_info(op)
        elif op == 0x0B:  # SPI_SET_PARAMS
            self.flash_size, = struct.unpack_from("<4xI", data)
            self._answer(op)
        elif op == 0x06:  # MEM_END: starts the stub
            self._answer(op)
            self.stub = True
            time.sleep(0.05)  # a real stub needs a moment: esptool must wait for the greeting
            self._send(b"OHAI")
        elif op == 0x0F:  # CHANGE_BAUDRATE
            self.bauds.append(struct.unpack_from("<I", data)[0])
            self._answer(op)
        elif op == 0x13:  # SPI_FLASH_MD5
            address, size = struct.unpack_from("<II", data)
            self._answer(op, 0, hashlib.md5(self.flash[address:address + size]).digest())
        elif op == 0xD2:  # READ_FLASH
            address, size, block = struct.unpack_from("<III", data)
            self._answer(op)
            content = bytes(self.flash[address:address + size])
            sent = acknowledged = 0
            while acknowledged < size:
                while sent < size and sent - acknowledged < block * 4:
                    self._send(content[sent:sent + block])
                    sent = min(size, sent + block)
                acknowledged, = struct.unpack("<I", next(packets))
            self._send(hashlib.md5(content).digest())
        elif op == 0x10:  # FLASH_DEFL_BEGIN
            self.size, _, _, self.address = struct.unpack_from("<IIII", data)
            self.writes.append((self.address, self.size))
            self.unpacker, self.content = zlib.decompressobj(), b""
            self._answer(op)
        elif op == 0x11:  # FLASH_DEFL_DATA
            self._answer(op)
            self.content += self.unpacker.decompress(data[16:])
            self.blocks += 1
            if len(self.content) >= self.size:
                content = bytearray(self.content[:self.size])
                if self.blocks == self.corrupt_block:
                    content[len(content) // 2] ^= 1
                end = self.address + -(-self.size // 4096) * 4096
                self.flash[self.address:end] = content.ljust(end - self.address, b"\xff")
        elif op in (0x02, 0x03):
            raise AssertionError("uncompressed writes are not used")
        else:             # MEM_BEGIN, MEM_DATA, SPI_ATTACH, FLASH_DEFL_END
            self._answer(op)


class FakeEsp32Loader(FakeLoader):
    """The original ESP32, revision 3.0. Registers from targets/esp32.py of esptool."""
    W0, CMD = 0x3FF42080, 0x3FF42000
    EFUSE, MAGIC, DATE = 0x3FF5A000, 0x40001000, 0x3FF6607C

    def __init__(self, flash, *, mac=MAC, flash_id=0x1640C8, crypt_count=0, abs_done=0, **options):
        super().__init__(flash, mac=mac, flash_id=flash_id, **options)
        value = int(mac, 16)
        self.registers = {self.MAGIC: 0x00F01D83, self.DATE: 1 << 31, self.EFUSE: crypt_count << 20,
                          self.EFUSE + 4: value & 0xFFFFFFFF, self.EFUSE + 8: value >> 32, self.EFUSE + 12: 1 << 15,
                          self.EFUSE + 20: 1 << 20, self.EFUSE + 24: abs_done}

    def _security_info(self, op):
        """A command that this ROM does not know."""
        self._send(struct.pack("<BBHI", 1, op, 4, 0) + b"\x01\x05\0\0")
