#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Write the seed corpora of the fuzz targets, tests/host/fuzz/corpus/<target>/seed-*.

    tests/host/fuzz/make_seeds.py            write them again
    tests/host/fuzz/make_seeds.py --check    exit 1 if the files differ from what would be written

The frames and commands are read out of the unit tests and the simulator's scripts, so that there is one place for
them. Other files in the corpora (regress-*: inputs that once crashed) are left alone. Standard library only.
"""
import pathlib
import re
import sys

FUZZ = pathlib.Path(__file__).resolve().parent
HOST = FUZZ.parent
CORPUS = FUZZ / "corpus"


def name_of(text):
    return re.sub(r"[^a-z0-9]+", "-", text.lower()).strip("-")[:48]


def octets(text):
    """The numbers of a C initializer."""
    return bytes(int(n, 0) & 0xFF for n in re.findall(r"0x[0-9A-Fa-f]+|\b\d+\b", text))


def mac_frames():
    """(name, PSDU) of the tables in test_mac_rx.c."""
    text = (HOST / "zb_mac/test_mac_rx.c").read_text()
    for macro in ("EXT_LE", "CHILD_LE"):
        value = re.search(rf"#define {macro} (.*)", text)[1]
        text = re.sub(rf"\b{macro}\b(?! 0x)", value, text)
    for name, length, body in re.findall(r'\{"([^"]+)",\s*(\d+),\s*\{([^}]*)\}', text):
        yield name_of(name), octets(body).ljust(int(length), b"\0")


def mac_rx():
    seeds = {}
    stream = b""
    for name, psdu in mac_frames():
        frame = bytes((len(psdu), 1)) + psdu
        seeds[name] = bytes((0, 0x0B)) + frame
        stream += frame
    seeds["all-frames"] = bytes((0, 0x0A)) + stream
    seeds["all-frames-promiscuous"] = bytes((2, 0)) + stream
    seeds["all-frames-no-addresses"] = bytes((0x58, 3)) + stream
    seeds["all-frames-full-tables"] = bytes((0, 0xFF)) + stream
    return seeds


def hdlc():
    text = (HOST / "spinel/vectors.h").read_text()
    seeds, wires = {}, b""
    for name, payload, wire in re.findall(r'\.name = "(\w+)".*?\.payload = \{(.*?)\}.*?\.wire = \{(.*?)\}', text, re.S):
        wires += octets(wire)
        if name in ("tx_zoh", "tx_ok_acked", "set_chan_17", "rx_data_request"):
            seeds["encode-" + name_of(name)] = bytes((1, 44)) + octets(payload)
    seeds["decode-all"] = bytes((0, 255)) + wires
    seeds["decode-small-buffer"] = bytes((0, 9)) + wires
    seeds["decode-damaged"] = bytes((0, 64)) + b"\x7e\x01\x7e\x01\x7d\x7e\x11\x7d\x13\x31\x7e\x7e" + wires[1:40]
    seeds["values"] = bytes((2, 20, 9)) + bytes(range(9)) + bytes((1, 2, 3)) + bytes(range(16, 30)) + \
        b"\xf0\x79" + bytes(range(8)) + b"\x03\x00abc"
    return seeds


def hexadecimal(text):
    return bytes.fromhex(re.sub(r"\s", "", text))


def spinel():
    """One seed per unit test that sends commands: its commands in order, results of transmits after each."""
    seeds = {}
    for file in ("test_rcp.c", "test_startup.c", "test_adversarial.c"):
        text = (HOST / "spinel" / file).read_text()
        for name, body in re.findall(r"^TEST\((\w+)\)\n\{(.*?)^\}", text, re.S | re.M):
            commands = [hexadecimal(h) for h in re.findall(r'\b(?:SEND|EXCHANGE)\("([0-9A-Fa-f ]+)"', body)]
            commands = [c for c in commands if len(c) < 128]
            if not commands:
                continue
            out = b"\0"
            if "enable()" in body or "start" in body:
                out += b"\x04\x81\x03\x20\x01\x04\x81\x03\x37\x01"
            for c in commands:
                out += bytes((len(c),)) + c
                if c[1:3] == b"\x03\x71":
                    out += b"\x81\0\x03\xa5"  # transmitted, acknowledged with frame pending
                if c[1:3] == b"\x03\x30":
                    out += b"\x82\xb5"  # energy of one channel
            seeds[name_of(name)] = out
    poll = bytes.fromhex("6388 5a 6210 0000 3412 04 a4fe")
    seeds["received-frame"] = b"\0\x04\x81\x03\x20\x01\x04\x81\x03\x37\x01\x80" + \
        bytes((len(poll) - 5, 4, 0xC4, 255)) + bytes(8) + poll + b"\x83\x05"
    seeds["restored"] = bytes((1, 7, 0, 15, 5, 0xB5, 0x62, 0x10, 0, 0)) + bytes(range(8)) + b"\x03\x82\x02\x21"
    seeds["long-and-refused"] = b"\0\x86\x03" + b"\x97\x04\x04\x04\0\x83\x03\x85\x26" + b"\x86\0\x87\x11\x04\x02\0\x83\x02" + \
        b"\x88\xff\0" + b"\x85\x00\x04\x83\x03\x21\x0f"
    transmit = hexadecimal("82 03 71 05 00 01 00 01 00 00 0F")  # lost_output_does_not_wedge
    seeds["transmit-queue-full"] = b"\0\x04\x81\x03\x20\x01" + bytes((len(transmit),)) + transmit + b"\x89\x0f\x8f"
    # Operations 10 (0x9A: with "receiver on" first) and 11 of the target; fuzz_host.h has their fields.
    for length in (2, 3, 127, 128):
        seeds[f"transmit-{length}-octets"] = b"\0" + bytes((0x9A, length, 1, 4, 3)) + b"\xa5\x61\x88\x2a\x81\0"
    seeds["transmit-queue-full-of-longest"] = b"\0" + bytes((0x9A, 127, 1, 0xF4, 0, 0x7E)) + \
        b"\4\3\1\0\0\0" + bytes(8) + b"\x0f\x89\x0f\x8f"
    seeds["match-tables-full"] = b"\0" + match_tables(0x8B)
    return seeds


def match_tables(operation):
    """For both kinds: 64 addresses, one more, one less, one more, too many at once, twice the same."""
    return b"".join(bytes((operation, kind | how, count, first)) for kind in (0, 1) for how, count, first in (
        (0x08, 64, 0), (0x0A, 1, 64), (0x0C, 1, 3), (0x0A, 1, 64), (0x0A, 1, 65), (0x08, 65, 0), (0x02, 2, 5)))


def rcp_sim():
    """The scripts of the simulator: what the host sends, and what the devices do, with the time between."""
    seeds = {}
    for path in sorted((HOST / "rcp_sim/scripts").glob("*.sim")):
        out, now = b"", 0
        for line in path.read_text().splitlines():
            found = re.match(r"at (\d+)(us|ms|s) (\w+) (.*)", line.split("#")[0].strip())
            if not found or found[3] == "expect":
                continue
            at = int(found[1]) * {"us": 1, "ms": 1000, "s": 1000000}[found[2]]
            wait, now = max(0, at - now), max(at, now)
            while wait >= 2000:
                step = min(255, wait // 2000)
                out, wait = out + bytes((0x83, step)), wait - 2000 * step
            if wait >= 64:
                out += bytes((0x82, wait // 64))
            order = found[4].split()
            if found[3] == "host":
                payload = hexadecimal(found[4])
                out += bytes((len(payload),)) + payload
            elif order[0] == "poll":
                out += b"\x85" if "src=ext" not in order else b"\x95"
            elif order[0] == "join":
                out += b"\x86"
            elif order[0] == "send":
                body = hexadecimal("".join(o for o in order[1:] if "=" not in o))
                out += bytes((0xB4, len(body))) + body
            elif found[3] == "noise":
                out += b"\x87\xd0\x40"
        seeds[name_of(path.stem)] = out
    on = b"\x04\x81\x03\x20\x01"
    seeds["longest-transmits"] = on + b"".join(
        bytes((0xC6, length, 1, 4, 3)) + b"\xa5\x61\x88\x2a\x83\x05" for length in (127, 128, 3))
    seeds["match-tables-full"] = on + match_tables(0xC5)
    return seeds


def demod():
    frames = dict(mac_frames())
    good, seeds = 4 | 7 << 3, {}

    def frame(psdu, control=good, phr=None, amplitude=40, noise=0, carrier=0, dc=0, then=b"\0"):
        return bytes((control, amplitude, noise, carrier & 255, dc & 255, 9, 1, len(psdu) if phr is None else phr,
                      len(psdu))) + psdu + then
    ack, poll = frames["ack"], frames["poll-listed"]
    seeds["ack"] = frame(ack)
    seeds["poll-inverted-offset"] = frame(poll, control=good | 2, carrier=90, dc=20)
    seeds["poll-noise"] = frame(poll, noise=20, carrier=-50)
    seeds["odd-runs"] = frame(ack, then=b"\0" + bytes((1, 130, 0, 13, 0, 3, 2, 16, 0, 1, 1, 9)))
    seeds["gaps"] = frame(poll, then=b"\0" + bytes((2, 60, 3, 16, 2, 4, 5, 4, 2, 4, 6, 16, 2, 4, 3, 200, 2, 9, 4, 1)))
    seeds["reset-inside"] = frame(poll, then=b"\0" + bytes((2, 70, 7, 0)))
    seeds["stop-at-end"] = frame(ack, control=4 | 3 << 3)
    seeds["bad-length"] = frame(ack, phr=3)
    seeds["longer-than-sent"] = frame(ack, phr=40)
    seeds["clipped"] = frame(ack, amplitude=255, dc=100)
    seeds["written-out"] = bytes((1 | 7 << 3,)) + bytes((63, 255, 0, 63, 0, 255, 7, 128, 128) * 12)
    return seeds


def main(argv):
    check = argv == ["--check"]
    if argv and not check:
        print(__doc__, file=sys.stderr)
        return 2
    wrong = 0
    for make in (mac_rx, hdlc, spinel, rcp_sim, demod):
        folder = CORPUS / make.__name__
        want = {"seed-" + name: data for name, data in make().items()}
        have = {p.name: p.read_bytes() for p in folder.glob("seed-*")}
        if check:
            wrong += want != have
            print(f"{make.__name__}: {len(have)} seeds" + ("" if want == have else
                  "; NOT what the unit tests give now: run tests/host/fuzz/make_seeds.py"))
            continue
        folder.mkdir(parents=True, exist_ok=True)
        for name in have.keys() - want.keys():
            (folder / name).unlink()
        for name, data in want.items():
            (folder / name).write_bytes(data)
        print(f"{make.__name__}: {len(want)} seeds, {sum(map(len, want.values()))} octets")
    return 1 if wrong else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
