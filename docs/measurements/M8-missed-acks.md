# M8: why a peer retransmits frames we acknowledged (2026-12-26)

## Summary

- The overnight soak (`M7-soak.md`) showed the mains plug repeating about 2.6 % of its unicast frames although
  the board counted every ACK as sent on time. (70 of 2,691: 4,673 received frames less 1,982 link-status
  broadcasts counted in the host log. M7 says 1.5 % because it divided by all frames.)
- Under generated traffic 59 of 3,388 (1.74 %) and 354 of 19,111 (1.85 %) ACKs to first copies were followed by a
  MAC retry with identical contents. The overnight rate is higher than that (p = 0.005).
- **No change of ACK timing altered the rate detectably.** Twelve arms were drawn at random per ACK: start 30 us
  earlier to 100 us later, two lower power steps, a shorter carrier lead, a longer tail. All lie between 1.6 and
  2.4 % and none differs from the control (smallest corrected p = 0.77). The run could not exclude an effect
  smaller than about a halving or a doubling in a single arm.
- **Most losses are periodic.** They recur every 103.95 ms. In the screen 78 % of the missed ACKs and 76 % of our
  own frames without any answer started within 4 ms of the centre of this slot, a window that covers 7.7 % of
  the time. The affected zone itself is 3 to 4 ms wide. In its worst millisecond 78 % of our ACKs and 48 % of our
  frames are lost; outside the window 0.43 % and 0.35 %.
- **The plug is the source.** In the same slot its ACKs to us come late and its responses to requests it
  has acknowledged start 9.3 ms after the request instead of 7.4 ms. Both are intervals between two events on
  air, so a disturbance of our transmitter does not explain them. And when the plug was unplugged for 5.5 s in the
  middle of a run, the period changed from 103.947 ms to about 103.8 ms while the board ran on undisturbed.
- **It looks like a stall of about 2 ms in the plug's processing, not a deaf receiver.** This is inference. About half
  of our unacknowledged attempts were probably received and acknowledged after we had stopped waiting. What the
  plug does then is unknown.
- Lower power does add losses outside the slot: at step 3 our frames fail 1.98 % of the time there, against
  0.25 % at the product setting (step 7).
- Every one of the 413 repeats was acknowledged at the plug's second attempt. One of our 37,982 frames in the
  screen failed all six attempts.
- Consequence for the firmware: no change to ACK timing or transmit power is justified by this. One change is: a
  wait of 1.5 ms before a retry that follows a missing ACK. Drawn at random per frame, it cut the failures of second
  attempts from 15.4 % to 2.8 % (p = 8e-6), and it is now the product default. One unrelated defect found by reading
  was fixed (below).

Not shown: that the overnight repeats under natural traffic had the same cause. The host log's timestamps are
too coarse and the run too long to fold at this period (best Rayleigh z 12.3 against 11.2 for a control sample).
The higher rate overnight may mean that natural traffic meets the slot more often, or that there is a second cause.

## Method

`CONFIG_SDR_RADIO_LINK_EXP` (built by `scripts/build-xp.sh <mode>` into `build/xp<mode>`, never in
`firmware/rcp`) makes the firmware draw one arm per ACK from a compiled table and emit one text record per event
as Spinel STREAM_DEBUG: `XA` for every frame owed an ACK, `XD` for every attempt of ours that asks for an ACK,
`XB` bad FCS, `XF` filtered frame, `XP` identification. `host/tools/serial_bridge.py --tap` saves the byte
stream, `host/tools/xp_analyze.py` matches ACKs against retransmissions and `host/tools/xp_period.py` looks for a
period in the losses. Record formats are in `firmware/components/sdr_radio/src/sdr_exp.c`.

- Peer: SONOFF S60ZBTPG plug (router), about 0.5 m away, channel 20. The battery sensor is the plug's child.
- Host chain as in M7: Home Assistant ZHA, Ziggurat 0.5.1 (log level `info`), TCP bridge on the Mac.
- Load: ZHA attribute reads of the plug's on/off attribute, one outstanding at a time, 10 to 15 per second.
  Each read is one frame of ours, the plug's response (the ACK trial) and a second frame of ours.
