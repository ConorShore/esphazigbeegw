# Compiler warnings

The rule ([roadmap, goal 8](../../docs/ROADMAP.md#8-all-compiler-warnings-on-none-left)): the project's own code is compiled with every
warning its compilers offer that can apply to it, and compiles without one. This directory is the one place that says what "every warning"
means, what is left out, and why.

**State.** Every target of ours is built with the lists and with warnings as errors; none is exempt. How to work with the rule:
[development guide, section 17](../../docs/DEVELOPMENT.md#17-compiler-warnings). What the code looked like before, and what the warnings
found: [M13](../../docs/measurements/M13-compiler-warnings.md).

## Files

| File | Content |
|---|---|
| `c-common.flags` | C warnings that GCC and clang both have |
| `c-gcc.flags`, `c-gcc14.flags`, `c-gcc15.flags` | C warnings of GCC only; the second and third list need GCC 14 and 15 |
| `idf_libc/` | two headers in front of ESP-IDF's C library wrappers, see "Exceptions" |
| `c-clang.flags` | clang: `-Weverything` and the warnings taken out of it again |
| `cxx-gcc.flags` | C++ warnings of GCC. Only the bring-up projects have C++ |
| `zb_warnings.cmake` | `zb_warnings(<target>)`: gives a target the lists that fit its compiler |
| `count.py` | counts the warnings in build logs per flag and per part of the tree |
| `check.py` | run by the lint: every target of ours calls `zb_warnings()`, no build file of ours switches a warning off, every pragma that does is in the table below |

A list has one flag per line; `#` starts a comment. CMake reads the lists through `zb_warnings.cmake`; the `sdr_radio` host test, which is
a shell script, reads the same files.

## Which code

| Code | Compiler | Lists |
|---|---|---|
| `firmware/components`, `firmware/rcp`, `tests/host/target_check` | Xtensa GCC 15.2 of ESP-IDF v6.1.1 | `c-common`, `c-gcc`, `c-gcc14`, `c-gcc15` |
| `firmware/bringup`, `firmware/bringup_coex` | the same, C and C++ | those and `cxx-gcc` |
| `tests/host` with the simulator, the `sdr_radio` host test | GCC 13 on the pipeline's Linux runner | `c-common`, `c-gcc` |
| the same for the coverage measurement (`scripts/ci/coverage.sh`), with `-O0 --coverage` and without sanitizers | GCC 13 on the pipeline's Linux runner | `c-common`, `c-gcc` |
| `tests/host` with the simulator, the `sdr_radio` host test, without sanitizers | clang 18 on the pipeline's Linux runner | `c-common`, `c-clang` |
| the fuzz targets of `tests/host/fuzz` and the components they use, with libFuzzer and sanitizers | clang 18 on the pipeline's Linux runner | `c-common`, `c-clang` |
| the same | Apple clang 21 on the development Mac | `c-common`, `c-clang` |

One C file is compiled by neither: `tests/host/zb_phy/bench/xtensa/harness.c`, which `lx7sim.py` beside it builds for its cycle
estimate when someone runs it. That script passes the same lists, with `-Werror`.

Code behind a build option that is off in every firmware target (the ACK self-test, the slower serial rate, the deliberate faults) is
compiled by `scripts/ci/firmware-options.sh`. Two configurations are compiled by nothing: link-experiment mode 2, which `scripts/build-xp.sh`
refuses without the owner's agreement and which differs from mode 1 only in the three lines that set its power steps; and
`firmware/bringup` with `-DHOT_IN_FLASH=1`, which only empties one macro.

Not ours, and outside: ESP-IDF, the fetched radio driver (`third_party/_fetched`), and the reference sources in `third_party`. Their own
files are compiled exactly as before. See "Exceptions" for their headers.

## What "most pedantic" means

GCC has no switch for all of its warnings, so the lists name them: `-Wall -Wextra -Wpedantic`, then every further C warning of GCC 15 that
can fire on this code, at its highest level where it has levels. clang has the switch, `-Weverything`, and the list takes it and removes
what is named below. The lists were chosen from two discovery runs: clang with `-Weverything`, and GCC with every warning that
`gcc -Q --help=warnings` shows as off after `-Wall -Wextra -Wpedantic`.

### Left out on purpose

The counts are warnings in our own code in the discovery runs (host build with GCC 14 and with clang; product and bring-up firmware with
GCC 15). "0" means the warning was tried and did not fire.

| Warning | Compiler | Host | Firmware | Why it is not taken |
|---|---|---:|---:|---|
| `-Wtraditional`, `-Wtraditional-conversion` | GCC | 3,269 | 1,182 | They report code that would behave differently in C before the 1989 standard, prototypes included. They contradict `-Wstrict-prototypes` and `-Wold-style-definition`, which are taken |
| `-Wc90-c99-compat`, `-Wc99-c11-compat`, `-Wlong-long`, `-Wdeclaration-after-statement` | GCC | 1,658 | 502 | They report use of C99 and C11. The project is written in C11 |
| `-Wdeclaration-after-statement`, `-Wpre-c11-compat` | clang | 310 | | The same |
| `-Wc++-compat` | GCC | 88 | 12 | Reports C that is not also C++: `void *` without a cast, the identifiers `new` and `or`. The code is C. The headers that C++ includes are compiled by the C++ compiler in the bring-up projects |
| `-Wc++-compat` (with `-Wimplicit-void-ptr-cast`, `-Wc++-keyword`, `-Wdefault-const-init-var`), `-Wunsafe-buffer-usage` | clang | 86, and 1,004 with clang 18 | | The same. `-Wunsafe-buffer-usage` asks for C++ containers in place of pointers and reports every indexed pointer in C. With Apple clang 21 `-Weverything` no longer switches it on for C |
| `-Wcovered-switch-default` | clang | 0 | | Reports a `default` in a `switch` that names every enumerator. `-Wswitch-default`, which is taken, demands that `default`. One of the two has to go; MISRA C asks for the `default` ([goal 4](../../docs/ROADMAP.md#4-misra-and-coding-rules)) |
| `-Wunsuffixed-float-constants` | GCC | 116 | 0 | Asks for a suffix on every floating constant. ISO C has none for `double`; the `d` that GCC offers is an extension that `-Wpedantic` rejects |
| `-Wpadded` | both | 107 | 71 | Reports padding in a struct. A layout, not a defect |
| `-Waggregate-return` | GCC | 134 | 32 | Reports functions that return a struct, which the code does on purpose and C allows |
| `-Wsuggest-attribute=*`, `-Wmissing-noreturn`, `-Winline`, `-Wdisabled-optimization`, `-Wvector-operation-performance`, `-Wunsafe-loop-optimizations` | both | 11 | 21 | Advice to the optimiser, and they change with the optimisation level. In the radio loop a new attribute changes generated code |
| `-Wstrict-overflow=5` | GCC | 2 | 12 | Depends on what the optimiser happened to assume; GCC's manual says the higher levels give false positives. The host tests run with the undefined-behaviour sanitizer |
| `-Wstack-usage=`, `-Wframe-larger-than=`, `-Wlarger-than=` | GCC | 10 | 1 | Need a limit that nobody has chosen; the counts are for `-Wstack-usage=1024`, the only one tried. A stack budget belongs to [goal 4](../../docs/ROADMAP.md#4-misra-and-coding-rules) |
| `-Wsystem-headers` | both | | | Reports from inside other people's headers, which is the opposite of the scope above |
| `-Wabi`, `-Wstack-protector`, `-Wc11-c23-compat` | GCC | 0 | 0 | About other ABIs, an option that is off, or a newer C standard |
| `-Wtrailing-whitespace`, `-Wleading-whitespace`, `-Wfree-labels`, `-Wmissing-parameter-name` | GCC 15 | | 0 | Source formatting, and C23 |
| `-Wuseless-cast` in C | GCC 14 and 15 | 21 | 8 | Reports a cast to the type the operand already has. `uint32_t` is `unsigned long` for the chip and `unsigned int` on the host, so a cast that one of them needs is useless for the other, and the same source is compiled for both. The C++ list has it: the bring-up projects are built for the chip only |
| `-Weffc++`, `-Wnamespaces`, `-Wtemplates`, `-Wmultiple-inheritance`, `-Wvirtual-inheritance`, `-Wsuggest-final-*`, `-Wabi-tag`, `-Wc++NN-compat` | GCC, C++ | | 7 | A style guide and bans on language features; GCC's manual says of `-Weffc++` that the standard library does not follow it |
| the Fortran, Objective-C, D, Go and analyzer warnings in that listing | GCC | | | Other languages. The analyzer is [goal 5](../../docs/ROADMAP.md#5-static-analysis) |

### Python

The test suites run with warnings as errors, `python -W error -m pytest -W error`, the update app's also with `PYTHONWARNINGS=error` for
the processes it starts; the lint compiles every Python file with warnings as errors. No exception so far.

## Exceptions

An exception is a place where a warning of the lists is switched off. There are three kinds, and every instance is listed here.

**1. Headers that are not ours.** `zb_warnings()` makes the include directories of everything a target links that is not ours system
directories for that target: the compiler then reports nothing from inside those headers, and reports as before what our code does with
them. The directories are found by walking the target's link dependencies, so nothing is named by hand, and no directory is added that the
target could not include before, and none changes its place in the search order. Measured on the product and `firmware/bringup`: 190
warnings from inside ESP-IDF and driver headers and 1 from the generated `sdkconfig.h` without it, 0 with it.

One directory of ESP-IDF cannot be a system directory: `esp_libc/platform_include`, its wrappers for C library headers. The toolchain
names the C library's own directory with `-isystem` already and in front of ours, so as a system directory the wrappers would never be
read (found by comparing, for every file of ours, the headers the compiler reads before and after). Two of the wrappers report
warnings; [`idf_libc/`](idf_libc/README.md) has a header in front of each that switches exactly those off around its `#include_next`.

**2. Flags in the lists.**

| Flag | Where | Why |
|---|---|---|
| `-Wno-unknown-warning-option` | `c-clang.flags` | clang versions name some warnings differently (`-Wpre-c11-compat` is unknown to clang 18). Without it a `-Wno-` for a name one version lacks is itself a warning. It is a statement about the command line, not about code |
| `-Wno-poison-system-directories` | `c-clang.flags` | Apple clang reports its own default include directory `/usr/local/include` for every compilation. About the installation, not about code |
| `-Wno-missing-include-dirs` | `zb_warnings.cmake`, ESP-IDF builds only | ESP-IDF v6.1.1 puts a directory on the include path that does not exist (`esp_hw_support/mspi/mspi_timing_tuning/port/esp32s3/include`). The report has no file, so it cannot be limited to our directories. The host build keeps the warning |

**3. Places in the source.**

| Where | Warning | Why |
|---|---|---|
| `tests/host/zbtest.h`, `TEST()` | `-Wglobal-constructors` (clang) | The macro registers each test through a constructor function, so that a test needs no entry in a list. Switched off for that one function; GCC has no such warning |
| `tests/host/fuzz/fuzz.h`, `fuzz_alloc()` | `-Wallocator-wrappers` (Apple clang) | The helper of the fuzz targets that returns a heap block of exactly the size asked for, or ends the program. Apple clang 21 reports that it "might be an allocator wrapper", which asks for a mark of Apple's typed allocator. It is a wrapper on purpose and runs in test programs only. Written as a macro it hides from GCC's analyzer that a failed allocation ends the program. GCC and clang 18 have no such warning |
| `firmware/components/sdr_radio/src/sdr_rt.c`, two `switch` statements (`on_event`, `command`) | `-Wswitch-default` | **Waiting for a board.** Each names every enumerator. A `default: break;` changes the generated code of both functions: in `on_event` it moved the common exit and the branches to it (object files compared). Both run in the radio task, whose timing can only be measured on a board, so the labels are not added. The third `switch` of the file, in `tx_drive`, has its `default`: there the code stays the same |
| `firmware/components/sdr_radio/src/sdr_rt.c`, the energy history in `rx_block()` | `-Wconditional-uninitialized` (clang) | **Waiting for a board.** The variable is reset when `measure` is set and read only while it still is; clang does not follow that. Initialising it always adds stores to every block inside a frame, where every cycle counts for the ACK. The Xtensa compiler does not report it |
| `firmware/components/sdr_radio/src/sdr_exp.c`, `announce()` | `-Wformat-truncation` (GCC) | Link experiment only. The status line is built in pieces and is cut at the end of the buffer on purpose; every piece is guarded. GCC at level 2 reports each piece that could be cut |
| `firmware/bringup/main/main.cpp` and `firmware/bringup_coex/main/main.cpp`, `same()` | `-Wfloat-equal` | One helper each that compares floats exactly, for values that are set and not computed: a table entry never written, a typed 0 or 1. An interval would change what the commands do |
| `firmware/bringup/main/main.cpp`, `mem()` | `-Wpedantic` | One `printf` shows the addresses of two member functions, to see where the linker put the decoder. That conversion is a GCC extension |
| `firmware/bringup_coex/main/main.cpp`, `bleRow()` | `-Wformat-truncation` | One `snprintf` of a table row. GCC assumes that `%.1f` may print some 300 digits; the values are levels in dB of a few characters |

How to add one: a warning that is wrong for one place is switched off at that place, with `#pragma GCC diagnostic push`, `ignored` and
`pop` around the smallest piece of code that needs it and a comment that says why, and gets a row in the table above. A warning that is
wrong for the whole project goes into "Left out on purpose" with its count and its reason. Neither is done to get a build through: a
warning that points at a defect is fixed with a test.

## A new compiler version

A new compiler brings new warnings, also inside `-Wall`, `-Wextra` and `-Weverything`. `zb_warnings.cmake` therefore keeps a list,
`ZB_CHECKED_COMPILERS`, of the compilers the code has been made clean with, by name and major version.

| `ZB_WERROR` | Compiler in the list | Compiler not in the list |
|---|---|---|
| `auto` (default) | warnings are errors | warnings are shown; the configuration says once that this compiler has not been checked |
| `on` (the pipeline) | warnings are errors | the configuration stops and says which compiler it met and what to do |
| `off` | warnings are shown | warnings are shown |

`ZB_WERROR` is a CMake cache variable; the environment variable of the same name sets its default, so it counts when a build directory is
configured for the first time. An existing one takes `-DZB_WERROR=off`.

- A release is built in the pinned ESP-IDF image, with the same compiler as the firmware job of the pull request before it. It cannot meet
  a warning that the pipeline has not met.
- A runner image that brings a new GCC stops the pipeline with that message, not with a list of warnings nobody can place.
- Someone who builds from source with a newer compiler gets a working build, and the warnings.
- To adopt a new version: build with `ZB_WERROR=off`, fix what it reports, look through its new warnings with `ZB_WARNINGS_EXTRA="-W..."`,
  extend the lists, add the version to `ZB_CHECKED_COMPILERS`. One pull request.

## Counting

```sh
ZB_WERROR=off cmake -S tests/host -B build/warn -G Ninja
cmake --build build/warn -- -k 0 > build/warn.log 2>&1
firmware/warnings/count.py --list clang=build/warn.log
```

With `ZB_WERROR=off` a build goes on after a warning, so that all of them can be seen at once; `count.py` counts them per flag and per
part of the tree. The firmware projects take `-DZB_WERROR=off` (`idf.py -C firmware/rcp -DZB_WERROR=off build`), the `sdr_radio` host
test the environment variable. `ZB_WARNINGS_EXTRA="-Wpadded"` adds flags that are not in the lists, for a look at what a new one would
report.
