# M2: can Wi-Fi run in parallel with the SDR?

Date: 2026-12-25. Desk analysis of 19 serial logs (`x.log` is only a task dump) left by an experiment run that was stopped before it was written up.
No new measurement was made for this document. The purpose of each run is reconstructed from the firmware source.

**Verdict: TIME-SLICED ONLY for independent channels (as tested, 8 to 21 ms Zigbee-deaf per Wi-Fi beacon wake and 35 to
116 ms per scan slot). Simultaneous *reception* is real, but only when one LO setting serves both receivers.**

**For the product: use a second ESP as the network bridge.** Off-channel Wi-Fi on the same chip looks unsuitable for
gateway traffic, but that is an estimate: no association or TCP traffic was ever tested. A shared LO is promising for
reception and otherwise unproven.

Labels: **[M]** measured, with `log:line` in `m2-logs/`; **[C]** arithmetic on measured values; **[I]** inferred.

## Setup

- Firmware `firmware/bringup_coex`, ESP-IDF 6.1.1, NoModem `esp_sdr`, on the M1 board. SDR loop on core 1 with interrupts
  masked, Wi-Fi driver on core 0.
- **Six firmware builds were used** (`app elf` line of each log). The source in the tree matches only the last one,
  `3c3e3fd30` (SHA-256 of `build/bringup_coex.elf` checked): logs 13-zb, 14, 15, 16. For older logs, field meanings come
  from the current source and could differ in detail. One difference is visible: in log 03 the shift direction of mode
  `S` is the opposite of later logs, so 03 is only a probe.
- Wi-Fi was started as an **unassociated** station. No network was joined, so no unicast or TCP traffic was carried.
- Copies in `m2-logs/`: MAC addresses removed, AP identifiers replaced by `ap01`..`ap07`, NUL bytes stripped. Line
  numbers are unchanged. The logs contain no SSIDs.

### Commands and modes

| Command | Does |
|---|---|
| `wifi 1/0`, `sdr`, `mem` | Start/deinit the driver; init the SDR and calibrate LO readback; print heap |
| `sniff 1` | Promiscuous mode; counts frames Wi-Fi delivers (`beacons`, `mgmt`, `data`) |
| `sim` | A SDR alone, B scan alone, C both with SDR tuned once, D both with SDR retuned before every 50 ms window |
| `share N s ch MODES` | BLE test signal. W Wi-Fi alone; S shared LO, Wi-Fi AGC; F shared LO, gain 64; N SDR on its own LO; O SDR sets the shared LO; P as S with the wrong shift (control) |
| `zb N s MODES` | Zigbee ch 13 (2415 MHz). N LO on 2415; P Wi-Fi on ch 2 (2417 MHz), Zigbee recovered 2 MHz off centre by digital shift, Wi-Fi AGC; Q as P with gain 64; O as Q but the SDR sets 2417 |
| `slice` | One Wi-Fi scan slot, then listening; odd cycles are controls without Wi-Fi |
| `handback` | What makes Wi-Fi hear again after the SDR moved the LO |
| `wake` | Imitates power save: give the radio to Wi-Fi before each beacon of one AP, then take it back |
| `canary` | Does Wi-Fi write into the SDR banks? |

`CYC` fields in us: `give` hand to Wi-Fi, `scan` the slot, `stop` driver stop, `take` SDR retune, `deaf` total.
`ZGB` fields: `zb_sfd` headers detected, `zb_ok`/`zb_bad` FCS result, `cost` average/max cycles per 64 us block
(budget 15,360), `miss` blocks lost. `lo` is read back from the PLL, whoever wrote it.

BLE advertising serves as a frequent test signal, because Zigbee traffic here is a few frames per minute.

## 1. Linking, booting, memory

It links, boots and runs with both drivers, in either start order [M 00:55-113, 14:55-104].

