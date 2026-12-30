#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Which parts of the pipeline can a change affect?

    scripts/ci/changed.py BASE HEAD    the files that differ between the merge base of the two and HEAD
    scripts/ci/changed.py --all        everything, for a push to main or a manual run
    scripts/ci/changed.py --self-test

Prints one line "area=true" or "area=false" for each area, and appends them to $GITHUB_OUTPUT if set.
The workflows start a job only if its area is true (docs/DEVELOPMENT.md, "Continuous integration").

    firmware   the builds of firmware.yml
    host       ctest, the thread sanitizer, clang and sdr_radio of host-tests.yml
    app        the update app's tests of host-tests.yml, which also measure its coverage
    coverage   the coverage of the C code in host-tests.yml
    image      app-image.yml
    install    app-install.yml, the app in a real Home Assistant
    fuzz       the C targets of fuzz.yml
    fuzz_app   the fuzzing of the update app's parsers in fuzz.yml
    analyze_*  the jobs of analysis.yml: c, python, shell, actions, image (ANALYSIS_RULES)

The rules err towards running: a path that no rule names affects everything, and so does a comparison that
cannot be made. RULES decides, and the first rule that matches a path wins; ANALYSIS_RULES then adds the analysers
that read the file. Standard library only.
"""
import fnmatch
import os
import subprocess
import sys

BUILDS = ("firmware", "host", "app", "coverage", "image", "install", "fuzz", "fuzz_app")
ANALYSES = ("analyze_c", "analyze_python", "analyze_shell", "analyze_actions", "analyze_image")
AREAS = BUILDS + ANALYSES
ALL = frozenset(AREAS)
NONE = frozenset()

# (pattern, areas). "*" also matches "/". Order matters.
RULES = [
    # The app: its documentation and changelog are read by its tests, so they come before the rule for *.md.
    # Home Assistant shows these texts and does nothing else with them, so no installation is tried for them.
    ("host/gateway_firmware/*.md", {"app", "image", "fuzz_app"}),
    ("host/gateway_firmware/*", {"app", "image", "install", "fuzz_app"}),
    ("tests/host/gateway_firmware/*", {"app", "fuzz_app"}),
    ("repository.yaml", {"app", "image", "install"}),
    # Text that nothing builds or tests. Lint always runs and reads it for local details.
    ("docs/*", NONE),
    ("*.md", NONE),
    ("LICENSE", NONE),
    (".gitignore", NONE),
    # Each workflow file affects its own jobs. release.yml has its own trigger; the app's tests read how it signs.
    (".github/workflows/firmware.yml", {"firmware"}),
    (".github/workflows/host-tests.yml", {"host", "app", "coverage"}),
    (".github/workflows/app-image.yml", {"image"}),
    (".github/workflows/app-install.yml", {"install"}),
    (".github/workflows/lint.yml", NONE),
    (".github/workflows/release.yml", {"app"}),
    (".github/workflows/pins.yml", NONE),  # starts itself for its own files
    (".github/workflows/vulnerabilities.yml", NONE),  # its own trigger, like release.yml
    # Static analysis: what these files affect is in ANALYSIS_RULES.
    (".github/workflows/analysis.yml", NONE),
    (".github/dependabot.yml", NONE),
    ("scripts/ci/analyze.sh", NONE),
    ("scripts/ci/analysis/*", NONE),
    ("scripts/ci/images/analysis/*", NONE),
    ("scripts/ci/sbom/*", {"firmware", "image"}),  # the bills of materials, made by both builds
    ("*.clang-tidy", NONE),
    ("ruff.toml", NONE),
    (".shellcheckrc", NONE),
    ("scripts/ci/firmware-build.sh", {"firmware"}),
    ("scripts/ci/images/esp-idf/*", {"firmware"}),  # release.yml names it too
    ("scripts/ci/firmware-options.sh", {"firmware"}),
    ("scripts/ci/app-image.sh", {"image"}),
    ("scripts/ci/sign-release.sh", {"app"}),  # tested with the app that checks the signature; release.yml names it too
    ("scripts/ci/ha_install.py", {"install"}),
    ("scripts/ci/images/home-assistant/*", {"install"}),  # another Home Assistant
    ("scripts/ci/host-tests.sh", {"host", "app"}),
    ("scripts/ci/coverage.sh", {"app", "coverage"}),
    ("scripts/ci/coverage_report.py", {"app", "coverage"}),
    ("scripts/ci/coverage/*", {"app"}),
    ("scripts/ci/publish-badges.sh", NONE),  # runs after a push to main only, and no test calls it
    ("scripts/ci/lint.sh", {"app"}),  # its guard of the release key is tested with the signing
    ("scripts/ci/pins*", NONE),  # the lint runs its offline part
    ("scripts/ci/check_local_details.py", NONE),
    ("scripts/ci/local-details.allow", NONE),
    # Fuzzing: the fuzzed components, and the tests that the targets and their seeds are made from.
    (".github/workflows/fuzz.yml", {"fuzz", "fuzz_app"}),
    ("scripts/ci/fuzz.sh", {"fuzz", "fuzz_app"}),
    ("firmware/components/zb_*", {"firmware", "host", "app", "coverage", "fuzz"}),
    ("firmware/components/spinel/*", {"firmware", "host", "app", "coverage", "fuzz"}),
    ("firmware/components/sdr_radio/*", {"firmware", "host", "app", "coverage", "fuzz"}),
    ("firmware/components/board/*", {"firmware", "host", "app", "coverage", "fuzz"}),
    ("firmware/rcp/main/*", {"firmware", "host", "app", "coverage", "fuzz"}),
    # The fuzz targets and the coverage build are compiled with these flags too.
    ("firmware/warnings/*", {"firmware", "host", "app", "coverage", "fuzz"}),
    ("tests/host/target_check/*", {"firmware"}),  # an ESP-IDF project: built by firmware.yml only
    ("tests/host/*", {"host", "app", "coverage", "fuzz"}),
    ("firmware/rcp/partitions.csv", {"firmware", "host", "app", "fuzz_app"}),
    # The firmware's sources are compiled into the host tests and the simulator, which the app's tests use;
    # the app's tests also read the partition table and the sdkconfig defaults.
    ("firmware/*", {"firmware", "host", "app"}),
    ("host/tools/requirements.txt", {"host", "app", "fuzz_app"}),  # the pytest of all three
    ("host/*", {"host"}),
    # Everything else (scripts, third_party, this file, new top-level files): all of it.
]

# Static analysis: every rule that matches adds to what RULES said. The analysers read files by their kind.
ANALYSIS_RULES = [
    ("*.[ch]", {"analyze_c"}),
    ("*.cpp", {"analyze_c"}),  # the bring-up projects, read by CodeQL only
    ("*CMakeLists.txt", {"analyze_c"}),
    ("*.clang-tidy", {"analyze_c"}),
    ("firmware/warnings/*.flags", {"analyze_c"}),  # the flags the analysers compile with
    ("firmware/warnings/*.cmake", {"analyze_c"}),
    ("*.py", {"analyze_python"}),
    ("ruff.toml", {"analyze_python"}),
    ("*.sh", {"analyze_shell"}),
    ("host/gateway_firmware/rootfs/*", {"analyze_shell"}),  # a script without ".sh"
    (".shellcheckrc", {"analyze_shell", "analyze_actions"}),  # actionlint runs shellcheck too
    (".github/*", {"analyze_actions"}),
    (".github/workflows/analysis.yml", ANALYSES),
    ("scripts/ci/analyze.sh", ANALYSES),
    ("scripts/ci/analysis/*", ANALYSES),
    ("scripts/ci/images/analysis/*", {"analyze_image"}),
]


def areas_of(path):
    out = ALL
    for pattern, areas in RULES:
        if fnmatch.fnmatchcase(path, pattern):
            out = frozenset(areas)
            break
    for pattern, areas in ANALYSIS_RULES:
        if fnmatch.fnmatchcase(path, pattern):
            out |= frozenset(areas)
    return out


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
        (["host/gateway_firmware/DOCS.md"], {"app", "image", "fuzz_app"}),
        (["host/gateway_firmware/gateway_firmware/port.py"], {"app", "image", "install", "fuzz_app"}),
        (["host/gateway_firmware/config.yaml"], {"app", "image", "install", "fuzz_app"}),
        (["repository.yaml"], {"app", "image", "install"}),
        ([".github/workflows/app-install.yml"], {"install"}),
        (["scripts/ci/ha_install.py"], {"install"}),
        (["scripts/ci/sign-release.sh"], {"app"}),
        (["scripts/ci/release_assets.py"], set(BUILDS)),
        (["tests/host/gateway_firmware/test_port.py"], {"app", "fuzz_app"}),
        (["firmware/rcp/main/main.c"], {"firmware", "host", "app", "coverage", "fuzz"}),
        (["firmware/rcp/partitions.csv"], {"firmware", "host", "app", "fuzz_app"}),
        (["tests/host/zb_mac/test_mac_rx.c"], {"host", "app", "coverage", "fuzz"}),
        (["firmware/components/zb_mac/src/zb_mac_rx.c"], {"firmware", "host", "app", "coverage", "fuzz"}),
        (["firmware/components/zb_phy/src/zb_demod.c"], {"firmware", "host", "app", "coverage", "fuzz"}),
        (["firmware/components/spinel/include/spinel_rcp.h"], {"firmware", "host", "app", "coverage", "fuzz"}),
        (["firmware/components/sdr_radio/src/sdr_rt.c"], {"firmware", "host", "app", "coverage", "fuzz"}),
        (["tests/host/fuzz/corpus/spinel/seed-rx-vector"], {"host", "app", "coverage", "fuzz"}),
        ([".github/workflows/host-tests.yml"], {"host", "app", "coverage"}),
        (["scripts/ci/host-tests.sh"], {"host", "app"}),
        (["scripts/ci/coverage.sh"], {"app", "coverage"}),
        (["scripts/ci/coverage_report.py"], {"app", "coverage"}),
        (["scripts/ci/coverage/app.coveragerc"], {"app"}),
        (["scripts/ci/publish-badges.sh"], set()),
        (["firmware/components/board/src/board_uart.c"], {"firmware", "host", "app", "coverage", "fuzz"}),
        ([".github/workflows/fuzz.yml"], {"fuzz", "fuzz_app"}),
        (["scripts/ci/fuzz.sh"], {"fuzz", "fuzz_app"}),
        (["tests/host/target_check/main/main.c"], {"firmware"}),
        (["host/tools/spinel_probe.py"], {"host"}),
        ([".github/workflows/firmware.yml"], {"firmware"}),
        (["scripts/ci/firmware-options.sh"], {"firmware"}),
        (["firmware/warnings/c-gcc.flags"], {"firmware", "host", "app", "coverage", "fuzz"}),
        (["firmware/warnings/README.md"], set()),
        ([".github/workflows/release.yml"], {"app"}),
        (["scripts/ci/lint.sh"], {"app"}),
        (["scripts/fetch-deps.sh"], set(BUILDS)),
        (["scripts/ci/changed.py"], set(BUILDS)),
        (["third_party/esp32s3-zigbee-sdr/x.c"], set(BUILDS)),
        (["scripts/ci/sbom/requirements.txt"], {"firmware", "image"}),
        (["Makefile"], set(BUILDS)),
        (["docs/PLAN.md", "host/tools/serial_bridge.py"], {"host"}),
        ([], set()),
        # What Dependabot changes, one line for each entry of .github/dependabot.yml and image. The actions of all
        # workflows are raised in one pull request; a workflow that is not in it has not changed either.
        ([f".github/workflows/{w}.yml" for w in ("analysis", "app-image", "app-install", "firmware", "fuzz", "host-tests", "lint", "release")],
         set(BUILDS)),
        (["host/gateway_firmware/requirements.in", "host/gateway_firmware/requirements.txt"], {"app", "image", "install", "fuzz_app"}),
        (["host/gateway_firmware/Dockerfile"], {"app", "image", "install", "fuzz_app"}),
        (["host/tools/requirements.txt"], {"host", "app", "fuzz_app"}),
        (["host/z2m/package.json", "host/z2m/package-lock.json"], {"host"}),
        (["scripts/ci/images/esp-idf/Dockerfile"], {"firmware"}),
        (["scripts/ci/images/home-assistant/Dockerfile"], {"install"}),
        (["scripts/ci/sbom/requirements.in", "scripts/ci/sbom/requirements.txt"], {"firmware", "image"}),
        (["scripts/ci/coverage/requirements.in", "scripts/ci/coverage/requirements.txt"], {"app"}),
    ]
    # The same for the analysers. Each case above and below looks at its own areas only.
    c, python, shell, actions, image = ({a} for a in ANALYSES)
    analysis_cases = [
        (["README.md", "LICENSE", "host/gateway_firmware/DOCS.md", "firmware/rcp/partitions.csv"], set()),
        (["firmware/components/zb_mac/src/zb_mac_rx.c"], c),
        (["firmware/components/zb_mac/include/zb_spsc.h"], c),
        (["firmware/bringup/main/main.cpp"], c),
        (["tests/host/CMakeLists.txt"], c),
        ([".clang-tidy"], c),
        (["tests/host/.clang-tidy", "firmware/components/sdr_radio/host_test/.clang-tidy"], c),
        (["host/gateway_firmware/gateway_firmware/port.py"], python),
        (["ruff.toml"], python),
        (["tests/host/fuzz/fuzz_spinel.c", "tests/host/fuzz/fuzz.h", "tests/host/fuzz/CMakeLists.txt"], c),
        (["tests/host/fuzz/make_seeds.py", "tests/host/gateway_firmware/test_fuzz.py"], python),
        (["scripts/ci/fuzz.sh"], shell),
        ([".github/workflows/fuzz.yml"], actions),
        (["tests/host/fuzz/corpus/spinel/seed-rx-vector", "tests/host/fuzz/dict/spinel.dict"], set()),
        (["host/z2m/env.sh"], shell),
        (["host/gateway_firmware/rootfs/etc/s6-overlay/s6-rc.d/updater/run"], shell),
        ([".shellcheckrc"], shell | actions),
        ([".github/workflows/firmware.yml"], actions),
        ([".github/dependabot.yml"], actions),
        ([".github/workflows/analysis.yml"], set(ANALYSES)),
        (["scripts/ci/analyze.sh"], set(ANALYSES)),
        (["scripts/ci/analysis/requirements.txt"], set(ANALYSES)),
        (["scripts/ci/images/analysis/Dockerfile"], image),
        (["scripts/ci/images/esp-idf/Dockerfile", "host/z2m/package-lock.json"], set()),
        (["scripts/ci/coverage.sh", "scripts/ci/publish-badges.sh"], shell),
        (["scripts/ci/coverage_report.py"], python),
        (["scripts/ci/sign-release.sh"], shell),
        (["Makefile"], set(ANALYSES)),
        (["docs/PLAN.md", "host/tools/serial_bridge.py", "scripts/ci/lint.sh"], python | shell),
        ([], set()),
    ]
    # An analyser's own files start no build and no test.
    cases += [([path], set()) for path in (
        ".clang-tidy", "tests/host/.clang-tidy", "firmware/components/sdr_radio/host_test/.clang-tidy", "ruff.toml",
        ".shellcheckrc", ".github/dependabot.yml",
        ".github/workflows/analysis.yml", "scripts/ci/analyze.sh", "scripts/ci/analysis/CMakeLists.txt",
        "scripts/ci/analysis/requirements.txt", "scripts/ci/images/analysis/Dockerfile", "scripts/ci/pins.py",
        "scripts/ci/pins-held.txt", ".github/workflows/pins.yml")]
    results = [(paths, affected(paths) & set(areas), want)
               for areas, group in ((BUILDS, cases), (ANALYSES, analysis_cases)) for paths, want in group]
    wrong = [(paths, sorted(got), sorted(want)) for paths, got, want in results if got != want]
    for paths, got, want in wrong:
        print(f"changed.py self-test: {paths}: {got}, expected {want}", file=sys.stderr)
    print(f"changed.py self-test: {len(results)} cases, {len(wrong)} wrong")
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
