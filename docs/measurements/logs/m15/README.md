# Logs of M15

Console output of `firmware/bringup_esp32` on the ESP32-DevKitC-V4, 2026-12-27 from the second session on, and of the transmit tests of 2026-12-28, where lines of the receiving side are mixed in.
The first session was not logged.

Removed before committing: the per-frame lines (`F ...`: frames of other people's networks), the boot
messages and the start-up banner. Everything else is as the board printed it; lines starting with `>` are the
commands sent.

| File | Content | Build |
|---|---|---|
| `run2-gains-ch12.log` | gain sweep on channel 26 (not usable), then 3 x 20 s on channel 12 | default |
| `run3-survey.log` | 20 s on each of the 16 channels | default |
| `run4-survey60.log` | 3 x 20 s on channels 13, 14, 15, 17, 18 | default |
| `run5-p1.log` | demodulator cost and lateness | one search phase |
| `run6-p1.log` | the same with the statistics moved out of frames | one search phase |
| `run7-gains-ch15.log` | gain sweep on channel 15, calibrated and narrowest filter, 32 snapshots per step | default |
| `run8-uart-rxtest.log` | `scripts/uart_rxtest.py`, host-to-board bytes. Ends where the port dropped | default |
| `run9-uart-rxtest.log` | the same, complete, with the board on a port of the host | default |
| `run10-soak-ch21.log` | 90 x 20 s of continuous receive on channel 21 | default |
| `run11-listen-ch18.log` | 3 x 20 s on channel 18 before transmitting | default |
| `run12-first-frames.log` | the first 20 frames, and the receive run after them | default |
| `run13-frames-six-variants.log` | 30 frames per variant of the front-end sequence; last line of each: what the S3 sniffed | default |
| `run14-tone-s3-fft.log` | tone trains; `snapshot` lines are the S3's raw capture analysed on the host | default |
| `run15-vendor-tone.log` | the vendor tone generator as reference | default |
| `run16-start-modes-and-memory.log` | start modes, control bits, constant words, memory modes, preparation steps | default |
| `run17-own-receiver.log` | own receiver on while transmitting; see the note for how to read it | default |
| `run18-lanes.log` | capture of other byte lanes, engine idle and playing. No transmission | default |
| `run19-read-timing.log` | processor reads of each half timed, engines idle and running. No transmission | default |
| `run20-shared-memory.log` | playback and capture at once: which words change. No transmission | default |
| `run21-loopback-vendor-tone.log` | the loop on the chip with the vendor tone, amplifier blocks off | default |
| `run22-loopback-first-words.log` | the first words stored after playback; the loop's delay; start modes and front-end bits | default |
| `run23-loopback-estimator.log` | the same with the front end's estimator as observer | default |
| `run24-listen-ch18.log` | 3 x 20 s on channel 18 during another board's self-test, and 3 x 20 s after it, before transmitting | default |
| `run25-loopback-transmit-forced.log` | the loop with transmit forced on, amplifier blocks off, channel 18 | default |
| `run26-s3-front-end-bits.log` | tone trains with each front-end bit; `snapshot` lines are the S3's raw capture analysed on the host | default |
| `run27-loopback-tone-keying.log` | the loop with the chain keyed by the vendor tone first, owner values and start variants. No transmission | default |
| `run28-receiver-after-loop.log` | registers and snapshots before and after a loop run, and after a retune | default |
| `run29-loopback-tone-keying-transmit-forced.log` | 3 x 20 s on channel 18, then the keyed variants with transmit forced on, amplifier blocks off | default |
| `run30-tone-register.log` | the tone generator's frequency word: ROM routine and direct writes, in the loop | default |
| `run31-stepped-tone-loop.log` | own frames through the loop, decoded on the chip. No transmission | default |
| `run32-stepped-tone-on-air.log` | 3 x 20 s on channel 18, then frames on air; `S3 sniffer` lines are the receiving side | default |
| `run33-reverse-and-acknowledgements.log` | 3 x 20 s on channel 18; frames from the S3; acknowledgements. `S3:` lines are the sending side | default |
| `run34-receive-gain.log` | frames from the S3 at receive gain index 30 down to 0 | default |
