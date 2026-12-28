# M12: fuzzing the parsers (2026-12-27)

## Summary

- Five fuzz targets for the C code that reads radio frames, receive samples and the host's bytes, and a mutation fuzzer for the parsers of the
  update app. Everything ran on a computer: **no board and no radio were involved.**
- **C code: no crash and no broken rule** in 15 minutes per target with the address and undefined-behaviour sanitizers, 123,793,427 executions together,
  nor in another 10 minutes each for three targets that were extended afterwards (6,468,393 executions).
- **Update app: three defects found and fixed.** An absurdly large number in GitHub's rate-limit headers raised an error that nothing expected, and the app
  then asked GitHub again at every round of its main loop instead of waiting. MQTT settings or a baud rate from the Supervisor that make no sense raised
  errors, too, and an infinite baud rate ended the app at its start.
- In 5,003,315 cases, and 2,722,920 more after the extension, no input made the app write anything but the genuine file to the simulated board.
- Seven faults were planted in the C code to test the targets. Six were found within 60 seconds each; the seventh was missed, the target was
  extended, and then it was found, too. A later review planted two more, which were missed for up to 300 seconds; after another extension both are found.

## Setup

- Base commit `7d57638`, plus the targets and the fix that this note is committed with. The numbers are from before the work on compiler
  warnings ([M13](M13-compiler-warnings.md)), which changed casts and `default` labels in the fuzzed sources; the long runs were not repeated after it.
- C targets: Docker container on an Apple silicon Mac, Ubuntu 24.04 for aarch64, clang 18.1.3 with libFuzzer, `-fsanitize=address,undefined`.
  Components compiled as for the unit tests (`RelWithDebInfo`), not with the compiler or options of the chip.
- Update app: Python 3.14.6 on macOS, no additional packages. Atheris was not tried.
- Seeds: 108 files, 6 KB, for the first runs and 117 files after the second extension,
  made from the frames and commands in the unit tests by `tests/host/fuzz/make_seeds.py`.

| Target | Input | Checked besides the sanitizers |
|---|---|---|
| `mac_rx` | receiver settings, source-match tables, frames with good, bad or no end | the rules of `zb_mac_rx.h` after every octet; verdict and header against the whole-frame model of the unit tests |
| `hdlc` | octets, values | a second decoder that works on whole frames; decoding what was encoded; buffers of exact size |
| `spinel` | streams of commands, raw octets, radio events, failing radio operations, a full transport | one answer for each command with a transaction ID and none without; every write is one good frame; limits of `rcp_radio.h`; number of transmits under way; a frame reaches the radio as it was sent; source-match tables against a simple model |
| `demod` | a modulated frame with offset, noise, DC and clipping, or samples written out; runs of any size, gaps, garbage, resets | order and content of events; a good frame has a good FCS; events are passed on to the MAC |
| `rcp_sim` | commands, raw octets, frames from two simulated devices, polls, noise, passing time | overflow of a ring or an endless wait (`abort()` in the simulator); every write is a good frame; length of frames for the radio; result of every change of a source-match table |

Framing and FCS are added by the target in most operations. A fuzzer that has to find a CRC first spends its time in the decoder.

## Method

```sh
JOBS=5 scripts/ci/fuzz.sh run 900           # all five, side by side
JOBS=2 scripts/ci/fuzz.sh run 900 spinel rcp_sim    # these two again, after they were extended
scripts/ci/fuzz.sh coverage
FUZZ_SEED=20261228 scripts/ci/fuzz.sh python 1200

# after the second extension
JOBS=3 scripts/ci/fuzz.sh run 600 spinel rcp_sim mac_rx
FUZZ_SEED=20261229 scripts/ci/fuzz.sh python 600
```

Each run began with the seeds alone. The first took place while other work ran on the same machine, so the speeds are only a rough guide.

## Results: C code

| Target | Executions | Seconds | Coverage points | Crashes |
|---|---|---|---|---|
| `mac_rx` | 4,437,913 | 901 | 342 | 0 |
| `hdlc` | 107,142,848 | 901 | 219 | 0 |
| `demod` | 136,397 | 901 | 619 | 0 |
| `spinel`, as first written | 4,212,658 | 901 | 707 | 0 |
| `rcp_sim`, as first written | 1,844,158 | 901 | 1,082 | 0 |
| `spinel`, extended | 3,815,603 | 901 | 721 | 0 |
| `rcp_sim`, extended | 2,203,850 | 901 | 1,080 | 0 |
| `mac_rx`, second extension | 3,645,589 | 601 | 346 | 0 |
| `spinel`, second extension | 2,002,687 | 601 | 814 | 0 |
| `rcp_sim`, second extension | 820,117 | 601 | 1,169 | 0 |