| Point | Free internal heap, bytes | Source |
|---|---|---|
| Boot | 116,892 | [M] 00:56 |
| Tasks and UART up | 97,420 | [M] 00:58 |
| Wi-Fi started | 58,112 (**Wi-Fi costs 39,308**) | [M] 00:90 |
| SDR added | 57,868, largest block 31,744 | [M] 00:113 |
| Lowest seen (SoftAP run) | 49,140 | [M] 15:143 |
| After Wi-Fi deinit | 96,568 | [M] 14:148 |

- The 192 KiB bank region (0x3FCB0000 to 0x3FCE0000) is absent from the heap list, and Wi-Fi changed **0 of 49,152
  words** in it over 4 scans [M 14:111].
- **This image is smaller than the product.** It omits the 40 KiB transmit table (M1). Static RAM ends at 0x3FCA5930,
  42,704 bytes below the banks, so the table would leave about 1.7 KiB there and **16,908 bytes (16.5 KiB) of heap in total** [C].
  TCP/IP was not started either. Same-chip Wi-Fi would need memory work first [I]. Untried options: smaller Wi-Fi
  buffers, and the 2 MB of PSRAM, which is switched off.

**Start and stop side effects:**

- Starting Wi-Fi moves the LO to 2412 MHz: BLE count 222, then 0, then 266 after a retune [M 14:66, 99, 103].
- Stopping Wi-Fi powers the radio down. LO readback is nonsense and a retune does not recover it until the PHY is
  enabled again [M 14:121-134].

## 2. Simultaneous operation

### Far-apart frequencies: no

| SDR on 2480 MHz, 6 rounds of 12 to 14 s | BLE packets/s | APs per scan | Source |
|---|---|---|---|
| A: SDR, Wi-Fi started but idle | 26.8 | - | [M] 02:98-166 |
| B: Wi-Fi scan alone | - | 5.1 | [M] 02:101-169 |
| C: both, SDR tuned once | **0.4** | 4.9 | [M] 02:104-172 |
| D: both, SDR retunes every 50 ms | 17.3 | **3.1** | [M] 02:108-177 |

Whoever tunes last owns the radio:

- In C, 238 of 240 SDR windows per round were not on 2480 MHz. In a traced scan the LO was on 2480 MHz in 5 % of
  samples, then stepped through the Wi-Fi channels [M 01:99-100].
- With the LO on 2480 MHz, promiscuous Wi-Fi received **0 beacons in 72 s** (all six A runs).
- Clean control, Wi-Fi "on" channel 1: 45.2 beacons/s; SDR moves the LO to 2480: **0.0**; `set_channel` to the same
  channel: 46.8 [M 09:100, 102, 104]. The driver does not notice that its LO was moved.
- The cause is the frequency, not the SDR taking the radio away: with the LO set to 2415 MHz *by the SDR*, Wi-Fi still
  delivered 6 to 20 beacons/s (mode N below).

### Same frequency: reception is truly shared

| Shared LO, gain set as noted | Result | Source |
|---|---|---|
| Wi-Fi on ch 1, beacons/s, Wi-Fi alone vs SDR also capturing (AGC) | 44.5 vs **45.2** (6 pairs) | [M] 04:179-202 |
| Repeat | 34.6 vs 34.3 (3 pairs); 27.5 with gain forced to 64 | [M] 05:98-115 |
| BLE 4 MHz off centre: own LO vs shared, gain 64 | 45.6 vs **44.6** packets/s (8 runs) | [M] 04:98-177 |
| Same, Wi-Fi AGC | 33.5 packets/s (27 % fewer) | [M] 04 |
| Wrong-direction shift (control) | 0 | [M] 04 |

**No single gain setting is shown to be free for both sides:**

- AGC: Wi-Fi unaffected. BLE lost 27 % in log 04, but nothing in log 15 (48.1 vs 47.5 packets/s, before SoftAP)
  [M 15:98-112].
- Gain 64: BLE unaffected. Wi-Fi beacons in log 05 were 407/292/339 alone and 283/284/261 with gain 64. The first
  difference coincides with a general drop in level, so the cost lies somewhere between about 3 and 23 % [C].

