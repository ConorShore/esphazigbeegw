# M11: static analysis, first run and triage (2026-12-27)

## Summary

- Seven analysers read the C, Python and shell code and the workflows: cppcheck, clang-tidy, GCC's `-fanalyzer`, ruff, shellcheck,
  actionlint and zizmor. With the chosen rules they reported **106 findings**, all read.
- **None is a defect of the firmware or of the update app.** Weak places in the tests, the simulator, the bench and the tools were
  corrected. The rest is suppressed, each with its reason.
- After that all seven pass, so a new finding fails a pull request from the first day.
- **GCC's analyser gives up on parts of the largest functions**, most often in `zb_demod.c`, `zb_mac_rx.c` and `sdr_rt.c`. Its clean
  result says little about those.
- **CodeQL has not run yet.** Its two jobs were written from the action's documentation and report only.

## Setup

- Code: commit `7d57638`. Analysers in a container of `ubuntu:24.04` on aarch64 (Docker on an Apple silicon Mac).
- cppcheck 2.13.0 and GCC 14.2.0 from Ubuntu, clang-tidy 23.1.8, ruff 0.17.8, zizmor 1.33.1, shellcheck 0.12.0, actionlint 1.7.12.
- Read: 48 C files (`zb_phy`, `zb_mac`, `spinel`, their tests, the simulator, the bench, and `sdr_radio` as product and as link
  experiment, mode 1, with its host test and simulated hardware), all Python files outside `docs`, 15 shell scripts, 6 workflows.
- To repeat: `scripts/ci/analyze.sh docker`. Before each tool reads the project it has to find a planted defect.

