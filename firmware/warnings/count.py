#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Count compiler warnings in build logs, per flag and per part of the source tree.

    firmware/warnings/count.py [--json FILE] [--list] LABEL=LOG[@DIR] [LABEL=LOG[@DIR] ...]

LABEL names a compiler ("gcc15", "clang"); several logs may share one. DIR is the directory that relative
paths in the log start from, default the repository. A warning is counted once per
label however many translation units or builds report it: the key is file, line, column and flag. A
warning without a file (about the command line or the installation) is counted under "command line".
Several messages at one position with one flag count once. Warnings that -Werror turned into errors are
counted too; colour codes in the log are ignored.
Prints Markdown. --list also prints every warning, for working through them. Standard library only.
"""
import collections
import json
import os
import re
import sys

ROOT = os.path.realpath(os.path.join(os.path.dirname(__file__), "..", ".."))
# A warning, or the error that -Werror made of one: "error: ... [-Werror=flag]" (GCC), "[-Werror,-Wflag]" (clang).
LINE = re.compile(r"^(?P<file>[^\s:][^:]*):(?P<line>\d+):(?:(?P<col>\d+):)? "
                  r"(?:warning: (?P<text>.*?)(?: \[(?P<flag>-W[^\]]*)\])?"
                  r"|error: (?P<etext>.*?) \[(?P<eflag>-Werror[=,][^\]]*)\])$")
COLOUR = re.compile(r"\x1b\[[0-9;]*[mK]")
# A warning about the command line or the installation has no file: "cc1: warning: ... [-Wflag]".
NOWHERE = re.compile(r"^(?:[\w.+-]+: )?(?:warning|error): (?P<text>.*?) \[(?P<flag>-W[^\]]*)\]$")
# First match wins.
AREAS = [
    ("third_party/_fetched/", "radio driver"),
    ("third_party/", "third_party"),
    ("firmware/components/zb_phy/", "zb_phy"),
    ("firmware/components/zb_mac/", "zb_mac"),
    ("firmware/components/spinel/", "spinel"),
    ("firmware/components/sdr_radio/host_test/", "sdr_radio host test"),
    ("firmware/components/sdr_radio/", "sdr_radio"),
    ("firmware/components/board/", "board"),
    ("firmware/rcp/", "rcp"),
    ("firmware/bringup_coex/", "bringup_coex"),
    ("firmware/bringup/", "bringup"),
    ("tests/host/rcp_sim/", "rcp_sim"),
    ("tests/host/", "tests/host"),
]
OURS = [name for prefix, name in AREAS[2:]]


def area_of(path):
    path = os.path.realpath(path)
    if not path.startswith(ROOT + os.sep):
        return "outside the repository", path
    rel = os.path.relpath(path, ROOT)
    if "/build/" in "/" + rel or rel.startswith("build/"):
        return "generated", rel
    for prefix, name in AREAS:
        if rel.startswith(prefix):
            return name, rel
    return "other", rel


def flag_of(text):
    text = re.sub(r"^-Werror[=,]", "", text or "(no flag)")
    text = text if text.startswith(("-W", "(")) else "-W" + text
    return re.sub(r"=$", "", text)


def read(label, log, seen):
    log, _, base = log.partition("@")
    with open(log, errors="replace") as f:
        for raw in f:
            text = COLOUR.sub("", raw.rstrip("\n"))
            m = LINE.match(text)
            if not m:
                m = NOWHERE.match(text)
                if m:
                    seen.setdefault((label, "(no file) " + m["text"], 0, 0, flag_of(m["flag"])),
                                    ("command line", m["text"]))
                continue
            path = m["file"]
            if not os.path.isabs(path):
                path = os.path.join(base or ROOT, path)
            area, rel = area_of(path)
            seen.setdefault((label, rel, int(m["line"]), int(m["col"] or 0), flag_of(m["flag"] or m["eflag"])),
                            (area, m["text"] or m["etext"]))


def table(rows, columns, counts):
    out = ["| | " + " | ".join(columns) + " | all |", "|---|" + "---:|" * (len(columns) + 1)]
    for row in rows:
        cells = [counts.get((row, c), 0) for c in columns]
        out.append(f"| `{row}` | " + " | ".join(str(c) if c else "" for c in cells) + f" | {sum(cells)} |")
    totals = [sum(counts.get((r, c), 0) for r in rows) for c in columns]
    out.append("| **all** | " + " | ".join(str(t) for t in totals) + f" | {sum(totals)} |")
    return "\n".join(out)


def main(argv):
    out_json = None
    listing = False
    logs = []
    while argv:
        a = argv.pop(0)
        if a == "--json":
            out_json = argv.pop(0)
        elif a == "--list":
            listing = True
        elif "=" in a:
            logs.append(a.split("=", 1))
        else:
            print(__doc__, file=sys.stderr)
            return 2
    seen = {}
    for label, log in logs:
        read(label, log, seen)
    labels = list(dict.fromkeys(label for label, _ in logs))
    for label in labels:
        mine = {k: v for k, v in seen.items() if k[0] == label}
        by = collections.Counter((k[4], v[0]) for k, v in mine.items())
        areas = [a for a in OURS if any(k[1] == a for k in by)]
        others = sorted({k[1] for k in by} - set(OURS))
        flags = sorted({k[0] for k in by}, key=lambda fl: -sum(n for (f2, _), n in by.items() if f2 == fl))
        print(f"### {label}: {sum(1 for v in mine.values() if v[0] in OURS)} warnings in our code, "
              f"{sum(1 for v in mine.values() if v[0] not in OURS)} elsewhere\n")
        print(table(flags, areas + others, by))
        print()
    if listing:
        for (label, rel, line, col, flag), (area, text) in sorted(seen.items()):
            print(f"{label}\t{area}\t{rel}:{line}:{col}\t{flag}\t{text}")
    if out_json:
        with open(out_json, "w") as f:
            json.dump([{"compiler": k[0], "file": k[1], "line": k[2], "column": k[3], "flag": k[4],
                        "area": v[0], "text": v[1]} for k, v in sorted(seen.items())], f, indent=1)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
