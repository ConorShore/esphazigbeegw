# 12 - Other ESP32 boards and chips

Which other boards and chips could run this gateway, what decides it, and what each would need. This is the research note for goal 3 of the
[roadmap](../ROADMAP.md#3-other-boards-and-other-chips). Date: 2026-12-30, repository at `cee48dd`.

Nothing was run on a board for this note. "Works" is only said where a measurement of this project is cited.

Labels: **[C]** confirmed from a source read for this note. **[I]** inferred, including arithmetic and simulation. **[N]** not found.
Sources E1 to E37 are listed in section 9. Paths without a link are in this repository.

---

## 0. Summary

**Answer**

- **Boards with an ESP32-S3:** a board with 16 MB of quad flash, a USB-UART bridge on GPIO43/44 and the usual reset circuit should run the
  released files unchanged [I]. Two board types have done so [C]. Most of the small
  boards in table 2.2 fail on flash size, on the missing bridge, or on both.
- **The original ESP32** is the only other chip on which this method has been shown to work [C]. It is not ready for a release.
- **ESP32-S2, C2, C3 and C61:** none is a good next target [I]. They can capture samples, but each has a single core. On the C2, C3 and C61
  today's demodulator alone uses up the processor or nearly so. The S2 is the least bad and still doubtful.
- **ESP32-C5, C6, H2, H21, H4 and S31** have a real 802.15.4 radio, and Espressif has an RCP example for them, as source to build with
  ESP-IDF [C]. This project's radio would be a step back there [I].
- **ESP32-P4:** cannot work, it has no radio [C].

**Recommendation**

1. Widen the ESP32-S3 boards first, starting with another USB bridge (CP2102N). No firmware change is expected.
2. Finish the original ESP32 as the second chip.
3. Start no port to another chip. Whether one core at 240 MHz could be enough takes a redesign to find out, not a quick test (section 6,
   test 1).
4. For chips with their own 802.15.4 radio, add a sentence to the documentation that points to Espressif's RCP and, for the ESP32-C6, to
   Ziggurat's own firmware (section 4).

## 1. The roadmap's questions

| Question in goal 3 | Answer | Where |
|---|---|---|
| Capture rates per chip | 16 MS/s on ESP32, S2, S3, C2, C3, C6 and H2. **Not** on C5, C61 and S31, which offer 8, 10, 20 and 40 MS/s among others [C] | 3.2 |
| The transmit path per chip | Computed samples heard by a second receiver: S3, C3 (with a fault after a cold start), C6, S31. C5: sources disagree. ESP32: no, it uses another method. C61: not shown, but likely by another way. S2, C2, H2, H21, H4: nothing found | 3.3 |
| Is one core enough? | Not for the present design at 160 MHz or less [I]. At 240 MHz (S2, C5) unknown; needs test 1 | 3.4 |
| Is the update app or the documentation worth it for chips with an 802.15.4 radio? | Documentation yes. The app would be a separate product decision | 4 |
| What if the board has another bridge, or only its own USB port? | Another bridge: probably the same files. Own USB port: a second transport in the firmware and changes in the app | 2.3, 2.4 |
| Other flash size, no PSRAM? | 8 MB: a second build and a second profile. No PSRAM: should not matter, not tried | 2.1 |
| Antenna and RF path | No figures for any board; every radio measurement has to be repeated | 2.1 |

## 2. Other boards with the ESP32-S3

### 2.1 What decides it

In this order [I]:

| Property | Needed by the released files | If it differs |
|---|---|---|
| Serial route | Bridge on UART0, GPIO43 and GPIO44, 921600 baud. The pins are fixed in `firmware/components/board/include/board.h:16-17` [C] | No answer from the running firmware |
| Flash size | 16 MB (`firmware/rcp/sdkconfig.defaults:5`) [C] | Smaller: ESP-IDF reports an error when it starts the flash [C, E1]; that the firmware then does not start is [I]. Larger: ESP-IDF only warns [C, E1], but the update app wants the exact size (`profile.py`, `detect`) [C] |
| Flash type | Quad, 80 MHz [C] | Octal needs another build option [C, E2] |
| Reset circuit | DTR and RTS drive reset and GPIO0 | The update app has no other way into the loader ([requirements](../HOME-ASSISTANT.md#supported-boards-and-minimum-requirements)) [C]. The first installation by cable can use the buttons |
| USB ID of the bridge | `1a86:55d3`, only for **Install on a new board**, and only where the system reports the ID | See 2.3 |
| PSRAM | None; it is switched off [C] | 2 MB and 8 MB were tested, a board without it was not [C]. No 16 MB board without PSRAM was found among those read for 2.2 [N] |
| Crystal | 40 MHz, the only choice ESP-IDF has for this chip [C, E3] | – |
| Antenna | Any for 2.4 GHz | Level and range are unmeasured on every board [C]. An amplifier that needs control pins would not be driven [I], since the firmware uses no other pin [C] |

What the module names mean for flash [C, E4 to E6]:

| Module | Flash | Fits the released files |
|---|---|---|
| ESP32-S3-WROOM-1, -1U | 4, 8 or 16 MB, quad | The N16 versions |
| ESP32-S3-MINI-1, -1U | 4 or 8 MB | None |
| ESP32-S3-WROOM-2 | 16 or 32 MB, **octal** | None |

**A gap in the app [I].** It checks the chip and the flash size, not the flash type. A 16 MB WROOM-2 (N16R8V, end of life) would pass and
get an image made for quad flash. Not tried.

### 2.2 Common boards

"On paper" means: read in documentation, never run.

| Board | Flash / PSRAM | USB | Verdict for the released files |
|---|---|---|---|
| Waveshare ESP32-S3-LCD-1.28 | 16 / 2 MB | CH343P | **Works** [C] |
| ESP32-S3-DevKit N16R8 (generic) | 16 / 8 MB | Bridge `1A86:55D3` | **Works on the bench** [C]. No Zigbee device and no Home Assistant machine yet |
| Espressif ESP32-S3-DevKitC-1 v1.1, N16R8 and 1U | 16 / 8 MB | CP2102N and own port [C, E7, E8] | **Fits on paper**, on the bridge's socket [I]. On a Home Assistant machine the new-board button should refuse it (2.3) |
| Waveshare ESP32-S3-DEV-KIT-N16R8 | 16 / 8 MB | One socket with CH343 and own port [C, E9] | **Fits on paper**, on the CH343 port [I]. Reset circuit and USB ID: [N] |
| LOLIN S3 | 16 / 8 MB, quad flash [C, E34] | One OTG and one UART socket [C, E34]; type of bridge [N] | **Fits on paper** if the UART socket leads to a bridge on GPIO43/44 [I] |
| Olimex ESP32-S3-DevKit-Lipo | 8 / 8 MB [C, E35] | CH340X and own port [C, E35] | Fails on flash size |
| DevKitC-1 N8, DevKitM-1 | 8 MB | Bridge and own port [C, E7, E10] | Fails on flash size |
| DevKitC-1 N32R16V | 32 MB octal | As DevKitC-1 | Fails on flash type; the app refuses the size |
| Seeed XIAO ESP32-S3 Plus | 16 / 8 MB [C, E11] | Own port [I, E12] | Fails on the bridge |
| LilyGO T-Display-S3 | 16 / 8 MB [C, E13] | Own port [I, E13] | Fails on the bridge |
| M5Stack CoreS3 | 16 / 8 MB [C, E14] | Own port [I] | Fails on the bridge |
| Waveshare ESP32-S3-Nano | 16 / 8 MB [C, E15] | No bridge named [I] | Fails on the bridge |
| Seeed XIAO ESP32-S3, M5Stack StampS3 | 8 MB [C, E11, E16] | Own port [I] | Fails on both |
| Adafruit QT Py ESP32-S3 | 4 or 8 MB | Own port, no converter [C, E17] | Fails on both |

A board with only its own USB port could take an external USB-UART adapter if it brings out GPIO43 and GPIO44 [I]. Which boards do was not
checked.

### 2.3 Another USB bridge

- The firmware does not see which bridge is used. The outcome depends on the bridge, its driver and its behaviour at 921600 baud [I]. The
  CP2102N already works with the update app on the original ESP32, from a Mac: of 8 updates between two versions 7 went through, and 1 was
  stopped because the port dropped, cause unknown ([M17](../measurements/M17-esp32-update.md)) [C].
  [M15](../measurements/M15-esp32-bringup.md) saw two more drops of that board on a USB hub and none in 30 minutes on a port of the
  computer [C]. Nothing was tried on Linux [C].
- **The new-board job refuses another bridge, but only where the system reports its ID.** Then it stops with `wrong_device` before it
  touches the board (`newjob.py:244-247`) [C]. If no ID can be found, it writes that to the log and goes on (`newjob.py:248-249`) [C].
  That is always so on macOS (`newjob.py:137-143`) [C]. On Home Assistant OS a refusal is expected from the source, but it has not been
  tried (`host/gateway_firmware/DOCS.md:84`) [C]. A refused board has to be installed by cable [C].
- The CP210x default ID is `10c4:ea60` [C, E18], so a DevKitC-1 should be refused on a Home Assistant machine today, and not on a Mac [I].
- **The CH340 family is a third case.** Its IDs in the Linux driver are `1a86:7523`, `7522` and `5523` [C, E36], so it would be refused in
  the same way [I]. ESP-SDR warns that some CH340 boards are too slow for 2 Mbaud [C, E26]. At 921600 baud it is an open question [N].
- The normal update has no such check: `usb_id` is used only in `newjob.py` [C].
- To accept more bridges, the profile needs a list of IDs. A bridge's ID does not prove which board it is, so the person's choice stays the
  real decision [I].

### 2.4 The S3's own USB port

This opens the most boards and is the largest step for the S3.

| Part | What it would need |
|---|---|
| Firmware | A second transport behind the interface of `board.h`. The USB Serial/JTAG unit is simpler than the OTG port, which needs a USB stack in the image [I, from E19, E20] |
| Radio | ESP-IDF has an option that keeps the USB port alive beside the radio (`CONFIG_ESP_PHY_ENABLE_USB`). It is on by default for the S3 [C, E21], and `firmware/rcp/sdkconfig.defaults` does not change it [C]. ESP-SDR shows on the S3 that receiving without gaps goes on while this port sends filtered samples, in runs of 60 s: 8 bits at 250 kS/s, more than 921600 baud carries [C, E26, `docs/iq-stream.md`]. Unknown: transmitting and the timing of acknowledgements beside it, with this project's driver |
| Reset | Not covered by that. esptool 5.7.0 has a reset method for this port. Its source says that such chips disappear from the bus during a reset [C, E22]. The app keeps one port open across a reset and reads a changed device number as unplugged (`port.py`, `job.py`) [C], so both may need changes [I] |
| New-board job | Where it sees the ID, it would refuse `303a:1001`, Espressif's ID for this port [C, E23], for the reason in 2.3 [I] |

### 2.5 Another flash size, and how to tell builds apart

- The partition table ends at 0x610000, about 6.1 MB (`firmware/rcp/partitions.csv`) [C]. It fits 8 MB but not 4 MB [I].
- An 8 MB board therefore needs a second build and a second profile, not a new table [I].
- **The real work is telling two S3 builds apart.** A chip may occur only once in the app's table (`profile.py:12-13`), and the version
  string has the fixed text `ESP32S3` (`firmware/rcp/main/main.c`) [C]. The version text, the project name in the image or the choice of a
  person could tell them apart [I].
- Proposal [I]: one board key stands for one build (chip, flash size, serial route), not for one product. The existing key has to stay,
  because installed apps look for it in the manifest (`image.py:335-336`) [C].
- 8 MB alone gains little: most boards of that size have no bridge either [I].

## 3. Other chips

### 3.1 What the firmware needs from a chip

| Need | On the ESP32-S3 | Source |
|---|---|---|
| Capture without gaps, 16 MS/s, 8 samples a chip | A ring over memory banks that are switched while it runs | `sdr_rt.c:51-59`, [research/07](07-nomodem-esp-sdr-driver.md) [C] |
| Transmit computed samples | Playback at 40 MS/s. An acknowledgement is 14,080 samples, 55 KiB. At 16 MS/s it would be 5,632 samples, 22 KiB [I] | [research/09](09-esp32-wroom-32e.md), section 3.4 [C] |
| Time | 12,050 of 15,360 cycles per 64 us block at 240 MHz, 78 % | [M4b](../measurements/M4b-rcp-on-air.md) [C] |
| A second core | One core does only the radio, with interrupts masked. The other does UART, Spinel and waveforms | [RCP-FIRMWARE.md](../RCP-FIRMWARE.md#structure) [C] |
| Memory | 156,186 octets used beside 192 KiB for the radio; 77,392 octets of heap free | RCP-FIRMWARE.md, research/07 [C] |

Capture alone rules out few chips. Time and memory rule out most [I].

### 3.2 The chips compared

Cores, clock, memory and radio are from ESP-IDF 6.1.1 and the data sheets [C, E24, E25]. Capture is from the upstream project ESP-SDR
[C, E26, E27] unless noted.

| Chip | Cores, clock | SRAM | 802.15.4 radio | 16 MS/s | Capture without gaps |
|---|---|---|---|---|---|
| ESP32 | 2, 240 MHz | 520 KB | No | Yes | Yes, shown by this project ([M15](../measurements/M15-esp32-bringup.md)) |
| ESP32-S2 | 1, 240 MHz | 320 KB | No | Yes | Upstream claims snapshots only |
| **ESP32-S3** | 2, 240 MHz | 512 KB | No | Yes | Yes |
| ESP32-C2 | 1, 120 MHz | 272 KB | No | Yes | Not claimed; one 32 KiB buffer |
| ESP32-C3 | 1, 160 MHz | 400 KB | No | Yes | Upstream says no: memory is switched in 128 KiB blocks, and the others hold the program and heap |
| ESP32-C61 | 1, 160 MHz | 320 KB | No | **No** | Yes |
| ESP32-C5 | 1, 240 MHz | 384 KB | **Yes** | **No** | Upstream's ring gave a short, incomplete snapshot. Another project has a second path at 40 MS/s, with only 4 bits each of I and Q and over eight GPIO pads that must stay free [C, E28] |
| ESP32-C6 | 1, 160 MHz | 512 KB | **Yes** | Yes | Yes |
| ESP32-H2 | 1, 96 MHz | 320 KB | **Yes** | Yes, through the Bluetooth radio; it has no Wi-Fi | Not claimed |
| ESP32-S31 | 2, 320 MHz | 512 KB | **Yes** | **No** | Yes |

- **ESP32-H21 and H4** also have an 802.15.4 radio and no Wi-Fi. They run at up to 96 MHz with one and two cores [C, E24]. ESP-SDR lists
  both as not yet supported [C, E26].
- **ESP32-P4** has no radio at all [C, E26].
- Chips without 16 MS/s need another demodulator input: 8 MS/s with 4 samples a chip, or a faster rate that is reduced first [I].
- On the S2 and H2 the lower rates appear to skip samples without a filter, so other channels fold in [C as upstream's statement, E27].

### 3.3 Transmit

| Chip | State |
|---|---|
| ESP32-S3 | Works (this project) [C] |
| ESP32 | Nothing the playback engine sends was received. Stepping the tone generator once per chip works ([M15](../measurements/M15-esp32-bringup.md)) [C] |
| ESP32-C3 | Works in other projects, for example 90 s without an underrun. But all 4 of 4 starts after four minutes of rest left the transmitter overdriven until the next start, by about 5 dB and with strong distortion. The cause is not known, and the workaround (transmit for a minute, then reset) was not checked as a whole [C, E29]. A gateway starts cold, so this would have to be solved first [I] |
| ESP32-C6 | One project reports playback at 40 and 80 MS/s on air, with a decoded packet [C, E30]. Another sends complete 802.15.4 frames made of samples, at 40 and 16 MS/s, and an nRF52840 receives them and acknowledges those addressed to it [C, E33]. These frames went out through the chip's own loopback path, so only what leaks from it was heard [C, E33] |
| ESP32-S31 | Works in another project [C, E28] |
| ESP32-C5 | **Sources disagree.** One project uses it after the vendor's carrier has switched the transmitter on [C, E28]. Another never received its samples outside the chip [C, E31] |
| ESP32-S2 | The vendor library has a working playback routine [C, E32]. No report that anything was received [N] |
| ESP32-C61 | No working vendor playback routine [C, E32] and nobody found who transmits samples with it [N]. The DC register below is likely there [I] |
| ESP32-C2, H2, H21, H4 | No working vendor routine [C, E32] and no user found [N] |

**A third way to transmit** needs no capture memory: the processor writes each sample to the transmitter's DC register. On the ESP32-C6 a
whole 802.15.4 frame was sent like that at 16 MS/s and received as often as with playback [C, E33, `phy.md`, "The DC word"]. This too went
through the loopback path, so only the leak was heard, and an interruption of the stream spoils the frame [C, E33].

- **The rate depends on how much the loop does per sample** [I]. A bare loop over prepared samples reaches the 16 MS/s [C, E33]. zsdr's
  driver for the C6 fetches and computes its samples in the loop and stops at 250 kS/s [C, E28]. Another project streams at up to 2 MS/s [C, E30].
- **Other chips.** zsdr also uses this way on the ESP32-C5 and S31. With prepared samples it states up to 8 MS/s for the C5, not measured, and
  measured 2 MS/s on the S31, or 5 MS/s with a few late writes [C, E28].
- **ESP32-C61:** its vendor library writes I and Q to the same address, `0x600a0c08`, that zsdr uses on the C5 [C, E28, E32]. So this way is
  likely there [I], but nobody was found who has shown it [N].
- **S2, C2, H2, H21 and H4:** nothing was found [N]. Their vendor libraries lack the function that writes this register on the C6, C61 and
  S31 [C, E32]. The C5's lacks it too, so that proves nothing [C, E32].
- It occupies the processor for the whole frame, which suits a single core badly, but it removes the memory problem [I].

**Correction to earlier notes.** The table in [research/09](09-esp32-wroom-32e.md), section 3.1, lists the vendor routine `dactrig` for
all newer chips, and the roadmap said that their libraries "have the playback routine". The name is there, but on C2, C5, C6, C61, H2,
H21, H4 and S31 the routine only fills memory and writes no control register. Only S2, S3 and C3 have a working one [C, E32; E33 says the
same for the chips it covers: C3, C2, C5, C6, C61, H2 and S31].

### 3.4 Processor time

For this note the unchanged `zb_demod.c` was compiled for RISC-V and run in a small simulator on synthetic noise. This counts
**instructions, not cycles**, so a real chip needs more. It is a calculation [I]. The simulator is not in the repository, so the count cannot
be repeated from here.

| Demodulator setting | Instructions per 64 us block, average |
|---|---|
| Two search phases (default) | 12,640 |
| One search phase, about 2 dB less sensitive ([M4a](../measurements/M4a-demod-on-chip.md)) | 9,545 |

Share of the time of one core, demodulator only, best case [I]:

| Chip | Two phases | One phase | Meaning |
|---|---|---|---|
| ESP32-H2, 96 MHz | 206 % | 155 % | Not possible with this code |
| ESP32-C2, 120 MHz | 165 % | 124 % | Not possible with this code |
| ESP32-C3, C6, C61, 160 MHz | 123 % | 93 % | Nothing useful is left for the rest |
| ESP32-C5, 240 MHz | 82 % | 62 % | Conceivable, but one core has to do everything |
| ESP32-S31, 320 MHz, per core | 62 % | 47 % | Comfortable |
| ESP32-S2, 240 MHz | about 75 % or more | about 58 % or more | Taken from the S3's measured cycles; the S2's core is slower per MHz |

- For comparison, the original ESP32 works at 88 % of one core, but it has a second core for the rest
  ([M16](../measurements/M16-esp32-rcp.md)) [C].
- **One core is a harder limit than the clock** [I]. The S3's radio loop never lets an interrupt in. On one core the UART, Spinel, channel
  access and waveforms would have to fit between the blocks. At 921600 baud an octet arrives every 10.9 us.
- **Fewer samples are not automatically cheaper.** The project zsdr has a software 802.15.4 radio for the S3 that works at 4 MS/s. It
  needs about 40 cycles a sample, some 70 % of a core, with the capture on the other core [C, E28]. That is about 10,240 cycles per 64 us,
  hardly less than the 11,440 here [I].
- **Software 802.15.4 on another Espressif chip exists in parts.** The project rvuos sends frames made of samples from an ESP32-C6, a
  second radio acknowledges those addressed to it, and the C6 captures the acknowledgement as raw samples. A tool off the chip decoded it,
  13 of 13 times [C, E33]. No complete software receiver or gateway on such a chip was found [N].

### 3.5 Memory

What is left for the program and its data after the capture memory [I, from E25 to E27]:

| Chip | Left | Remark |
|---|---|---|
| ESP32-S2 | About 256 KB | The program fits. **The acknowledgement does not**, see below |
| ESP32-C2 | About 128 KB | Too little for today's image and heap |
| ESP32-C3 | About 128 KB with two blocks for capture | Needs a much smaller image |
| ESP32-C61 | About 192 KB | Tight |
| ESP32-C5, C6 | About 256 KB | Enough, but see section 4 |

**The S2's extra problem.** Upstream reserves three banks of 16 KiB for capture and leaves the fourth to the system [C, E26,
`esp32s2/receiver.c`]. A finished acknowledgement needs 55 KiB. It does not fit beside two receive banks even if all four can be used, so
the only core would have to refill the memory while it is being sent [I]. The 55 KiB hold for 40 MS/s. At 16 MS/s it would be 22 KiB, if
the S2's playback can run at that rate [N]. The stepped tone of the original ESP32 and the DC register of 3.3 would avoid that memory.
Whether the S2 can do either was not found [N].

### 3.6 Verdict per chip

| Chip | Verdict | What it would need |
|---|---|---|
| ESP32-S3 | Works | – |
| ESP32 | Works on the bench | Section 5 |
| ESP32-S2 | Not tried, doubtful [I] | Proof of capture without gaps and of transmit on air; a design for one core; another way to hold acknowledgements |
| ESP32-C3 | Not practical with today's code [I] | A demodulator at about half the cost; an image in about 128 KB; a design for one core. Playback exists, but is overdriven after a cold start (3.3) |
| ESP32-C61 | Not practical with today's code [I] | A cheaper demodulator for another sample rate; a design for one core; proof of transmit, which nobody has shown but which the DC register makes likely (3.3). Processor time and the single core decide |
| ESP32-C2 | Cannot work with this design [I] | Time, memory and transmit are all missing |
| ESP32-C5, C6, H2, H21, H4, S31 | Not useful [I] | Use their own 802.15.4 radio |
| ESP32-P4 | Cannot work [C, E26] | It has no radio |

## 4. Chips with a real 802.15.4 radio

- ESP-IDF 6.1.1's RCP example lists C5, C6, H2, H21, H4 and S31 [C, E24]. The roadmap named only C6 and H2 until this note.
- It is an example in source form that has to be built, not a finished file. In ESP-IDF 6.1.1 the H21 and H4 are only preview targets
  [C, E24].
- It is the same kind of device as this gateway: an OpenThread radio co-processor. Its default is a UART at 460800 baud, not 921600 [C, E24].
- Earlier reports for Zigbee2MQTT's zoh with it were mixed ([research/04](04-ha-integration.md), section 2.7) [C]. Not checked again.
- **For the ESP32-C6 there is something that fits better.** Ziggurat has firmware for it that contains the whole stack. ZHA then talks to
  the chip over its serial port, with nothing else to install [C, E37]. That is what goal 2 wishes for. The person builds it with ESP-IDF,
  and Ziggurat's README recommends the form with the stack on the host [C, E37]. It is also noted in [research/04](04-ha-integration.md),
  section 5.
- zsdr also has an app that makes an ESP32-C6 a Zigbee coordinator with the serial protocol of Texas Instruments sticks, meant for
  Zigbee2MQTT and zigpy-znp [C, E28]. It uses the chip's own radio. It belongs to goal 2 rather than here.
- This project exists because the ESP32-S3 has no Zigbee radio, and the README already recommends a chip with a real one to anybody who
  needs a dependable network [C]. The software radio would take away hardware acknowledgements and most of the processor for no gain [I].
- One use remains: an ESP32-C6 is a good independent **test partner** for this gateway [I]. zsdr tests its S3 radio that way [C, E28].

## 5. What a second target costs in this repository

| Target | Work | Size |
|---|---|---|
| S3 board that meets 2.1 | Measurements only | Small |
| S3 board with another bridge | A test, then a list of USB IDs in the profile and its tests | Small |
| S3 board with 8 MB flash | Build variant, release target, second profile, a way to tell S3 builds apart | Medium |
| S3 board with only its own USB port | As for 8 MB, plus a second transport, another reset path and new timing measurements | Large |
| The original ESP32, to a release | See below | Medium, mostly measuring |
| Another chip | Radio driver for both directions, project, partition table, board code, profile, release and CI entries, all measurements | Very large |

- Releases can already carry several targets (`TARGETS` in `scripts/ci/release_assets.py`), and the app has a table of profiles [C]. So
  step 3 of the roadmap's plan is largely built.
- Step 1 of the plan (everything board-specific in one place) is not done. UART pins, version text, flash settings, release
  target and profile are in five places [C].
- The original ESP32 has its own radio loop next to the S3's; about 500 lines are in both ([M16](../measurements/M16-esp32-rcp.md)) [C].

**What the original ESP32 still lacks** [C, M16 and M17, "Not shown"]: a cleared transmit level, a busy channel, a router, distance, ZHA, a
long run under load, and Home Assistant on Linux. Two more points were found in the source [C]:

- `docs/DEVELOPMENT.md:631` asks for "a channel list". The option `SDR_RADIO_ESP32_TX_CHANNEL` takes only none, one channel or any.
- The committed defaults use a weaker level (tone 28, baseband 0) than the one that worked with the paired device. A release built from
  them would use the weak one [I].

**"Supported" is not defined** in the parts of the repository that were read [N]. Proposal [I]: a board is supported when

1. the released image starts on it, and 1,000 frames each way and the acknowledgement timing were measured;
2. a Zigbee device and a router stayed joined for at least 24 hours;
3. first installation, update, return and a power cut were tried on a Home Assistant machine;
4. its transmit level and spectrum were compared with the reference board.

## 6. What was not found out, and the test that would settle it

| # | Question | Test |
|---|---|---|
| 1 | Can one core at 240 MHz do everything? | Not by a build option: the radio loop masks interrupts for good, and UART, Spinel, channel access and the waveforms run on the other core, so they would never run [C, `docs/RCP-FIRMWARE.md`, "Structure"]. First step: measure the load of core 0 (experiment 2 of [research/11](11-zha-without-ziggurat.md)) and compare it with the 22 % left on core 1. Only if that could fit: a redesign that cuts this work into pieces between the blocks. A failure speaks against that design only. A success keeps the S2 open, not the chips at 120 and 160 MHz |
| 2 | Does the released firmware work with a CP2102N on an S3 board? | DevKitC-1 N16R8: 20 frames each way, then connection test, rehearsal and update, on macOS and on a Linux Home Assistant machine. Use a port of the machine itself, no hub, and count port drops. Confirm the refusal of 2.3 on the Home Assistant machine; a Mac does not refuse. The same for a CH340 board, if one with 16 MB is found |
| 3 | Does a board without PSRAM work? | The same bench run on a WROOM-1 N16. No such board was found [N], so it may need a bare module on a carrier. PSRAM is switched off in the build, so little is expected from it [I] |
| 4 | Does the 16 MB image really not start on 8 MB, and does an 8 MB build? | Write both to an 8 MB board and read the version |
| 5 | Does the S3's own USB port stay up beside the radio, and does it disturb it? | Test build with a USB transport; compare missed frames, acknowledgement timing and loop load with UART0 on the same board |
| 6 | Does that port survive a reset from the host? | Reset it on Linux through DTR and RTS; watch the device number and the open port |
| 7 | What does the app do with 16 MB octal flash? | Try it on a WROOM-2 N16R8V, or add a check of the flash type first |
| 8 | Real cycles on RISC-V chips and the S2 | The demodulator's self-test with synthetic samples, radio off, on any such board |
| 9 | Is a demodulator at 8 MS/s good enough, and cheaper? | Host bench first: drop every second sample, measure the error rate, then count again. The only change seen that could bring back the C3 and C61 |
| 10 | S2: capture without gaps, and transmit on air? | First the ring test of [research/09](09-esp32-wroom-32e.md), receive only. Then a tone at the lowest level with a second board listening |
| 11 | Range and level per antenna | A calibrated instrument, or a fixed setup with a reference board |

Not settled by reading: why the two C5 projects disagree, the reset circuit of the Waveshare DEV-KIT-N16R8, and which small
boards bring out GPIO43 and GPIO44.

## 7. Proposed next step

| Step | Content | Size | Done when |
|---|---|---|---|
| **1. Next** | Test 2 alone, on a DevKitC-1 N16R8. No code | Small: one board and one measurement note | The board table has one more row with results |
| 2 | Accept more USB IDs for a new board (CP210x, CH340 family); correct the documents in section 8 | Small: one profile field, its check, texts and tests | A DevKitC-1 can be installed from Home Assistant |
| 3 | The original ESP32: the open measurements of section 5 | Medium | It can be released, or the reason why not is written down |
| 4, optional | Test 1, one core on the S3 | Small for the load of core 0, medium or more for the redesign; not released | It is known whether the S2 stays a candidate |
| 5, only if wanted | The S3's own USB port, starting with tests 5 and 6 | Large | A board without a bridge works from first installation to update |

**To decide**, by the owner

1. Does a board key name a product or a build?
2. What does "supported" require, and is one unit of a board enough?
3. Should the app ever install Espressif's RCP on other chips, or should the documentation only point to it?
4. For an ESP32 release: which channels and which transmit level?

## 8. Corrections this note suggests

ROADMAP.md was corrected together with this note. The others are still to be done.

- **ROADMAP.md, table of groups:** C5, H21, H4 and S31 also have a real 802.15.4 radio.
- **ROADMAP.md, "Chips tried so far":** the last row became one row for each verdict of 3.6. The statement that the libraries
  of these chips have the playback routine was removed, because a working one exists only for S2, S3 and C3.
- **research/09, section 3.1:** say that `dactrig` does nothing useful on C2, C5, C6, C61, H2, H21, H4 and S31.
- **HOME-ASSISTANT.md, requirements:** say that the new-board job refuses a bridge other than `1A86:55D3` where the system reports its ID.
- **DEVELOPMENT.md:631:** "a channel list" does not match the build option.
- **research/10, section 6:** it still speaks of the app and the release as not adapted. M17 measured the adapted app.

## 9. Sources

**This repository**, at `cee48dd`: the files and notes named in the text. App files without a path are in
`host/gateway_firmware/gateway_firmware/`.

**Outside.** Most product pages were read through a tool that summarises them. Source files, module data sheets and the DevKitC-1
schematic were read directly.

| | Source |
|---|---|
| E1 | https://raw.githubusercontent.com/espressif/esp-idf/v6.1.1/components/spi_flash/esp_flash_spi_init.c, lines 581-595 |
| E2 | https://docs.espressif.com/projects/esp-idf/en/stable/esp32s3/api-guides/flash_psram_config.html |
| E3 | https://raw.githubusercontent.com/espressif/esp-idf/release/v6.1/components/esp_hw_support/port/esp32s3/Kconfig.xtal |
| E4 | https://documentation.espressif.com/esp32-s3-wroom-1_wroom-1u_datasheet_en.pdf (v1.8) |
| E5 | https://documentation.espressif.com/esp32-s3-mini-1_mini-1u_datasheet_en.pdf (v1.7) |
| E6 | https://documentation.espressif.com/esp32-s3-wroom-2_datasheet_en.pdf (v1.7) |
| E7 | https://docs.espressif.com/projects/esp-dev-kits/en/latest/esp32s3/esp32-s3-devkitc-1/user_guide_v1.1.html |
| E8 | https://dl.espressif.com/dl/schematics/SCH_ESP32-S3-DevKitC-1_V1.1_20221130.pdf |
| E9 | https://docs.waveshare.com/ESP32-S3-DEV-KIT-N8R8 |
| E10 | https://docs.espressif.com/projects/esp-dev-kits/en/latest/esp32s3/esp32-s3-devkitm-1/user_guide.html |
| E11 | https://wiki.seeedstudio.com/xiao_esp32s3_getting_started/ |
| E12 | https://raw.githubusercontent.com/espressif/arduino-esp32/master/boards.txt |
| E13 | https://raw.githubusercontent.com/Xinyuan-LilyGO/T-Display-S3/main/README.md |
| E14 | https://docs.m5stack.com/en/core/CoreS3 |
| E15 | https://docs.waveshare.com/ESP32-S3-Nano |
| E16 | https://docs.m5stack.com/en/core/StampS3 |
| E17 | https://learn.adafruit.com/adafruit-qt-py-esp32-s3.md |
| E18 | https://raw.githubusercontent.com/torvalds/linux/master/drivers/usb/serial/cp210x.c |
| E19 | https://docs.espressif.com/projects/esp-idf/en/stable/esp32s3/api-guides/usb-serial-jtag-console.html |
| E20 | https://docs.espressif.com/projects/esp-idf/en/stable/esp32s3/api-guides/usb-otg-console.html |
| E21 | https://raw.githubusercontent.com/espressif/esp-idf/release/v6.1/components/esp_phy/Kconfig |
| E22 | https://github.com/espressif/esptool/tree/v5.7.0/esptool (`loader.py`, `reset.py`, `targets/esp32s3.py`) |
| E23 | https://raw.githubusercontent.com/espressif/esp-pylib/v1.2.1/esp_pylib/constants.py |
| E24 | ESP-IDF v6.1.1: https://github.com/espressif/esp-idf/tree/v6.1.1/examples/openthread/ot_rcp (`README.md`, `main/esp_ot_config.h`); `components/soc/*/include/soc/soc_caps.h`; `components/esp_system/port/soc/*/Kconfig.cpu`; `tools/idf_py_actions/constants.py` (targets) |
| E25 | Chip data sheets, first pages, at https://documentation.espressif.com/: `esp32_`, `esp32-s2_`, `esp32-s3_`, `esp8684_` (the C2), `esp32-c3_`, `esp32-c5_`, `esp32-c6_`, `esp32-c61_`, `esp32-h2_` and `esp32-s31_datasheet_en.pdf` (the last one preliminary) |
| E26 | ESP-SDR at `1e8715f`: https://github.com/ESPARGOS/esp-sdr (`README.md`, `docs/iq-stream.md`, `main/targets/*`, `main/families/c5_c6_c61/receiver.c`) |
| E27 | The same, `docs/how-it-works.md` |
| E28 | zsdr at `85de6c4`: https://github.com/cyber-murmel/zsdr (`doc/samples/rings-c5-diag.md`, `doc/samples/transmit.md`, `doc/samples/paced.md`, `doc/dev/transmit-registers.md`, `doc/dev/_registers-esp32c6/12-front-end.md`, `doc/modem/_ieee802154/` with `04-limits.md`, `apps/zstack/README.rst`) |
| E29 | https://github.com/jochenhammes/esp32-sdr-trx at `2932ca3`, `docs/research/C3-TX.md` |
| E30 | https://github.com/EON23/espsdrtx at `7f4301c`, `README.md`, `src/hardware/esp32c6/README.md` |
| E31 | https://github.com/chenhlSH/esp-sdr-rs at `b92b368`, `docs/development-log.md` (in Chinese), lines 152-153 |
| E32 | `librftest.a` of each chip in Espressif's PHY libraries as shipped with ESP-IDF v6.1.1, symbols and disassembly: https://github.com/espressif/esp-phy-lib |
| E33 | https://github.com/SupraSummus/rvuos at `a120588`, `user/radio/esp32c6/hw/dump.md`, lines 289-300 and 376-424, and `user/radio/esp32c6/hw/phy.md`, lines 216-240 |
| E34 | https://www.wemos.cc/en/latest/s3/s3.html |
| E35 | https://www.olimex.com/Products/IoT/ESP32-S3/ESP32-S3-DevKit-Lipo/open-source-hardware |
| E36 | https://raw.githubusercontent.com/torvalds/linux/master/drivers/usb/serial/ch341.c |
| E37 | https://github.com/zigpy/ziggurat at `b7a6a29`, `README.md`, "Ziggurat on device" |

ESP-SDR, zsdr and esp-sdr-rs are under GPL-3.0. Facts were read from them; no code was taken.
