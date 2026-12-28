# M14: which code the tests reach (2026-12-27, measured again on 2026-12-28)

## Summary

| | Lines | Branches | Badge in the README |
|---|---|---|---|
| Portable C code: `zb_phy`, `zb_mac`, `spinel` | **99 %** (2,044 of 2,061) | 97 % (1,244 of 1,274) | "portable C coverage" |
| Real-time layer `sdr_radio`, against simulated hardware | **91 %** (1,019 of 1,117) | 80 % (521 of 651) | none |
| Update app | **96 %** (2,941 of 3,052) | 93 % (856 of 916) | "app coverage" |

- Percentages are rounded down. The badges show lines and are renewed after a push to `main`; this note keeps the numbers of 2026-12-28.
- **A line that was reached has run. That does not mean that a test would notice if it were wrong.** M12 has an example: planted faults in code that
  the inputs reached were missed until the targets were extended ([M12](M12-fuzzing.md#can-the-targets-find-anything)).
- Everything ran on a computer: **no board and no radio were involved.** For the code that only runs on the chip there is no number
  ([below](#what-is-not-counted)).

## Setup

- The code is that of the commit that added this note to `main` (`git log --diff-filter=A -- docs/measurements/M14-coverage.md`). No product
  code was changed for the measurement.
- **The coverage was measured again on 2026-12-28**, on that state, after `main` had gained the rule on compiler warnings
  ([M13](M13-compiler-warnings.md)). The first measurement was made the day before without it: [what changed](#the-first-measurement).
  Not repeated: the comparison with Python 3.12 and the measurement of the time.
- C: container of Ubuntu 24.04 for aarch64 (Docker on an Apple silicon Mac), GCC and gcov 13.3.0. Compiled with `-O0 --coverage`, without sanitizers.
  The project's warning lists are on, with warnings as errors, and there was none. At a higher optimisation level lines vanish,
  and the checks of the sanitizers would count as branches. With `-fkeep-inline-functions`, so that a `static inline` function that nothing
  calls counts as not reached.
- Update app: coverage.py 7.18.0 with Python 3.14.6 on macOS, branch measurement on. Python warnings are errors, as in every
  run of these tests.

```sh
scripts/ci/coverage.sh docker              # C; on Linux: scripts/ci/coverage.sh
COVERAGE=1 scripts/ci/host-tests.sh app    # the update app
scripts/ci/coverage.sh summary
```

A line or branch counts as reached if any of the test programs reached it. GCC counts each outcome of each condition in an `if (a && b)`,
coverage.py only where execution can go on from a line, so the two branch numbers cannot be compared with each other.

## C code

Reached by 36 tests of `tests/host`: the unit tests, the scripts of the simulator, and **the replay of the committed fuzzing inputs**. What the inputs
add is small: without them the lines are the same and one branch less is reached. Alone they reach 83 % of the lines and 73 % of the branches.

| File | Lines | Branches | Lines not reached |
|---|---|---|---|
| **`spinel`** | 99 % of 701 | 97 % of 418 | |
| `spinel_codec.c` | 96 % of 105 | 96 % of 50 | 70-71, 94-95 |
| `spinel_hdlc.c` | 100 % of 68 | 100 % of 54 | |
| `spinel_rcp.c` | 99 % of 528 | 97 % of 314 | 503, 735, 779 |
| **`zb_mac`** | 98 % of 439 | 98 % of 398 | |
| `zb_mac_rx.c` | 99 % of 248 | 98 % of 238 | 339-340 |
| `zb_mac_tx.c` | 97 % of 129 | 97 % of 104 | 216-217, 219 |
| `zb_srcmatch.c` | 100 % of 38 | 100 % of 56 | |
| `zb_spsc.h` | 100 % of 24 | none | |
| **`zb_phy`** | 99 % of 921 | 96 % of 458 | |
| `zb_demod.c` | 99 % of 703 | 98 % of 338 | 176, 1213-1214 |
| `zb_energy.c` | 97 % of 95 | 84 % of 52 | 70, 72 |
| `zb_mod.c` | 100 % of 91 | 98 % of 60 | |
| `zb_demod.h`, `zb_phy.h`, `zb_phy_port.h` | 100 % of 32 | 100 % of 8 | |

Two tests of a complete set are left out, `rcp_sim_probe` and `rcp_sim_zoh`, because they need `.venv` and Node 24 and the number should not depend on
what is installed. With them the result was the same, line for line.

**A macro counts as one line where it is used**, however long it is. That matters for `zb_srcmatch.c`: nearly all of its table code is one macro of
46 lines that is used twice, so it is 2 of the 38 lines. Its branches are all counted, and there the figure says more.

### `sdr_radio`

Its host test as product and in link-experiment mode 1, which adds `sdr_exp.c`. The lines of both are put together. `RETRY_GAP_US=3000` and the modes 0
and 3 together add 3 lines and 6 branches and are not run for this.

| File | Lines | Branches |
|---|---|---|
| `sdr_exp.c` | 100 % of 44 | 81 % of 22 |
| `sdr_ops.c` | 79 % of 172 | 67 % of 76 |
| `sdr_render.c` | 97 % of 41 | 92 % of 26 |
| `sdr_rt.c` | 92 % of 859 | 81 % of 527 |
| `sdr_priv.h` | 100 % of 1 | none |

`sdr_ops.c` is **the least covered C file**. No host test calls the operations that read the board's data and set transmit power, CCA threshold,
extended address, promiscuous mode or the extended source-match table, nor the restart of the chip, nor the timeout when core 1 does not answer. In
`sdr_rt.c` it is mostly the handling of hardware faults: a DAC that does not finish, a full result queue, a stalled capture, a lost gain setting, a
synthesizer that does not lock.

## Update app

1,082 tests passed and 6 were skipped. Four of the skipped ones need an ESP-IDF build, two a feature that the
pseudo-terminals of macOS lack. On Linux, where the badge comes from, the result can differ by a few lines.
The number holds for this version of Python only: combined and reported with 3.12, the same data gave 2,941 of 3,104 lines (94 %), with the same branches.

| Module | Lines | Branches |
|---|---|---|
| `__init__.py` | 100 % of 12 | none |
| `__main__.py` | 96 % of 177 | 90 % of 30 |
| `board.py` | 96 % of 453 | 91 % of 136 |
| `feed.py` | 100 % of 235 | 98 % of 52 |
| `flashproc.py` | 94 % of 221 | 98 % of 72 |
| `image.py` | 99 % of 209 | 100 % of 66 |
| `job.py` | 95 % of 879 | 93 % of 298 |
| `mqtt.py` | 100 % of 105 | 100 % of 30 |
| `otadata.py` | 100 % of 45 | 100 % of 6 |
| `port.py` | 89 % of 96 | 85 % of 14 |
| `service.py` | 99 % of 254 | 97 % of 100 |
| `spinel.py` | 92 % of 316 | 81 % of 108 |
| `supervisor.py` | 100 % of 50 | 100 % of 4 |

**The least covered are `port.py` and `spinel.py`.** In `port.py` it is what happens when the port cannot be set up, and the opening of a port only to
restart the board (`reset_board()`), which the tests replace. In `spinel.py` it is answers that are too short, an error status from the firmware, and a
connection that fails while it is read.

The Python processes that the tests start are measured too, also if they end themselves with `os._exit()`. **A process that is killed leaves no
data**, so what only such a process reached is missing; several tests kill the flashing process on purpose. The 11 lines of `board.py` that only declare
an interface (`...` as the body) are left out by coverage.py.

**The pipeline deals the tests out over four parts, each on its own machine, and the badge is combined from all four.** A part alone
reaches less, so it reports no number, and without the data of every part there is none. Both ways were run on the same Mac, the four
parts one after the other and all tests in one go: the results were the same, line for line and in every branch count. How to do it by
hand: [DEVELOPMENT.md, section 9](../DEVELOPMENT.md#9-tests).

The measurement costs little time. Side by side on the same Mac, with other work running, the tests took 717 s with it and 706 s without, 1.7 % more.
So the pipeline measures in the existing jobs instead of running the tests twice. (Taken before the split, with 1,060 tests.)

## The first measurement

| | 2026-12-27 | 2026-12-28 |
|---|---|---|
| Portable C code, lines | 2,043 of 2,058 | 2,044 of 2,061 |
| Portable C code, branches | 1,244 of 1,276 | 1,244 of 1,274 |
| `sdr_radio`, lines | 1,018 of 1,114 | 1,019 of 1,117 |
| `sdr_radio`, branches | 521 of 651 | the same |
| Update app, lines and branches | 2,941 of 3,052, 856 of 916 | the same |

The difference is in the code, not in the tests: the work on compiler warnings gave four `switch` statements a `default`. Those in `zb_mac_tx.c`
and `sdr_rt.c` (`tx_drive()`) are for a value that does not exist, so no test reaches their two lines each. The two in `spinel_rcp.c`
are reached, because a failed operation goes the same way. GCC counts one branch less in each, and the one in `status_of_tx()` is a counted line
more. One line of `sdr_rt.c` became two. The app's code is the same as before.

## What is not counted

- **`firmware/components/board`, `firmware/rcp` and the bring-up projects**: they compile only with ESP-IDF, and no test runs them.
- Within the counted C files, what the preprocessor leaves out on a computer, for instance code only for the chip.
- An `always_inline` function that nothing calls: GCC emits nothing for it, so it is missing instead of counting as not reached. There was none.
- `zb_demod_ref.c`, a receiver for comparison that is in no firmware.
- The host tools (`host/tools`, `host/ziggurat`, `host/z2m`), the scripts, the app's container scripts, and the tests themselves.
- What the update app's tests reach in the C code through the simulator.

## Not shown

- The numbers here are from an ARM computer. The jobs passed on GitHub's x86-64 runners in the pull request that added them, on the state of
  the first measurement; their numbers were not compared with these and may differ slightly. The job that publishes the badges runs only on
  `main` and had not run when this was written.
- Repeating the C measurement on the same state gave the same numbers. The app was measured five times: with 1,060 tests, then with 1,082 in four
  parts and in one go, and both of these again on 2026-12-28. All five gave the same numbers.
