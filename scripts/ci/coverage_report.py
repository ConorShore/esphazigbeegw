#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Turns what gcov and coverage.py measured into one form, tables and badges (docs/DEVELOPMENT.md, section 9).

    coverage_report.py gcov NAME OUT.json COMPONENT[,COMPONENT...] BUILD_DIR...
        lines and branches of firmware/components/COMPONENT/src and include, from every object that GCC compiled with
        --coverage below the build directories. GCC's gcov is called for each (GCOV, default "gcov")
    coverage_report.py app COVERAGE.json OUT.json     the same from the output of "coverage json"
    coverage_report.py table REPORT.json...           Markdown, for the job summary
    coverage_report.py badges OUT_DIR REPORT.json...  OUT_DIR/coverage-NAME.json for shields.io, one per report
    coverage_report.py --self-test

A line or a branch counts as reached if any test program reached it. Percentages are rounded down, so 100 % means all.
Standard library only.
"""
import json
import os
import pathlib
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[2]
COMPONENTS = "firmware/components"
# Not part of any firmware: the receiver that zb_demod.c is compared with in tests/host/zb_phy/bench.
LEFT_OUT = {f"{COMPONENTS}/zb_phy/src/zb_demod_ref.c"}
BADGES = {"c": "portable C coverage", "app": "app coverage"}  # report name: label
COLOURS = ((90, "brightgreen"), (80, "green"), (70, "yellowgreen"), (60, "yellow"), (50, "orange"), (0, "red"))
KEYS = ("lines", "lines_hit", "branches", "branches_hit")


def percent(hit, total):
    return 100 * hit // total if total else 100


# ---- gcov --------------------------------------------------------------------------------------------------

def merge(files, data, root, wanted):
    """Add the output of gcov for one object to files: {path: {line: [count, [branch counts]]}}."""
    base = pathlib.Path(data["current_working_directory"])
    for entry in data["files"]:
        path = pathlib.Path(os.path.normpath(base / entry["file"]))
        if not path.is_relative_to(root):
            continue
        name = path.relative_to(root).as_posix()
        if name in LEFT_OUT or not name.startswith(wanted):
            continue
        here = {}  # one object may have a line twice, for instance from an inlined function
        for line in entry["lines"]:
            seen = here.setdefault(line["line_number"], [0, []])
            seen[0] += line["count"]
            seen[1] += [b["count"] for b in line["branches"]]
        lines = files.setdefault(name, {})
        for number, (count, branches) in here.items():
            seen = lines.setdefault(number, [0, []])
            seen[0] += count
            seen[1] += [0] * (len(branches) - len(seen[1]))
            for i, n in enumerate(branches):
                seen[1][i] += n


def count(lines):
    branches = [n for _, numbers in lines.values() for n in numbers]
    missed = sorted(number for number, (n, _) in lines.items() if not n)
    return {**dict(zip(KEYS, (len(lines), len(lines) - len(missed), len(branches), sum(n > 0 for n in branches)))),
            "missed": missed}


def from_gcov(name, components, directories):
    wanted = tuple(f"{COMPONENTS}/{c}/{part}/" for c in components for part in ("src", "include"))
    files = {}
    for directory in directories:
        notes = sorted(pathlib.Path(directory).resolve().rglob("*.gcno"))
        if not notes:
            raise SystemExit(f"coverage: nothing was compiled with --coverage in {directory}")
        for note in notes:  # an object that never ran has no .gcda; gcov then reports its lines as not reached
            text = subprocess.run([os.environ.get("GCOV", "gcov"), "--json-format", "--stdout", "--branch-probabilities",
                                   str(note)], check=True, capture_output=True, text=True, cwd=note.parent).stdout
            for line in text.splitlines():
                merge(files, json.loads(line), ROOT, wanted)
    # A source that drops out of the build must not make the number better.
    sources = {p.relative_to(ROOT).as_posix() for c in components for p in (ROOT / COMPONENTS / c / "src").glob("*.c")}
    missing = sources - LEFT_OUT - set(files)
    if missing:
        raise SystemExit(f"coverage: not compiled by the tests: {', '.join(sorted(missing))}")
    return {"name": name, "files": {path: count(lines) for path, lines in sorted(files.items())}}


# ---- coverage.py -------------------------------------------------------------------------------------------

def from_coverage_py(data):
    files = {}
    for path, entry in sorted(data["files"].items()):
        s = entry["summary"]
        files[path] = {**dict(zip(KEYS, (s["num_statements"], s["covered_lines"], s["num_branches"], s["covered_branches"]))),
                       "missed": entry["missing_lines"]}
    if not files:
        raise SystemExit("coverage: coverage.py measured no file")
    return {"name": "app", "files": files}


# ---- output ------------------------------------------------------------------------------------------------

def total(rows):
    return {key: sum(row[key] for row in rows) for key in KEYS}


def ranges(numbers, limit=12):
    """[3, 4, 5, 9] -> "3-5, 9". Numbers with only blank lines or comments between them stay apart."""
    out = []
    for n in numbers:
        if out and out[-1][1] == n - 1:
            out[-1][1] = n
        else:
            out.append([n, n])
    text = [str(a) if a == b else f"{a}-{b}" for a, b in out]
    return ", ".join(text[:limit] + ([f"and {len(text) - limit} more"] if len(text) > limit else []))


def table(report):
    def cells(label, row):
        pairs = ((row["lines_hit"], row["lines"]), (row["branches_hit"], row["branches"]))
        return f"| {label} | " + " | ".join(f"{percent(*p)} % ({p[0]} of {p[1]})" if p[1] else "none" for p in pairs) + \
            f" | {ranges(row.get('missed', []))} |"

    files, groups = report["files"], {}
    for path, row in files.items():
        parts = path.split("/")
        group = parts[2] if path.startswith(COMPONENTS) else "/".join(parts[:-1])
        groups.setdefault(group, {})[parts[-1]] = row
    out = [f"#### Coverage: {report['name']}", "", "| | Lines | Branches | Lines not reached |", "|---|---|---|---|"]
    for group, rows in groups.items():
        out.append(cells(f"**{group}**", total(rows.values())))
        out += [cells(f"`{name}`", row) for name, row in rows.items()]
    if len(groups) > 1:
        out.append(cells("**Total**", total(files.values())))
    return "\n".join(out) + "\n"


def badge(report):
    row = total(report["files"].values())
    if not row["lines"]:
        raise SystemExit(f"coverage: no lines in the report {report['name']}")
    value = percent(row["lines_hit"], row["lines"])
    return {"schemaVersion": 1, "label": BADGES[report["name"]], "message": f"{value} %",
            "color": next(colour for limit, colour in COLOURS if value >= limit)}


def write(path, data):
    pathlib.Path(path).write_text(json.dumps(data, indent=1) + "\n", encoding="utf-8")


def self_test():
    def lines(*rows):
        return [{"line_number": n, "count": c, "branches": [{"count": b} for b in branches]} for n, c, branches in rows]

    root, files = pathlib.Path("/r"), {}
    a, h = f"{COMPONENTS}/a/src/a.c", f"{COMPONENTS}/a/include/a.h"
    wanted = (f"{COMPONENTS}/a/src/", f"{COMPONENTS}/a/include/")
    for found in ([{"file": f"/r/{a}", "lines": lines((1, 2, []), (2, 0, [0, 0]), (3, 5, [5, 0]))},
                   {"file": f"../{h}", "lines": lines((7, 0, [0, 0]))},
                   {"file": "/r/tests/t.c", "lines": lines((1, 1, []))}, {"file": "/usr/x.h", "lines": lines((1, 1, []))},
                   {"file": f"/r/{COMPONENTS}/b/src/b.c", "lines": lines((1, 1, []))}],
                  [{"file": f"../{h}", "lines": lines((7, 1, [0, 1]), (7, 1, [1, 0]))}]):
        merge(files, {"current_working_directory": "/r/build", "files": found}, root, wanted)
    c = {"name": "c", "files": {path: count(rows) for path, rows in files.items()}}
    app = from_coverage_py({"files": {"x/y.py": {"summary": {
        "num_statements": 1000, "covered_lines": 999, "num_branches": 4, "covered_branches": 2}, "missing_lines": [7]}}})
    checks = [
        (c["files"][a], {**dict(zip(KEYS, (3, 2, 4, 1))), "missed": [2]}),
        (c["files"][h], {**dict(zip(KEYS, (1, 1, 4, 2))), "missed": []}),
        (len(c["files"]), 2),
        (badge(c), {"schemaVersion": 1, "label": "portable C coverage", "message": "75 %", "color": "yellowgreen"}),
        (badge(app), {"schemaVersion": 1, "label": "app coverage", "message": "99 %", "color": "brightgreen"}),
        ("| **a** | 75 % (3 of 4) | 37 % (3 of 8) |  |" in table(c), True),
        ("| `y.py` | 99 % (999 of 1000) | 50 % (2 of 4) | 7 |" in table(app), True),
        (ranges([3, 4, 5, 9, 11], 2), "3-5, 9, and 1 more"),
        ([percent(0, 5), percent(5, 5), percent(0, 0)], [0, 100, 100]),
    ]
    with tempfile.TemporaryDirectory() as d:
        write(f"{d}/c.json", c)
        main(["badges", f"{d}/out", f"{d}/c.json"])
        checks.append((json.loads(pathlib.Path(d, "out/coverage-c.json").read_text()), badge(c)))
    wrong = [(got, want) for got, want in checks if got != want]
    for got, want in wrong:
        print(f"coverage_report.py self-test: {got}, expected {want}", file=sys.stderr)
    print(f"coverage_report.py self-test: {len(checks)} checks, {len(wrong)} wrong")
    return 1 if wrong else 0


def main(argv):
    if argv == ["--self-test"]:
        return self_test()
    what, args = (argv[0], argv[1:]) if argv else ("", [])
    if what == "gcov" and len(args) >= 4:
        write(args[1], from_gcov(args[0], args[2].split(","), args[3:]))
    elif what == "app" and len(args) == 2:
        write(args[1], from_coverage_py(json.loads(pathlib.Path(args[0]).read_text(encoding="utf-8"))))
    elif what == "table" and args:
        print("\n".join(table(json.loads(pathlib.Path(p).read_text(encoding="utf-8"))) for p in args))
    elif what == "badges" and len(args) >= 2:
        reports = [json.loads(pathlib.Path(p).read_text(encoding="utf-8")) for p in args[1:]]
        pathlib.Path(args[0]).mkdir(parents=True, exist_ok=True)
        for report in reports:
            write(pathlib.Path(args[0], f"coverage-{report['name']}.json"), badge(report))
    else:
        print(__doc__, file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