The rules were chosen after a wider run on 46 of the C files. It enabled clang-tidy's `clang-analyzer`, `bugprone`, `cert`, `concurrency`,
`misc`, `performance` and `portability` checks (`--checks='-*,clang-analyzer-*,...'`) except `misc-include-cleaner`, and gave 849 findings,
of which 705 came from three checks that are off now: 484 bitwise operations on promoted integers, 164 requests for `memcpy_s()` and the
like, 57 neighbouring parameters of one type. cppcheck's `style` class (constness, names, scope: 25 findings, with `--enable=style
--check-level=exhaustive --inline-suppr`) is off too. The reason for every check that is off is in the configuration files.

## Findings with the chosen rules

"Fixed" is the commit "Fix or mark the findings of the first static analysis", and for `sdr_radio/host_test` the later one
"Analyse the host test of sdr_radio too". Suppressions are in the code next to the line, or in the file named.

| Tool | Findings | Group | Decision |
|---|---|---|---|
| cppcheck | 3 | Right shift of a negative number: `zb_demod.c` (2), `sdr_rt.c` (1) | Accepted: implementation-defined in C11, arithmetic in GCC and Clang. Suppressed on these three lines only, because cppcheck gives a left shift, which is undefined, the same name |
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
| cppcheck | 2 | `sdr_radio/host_test`: a missing `return` after a failure, NULL printed with `%s` if a record is missing | Fixed. Only a failing test could get to them |
| clang-tidy | 6 | `sdr_radio/host_test`: `getenv()` read twice (2), `memcmp()` of a structure with padding, `strcat()`, `rand()`, `memcpy()` of six octets from a string | `getenv()` fixed; the structure is now copied with its padding; that and the other three are marked: bounded, or on purpose |
| gcc | 1 | `sdr_radio/host_test`: the text of a failed condition was used as a format, and `% AIR` in it is a conversion | Fixed. `-Wall` of GCC and Clang reports it, not the analyser; `run.sh` does not fail on warnings. Only the message of a failing test was wrong |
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

By tool: cppcheck 8, clang-tidy 21, gcc 15 (different places, `-O0` and `-O2` together), ruff 47, shellcheck 14, actionlint 1, zizmor 0.
Findings that `ruff.toml` and the two `.clang-tidy` files for tests rule out for whole folders are not in these numbers. Examples are
`assert`, seeded random numbers and MD5 in the tests. Their reasons are in those files.

**The fuzz test.** `test_rcp.c` makes some random frames longer than the octets it has drawn, and the octets between were never set in that
round. The C standard leaves their value open. In practice they were what the round before had left: valgrind reported nothing. They are 0
now, so those frames differ from before; the test passes.

**The firmware's code is the same.** Only comments were added to `zb_demod.c`, `zb_srcmatch.c` and `sdr_rt.c`. Compiled with GCC 14 at `-O2`
for aarch64, the machine code is identical before and after; for `zb_demod.c` and `sdr_rt.c` also at `-Os` and as link experiment. In the
update app only comments changed.

## The fuzzing code

The fuzz targets ([M12](M12-fuzzing.md)) were written at the same time and analysed afterwards, on 2026-12-27, with the same tools, versions and
rules, in the same container. With them the analysers read 54 C files, 16 shell scripts and 7 workflows. They reported **14 findings** in the new
files, which are not in the table above. None is a defect of the firmware or of the update app.

| Tool | Findings | Group | Decision |
|---|---|---|---|
| cppcheck | 0 | | |
| clang-tidy | 5 | `replay.c`: `realloc()` into the only pointer to the block (1), conversions between `char **` and `void *` (4) | Fixed: a second pointer, and the conversions written out. The program stopped if `realloc()` failed, so nothing was lost. Since then the list is one block, sized by counting the files first, and `realloc()` is gone |
| clang-tidy | 2 | `fuzz_spinel.c`: a counter decremented inside a condition, implicit narrowing to `int8_t` | Fixed: written out |
| gcc | 2 | `fuzz_host.h`: NULL as list of extended addresses, at `-O2`, in two programs | False positive: one of the two lists is always there. A check in the code says so now, and the analyser follows it |
| ruff | 2 | `test_fuzz.py`: unused import, loop variable reassigned | Fixed |
| shellcheck | 3 | `fuzz.sh`: unquoted variable (2), `ls` in place of `find` (1) | Accepted: a list of words; names of Ubuntu's packages. A comment at each line |
| actionlint | 0 | | |
| zizmor | 0 | | |

After that all seven pass on both together. GCC gives up 1,258 times at `-O0` and 1,635 times at `-O2`. The numbers in the next section
are those without the fuzz targets.

## Where GCC gives up

`-Wanalyzer-too-complex` reports each place where the analyser drops a path. That is counted and does not fail: 915 times at `-O0`, 1,257 at
`-O2`, tests included. At `-O0`, with each file counted once per program that compiles it: `zb_demod.c` 104, `sdr_rt.c` 74, its host test
`sdr_test.c` 60, `zb_mac_rx.c` 21, `spinel_rcp.c` 4, `spinel_codec.c` 3. Higher limits (`analyzer-bb-explosion-factor=50`,
`analyzer-max-enodes-per-program-point=32`, at `-O2`) took 44 s in place of 7 s without `sdr_test.c`, gave no other finding, and about 4,700
such notes (4,703 and 4,735 in two runs). With `sdr_test.c` the compiler ran out of the container's 3 GB, so that file was not read with
them.

## Not shown

- Nothing here ran on the chip or looked at ESP-IDF, the radio driver, `firmware/rcp`, `board` or the bring-up projects. Only CodeQL will
  read the latter three, without compiling them.
- `sdr_radio` was read as product and in link-experiment mode 1, not in modes 0 and 3, with the headers of its simulated hardware, not with
  those of the chip.
- The first run and the triage were made on aarch64. The corrected code also passed once in an emulated x86-64 container, the pipeline's
  architecture. The workflow itself has not run on GitHub.
- The include paths and defines of `sdr_radio/host_test/run.sh` are copied by hand into `scripts/ci/analysis/CMakeLists.txt`. Nothing
  checks that the two agree.
- The JavaScript files have no analyser.
- That the analysers are quiet does not mean that there are no defects. Sanitizers and tests stay as they are.
