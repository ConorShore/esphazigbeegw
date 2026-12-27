# M13: compiler warnings with every flag on, before any fix (2026-12-27)

The baseline for [roadmap goal 8](../ROADMAP.md#8-all-compiler-warnings-on-none-left). **Nothing here ran on a board.** Everything is a
count of what compilers print.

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
