#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Check that no build file or source of our own escapes the warning rule (firmware/warnings/README.md).

    firmware/warnings/check.py [--self-test]

Reads the tracked files of the repository and fails if
  1. a CMakeLists.txt or *.cmake of ours defines a target and does not give that target to zb_warnings();
  2. a build file of ours switches a warning off (-Wno-..., -w), turns errors off, sets ZB_WERROR, or names a
     system directory with -isystem, outside firmware/warnings;
  3. a source file of ours switches a diagnostic off or down with a pragma and no row of the README's table
     "Places in the source" names that file with that warning, or declares itself a system header.
It reads text and compiles nothing, so it is a guard against an oversight, not a proof: a flag built from
pieces, or a suppression by an attribute, passes. Standard library only; run by scripts/ci/lint.sh.
"""
import os
import re
import subprocess
import sys

ROOT = os.path.realpath(os.path.join(os.path.dirname(__file__), "..", ".."))
OURS = ("firmware/", "tests/host/")
NOT_OURS = ("firmware/warnings/",)
SOURCE = (".c", ".h", ".cpp", ".hpp", ".cc")
# Build files besides CMakeLists.txt and *.cmake that pass flags to a compiler.
BUILD_SCRIPTS = ("firmware/components/sdr_radio/host_test/run.sh",)
TARGET = re.compile(r"^[ \t]*(idf_component_register|add_executable|add_library)[ \t]*\([ \t]*([^)\s]*)([^)]*)\)", re.M)
# The portable components are libraries of the host build too; tests/host/CMakeLists.txt gives them to
# zb_warnings() in the loop that adds them.
HOST_LOOP = ("tests/host/CMakeLists.txt", "foreach(c zb_phy zb_mac spinel)", "zb_warnings(${c})")
HOST_LIBRARIES = ("zb_phy", "zb_mac", "spinel")
SWITCH_OFF = re.compile(r"(?<![\w-])(-Wno-[\w=+-]+|-w(?![\w-])|-fpermissive|-Wno-error\b|-isystem\b|set\s*\(\s*ZB_WERROR\b)")
PRAGMA = re.compile(r"(?:#\s*pragma|_Pragma\s*\(\s*\\?\")\s*(?:GCC|clang)\s+"
                    r"(?:diagnostic\s+(?:ignored|warning)\s+\\?\"(-W[\w=+-]+)|(system_header))")


def strip_comments(text):
    return re.sub(r"#[^\n]*", "", text)


def check(files, read, readme):
    """files: tracked paths. read(path) -> text. readme: text of the README. Returns a list of complaints."""
    bad = []
    places = readme.split("**3. Places in the source.**", 1)[-1].split("\nHow to add one", 1)[0]
    rows = [line for line in places.split("\n") if line.startswith("| `")]
    if HOST_LOOP[0] in files:
        loop = strip_comments(read(HOST_LOOP[0]))
        if HOST_LOOP[1] not in loop or HOST_LOOP[2] not in loop:
            bad.append(f"{HOST_LOOP[0]}: the loop that gives zb_phy, zb_mac and spinel to zb_warnings() is gone")
    for path in files:
        if not path.startswith(OURS) or path.startswith(NOT_OURS):
            continue
        name = os.path.basename(path)
        if name == "CMakeLists.txt" or name.endswith(".cmake") or path in BUILD_SCRIPTS:
            code = strip_comments(read(path))
            if path in BUILD_SCRIPTS:
                if "warnings/" not in code:
                    bad.append(f"{path}: does not read the flag lists of firmware/warnings")
            else:
                for m in TARGET.finditer(code):
                    kind, target, rest = m.groups()
                    if kind == "idf_component_register":
                        target = "${COMPONENT_LIB}"
                    elif re.match(r"\s*(INTERFACE|ALIAS|IMPORTED)\b", rest):
                        continue
                    elif target in HOST_LIBRARIES and path == f"firmware/components/{target}/CMakeLists.txt":
                        continue
                    if not re.search(r"zb_warnings\(\s*" + re.escape(target) + r"\s*\)", code):
                        bad.append(f"{path}: the target {target} is not given to zb_warnings()")
                if re.search(r"zb_warnings\([^)]*\bBASELINE\b", code):
                    bad.append(f"{path}: BASELINE is gone; a target is clean or it is not built")
            for m in SWITCH_OFF.finditer(code):
                bad.append(f"{path}: {m.group(1).split('(')[0].strip()}: warnings are switched off, and errors are "
                           "decided, only in firmware/warnings")
        elif path.endswith(SOURCE):
            for m in PRAGMA.finditer(read(path)):
                if m.group(2):
                    bad.append(f"{path}: #pragma system_header: a file of ours is not a system header")
                elif not any(f"`{path}`" in row and m.group(1) in row for row in rows):
                    bad.append(f"{path}: switches {m.group(1)} off (or down), and no row of the table 'Places in the "
                               "source' of firmware/warnings/README.md names this file with that warning")
    return bad


def self_test():
    readme = ("x\n**3. Places in the source.**\n| `tests/host/a.h` | `-Wfoo` | why |\n"
              "| `tests/host/d.c` | `-Wfoo` | why |\n\nHow to add one: ...")
    tree = {
        "tests/host/CMakeLists.txt": "foreach(c zb_phy zb_mac spinel)\nzb_warnings(${c})\nendforeach()\n"
                                     "add_executable(t t.c)\nzb_warnings(t)\nadd_library(f INTERFACE)\n",
        "tests/host/x/CMakeLists.txt": "add_executable(t t.c)\n",
        "tests/host/y/CMakeLists.txt": "add_executable(t t.c)\nzb_warnings(t BASELINE)\n",
        "tests/host/w/CMakeLists.txt": "add_executable(t t.c)\nzb_warnings(t)\nadd_executable(u u.c)\n",
        "tests/host/z/CMakeLists.txt": "add_library(f INTERFACE)\n# -Wno-foo in a comment\n",
        "tests/host/v/flags.cmake": "add_compile_options(-Wno-conversion)\n",
        "tests/host/s/CMakeLists.txt": "add_library(o OBJECT o.c)\nzb_warnings(o)\nset(ZB_WERROR off)\n",
        "firmware/p/CMakeLists.txt": "cmake_minimum_required(VERSION 3.22)\nproject(p)\n",
        "firmware/q/main/CMakeLists.txt": "idf_component_register(SRCS m.c)\nzb_warnings(${COMPONENT_LIB})\n"
                                          "target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-unused-function)\n",
        "firmware/r/main/CMakeLists.txt": "idf_component_register(SRCS m.c)\nzb_warnings(${COMPONENT_LIB})\n",
        "firmware/components/zb_phy/CMakeLists.txt": "add_library(zb_phy STATIC a.c)\n",
        "tests/host/a.h": '#pragma GCC diagnostic ignored "-Wfoo"\n',
        "tests/host/b.c": '_Pragma("clang diagnostic ignored \\"-Wfoo\\"")\n',
        "tests/host/c.c": "int main(void) { return 0; }\n",
        "tests/host/d.c": '#pragma GCC diagnostic ignored "-Wfoo"\n#pragma GCC diagnostic warning "-Wbar"\n',
        "tests/host/e.h": "#pragma GCC system_header\n",
        "third_party/x/CMakeLists.txt": "add_library(x x.c)\n",
        "firmware/warnings/c-clang.flags": "-Wno-padded\n",
    }
    want = {"tests/host/x/CMakeLists.txt", "tests/host/y/CMakeLists.txt", "tests/host/w/CMakeLists.txt",
            "tests/host/v/flags.cmake", "tests/host/s/CMakeLists.txt", "firmware/q/main/CMakeLists.txt",
            "tests/host/b.c", "tests/host/d.c", "tests/host/e.h"}
    got = {line.split(":", 1)[0] for line in check(sorted(tree), tree.__getitem__, readme)}
    print(f"warnings check self-test: {'ok' if got == want else f'got {sorted(got)}, expected {sorted(want)}'}")
    return 0 if got == want else 1


def main(argv):
    if argv == ["--self-test"]:
        return self_test()
    if argv:
        print(__doc__, file=sys.stderr)
        return 2
    files = subprocess.run(["git", "ls-files", "-z"], cwd=ROOT, check=True, capture_output=True).stdout.decode()
    files = [f for f in files.split("\0") if f and os.path.isfile(os.path.join(ROOT, f))]

    def read(path):
        with open(os.path.join(ROOT, path), errors="replace") as f:
            return f.read()

    bad = check(files, read, read("firmware/warnings/README.md"))
    for line in bad:
        print(f"warnings: {line}", file=sys.stderr)
    print(f"warnings: {len(bad)} complaint(s) in the build files and sources of {' and '.join(OURS)}")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