- A *miss* is an ACK to a first copy that is followed, within 100 ms, by a frame from the same source with the
  same sequence number, length and FCS and identical octets.
- Images: xp0 `0.1.0-xp0-e37b8bb` (rcp.bin sha1 7fa7a293...), xp1 `0.1.0-xp1-3660aa6` (cafb5b57...).
- A frame of ours counts as *lost* in the slot tables if its first attempt got no ACK and the ACK window held only noise
  (strongest block below -88 dBm). Failures with energy in the window are given separately.
- Raw taps are kept out of the repository (`captures/`, git-ignored).

## Baseline and method check (mode 0, all arms identical)

| Check | Result |
|---|---|
| Records lost | 0 of 10,272 |
| Arm draws even | chi-square p = 0.17 |
| Identical arms against each other (A/A) | p = 0.50 |
| Trials, misses | 3,388, 59 = 1.74 % |
| Repeats with identical PSDU / same NWK counter but new MAC sequence | 59 / 0 |
| Repeats a host would drop by its frame-counter rule | 59, the same frames |
| Gap from frame end to its repeat | 2.6 to 4.4 ms |
| ACK armed after the planned instant | 8 to 14 CPU cycles (0.03 to 0.06 us) |
| Arming to DONE | 84,757 to 84,791 cycles for 84,720 cycles of samples |
| Slack before the ACK | 93 to 106 us |
| ACKs not played, late or suppressed | 0 |
| Filtered or bad frames within 5 ms of a miss | 0 |

So the repeats are MAC retries, the receiver is listening again long before a retry can start, playback begins
when the DAC is armed, and nothing in the board's own timing distinguishes a missed ACK from an accepted one.

## Screen (mode 1)

19,111 trials, 354 misses, 0 records lost, A/A p = 0.74. The run was interrupted by a Home Assistant WebSocket drop
and continued in the same session; between about 850 and 1,340 s there is almost no traffic.

| Arm | Trials | Missed | % | 95 % interval |
|---|---|---|---|---|
| Control (3 arms pooled) | 4,852 | 79 | 1.63 | 1.31 to 2.02 |
| 30 us earlier | 1,543 | 28 | 1.81 | 1.26 to 2.61 |
| 10 us earlier | 1,515 | 28 | 1.85 | 1.28 to 2.66 |
| 10 us later | 1,593 | 29 | 1.82 | 1.27 to 2.60 |
| 30 us later | 1,601 | 31 | 1.94 | 1.37 to 2.74 |
| 100 us later | 1,622 | 29 | 1.79 | 1.25 to 2.56 |
| Power step 5 | 1,613 | 29 | 1.80 | 1.25 to 2.57 |
| Power step 3 | 1,597 | 31 | 1.94 | 1.37 to 2.74 |
| Short carrier lead (80 us) | 1,565 | 32 | 2.04 | 1.45 to 2.87 |
| Long tail (4 us more zeros) | 1,610 | 38 | 2.36 | 1.72 to 3.22 |

No arm differs from the control after correction for nine comparisons (long tail: uncorrected p = 0.086,
corrected 0.77). The power is limited. By simulation of the exact test, the chance to see a halving in one arm was
69 to 75 % before correction and 32 to 39 % after it; for a doubling 96 to 98 % and 84 to 90 %.

Split by the slot described below, no arm differs inside the window (control 20.6 %, others 16 to 27 %; smallest
uncorrected p = 0.18). Outside it, step 3 lost 13 of 1,490 ACKs (0.87 %) against 15 of 4,536 (0.33 %) in the control:
p = 0.010, corrected 0.09. On its own that is only suggestive, but our data frames show the same thing clearly.

Our own frames, first attempts without an ACK for any reason, by power step (the step of the drawn arm applies to
data frames too):