The hardware feeds one down-converted signal to both the Wi-Fi demodulator and the sample dump. The SDR sees about
+-8 MHz around the LO and selects the Zigbee channel digitally.

Limits of that evidence:

- The two halves were measured **separately**: Wi-Fi reception on ch 1 with no BLE in range, BLE decoding on ch 3
  where no Wi-Fi was audible. Zeros in the `share ... 3` runs therefore say nothing about loss.
- `zb` is the only test with both decoders producing output at once.

### Zigbee and Wi-Fi decoded at once

Seven rounds of N, Q, P, 100 s each [M 13-zb:104-578]:

| Mode | LO | SFD per round | Valid FCS per round | Beacons/s, mean |
|---|---|---|---|---|
| N | 2415 | 1, 3, 8, 3, 9, 151*, 12 | 0, 0, 6, 0, 2, 148*, 7 | 10.1 |
| Q | 2417, gain 64 | 7, 11, 7, 4, 4, 8, 10 | 3, 8, 3, 2, 2, 7, 8 | 11.1 |
| P | 2417, AGC | 8, 11, 6, 7, 123*, 9, 14 | 2, 5, 3, 2, 117*, 5, 13 | 6.4 |
| W | 2417, SDR idle | - | - | 5.0 to 7.1 |

\* A strong device nearby sent bursts of 10-byte MAC commands that look like Beacon Requests, probably the thermostat
in pairing mode [I]. Excluding those two rounds: N 15 valid of 36 SFDs, Q 33 of 51, P 30 of 55.

- **Both decoders really worked in the same 100 s windows.** Counters are cleared before each window, and the SDR was
  sampling for 99.87 of 100.07 s, so the beacons did arrive while it was receiving.
- **The SDR cost Wi-Fi nothing measurable here:** P heard 6.4 beacons/s, against 5.0 to 7.1 with the SDR idle (W), both
  with AGC.
- **This was not normal Wi-Fi reception.** Scans found APs only on channels 1 and 11 [M 02:178-185]. The beacons counted
  here are channel 1 leaking into a receiver 3 to 5 MHz off: 5 to 11/s instead of about 45/s. That also explains why
  Wi-Fi "still works" in mode N at 2415 MHz [I].
- **Loss from sequence numbers** [C]. Most frames come from one sender with a running MAC sequence number, as in M1.
  Numbers between the first and last one heard in each window:

  | Mode | Rounds 1 to 5: heard / valid / sent | Rounds 6 and 7: heard / valid / sent |
  |---|---|---|
  | N | 23 / 8 / 49 | 12 / 7 / 14 |
  | Q | 29 / 16 / 37 | 10 / 8 / 11 |
  | P | 32 / 12 / 56 | 22 / 18 / 26 |

  This flatters all modes a little, because windows start and end on a heard frame. In M1, without Wi-Fi, the same
  method gave 29 / 15 / 39. So reception with Wi-Fi running is of the same order; most loss is the weak signal and the
  simple receiver. In the last round, mode P received 13 of 14 frames, all 13 valid.
- **Unexplained gap:** nothing was decoded from that sender from 1372 to 1709 s, while its sequence number advanced by
  45. The gap spans modes P, N and Q and starts 84 s before the burst.
- Do not rank N, Q and P. Traffic was uncontrolled, frame counts are small, and signal levels changed by more than
  10 dB during the run (mean beacon RSSI -75.5 to -57.8 dBm).
- `13-zb-invalidN` ran an older build without M1's DC and seam fixes in mode N. Not used.
- `16-zbO`: 100 s in mode O gave 0 SFDs, although it should equal Q for the SDR. Single run, cut off, unexplained [M 16:99].
  The gap above shows that 100 s of silence also occurs in other modes, so this is no evidence of a fault in mode O.

### CPU load

- Zero missed blocks and zero stalls in all logs: 73.8 million blocks, 4,724 s of listening [M, all logs].
- Zigbee block cost with Wi-Fi started: average 12,072 at most, peak 13,971 of 15,360 [M 13-zb:196, 510].
- The highest cost in any log is 14,352, a BLE run with an older build [M 02:131].
- Wi-Fi was lightly loaded. Behaviour under TCP load is unknown.

