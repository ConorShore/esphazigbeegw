# M10: the firmware update tool on a real board (2026-12-26)

## Summary

- `host/gateway_firmware` updated a spare board through the ROM loader, first as a command line tool and then as the app
  behind the update card of a real Home Assistant. **Everything was run from a Mac. Nothing has run on the Home Assistant
  host yet** (Linux, driver `cdc_acm`), **no cable was pulled and no power was lost.**
- As first written the tool could not enter update mode on the board at all. Two faults in the serial code had to be fixed,
  which the simulated loader of the tests had hidden.
- After that, 20 of 20 updates with real writes succeeded at 921600 baud, in 18.8 to 19.1 s each. A check of the running
  firmware was added later; with it 3 of 3 took 24.3 to 24.4 s.
- 57 of 57 interruptions by software (the process stopped or killed) were recovered. If both processes of the tool die inside
  the loader session, the board stays silent until the tool runs again.
- Four deliberately faulty images were each noticed and replaced by the old firmware without help, 21 to 36 s after the old
  firmware's last answer.
- Through the update card, Zigbee was stopped for 24.7 to 25.3 s in three updates. What ran in its place was a stand-in, not
  Ziggurat, so the time until real devices work again is not known.
- **Open: the tool can still overwrite the only working firmware on the board.** A review found three ways, and a fourth
  that needs one failed check at the wrong moment. All were reproduced with the simulated board only, and all need a
  faulty or silent firmware on the board to begin with ([below](#open-findings-of-the-review)).

## Setup

- Spare Waveshare ESP32-S3-LCD-1.28 (hardware address ending in 3e00) on a USB port of a Mac: macOS 27 on Apple silicon,
  Python 3.14.6, esptool 5.7.0, pyserial 3.5, firmware built with ESP-IDF v6.1.1. The Mac loses serial data in long
  writes ([DEVELOPMENT, section 14](../DEVELOPMENT.md#14-known-pitfalls)), so the tool paces what it sends.
- The tool changed during the work. Three states are told apart here:

| State | Source | Used for |
|---|---|---|
| First | commit `15e10cd` | the failed first attempt |
| Second | the fixes that became commit `f521cb0`, made step by step during these runs | normal updates, interruptions, faulty images |
| Third | `f521cb0` and the check before writing, not committed at the time (`job.py` sha1 8642ae96..., `board.py` 48d6a1d6..., `flashproc.py` 9c5f5604..., `spinel.py` d787f89a...) | "Check before writing", Home Assistant, review |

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

## In Home Assistant (third state)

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

## Open findings of the review

After these runs the third state was reviewed by reading and with the simulated board, not on the real one. The report on the
check before writing calls the gap closed and found the good image intact in every case it arranged on the board. **The
review disagrees**: the arranged cases hold, but others lose the only firmware that passes the check. All of this is open.

| | Finding | What it needs |
|---|---|---|
| F1 | A **silent** running firmware is not reset and asked again. A good one that hung once can be overwritten in favour of a faulty one | the other slot answers but fails the check. No working firmware is left if the new image is faulty too |
| F2 | A connection that breaks while the **other** slot is being checked counts as a failed check, and that slot is overwritten | running firmware faulty, other slot good. As in F1, nothing that works is left if the new image is faulty too |
| F3 | A connection that breaks during the first version read counts as silence, which leads to F1. This contradicts the statement in the report that a port error before writing is no verdict; that holds only from the check on | as F1 |
| F4 | The other slot gets one check, the running one two. One passing disturbance condemns the only good firmware | as F2 |
| F5 | After a change to the other slot, a failure of the next session is reported as "Nothing was changed" or "The old firmware is running" | wrong text |
| F6 | "The board does not answer" although it works again after the reset | wrong text |
| F7 | If two images have the same version text, a switch back that failed can be reported as done | development builds only |
| F8 | The release check accepts a build with a test fault set. It accepted all four | someone must set the fault. The release script also does not clear `SDKCONFIG_DEFAULTS` from the environment, which could do it unnoticed (by reading, no build tried) |
| F9 | The check has no limit for its whole length. A simulated firmware that took 1.9 s per answer passed after 223 s | can delay a switch back |

In the simulation the tool was killed at 429 points over four combinations of faulty firmware, followed by a recovery and
another faulty image. With the journal kept, no good firmware was lost. With the journal deleted, it was lost in 70 of the 429.
The simulation leaves the chip in the loader after a kill; on the board that happened only when both processes died.

Also open, from the runs:

- A rehearsal still overwrites the other slot even if the running firmware is faulty and the other one good.
- Two copies of the tool with the same data directory are not kept apart. One took up the journal of an update that was still
  running; the update finished correctly.
- In Home Assistant, a missing board is reported only after a button is pressed.
- An install before the version was ever read can put an older release over a newer firmware.
- Home Assistant orders some version texts differently from the app: from `0.2.0-dev.a` to `0.2.0-rc.1` it shows no update.
- After the broker returns, the entities can stay unavailable for up to about a minute.

## Not tested

- **The Home Assistant host:** Linux with `cdc_acm`, loader entry and reset there, a real Supervisor, the app as a container with
  USB access, and its 180 s limit for stopping.
- **Pulling the cable and losing power**, at any stage, and so a write to `otadata` that really tears.
- Ziggurat and ZHA around an update, and any paired device.
- Downloads from GitHub. No release has been published.
- On the board: the version fault as the running firmware, a return from a faulty firmware that still answers, and SIGTERM or a lost
  port during the check before writing. These have simulated tests only.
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
