#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Fail if details of somebody's machine or network are in the tree.

    scripts/ci/check_local_details.py              every tracked file, and the file names
    scripts/ci/check_local_details.py --stdin NAME  text on standard input (commit messages)
    scripts/ci/check_local_details.py --self-test   prove that each rule fires and each placeholder passes

Rules (docs/DEVELOPMENT.md, "Continuous integration"):
  home     a home directory with a user name in it
  lan      a private, link-local or carrier-NAT IPv4 address, or a private IPv6 address
  serial   a device path, or a pyserial hardware id, that carries a USB serial number
  scratch  a temporary or agent directory of one machine
  email    an e-mail address

Write placeholders instead: /Users/<name>, ~/..., <gateway-ip>, 192.168.x.y, /dev/cu.usbmodemXXXX,
/dev/serial/by-id/usb-..._XXXX-if00, user@example.com. A true exception goes into local-details.allow
next to this file. The rules are deliberately generic: no real identifier belongs in this file either.
"""
import fnmatch
import pathlib
import re
import subprocess
import sys

HERE = pathlib.Path(__file__).resolve().parent
ROOT = HERE.parents[1]
ALLOW_FILE = HERE / "local-details.allow"

# Names that say nothing about a person.
GENERIC_USERS = {"you", "user", "username", "name", "example", "shared", "runner"}
GENERIC_MAIL = re.compile(
    r"(@|\.)example\.(com|org|net)$|@users\.noreply\.github\.com$|^(noreply|no-reply|git)@", re.I)

HOME = re.compile(r"(?<![A-Za-z0-9._~-])(?:/(?:Users|home)/|[A-Za-z]:\\Users\\)([A-Za-z0-9._-]+)")
IPV4 = re.compile(r"(?<![0-9A-Za-z.])(\d{1,3})\.(\d{1,3})\.(\d{1,3})\.(\d{1,3})(?![0-9A-Za-z]|\.[0-9])")
IPV6 = re.compile(r"(?<![0-9A-Za-z:])(?:fe[89ab][0-9a-f]|f[cd][0-9a-f]{2}):[0-9a-f:]*:[0-9a-f]{1,4}(?![0-9A-Za-z:])", re.I)
TTY = re.compile(r"/dev/(?:cu|tty)\.[A-Za-z_-]*(?:usb|USB|SLAB)[A-Za-z_-]*([A-Za-z0-9_-]*)")
BY_ID = re.compile(r"/dev/serial/by-id/usb-[A-Za-z0-9_.:+-]*?_([A-Za-z0-9]+)-if[0-9]+")
HWID = re.compile(r"\b(?:(?:SER|SNR)=|iSerial\s+\d+\s+|[Ss]erial\s+[Nn]umber\s*[=:]\s*)([A-Za-z0-9]{6,})\b")
SCRATCH = re.compile(
    r"(?:/private)?/var/folders/[A-Za-z0-9_]|/private/tmp/[A-Za-z0-9._-]|/tmp/claude[A-Za-z0-9._/-]+"
    r"|(?<![A-Za-z0-9._-])\.claude/(?:worktrees|projects)/[A-Za-z0-9._-]+|/scratchpad/[A-Za-z0-9._-]")
EMAIL = re.compile(r"(?<![A-Za-z0-9._%+/-])[A-Za-z0-9._%+-]+@(?:[A-Za-z0-9-]+\.)+[A-Za-z]{2,}(?![A-Za-z0-9-])")


def private_v4(a, b, c, d):
    if max(a, b, c, d) > 255:
        return False
    return (a == 10 or (a == 172 and 16 <= b <= 31) or (a == 192 and b == 168)
            or (a == 169 and b == 254) or (a == 100 and 64 <= b <= 127))


def placeholder(serial):
    """XXXX, or nothing after the device name: not a serial number."""
    return not serial or not re.search(r"\d", serial) and len(set(serial.upper())) <= 1


def findings(line):
    """(rule, matched text) for everything in one line of text."""
    for m in HOME.finditer(line):
        if m.group(1).lower() not in GENERIC_USERS:
            yield "home", m.group(0)
    for m in IPV4.finditer(line):
        if private_v4(*map(int, m.groups())):
            yield "lan", m.group(0)
    for m in IPV6.finditer(line):
        yield "lan", m.group(0)
    for rx in (TTY, BY_ID, HWID):
        for m in rx.finditer(line):
            if not placeholder(m.group(1)):
                yield "serial", m.group(0)
    for m in SCRATCH.finditer(line):
        yield "scratch", m.group(0)
    for m in EMAIL.finditer(line):
        if not GENERIC_MAIL.search(m.group(0)):
            yield "email", m.group(0)


def load_allow():
    """Lines of  <path glob> <tab or spaces> <exact text that may appear there>."""
    allow = []
    if ALLOW_FILE.exists():
        for raw in ALLOW_FILE.read_text().splitlines():
            if raw.strip() and not raw.lstrip().startswith("#"):
                glob, _, text = raw.strip().partition(" ")
                allow.append((glob, text.strip()))
    return allow


def scan(name, text, allow, out):
    count = 0
    for number, line in enumerate(text.splitlines(), 1):
        for rule, hit in findings(line):
            if any(fnmatch.fnmatch(name, glob) and hit == text_ok for glob, text_ok in allow):
                continue
            # The match itself is not printed in full: this output lands in a public log.
            shown = hit[:6] + "..." if len(hit) > 9 else hit[:3] + "..."
            out.append(f"{name}:{number}: {rule}: {shown}")
            count += 1
    return count


def tracked_files():
    listing = subprocess.run(["git", "-C", str(ROOT), "ls-files", "-z"], check=True, capture_output=True)
    return [p for p in listing.stdout.decode().split("\0") if p]


def self_test():
    # Assembled here so that no line of this file looks like the thing it forbids.
    u, h, d = "/Us" + "ers/", "/ho" + "me/", "/de" + "v/"
    bad = {
        "home": [u + "alice/esp", h + "bob/.config", "C:\\Us" + "ers\\carol\\x", "cd " + u + "dave"],
        "lan": ["192." + "168.1.20", "host 10." + "0.0.7:6638", "172." + "20.4.4", "169." + "254.3.3",
                "100." + "100.5.5", "tcp://192." + "168.50.9:6638", "fe" + "80::1c2d:3e4f", "fd" + "12:3456::9"],
        "serial": [d + "cu.usbmodem5A7B01234", d + "tty.usbserial-A10KXYZ9", d + "cu.wchusbserial5712",
                   d + "serial/by-id/usb-1a86_USB_Single_Serial_5A7B012345-if00",
                   "USB VID:PID=1A86:55D3 SE" + "R=5A7B012345 LOCATION=1-1"],
        "scratch": ["/private" + "/tmp/job-1/out", "/var/" + "folders/ab/cdef", "/tmp/" + "claude-501/x",
                    ".cla" + "ude/worktrees/ci", "/x/scratch" + "pad/notes.md"],
        "email": ["someone" + "@" + "mail.example.io", "first.last" + "@" + "company.co.uk"],
    }
    good = [
        u + "<name>/esp", "~/esp/esp-idf", h + "runner/work", h + "user/x", "https://site.example/home/page",
        "192.168.x.y", "<gateway-ip>", "127.0.0.1", "0.0.0.0", "8.8.8.8", "192.0.2.10", "section 10.2.3.4.5",
        "version 10.1.2", "v10.4.1.0-rc", d + "cu.usbmodemXXXX", d + "cu.usbmodem*", d + "ttyACM0", d + "ttyUSB0",
        d + "serial/by-id/usb-1a86_USB_Single_Serial_XXXXXXXXXX-if00", d + "serial/by-id/...", "/tmp/hello",
        "python@3.12", "command@2.5", "@serialport/bindings-cpp@13.0.1", "user@example.com",
        "1234+name@users.noreply.github.com", "noreply@anthropic.com", "USB ID 1A86:55D3", "::1", "fe80",
        "ext=00124B0001020304", "0x3fcb0000", "git@github.com:owner/repo.git",
    ]
    failed = 0
    for rule, samples in bad.items():
        for sample in samples:
            got = {r for r, _ in findings(sample)}
            if rule not in got:
                print(f"self-test: rule {rule} missed a sample (index {samples.index(sample)})")
                failed += 1
    for sample in good:
        got = list(findings(sample))
        if got:
            print(f"self-test: false alarm ({got[0][0]}) on: {sample}")
            failed += 1
    print(f"self-test: {sum(map(len, bad.values()))} forbidden and {len(good)} allowed samples, {failed} wrong")
    return 1 if failed else 0


def main(argv):
    if argv[1:2] == ["--self-test"]:
        return self_test()
    allow, out, count, files = load_allow(), [], 0, 0
    if argv[1:2] == ["--stdin"]:
        name = argv[2] if len(argv) > 2 else "<stdin>"
        count = scan(name, sys.stdin.read(), allow, out)
        files = 1
    else:
        for path in tracked_files():
            count += scan(path, path, allow, out)  # the name itself
            data = (ROOT / path).read_bytes() if (ROOT / path).is_file() else b""
            if b"\0" in data[:8192]:
                continue  # binary
            files += 1
            count += scan(path, data.decode("utf-8", "replace"), allow, out)
    for line in out:
        print(line)
    if count:
        print(f"\n{count} local detail(s) found. Replace them with a placeholder (see the top of "
              f"scripts/ci/check_local_details.py), or list a true exception in scripts/ci/local-details.allow.")
        return 1
    print(f"no local details in {files} text file(s)")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