### Wi-Fi transmission

- With the SoftAP on, strong blocks rose from 60 to about 328 per second [M 06:100, 115-133]: about 17 ms/s, or 1.7 %
  of the time, consistent with our own beacons blinding the SDR [C, I].
- BLE decoding fell from 47.5 to 35.5 packets/s in run 15 but only 36.8 to 34.3 in run 06. Off and on were not
  interleaved, so the size of the effect is not established.
- **Hazard:** the strong blocks also appear with the LO moved to 2426 MHz (mode N, 06:113-131). The driver then probably
  transmits off its channel [I]. Never leave SoftAP or any Wi-Fi transmission enabled while the SDR owns the LO.

## 3. Time-slicing

### Scan slots

Times in ms, means over all Wi-Fi cycles [M]:

| | Driver kept running, 30 ms slot | Driver stopped and started, 30 ms slot | Kept running + `set_channel`, 110 ms slot |
|---|---|---|---|
| Log | 07 | 08 | 11 |
| Cycles (plus equal controls) | 150 | 120 | 150 |
| give | 0.031 | 4.98 | 0.546 |
| scan | 31.4 | 31.4 | 111.1 |
| stop | - | 2.62 | - |
| take (max) | 4.08 (7.31) | 4.50 (7.17) | 4.05 (7.21) |
| **Zigbee-deaf (max)** | **35.5 (38.4)** | **43.5 (49.6)** | **115.7 (119.0)** |
| BLE packets after slot vs control | 12.9 vs 12.8 | 13.0 vs 12.7 | 8.7 vs 8.6 |
| Channel 1 slots that found an AP | **0 of 50** | 31 of 40 | 50 of 50 |
| Channel 11 slots that found an AP | 33 of 50 | 33 of 40 | 50 of 50 |

- **Reliability: 420 of 420 hand-offs succeeded.** No API error, LO back on 2480.00 MHz, gain 64 throughout, no missed
  block, heap constant within each run, heap integrity good.
- **No drift:** first and last quarter of each run agree within 1 % for deaf time. Runs lasted minutes only.
- The SDR's gain and tuning survive because `take` sets both again, not because Wi-Fi preserves them.
- The 0 of 50 is the stale-LO problem from section 2. `set_channel` before the slot fixes it, for about 0.5 ms.
- With that fix, slots find as many APs as uninterrupted scanning: 4.84 vs 4.75 on ch 1, 1.62 vs 1.5 on ch 11.
- `phy: error: pll_cal exceeds 2ms!!!` appears in several logs. It coincides with some slow retunes (about 7 ms).
  No failed tune followed while the PHY was enabled.

### Beacon wakes

300 wakes per row, one per 102.4 ms, AP at -72 to -81 dBm [M 12:99-120]. `lead` is how early the radio is handed over.

| Lead | Fast PLL lock | give / take, ms | Deaf per wake, ms | Listening | Beacons caught |
|---|---|---|---|---|---|
| 5 ms | yes | 0.62 / 0.41 | 9.2 | 90.9 % | 69 (23 %) |
| 8 ms | yes | 0.62 / 0.41 | 10.1 | 90.0 % | 192 (64 %) |
| 8 ms | no | 0.62 / 3.95 | 12.4 | 87.7 % | 264 (88 %) |
| 20 ms | yes | 0.62 / 0.41 | 20.7 | 79.6 % | 276 (92 %) |

- Fast lock cuts the retune from about 4 ms to 0.41 ms with no visible loss in BLE decode rate per listening second.
- **Switching is not the bottleneck; beacons are missed after short leads.** The AP was heard at nearly every interval
  while Wi-Fi kept the radio.
- **Part of this comes from the test firmware.** `lead` counts back from the time the receive callback ran, which is the
  *end* of the beacon. A beacon of typical size lasts 2 to 3 ms at 1 Mbit/s [I; length not logged], and the hand-over
  takes 0.6 ms. A 3 ms lead therefore hardly ever covers the start of the beacon, and 5 ms leaves 1 to 2 ms of margin.
  The remaining misses at 8 ms and more are not explained.
