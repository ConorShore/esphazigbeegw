# M11: static analysis, first run and triage (2026-12-27)

## Summary

- Seven analysers read the C, Python and shell code and the workflows: cppcheck, clang-tidy, GCC's `-fanalyzer`, ruff, shellcheck,
  actionlint and zizmor. With the chosen rules they reported **97 findings**, all read.
- **None is a defect of the firmware or of the update app.** Weak places in the tests, the simulator, the bench and the tools were
  corrected. The rest is suppressed, each with its reason.
- After that all seven pass, so a new finding fails a pull request from the first day.
- **GCC's analyser gives up on parts of the largest functions**, most often in `zb_demod.c`, `zb_mac_rx.c` and `sdr_rt.c`. Its clean
  result says little about those.
- **CodeQL has not run yet.** Its two jobs were written from the action's documentation and report only.

## Setup

- Code: commit `7d57638`. Analysers in a container of `ubuntu:24.04` on aarch64 (Docker on an Apple silicon Mac).
- cppcheck 2.13.0 and GCC 14.2.0 from Ubuntu, clang-tidy 23.1.8, ruff 0.17.8, zizmor 1.33.1, shellcheck 0.12.0, actionlint 1.7.12.
- Read: 46 C files (`zb_phy`, `zb_mac`, `spinel`, their tests, the simulator, the bench, and `sdr_radio` as product and as link
  experiment, mode 1, against its simulated hardware), all Python files outside `docs`, 14 shell scripts, 5 workflows.
- To repeat: `scripts/ci/analyze.sh docker`. Before each tool reads the project it has to find a planted defect.

The rules were chosen after a wider run. It enabled nearly all of clang-tidy's `bugprone`, `cert`, `concurrency`, `misc`, `performance`,
`portability` and analyser checks and gave 849 findings, of which 705 came from three checks that are off now: 484 bitwise operations on
promoted integers, 164 requests for `memcpy_s()` and the like, 57 neighbouring parameters of one type. cppcheck's `style` class (constness,
names, scope: 39 findings) is off too. The reason for every check that is off is in the configuration files.

## Findings with the chosen rules

"Fixed" is commit `755ac67`. Suppressions are in the code next to the line, or in the file named.

