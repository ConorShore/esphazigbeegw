# Roadmap

Goals for after the proof of concept, each with a first plan. Nothing here had been started on 2026-12-26; goals 5 and 6 have been since, and
goal 8 was added and started the day after, and goals 9 to 12 were added then. The plans are starting points,
not designs: most begin with a question that has to be answered before any code is written. Statements marked **to find out** have not been
checked.

What exists today: [Status and known limits](STATUS.md). How the project got here: [PLAN.md](PLAN.md).

| # | Goal | First step |
|---|---|---|
| 1 | [A blank board is flashed from Home Assistant](#1-a-blank-board-is-flashed-from-home-assistant) | Built, and done on a real erased board from a Mac: [M19](measurements/M19-new-board.md). Not reached: the same from Home Assistant |
| 2 | [ZHA without the Ziggurat app](#2-zha-without-the-ziggurat-app) | [Research note](research/11-zha-without-ziggurat.md) written. Next: a decision about route A, and a test whether Ziggurat fits on the chip |
| 3 | [Other boards and other chips](#3-other-boards-and-other-chips) | The firmware runs on a generic board, the ESP32-S3-DevKit N16R8: [what a board needs](HOME-ASSISTANT.md#supported-boards-and-minimum-requirements). [Research note](research/12-other-esp32-boards-and-chips.md) on other boards and chips written. Open: a Zigbee device and Home Assistant with one, and a board with another USB bridge |
| 4 | [MISRA and coding rules](#4-misra-and-coding-rules) | Measure how far the code is from the rules today |
| 5 | [Static analysis](#5-static-analysis) | In the pipeline since 2026-12-27, and a new finding fails its check: [M11](measurements/M11-static-analysis.md). Open: whether that check is required for a merge |
| 6 | [Security fuzzing](#6-security-fuzzing) | Reached on 2026-12-29: eight C targets and the update app, short on every pull request that touches them and an hour each night: [M12](measurements/M12-fuzzing.md). Open: a green run by the schedule |
| 7 | [A gateway over Wi-Fi](#7-a-gateway-over-wi-fi) | From the original plan; needs a second chip |
| 8 | [All compiler warnings on, none left](#8-all-compiler-warnings-on-none-left) | Reached on 2026-12-28, with the last two places in the radio loop measured on a board: [M13](measurements/M13-compiler-warnings.md#result-after-the-fixes) |
| 9 | [Updates of everything the project pins](#9-updates-of-everything-the-project-pins) | Built: [who raises what](DEVELOPMENT.md#updates-of-what-the-project-pins). Three kinds have had a real update. Open: one of each other kind |
| 10 | [A bill of materials with every build](#10-a-bill-of-materials-with-every-build) | In every build since 2026-12-27, and in releases since 0.2.0: [how](DEVELOPMENT.md#bills-of-materials). Signed together with the release since the pre-release 0.3.0-rc.1. Open: a full release with that |
| 11 | [Known vulnerabilities in what the project uses](#11-known-vulnerabilities-in-what-the-project-uses) | Watched daily since 2026-12-27, and the [first findings](VULNERABILITIES.md#the-first-findings) are dealt with. The lists of the latest release are searched too. Open: whether a finding becomes an issue or an alert |
| 12 | [Secure boot and flash encryption](#12-secure-boot-and-flash-encryption) | The update app checks a signature before it writes: shown on a board from the command line with the first signed pre-release, 0.3.0-rc.1: [M20](measurements/M20-first-signed-release.md). No fuse is burned for that. Open: the same through Home Assistant, a full signed release, and all other steps |

A possible order is at the [end](#a-possible-order).

## 1. A blank board is flashed from Home Assistant

**Goal.** Plug a new ESP32-S3 board into the Home Assistant machine, press a button, and have a working gateway. No toolchain, no second
computer.

**Today (2026-12-29).** Every release has a factory package that plain `esptool` writes from a computer
([guide](HOME-ASSISTANT.md#over-a-cable-from-a-computer)). Since version 0.1.4 the update app has the job "Install on a new board", which does the same over the
cable to the Home Assistant machine: [how it works](DEVELOPMENT.md#a-new-board), [how it is used](../host/gateway_firmware/DOCS.md#a-new-board). **The goal is not
reached.** What has run where:

| | Real board | Simulated board |
|---|---|---|
| Command line on a Mac | Yes: an erased ESP32-S3-DevKit N16R8 became a gateway with release 0.2.0, three times, and after installations that were cut off ([M19](measurements/M19-new-board.md)) | Yes |
| The app's service with its buttons, the download and the question to the Supervisor | **No** | Yes, and up to the loader in a real Home Assistant without a board |
| Linux, the app's container, Home Assistant OS | **No** | The tests run on Linux |

**What was decided.**

- **Offered in two steps.** Somebody with access to the app's configuration chooses the board there, because the chip cannot say which board it sits on. Only
  then there is a button. A choice alone never starts anything, so a restart of the app cannot erase a board.
- **A board that answers is never erased,** as a gateway or as another radio of this kind. The first plan would have allowed that after a confirmation; the cable is left
  for it.
- **An empty flash is written without another question. Any other needs a second button** that names the board, for 10 minutes and for these contents. Many new boards come with a
  demonstration program, so this will be the usual case.
- **Never on a device that another program holds,** or that the running Zigbee app is set to. The job stops nothing.
- **The chip must be that of the chosen board,** an ESP32-S3 with 16 MB of flash, without secure boot or flash encryption. The ESP32-DevKitC-V4 cannot be chosen, because
  releases do not contain it.
- The rules for updates are as before: the new writer is a module and a process of its own.

**What is left.**

1. An erased board on a Home Assistant OS machine, installed with the button. This is what the goal asks for.
2. The guide's step 1 shortened to one paragraph, once that has worked.
3. For confidence, not for the goal: a board with foreign firmware, the power cut during the writing, and a Waveshare ESP32-S3-LCD-1.28.

**To find out.**

- Does the loader entry through DTR and RTS work on a board whose flash is empty, on Linux? On a Mac it did, 8 times out of 8.
- How long does it take on a Home Assistant machine? On a Mac an empty board took 82.6 s, more than half of it to find out that it is empty. The limit is 20 minutes.
- Does the chip's ROM refuse a boot loader whose first sector was written only in part? With a blank first sector it starts nothing, as the tests assume.
- Does the app's container show the USB bridge's identification, so that another kind of stick is refused before it is touched?
- Would a web page that flashes from the browser (Web Serial, as ESP Web Tools does) be a useful second route for people without Home
  Assistant OS? On macOS the serial corruption described in [research/08](research/08-ch343-macos-corruption.md) may defeat it.

**Done when** a board erased with `esptool erase-flash` becomes a working gateway from Home Assistant alone, and the guide's step 1 is one
paragraph.

## 2. ZHA without the Ziggurat app

**Goal.** The board is selected in ZHA like a ConBee or any other coordinator stick: one serial port, nothing else to install.

**Why it is hard.** A ConBee runs the Zigbee stack inside the stick and talks to ZHA in a protocol of its own. This board is only a radio:
the stack runs on the host, in Ziggurat. To drop the host part, a complete Zigbee coordinator stack has to run on the ESP32-S3, next to a
software radio that already uses one core entirely and much of the other. [PLAN.md](PLAN.md) rejected this for the proof of concept for
that reason.

**Research note (2026-12-30): [ZHA without Ziggurat](research/11-zha-without-ziggurat.md).** Not possible today. It looks possible only with the whole Zigbee stack inside the ESP32-S3, and
whether that fits next to the software radio has to be tested. The best way is route B, because ZHA already accepts a radio with Ziggurat
inside; type and speed would still be entered by hand. Memory is the main doubt: Ziggurat was measured at up to 62.3 KB of heap, before a later
reduction. Its task needs a stack of 16 KiB, and it is not known whether the figure includes it. This firmware has 77 KB free. The note recommends route A first, because it is certain, then a test of memory and of the time on core 0
before anything of route B is written, with route C as the fallback and route D dropped. By its author's figures the stack of route C needs less memory, so if B fails only on memory, C gets its own
test before the goal is closed with route A.

**Routes, cheapest first.**

| Route | What it is | What speaks for it | What speaks against it |
|---|---|---|---|
| A. One app instead of two | Ship Ziggurat inside this project's app, configured for the board | No firmware change. The user installs one app and adds ZHA | Ziggurat is still there, only hidden. ZHA is still set up by hand with a `ws://` address |
| B. Ziggurat on the chip | ZHA's radio type "Ziggurat" with a serial port expects the stack inside the firmware | ZHA support exists already, with type and speed entered by hand. One protocol on both sides | It can be built for the ESP32-S3: an open upstream pull request does so, as a router with a separate radio chip. A coordinator on the radio's own chip does not exist. **Needs an experiment:** memory (experiment 1 of the note) and processor time (experiment 2) |
| C. Another stack on the chip | For example `open-znp`, which consumes Spinel frames and looks like a Texas Instruments stick to ZHA | ZHA and Zigbee2MQTT both know that protocol | A second code base to port and keep. Memory looks easier than in B, by the author's figures and untested: 24 to 48 KB of heap for 30 to 60 devices, 64 KiB for a whole firmware for 128. The same question about time (experiment 2). It writes flash, which makes this radio deaf (experiment 8), and it is only weeks old |
| D. Emulate the ConBee protocol | Write a coordinator that speaks deCONZ's serial protocol | Matches the wish literally | Needs a stack behind it. Parts could be taken over, the serial side would be ours. The most work for the least gain |

**First plan.**

1. Measure what is free on the chip today: processor time on core 0 under traffic, RAM, flash. The timing margins in
   [M4b](measurements/M4b-rcp-on-air.md) are the starting point. **RAM and flash are known, the time on core 0 is not** (experiment 2 of the note).
2. Done, in the note above. Read Ziggurat's source for its embedded targets and requirements (route B), and `open-znp`'s (route C). Write the result down as a
   research note, as for the earlier decisions.
3. Decide between B and C. The note recommends route A first, whatever the experiments show, because it is worth having on its own. If neither B nor C fits, the
   goal ends with route A.

**Also affected:** the firmware update app stops Ziggurat to get the serial port. Without Ziggurat it has to make ZHA release the port
instead. Which interface and which permission it would need for that was not examined.

**To decide** ([note, section 9](research/11-zha-without-ziggurat.md#9-to-decide)).

- Start route A now, wait for the memory test, or do both side by side?
- If route A: does the server become part of the update app, or a second app in this repository?
- Are experiments 1 and 2 worth a Rust toolchain for the ESP32-S3 on a scratch branch? Without them the goal ends with route A.
- After experiments 1 and 2: is a stated limit on the number of devices acceptable?

**Done when** a new user adds the gateway in ZHA by choosing a serial port, or the research note says why that is not possible and route A
is in place.

## 3. Other boards and other chips

**Goal.** Know which hardware can run this, and support what can.

**Today.** The Waveshare ESP32-S3-LCD-1.28 is the board tested with Home Assistant, and the release files and the update app carry its name.
The same files run unchanged on two boards of the type ESP32-S3-DevKit N16R8. The
[minimum requirements](HOME-ASSISTANT.md#supported-boards-and-minimum-requirements) are written down.

**Research note (2026-12-30): [Other ESP32 boards and chips](research/12-other-esp32-boards-and-chips.md).** A board with an ESP32-S3, 16 MB of quad flash, a USB bridge on GPIO43 and GPIO44 and the usual reset
circuit should run the released files unchanged; two types have. The original ESP32 is the only other chip on which the method has been shown to work. None of
the ESP32-S2, C2, C3 and C61 is a good next target, and chips with a real 802.15.4 radio should use that. The note recommends another USB bridge first
(a CP2102N on an ESP32-S3-DevKitC-1), then finishing the original ESP32, and no port to another chip.

**Other ESP32-S3 boards.** A small step, as far as it has been taken: nothing had to change for boards with the same flash size and the same
kind of bridge. What differs between boards:

- the serial route: a USB-UART bridge on UART0 as here, another bridge chip, or the S3's own USB port. The firmware uses UART0; the
  native USB port would need a second transport;
- how reset and boot mode are reached from the host, which the update app depends on;
- flash size. The image and the update app are made for 16 MB; the partition table itself ends at about 6.1 MB. PSRAM is not used, but a
  board without it has not been tried;
- the antenna and the RF path, so every radio measurement has to be repeated per board.

**Other chips.** Three groups:

| Group | Examples | Expectation |
|---|---|---|
| Wi-Fi chips with the sample-capture hardware the radio driver uses | The driver's own chip table lists more than the S3 ([research/01](research/01-esp-sdr.md)) | Answered per chip in [the note](research/12-other-esp32-boards-and-chips.md#3-other-chips): capture rates, the transmit path, memory. By calculation today's design does not fit on a single core at 160 MHz or less. At 240 MHz (ESP32-S2) it **needs an experiment**: test 1 of the note. The firmware gives one of the S3's two cores to the radio loop alone |
| Chips with a real 802.15.4 radio | ESP32-C5, C6, H2, H21, H4, S31 | They do not need this project's radio. Espressif offers its own RCP firmware for them, as an example to build (H21 and H4 only as a preview), and Ziggurat has firmware for the ESP32-C6 that ZHA uses directly over the serial port. The note recommends a sentence in the documentation; the update app would be a separate decision |
| The original ESP32 | ESP32-WROOM-32E | It has the capture hardware after all: see the table below |

**Chips tried so far.**

| Chip | Board | State | Reason |
|---|---|---|---|
| ESP32-S3 | Waveshare ESP32-S3-LCD-1.28 | Works | The board tested with Home Assistant |
| ESP32-S3 (revision v0.2) | ESP32-S3-DevKit N16R8 (two boards), 16 MB flash, 8 MB PSRAM, CH343-family bridge | Released firmware runs unchanged on the bench | Updated with the command line tool without pressing a button; 20 of 20 frames each way between the two ([M18](measurements/M18-release-0.2.0.md)); the timing of acknowledgements was measured on one ([M13](measurements/M13-compiler-warnings.md#on-a-board-2026-12-28)). Not tested: a Zigbee device, a Home Assistant machine, an update from the card, range |
| ESP32 (ESP32-D0WD-V3) | ESP32-DevKitC-V4, ESP32-WROOM-32E | Gateway firmware runs on the bench; one device paired through Zigbee2MQTT | Continuous capture works with two 32 KiB memory halves in place of the S3's three banks. A playback engine answers where the S3's layout predicts it, but no vendor code uses it, and nothing it plays was received by a second board, nor in a loop on the chip itself, although the transmit chain works. It sends frames another way: the processor steps the vendor's tone generator once per chip, and acknowledgements start 192 us after the frame end. The receive loop needs 87 % of its time budget and falls behind; 68 % with a cheaper demodulator setting. The radio driver is S3 only, so this chip needs its own. 4 MB flash needs its own partition table and release file. [Research](research/09-esp32-wroom-32e.md), [measurements](measurements/M15-esp32-bringup.md), [the RCP firmware on it](measurements/M16-esp32-rcp.md), [design and open decisions](research/10-esp32-port-design.md) |
| ESP32-S2 | – | Not tried, doubtful | One core at 240 MHz has to do everything, and a finished acknowledgement does not fit in its capture memory at the rate used today. Capture without gaps and transmit on air are not shown |
| ESP32-C3, C61 | – | Not tried, not practical with today's code | One core at 160 MHz: by calculation the demodulator alone needs all of it or nearly so. The C3's playback is overdriven after a cold start, as another project measured; for the C61 nobody has shown transmit, though a way is likely there |
| ESP32-C2 | – | Cannot work with this design | Time, memory and transmit are all missing, by calculation and reading |
| ESP32-C5, C6, H2, H21, H4, S31 | – | Not tried, not useful | They have a real 802.15.4 radio |
| ESP32-P4 | – | Cannot work | It has no radio |

The last five rows come from reading and arithmetic, not from a board: [the note, section 3](research/12-other-esp32-boards-and-chips.md#3-other-chips).

**First plan.**

1. Move everything board-specific into one place: pins, flash size, board name, USB identifiers. Today it is spread over the firmware
   configuration, the release checks and the app.
2. Bring up a second ESP32-S3 board, repeat [M1](measurements/M1-bringup.md) and [M4b](measurements/M4b-rcp-on-air.md) on it, and write
   down what had to change. **Partly answered** (2026-12-29): on two ESP32-S3-DevKit N16R8 boards nothing had to change to start, to
   update and to exchange frames. M1 and M4b as a whole have not been repeated on them, no Zigbee device has joined one, and none has been plugged into a
   Home Assistant machine. A board with another bridge, another flash size or no PSRAM is still to be tried (tests 2 to 4 of the note).
3. Give releases one firmware file per board, and let the manifest and the app tell them apart. Largely built for different chips; two builds for the same chip
   cannot be told apart yet.
4. For other chips: a research note from the radio driver's source first. **Done;** it proposes no bring-up beyond the original ESP32.

**To decide** ([note, section 7](research/12-other-esp32-boards-and-chips.md#7-proposed-next-step)).

- Does a board key in the releases and the app name a product or a build?
- What does "supported" require, and is one unit of a board enough? The note has a proposal in section 5.
- Should the app ever install other firmware, such as Espressif's RCP, on other chips, or should the documentation only point to it?
- For a release for the original ESP32: which channels and which transmit level?

**Done when** a second board is supported from build to update, and there is a table of chips with "works", "cannot work" or "not tried",
each with its reason.

## 4. MISRA and coding rules

**Goal.** The C code follows a stated set of rules, checked by a tool, with every exception written down.

**Today.** The portable parts (`zb_phy`, `zb_mac`, `spinel`) are C11 without heap, floating point or stdio, which is close to what MISRA
asks. They are built with `-Wall -Wextra`, in the host tests also with `-Werror -Wshadow -Wvla` and the sanitizers. No MISRA check has
ever been run.

**Limits to state up front.**

- MISRA compliance is a documented process, not a tool result: a rule set, a checker, and a record of deviations. The plan below aims at
  that, for our own code.
- ESP-IDF, the radio driver and the vendored reference code are not ours and are not MISRA code. They stay outside.
- The text of the MISRA rules is not free. Free checkers report rule numbers only.
- The real-time radio loop breaks some rules on purpose, for speed. Those become recorded deviations, not rewrites.

**First plan.**

1. Choose the edition (MISRA C:2012 with its amendments, or C:2023) and the scope: first the three portable components, then `sdr_radio`
   and `board`, then the application.
2. Run a checker once, report only, and count the findings per rule. That number decides how the rest is planned.
3. Fix what is cheap. Record a deviation with its reason for what stays.
4. Put the check into the pipeline so that new findings fail a pull request.
5. For the Python and shell code, the same idea with their own tools: a linter and formatter, type checking for the update app, and
   `shellcheck`.

**Done when** the portable components pass with a short list of recorded deviations, and the pipeline keeps them there.

## 5. Static analysis

**Goal.** Analysers that look for real defects (memory errors, undefined behaviour, injection, unsafe file handling) run on every change.

**Since 2026-12-27** the first plan is in the pipeline: findings fail its check, except CodeQL's
([M11](measurements/M11-static-analysis.md)). They do not block a merge: `Analysis: result` is not among the four checks that `main` requires
(read on 2026-12-29).

**Still open.** Whether `Analysis: result` becomes a required check. That is the owner's decision. Until then the last point of "Done when" is
not reached. The text below is the plan as it was.

**Today.** The lint job checks syntax only. The host tests run with the address, undefined-behaviour and thread sanitizers, which find
defects only on the paths the tests take.

**First plan.**

1. C: the compiler's own analyser and `clang-tidy` or `cppcheck` on the host build, where the code compiles without ESP-IDF. GitHub's
   CodeQL as a second opinion; it is free for public repositories.
2. Python: a security linter on the update app, which downloads files, parses release data and writes flash.
3. The workflows themselves: a checker for GitHub Actions files, and dependency updates for the pinned actions and Python packages.
4. Start in report-only mode. Triage once, then let new findings fail a pull request.

**To decide.** Which findings block a merge, and who looks at the rest.

**Done when** each language has one analyser in the pipeline, the first triage is written down, and new findings block.

## 6. Security fuzzing

**Goal.** Every parser that reads data from outside is fuzzed, with the corpus and the findings kept.

**What "outside" means here,** most exposed first:

| Input | Comes from | Code |
|---|---|---|
| Radio frames | Anyone within radio range, with no pairing | demodulator output, frame check, address filter and acknowledgement decision in `zb_phy` and `zb_mac` |
| Spinel over HDLC | The host | `spinel`: framing, property handling |
| Release list, manifest, firmware image | GitHub, over the network | the update app: `feed`, `image`, the OTA data parser |
| MQTT commands, Supervisor answers | The local Home Assistant | the update app's service |

**Today.** All four inputs have targets, with a workflow for the pipeline, and their inputs are regression tests
([DEVELOPMENT, section 9](DEVELOPMENT.md#9-tests)); three defects in the update app and one in the firmware's log were fixed ([M12](measurements/M12-fuzzing.md)). Since 2026-12-29 `sdr_radio`, `board` and
`firmware/rcp` have targets, too, on simulated hardware. The first nightly run found no crash
in the C code but ended early in the update app's part, for lack of memory in the test. That is corrected, and a run of an hour per target, started by hand, passed in all
nine jobs on the same day. So what "Done when" asks for is reached; the nightly run goes on.

**Still open.** A green run started by the schedule: none has taken place since the correction (2026-12-29).

**What stays outside.** The hardware itself, timing and real interrupts cannot be fuzzed off the chip, because the compiler, the clock and the registers there are
what matters. The radio loop of the original ESP32 (`sdr_rt_esp32.c`) has no target, because nothing simulates that chip's receive engine and tone generator; it should
get one before that firmware is released.

**First plan.**

1. One fuzz target per row for the C code, built with libFuzzer and the sanitizers the host tests already use. The portable components
   need no hardware, so this is mostly build work. The seed corpus comes from the frames in the unit tests.
2. A target that feeds whole byte streams into the simulated board (`tests/host/rcp_sim`), to reach the code between the parsers.
3. For the Python parsers, property-based tests or a Python fuzzer, with the rule that no input may make the app write to a board.
4. In the pipeline: a short run on each pull request that touches the code, a long run on a schedule, and crashes kept as regression
   tests.
5. A `SECURITY.md` that says how to report a finding.

**Found out.** The whole receive path takes raw samples, in `demod` and `sdr_radio`. They found nothing that the frame-level targets had missed, and are the slowest
by far.

**Done when** the four inputs have targets, a long run has completed without a new crash, and the pipeline runs them.

## 7. A gateway over Wi-Fi

From the original request: reach the gateway over the network in place of USB. Measured in [M2](measurements/M2-wifi-coexistence.md): one
chip cannot do both, because Zigbee goes deaf for 8 to 21 ms at every Wi-Fi beacon. The plan in [PLAN.md](PLAN.md) is a second ESP that
passes the serial link on over the network. Not started. The firmware update app cannot reach a board behind such a bridge today.

## 8. All compiler warnings on, none left

**Goal.** Rule 10 of the ten rules for safety-critical code that NASA's Jet Propulsion Laboratory published in 2006 ("The Power of Ten"):
all code is compiled from the first day with every compiler warning switched on at the most pedantic setting there is, and compiles
without a warning. The project is past its first day, so the goal is to get there and then to stay there.

The same rule also asks for a static analyser, run daily, with no finding left. That half is [goal 5](#5-static-analysis). This goal is the
compiler half. [Goal 4](#4-misra-and-coding-rules) is the neighbour on the other side: a rule set checked by a tool of its own.

**Before the work (commit `7d57638`).** The firmware components were built with `-Wall -Wextra`. ESP-IDF builds everything with
`-Werror`, takes five groups out of that again (`-Wextra` and four warnings about unused and deprecated things) and switches four
warnings of `-Wextra` off. The host tests were built with `-Wall -Wextra -Werror -Wshadow -Wvla -Wmissing-prototypes`. The Python tests
did not treat warnings as errors. The count with everything on is in
[M13](measurements/M13-compiler-warnings.md): 348 warnings in the firmware's own code, 268 of them in the two bring-up experiments; 119
(GCC 13) and 427 (Apple clang 21) in the host build with the `sdr_radio` host test; one failing Python test of 1,123.

**What it covers.**

- All C and C++ of our own: the portable components, `sdr_radio`, `board`, `firmware/rcp`, the bring-up projects, `tests/host` with the
  simulator, the `sdr_radio` host test and its stand-in headers.
- Every compiler in use: the Xtensa GCC of ESP-IDF for the firmware; GCC on the pipeline's runner and Apple clang on the development
  machine for the host build.
- What "most pedantic" means for each of them is written down in one place, [`firmware/warnings`](../firmware/warnings/README.md), with
  every warning that is deliberately not taken and the reason. Some contradict each other, and some ask for C90 or for C++.
- Python: the test suites run with warnings as errors.

**What stays outside, and why.**

- ESP-IDF, the fetched radio driver and `third_party/`. They are not ours, they are not edited, and the driver is linked unmodified. Their
  own files are compiled as before. Their headers are treated as system headers, for our targets only, so that our files stay strict.
- Shell scripts and the workflow files: their linters are part of [goal 5](#5-static-analysis).
- The JavaScript helpers in `host/z2m` and the simulator's driver test: Node has no warning level to raise. Syntax is checked by the lint.

**Rules for the work.**

- A fix does not change behaviour. A cast that hides a real truncation or a wrong sign is not a fix: where a warning points at a defect,
  the defect is fixed and gets a test.
- In `sdr_radio` and everything on the receive and transmit path, a change counts only if the disassembly of the object file is the same
  before and after, or the difference is explained instruction by instruction. The timing of that code can only be measured on a board. A
  warning there that cannot go without changing generated code stays, is listed, and waits for a board.
- An exception is narrow, in one place, and written down with its reason.

**Plan.**

1. Write this goal down, choose the flags, count. Done: [M13](measurements/M13-compiler-warnings.md).
2. Fix component by component, one pull request each. A component that is clean loses its `BASELINE` mark and is from then on built with
   the full lists and with warnings as errors.
3. Python: fix what the suites report, then run them with warnings as errors in the pipeline.
4. When no `BASELINE` mark is left: the pipeline builds everything with warnings as errors, with the compilers it has been made clean
   with, and a compiler it does not know stops it with a message that says so. Describe the rule in the
   [development guide](DEVELOPMENT.md).

**Done when** every target of the project builds with the stated lists and with warnings as errors, in the pipeline and on the
development machine; the exceptions fit on one page; and the radio path is either shown to be unchanged or listed as waiting for a board.

**State (2026-12-27).** All of that holds: [M13, "Result after the fixes"](measurements/M13-compiler-warnings.md#result-after-the-fixes).
The object files of the product are the same as before. The warnings found no defect in the product firmware and three elsewhere, one of which the static analysis of goal 5 found too. Two
warnings in `sdr_rt.c`, whose fix changes the code of the radio loop, waited for a board; on 2026-12-28 they were fixed with a
measurement before and after ([M13, "On a board"](measurements/M13-compiler-warnings.md#on-a-board-2026-12-28)), and nothing is left
switched off in the radio loop. How the rule is kept: [development guide, section 17](DEVELOPMENT.md#17-compiler-warnings).

## 9. Updates of everything the project pins

**Goal.** When anything the project depends on gets a new release, a pull request that raises the pin appears by itself, and the pipeline
builds and tests the result before anybody reads it. That holds for the build tools as much as for the libraries.

**Today (2026-12-27).** Every pin is on a [list](DEVELOPMENT.md#updates-of-what-the-project-pins) with the mechanism that raises it.
Dependabot raises what it can read, weekly, and `scripts/ci/changed.py` has a test case for each kind of its pull requests. The container
images of the pipeline were moved into `Dockerfile` lines for that. The rest is compared with upstream every Monday by `scripts/ci/pins.py`,
which only reports: the radio driver, shellcheck, actionlint, syft, grype, and the versions of Ubuntu, Alpine, Python and Node. The list also says
what may be merged on green checks alone and what needs a board.

**Which mechanisms have had a real update (2026-12-29).**

| Mechanism | Real update |
|---|---|
| Dependabot, Python packages of the update app | Yes: paho-mqtt 2.2.0 ([pull request 11](https://github.com/ConorShore/esphazigbeegw/pull/11)) |
| Dependabot, Node packages of `host/z2m` | Yes: zigbee-on-host 0.3.4 ([24](https://github.com/ConorShore/esphazigbeegw/pull/24)) |
| Dependabot, Home Assistant of "App install" | No. It proposed a nightly build, which was closed ([28](https://github.com/ConorShore/esphazigbeegw/pull/28)). Since [30](https://github.com/ConorShore/esphazigbeegw/pull/30) it is told to follow releases only; it ran after that and opened nothing |
| Dependabot, GitHub actions | No pull request yet |
| Dependabot, the other images: ESP-IDF, base image of the update app, the analysers' container | No pull request yet |
| Dependabot, the pipeline's Python tools: analysers, coverage.py, bills of materials, host tools | No pull request yet |
| By hand after a report of `pins.py`: radio driver, PHY sources, downloaded programs, versions of Ubuntu, Alpine, Python and Node | None yet. The first scheduled report, on 2026-12-28, found nothing behind except five pins that are held on purpose: the radio driver, Ubuntu, Node, the Python of the update app and that of the host tests |
| By hand after a finding of the search for vulnerabilities: Alpine packages of the update app | Yes: eight packages ([31](https://github.com/ConorShore/esphazigbeegw/pull/31)) |

The images, npm and the host tools were also raised in a dry run of Dependabot on a branch with older pins.

**Still open.** One real update of each mechanism that says no above.

**To decide.** Whether any class of update may merge itself: not at present. Whether a week is the right age for a release to be proposed.
Whether the weekly report may open issues or pull requests, which needs a write permission that no scheduled workflow has today.

**Done when** every pin is on the inventory with the mechanism that raises it, and one update of each mechanism has gone through.

## 10. A bill of materials with every build

**Goal.** Every firmware build and every image of the update app comes with a machine-readable list of what is in it, in CycloneDX
format, and a release publishes that list next to the firmware.

**Since 2026-12-27** the first plan is in the pipeline: one list for the firmware and one for each architecture of the update app, compared
with the build itself ([how](DEVELOPMENT.md#bills-of-materials), [what they cannot know](LICENSING.md#bills-of-materials)). Espressif's tool
writes CycloneDX; what it misses is added. The first releases with lists are the pre-release 0.2.0-rc.2 and
[0.2.0](https://github.com/ConorShore/esphazigbeegw/releases/tag/fw-v0.2.0), both of 2026-12-29: one for the firmware, with 64 components, and two for
the update app. 0.2.0-rc.1 was made before and has none. So what "Done when" asks for is reached.

**Decided on 2026-12-29:** the lists are signed together with the rest. The signed statement of a release names every file with its SHA-256, the lists
included ([how](DEVELOPMENT.md#the-release-key)). That began on 2026-12-30 with the pre-release 0.3.0-rc.1 ([M20](measurements/M20-first-signed-release.md)); nothing in a release up to 0.2.0
is signed, and there is no full signed release yet. The text below is the plan as it was.

**Today.** `THIRD-PARTY-NOTICES` in a release names the parts for a reader. Nothing lists them for a program.

**First plan.**

1. Firmware. **To find out:** what Espressif's `esp-idf-sbom` writes for this project, whether it can write CycloneDX or only SPDX, and
   whether it sees the closed radio libraries and the radio driver that `scripts/fetch-deps.sh` fetches. Convert or complete as needed.
2. Update app: the Python packages from the hashed `requirements.txt`, and the packages of the container image.
3. Make the lists in the firmware and image jobs, check them against the CycloneDX schema, upload them with the build, and add them to
   the release files and to `SHA256SUMS` (`scripts/ci/release_assets.py`).
4. Say in [the licensing notes](LICENSING.md) what the list covers and what it cannot know.

**To decide.** One list for a release or one for each part. Whether the list is signed.

**Done when** a release carries a valid CycloneDX list for the firmware and for the app, made by the pipeline, and a check fails when a
part is in the build that the list does not name.

## 11. Known vulnerabilities in what the project uses

**Goal.** A published vulnerability in anything the project ships or builds with reaches the owner without anybody having to look.

**Since 2026-12-27** Dependabot's alerts, its security updates and private vulnerability reporting are on, and a daily run compares the bills of
materials of `main` and of the latest release with the databases ([VULNERABILITIES.md](VULNERABILITIES.md): what is watched, what fails the run,
what to do with a finding, and how both ways were tested). Contrary to the plan below, alerts do not cover the actions, which are pinned by commit.
The first scheduled run, on 2026-12-28, failed on 11 findings in the update app's image. Ten are corrected and one does not apply:
[what became of each](VULNERABILITIES.md#the-first-findings). The run of 2026-12-29 failed on the same findings, because it started before the
corrections were merged; there has been none since.

Since 0.2.0 the latest release has lists of its own, and the daily run takes them. Before, it could only compare the versions in the release's
manifest with `main`. The same search by hand on 2026-12-29 found nothing to act on in 0.2.0.

**To decide.** Whether a finding also becomes an issue or a code-scanning alert, which needs a write permission the workflow does not have.
Until then a finding is a failed scheduled run and GitHub's e-mail about it. An alert of Dependabot itself has not been seen yet.

The text below is the plan as it was.

**Today.** On GitHub, secret scanning is on; Dependabot's alerts, its security updates and private vulnerability reporting are off.
CodeQL looks at the project's own code, not at its dependencies.

**First plan.**

1. Switch on Dependabot alerts and security updates: they cover what GitHub's dependency graph sees, which is the Python packages, the
   Node packages and the actions. They do not see ESP-IDF, its components or the radio driver.
2. For those, check the bill of materials of goal 10 against the vulnerability databases in a scheduled job, also for the last release,
   whose parts do not change while new reports about them appear. **To find out:** which checker to use; Espressif's tool has one of its
   own.
3. A finding becomes an alert or an issue, not a failed check on an unrelated pull request.
4. Write down in `SECURITY.md` what is watched, how often, and what happens with a finding.

**To decide.** Which severity needs a new release, and how fast.

**Done when** a deliberately old dependency in a test branch raises an alert through each of the two ways, and the procedure is written.

## 12. Secure boot and flash encryption

**Goal.** A gateway starts only firmware that this project signed, and its flash cannot be read out or changed from outside. Whether
that becomes the rule, an option, or stays off is part of the goal: it is decided after the note of step 2, not before.

**Today.** Neither is on. Anybody with the USB cable can write any firmware and read the whole flash. That openness is also what the
project lives on: the factory package is written with `esptool`, the update app writes the unused slot through the chip's serial loader
and reads it back to check, and development flashes a board many times a day.

**What it would change.** Both features are switched on by burning fuses in the chip, and a burned fuse stays burned.

- A board with secure boot accepts only firmware signed with a key whose digest is in its fuses. With this project's key that means: no
  other firmware ever again, not the owner's own build, not another project's, not this one's if the key is lost.
- A board in release mode cannot be used for development any more. Development needs boards that stay open, or boards with a
  development key that is not the release key.
- The licence gives everybody the right to change the firmware. A board that refuses changed firmware works against that right, even
  where the letter of the licence allows it.
- The update path through the serial loader probably stops working as it is, see step 2.

**First plan.**

1. First, and useful whatever is decided later: the update app checks a signature before it writes anything. The release workflow
   signs the firmware and the manifest; the app carries the public key and refuses a download whose signature is missing or wrong. No
   fuse is burned, every board stays open, and the factory package can still be written by hand. It protects the way most gateways
   get their firmware against a swapped or damaged download, which the checksums do not, because they come from the same place as
   the firmware. It also forces the questions of step 4 (where the key lives, who can sign) while a mistake is still cheap.
   **To find out:** which signature scheme, with the app's pinned packages or the fewest new ones; how a key is replaced when the
   app already carries the old one; what the app does with the releases that exist and have no signature.

   **The code is there (2026-12-29),** in update app 0.1.5 and in the release workflow: [how it works](DEVELOPMENT.md#the-release-key). The answers:
   - *Scheme:* Ed25519 over one small file, the statement, which names the version and the SHA-256 of every other file. `cryptography`, which the app had
     already as a part of `esptool`, checks it, and OpenSSL makes it. No new package.
   - *A new key:* the app has a list of keys with names, and a release can carry several signatures. During a change it is signed with both keys.
   - *Old releases:* the app carries the SHA-256 of the files of 0.2.0 and accepts exactly those. The pre-releases before it are refused.

   **Shown on a board (2026-12-30),** from a Mac with the app's command line: the workflow signed the pre-release 0.3.0-rc.1 with the release key, the app installed it on a spare board, and it
   refused a changed image, a changed manifest, a missing signature and a signature line that names a key it does not list
   ([M20](measurements/M20-first-signed-release.md)). So the update app refuses unsigned firmware, the first point of "Done when" below.

   **Still open:** a signed release through Home Assistant, a full signed release, and the [protection of the tags and of published releases](DEVELOPMENT.md#making-the-key) (step 5 there). The app
   installs only 0.2.0 and firmware with a valid signature by a key that it lists. But it offers pre-releases only on request, so without that option 0.2.0 stays the newest on offer until the
   full signed release.
2. A research note, no code and no fuse. **To find out**, each from Espressif's documentation for the ESP32-S3 and then on a board
   that may be lost:
   - what the serial loader still does once secure boot or flash encryption is on (secure download mode), and so whether the update
     app can still write a slot and check it, or has to hand the new firmware to the running firmware instead;
   - what of this can be undone or tried without burning fuses (the development mode of flash encryption, the emulator, a virtual fuse
     block);
   - how many keys a chip takes, how one is withdrawn, and what happens to the boards in the field when the key is lost or stolen;
   - the cost: start-up time, and whether encrypted flash access disturbs the radio loop's timing;
   - what the licence requires when signed firmware is published for hardware the user owns;
   - the same questions for the other chips of goal 3, where the mechanism differs.
3. Decide the model from the note. The candidates: off, as today; an option the owner of a board switches on with a key of their own,
   so that the board stays theirs; boards locked to the project's key, by explicit choice only and with the warning in front of it.
4. Where the release key lives and who can sign, as step 1 has set it up: not in the repository, and a pull request must never reach it. Signing of a release
   as its own step in the release workflow; the bill of materials and the checksums of goals 10 and 11 stay as they are.
5. The development story before anything is enforced: which boards stay open, how the pipeline builds unsigned or development-signed
   firmware, and how a locked board is told apart from an open one by the update app and in the documentation.
6. Only then a first board, declared lost in advance, taken through the whole path: fuses, signed update, refused unsigned update,
   refused downgrade if that is wanted.

**To decide.** The model of step 3.

**Done when** the update app refuses unsigned firmware, the note has answered the questions, the model is decided and written down, and, if the decision is not "off", one board
has gone through the whole path and the way back for development is documented.

## A possible order

As of 2026-12-30, after the first full release (0.2.0) and the first signed pre-release (0.3.0-rc.1). What comes next:

1. **Flashing a blank board (1):** the code is there and has worked from a Mac; what is left is a board on a Home Assistant machine.
2. **The signature check in the update app (step 1 of 12):** it works on a board from the command line ([M20](measurements/M20-first-signed-release.md)). What is left is a
   signed release through Home Assistant, and then the first full one. That one also signs the bills of materials (10).
3. **The research notes for 2 and 3:** done on 2026-12-30, [ZHA without Ziggurat](research/11-zha-without-ziggurat.md) and [other ESP32 boards and chips](research/12-other-esp32-boards-and-chips.md). What each leaves to the owner
   is under "To decide" in [goal 2](#2-zha-without-the-ziggurat-app) and [goal 3](#3-other-boards-and-other-chips).
4. **The MISRA count (step 2 of 4):** one run of a checker, report only. The analysers of goal 5 are in place, and the number decides how the rest
   is planned.
5. **2, 3 and 4** as those decisions and the count allow. The notes propose as next steps: for 2, one app that contains Ziggurat, and the test of memory and time on a spare
   board; for 3, a board with a CP2102N bridge. None of them has been decided.

**Reached, and kept up by the pipeline:** fuzzing (6) and compiler warnings (8).

**Built, with something left over:** static analysis (5) waits for the owner's decision about the required check, updates (9) for one real update of
each mechanism, bills of materials (10) for the first full signed release, and vulnerabilities (11) for the decision about issues or alerts. None of
them holds up the list above.

**The rest of secure boot and flash encryption (12)** comes last and begins with its note: nothing in it can be taken back on a board.

**The gateway over Wi-Fi (7)** has no place in this order yet. It needs a second chip.