- Shorter runs in logs 09 and 10, fast lock except where noted:

  | Lead | 3 ms (no fast lock) | 3 ms | 6 ms | 12 ms | 25 ms | 50 ms |
  |---|---|---|---|---|---|---|
  | Caught | 2 of 50 | 5 of 50 | **31 of 40** | 36 of 40 | 38 of 40 | 40 of 40 |
  | Deaf, ms | 12.6 | 8.8 | **7.7** | 12.9 | 25.6 | 50.3 |

  [M 09:110, 115; 10:99, 104, 109, 114]. The 6 ms run beat the 8 ms row above (78 % vs 64 %), so the catch rate varies
  between runs and the 8 ms figure is not a limit.
- A missed beacon costs more than a caught one, because the firmware then waits 5 or 6 ms longer. At 8 ms lead a caught
  beacon cost 8.2 ms and a missed one about 13.4 ms [C]. Better wake timing could go below the figures here [I].
- 64 % vs 88 % at the same lead was measured at different signal levels, so it does not show an effect of fast lock.

## 4. What this means for a Zigbee coordinator

An ACK is due 192 us after a frame. **Every frame that touches a deaf window is lost**, however fast the switch is. Even
give plus take alone (about 1.03 ms) is five times the ACK deadline.

### (a) Station that only keeps its association

| Case | Zigbee listening | A 50-byte frame plus ACK (2.3 ms) is hit |
|---|---|---|
| Every beacon, 8 ms lead (misses 36 % of beacons) | 90.0 % [M] | 12 % [C] |
| Every beacon, 20 ms lead | 79.6 % [M] | 22 % [C] |
| Every third beacon (DTIM 3), 8 ms lead | about 97 % [C] | 4 % [C] |
| Every third beacon, 20 ms lead | about 93 % [C] | 7.5 % [C] |

The DTIM 3 rows assume the same catch rate as above: at 8 ms lead about a third of the wakes would still miss the beacon.
Real association adds keep-alives, broadcast traffic after DTIM beacons, rekeying and rescans; none was measured.

MAC retries help with short gaps only. Four attempts span very roughly 10 to 20 ms [I]: a 10 ms gap can often be bridged,
a 35 to 116 ms scan slot cannot. A sleepy device whose attempts all fail reports a lost parent poll.

**Marginal**, and it carries no gateway data.

### (b) Station carrying Spinel over TCP

Not measured. Estimate [I], assuming each exchange (wake, data, Wi-Fi ACK, TCP ACK) needs 5 to 12 ms of radio:

| Exchanges per second | Zigbee-deaf |
|---|---|
| 10 (batched, adds up to 100 ms latency) | 5 to 12 % |
| 20 | 10 to 24 % |
| 50 (joining, bursts) | 25 to 60 % |

The 160-byte frame itself is well under 1 ms of air time; hand-over, settling and waiting for the AP dominate. The
loss is also badly timed: **each received Zigbee frame triggers Wi-Fi traffic just when the device's next frame is due.**

**Judged unsuitable** for a dependable coordinator when the channels are independent [I]. This rests on the estimate
above, not on a test.

### (c) Shared LO, no hand-offs

Zigbee channels lie 2 MHz below a Wi-Fi centre for every pair "Zigbee = Wi-Fi + 11" (1/12, 6/17, 11/22). The +-2 MHz
receiver tested here would fit without retuning. Reception on a shared LO is measured (section 2); the whole gateway
is **unproven**, with serious open problems [I]:

- The AP's own transmissions cover the Zigbee channel, and its channel must never change.
- The SDR is deaf during every Wi-Fi transmission. Wi-Fi hardware sends its ACKs by itself, 10 us after a frame, and may
  collide with an SDR transmission.
- Transmitting Zigbee 2 MHz off the LO, and returning the transmitter to Wi-Fi afterwards, was not tested.