| Step | All | Within 4 ms of the slot centre | Elsewhere |
|---|---|---|---|
| 7 (product setting) | 460 of 31,612 = 1.46 % | 388 of 2,514 = 15.4 % | 72 of 29,078 = 0.25 % |
| 5 | 48 of 3,135 = 1.53 % | 39 of 251 = 15.5 % | 9 of 2,880 = 0.31 % |
| 3 | 109 of 3,235 = 3.37 % | 50 of 253 = 19.8 % | 59 of 2,979 = 1.98 % |

Step 3 is worse than step 7 (p = 2e-13 overall, 9e-27 outside the slot); step 5 is not (p = 0.75 and 0.56). Going
from step 7 to step 5 therefore costs nothing detectable at this distance; step 6 was not tried. Raising the
power was not tested because nothing points to it.

Second attempts fail far more often than first ones: 107 of 617 (17 %), third 7 of 107.

## The periodic slot

`xp_period.py`, scan from 50 ms to 1 s. z is the Rayleigh statistic, "level" the z that has a chance of 1 % for the
number of independent periods searched:

| Run | Events | n | Period | z | Level |
|---|---|---|---|---|---|
| Baseline (412 s) | Our frames, lost | 80 | 103.952 ms | 52.5 | 14.9 |
| | Missed ACKs, searched independently | 59 | 103.955 ms | 40.5 | 14.7 |
| | All first attempts (the traffic itself), at that period | 6,706 | | 0.3 | |
| Screen | Our frames, lost | 520 | 103.955 ms | 199 | 16.5 |
| | Missed ACKs, searched independently | 354 | 103.955 ms | 152 | 16.5 |
| | All first attempts, at that period | 37,982 | | 0.0 | |

103.95 ms is the fundamental: half the period also scores high, as a narrow slot must give, but at two to five
times the period z is at most 3.5.

With the slot's slow drift removed (centre taken from the losses of both kinds within 45 s either side, without the
event itself), loss by the position of the first chip of what the plug had to receive:

| Screen | Within 4 ms of the centre | Elsewhere | Worst 1 ms bin |
|---|---|---|---|
| Our frames, first attempt, lost | 396 of 3,018 = 13.1 % | 124 of 34,937 = 0.35 % | 48 % |
| The same with every failure counted | 477 of 3,018 = 15.8 % | 140 of 34,937 = 0.40 % | |
| Our ACKs | 277 of 1,281 = 21.6 % | 77 of 17,793 = 0.43 % | 78 % |
| Plug's ACK later than 185 us | 246 of 2,541 = 9.7 % | 393 of 34,797 = 1.13 % | 58 % |

| Baseline | Within 4 ms of the centre | Elsewhere | Worst 1 ms bin |
|---|---|---|---|
| Our frames, first attempt, lost | 69 of 510 = 13.5 % | 10 of 6,140 = 0.16 % | 38 % |
| Our ACKs | 46 of 238 = 19.3 % | 13 of 3,116 = 0.42 % | 79 % |
| Plug's ACK later than 185 us | 45 of 431 = 10.4 % | 76 of 6,128 = 1.24 % | 49 % |

The excess lies in about three 1 ms bins for frames (starts from -3 to 0 ms) and four for ACKs (-1 to +3 ms).

**Position over time.** The centre, modulo 103.955 ms of the board's clock, moved from 90 ms to 110 ms over the first
13 minutes of the screen, and from 114 ms to 84 ms over the last 6. In between it was not observed, and whole
periods may be missing there. Between neighbouring 90 s windows the rate was between +64 and -102 ppm in the screen
and between -52 and +79 ppm in the baseline. A process counted by the board's crystal would not move. An RC
oscillator or a software loop of variable length could, on either device, so the drift alone does not say where the
slot comes from.

**Late ACKs.** The plug's ACK normally arrives 176 us after our frame. In the screen 759 of 37,981 came later
than 185 us, 73 later than 512 us, up to 688 us. An ACK that
starts then has its start delimiter (160 us later) just inside our 864 us wait, so our wait cuts the spread off.

