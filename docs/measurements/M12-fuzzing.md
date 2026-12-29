# M12: fuzzing the parsers (2026-12-27, continued on 2026-12-29)

## Summary

- Five fuzz targets for the C code that reads radio frames, receive samples and the host's bytes, and a mutation fuzzer for the parsers of the
  update app. Everything ran on a computer: **no board and no radio were involved.**
- **C code: no crash and no broken rule** in 15 minutes per target with the address and undefined-behaviour sanitizers, 123,793,427 executions together,
  nor in another 10 minutes each for three targets that were extended afterwards (6,468,393 executions).
- **Update app: three defects found and fixed.** An absurdly large number in GitHub's rate-limit headers raised an error that nothing expected, and the app
  then asked GitHub again at every round of its main loop instead of waiting. MQTT settings or a baud rate from the Supervisor that make no sense raised
  errors, too, and an infinite baud rate ended the app at its start.
- In 5,003,315 cases, and 2,722,920 more after the extension, no input made the app write anything but the genuine file to the simulated board.
- On 2026-12-29 the first nightly run on GitHub found no crash in the C targets, and stopped early in the update app's part for lack of memory, a fault of the
  test. Three more targets cover `sdr_radio`, `board` and `firmware/rcp`; they found one defect of low severity in the log
  ([below](#the-first-nightly-run-2026-12-29)).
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

## The first nightly run (2026-12-29)

Run [52492234085](https://github.com/ConorShore/esphazigbeegw/actions/runs/52492234085) of `fuzz.yml`, started by the schedule at 09:34 UTC on commit
`866b4a8`. GitHub's Ubuntu 24.04 runner for x86-64, clang 18, 3,600 seconds per C target, from the seeds alone because there was no earlier corpus.

| Target | Executions | Seconds | Coverage points, seeds → end | Found inputs, reduced to | Crashes |
|---|---|---|---|---|---|
| `mac_rx` | 27,105,718 | 3,601 | 280 → 353 | 712 → 518 | 0 |
| `hdlc` | 661,799,968 | 3,601 | 148 → 219 | 362 → 314 | 0 |
| `spinel` | 7,380,218 | 3,601 | 502 → 802 | 1,992 → 1,765 | 0 |
| `demod` | 445,172 | 3,601 | 434 → 578 | 654 → 511 | 0 |
| `rcp_sim` | 3,997,938 | 3,601 | 802 → 1,164 | 2,204 → 1,782 | 0 |

Coverage points of clang 18 on x86-64 cannot be compared with those in the tables above. All five reduced corpora were saved for the next night.

**The update app's part did not finish**, so the run as a whole is red. GitHub shut the runner down after 41 minutes, with no finding and no log. The time
fits the campaign "broker". It was repeated on a Mac, where the test process reached 13 GB in 28 seconds: pytest keeps every log
record until a test ends, a record with a traceback keeps the frames of the calls, and those held a simulated board with its whole flash. After the fix the
process stays below 0.5 GB over 16,013 cases in 150 seconds. The app itself was not at fault. That the runner stopped for lack of memory is
a conclusion from this; GitHub's log only says that it received a shutdown signal.

## Three more targets (2026-12-29)

They compile the firmware's own files that need ESP-IDF, with stand-ins for it.

| Target | Compiles | Input | Checked besides the sanitizers |
|---|---|---|---|
| `sdr_radio` | `sdr_rt.c`, `sdr_render.c`, `sdr_ops.c` on a simulated receive engine, DAC and scheduler | frames, interference and written-out samples on air; every radio operation; an engine that stands still, a DAC that does not finish, tuning that fails, too much load; clocks about to wrap | an ACK goes out only for a frame that must have one, by the model of the unit tests, 192 us after it; frames of the host go on air as given; one report each; a received frame reaches the host exactly when its FCS, the address filter of that model and the room in the queue say so, once, in order, with its octets, channel, time and frame-pending mark (since the review [below](#received-frames-added-after-a-review)); every sample comes from the right place; at the end, without a reset, the radio receives, acknowledges and sends |
| `board` | `board_uart.c`, `board_log.c` | octets with late interrupts and line errors, writes of any size, log text | both directions against a model of the rings; the interrupt handler ends; log lines are clean strings |
| `rcp_main` | `main.c` with `board` and `spinel`, and a radio that only answers | host octets, resets of 13 kinds, damaged RTC memory, a radio core that stands still, a blocked serial line | everything sent is a good frame; the right reset reason; the configuration is restored exactly when it should be; the version is still answered at the end |

An hour per target on GitHub, run [52513899215](https://github.com/ConorShore/esphazigbeegw/actions/runs/52513899215), started by hand on commit `e5e8df2`. All nine
jobs passed. The five older targets went on from the corpora that the nightly run had saved:

| Target | Executions | Seconds | Coverage points, start → end | Crashes |
|---|---|---|---|---|
| `mac_rx` | 35,854,075 | 3,601 | 353 → 353 | 0 |
| `hdlc` | 843,017,453 | 3,601 | 219 → 219 | 0 |
| `spinel` | 3,531,743 | 3,601 | 802 → 802 | 0 |
| `demod` | 576,836 | 3,601 | 578 → 578 | 0 |
| `rcp_sim` | 3,955,798 | 3,601 | 1,164 → 1,165 | 0 |
| `sdr_radio` | 61,856 | 3,601 | 1,372 → 1,626 | 0 |
| `board` | 12,295,085 | 3,601 | 208 → 233 | 0 |
| `rcp_main` | 6,542,720 | 3,601 | 550 → 752 | 0 |
| update app, all ten campaigns | | 3,600 | | no failure |

An [earlier run of an hour](https://github.com/ConorShore/esphazigbeegw/actions/runs/52505276359) on the same day had stopped in `sdr_radio` and `rcp_main` because of two of the faults of the targets
listed below; its other seven jobs passed. `sdr_radio` manages about 17 executions per second and is now the slowest target: an hour is short for it.

Lines and branches reached by seeds and locally found inputs, with Apple's `llvm-cov`:

| File | Target | Lines | Branches |
|---|---|---|---|
| `sdr_rt.c` | `sdr_radio` | 95.6 % of 836 | 95.1 % of 473 |
| `sdr_ops.c` | `sdr_radio` | 95.8 % of 214 | 81.6 % of 76 |
| `sdr_render.c` | `sdr_radio` | 98.1 % of 52 | 92.9 % of 28 |
| `board_uart.c` | `board` | 96.5 % of 113 | 86.5 % of 52 |
| `board_log.c` | `board` | 100 % of 53 | 96.6 % of 29 |
| `main.c` | `rcp_main` | 98.6 % of 147 | 88.7 % of 115 |

Before that, a small mutation fuzzer that is not in the repository ran them on a Mac, whose clang has no libFuzzer, with the address and undefined-behaviour
sanitizers. The last such runs, without a finding: `sdr_radio` 8 times 1,500 seconds, 496,313 executions together; `rcp_main` 6 times 400 seconds,
15,196,004; `board` 900 seconds, 2,960,296, and twice 400 seconds, 4,556,104.

### Finding: a log that fell silent (fixed)

- **Input:** log text without a line end that leaves a few octets free in the 2 KiB ring, then an ordinary log line.
- **Effect:** the reader waited for a line end or a ring that is full to the last octet. Neither came, because a line that does not fit is dropped as a whole. All
  later lines of more than the few free octets were lost until the next restart. Zigbee traffic was not affected.
- **Who can cause it:** nobody from outside. It takes 2 KB of text from the ROM or the PHY library without a line end. Low severity; not seen on a board.
- **Fix:** `board_log_line()` hands out what there is as soon as something had to be dropped. Regression input:
  `corpus/board/regress-log-ring-almost-full`. Tested on the computer only; a board has not run it yet.

### Faults of the new targets

Every other rule that failed did so because the target was wrong, not the firmware:

- `sdr_radio`: an ACK that goes out while a frame of the host waits for its first bank was taken for that frame; the time of a table change came from the host's
  clock, which may be ahead; a DAC that died came back to life within the same transmission; a DAC that failed in the middle of a frame; the end of a frame on the last sample of a piece; a late ACK of the simulated peer at the final check.
- `rcp_main`: the rule that restarts are forgotten after 60 seconds, and a command, each in the same pass of the main loop as the restart.

Where the input was rare it is kept as `regress-*`. `sdr_rt.c` is unchanged.

### Planted faults

Fourteen, one at a time, 60 seconds each with the local fuzzer; where the seeds already failed, it began without them.

| Planted fault | Target | Seeds | Fuzzing |
|---|---|---|---|
| ACK also for a frame with a bad FCS | `sdr_radio` | found | found |
| ACK up to 300 us late | `sdr_radio` | found | found |
| staged ACK kept although one bit of the sequence number differs | `sdr_radio` | missed | found |
| renderer not told that a long frame overwrote the ACK | `sdr_radio` | found | found |
| receive block one sample too long | `sdr_radio` | found | found |
| old reports survive a reset | `sdr_radio` | found | found |
| receive ring takes one octet too many | `board` | missed | found |
| transmit ring takes one octet too many | `board` | missed | found |
| transmit interrupt never switched off | `board` | found | found |
| log line one octet too long | `board` | found | found |
| RTC memory believed without its checksum | `rcp_main` | found | found |
| restored without limit after crashes | `rcp_main` | found | found |
| changed CCA threshold not saved | `rcp_main` | found | found |
| nobody watches core 1 | `rcp_main` | found | found |

The last two of `rcp_main` were missed at first: the target compared configurations with the function it was testing, and did not expect the restart. Both rules and
the seeds for them were added after that.

### Received frames: added after a review

As first written, `sdr_radio` checked of a received frame only its form: length, FCS, a channel that exists, a time that is not in the future. A review planted three faults
that it did not notice. The target now decides itself, for each frame that ends, whether the host must get it, and compares what arrives. An
operation that keeps the host away from the queue, and two seeds with a full queue, were added, too. Nine faults in the delivery, one at a time, with the committed inputs
before and after the change, and 60 seconds of the local fuzzer from three seeds (`no-driver`, `send-acknowledged`, `scan-broken-off`). Two faults fail with every input, because the final check
finds them:

| Planted fault in `sdr_rt.c` | Inputs before | Inputs now | Fuzzing now |
|---|---|---|---|
| address filter ignored | **missed** | found | found |
| frames of 40 octets and more acknowledged and lost | **missed** | found | found |
| half the time of reception | **missed** | found | every input |
| last octet not copied | found | found | every input |
| frames above 100 octets handed over twice | **missed** | found | found |
| frame lost when its ACK could not be sent | **missed** | found | found |
| marked as acknowledged with frame pending although no ACK went out | **missed** | found | found |
| ACK although the queue is full and the frame is dropped | **missed** | found | **missed** |
| home channel reported instead of the one it was received on | **missed** | **missed** | found |

The unchanged `sdr_rt.c` broke no rule in 8 times 400 seconds of the same fuzzer, 410,573 executions, of which 1,862 filled the queue. The hour on GitHub and the coverage
above are from before this change and were not repeated.

## What was not shown

- **Nothing about the chip.** Everything ran on computers. Receive engine, DAC, UART and ESP-IDF are stand-ins that do what the hardware is
  believed to do. The sources are the same, but the compiler, word size and memory are not.
- **The radio loop of the original ESP32** (`firmware/components_esp32/sdr_radio/src/sdr_rt_esp32.c`) has no target: there is no simulation of that chip's
  receive engine and tone generator. Its demodulator, MAC, radio operations, UART driver and main loop are the files fuzzed here.
- **Received frames in `sdr_radio`** are compared with what the demodulator found, not with what was on air, except for the one at the end of each input. A frame that
  the demodulator misses is not noticed there. RSSI and LQI are not checked.
- **No timing.** A frame that takes too long to process on the chip would not be noticed.
- **No races.** One thread runs at a time in every target. In `sdr_radio` the simulated tasks change places only where they read a clock, a register or wait; in `board` the
  interrupt comes only between critical sections.
- 15 minutes are short. No crash in that time is not proof that there is none; the nightly run goes on.
- The sanitizers do not see an overrun from one member of a struct into the next. `hdlc` uses separate buffers for this reason; the other targets do not. For the frame
  length and the source-match tables there are explicit checks instead, for other struct members there are none.
- Raw samples (`demod`) found nothing that the frame target did not. At about 150 executions per second it is also by far the slowest.
- The fake GitHub answers at once and completely: slow or broken connections are left to the unit tests. TLS and Python's own HTTP and JSON code are not targets.
- A green run by the schedule. The first one stopped in the update app's part; the complete hour was started by hand.
