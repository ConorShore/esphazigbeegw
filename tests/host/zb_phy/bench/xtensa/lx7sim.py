#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Cycle ESTIMATE for zb_phy on the ESP32-S3 without a board.

Compiles the component with the ESP-IDF compiler (-O2), disassembles it with objdump and interprets
the instructions, counting cycles with a simple five-stage pipeline model:
  1 per instruction; +2 for a taken branch, jump, call or return; +1 if a load or multiply result is
  used by the next instruction; 13 for a division; hardware loops are free.
Not modelled: bus contention with the capture DMA and the other core, instruction fetch effects,
register window spills. Expect the real figure to be somewhat higher. Measure it on the board.

usage:  . scripts/env.sh; lx7sim.py SAMPLES [build dir] [extra compiler flags]
SAMPLES: little-endian receive words written by `phy_bench --dump FILE`.
"""
import pathlib
import re
import subprocess
import sys

M = 0xFFFFFFFF
HERE = pathlib.Path(__file__).resolve().parent
COMPONENT = HERE.parents[4] / "firmware/components/zb_phy"
WARNINGS = HERE.parents[4] / "firmware/warnings"
TOOL = "xtensa-esp32s3-elf-"


def signed(v):
    return v - (1 << 32) if v & 0x80000000 else v


class Cpu:
    def __init__(self, elf):
        self.mem = bytearray(0x100000)
        subprocess.run([TOOL + "objcopy", "-O", "binary", elf, elf + ".bin"], check=True)
        text = subprocess.run([TOOL + "nm", elf], check=True, capture_output=True, text=True).stdout
        self.sym = {p[2]: int(p[0], 16) for p in (x.split() for x in text.splitlines()) if len(p) == 3}
        image = pathlib.Path(elf + ".bin").read_bytes()
        self.mem[0x1000:0x1000 + len(image)] = image
        dis = subprocess.run([TOOL + "objdump", "-d", "--no-show-raw-insn", elf], check=True,
                             capture_output=True, text=True).stdout
        self.code = {}
        last = None
        for line in dis.splitlines():
            m = re.match(r"\s*([0-9a-f]+):\s+(\S+)\s*([^<;(]*)", line)
            if not m or m.group(2).startswith("."):
                last = None
                continue
            pc = int(m.group(1), 16)
            op = m.group(2).removesuffix(".n")
            fields = [a for a in m.group(3).replace(" ", "").split(",") if a]
            args = [int(a[1:]) if re.fullmatch(r"a\d+", a) else a for a in fields]
            if op[0] == "b" or op in ("j", "l32r", "call8", "loop", "loopnez", "loopgtz"):
                args[-1] = int(args[-1], 16)  # a code address
            args = [int(a, 0) if isinstance(a, str) else a for a in args]
            self.code[pc] = [op, args, None]
            if last is not None:
                self.code[last][2] = pc
            last = pc
        self.regs = [0] * 4096
        self.profile = {}

    def ld(self, a, n):
        return int.from_bytes(self.mem[a:a + n], "little")

    def call(self, name, *args):
        r, base, sar = self.regs, 64, 0
        r[base + 8] = 0x4000DEAD  # as if called with call8
        r[base + 1] = 0xF0000
        for k, v in enumerate(args):
            r[base + 10 + k] = v & M
        frames, pc, cycles, late = [8], self.sym[name], 0, -1
        loop = (0, 0, 0)
        low = 0xF0000
        targets = ("l32i", "l8ui", "l16ui", "l16si", "l32r", "mull", "muluh", "mulsh", "mul16u", "mul16s")
        names = {v: k for k, v in self.sym.items()}
        where = name
        stack = []
        self.hits = {}
        while True:
            op, a, nxt = self.code[pc]
            if op == "entry":
                where = names[pc]
                stack.append(where)
            before = cycles
            pc0 = pc
            cycles += 1
            if late >= 0:
                srcs = a if op[0] in "sb" and op not in ("sub", "slli", "srai", "srli", "sext", "src",
                                                        "sra", "srl", "sll", "subx2", "subx4",
                                                        "subx8", "saltu") else a[1:]
                if op in ("ssr", "ssl", "callx8", "loop", "loopnez", "loopgtz", "movnez", "moveqz", "movltz", "movgez"):
                    srcs = a
                if late in srcs:
                    cycles += 1
            late = -1
            R = lambda n: r[base + a[n]]
            jump = None
            d = None
            if op in targets:
                late = a[0]
            if op == "l32i": d = self.ld(R(1) + a[2], 4)
            elif op == "l32r": d = self.ld(a[1], 4)
            elif op == "l8ui": d = self.ld(R(1) + a[2], 1)
            elif op == "l16ui": d = self.ld(R(1) + a[2], 2)
            elif op == "l16si":
                d = self.ld(R(1) + a[2], 2)
                d = (d ^ 0x8000) - 0x8000
            elif op in ("s32i", "s16i", "s8i"):
                n = {"s32i": 4, "s16i": 2, "s8i": 1}[op]
                p = R(1) + a[2]
                assert p % n == 0 and p + n <= len(self.mem), hex(pc)
                self.mem[p:p + n] = (R(0) & ((1 << 8 * n) - 1)).to_bytes(n, "little")
            elif op == "add": d = R(1) + R(2)
            elif op in ("addi", "addmi"): d = R(1) + a[2]
            elif op == "sub": d = R(1) - R(2)
            elif op[:4] in ("addx", "subx"):
                d = (R(1) * int(op[4])) + (R(2) if op[0] == "a" else -R(2))
            elif op == "mov": d = R(1)
            elif op == "movi": d = a[1]
            elif op == "slli": d = R(1) << a[2]
            elif op == "srli": d = R(1) >> a[2]
            elif op == "srai": d = signed(R(1)) >> a[2]
            elif op == "extui": d = (R(1) >> a[2]) & ((1 << a[3]) - 1)
            elif op == "sext":
                w = a[2] + 1
                v = R(1) & ((1 << w) - 1)
                d = v - (1 << w) if v >> (w - 1) else v
            elif op == "mull": d = R(1) * R(2)
            elif op == "muluh": d = (R(1) * R(2)) >> 32
            elif op == "mulsh": d = (signed(R(1)) * signed(R(2))) >> 32
            elif op == "mul16u": d = (R(1) & 0xFFFF) * (R(2) & 0xFFFF)
            elif op == "mul16s":
                d = (((R(1) & 0xFFFF) ^ 0x8000) - 0x8000) * (((R(2) & 0xFFFF) ^ 0x8000) - 0x8000)
            elif op in ("quou", "remu"):
                d = R(1) // R(2) if op == "quou" else R(1) % R(2)
                cycles += 12
            elif op == "and": d = R(1) & R(2)
            elif op == "or": d = R(1) | R(2)
            elif op == "xor": d = R(1) ^ R(2)
            elif op == "neg": d = -R(1)
            elif op == "abs": d = abs(signed(R(1)))
            elif op == "min": d = min(signed(R(1)), signed(R(2)))
            elif op == "max": d = max(signed(R(1)), signed(R(2)))
            elif op == "minu": d = min(R(1), R(2))
            elif op == "maxu": d = max(R(1), R(2))
            elif op == "clamps": d = max(-(1 << a[2]), min((1 << a[2]) - 1, signed(R(1))))
            elif op == "saltu": d = int(R(1) < R(2))
            elif op == "salt": d = int(signed(R(1)) < signed(R(2)))
            elif op == "nsau": d = 32 - R(1).bit_length()
            elif op == "ssr": sar = R(0) & 31
            elif op == "ssl": sar = 32 - (R(0) & 31)
            elif op == "ssai": sar = a[0]
            elif op == "sra": d = signed(R(1)) >> sar
            elif op == "srl": d = R(1) >> sar
            elif op == "sll": d = R(1) << (32 - sar)
            elif op == "src": d = ((R(1) << 32) | R(2)) >> sar
            elif op == "movnez": d = R(1) if R(2) else R(0)
            elif op == "moveqz": d = R(0) if R(2) else R(1)
            elif op == "movltz": d = R(1) if signed(R(2)) < 0 else R(0)
            elif op == "movgez": d = R(1) if signed(R(2)) >= 0 else R(0)
            elif op == "j": jump = a[0]
            elif op in ("beqz", "bnez", "bltz", "bgez"):
                v = signed(R(0))
                if {"beqz": v == 0, "bnez": v != 0, "bltz": v < 0, "bgez": v >= 0}[op]: jump = a[1]
            elif op in ("bbci", "bbsi"):
                if ((R(0) >> a[1]) & 1) == (op == "bbsi"): jump = a[2]
            elif op in ("bany", "bnone", "bbc", "bbs", "ball", "bnall"):
                x, y = R(0), R(1)
                if {"bany": bool(x & y), "bnone": not x & y, "ball": x & y == y, "bnall": x & y != y,
                    "bbc": not (x >> (y & 31)) & 1, "bbs": bool((x >> (y & 31)) & 1)}[op]: jump = a[2]
            elif op[0] == "b":
                imm = op.endswith("i") or op.endswith("ui")
                kind = op[1:3]
                uns = op.endswith("u") or op.endswith("ui")
                x, y = R(0), (a[1] & M) if imm else R(1)
                if not uns: x, y = signed(x), signed(y)
                if {"eq": x == y, "ne": x != y, "lt": x < y, "ge": x >= y}[kind]: jump = a[2]
            elif op in ("loop", "loopnez", "loopgtz"):
                count = R(0)
                if op != "loop" and signed(count) <= 0: jump = a[1]
                else: loop = (nxt, a[1], count - 1)
            elif op == "entry":
                base += frames[-1]
                r[base + 1] = r[base - frames[-1] + 1] - a[1]
                low = min(low, r[base + 1])
            elif op in ("call8", "callx8"):
                target = a[0] if op == "call8" else R(0)
                r[base + 8] = nxt
                frames.append(8)
                jump = target
            elif op == "retw":
                jump = r[base]
                stack.pop()
                where = stack[-1] if stack else name
                base -= frames.pop()
                if jump == 0x4000DEAD:
                    cycles += 2
                    self.stack = 0xF0000 - low
                    return cycles
            elif op == "memw" or op == "nop" or op == "extw": pass
            else: raise SystemExit(f"unknown instruction {op} at {pc:#x}")
            if d is not None:
                r[base + a[0]] = d & M
            if jump is not None:
                cycles += 2
                pc = jump
            else:
                pc = nxt
                if loop[2] and pc == loop[1]:
                    pc = loop[0]
                    loop = (loop[0], loop[1], loop[2] - 1)
            self.hits[pc0] = self.hits.get(pc0, 0) + cycles - before
            self.profile[where] = self.profile.get(where, 0) + cycles - before


def main():
    samples = pathlib.Path(sys.argv[1]).read_bytes()
    out = pathlib.Path(sys.argv[2] if len(sys.argv) > 2 else "/tmp")  # noqa: S108  a developer's tool; the folder is an argument
    out.mkdir(parents=True, exist_ok=True)
    elf = str(out / "lx7.elf")
    srcs = [str(COMPONENT / "src" / f) for f in ("zb_demod.c", "zb_demod_ref.c", "zb_mod.c", "zb_energy.c")]
    # The warning lists of the firmware's compiler, as errors (firmware/warnings/README.md).
    warn = [line for name in ("c-common", "c-gcc", "c-gcc14", "c-gcc15")
            for line in (WARNINGS / f"{name}.flags").read_text().splitlines() if line.startswith("-")]
    subprocess.run([TOOL + "gcc", "-std=gnu11", "-O2", "-fno-predictive-commoning", "-nostdlib", "-fno-builtin-memset", "-Wl,-Ttext=0x1000",
                    *warn, "-Werror",
                    "-Wl,-e,h_init", "-Wl,-N", "-Wl,--no-warn-rwx-segments", "-I", str(COMPONENT / "include"), *sys.argv[3:],
                    str(HERE / "harness.c"), *srcs, "-lgcc", "-o", elf], check=True)
    cpu = Cpu(elf)
    cpu.call("h_init")
    print(f"zb_energy_add, 1024 samples, stride 8: {cpu.call('h_energy')} cycles")
    n = cpu.call("h_render")
    print(f"zb_mod_render, bank of 24 symbols, LUT: {n} cycles, {n / 15360:.2f} per word")
    print(f"zb_mod_render, 1 symbol: {cpu.call('h_slice')} cycles; patch of 7: {cpu.call('h_patch')}")
    words, events = cpu.sym["words"], cpu.sym["events"]
    empty = cpu.call("h_callback")
    cost, stack = [], 0
    prev = 0
    for pos in range(0, len(samples) // 4 - 1023, 1024):
        cpu.mem[words:words + 4096] = samples[4 * pos:4 * pos + 4096]
        cpu.profile = {}
        c = cpu.call("h_feed", 1024, pos)
        stack = max(stack, cpu.stack)
        ev = [cpu.ld(events + 4 * k, 4) for k in range(6)]
        c -= empty * (sum(ev[:5]) - prev)
        prev = sum(ev[:5])
        cost.append(c)
        if "-v" in sys.argv[0:1] or len(sys.argv) > 3 and "PROFILE" in " ".join(sys.argv):
            print(pos // 1024, c, sorted(cpu.profile.items(), key=lambda x: -x[1])[:11])
            if f"PROFILE={pos // 1024}" in " ".join(sys.argv):
                for pc in sorted(cpu.hits):
                    print(f"{pc:x} {cpu.hits[pc]:5d} {cpu.code[pc][0]} {cpu.code[pc][1]}")
    print(f"events SFD/PHR/BYTE/END/ABORT/good: {ev}")
    print("zb_demod_feed cycles per 1024-sample block, callbacks excluded:")
    print("  ", cost)
    print(f"   mean {sum(cost) / len(cost):.0f}, worst {max(cost)}; stack {stack} octets")


main()