**Slow responses.** When a request is acknowledged at the first attempt, the plug's response starts a median 7.4 ms
after the request ends. For requests that start 6 to 2 ms before the slot centre it is 9.3 ms, and 91 to 100 % take
longer than 8.5 ms; far from the slot 0.3 to 0.4 % do. The slow responses alone, without any lost frame, give
103.955 ms with z 974 (n = 1,399, screen) and 103.953 ms with z 180 (n = 210, baseline).

**Failed attempts.** In the baseline, 100 of 112 failed attempts had only noise in the ACK window and 12 had energy at
the plug's level. In the screen it was 633 and 101 of 734; in 64 of the 101 the strongest block ended 750 us or more
after our frame, at the end of the wait, where an ACK on time gives about 250 to 340 us. So nothing arrived in time, but
that does not mean that the plug sent nothing. The firmware's count of received frames (diagnostic line, every 30 s) exceeds
the frames that left a record by 59 in the baseline and 396 in the screen, and by nothing while the channel was idle. By
reading `frame_end()`, a good frame without a record is an ACK that arrives when we are not waiting for one. In the
screen up to 40 of them can be ACKs between the plug and its battery sensor (40 filtered frames of that pair were heard). That
leaves about half of the failed attempts (59 of 112, at least 356 of 734) that were probably acknowledged too late.
This rests on counters: the late ACKs themselves were not recorded, and three 30 s intervals of the baseline with 30
failures between them show none.

**Retries.** Our second attempt often follows too soon. Measured from the end of the first attempt to the end of the
second, those within 3.7 ms failed in 19 of 37 cases (baseline) and 91 of 224 (screen), later ones in 1 of 55 and
16 of 393. The slot position alone would predict about 15 failures in the screen, not 107. This is observational: the
delay was not randomised as an arm.

## Attempts to refute the periodic slot

Two independent re-analyses of the raw taps and a separately written tool looked for other explanations.

| Alternative | Test | Result |
|---|---|---|
| Chance, or the search over many periods | Correction for the independent periods; losses replaced by random transmissions | Excluded. The control peaks reach at most z 16.7, at the traffic's own rhythm |
| Rhythm of the generated traffic | z of all transmissions at the period; loss as a rate per attempt | Excluded: z at most 0.6. The transmit tap of the baseline holds 6,745 transmit requests and 27 start-up commands |
| Effect of retries or of the definition of a loss | First attempts only; late ACKs and slow responses, which involve no loss | Excluded: 103.952 to 103.957 ms in every class |
| A timer of our firmware | Drift; reading the sources | None near 104 ms found: 1 ms tick, 1 s capture window, 30 s diagnostic lines; PLL tracking is off. The closed PHY library was not examined |
| An RC-clocked process on our board | Late ACKs and slow responses | Drift does not exclude it. It would not explain why the plug answers later |
| Diagnostic output, capture restarts | Failures after a diagnostic line; `gain`, `stall`, `seam` counters | No effect; the counters stayed 0 |
| Our transmitter is impaired in the slot | Seam and arming error, slack, inside against outside | No difference. Radiated quality was not measured |
| Wi-Fi beacons (102.4 ms) | z at that period | Excluded: at most 1.6 |
| Another transmitter | Energy in the ACK window and after our ACKs; plug frames we lost; RSSI, LQI, carrier offset | No sign of one. One heard only by the plug cannot be excluded, but would not make its ACKs late |

The period survived all of these. Two parts of the first interpretation did not:

- *"Any overlap with a short deaf interval is fatal."* Then both kinds of loss would stop at the same start position, and
  the ACK slot would lie 0.7 ms after the frame slot. The measured shift is 2.1 to 2.2 ms (median of pairs). Among
  transmissions starting 1.5 to 3 ms after the centre 119 of 271 ACKs were lost but 1 of 505 frames (baseline 20 of 38
  and 0 of 80). The end of the transmission fits better (1.4 ms expected), though not fully.