| Tool | Findings | Group | Decision |
|---|---|---|---|
| cppcheck | 3 | Right shift of a negative number: `zb_demod.c` (2), `sdr_rt.c` (1) | Accepted: implementation-defined in C11, arithmetic in GCC and Clang. `cppcheck-suppressions.txt`, for these files only |
| cppcheck | 2 | Uninitialised array: `rig.c`, `main.c` of the simulator | False positive: a loop, or the encoder called in the same expression, fills it |
| cppcheck | 1 | NULL to `memcmp()`: `script.c` of the simulator | False positive: NULL comes with length 0, which the condition before excludes |
| clang-tidy | 1 | Access behind `window[]`: `zb_demod.c`, `rotate_window()` | False positive: needs a chip count above 32, which `collect()` cannot leave behind. Read by hand, not proven by a tool |
| clang-tidy | 6 | Macro arguments without parentheses: `zb_srcmatch.c`, seen by two programs | False positive: the arguments are types |
| clang-tidy | 2 | The same: `test_startup.c` | Fixed |
| clang-tidy | 2 | Index -1 if no event was recorded: `test_demod.c` | Fixed: the test stops there. Only a failing test could get to it |
| clang-tidy | 1 | Undefined octets in a frame: fuzz test in `test_rcp.c` | Fixed, see below |
| clang-tidy | 3 | Implicit narrowing in the simulator (2), `memcmp()` as a truth value (1) | Fixed: written out |
| gcc | 2 | Endless loop: `test_mac_basics.c` | False positive: the other thread ends it. The warning is off for this file (`analysis/CMakeLists.txt`) |
| gcc | 8 | `malloc()` not checked: `test_mac_rx.c` (5), `phy_bench.c` (2), `test_codec.c` (1) | Fixed: the program stops |
| gcc | 4 | Uninitialised octets: `test_mac_rx.c` | One place fixed: the message of a failing test read two octets of a frame that may have none. The others are false positives: only octets below the length are read, and all of those are set |
| ruff | 7 | `except Exception` or wider (`BLE001`): update app (6), a fake of its tests (1) | Accepted: each has to go on after any error, to report it or to start Zigbee again |
| ruff | 2 | URL opened without a look at its scheme (`S310`): update app | False positive: `feed.py` builds or checks every URL, `supervisor.py` has a fixed one, or that of a developer's option |
| ruff | 1 | MD5 (`S324`): update app | Accepted: the ROM loader compares flash with MD5. The release is checked with SHA-256 |
| ruff | 12 | `noqa` comments without effect | Fixed: removed |
| ruff | 5 | `subprocess.run()` without `check=`: tests | Fixed: `check=False`, they look at the exit code themselves |
| ruff | 6 | Files not closed (`SIM115`) | Three scripts fixed, three accepted: open until the program ends, or closed further down |
| ruff | 3 | Error raised inside `except` without `from`: `spinel_probe.py` | Fixed |
| ruff | 3 | Unused imports (2) and variable (1) | Fixed |
| ruff | 8 | Two loop variables reassigned, two needless `lambda`, one each of `B008`, `E402`, `PLW1641`, `S108` | `lambda` fixed; the others accepted, on purpose |
| shellcheck | 7 | Unquoted variables: `sdr_radio/host_test/run.sh` | Accepted: they are lists of words |
| shellcheck | 7 | Shell not recognised (2), `NODE` unused, `A && B \|\| C`, file not found, `sh=sh` (2) | `sh=sh` fixed; a comment tells shellcheck about the others |
| actionlint | 1 | Unquoted tag in `release.yml` | Fixed. Git allows no space and no `*`, `?` or `[` in a tag, so it could not be misused |
| zizmor | 0 | | |

By tool: cppcheck 6, clang-tidy 15, gcc 14 (different places, `-O0` and `-O2` together), ruff 47, shellcheck 14, actionlint 1, zizmor 0.
Findings that `ruff.toml` and `tests/host/.clang-tidy` rule out for whole folders are not in these numbers. Examples are `assert`, seeded
random numbers and MD5 in the tests. Their reasons are in those files.

**The fuzz test.** `test_rcp.c` makes some random frames longer than the octets it has drawn, and the octets between were never set in that
round. The C standard leaves their value open. In practice they were what the round before had left: valgrind reported nothing. They are 0
now, so those frames differ from before; the test passes.

**The firmware's code is the same.** Only comments were added to `zb_demod.c` and `zb_srcmatch.c`. Compiled with GCC 14 at `-O2` for
aarch64, the code section is identical before and after. In the update app only comments changed.

## Where GCC gives up

`-Wanalyzer-too-complex` reports each place where the analyser drops a path. That is counted and does not fail: 851 times at `-O0`, 1,171
at `-O2`, tests included. At `-O0`, with each file counted once per program that compiles it: `zb_demod.c` 104, `sdr_rt.c` 74, `zb_mac_rx.c`
21, `spinel_rcp.c` 4, `spinel_codec.c` 3. Higher limits (`analyzer-bb-explosion-factor=50`, `analyzer-max-enodes-per-program-point=32`,
once, at `-O2`) took 44 s in place of 7 s, gave no other finding, and 4,703 such notes.

## Not shown

- Nothing here ran on the chip or looked at ESP-IDF, the radio driver, `firmware/rcp`, `board` or the bring-up projects. Only CodeQL will
  read the latter three, without compiling them.
- `sdr_radio` was read with the headers of its simulated hardware, not with those of the chip.
- The first run and the triage were made on aarch64. The corrected code also passed once in an emulated x86-64 container, the pipeline's
  architecture. The workflow itself has not run on GitHub.
- The JavaScript files have no analyser.
- That the analysers are quiet does not mean that there are no defects. Sanitizers and tests stay as they are.
