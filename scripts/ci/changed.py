#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Which parts of the pipeline can a change affect?

    scripts/ci/changed.py BASE HEAD    the files that differ between the merge base of the two and HEAD
    scripts/ci/changed.py --all        everything, for a push to main or a manual run
    scripts/ci/changed.py --self-test

Prints one line "area=true" or "area=false" for each area, and appends them to $GITHUB_OUTPUT if set.
The workflows start a job only if its area is true (docs/DEVELOPMENT.md, "Continuous integration").

    firmware   the builds of firmware.yml
    host       ctest, the thread sanitizer and sdr_radio of host-tests.yml
    app        the update app's tests of host-tests.yml
    image      app-image.yml

The rules err towards running: a path that no rule names affects everything, and so does a comparison that
cannot be made. Only RULES decides; the first rule that matches a path wins. Standard library only.
"""
import fnmatch
import os
import subprocess
import sys

AREAS = ("firmware", "host", "app", "image")
ALL = frozenset(AREAS)
NONE = frozenset()

# (pattern, areas). "*" also matches "/". Order matters.
RULES = [
    # The app: its documentation and changelog are read by its tests, so they come before the rule for *.md.
    ("host/gateway_firmware/*", {"app", "image"}),
    ("tests/host/gateway_firmware/*", {"app"}),
    ("repository.yaml", {"app", "image"}),
    # Text that nothing builds or tests. Lint always runs and reads it for local details.
    ("docs/*", NONE),
    ("*.md", NONE),
    ("LICENSE", NONE),
    (".gitignore", NONE),
    # Each workflow file affects its own jobs; release.yml has its own trigger and nothing here.
    (".github/workflows/firmware.yml", {"firmware"}),
    (".github/workflows/host-tests.yml", {"host", "app"}),
    (".github/workflows/app-image.yml", {"image"}),
    (".github/workflows/lint.yml", NONE),
    (".github/workflows/release.yml", NONE),
    ("scripts/ci/firmware-build.sh", {"firmware"}),
    ("scripts/ci/app-image.sh", {"image"}),
    ("scripts/ci/host-tests.sh", {"host", "app"}),
    ("scripts/ci/lint.sh", NONE),
    ("scripts/ci/check_local_details.py", NONE),
    ("scripts/ci/local-details.allow", NONE),
    # The firmware's sources are compiled into the host tests and the simulator, which the app's tests use;
    # the app's tests also read the partition table and the sdkconfig defaults.
    ("firmware/*", {"firmware", "host", "app"}),
    ("tests/host/*", {"host", "app"}),
    ("host/*", {"host"}),
    # Everything else (scripts, third_party, this file, new top-level files): all of it.
]


def areas_of(path):
    for pattern, areas in RULES:
        if fnmatch.fnmatchcase(path, pattern):
            return frozenset(areas)
    return ALL


def affected(paths):
    out = set()
    for path in paths:
        out |= areas_of(path)
    return out


def changed_paths(base, head):
    """Paths that differ, old and new names of renamed files included. None if git cannot tell."""
    try:
        text = subprocess.run(["git", "diff", "--name-only", "--no-renames", "-z", f"{base}...{head}", "--"],
                              check=True, capture_output=True).stdout.decode()
    except (OSError, subprocess.CalledProcessError, UnicodeDecodeError):
        return None
    return [p for p in text.split("\0") if p]


def self_test():
    cases = [
        (["README.md", "docs/HOME-ASSISTANT.md", "docs/measurements/M1-bringup.md", "LICENSE"], set()),
        (["host/ziggurat/README.md", "firmware/components/README.md"], set()),
        (["host/gateway_firmware/DOCS.md"], {"app", "image"}),
        (["host/gateway_firmware/gateway_firmware/port.py"], {"app", "image"}),
        (["tests/host/gateway_firmware/test_port.py"], {"app"}),
        (["firmware/rcp/main/main.c"], {"firmware", "host", "app"}),
        (["firmware/rcp/partitions.csv"], {"firmware", "host", "app"}),
        (["tests/host/zb_mac/test_mac_rx.c"], {"host", "app"}),
        (["host/tools/spinel_probe.py"], {"host"}),
        ([".github/workflows/firmware.yml"], {"firmware"}),
        ([".github/workflows/release.yml", "scripts/ci/lint.sh"], set()),
        (["scripts/fetch-deps.sh"], set(AREAS)),
        (["scripts/ci/changed.py"], set(AREAS)),
        (["third_party/esp32s3-zigbee-sdr/x.c"], set(AREAS)),
        (["Makefile"], set(AREAS)),
        (["docs/PLAN.md", "host/tools/serial_bridge.py"], {"host"}),
        ([], set()),
    ]
    wrong = [(paths, sorted(affected(paths)), sorted(want)) for paths, want in cases if affected(paths) != want]
    for paths, got, want in wrong:
        print(f"changed.py self-test: {paths}: {got}, expected {want}", file=sys.stderr)
    print(f"changed.py self-test: {len(cases)} cases, {len(wrong)} wrong")
    return 1 if wrong else 0


def main(argv):
    if argv == ["--self-test"]:
        return self_test()
    if argv == ["--all"]:
        result, why = set(AREAS), "everything: not a pull request"
    elif len(argv) == 2 and all(a and not a.startswith("-") for a in argv):
        paths = changed_paths(*argv)
        if paths is None:
            result, why = set(AREAS), "everything: the two commits cannot be compared"
        else:
            result, why = affected(paths), f"{len(paths)} changed file(s)"
            for path in paths:
                print(f"  {path}: {', '.join(sorted(areas_of(path))) or 'nothing'}", file=sys.stderr)
    else:
        print(__doc__, file=sys.stderr)
        return 2
    print(f"changed.py: {why}", file=sys.stderr)
    lines = [f"{area}={'true' if area in result else 'false'}" for area in AREAS]
    print("\n".join(lines))
    if os.environ.get("GITHUB_OUTPUT"):
        with open(os.environ["GITHUB_OUTPUT"], "a") as f:
            f.write("\n".join(lines) + "\n")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
