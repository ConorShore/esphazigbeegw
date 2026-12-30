# 11 - ZHA without Ziggurat: can the board be used like a ConBee?

Researched 2026-12-30 for goal 2 of the [roadmap](../ROADMAP.md). Everything here comes from reading source, pull requests, build logs
and documents. **Nothing was built, run or flashed.**

- **[C]** = confirmed from a source read for this note.
- **[I]** = inferred, or a judgement.
- **[NF]** = looked for and not found.

Source numbers such as (S5) refer to the [list at the end](#sources), which also gives the commits. Paths without a number are in this
repository.

## 1. Answer

**Not today. It looks possible, but only with the whole Zigbee stack inside the ESP32-S3, and whether that fits next to the software
radio has to be tested.**

- ZHA has no radio type for a plain radio like this board. Its type "Ziggurat" does accept a serial port, but then expects the Ziggurat
  stack inside the firmware (S1, S2). [C]
- **Route B, Ziggurat on the chip, is the best way to the goal.** ZHA needs no change. An open upstream pull request already builds the
  stack for the ESP32-S3, as a router with a separate radio chip and with its state in flash (S6). [C] So the question "can it be built for
  the S3 at all" is answered: yes, in that form. The form needed here, a coordinator on the same chip as the radio, does not exist yet.
- **Memory is the main doubt.** An upstream measurement shows a peak of 62.3 KB of heap in use (S7) [C], probably on a network of about
  100 devices. [I] This firmware has 77,392 bytes free in all (`docs/RCP-FIRMWARE.md:103`). [C] Ziggurat's static data has to come out
  of that too, and so does its task stack of 16 KiB, unless the measured figure already includes it, which is not stated. That is too close
  to decide on paper. A later change removed most heap allocations (S8) [C], but it
  helps the peak more than the constant part [I], and no newer figure was found. [NF]
- Even with route B the user would still select "Ziggurat" by hand and type the speed 921600, because ZHA does not detect that type by
  itself (S3). [C]

**Recommendation** [I]

1. **Do route A first:** one app that contains the Ziggurat server. It is certain, needs no firmware change and is useful on its own.
2. **Test route B for feasibility before writing any of it:** first memory, then time on core 0 (section 7, experiments 1 and 2).
3. Keep route C (`open-znp`) as the fallback if Ziggurat does not fit for a reason that `open-znp` does not share. Memory may be such a
   reason: by its author's figures `open-znp` needs clearly less (section 5.2).
4. Drop the rest: an emulated ConBee, a radio library of our own, a fork of ZHA, a stack in Python.

## 2. The options compared

"Goal met" means: a serial port is chosen in ZHA, and nothing else is installed. Effort and risk are judgements. [I]

| Option | Goal met? | ZHA type and path | Change to ZHA | Effort | Main risk |
|---|---|---|---|---|---|
| **A. One app that contains Ziggurat** | No: one app remains, and a `ws://` address | Ziggurat, `ws://...:9999` | None | Small to medium | Our server must keep pace with the ZHA library |
| A+. As A, and the values are handed to ZHA | Nearly: one app, then "confirm" | The same, or `socket://` | None | Medium | Uses internal interfaces of Home Assistant; not tried |
| **B. Ziggurat in the firmware** | **Yes**, with type and speed entered by hand | Ziggurat, serial port, 921600, no flow control | None | Large | Memory and time on core 0 |
| C. `open-znp` in the firmware | Yes, by hand at 921600; detected only at 115200 | ZNP, serial port | None | Large | Time on core 0 as in B, flash writes while the radio runs, and a stack that is a few weeks old. Memory looks easier than in B, on paper |
| C-host. `open-znp` on the host | No: still a separate program | ZNP, `socket://127.0.0.1:6638` | None | Small | Gains nothing over A. Useful only as a test |
| D. Emulated ConBee (deCONZ) or EZSP stick | Yes | deCONZ or EZSP | None | Very large | We would write the serial side and parts of the stack |
| E. Espressif's Zigbee stack with a ZNP or deCONZ layer of our own | Yes | ZNP or deCONZ | None | Large to very large | Closed core, unknown memory, and the layer for ZHA is ours to write |
| F. Custom integration that starts the Ziggurat server | No: an integration instead of an app | Ziggurat, `ws+unix://...` | None | Medium | We would build and supervise the server ourselves |
| G. Ziggurat bundled in ZHA's own library | Yes | Ziggurat, serial port | Upstream | Not ours to decide | A first attempt was closed without a merge |
| H. Own radio library, or a stack in Python | Only with a patched ZHA | A new type | Fork or upstream | Very large | Maintainers are not pursuing outside libraries |

"Without Ziggurat" thus means two things. Without the Ziggurat **app**: options B, F and G. Without Ziggurat **at all**: C, D, E and H,
which all need another stack.

## 3. The "To find out" items of the roadmap

| Question | Answer |
|---|---|
| **B: can Ziggurat be built for the ESP32-S3 at all?** | **Yes, in an open pull request.** PR 173 builds it for `xtensa-esp32s3-none-elf`, and its firmware job in CI succeeded on 2026-12-08 (S6). [C] The main development branch has no S3 target (S5). [C] The PR's form is a router that drives another chip's radio [C]; a coordinator that uses this firmware's radio does not exist (section 5.1, "Two starting points") |
| **B: what memory does it need?** | Heap: 50.7 to 58.4 KB in use, 62.3 KB at the peak, before the later reduction (S7, S8). [C] Task stack: 16 KiB, with a warning not to shrink it (S9) [C]; whether the heap figure includes it is not stated; PR 173 uses the same and a second task of 3,072 bytes (S6). [C] Flash is no problem: the complete S3 image of PR 173, with Wi-Fi and ESPHome, is 1,502,487 bytes (S6) [C]; our slots are 3 MiB |
| **B: what processor time does it need?** | **Not found.** [NF] It runs on slower single-core chips (S5) [C for the chips], but there without a software radio. Experiment 2 |
| **C: memory and time of `open-znp`?** | Heap: its author states 24 to 48 KB for 30 to 60 devices, and 64 KiB for a whole firmware for 128 devices on another chip (S14). [C that it is stated] Time: not found. [NF] Section 5.2 |
| **What is free on our chip today?** | Heap 77,392 bytes, largest piece 31,744; flash 249,360 bytes used of 3 MiB. New static data may take at most 7,440 bytes, or the link fails (`docs/RCP-FIRMWARE.md:99-105`). [C] Those 7,440 bytes are part of the heap figure, not on top of it. [I] Spare time on core 0 has never been measured. [NF] Experiment 2 |
| **How would the update app free the port without Ziggurat?** | It would have to stop ZHA instead. Section 5.1, "Effect on updates" |

## 4. How ZHA reaches a radio

### 4.1 The fixed list of types

`RadioType` is a fixed list: `ezsp`, `znp`, `deconz`, `ziggurat`, `zigate`, `xbee` (S1). [C] There is no type for a plain Spinel radio and
none for ZBOSS. [C] ZHA's Ziggurat library looks at the path (S2): [C]

| Path | Meaning |
|---|---|
| `ws://`, `wss://`, `ws+unix://` | A Ziggurat server is running there |
| Anything else, such as a serial port or `socket://` | The firmware contains Ziggurat. The library asks for the Spinel property `0x3D5A` and gives up with "Firmware does not embed the Ziggurat stack" if the answer is an error |

This firmware does not have that property and answers unknown ones with `PROP_NOT_FOUND` (`spinel_rcp.c:354`, `446`, `667`). [C] So
[HOME-ASSISTANT.md](../HOME-ASSISTANT.md) is right that choosing the serial port does not work today.

### 4.2 What the user would see with a serial port

From the source of Home Assistant's ZHA setup (S3): [C]

1. The user chooses a port. ZHA tries EZSP, ZNP and deCONZ, in that order. **Ziggurat is not tried**, in 2026.12.3 as in the development
   branch. Upstream's README says that this takes a minute and is expected to fail (S5).
2. The user picks the type from a list, then enters speed and flow control. The suggested values are 115200 and none.
3. "Ziggurat" counts as a recommended type, so no warning appears.

What follows for this board:

- **Speeds.** The three attempts use 115200, 460800, 57600 and 38400 baud (S3). [C] At 921600 the board is found by none of them. [I]
- **A trap.** After those attempts, Home Assistant looks for Silicon Labs firmware. A plain Spinel radio that answers at 460800 makes it
  stop with "wrong firmware installed"; one with Ziggurat inside passes (S4). [C] At 921600 this board should not be affected. [I] It
  speaks against lowering the speed to 460800 without Ziggurat on the chip. [I]
- **Resets.** The ZNP attempt switches RTS off, on, off while DTR is off (S12). [C] On the Waveshare board RTS on with DTR off is the reset
  state ([research/03](03-waveshare-board.md)). [C] So choosing the port will probably restart the board. [I]
- **No automatic discovery.** Home Assistant recognises sticks by USB numbers and a name. `1A86:55D3`, the bridge on our boards, is not in
  the list (S3). [C] It belongs to a general-purpose bridge chip, so an entry for it is unlikely to be accepted. [I]

### 4.3 Two ways to hand ZHA the values (A+)

- **Network announcement.** ZHA accepts announcements of the service `_zigbee-coordinator._tcp` with a radio type, and `ziggurat` is a valid
  one. The path it builds is always `socket://host:port` (S3). [C] That means the form for firmware, not for a server (4.1), and the
  Ziggurat server offers WebSocket or standard input and output, not that form (S10). [C] A small translator would be needed. [I]
- **"Hardware" entry.** Another integration may start ZHA's setup with type, path and speed filled in; Home Assistant does so for its own
  sticks (S3). [C] The path is a plain text field [C], so a `ws://` address should pass. [I] A small custom integration could use this for
  A or B. It is an internal interface that may change. [I]

ZHA has no way for an app to announce itself through the Supervisor (S3). [C]

## 5. The options in detail

### 5.1 Route B: Ziggurat in the firmware

**What speaks for it**

- ZHA supports it today. Upstream lists it for the EFR32MG24, the ESP32-C6 and the nRF52840 (S5). [C]
- Upstream's direction is the same. A ZHA maintainer calls the Ziggurat serial protocol universal and independent of the chip (S11). [C]
- **The chip need not store anything.** The merged on-chip form, the crate `ziggurat-ot`, keeps no network state in flash: ZHA writes the
  state in before the start and is told about every change (S9). [C] This matters here, because writing flash makes this radio deaf
  (`docs/RCP-FIRMWARE.md`, "Flash writes"). **It is not true of the S3 build** in PR 173, which keeps the network in flash (S6). [C]
- The interface of `ziggurat-ot` to the radio is short: configure, set channel and power, address match table, transmit, energy scan, plus
  time, random numbers and encryption (S9). [C] This firmware already does the radio part of that list for Spinel. [I]
- The same firmware could stay a plain radio for a Thread border router and for Ziggurat on the host. Upstream's firmware does this (S5). [C]
  That Zigbee2MQTT could use it too, and that ours would do the same, is inferred. [I]
- Ziggurat is under Apache-2.0 (S5). [C] Linking it into this AGPL firmware should be allowed. [I]

**Two starting points.** No build was found of what route B needs, a coordinator on an ESP32-S3 that uses the chip's own radio. [NF] Nothing
of Ziggurat has been released as a version: "merged" below means the development branch `dev` at the commit read. [C]

| | `ziggurat-ot`, merged | `ziggurat-esp-idf`, PR 173, open |
|---|---|---|
| Processor | RISC-V with one core, or Arm (S9) [C] | ESP32-S3, two cores (S6) [C] |
| Role | Coordinator, driven by ZHA (S5, S9) [C] | Router (S6) [C] |
| Network state | With ZHA, nothing in flash (S9) [C] | In flash, and started from there at boot (S6) [C] |
| Way to the radio | Direct calls (S9) [C] | Spinel, over two functions that read and write bytes (S6) [C] |
| What is missing here [I] | A build for the ESP32-S3: target, locks, and a replacement for one dependency | Coordinator instead of router, state with ZHA, and a pipe to our own Spinel code inside the chip |

**A third precedent: `ziggurat-ot` on an ESP32-P4.** Issue 87 (2026-11-07) reports it running on this two-core RISC-V chip under ESP-IDF. ZHA
drives it as a coordinator, over WebSocket. A device was paired and switched, and a load test of 6 minutes passed (S18). [C as the author's
report] The P4 has no such radio; a separate one is connected over SPI or USB. The authors wrote their own Spinel client in C and built the
radio functions of `ziggurat-ot` on it. They avoid the one-core locks by making every call from one task that is pinned to one core. [C as
their report]

**Which one to start from.** `ziggurat-ot` looks shorter. [I] It is already a coordinator that leaves its state with ZHA, its radio functions
have been implemented outside OpenThread once, and its locks need not cover two cores if all calls come from one task on core 0, where the
stack has to run here anyway. What it mainly lacks is a build for Xtensa, and PR 173 shows how that is done. The second form has a radio side
that is only a stream of bytes, but it costs a Spinel client in memory and is not a coordinator. Experiment 1 has to say which of the two it
builds, because they need different amounts.

**Memory**

| Need | Ziggurat | This firmware has | Fits? |
|---|---|---|---|
| Heap | 62.3 KB at the peak (S7) [C] | 77,392 bytes free [C] | **Open** |
| Task stack | 16 KiB (S9) [C] | From the same heap; largest piece 31,744 [C] | One piece is large enough; the sum is open |
| Static memory | Not found on its own [NF] | At most 7,440 bytes, taken from the same heap [I] | **Open** |
| Flash | About 1.5 MB (1,502,487 bytes, 1.43 MiB), with Wi-Fi and ESPHome (S6) [C] | 3 MiB per slot [C] | Yes [I] |

**There is one pool, not two.** ESP-IDF gives everything between the end of the static data and the radio's memory banks to the heap
(S17). [C] Every static byte of Ziggurat is therefore also taken from the 77,392. [I] That figure is the sum of several separate regions,
and up to 8 KiB of it is RTC memory (S17). [C for the regions, I for the share] The margin is smaller than the table alone suggests, so
static size is the first thing to check.

How to read the heap figure:

- The table in S7 names neither the chip nor the size of the network. A total of 450 KB fits the ESP32-C6. [I] The same author wrote on the
  same day that he had tested the change on a home network of about 100 devices. [C] An earlier figure of his supports this reading: on
  2026-07-01 he saw about 90 KB of peak heap on an ESP32-C6 in his home network of about 100 devices (S7). [C]
- So the need has been falling. [I] The July figure is from an earlier form of the firmware, so the two are not a strict comparison. [I]
- It does not say whether the task stack is included. If it is, about 15 KB would remain here. If it is not, the sum is slightly **more**
  than we have. [I]
- It covers the whole firmware, so it contains parts that ours has already paid for. [I]
- It was taken on 2026-10-30. "Remove most heap allocations" was merged on 2026-11-13 (S8). [C] Its description speaks of buffers for
  single frames and sends and gives no memory figure. [C] In the measurement the use never fell below 50.7 KB, so at most about 12 KB came
  and went, and the change should lower the peak by roughly 12 KB at the most. [I] A buffer that moved to static memory or to the task
  stack still costs the same here. [I]
- **Memory could be found inside the chip first.** A data cache of 16 KiB in place of 32 KiB gives 16 KiB more to the heap (S17). [C]
  `docs/RCP-FIRMWARE.md`, "Size", names more: about 6 KiB from `-O2` for the demodulator, and part of the 10 KiB in the UART and log
  rings. [C] Together that is more than the shortfall discussed here. [I] What either does to the timing of the radio and of code run from
  flash is not known; experiment 3 measures it.
- PSRAM is no way out today. Ziggurat allocates from internal memory only (S9), and its maintainer wrote on 2026-11-26 that there is no
  support for moving data to PSRAM (S7). [C] It is announced, though: on 2026-10-30 he wrote that a fork of his moves large buffers there and
  that he will propose it later (S7). [C] No pull request for it was found. [NF] This firmware keeps PSRAM off (`firmware/rcp/sdkconfig.defaults`). [C]

**Processor time**

- Core 1 belongs to the radio, so the stack must run on core 0. [C for core 1, I for the conclusion]
- Core 0 also prepares the waveforms. That takes up to 46,030 of 92,160 cycles for each memory bank
  ([M4b](../measurements/M4b-rcp-on-air.md)). [C] While a long frame is sent, up to half of core 0 is therefore busy. [I]
- The waveform task has a higher priority than the main loop [C], so a stack at low priority should not delay it. The exception is the short
  sections in which the stack masks interrupts. Their length is not known. [I]

**Building it**

- The merged crate's support for ESP-IDF is made for RISC-V, and its locks assume one core (S9). [C] PR 173 uses locks for two cores (S6) [C];
  issue 87 keeps the locks and pins all calls to one task (S18). [C as reported]
- A dependency of the merged code, `radium`, does not work on Xtensa; PR 173 removes it (S6). [C] It also failed to build for the ESP32-P4,
  where a patched copy was used (S18). [C as reported]
- It needs a Rust toolchain for Xtensa (S6). [C] That would be a second compiler in our build, our CI and our list of parts. [I]

**Known limits of the on-chip form**

- Upstream recommends the host form. The on-chip one is slightly slower and may get fewer features (S5). [C]
- More than 16 requests during an energy scan are dropped without an answer. This was open when read (S13). [C]
- After another host takes over the stick, the old network keeps transmitting until a restart. Also open (S13). [C]
- ZHA sends at most 32 requests at a time instead of 128 (S2). [C]

**Effect on updates.** With route B, ZHA holds the serial port. The update app now stops the app named in its setting `zigbee_app`
(`host/gateway_firmware/config.yaml`). [C] It would have to stop and restart ZHA's configuration entry instead. [I] Home Assistant learned to
do this for Ziggurat sticks on 2026-12-30 (S4) [C], but in its own hardware integrations, which do not cover this board. [I] Which
interface and which permission our app would need was not examined.

### 5.2 Route C: `open-znp`, a stack that looks like a Texas Instruments stick

`open-znp` speaks TI's ZNP protocol to the host and takes Spinel frames from a radio. It is under MIT or Apache-2.0 and offers a finished
library for the ESP32-S3 (S14). [C]

**For it:** both ZHA and Zigbee2MQTT know the protocol. ZHA tries it by itself, but only at 115200 baud (S3, S12) [C], which
[research/04](04-ha-integration.md) already found risky for battery devices.

**Against it:**

- **Very young.** The repository was created on 2026-12-06, version 1.0.0 followed on 2026-12-22, and it had one star when read (S14). [C]
  It calls itself early-stage and uncertified. [C] No independent report was found. [NF] It would hold the network's keys.
- **Memory is still to be tested, but on paper it is the easier fit.** Its author states 24 to 48 KB of heap for 30 to 60 devices and 8 to
  12 KB of stack. The build for 128 devices on an EFR32MG21 is a whole firmware, with the vendor's radio library, in 63,944 of 65,536 bytes of
  RAM; that includes 40 KiB for the heap and 7 KiB of stack. The profile for 256 devices reserves 96 KiB for the heap (S14). [C as claims]
  - Heap and stack for 128 devices are thus about 47 KiB (48,128 bytes), against 77,392 bytes free here. For Ziggurat the same sum is 62.3 KB,
    or about 78.7 KB if the stack comes on top. [I]
  - The two are not measured alike: one is memory set aside, the other a peak in use of a whole firmware. [I] The 128-device build was tested
    in a simulation on a computer and still waited for a test on the real stick when read (S14). [C]
- **It writes flash.** It stores keys and frame counters on the chip; its guide reserves 128 KB for that (S14). [C] Ours has 16 KiB
  (`firmware/rcp/partitions.csv`). [C] Every write would make the radio deaf for a time that has not been measured. [I]
- **Battery devices.** Its finished ESP32-S3 profile takes at most 4 of them directly, and none once a mains-powered router has joined
  (S14). [C] The reason given is sharing the radio with Thread, which does not apply here. [I] This is a choice made at build time: a build
  with the feature `radio-direct` and without `multipan-shaper` takes 32 (S14). [C] `radio-direct` takes frames from a radio driver on the
  same chip through C calls [C], which is also closer to what route C needs. [I] So this can be solved, but not with the finished
  profile. No setting at run time was found. [NF]
- Its ESP32-S3 results come from a stick in which a **second** chip is the radio (S14). [C] They say nothing about sharing one chip with a
  software radio. [I]
- ZHA would show "Texas Instruments" as the maker, because the library has that text built in (S12). [C]

**On the host** it can be tried without a firmware change, probably. [I] It can set the speed and the interface number 0 (S14) [C], the only
number this firmware accepts (`spinel_rcp.c:693`). [C] This firmware does not report its radio capabilities (`RADIO_CAPS`). A test in the
source of `open-znp` shows that a channel scan is then answered at once with a fallback (S14). [C for the test, I for our case]

### 5.3 Route A: one app instead of two

- Ziggurat's server is a normal program under Apache-2.0, and upstream's app builds it from a fixed commit (S10). [C] Our app could do the
  same with 921600 baud and no flow control preset. [I]
- The server keeps no network state; ZHA holds it (S10). [C] Changing from one app to the other should therefore lose nothing. [I]
- One app would hold the port for both purposes. The update would no longer have to stop a foreign app. [I]
- **Cost:** following Ziggurat's releases. Server and ZHA library have to match: version 1.2.0 of the library dropped the older protocol
  (S2). [C] No table of matching versions was found. [NF]
- **Security:** the interface has no password and no encryption, on purpose (S10). [C] Our app should not open the port to the network. [I]
- The project's list of releases was empty, so there is no program to download there. Upstream's app does name a finished container image,
  `ghcr.io/zigpy/ziggurat-addon`, for `aarch64` and `amd64` (S10). [C] Compiling the server ourselves is a choice, to fix the version, and not
  a necessity. [I]

### 5.4 Options F and G: the server without an app

- **F, a custom integration that starts the server.** Both ends exist: the server can listen on a UNIX socket (S10), and ZHA's library
  accepts `ws+unix://` (S2). [C] Whether ZHA's form accepts such an address was not tried. The user would swap an app for an integration
  and still type an address. [I] It is of interest only for installations without apps. [I]
- **G, Ziggurat inside ZHA's library.** This was built upstream as a pull request and closed without a merge on 2026-07-25 (S11). [C] In the
  discussion a maintainer judged that it gains little for its complexity and named starting the server as a child process as a middle
  ground. [C] This is the only host-side way to "just a serial port", and it is not ours to decide. [I]

### 5.5 Options D, E and H: not recommended

- **D, emulating a ConBee.** The deCONZ protocol is the smallest of the three: ZHA's library for it has about 2,200 lines (S15). [C] That
  is not the problem. No open stack that offers it on the stick side was found. [NF] The nearest, `phoscon-zbstack` by the ConBee's maker,
  is under BSD-3-Clause but lacks parts such as APS commands. [C] Its memory of 97,608 bytes was counted in a 64-bit build with tables for
  200 devices, and 60 % of that are tables whose sizes can be set (S15). [C] What a small configuration needs on the S3 was not measured.
  [NF] EZSP is larger and changes with each version. [I]
- **E, Espressif's stack.** Version 2 of its SDK is Espressif's own stack. The core comes only as a binary, and there is one for the
  ESP32-S3. On chips without an 802.15.4 radio the SDK by default drives a **separate Spinel radio over a UART**; its gateway example
  pairs an ESP32-S3 with Espressif's RCP firmware (S16). [C] That is the kind of interface this firmware already offers. [I]
  - Nothing would have to be replaced: the two functions that open and close the serial port are open source and are passed in (S16) [C],
    so a pipe inside the chip behind them looks possible. [I] Stack and radio on one chip is not a documented use. [NF]
  - It could be tried on two boards first, one as host and one as radio. [I]
  - Not checked: whether its Spinel host accepts this firmware (version, `RADIO_CAPS`), and how much memory it needs. [NF]
  - Against it: the closed core, and the ZNP or deCONZ layer towards ZHA, which we would have to write. The SDK recommends ESP-IDF 5.5.6
    (S16) [C]; this firmware uses 6.1.1.
- **ZBOSS** drops out, because ZHA has no type for it (S1). [C] A request from 2024 to add it is still open (S11). [C]
- **H, a radio library of our own.** Installing a package is not enough, because the list of types is fixed (S1). [C] A change that would
  allow outside libraries is still open, and on 2026-11-02 a maintainer wrote that they will probably not pursue it (S11). [C] Others
  replace the whole ZHA integration and must follow every release of Home Assistant (S11). [C as their report] It would also still need a
  stack underneath.
- **A stack in Python.** One experiment exists, `zigpy-spinel`, linked from Ziggurat's README as its forerunner. Its last commit is from
  March 2025, and it always switches hardware flow control on, which this board does not have (S15). [C] It is not usable as it is. [I]

## 6. For comparison: Zigbee2MQTT

Zigbee2MQTT already contains a stack for plain Spinel radios (`zoh`), so the user sets a serial port and `adapter: zoh` and needs no separate
stack ([research/04](04-ha-integration.md)). [C] That is what option G would be for ZHA. In Home Assistant it still means two apps,
Zigbee2MQTT and an MQTT broker. [I] No device has been joined that way on the ESP32-S3 yet ([PLAN.md](../PLAN.md)). [C]

## 7. What was not found out, and which experiment would settle it

| # | Open question | Experiment | Decides |
|---|---|---|---|
| 1 | Does Ziggurat fit in memory? | Choose one of the two starting points of section 5.1 and say which; `ziggurat-ot` looks shorter. Build it for the ESP32-S3 and link it into a scratch copy of the firmware **with stub radio functions**. First check: static memory in the link map, where more than 7,440 new bytes fail the link. Then run it on a spare board without transmitting, load a made-up network of 10, 50 and 100 devices, and log free heap for each region, largest piece and stack depth | **B or not B** |
| 2 | How much time is left on core 0? | Measure idle time under traffic. Then add a dummy load at low priority, including short sections with interrupts masked, and count late and unstaged acknowledgements as in [M4b](../measurements/M4b-rcp-on-air.md). M4b's test sends its acknowledgements on the air | **B and C** |
| 3 | What do the savings inside the chip cost? | Build with a data cache of 16 KiB and `-O2` for the demodulator, and repeat experiment 2 | Only if 1 fails narrowly |
| 4 | Does the S3 build work as a coordinator? | After 1 and 2: connect it to the real radio, form a network, join one device | B |
| 5 | What do ZHA's attempts do to the board? | Go through ZHA's setup with the serial port and today's firmware. Check that ZHA offers the list of types, that the board restarts cleanly, and that it answers at 921600 afterwards | B and C |
| 6 | Can the values be handed over? | A throw-away integration on a test Home Assistant that starts ZHA's setup with type `ziggurat` and a `ws://` path | A+ |
| 7 | Does `open-znp` work with this radio? | Run its host program against a board, point ZHA at it, pair the plug and the sensor, watch for an hour | C |
| 8 | How long is the radio deaf during a flash write? | Pause, erase and write one 4 KiB sector, resume, measure the gap | C |
| 9 | Does PSRAM disturb the radio? | Switch it on, keep the radio's memory internal, repeat the acknowledgement test | Only if 1 and 3 fail narrowly |

Reading or asking can settle these:

- Would upstream add Ziggurat to the types that ZHA tries by itself, with 921600 among the speeds? No discussion was found. [NF] It is the
  difference between "choose port, type and speed" and "choose port".
- Will PR 173 be merged, and would upstream accept a coordinator for a chip whose radio is not OpenThread's? Its last commit is from
  2026-12-08, its last review comments from 2026-12-09. [C] Partly answered: to the authors of the ESP32-P4 port the maintainer wrote that they
  may submit pull requests for anything they run into (S18). [C] That radio still runs OpenThread's firmware.
- Is there a written rule for new radio libraries in ZHA? None was found. [NF]

## 8. Proposed next step

**Experiments 1 and 2, on a scratch branch and a spare board. Size: medium.** [I] They need no Home Assistant and no change to the
released firmware. Experiment 1 needs no transmission. Experiment 2 does, if it counts acknowledgements as M4b did. The largest part is
new to this project: a Rust toolchain for the ESP32-S3 and linking its output with ESP-IDF 6.1.1.

| Result | Then |
|---|---|
| At least 10 KB of heap stays free with 100 devices, and no acknowledgement is late | Plan route B: experiment 4, then the update app. Size: large |
| It fails narrowly, or fits only with fewer devices | Experiment 3. After that a decision by the owner: is a stated limit acceptable? |
| It does not fit in memory | Route B is closed. The author's figures already suggest that `open-znp` needs less (section 5.2), so route C gets its own memory test, in the same way, before goal 2 is closed with route A |
| Acknowledgements suffer | Routes B and C are closed, because both need that time on core 0. Goal 2 ends with route A |

The limit of 10 KB is a proposal, not a measured need. [I]

**Route A does not depend on this and can start at any time. Size: small to medium.** [I] Before it starts, one decision is needed:
whether the server becomes part of the update app or a second app in this repository.

## 9. To decide

These are the owner's:

1. Start route A now, wait for experiment 1, or do both side by side?
2. If route A: does the server become part of the update app, or a second app in this repository?
3. Are experiments 1 and 2 worth a Rust toolchain on a scratch branch? If they are not done, goal 2 ends with route A.
4. Only after them: is a stated limit on the number of devices acceptable?

## 10. Corrections to earlier notes

ROADMAP.md was corrected together with this note; the others are listed here only.

- [research/04](04-ha-integration.md), section 5, "no S3 target" for Ziggurat: still true for the development branch; PR 173 builds it for the S3
  as a router.
- The same section, on `open-znp` and interface numbers: its host program now has an option for that. For the C library on the chip the task
  remains, as far as was read.
- The same section calls a vendor's stack "months of work or not possible on this chip". Espressif does ship a library for the S3, made
  for a separate Spinel radio. What is open is one chip for both, the memory, and the layer towards ZHA.
- [ROADMAP.md](../ROADMAP.md), route B, "ZHA support exists already": right, but type and speed are entered by hand.
- ROADMAP.md, route D, "needs a whole stack of our own": a little too strong. Parts of a stack could be taken over; the serial side would be
  ours.

## Sources

All read on 2026-12-30.

| No. | Source | Commit or version |
|---|---|---|
| S1 | [zigpy/zha](https://github.com/zigpy/zha): `zha/application/const.py:69-95` | `f5aa95e` |
| S2 | [zigpy/zigpy-ziggurat](https://github.com/zigpy/zigpy-ziggurat): `zigbee/transport.py:18-95`, `zigbee/application.py:44-47`; [release 1.2.0](https://github.com/zigpy/zigpy-ziggurat/releases/tag/v1.2.0) | `df7c136` |
| S3 | [home-assistant/core](https://github.com/home-assistant/core), `homeassistant/components/zha/`: `radio_manager.py:48-91, 275-320`, `config_flow.py:102-111, 201-326, 908-1039`, `manifest.json`; `homeassistant_hardware/firmware_config_flow.py:460-484`. The tried types were also checked at tag 2026.12.3. Speeds: [zigpy](https://github.com/zigpy/zigpy) `917e33f` `config/defaults.py:13`, [bellows](https://github.com/zigpy/bellows) `6920bf4` `zigbee/application.py:122-126`, [zigpy-deconz](https://github.com/zigpy/zigpy-deconz) `69518a8` `zigbee/application.py:62-65` | `f0c1f48` |
| S4 | The same repository: `zha/repairs/wrong_silabs_firmware.py` (also at 2026.12.3), `zha/homeassistant_hardware.py`; [PR 200485](https://github.com/home-assistant/core/pull/200485) | `f0c1f48` |
| S5 | [zigpy/ziggurat](https://github.com/zigpy/ziggurat): `README.md:48-100`, `firmwares/` | `b7a6a29` |
| S6 | [Ziggurat PR 173](https://github.com/zigpy/ziggurat/pull/173): description, `crates/ziggurat-esp-idf/src/{lib,router,nvs,platform}.rs`, `firmwares/ziggurat-esphome/`; [build log](https://github.com/zigpy/ziggurat/actions/runs/48171424433/job/147850143420) with the sizes | `b8f7071` |
| S7 | [Ziggurat PR 74](https://github.com/zigpy/ziggurat/pull/74), comments of 2026-10-30 (heap figures); [PR 29](https://github.com/zigpy/ziggurat/pull/29), comment of 2026-07-01 (earlier heap figure); [issue 159](https://github.com/zigpy/ziggurat/issues/159) and [issue 72](https://github.com/zigpy/ziggurat/issues/72), comment of 2026-10-30 (PSRAM) | - |
| S8 | [Ziggurat PR 99](https://github.com/zigpy/ziggurat/pull/99), merged 2026-11-13 | - |
| S9 | Ziggurat: `firmwares/esp32-c6/{build.sh,sdkconfig.defaults}`, `crates/ziggurat-ot/{Cargo.toml,src/lib.rs,src/platform.rs}`, `crates/ziggurat-driver/src/virtual_nvram.rs` | `b7a6a29` |
| S10 | Ziggurat: `crates/ziggurat-server/src/main.rs`, release list, [issue 71](https://github.com/zigpy/ziggurat/issues/71); [zigpy/addons](https://github.com/zigpy/addons) `1a0a827`: `ziggurat/{config.yaml,Dockerfile,DOCS.md}` | `b7a6a29` |
| S11 | [zha PR 461](https://github.com/zigpy/zha/pull/461) and its comments; [zha issue 193](https://github.com/zigpy/zha/issues/193); [Ziggurat PR 26](https://github.com/zigpy/ziggurat/pull/26) and its comments | - |
| S12 | [zigpy/zigpy-znp](https://github.com/zigpy/zigpy-znp): `api.py:145, 660-690`, `config.py:101-120` | `2657eed` |
| S13 | Ziggurat issues [239](https://github.com/zigpy/ziggurat/issues/239) and [241](https://github.com/zigpy/ziggurat/issues/241) | - |
| S14 | [open-znp](https://github.com/gregoreesmaa/open-znp): `README.md`, `ARCHITECTURE.md:169-173`, `docs/DEVICE_PROFILES.md`, `firmware/efr32-zigbee-ncp-shim/README.md`, `crates/zigbee-host/src/host/mod.rs:176-192, 377`, `crates/zigbee-ncp/Cargo.toml:30-40`, `crates/zigbee-ncp/src/{ffi.rs,ncp/network_form.rs:286-289}`, `docs/EMBEDDING_AND_RUNBOOKS.md:163`, `docs/TROUBLESHOOTING.md` section 4, `crates/zigbee-ncp/src/bin/zigbee_ncp_host.rs:219-248`, `crates/zigbee-ncp/src/ncp/spinel_af_bridge.rs:1404`; release 1.0.1 | `86dde3c` |
| S15 | [zigpy-deconz](https://github.com/zigpy/zigpy-deconz) `69518a8`; [phoscon-zbstack](https://github.com/dresden-elektronik/phoscon-zbstack) `eb53a8b`: `README.md`, `docs/status.md`, `docs/memory.md`; `zigpy-spinel` `e5adc5e`, linked at the end of Ziggurat's README | as given |
| S16 | [espressif/esp-zigbee-sdk](https://github.com/espressif/esp-zigbee-sdk): `README.md`, `examples/zigbee_gateway/README.md`, `components/esp-zigbee-lib/{Kconfig,CMakeLists.txt}`, `src/radio_spinel/esp_zigbee_radio_spinel_uart.c`, `include/ezbee/platform/radio.h`, `lib/esp32s3/*.a` (symbols read with the toolchain) | `9787e9b` |
| S17 | [espressif/esp-idf](https://github.com/espressif/esp-idf): `components/heap/port/esp32s3/memory_layout.c`, `components/esp_system/port/soc/esp32s3/Kconfig.cache` | v6.1.1 |
| S18 | [Ziggurat issue 87](https://github.com/zigpy/ziggurat/issues/87) and its comments (ESP32-P4) | - |

**How far this was checked.** The research was done in three parts, and the claims behind the recommendation were then opened a second
time: ZHA's list and setup, Ziggurat's serial mode, its memory figures, PR 173 with its build log, and the state of the pull requests
named here. The line count of `zigpy-deconz` and the list of missing parts in `phoscon-zbstack` were read once. A separate check of the
facts followed. It corrected, among others, the parts on Espressif's stack, on the two forms of Ziggurat and on the memory pool. Figures
about speed, memory and reliability in S7 and S14 are those of the projects themselves and were not reproduced.