Coverage points are libFuzzer's and include the target's own code. Lines and branches of the firmware's sources reached by seeds and found inputs
(`llvm-cov`), before the second extension. After its shorter runs `spinel_rcp.c` had 99.0 % of the lines and 97.8 % of the branches,
`zb_mac_tx.c` 95.4 % and 82.7 %, `zb_srcmatch.c` 98.8 % and 89.5 %, `zb_mac_rx.c` the same as below:

| File | Target | Lines | Branches |
|---|---|---|---|
| `zb_mac_rx.c` | `mac_rx` | 98.9 % of 281 | 98.7 % of 238 |
| `spinel_hdlc.c` | `hdlc` | 100 % of 80 | 100 % of 54 |
| `spinel_codec.c` | `hdlc` | 80.3 % of 122 | 88.0 % of 50 |
| `spinel_rcp.c` | `spinel` | 99.4 % of 621 | 98.0 % of 410 |
| `zb_demod.c` | `demod` | 99.3 % of 831 | 99.2 % of 366 |
| `zb_mac_tx.c` | `rcp_sim` | 95.4 % of 152 | 82.7 % of 110 |
| `zb_srcmatch.c` | `rcp_sim` | 98.8 % of 84 | 86.8 % of 38 |

### Can the targets find anything?

One fault at a time was put into a copy of the source, and the target ran for 60 seconds from the seeds. "Seeds" says whether replaying
the seeds alone already failed.

| Planted fault | Target | Seeds | Fuzzing |
|---|---|---|---|
| HDLC decoder accepts one octet too many | `hdlc` | found | found |
| short address 0xFFFE counts as ours | `mac_rx` | missed | found after 264,082 executions |
| header may run into the FCS | `mac_rx` | missed | found after 90 |
| address list one entry longer than its array | `spinel` | missed | found after 283,417 |
| PHR length above 127 accepted | `demod` | missed | found after 53 |
| FCS of transmitted frames not written | `rcp_sim` | found | found after 2 |
| 15 instead of 14 transmits under way | `spinel` | missed | **missed in 787,674**, 60 s |

The last one needs 15 accepted transmits in a row without a report. The coverage report agreed: the line that refuses the 15th had not been
reached in the first long run. `spinel` and `rcp_sim` were given an operation that repeats the last command up to 20 times. Then the fault was found after
13,235 executions without a seed for it. There is a seed for it now, too.

A review then planted two faults that no target noticed, although the lines were reached:

- **A transmit of 128 octets is accepted.** One command operation carries at most 127 octets, so a transmit in it had at most 121; longer ones were left to
  luck. `spinel` and `rcp_sim` now have an operation that builds a transmit of 0 to 130 octets.
- **A source-match table takes a 65th address.** The tables are members of a struct, so the sanitizer sees no overrun. `spinel` now compares their
  length with a model after every command and their content after every change by the new operation, `rcp_sim` the result of every change, and `mac_rx` adds one address to a full table. An operation in `spinel` and
  `rcp_sim` writes tables of 0 to 129 addresses.

60 seconds each, with the new seeds, and without them:

| Planted fault | Target | New seeds | Fuzzing without the new seeds |
|---|---|---|---|
| transmit of 128 octets | `spinel` | found | found after 21,808 executions |
| | `rcp_sim` | found | **missed in 104,095** |
| 65th source-match address | `spinel` | found | found after 9,188 |
| | `rcp_sim` | found | found after 66,757 |
| | `mac_rx` | found | found after 551 |

## Results: update app

| Campaign | Cases | What came out |
|---|---|---|
| manifest | 1,776,285 | 284,229 accepted, the others refused with `ManifestError` |
| image | 687,244 | 123,688 that `image.load` accepts; the boot loader model accepts each of them |
| release list, manifest and file through a fake GitHub | 51,094 | 25,093 downloads that passed, each the genuine file |
| OTA data | 1,557,531 | agrees with the boot loader model; never plans to overwrite the active entry |
| Supervisor answers | 132,121 | a dictionary or `SupervisorError` |
| MQTT commands | 791,161 | only the exact words start a job |
| whole app: damaged GitHub, "Install" and "Rehearse update" pressed | 7,879 | 2,391 times the genuine file was written, otherwise the flash was unchanged |

