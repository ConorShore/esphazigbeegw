# M10: the firmware update tool on a real board (2026-12-26)

## Summary

- `host/gateway_firmware` updated a spare board through the ROM loader, first as a command line tool and then as the app
  behind the update card of a real Home Assistant. **Almost everything was run from a Mac, and no power was lost.** The cable was pulled once, by accident, not as a test.
- On the Home Assistant host (Linux, driver `cdc_acm`, a real Supervisor, Ziggurat and ZHA) the installed app made **one update**,
  from 0.1.0 to the first published pre-release 0.2.0-rc.1. Ziggurat was away for about 29 s
  ([below](#on-the-home-assistant-host-release-020-rc1)). Nothing else has run there.
- As first written the tool could not enter update mode on the board at all. Two faults in the serial code had to be fixed,
  which the simulated loader of the tests had hidden.
- After that, 20 of 20 updates with real writes succeeded at 921600 baud, in 18.8 to 19.1 s each. A check of the running
  firmware was added later; with it 3 of 3 took 24.3 to 24.4 s.
- 57 of 57 interruptions by software (the process stopped or killed) were recovered. If both processes of the tool die inside
  the loader session, the board stays silent until the tool runs again.
- Four deliberately faulty images were each noticed and replaced by the old firmware without help, 21 to 36 s after the old
  firmware's last answer. With the code of the last fix round, which checks twice, it took about 51 s (radio fault) and 65 s (crash).
- Through the update card, Zigbee was stopped for 24.0 to 25.4 s in four updates with that code, and for 59 and 72 s when
  the new firmware was faulty. What ran in its place was a stand-in, not Ziggurat, so the time until real devices work again is
  not known.
- A review of the code up to commit `2a89c08` found ways to overwrite the only working firmware on the board. Three fix rounds
  followed, each reviewed again. **Findings F1 to F9 are fixed** ([below](#first-review-findings-f1-to-f9)), F8 without a second review.
  In the simulations of the last review, the only good firmware was never overwritten.
- **Open:** a rare fault of the running firmware blocks every update although a good firmware is in the other slot (T1), and two
  false failures in a row can still cost a good firmware ([below](#still-open)).

## Setup

- Spare Waveshare ESP32-S3-LCD-1.28 (hardware address ending in 3e00) on a USB port of a Mac: macOS 27 on Apple silicon,
  Python 3.14.6, esptool 5.7.0, pyserial 3.5, firmware built with ESP-IDF v6.1.1. The Mac loses serial data in long
  writes ([DEVELOPMENT, section 14](../DEVELOPMENT.md#14-known-pitfalls)), so the tool paces what it sends.
- The tool changed during the work. These states are told apart here:

| State | Source | Used for |
|---|---|---|
| First | commit `15e10cd` | the failed first attempt |
| Second | the fixes that became commit `f521cb0`, made step by step during these runs | normal updates, interruptions, faulty images |
| Third | `f521cb0` and the check before writing, not committed at the time (`job.py` sha1 8642ae96..., `board.py` 48d6a1d6..., `flashproc.py` 9c5f5604..., `spinel.py` d787f89a...) | "Check before writing", first Home Assistant run, first review. Committed as `54e7f40`; `2a89c08` added this note |
| Round 1 | first of the fix rounds after `2a89c08` (`job.py` 990c34fc..., `spinel.py` 84aee587...) | board runs, second review |
| Round 2 | second fix round (`job.py` b8eeb4c7..., `spinel.py` a05c64d3...) | board runs, third review |
| Round 3 | third fix round (`job.py` 71cb74dc..., `spinel.py` 1611ced9...) | board runs, fourth review, second Home Assistant run |

- The fix rounds were uncommitted work on top of `2a89c08` when they were tested. The code of round 3 is in commit `f327f53`; rounds 1
  and 2 have no commit of their own.
- Sections without a fix round in their title describe the older states. Their times for faulty firmware no longer hold.
- Images (`rcp.bin`, SHA-256). The faulty ones are made with the build option `RCP_TEST_FAULT`:

| Version | Octets | SHA-256 starts with | |
|---|---|---|---|
| 0.2.0-dev.a | 249,280 | ee187dfe6ee67d4a | good |
| 0.2.0-dev.b | 249,280 | d3a52c63ec3ba62f | good |
| 0.2.0-dev.f1 | 249,296 | 81dcc3ae68466ccf | aborts at every start |
| 0.2.0-dev.f2 | 249,312 | 7453ce13d3acc8f2 | hangs before the serial link starts |
| 0.2.0-dev.f3 | 249,328 | 8ee5712df2777db3 | answers, but an energy scan never ends |
| 0.2.0-dev.f4 | 249,360 | 294a8b54e0d83e82 | answers with another version than its image names |

- Other versions named below (`t`, `x`, `y` and a number) are copies of these with another version text.
- *Check* of a firmware: the exact version, the hardware address, 100 requests, an energy scan, and no restart by
  itself. The scan only receives. It does not show that the firmware can transmit or run a network.
- *Silent*: from the last answer before the loader session to the first answer after it.
- The slots were read back outside the update code, in the runs where the text says that an image was intact.

## Faults found on the first attempts

1. **No loader session was possible.** The port was opened with a read timeout of 0, and esptool waits for the greeting of
   its helper program (the stub) with the port's own timeout, so it gave up at once. The old firmware kept running. Now 3 s
   are allowed.
2. **Long reads were damaged at 921600 and 460800 baud**, so the tool fell back to 115200 and a probe took 34.1 s instead of
   6.7 s. esptool sets the port's timeout for every packet, pyserial then sets the line parameters again, and macOS
   changes the baud rate for a moment while data arrives. The timeout is now only stored. Read tests: 2 of 3 failed
   before, 8 of 8 passed after.
3. **A firmware just found dead was offered as the one to return to.** The return cost an outage of 33 s and was undone
   safely. Fixed, and the case repeated on the board.

`scripts/esptool_paced.py` had fault 2 as well: 5 of 5 reads of 1 MB at 921600 baud failed before the same change, 5 of 5
passed after it (about 14.3 s each, equal hashes).

## Normal updates (second state)

| Test | Result | Loader session | Check | Silent | Total |
|---|---|---|---|---|---|
| Rehearsal, first write of slot 1 | passed | 12.0 s | 5.8 s | 12.6 s | 17.9 s |
| First start from slot 1 (image already there, write skipped) | passed | 8.9 s | 5.8 s | 9.5 s | 14.8 s |
| Updates with real writes, slots in turn | 20 of 20, no fall back to a lower speed | 12.9 to 13.3 s | 5.8 s | 13.5 to 13.9 s | 18.8 to 19.1 s |
| Updates from 10 prepared states of `otadata` and slots | 10 of 10, right slot chosen | 12.4 to 13.3 s | about 5.8 s | 12.9 to 13.9 s | 18.2 to 19.1 s |
| Return to the previous firmware (b to a) | passed, and back again | 10.8 s | 5.8 s | 11.4 s | 16.7 s |

- A first loop with two images in turn is not counted: each slot already held its image, so nothing was written.
- The 10 states: `otadata` blank; one entry, in either sector; two valid entries, in either order; a newer entry without a
  checksum; a newer entry marked invalid; the selected slot damaged in the middle; the selected slot without a header;
  blank `otadata` with slot 0 damaged.
- Afterwards the boot loader and partition table were identical to the build files, and both slots passed the image check
  and the board's own MD5.
- Loader session of a rehearsal by speed, 3 of 3 each: 12.1 s at 921600, 19.0 to 19.1 s at 460800, 56.2 to 56.4 s at
  115200 baud.
- After a rehearsal, a return was refused without touching the board, as intended.

**Slot 0 against slot 1**, with the ACK self-test build (`0.2.0-ack`, 965333f6019108b5) on channel 26 for 40 s and a serial soak
of 60 s:

| | Slot 0 | Slot 1 |
|---|---|---|
| ACKs sent | 1,998 of 1,998 | 1,998 of 1,998 |
| Least slack before an ACK | 65 us | 65 us |
| Serial commands; lost, wrong or restarted | 63,359; 0 | 63,415; 0 |
| Latency, median and 99 % | 6.75 and 15.36 ms | 6.76 and 15.38 ms |

**Without pacing** (second state):

| What was not paced | Result |
|---|---|
| Everything, 4 runs (921600 twice, 460800, 115200) | the stub did not load ("Checksum error"); flash not touched |
| Firmware data in whole blocks, 921600 | 2 of 2 failed while writing |
| The same, 512 octets at once | 1 of 1 failed |
| The same, 320 octets at once | 1 of 1 passed |

The old firmware kept running each time. esptool's own block check caught this damage, so the tool's MD5 check never had to act.
It was tried separately with one bit changed in the slot after a good write: the check found it, and the tool wrote again at
460800 baud and passed.

## Interruptions by software (second state)

The tool runs as two processes: the main one, and a child that holds the loader session.

| Interruption | Runs | Without help | Next run |
|---|---|---|---|
| Stopped at each stage that good firmware reaches (`--stop-at`) | 16 | in the loader session: silent | all recovered |
| `kill -9` of the main process, after 1 to 18 s | 14 | the child resets the board, which answers within 2.6 s | all recovered |
| `kill -9` of the child | 9 | the main process resets the board and reports | nothing left to do |
| `kill -9` of both, 11 of them between 12.2 and 12.6 s, around the write to `otadata` | 18 | in the loader session: silent | all recovered |

- **If both die inside the loader session the board stays in the loader, silent, until the tool runs again.** That run resets
  it, and it answers after about 0.7 s. In the app this depends on the process being restarted.
- The recovery took 0.7 s when the old firmware had been kept and 6.0 s when the new one had to be checked.
- No kill produced a half-written `otadata` sector. A kill only cuts the link while the board stays powered, so this says
  nothing about a power failure. The entry without a checksum was prepared by hand.

## Faulty firmware (second state)

One run per row. *Outage* is from the last answer of the old firmware to its next one.

| New image | Noticed by | Install session | Check | Switch back | Outage |
|---|---|---|---|---|---|
| Crash, slot 0 to 1 | no answer | 13.3 s | 15.0 s | 7.0 s | 35.9 s |
| Hang, 0 to 1 | no answer | 13.2 s | 15.0 s | 7.0 s | 35.8 s |
| Hang, 1 to 0 | no answer | 13.2 s | 15.0 s | 7.0 s | 35.8 s |
| Radio, 0 to 1 | the scan did not end | 13.2 s | 2.8 s | 6.9 s | 23.5 s |
| Version, 0 to 1 | another version answered | 13.2 s | 0.6 s | 7.0 s | 21.3 s |

- The crash image really loops: about 44 restarts in 4 s. 15 s of the outage are the wait for a first answer; good
  firmware answered within about 0.6 s of its start.
- With the crash image, the tool or its child was also killed at nine points of the check, the switch and the switch back,
  once with the app's service doing the recovery. The old firmware was selected and answered in the end in 9 of 9.
- **Running firmware dead, good firmware in the other slot:** the tool tries the other slot first and writes the new image over
  the dead one. Arranged in several ways (dead in either slot, journal lost, new image faulty too, killed in between, a return
  instead of an update), the good firmware was kept every time. With both slots dead the update also succeeded.

These runs showed a gap: **a running firmware that answers but is faulty counted as good.** With the radio fault running, its
journal lost and a good image in the other slot, the update overwrote the good image.

## Check before writing (third state)

Before an update or a return, the running firmware now gets the same check as a new one, and once more after a reset if it fails.
If it fails twice and the other slot holds a valid image, that one is tried first.

**Cost.** Three updates with real writes, 921600 baud:

| Update | Check before writing | Loader session | Silent | Total |
|---|---|---|---|---|
| a to b | 5.25 s | 13.21 s | 13.8 s | 24.31 s |
| b to a | 5.25 s | 13.27 s | 13.8 s | 24.39 s |
| a to b | 5.25 s | 13.22 s | 13.8 s | 24.34 s |

The total is about 5.4 s longer than before. The silent time is unchanged, counted from the end of the first check.

**Faulty firmware running**, one run each. The first four began without the journal of earlier jobs:

| Running | Other slot | Result | Total |
|---|---|---|---|
| Radio fault | good | went to the good one and wrote the new image over the faulty one; good image unchanged by its hash | 39.8 s |
| Radio fault | hang | tried it, went back, wrote the new image over it | 57.0 s |
| Radio fault | no valid image | wrote the new image there | 24.5 s |
| Radio fault | hang, and the new image crashes | ends on the radio fault; nothing better was on the board | 74.1 s |
| the state after that | crash | the next update brought a good image | 56.2 s |
| Hang (repeated) | good | good image kept | 39.9 s |
| Hang (repeated) | dead too | updated; return refused | 56.5 s |

Two `kill -9` during the first check, one with a healthy and one with a faulty firmware running, left both slots as they were; the
next run reported "interrupted" after 0.7 s. A first attempt at both is not counted, because the script killed nothing.

Tests on the simulated board: 840 passed, 2 skipped, against 798 and 799 passed for the second state. The review did not repeat
the whole suite.

## In Home Assistant, first run (third state)

Home Assistant Core 2026.12.3 and Mosquitto 2.0.22 ran directly on the Mac, since Docker there could not start containers. The
Supervisor was simulated. A stand-in for the Zigbee app held the port and asked for the version every 0.5 s; it waited 5 s before
it opened the port again. Releases came from a directory, not from GitHub.

| Update through the card | Until the card is done | Zigbee app stopped until started again | Stand-in without answers |
|---|---|---|---|
| dev.a to t1, slot 1 | 31.9 s | 25.3 s | 30.9 s |
| t1 to t2, slot 0 | 31.7 s | 25.1 s | 30.7 s |
| before the version was ever read | 31.7 s | 24.7 s | 30.4 s |
| crash image, old firmware restored | not evaluated | 41.9 s | not evaluated |
| radio fault, old firmware restored | not evaluated | 29.3 s | not evaluated |

- The app's documentation says that Zigbee pauses for "about a minute". That is an estimate and stays one: these times contain no
  start of Ziggurat and no reconnect of ZHA.
- The device appeared with its 7 entities. The offers were right for five combinations of release and pre-release option. All
  five buttons did what the documentation says.
- Interruptions: the app killed while writing, and after the switch with a good and with a crashing image; ended by SIGTERM while
  writing; the broker away for 30 s, idle and during an update; Home Assistant restarted. All ended with the right firmware and
  the right text, the crashing image 29 s after the restart.
- Of three install requests within about 0.3 s, one job ran. The other two and four button presses during it were ignored.
- The app image was built, and started its service in a build step, without a board. It never ran as a container.
- The full hardware address is announced to the broker as part of the device's identifier if the board was read before the first
  announcement. No topic name, state message or log contained it.

## First review: findings F1 to F9

The third state was reviewed by reading and with the simulated board, not on the real one. The report on the check before writing
called the gap closed and found the good image intact in every case it arranged on the board. The review disagreed: the arranged
cases held, but others lost the only firmware that passed the check. In its simulation the tool was killed at 429 points over four
combinations of faulty firmware, followed by a recovery and another faulty image. With the journal kept, no good firmware was lost;
with the journal deleted, it was lost in 70 of the 429.

All nine were fixed in round 1. "Reviewer" means the second review, with its own simulations; it did not look at F8.

| | Finding | Fixed | Host test | Reviewer | Board |
|---|---|---|---|---|---|
| F1 | A silent running firmware was not reset and asked again, so a good one that hung once could be overwritten | yes: silent only after two silences that follow a reset | yes | yes | yes, 2 of 2 |
| F2 | A connection that broke while the other slot was checked counted as a failed check | yes: no verdict, nothing written, check made up for later | yes | yes | no |
| F3 | A connection that broke during the first version read counted as silence | yes: no longer silence; the job ends and nothing is written | yes | yes | no |
| F4 | The other slot got one check, the running one two | yes: two, the second after a reset | yes | yes | round 2, in a return only: one injected failure, good firmware kept |
| F5 | Wrong text if the session after a change to the other slot failed | yes | yes | yes | no |
| F6 | "The board does not answer" although it worked again | yes, for the case found. Other ways to this text: S2, T4 | yes | yes | the first F1 case ended with the right text |
| F7 | With equal version texts, a failed switch back could be reported as done | yes: only a successful session counts | yes | yes | no |
| F8 | The release check accepted a build with a test fault | yes | none; see below | not looked at | needs none |
| F9 | The check had no limit for its whole length | yes: 15 s, since round 2 30 s | yes | yes | round 2: stopped after 30.4 and 30.7 s |

**F8.** `check_sdkconfig` was called directly: it refused 4 of 4 fault builds and accepted 2 of 2 good ones. The way through the
environment was real: with `SDKCONFIG_DEFAULTS` set to a list with the crash fault, a configuration run had the fault set. With the line
that `release-build.sh` now has, it did not. A whole release build was not made with the change, and the release scripts have no tests.

Four other points that were open are closed too:

| Point | Now | Checked |
|---|---|---|
| A rehearsal could overwrite the only good firmware | refused if the running firmware fails and the other slot holds a valid image | host tests; board, round 1: refused after 16.2 s, both slots unchanged |
| Two copies of the tool with the same data directory | the second is refused | host tests; reviewer, with real processes; board, round 1: 6 of 6 refused during an update; Home Assistant: 3 of 3 |
| An install before the version was read could put an older release on the board | refused in the app. The command line still installs any valid image | host tests; Home Assistant |
| A missing board was reported only after a button press | reported by itself | host tests; Home Assistant |

## Fix rounds and further reviews (after `2a89c08`)

Every round was followed by a review with simulations only, no board.

| Round | Found by the review after it | State |
|---|---|---|
| 1 | R1: a return gave up the good firmware after one failed check | fixed in round 2; host tests, reviewer, board |
| | R2: about 14 times slower than measured, a healthy firmware counted as faulty and a good one could be overwritten | fixed in round 2; host tests, reviewer; board: nothing written |
| | R3, R4, R7: untrue texts. R5: after SIGTERM, one failure brought a faulty firmware back | fixed in round 2; host tests, reviewer |
| | R6: with a firmware that needs one more reset, one more failure lost it, in 54 of 19,240 simulated cases | fixed in round 2; host tests, reviewer |
| 2 | S1: replies later than 2 s counted as failures; good firmware lost in 24 of 24 runs with 2.1 to 8 s | fixed in round 3; host tests, reviewer (0 of 24); board: nothing written |
| | S2: after SIGTERM, one failure gave "The board does not answer" in 112 of 162 cases | fixed in round 3; host tests, reviewer (0 of 162) |
| | S3: a new firmware that crashes now and then was accepted more often than before | partly fixed in round 3, see T2 and T3; host only |
| | S4: text without the change of firmware. S5: a wrong device path took 45.7 s | fixed in round 3; host tests; S5 now 0.09 s on the Mac |
| 3 | T1 to T6 | [open](#still-open) |

What holds now: a firmware counts as faulty after two failed checks, the second after a reset. A broken connection, a busy port and
answers that are too slow are no verdict, and no slot is written because of them. A new firmware that reports a crash is given up after
one check if the old one had passed.

**The reports of the fix rounds claimed more than the reviews confirmed.** Round 1 reported no lost cell; the review found the 54
cases of R6 and the loss of R2. Round 2 reported no untrue text; the review found S2, and counted about 15,600 disturbed cases where
the report had 29,880. Round 3 reported the crash rule as done; the review found that it misses a crash while a request is waiting.

### On the board

One run per row unless a number is given. All sessions ran at 921600 baud.

| Round | Case | Result | Total |
|---|---|---|---|
| 1 | update with a real write | 3 of 3; loader session 12.7 to 13.1 s, silent 13.2 to 13.7 s | 23.8 to 24.2 s |
| 1 | good firmware silent in the loader, journal empty, radio fault in the other slot, new image crashes (F1) | good firmware kept and restored | 46.4 s |
| 1 | the same with a good new image | updated, good firmware kept | 29.6 s |
| 1 | radio fault running, other slot good | good firmware kept, faulty one overwritten | 41.3 s |
| 1 | hang running, other slot good | good firmware kept | 70.9 s (third state: 39.9 s) |
| 1 | both slots dead | updated; return refused | 117 s (third state: 56.5 s) |
| 2 | radio fault running, return, one lost request injected into the check of the good firmware (R1) | returned to the good firmware | 27.5 s |
| 2 | every request 0.35 s late, install (R2) | "answers came too slowly", slots and `otadata` unchanged | 61.9 s |
| 3 | every reply 2.5 s late, install (S1) | the same text, both slots unchanged | 72 s |
| 3 | every reply 8 s late, install (S1) | the same | 98 s |
| 3 | new image with the radio fault | old firmware restored, outage about 51 s (second state: 23.5 s) | 56.7 s |
| 3 | new image that crashes | old firmware restored, outage about 65 s (second state: 35.9 s) | 70.6 s |
| 3 | return | 2 of 2 | 21.8 and 21.9 s |

- The longer times are the price of asking and checking twice. A healthy update is not slower.
- **Not counted as writes:** one update in round 2 and two in round 3 (19.4 to 19.6 s). The reports call them real writes, but the slot
  already held the image and the log shows a write step of 0.00 s. In round 3 the writes were made with the two faulty images and in Home
  Assistant.
- Both dead first took 132 s; one needless repeat was then removed. The other cases of round 1 in this table ran before that change.
- The cases of round 3, except the second update and return, ran before a last change of `job.py`: one more question after a switch back.
- The crash image was only silent, so the rule for a reported crash was not used on the board. No image here crashes and still answers.
- In round 1, one script was started while another still ran. It was stopped and its cases were repeated.

### On the simulated board

Tests of the project: 908 passed after round 1, 978 after round 2, 1,040 after round 3, each with 2 skipped. The last figure is the sum of
three parts, not one run. No review repeated the whole suite.

The last review, on the code of round 3:

| Simulation | Cases | Only good firmware overwritten |
|---|---|---|
| states of running firmware, other slot, job, journal and new image | 300 | 0 |
| the same with one disturbance at every question | 18,212 | 0 |
| kill or SIGTERM at every point, 8 combinations of faults | 8,644 | 0 |
| kill, then one failure in the recovery (every second point) | 5,424 | 0 |
| flash sessions that fail, in 11 ways | 5,610 | 0 |
| port error and one failure | 1,092 | 0 |
| random sequences | 4,471 | 0 |
| the real serial code on a simulated line, some states only | 150 | 0, but T1 |
| the same code with every reply 2.1 to 8 s late | 24 | 0 |
| the same code with single replies 2.5 s late | 540 | 0 |

A kill is modelled here. The real processes were killed on the board in the second and third state, and in Home Assistant with round 3.

## In Home Assistant, second run (round 3)

The same arrangement as in the first run, with the code of commit `f327f53` (equal checksums at the start and the end).

| Update through the card | Until the card is done | Zigbee app stopped until started again | Stand-in without answers |
|---|---|---|---|
| dev.a to t1, slot 1 | 31.4 s | 25.3 s | 30.8 s |
| t1 to t2, slot 0 | 31.7 s | 25.3 s | 30.9 s |
| t2 to y1, slot 1 | 31.7 s | 25.4 s | 30.6 s |
| y2 to y3, version not read before | 30.3 s | 24.0 s | 29.4 s |
| crash image, old firmware restored | 78.7 s | 72.3 s (first run: 41.9 s) | 77.5 s |
| radio fault, old firmware restored | 65.2 s | 58.7 s (first run: 29.3 s) | not evaluated |

- The 7 entities were as before. Return took 28.9 s, the connection test 17.2 s, reading the version 7.3 s. A rehearsal took 25.9 s, 5 s
  longer than before, because the running firmware is now checked first.
- `kill -9` of the service, 3 of 3 with the right firmware and text: while writing (7.1 s after the restart), after the switch with a good
  image (12.3 s) and with a crashing one (59.2 s; first run: 29 s).
- With the version not read, an older and an equal release were refused in about 7 s without a flash session, and a newer one was installed.
- A second service, `info` and `return` during an update were refused, 3 of 3. The update finished.
- A missing board was reported about 0.5 s after the start of the service.
- Of three install requests at once, one job ran. Six further commands were ignored. An install sent during the job got an HTTP error 500
  from Home Assistant, which was not looked into.
- **The cable was pulled by accident for about 11 s,** 4 s into the loader session of a return, before the switch. The card said "Not
  changed: the board could not be switched to update mode. The old firmware is running." That was true, and Zigbee was started again. The
  same return passed afterwards.
- SIGTERM, the loss of the broker and a restart of Home Assistant were not repeated.

## On the Home Assistant host (release 0.2.0-rc.1)

One run of each step, on the gateway of a network in use: Raspberry Pi 5, Home Assistant OS 18.5, Supervisor 2026.12.4, Home Assistant
2026.12.3, Ziggurat 0.5.1, ZHA with a mains plug and a battery sensor. The board is addressed by its `/dev/serial/by-id` name. The app is
version 0.1.0 at commit `f327f53`, installed from this repository; the release was built and published by the release workflow from the
same commit. Times are from the app's log (1 s steps) and from states polled every 0.5 to 1.5 s.

| Step | Result | Time |
|---|---|---|
| Add the repository, install the app | the image was built on the host | 41 s |
| Start | connected to the broker, entities present, Ziggurat not touched | 1 s |
| Read version from board | "The board runs firmware 0.1.0" | 16 s until the text; Ziggurat stopped for about 6 s |
| Check for new firmware | 0.2.0-rc.1 offered on the card, with the summary from the tag | - |
| Install from the card | "Updated to 0.2.0-rc.1", card shows 0.2.0-rc.1 installed | 54 s until the text; Ziggurat not running for about 29 s |

- The steps of the install, from the app's log: stop Ziggurat 4 s, into the loader 5 s, loader session until the write 7 s, write 4 s,
  switch 1 s, check 6 s, then 26 s from the start of Ziggurat to the final text. The card showed 14 to 95 % on the way.
- After the update the coordinator and the plug were seen by ZHA within 30 s of Ziggurat's start. The battery sensor stayed available;
  it had not reported again when the states were read.
- The first check, 39 s after the release was published, found nothing. The second, 35 s later, found it. Probably the answer of the
  GitHub API was still cached. Not looked into.
- While the app had Ziggurat stopped, the Supervisor gave its state as "error". Ziggurat started normally afterwards.
- The hint to switch on Watchdog stayed in the status text after Watchdog was switched on. The app was not restarted in between.
- Not done here: rehearsal, return, connection test, a second update, a faulty image, any interruption, a restart of the host.

## Still open

Findings of the last review, in simulation or by reading. None overwrites a good firmware.

| | Finding | Effect |
|---|---|---|
| T1 | The running firmware answers its version and then never the hardware address. This counts as a broken connection, at every try. New in round 3; the code of round 2 repaired 6 of 6 such cases | install, return, rehearsal and reading all end without a change. **A good firmware in the other slot stays unused, and only flashing by cable helps.** Unlikely: a new firmware with this fault fails its own check |
| T2 | A crash while a request is waiting is taken for a lost request | the new firmware gets a second check and is accepted if it passes. The app's documentation and changelog say that it is given up at once |
| T3 | The firmware reports a brownout with the same status as a fault, and that counts as a crash | a weak cable or USB port can make the tool give up a good new firmware after one check and ask for a report |
| T4 | "The board does not answer" after a port error and silence, although it works | wrong text, in 14 of 4,471 random sequences (the round 3 report: 5 of 2,081) |
| T5 | A connection that breaks twice, or two slow checks, after a rehearsal is blamed on the old firmware | wrong text |
| T6 | The longest texts exceed 255 characters | the end of the advice is cut |

Known limits:

- **Two false failures in a row still condemn a firmware.** If something other than slowness or a broken connection disturbs every check,
  for instance a cable that loses requests, a good firmware can be overwritten.
- Replies later than 15 s still count as silence. This was not tested.
- While the running firmware is too slow, every install is refused. A return is allowed; it switches and leaves the check open.
- The lock covers one data directory. Two copies with different directories are kept apart only while one has the port open.

From the runs in Home Assistant:

- The app's documentation says that Zigbee pauses for "about a minute". With the crash image it was 72 s, without a start of Ziggurat.
- After a kill with a crashing image, the entities are unavailable for almost a minute.
- If the board was changed with another data directory, a return stops Zigbee for 16 s before it says that there is nothing to return to.
- With a missing board, a button press replaces the hint to check the option "Gateway board" by "The board does not answer".
- Home Assistant orders some version texts differently from the app: from `0.2.0-dev.a` to `0.2.0-rc.1` it shows no update (first run).
- After the broker returns, the entities can stay unavailable for up to about a minute (first run).

## Not tested

- **On the Home Assistant host, everything but one reading and one update:** every other button, a faulty image, any interruption,
  recovery after a restart of the host, and the app's 180 s limit for stopping.
- **Losing power**, at any stage, and so a write to `otadata` that really tears.
- **Pulling the cable** as a test: during a write, during the switch or during a check. The one accident hit a session before the switch.
- A computer that is really slow or loaded. Slowness was simulated, or added to the replies of the board.
- Ziggurat and ZHA around an update, beyond the one run on the host. Battery devices were not watched.
- Downloads from GitHub, beyond that one release.
- On the board: the version fault as the running firmware, a new firmware that reports a crash, and SIGTERM or a lost port during a
  check. These have simulated tests only.
- On the card: the texts for answers that are too slow and for a broken connection.
- The series of interruptions with the code of the fix rounds. It belongs to the second and third state. Since then there were two kills
  in the loader session (the F1 cases of round 1) and three of the service in Home Assistant.
- A whole release build with the new check for test faults.
- The radio and version faults were installed from slot 0 to slot 1 only.
- More than one board. All runs used the same one, and most faulty cases ran once.

## Reproduce

```
. scripts/env.sh
. .venv/bin/activate
idf.py -C firmware/rcp -B $PWD/build/fw-a/build -DSDKCONFIG=$PWD/build/fw-a/sdkconfig -DPROJECT_VER=0.2.0-dev.a build
cd host/gateway_firmware
python -m gateway_firmware probe    --port $ESPPORT --data <dir>
python -m gateway_firmware rehearse --port $ESPPORT --data <dir> --file ../../build/fw-a/build/rcp.bin
python -m gateway_firmware update   --port $ESPPORT --data <dir> --file ../../build/fw-a/build/rcp.bin
python -m gateway_firmware update   --port $ESPPORT --data <dir> --file <image> --stop-at verifying   # interrupt
python -m gateway_firmware info     --port $ESPPORT --data <dir>                                      # recover
```

Faulty images need one of `CONFIG_RCP_TEST_FAULT_CRASH`, `_HANG`, `_RADIO` or `_VERSION`: use them on a spare board only. The scripts
that timed and killed the tool were one-off, and the logs are not in the repository. The data directory holds the board's full
hardware address: do not publish it.
