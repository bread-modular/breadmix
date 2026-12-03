# Phase a: the resampler and the drift corrector

`include/breadmix/bm_resample.h`, `src/resample/resample.c`,
`src/resample/drift.c`. The design is in the comments at the top of the two
source files and in ARCHITECTURE.md, section 9. This file has the numbers.
All of them are printed by the tests, so they can be reproduced:

```sh
build/tests/test_resample
build/tests/test_resample_drift
BM_TEST_DRIFT_HOURS=48 build/tests/test_resample_drift drift_long_run
```

## The resampler

Kaiser-windowed sinc, 512 phases, linear interpolation between rows,
cut-off at half the sample rate; 48 taps by default. Reference for every
number: the analytic output for a sine input (the read position is fixed
point, so the test knows exactly where each output frame was read).

| Measurement | Result |
|---|---|
| 1 kHz sine, ratios 0.99 .. 1.01, 48 taps | SNR ≥ 128.9 dB, level within 0.001 dB |
| 20 Hz .. 20 kHz at +300 ppm, 48 taps | level within 0.00001 dB, SNR ≥ 114.7 dB (worst at 20 kHz) |
| ratio changed every block (±800 ppm sweep, steps), 3 kHz | SNR 130.3 dB |
| 1 kHz with 16 / 32 / 64 taps | 56.6 / 88.6 / 142.6 dB |
| ratio exactly 1 | a delay of taps / 2 frames, bit for bit |
| input used for n output frames | exactly `(frac + n * inc) >> 48`; `bm_resampler_needed` says it beforehand |
| steady level in | the same level out (every phase has unity gain at 0 Hz) |
| CPU, 8 channels, 48 taps, 48 kHz | 640 .. 750 times real time: 0.15 % of one core (SSE2, no `-march`) |

Above 128 dB the limit is the float arithmetic, not the filter.

## The drift loop

Two simulated clocks; the second card captures a 1 kHz tone on its own
frame count. "Delay" is measured from outside, by demodulating the output
against the tone the card is capturing at that moment; its nominal value
is target fill − block + taps / 2 = 640 − 256 + 24 = 408 frames.
"Continuity" is the largest `|y[m+1] + y[m-1] − 2 cos(w) y[m]|`, which one
lost or repeated frame would raise to about 9e-3.

| Case | Result |
|---|---|
| +300 ppm, 2 min | locked after < 3 s; delay 407.921 .. 407.925 frames; ratio 300.00 ppm; continuity 4.3e-7; 0 resyncs |
| −420 ppm, block 128, period 441, stereo | delay 685.051 .. 685.057 (nominal 685) |
| +137 ppm, time stamps ±250 µs, capture thread up to 2 ms late, 5 min | delay 406.95 .. 409.06; ratio 125.6 .. 149.2 ppm |
| −80 ±40 ppm wander with a 5 min period, 15 min | ratio −120.5 .. −39.5 ppm; 0 resyncs |
| card silent for 0.5 s, then back | 1 resync; delay back at 407.93; drift estimate kept |
| capture thread reports a break (30 ms lost) | 1 resync |
| master stalls 300 ms | re-centred; delay back at nominal |
| +3000 ppm (limit 1000) | resyncs every few seconds; buffer stays bounded |

The long run (card +275 ppm with ±6 ppm wander over 30 min, time stamps
±100 µs, capture thread up to 1 ms late):

| | 2 h (in `make test`) | 48 h |
|---|---|---|
| wall time | 4 s (1600 × real time) | 111 s |
| frames pushed | 345 694 976 | 8 296 680 704 |
| frames resampled | 345 694 272 | 8 296 680 193 |
| skipped (the first centring) / dropped | 383 / 0 | 383 / 0 |
| resyncs | 0 | 0 |
| real buffer after a pull | 88 .. 377 frames | 82 .. 383 frames |
| smoothed fill error | ≤ 0.61 frames | ≤ 0.89 frames |
| delay (nominal 408) | 407.35 .. 408.52 frames | 407.24 .. 408.61 frames |
| ratio (truth 269 .. 281 ppm) | 264.1 .. 286.2 ppm | 261.9 .. 287.4 ppm |
| continuity | 4.7e-7 | 5.2e-7 |
| consumed / delivered against the clocks | +275.001 / +275.000 ppm | +275.000 / +275.000 ppm |

So: pushed = resampled + skipped + buffered, exactly; nothing dropped;
the delay never moves by more than a frame and a half however long it runs.

The ±6 ppm of ratio ripple in the long run is the ±100 µs of time-stamp
jitter (±5 frames) coming through the loop's proportional term. Without
jitter the ratio sits within 0.01 ppm. The whole correction range, ±1000
ppm, is ±1.7 cents; 6 ppm is a hundredth of a cent.

On the backend's real threads with simulated cards (real time, a second
card +400 ppm from the master): 399 ppm found after 3.5 s, 0 resyncs.

## What bm_resample.h gained over the phase 1 version

`bm_resampler_needed`, `bm_resampler_phase`; `bm_drift_push_reset`;
`max_ppm` in `bm_drift_config`; counters and `fill_error` in
`bm_drift_stats`. The time stamp conventions are stated: a push carries the
time its last frame was captured, a pull the block's time stamp (when its
first frame was). The GLUE functions kept their signatures.
