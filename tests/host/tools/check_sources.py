#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Check the rules for the pure C components: no heap, no floating point, no platform headers."""
import pathlib
import re
import sys

RULES = [
    (r"\b(float|double)\b", "floating point"),
    (r"\b(malloc|calloc|realloc|free|alloca)\s*\(", "heap or alloca"),
    (r"\b(printf|fprintf|puts|assert)\s*\(", "stdio or assert"),
    (r"__builtin_popcount", "popcount builtin (a libgcc call on xtensa)"),
    (r'#\s*include\s*[<"](?!(stdint|stdbool|stddef|stdatomic|string)\.h[>"]'
     r'|(zb|rcp|spinel)_\w+\.h")(?!\s)', "include outside the allowed set"),
]


def main() -> int:
    root = pathlib.Path(sys.argv[1])
    bad = files = 0
    for comp in ("zb_phy", "zb_mac", "spinel"):
        for path in sorted((root / comp).rglob("*.[ch]")):
            files += 1
            text = path.read_text()
            # Blank out comments, keeping line numbers.
            text = re.sub(r"/\*.*?\*/|//[^\n]*",
                          lambda m: "\n" * m.group().count("\n"), text, flags=re.S)
            for number, line in enumerate(text.split("\n"), 1):
                for pattern, what in RULES:
                    if re.search(pattern, line) and "ZB_PHY_PORT_HEADER" not in line:
                        print(f"{path}:{number}: {what}: {line.strip()}")
                        bad += 1
    print(f"{files} files, {bad} violations")
    return 1 if bad or not files else 0


sys.exit(main())