Seed 20261228, 1,200 seconds. The campaign "Supervisor answers" looks only at the client. A campaign added later lets the app work with
damaged answers and the real MQTT client, which connects to nothing. All eight ran again for 600 seconds with seed 20261229: 2,722,920
cases, 4,697 of them of the new campaign, no failure after the fixes below. The normal tests run a fixed, much smaller number of cases from seed 1.

### Finding: a huge rate limit (fixed)

- **Input:** an answer 403 or 429 with `Retry-After` or `x-ratelimit-reset` of 309 digits or more.
- **Effect:** `Feed.check()` and `Feed.fetch()` raised `OverflowError` instead of `FeedError`. The check runs in the background, where the error was kept
  and never logged. No next check was planned, so the main loop started another at once: 120 requests in 60 simulated seconds with the
  test's two rounds per second. The app itself makes up to four rounds per second. Nothing was written to the board.
- **Who can cause it:** only GitHub, or somebody who can answer in its name over HTTPS. Low severity.
- **Fix:** `Feed._limit_end()` bounds the number to one day, the limit that already applied to smaller ones. After it: no further request in the same
  60 seconds. Regression cases are in `test_odd_rate_limits`.

### Finding: MQTT settings that make no sense (fixed)

- **Input:** the Supervisor names port "²", which `str.isdigit()` accepts and `int()` does not, or port 0, or a host, user name or password with half
  of a surrogate pair (`"\ud800"` in JSON).
- **Effect:** one round of the main loop ended with a `ValueError`. The loop caught and logged it and asked again after 5 seconds. Such a host name ended
  the MQTT client's thread instead; the app asks again after 5 minutes.
- **Who can cause it:** only the Supervisor, which is trusted. Low severity. The port was first noticed by reading the code; the new campaign finds
  all of these.
- **Fix:** `mqtt.is_usable()` refuses them, and the app goes on asking as if there were no broker. Regression cases: `test_broker_that_makes_no_sense`.

### Finding: an infinite baud rate (fixed)

- **Input:** `1e999` as the Zigbee app's option `baudrate`, which Python's JSON reader turns into infinity.
- **Effect:** `int()` raised `OverflowError`, which was not expected. A job failed; with the Zigbee app stopped, the error left `Service.start()`, so the
  app would have ended at its start.
- **Who can cause it:** only the Supervisor or the settings of the Zigbee app. Low severity.
- **Fix:** the usual speed is used, as for other values that are no number. Regression cases: `test_baud_rate_that_makes_no_sense`.

### Faults of the tests themselves

Five failures in the first runs were faults of the test, not of the app: header text that `http.client` cannot produce; an image refused for a chip
revision that only one of two compared calls was given; a rehearsal after an installation, which rightly writes the other slot; octets handed to a helper that wanted
text; and a negative number packed as unsigned.

## What was not shown

- **Nothing about the chip.** The real-time loop in `sdr_radio`, the UART driver, the main loop in `firmware/rcp` and the hardware's behaviour are not
  fuzzed. `rcp_sim` has a simulated radio in their place. The sources are the same, but the compiler, word size and memory are not.
- **No timing.** A frame that takes too long to process on the chip would not be noticed.
- **No races.** All targets run in one thread.
- 15 minutes are short. No crash in that time is not proof that there is none; the nightly run goes on.
- The sanitizers do not see an overrun from one member of a struct into the next. `hdlc` uses separate buffers for this reason; the other targets do not. For the frame
  length and the source-match tables there are explicit checks instead, for other struct members there are none.
- Raw samples (`demod`) found nothing that the frame target did not. At about 150 executions per second it is also by far the slowest.
- The fake GitHub answers at once and completely: slow or broken connections are left to the unit tests. TLS and Python's own HTTP and JSON code are not targets.
- On GitHub the workflow `fuzz.yml` has passed its short runs on the pull request (2026-12-27). The nightly run of an hour, and with it the
  keeping of found inputs from one night to the next, has not taken place yet.