### Comparison

| | Same chip, off-channel | Same chip, shared LO | Second ESP, serial to TCP |
|---|---|---|---|
| Zigbee listening while idle | 80 to 97 % | up to about 100 % minus Wi-Fi TX [I] | 100 % minus own Zigbee TX |
| Under gateway load | 40 to 95 % [I] | unknown | unchanged |
| Channel choice | free | tied to the AP | free |
| RAM on the radio chip | 16.5 KiB heap left before TCP/IP [C] | same | no Wi-Fi cost |
| Status | **not recommended** [I] | **unproven** | **recommended** |

The second ESP also transmits at 2.4 GHz nearby, so give it distance and a Wi-Fi channel away from Zigbee. A classic
UART link at 921600 baud needs about 1.8 ms per 162-byte frame. Ziggurat (the ZHA route) states that Wi-Fi RCP links
are unsupported (`docs/research/04-ha-integration.md`); a wired bridge avoids that. The bridge itself was not tested.

## 5. Not tested

- Association to a real AP, DHCP, TCP throughput or latency, power-save signalling, DTIM greater than 1.
- Any 802.15.4 transmission or ACK with the Wi-Fi driver loaded; any joined Zigbee device.
- Zigbee reception during time-slicing: section 3's receiver counts are BLE on 2480 MHz.
- A Zigbee baseline without Wi-Fi in the same session (M1's was taken earlier).
- SoftAP reachability: no client or second receiver checked its beacons.
- Runs longer than about 36 minutes; temperature drift; the product image with transmit table and TCP/IP.

**Most valuable follow-up:** the shared-LO case with real traffic. Associate to an AP on channel 1, run the SDR on Zigbee
channel 12 without retuning, exchange 160-byte TCP messages at 0, 10 and 50 per second, and count numbered frames from a
known 802.15.4 transmitter. That decides whether any same-chip Wi-Fi gateway is worth pursuing. It is not needed for
the recommended two-chip design.

## Verification

A second desk pass recomputed the numbers from the raw logs with separate scripts and read the firmware source. No
hardware was used.

**Re-derived and confirmed**

- `sim` rates (26.8, 0.4, 17.3 BLE packets/s; 5.1, 4.9, 3.1 APs per scan), LO trace (5 %) and hand-back (45.2, 0.0, 46.8).
- `share` means in logs 04 and 05, SoftAP means in 06 and 15, including the 1.7 % strong-block time.
- All 420 Wi-Fi slots and their 420 controls: times, maxima, errors, LO, gain, heap, missed blocks, first and last quarter.
- `wake` percentages, the `zb` table and totals, 73,815,107 blocks (4,724 s) without a miss, peak costs.
- Heap figures and the 42,704-byte gap (linker map). The ELF hash matches the last build.
- Duty-cycle and TCP arithmetic. The TCP inputs (5 to 12 ms per exchange) are assumptions.
- Counters are cleared before every `sim`, `share` and `zb` window, and `F` lines agree with them. No stale counts found.
- Log 13-zb is a finite sweep that ended normally (`ok zb`), not a loop. Log 16 stops after one window.

**Changed**

- "Not viable" off-channel is now a judgement based on an estimate, because TCP was never run.
- The beacon-wake section now says that `lead` is measured to the end of the beacon, which makes short leads look worse
  than the hardware is. The omitted 6, 12 and 25 ms runs were added; 6 ms contradicts a simple "needs 8 ms or more".
- The gain trade-off on a shared LO was added: Wi-Fi was unaffected with AGC and BLE with gain 64, not both in one setting.
- Zigbee loss from sequence numbers, the comparison with M1, and the 340 s gap were added.
- Small fixes: 16.5 KiB instead of 17 KiB, 7.5 % instead of 7 %, channel 11 slots.

**Still untested:** everything in section 5. Most important are association with TCP traffic, 802.15.4 transmit and ACK with
Wi-Fi loaded, and correctly tuned Wi-Fi reception (AP on the LO) while Zigbee frames are decoded.
