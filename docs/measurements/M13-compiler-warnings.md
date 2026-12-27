# M13: compiler warnings with every flag on, before any fix and after (2026-12-27)

The baseline for [roadmap goal 8](../ROADMAP.md#8-all-compiler-warnings-on-none-left). **Nothing here ran on a board.** Everything is a
count of what compilers print.

The first part is the count before anything was fixed, as it was written then. [The result](#result-after-the-fixes) is at the end.

## Summary

- The source is commit `7d57638`. No source file was changed for this count; the build files got a switch that turns the new flag lists on
  for a measurement and leaves every normal build as it was.
- With the lists of [`firmware/warnings`](../../firmware/warnings/README.md), the firmware's own code has **348 warnings** over all seven
  firmware targets. 268 are in the two bring-up experiments, 35 in the compile check (34 of them one array), 26 in `sdr_radio`, 11 in the product's
  `main.c`, 8 in the three portable components and none in `board`.
- The host build with the simulator and the `sdr_radio` host test has **119 warnings with GCC 13** and **427 with Apple clang
  21**. 317 of clang's are two patterns: the way the unit tests register themselves (190) and a variadic macro of the `sdr_radio` host
  test called without arguments (127).
- No warning comes from a header of ESP-IDF or of the radio driver once those are system headers for our targets. Without that, the
  product and one bring-up project alone report 190 from inside them, and one from the generated `sdkconfig.h`.
- The Python suites with warnings as errors: 1 of 1,123 tests fails, on four files that a test of the host tools leaves open. The update
  app's 1,042 tests and the simulator's 24 pass unchanged.
- Read by hand so far: what the Xtensa compiler reports outside the bring-up projects, 80 warnings. **None of those was found to be a
  defect in the firmware** ([below](#what-the-warnings-are)). Counted and not read: the 268 in the bring-up projects, the test code, and
  nine warnings in component code that only the host compilers report.

## Setup

| | |
|---|---|
| Source | commit `7d57638` and the build-file switch of this change |
| Firmware compiler | `xtensa-esp-elf-gcc` 15.2.0 (crosstool-NG esp-15.2.0_20251204) of ESP-IDF v6.1.1, on macOS 27, Apple silicon |
| Host compilers | GCC 13.3.0, GCC 14.2.0 and clang 18.1.3 in an `ubuntu:24.04` container on the same machine (arm64); Apple clang 21.0.0 natively |
| Flags | [`firmware/warnings/*.flags`](../../firmware/warnings) as of this change, no `-Werror` |
| Firmware targets | the seven of `scripts/ci/firmware-build.sh`: `rcp`, `xp0`, `xp1`, `xp3`, `bringup`, `bringup_coex`, `target_check` |
| Host targets | `tests/host` with `-DRCP_SIM_WAVEFORM=ON` (unit tests, simulator, bench), and the `sdr_radio` host test as product and in link-experiment modes 0, 1 and 3 |

How a warning is counted: once per compiler, however many translation units or targets print it. The key is file, line, column and flag
([`count.py`](../../firmware/warnings/count.py)). A warning in a header that ten files include is one warning. The area is where the
reported line is, not which target was being built: a line of `zb_phy` reported while the `sdr_radio` host test is compiled counts for
`zb_phy`.

Not the normal flags in two places: the bring-up projects kept their `-Wno-missing-field-initializers`, `-Wno-pmf-conversions` and
(`bringup_coex`) `-Wno-unused-function` during the count, so what those three hide is not in the numbers. And clang 18 in the container
was run without sanitizers, because the image has no sanitizer runtime for it; that does not change what it reports.

## Reproduce

These commands are for the commits of the first step (up to `11acf88`). `ZB_WARNINGS_REPORT` went away when the last target was
clean; on the tree as it is now, count with `ZB_WERROR=off` ([README, "Counting"](../../firmware/warnings/README.md#counting)).

```sh
# host, one compiler
ZB_WARNINGS_REPORT=1 CC=gcc cmake -S tests/host -B build/warn -G Ninja -DRCP_SIM_WAVEFORM=ON
ZB_WARNINGS_REPORT=1 cmake --build build/warn -- -k 0 > build/warn.log 2>&1
ZB_WARNINGS_REPORT=1 CC=gcc firmware/components/sdr_radio/host_test/run.sh "$PWD/build/warn-sdr" > build/warn-sdr.log 2>&1
firmware/warnings/count.py gcc=build/warn.log gcc=build/warn-sdr.log@firmware/components/sdr_radio/host_test

# firmware, one target, in a build directory of its own
. scripts/env.sh
ZB_WARNINGS_REPORT=1 idf.py -C firmware/rcp -B "$PWD/build/warn-rcp" -DSDKCONFIG="$PWD/build/warn-rcp.sdkconfig" build > build/warn-rcp.log 2>&1
firmware/warnings/count.py gcc15=build/warn-rcp.log
```

Flags that are not in the lists are tried with `ZB_WARNINGS_EXTRA="-Wpadded -Winline"` in the environment of the same commands. For
this note that was done for `tests/host` and the firmware, not for the `sdr_radio` host test.

## Firmware: Xtensa GCC 15.2

| | zb_phy | zb_mac | spinel | sdr_radio | rcp | bringup_coex | bringup | tests/host | third_party | all |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| `-Wconversion` |  |  |  |  |  | 26 | 42 |  | 1 | 69 |
| `-Wfloat-conversion` |  |  |  |  |  | 25 | 24 |  |  | 49 |
| `-Wold-style-cast` |  |  |  |  |  | 13 | 32 |  |  | 45 |
| `-Wsign-conversion` |  |  |  | 3 |  | 14 | 24 |  |  | 41 |
| `-Wpedantic` |  |  |  |  |  |  | 2 | 34 |  | 36 |
| `-Wdouble-promotion` |  |  |  |  |  | 14 | 14 |  |  | 28 |
| `-Wundef` |  |  |  | 14 | 9 |  |  |  |  | 23 |
| `-Wfloat-equal` |  |  |  |  |  | 10 | 10 |  |  | 20 |
| `-Wuseless-cast` |  |  |  |  |  | 2 | 7 |  |  | 9 |
| `-Warith-conversion` | 1 | 3 | 1 | 1 |  |  | 1 |  |  | 7 |
| `-Wswitch-default` |  | 1 | 2 | 3 |  |  |  |  |  | 6 |
| `-Wformat-truncation` |  |  |  | 3 |  | 1 |  |  |  | 4 |
| `-Wmissing-declarations` |  |  |  |  |  | 1 | 2 |  |  | 3 |
| `-Wmissing-prototypes` |  |  |  |  | 1 |  |  | 1 |  | 2 |
| `-Wunused-macros` |  |  |  | 2 |  |  |  |  |  | 2 |
| `-Wformat` |  |  |  |  |  |  | 1 |  |  | 1 |
| `-Wswitch-enum` |  |  |  |  | 1 |  |  |  |  | 1 |
| `-Wconditionally-supported` |  |  |  |  |  |  | 1 |  |  | 1 |
| `-Wunused-const-variable` |  |  |  |  |  |  | 1 |  |  | 1 |
| `-Wredundant-decls` |  |  |  |  |  | 1 |  |  |  | 1 |
| **all** | 1 | 4 | 3 | 26 | 11 | 107 | 161 | 35 | 1 | 349 |

- `tests/host` here is `tests/host/target_check/main/main.c`, the compile check: one array of function pointers stored as `void *`, 34
  times `-Wpedantic`.
- Per file outside the bring-up projects: `sdr_rt.c` 20, `sdr_exp.c` 3, `sdr_render.c`, `sdr_radio.h` and `sdr_exp.h` 1 each;
  `rcp/main/main.c` 11; `spinel_rcp.c` 3, `zb_mac_rx.c` 3, `zb_mac_tx.c` 1, `zb_mod.c` 1.
- Bring-up: `bringup/main/main.cpp` 128, `zrx.h` 33, `bringup_coex/main/main.cpp` 99, `coex.h` 8.
- The one warning in `third_party` is in a reference header that `firmware/bringup` puts on its ordinary include path. It becomes a
  system header when the bring-up projects are done; the file is not edited.

### Headers that are not ours

`rcp` and `bringup` were built once more with the same lists and without the system-header step of `zb_warnings()`:

| | warnings in our code | from inside ESP-IDF headers | generated | radio driver | `third_party` |
|---|---:|---:|---:|---:|---:|
| without the step | 201 | 189 | 1 | 1 | 1 |
| with it | 201 | 0 | 0 | 0 | 1 |

120 of the 189 are `-Wundef`, about half of them `#if CONFIG_...` on an option that is off. The count in our code is the same in both builds, so the step
hides nothing of ours.

## Host: GCC 13, GCC 14, clang 18, Apple clang 21

### GCC 13.3: 119 warnings in our code, 0 elsewhere

| | zb_phy | zb_mac | spinel | sdr_radio host test | sdr_radio | rcp_sim | tests/host | all |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| `-Wformat` |  |  |  | 3 |  |  | 15 | 18 |
| `-Wundef` |  |  |  | 4 | 14 |  |  | 18 |
| `-Warith-conversion` |  | 3 | 1 | 2 |  | 1 | 8 | 15 |
| `-Wformat-truncation` |  |  |  |  | 3 | 1 | 8 | 12 |
| `-Wswitch-default` |  | 1 | 2 |  | 3 | 2 | 2 | 10 |
| `-Wsign-conversion` | 2 |  |  | 3 | 1 |  | 3 | 9 |
| `-Wbad-function-cast` |  |  |  | 1 |  |  | 8 | 9 |
| `-Wdouble-promotion` |  |  |  |  |  |  | 8 | 8 |
| `-Wmissing-prototypes` |  |  |  | 6 |  |  |  | 6 |
| `-Wconversion` |  | 2 |  | 1 | 1 | 1 |  | 5 |
| `-Wunused-macros` |  |  |  |  | 2 | 1 |  | 3 |
| `-Wimplicit-fallthrough` |  |  |  |  |  |  | 2 | 2 |
| `-Wswitch-enum` |  |  |  |  |  |  | 2 | 2 |
| `-Wfloat-equal` |  |  |  | 1 |  |  |  | 1 |
| `-Wshadow` |  |  |  | 1 |  |  |  | 1 |
| **all** | 2 | 6 | 3 | 22 | 24 | 6 | 56 | 119 |

### GCC 14.2: 122 warnings in our code, 0 elsewhere

| | zb_phy | zb_mac | spinel | sdr_radio host test | sdr_radio | rcp_sim | tests/host | all |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| `-Wformat` |  |  |  | 3 |  |  | 15 | 18 |
| `-Wundef` |  |  |  | 4 | 14 |  |  | 18 |
| `-Warith-conversion` |  | 3 | 1 | 2 |  | 1 | 8 | 15 |
| `-Wformat-truncation` |  |  |  |  | 3 | 1 | 8 | 12 |
| `-Wswitch-default` |  | 1 | 2 |  | 3 | 2 | 2 | 10 |
| `-Wsign-conversion` | 2 |  |  | 3 | 1 |  | 3 | 9 |
| `-Wbad-function-cast` |  |  |  | 1 |  |  | 8 | 9 |
| `-Wdouble-promotion` |  |  |  |  |  |  | 8 | 8 |
| `-Wmissing-prototypes` |  |  |  | 6 |  |  |  | 6 |
| `-Wconversion` |  | 2 |  | 1 | 1 | 1 |  | 5 |
| `-Wmissing-variable-declarations` |  |  |  | 3 |  |  |  | 3 |
| `-Wunused-macros` |  |  |  |  | 2 | 1 |  | 3 |
| `-Wimplicit-fallthrough` |  |  |  |  |  |  | 2 | 2 |
| `-Wswitch-enum` |  |  |  |  |  |  | 2 | 2 |
| `-Wfloat-equal` |  |  |  | 1 |  |  |  | 1 |
| `-Wshadow` |  |  |  | 1 |  |  |  | 1 |
| **all** | 2 | 6 | 3 | 25 | 24 | 6 | 56 | 122 |

### clang 18.1: 214 warnings in our code, 0 elsewhere

| | zb_phy | zb_mac | spinel | sdr_radio host test | sdr_radio | rcp_sim | tests/host | all |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| `-Wgnu-zero-variadic-macro-arguments` |  |  |  | 127 |  |  |  | 127 |
| `-Wundef` |  |  |  | 4 | 14 |  |  | 18 |
| `-Wcomma` |  |  |  | 14 | 1 |  |  | 15 |
| `-Wswitch-default` |  | 1 | 2 |  | 3 | 2 | 2 | 10 |
| `-Wdouble-promotion` |  |  |  |  |  |  | 8 | 8 |
| `-Wsign-conversion` |  |  |  | 1 |  |  | 6 | 7 |
| `-Wbad-function-cast` |  |  |  |  |  |  | 6 | 6 |
| `-Wmissing-prototypes` |  |  |  | 6 |  |  |  | 6 |
| `-Wmissing-variable-declarations` |  |  |  | 3 |  |  |  | 3 |
| `-Wunused-macros` |  |  |  |  | 2 | 1 |  | 3 |
| `-Wimplicit-fallthrough` |  |  |  |  |  |  | 2 | 2 |
| `-Wswitch-enum` |  |  |  |  |  |  | 2 | 2 |
| `-Wunreachable-code` | 1 |  |  |  |  |  |  | 1 |
| `-Wfloat-equal` |  |  |  | 1 |  |  |  | 1 |
| `-Wshadow` |  |  |  | 1 |  |  |  | 1 |
| `-Wimplicit-int-float-conversion` |  |  |  | 1 |  |  |  | 1 |
| `-Wformat-nonliteral` |  |  |  |  |  |  | 1 | 1 |
| `-Wformat-insufficient-args` |  |  |  | 1 |  |  |  | 1 |
| `-Wconditional-uninitialized` |  |  |  |  | 1 |  |  | 1 |
| **all** | 1 | 1 | 2 | 159 | 21 | 3 | 27 | 214 |

### Apple clang 21: 427 warnings in our code, 0 elsewhere

| | zb_phy | zb_mac | spinel | sdr_radio host test | sdr_radio | rcp_sim | tests/host | all |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| `-Wglobal-constructors` |  |  |  |  |  |  | 190 | 190 |
| `-Wvariadic-macro-arguments-omitted` |  |  |  | 127 |  |  |  | 127 |
| `-Wformat` |  |  |  | 5 |  |  | 15 | 20 |
| `-Wundef` |  |  |  | 4 | 14 |  |  | 18 |
| `-Wcomma` |  |  |  | 14 | 1 |  |  | 15 |
| `-Wswitch-default` |  | 1 | 2 |  | 3 | 2 | 2 | 10 |
| `-Wdouble-promotion` |  |  |  |  |  |  | 8 | 8 |
| `-Wsign-conversion` |  |  |  | 1 |  |  | 6 | 7 |
| `-Wbad-function-cast` |  |  |  | 1 |  |  | 6 | 7 |
| `-Wmissing-prototypes` |  |  |  | 6 |  |  |  | 6 |
| `-Wmissing-variable-declarations` |  |  |  | 3 |  |  |  | 3 |
| `-Wunused-macros` |  |  |  |  | 2 | 1 |  | 3 |
| `-Wimplicit-fallthrough` |  |  |  |  |  |  | 2 | 2 |
| `-Wenum-float-conversion` |  |  |  |  |  |  | 2 | 2 |
| `-Wswitch-enum` |  |  |  |  |  |  | 2 | 2 |
| `-Wunreachable-code` | 1 |  |  |  |  |  |  | 1 |
| `-Wfloat-equal` |  |  |  | 1 |  |  |  | 1 |
| `-Wshadow` |  |  |  | 1 |  |  |  | 1 |
| `-Wimplicit-int-float-conversion` |  |  |  | 1 |  |  |  | 1 |
| `-Wformat-nonliteral` |  |  |  |  |  |  | 1 | 1 |
| `-Wformat-insufficient-args` |  |  |  | 1 |  |  |  | 1 |
| `-Wconditional-uninitialized` |  |  |  |  | 1 |  |  | 1 |
| **all** | 1 | 1 | 2 | 165 | 21 | 3 | 234 | 427 |

- GCC 14 adds `-Wmissing-variable-declarations` to what GCC 13 reports (3, in the `sdr_radio` host test) and nothing else.
- Apple clang 21 reports 213 that clang 18 does not: the unit tests' registration functions (`__attribute__((constructor))` in
  `tests/host/zbtest.h`, `-Wglobal-constructors`, 190), 20 `-Wformat`, 2 `-Wenum-float-conversion` and 1 `-Wbad-function-cast`. Clang 18
  reports nothing that Apple clang does not. They name the 127 calls of a variadic macro without arguments in the `sdr_radio` host
  test differently.
- `sdr_radio` shows 24 (GCC) and 21 (clang) here against 26 from the Xtensa compiler. The compilers do not report the same lines; the
  lists per compiler are what `count.py --list` prints.
- Two that look like more than noise, both to be read when their code is done: `-Wformat-insufficient-args` in the `sdr_radio` host
  test (a format with more directives than arguments), and `-Wconditional-uninitialized` in `sdr_radio`.

## Two warnings without a file

Both are about the installation, not about code, and are printed without a file and line. The first version of the counter skipped
such lines, so the tables above do not have them; they were found when the first target was built with warnings as errors.

| Warning | Compiler | Text | What was done |
|---|---|---|---|
| `-Wmissing-include-dirs` | Xtensa GCC 15.2 | ESP-IDF v6.1.1 puts `components/esp_hw_support/mspi/mspi_timing_tuning/port/esp32s3/include` on the include path, and that directory does not exist. Printed for 83 compilations in the seven targets | Switched off for ESP-IDF builds only, in `zb_warnings.cmake`. The host build keeps it |
| `-Wpoison-system-directories` | Apple clang 21 | "include location '/usr/local/include' is unsafe for cross-compilation": the compiler's own default search path on macOS. Printed for every compilation | Switched off in `c-clang.flags` |

`count.py` now counts such lines under "command line".

## Python

Python 3.14.6 on macOS, each suite as `python -W error -X dev -m pytest -W error`; the update app also with `PYTHONWARNINGS=error` in the
environment, so that the processes it starts are covered.

| Suite | Tests | Result |
|---|---:|---|
| `host/tools` | 55 | 54 pass. `test_xp_analyze.py::test_story` fails in its set-up: four `ResourceWarning: unclosed file`, files opened for appending and never closed |
| `tests/host/rcp_sim` (against the built simulator) | 24 | pass |
| `tests/host/gateway_firmware` (the update app) | 1,044 | 1,042 pass, 2 skipped (tests that read a firmware build directory skip when it is not there). 7 min 10 s; the development mode of Python slows it |

Not covered: the scripts in `scripts/` and `host/` that have no tests are only compiled by the lint, without `-W error`.

## Discovery: what the lists leave out

Run once with every remaining C and C++ warning of the compilers switched on in addition: GCC 14 on `tests/host` (without the `sdr_radio` host test), GCC 15 on `rcp`,
`bringup` and `bringup_coex`, and clang with `-Weverything` before anything was removed from it. The counts and the reason for each
warning that is not taken are in the table ["Left out on purpose"](../../firmware/warnings/README.md#left-out-on-purpose). In total the
left-out warnings would add about 5,400 on the host and 1,800 in the firmware, nearly all of them `-Wtraditional` and the warnings that
ask for C90.

## What the warnings are

What the Xtensa compiler reports outside the bring-up projects, read one by one:

| Kind | Count | Where | Assessment |
|---|---:|---|---|
| `#if CONFIG_X` on an option that is off (`-Wundef`) | 23 | `sdr_rt.c` 12, `sdr_radio.h` 1, `sdr_exp.h` 1, `rcp/main/main.c` 9 | Noise. Kconfig leaves an option that is off undefined, and `#if` then reads 0, which is what is meant. The fix is in the preprocessor only |
| `switch` without `default` (`-Wswitch-default`) | 6 | `sdr_rt.c` 3, `spinel_rcp.c` 2, `zb_mac_tx.c` 1 | Each names every enumerator and has its fallback after the `switch`. No defect; a `default` is still what MISRA asks for |
| sign of an operand changes in an expression (`-Warith-conversion`, `-Wsign-conversion`) | 9 | `zb_mac_rx.c` 3, `sdr_rt.c` 3, `zb_mod.c`, `spinel_rcp.c`, `sdr_render.c`, 1 each | Read: all are index or mask arithmetic on values that cannot be negative (`p - rx->dst_at` after `p >= rx->dst_at`; `~15` as a mask). No defect found |
| `snprintf` output may be truncated (`-Wformat-truncation=2`) | 3 | `sdr_exp.c`, link experiment only | The function builds one status line in pieces and stops at the end of the buffer on purpose; every later piece is guarded by a comparison with the end. No defect. GCC reports every bounded write whose arguments could be long |
| unused macro | 2 | `sdr_rt.c` (`STEP_8`, `STEP_9`) | Noise |
| enumerator not named in a `switch` (`-Wswitch-enum`) | 1 place, 4 enumerators | `rcp/main/main.c`, reset reason | The `default` handles it. Noise |
| `app_main` has no prototype | 2 | `rcp/main/main.c`, `target_check` | ESP-IDF declares it only where it calls it. Noise |
| function pointers stored as `void *` (`-Wpedantic`) | 34 | `target_check` | Not ISO C, harmless on this chip, one array |

Nine more in the same code come from the host compilers only and were not read for this note: `sdr_render.c:19`, `zb_mod.c:29`,
`zb_phy.h:36`, `sdr_rt.c:383`, `zb_mac_rx.c:73` and `:82` (GCC 13 and 14, conversions), and `sdr_rt.c:1055` (`-Wcomma`),
`sdr_rt.c:1113` (`-Wconditional-uninitialized`) and `zb_demod.c:277` (`-Wunreachable-code`) from both clangs.

Not read yet, only counted: the bring-up projects (268: floating-point conversions, C-style casts, sign changes), the unit tests, the
simulator and the `sdr_radio` host test.

## Not shown

- Nothing was fixed, so nothing is known yet about how many of the unread warnings point at defects.
- No object file was compared: no source changed.
- GCC 14 and clang 18 are not compilers the project is normally built with. They were run to see what a newer GCC and an upstream clang
  add.
- The count depends on the build configuration. Options that are off in all seven targets (`SDR_RADIO_ACK_SELFTEST`, the test faults of
  `firmware/rcp`, link-experiment mode 2) hide the code behind them from the compiler.

## Result after the fixes

Written when the last target lost its `BASELINE` mark, the same day. Still nothing ran on a board.

**Every target of the project builds with the lists and with warnings as errors:** the seven firmware targets, the code behind the
build options that are off in all seven (`scripts/ci/firmware-options.sh`), `tests/host` with GCC 13, clang 18 and Apple clang 21, the
`sdr_radio` host test in its five variants, and the Python suites.

### What the warnings found

| | Count | |
|---|---:|---|
| Reports removed | all of the baseline | The 348 of the firmware and the 119 (GCC 13) and 427 (Apple clang 21) of the host build, and five that the baseline could not see: three behind the bring-up projects' `-Wno-unused-function`, one in the ACK self-test, which no target compiles, and one from a GCC 15 warning that joined the lists later |
| Defects in the product firmware | 0 | Every warning in `zb_phy`, `zb_mac`, `spinel`, `sdr_radio`, `board` and `firmware/rcp` was a conversion that already happened as written, a preprocessor test of an undefined option that meant 0, or a `switch` whose fallback stood after it |
| Defects elsewhere | 3 | below; one of them was found by the static analysis as well, and fixed there first |

1. **`firmware/bringup`, command `self <frames> <length>`** (`-Wsign-conversion`): the length was used unchecked. Below 2 the number
   of random octets to write went negative and became about four thousand million; above 127 the frame check, and from 130 also the random
   octets, were written past the buffer. Typing `self 20 1` or `self 20 200` on the console overwrote memory. The default length was not affected. Now refused
   outside 2 to 127. Bring-up firmware only; the product has no such command.
2. **The `sdr_radio` host test's `CHECK()`** (`-Wformat-insufficient-args`, `-Wformat`): the macro pasted the text of the condition
   into the `printf` format. One condition contains `% AIR`, which was then a conversion without an argument: a failure of that check
   would have printed garbage, and with a message the arguments shifted and the report crashed inside `strlen`. Only the failure path
   was affected; no passing run was wrong. Tried with that check inverted: it printed garbage; with a message added to it for the
   trial, the report crashed inside `strlen`. No check in the tree had both a `%` and a message. The static analysis of
   [M11](M11-static-analysis.md) found the same defect and its fix reached `main` first; the fix in the tree is that one.
3. **A test of the host tools** (`ResourceWarning`, Python): the fixture of the serial bridge's tap tests never closed its two tap
   files. Closed now, as the program itself does.

Seen on the way and **not** fixed, because no warning points at them: `scan N passive COND` in `firmware/bringup_coex` uses `COND` as
an index into arrays of five without a check, and `self 0` in `firmware/bringup` divides by a block count of zero in its last line.

The independent review of the first step found one fault of this work itself, which no warning would have shown: making ESP-IDF's
headers system headers moved them in the search order, and ESP-IDF's wrappers for `assert.h`, `stdio.h` and `sys/lock.h` were then
skipped. The objects were the same all the same, but the headers read were not. Corrected before any target used it, and the set of
headers each file reads is now compared as well as its object.

### The radio path

Compared for every object of our code, before any change and after all of them, built in the same directory: disassembly with
relocations, and the contents of every loaded section; debug sections left out. And for every file, the list of headers the compiler
reads.

| Target | Objects of ours | The same | |
|---|---:|---:|---|
| `rcp` (the product) | 16 | 16 | |
| `xp0`, `xp1`, `xp3` | 17 each | 17 each | |
| `target_check` | 11 | 10 | its `main.c` was rewritten (the table of function pointers) |
| `bringup` | 6 | 5 | `main.cpp`: one line number in `app_main`, and the new length check with the function it is inlined into |
| `bringup_coex` | 1 | 0 | `main.cpp`: three line numbers passed to `ESP_ERROR_CHECK` |

Every file reads the headers it read before, and in addition the two small headers of `firmware/warnings/idf_libc` where it includes
`stdio.h` or `stdatomic.h`.

So `sdr_rt.c`, `sdr_render.c`, `sdr_ops.c`, `zb_demod.c`, `zb_mod.c`, `zb_mac_rx.c` and the rest of the product are, instruction for
instruction, what they were. Two fixes were tried and taken back because the comparison showed a difference:

- a cast placed before a shift in `symbol_at()` (`zb_mod.c`) turned three arithmetic shifts in `zb_mod_render` into logical ones. Same
  size and same result; the cast now follows the shift, and the object is identical;
- `default: break;` in the three `switch` statements of `sdr_rt.c` moved the common exit of `on_event` and the branches to it, and
  changed `command`. In `tx_drive` it changes nothing, as the review of this step showed, and that one is in.

### Waiting for a board

Both are in `firmware/components/sdr_radio/src/sdr_rt.c`, both are switched off by a pragma at the place, and both are in the README's
table. Neither is a defect.

| Warning | Where | What it needs |
|---|---|---|
| `-Wswitch-default` | `on_event`, `command` | A `default` label in each. It changes the code of the radio loop, so it needs the timing checks of [the development guide, section 11](../DEVELOPMENT.md#11-rules-for-the-radio-loop) |
| `-Wconditional-uninitialized` (clang only; a false report) | the energy sum in `rx_block` | Initialising the sum in every block, also inside a frame. Costs stores where every cycle counts for the ACK; the same checks |

### Excluded

All of it is on one page, [`firmware/warnings/README.md`](../../firmware/warnings/README.md): the warnings that are not taken, with
count and reason; three flags that switch off a report about the installation; the two wrapper headers; and seven places in the source,
of which the two above wait for a board, one is the test framework's registration, one the link experiment's status line, and three are
in the bring-up projects.

### The optimisation level matters

Some warnings come from the optimiser's knowledge of values, so a file that is clean at one level need not be at another. The firmware
and the tests are built at the levels they are shipped and run with (`-O2`, `-O3` for `zb_demod.c`, CMake's `RelWithDebInfo` on the
host). The analysis job of [M11](M11-static-analysis.md) compiles the host code again with GCC 14 at `-O0` and at `-O2`, with the same
lists and `-Werror`: at `-O0` it reported one conversion in the `sdr_radio` host test that `-O2` sees through, written out since.
A Release build of the bench (`-O3`) had shown one `-Wnonnull` in the simulator's script reader.

### Not shown

- No measurement on a board. For the product the claim is identical object files, which is stronger than a timing measurement for "nothing
  changed" and says nothing about the two places that wait.
- Link-experiment mode 2 was not compiled; `scripts/build-xp.sh` refuses it.
- The pipeline's GCC 13 and clang 18 run on x86-64; the local runs of the same compilers were on arm64 in a container. In that container
  one unit test, `zb_mac_test_mac_rx`, runs for about seven minutes with GCC's address sanitizer and hits its limit of 120 s, on `main`
  as well. On the pipeline's runners it passes.
- Python warnings were looked for in the three test suites and in the lint's compile step, not in the scripts that have no tests.