- *"The plug sent nothing."* See "Failed attempts" above.

A stall of about 2 ms in the plug's handling of received frames fits the late ACKs, the slow responses and the shift. A
short deaf part at its start is not excluded. The losses outside the window are not a clean radio floor either: at
steps 5 and 7, 19 of 84 second attempts after such a failure failed too.

## Retry gap (mode 3)

The observation under "Retries" was then tested. `SDR_RADIO_RETRY_GAP_US` makes the transmit state machine wait that
long, in addition to the random backoff, before an attempt that follows a missing ACK. In mode 3 every frame of ours
that asks for an ACK draws 0, 1500 or 3000 us at random before its first attempt and keeps it; all ACK arms are the
baseline. Image `0.1.0-xp3-8218103` (rcp.bin sha1 9e608425...), same peer, same load, 43,427 frames in 2,533 s. The
load stopped for 16 minutes in the middle (see "Method notes" below) and went on in the same session. Run accepted: 0
records lost, gaps drawn evenly (p = 0.12), and first attempts do not depend on the gap (p = 0.55), which is what
makes the comparison of second attempts fair.

| Gap | Frames | First attempt without ACK | Second attempt without ACK | 95 % interval | p against no gap | Third attempts |
|---|---|---|---|---|---|---|
| 0 | 14,279 | 228 = 1.60 % | 35 of 228 = 15.4 % | 11.3 to 20.6 | | 35 |
| 1500 us | 14,535 | 254 = 1.75 % | 7 of 254 = 2.8 % | 1.3 to 5.6 | 8e-6 | 7 |
| 3000 us | 14,613 | 237 = 1.62 % | 7 of 237 = 3.0 % | 1.4 to 6.0 | 2e-5 | 7 |

p: exact permutation test within minutes; corrected for two comparisons 1.5e-5 and 1.7e-5.

- No frame was left unacknowledged in any group.
- With the gap the second attempt starts at least 4.1 ms (1500) or 5.6 ms (3000) after the first; without it, 2.8 ms.
- Cost: a retried frame is acknowledged a median 6.1, 7.0 or 8.5 ms after its first attempt began. Over all frames the
  mean rises by 0.02 and 0.04 ms, the 99th percentile from 5.8 to 6.9 and 8.2 ms. Frames queued behind a retried frame
  wait the same extra time; that was not measured separately.
- 3000 us is no better than 1500 us, so the product default is 1500 us. The link-experiment builds keep 0 so that
  later runs stay comparable with this document.

This was measured with one peer that stalls for about 2 ms at a time. For a peer without such pauses the gap only adds
its delay to the retries.

**Method notes.** The Home Assistant web page drops its WebSocket some minutes after its tab is hidden, which stopped
the load here and in the screen. The load generator (`host/tools/ha_read_load.js`) now opens its own WebSocket,
which is not affected.

## Power-cycling the plug

A third run (mode 0 image, 706 s, same load) in which the plug was pulled from the wall once. The capture shows a
gap of 5.5 s without an acknowledged frame at 334.5 s; the plug came back by itself and the host reported no error.
The board and its clock ran through. Periods from 50 ms to 1 s were searched separately before and after the gap; a z
of about 18 has a chance of 1 %.

| | Before the cut (327 s) | After the cut (328 s) | First 186 s after the cut alone |
|---|---|---|---|
| Slow responses | 103.947 ms, z 334, n 384 | 103.780 ms, z 118, n 354 | 103.845 ms, z 134, n 194 |
| Losses of both kinds | 103.947 ms, z 169, n 245 | 103.798 ms, z 56, n 182 | 103.843 ms, z 54, n 109 |

The three runs before any power cut gave 103.953, 103.955 and 103.947 ms. After the cut the period is 1,000 to
1,600 ppm shorter and still moving, which also lowers z. Nothing changed on the board, so the timer is in the plug,
and it runs on something far less stable than a crystal. Because the period changed, a jump of the slot's position
could not be measured as well. Rates did not change: 7 to 9 % slow responses and 12 to 30 losses per 30 s on both
sides of the cut.

These figures come from a one-off script on the tap (`xp_period.py` has no option to split a run).

## Other things learnt

- **The plug's ACK reaches us 176.4 us after the end of our frame** (median of 37,981; quartiles 175.6 and
  177.3), not 192. Only the sum of the plug's turnaround, our pipeline delays and any error of our time stamps is
  measured, so it is not known how much of the 16 us also applies to our own ACK. In the screen no difference
  between -30 and +100 us was detected, so 16 us does not matter visibly for this peer.
  `SDR_RADIO_ACK_TRIM_CYCLES` stays 0.
- **The CCA threshold almost never sees this peer.** A plug 0.5 m away reads -77 dBm on the uncalibrated scale and the
  default threshold is -75 dBm; 2.5 % of its frames read above that. So clear-channel assessment by energy does not
  defer to it. Not changed here: the fix needs the RSSI scale, and the effect of a lower threshold next to Wi-Fi has
  not been measured.
- **Bank seams in our data frames** are 12 to 35 CPU cycles (at most 0.15 us) off the planned instant.
  Successful and failed attempts do not differ.
- One frame of ours in the screen failed all six attempts within 19 ms and was never acknowledged.

## Firmware change

1. `sdr_rt.c`: the lost-gain repair now waits while a transmit job is open; before, it could stop the capture
   during the wait for a peer's ACK. It did not fire in these runs (`gain` stayed 0). Host test of `sdr_radio`
   passes. With that change the product image (rcp.bin sha1 67687cb3...) was flashed back and checked through Home
   Assistant: 300 of 300 reads answered; 314 ACKs sent, none late, least slack 95 us; 629 frames sent, none
   unacknowledged; 0 serial errors.
2. `zb_mac_tx`: the retry gap described above, `SDR_RADIO_RETRY_GAP_US`, default 1500 us. With 0 the state machine is
   unchanged in instants and random-number calls (existing tests untouched; old and new compared over 7 million
   actions). The product image with the default (rcp.bin sha1 279e817a...) was checked through Home Assistant under
   the same load: 2,500 of 2,500 reads answered; 5,062 frames sent in 5,121 attempts, none unacknowledged; 2,574 ACKs
   sent, none late, least slack 94 us; 0 serial errors; the plug switched off and on with correct read-back. The
   product counters do not show how often a second attempt failed, so this check confirms that the image works, not
   the size of the benefit.

## Open

- What the plug does every 104 ms. There was only one peer; a second one of another make would show whether other
  devices do the same. The rhythm is still there after a firmware update of the plug
  ([M9](M9-on-the-pi.md#rhythms-seen-from-the-host-log)).
- A record for ACKs that arrive outside the wait, with their time, would prove or refute the late-ACK reading.
- Whether natural traffic shows the same slot, and why the overnight rate was higher. This needs a long run, but perhaps not the tap:
  under generated traffic M9 found the rhythm in Ziggurat's `debug` log alone.
- RSSI scale and CCA threshold; the 16 us above, which needs a peer whose turnaround is known.
- `tx_ok` also counts frames sent without an ACK request, and the number of attempts is not reported to the
  host, so retry rates cannot be read from the product counters.

## Reproduce

```
. scripts/env.sh
scripts/build-xp.sh 1 && scripts/flash.sh build/xp1
python host/tools/serial_bridge.py $ESPPORT --baud 921600 --bind <mac-ip> --tap captures/run.rx.tap --tap-tx captures/run.tx.tap
# start the host stack, generate unicast traffic to one router (host/tools/ha_read_load.js), then:
python host/tools/xp_analyze.py captures/run.rx.tap
python host/tools/xp_period.py captures/run.rx.tap     # period, slot tables, drift
scripts/flash.sh firmware/rcp        # put the product image back
```

The response times, the received-frame count, the retry delays, the power simulation and the split by power step came
from one-off scripts on the same taps and are not part of `xp_period.py`.
