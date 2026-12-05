# fx: the built-in effects

`include/breadmix/bm_fx.h`, `src/fx/`, `tests/test_fx*.c`. Five mastering
devices of the Big Modular 32bit master (`ms_dsp.c`, `ms_params.c` of its
firmware) and two devices from the 32bit FX rack, made into `bm_processor`s (ARCHITECTURE.md, section 12) for the
insert slots of tracks, buses and the master. This module is the DSP and its
registry only: putting the devices into sessions, the protocol, the mixer
and the page is the work of the modules that own those.

## Using them

```c
const bm_fx_desc *d = bm_fx_find("limiter");      /* or bm_fx_at(i), i < bm_fx_count() */
bm_processor *p = bm_fx_create("limiter");        /* control: every parameter at its default */
p->vt->prepare(p, &(bm_proc_setup){ rate, max_block, channels });   /* 1 or 2 */
p->vt->set_param(p, i, v);                        /* i < d->n_params, any time */
p->vt->reset(p);                                  /* ramps land on the values */
/* RT: process(), set_param() between blocks, reset() */
p->vt->destroy(p);                                /* control, any state */
```

- A parameter's number is its place in `bm_fx_desc.params`. Strings in a
  descriptor are never NULL. `kind` is `lin`, `log` (min > 0), `bool` (0 / 1)
  or `enum` (0 .. max, `options` names each value, comma-separated).
- `set_param` clamps into [min, max] and rounds a `bool` or `enum` to a
  whole number; NaN and numbers past `n_params` are ignored. Before
  `prepare` it only stores the value.
- `prepare` fails with `BM_ERR_INVALID` outside 8000 .. 768000 Hz or 1 .. 2
  channels; it may be called again for another rate (control thread).
  The limiter and the rack devices allocate their delay lines at prepare;
  all pages are written before `prepare` returns.
- `process` on an unprepared device leaves the audio as it is.

## What the five mastering devices share (`fx.c`, `fx_private.h`)

- **The control tick.** A device works in ticks of 32 frames on a grid that
  starts at `prepare` / `reset`. At a tick the parameters changed since the
  last one become targets, every ramp takes a step, and coefficients that
  moved are computed again (`tanf`, `expf` on the RT thread: no system call;
  the binaries are linked with `-z now`). Because the grid does not follow
  the blocks, the output is the same bit for bit whatever the blocks are
  (1 frame, 7, 4096: `output_does_not_depend_on_the_block_size`), with
  parameter changes at the same frames. The offline render needs exactly that.
- **Smooth edits.** Gains, thresholds, ratios, frequencies (in octaves) and
  Qs (in octaves) move on 20 ms linear ramps from tick to tick, linear
  per sample within a tick; a new target starts again from where the value
  is (like the mixer's ramps). Switches and slopes cross-fade: a filter
  section fades between passing the signal and filtering it, a compressor
  band's switch fades its amount. The filter's coefficients are also
  interpolated per sample while they move: a resonance changed by a tick's
  step at once was a click (`edits_do_not_click` found it).
  `edits_do_not_click` moves every parameter of every device to the far end
  of its range under a tone and compares the sharpest corner of the output
  with that of the settled sound before and after; with the ramps cut to one
  tick it fails for 10 parameters.
- **Stereo.** The dynamics devices are linked (one gain for both channels:
  the louder channel, or the mean square); the filter runs per channel. A
  stereo device fed the same signal twice gives the mono output bit for bit.
- **Denormals.** Filter states under 1e-15 become 0 at a tick, envelopes
  under 1e-9; after the sound, silence comes out as exact zeros.

## Dynamics telemetry and 32bit master comparison

The native mixer only taps watched dynamics inserts. It takes sample peaks at
the two ends of the processor, taps the actual detector and applied wet gain
inside it, and copies the window extrema into the existing RT meter ring.
The server converts to dB, not the audio callback. Selection uses stable strip
IDs at the protocol boundary and fresh stream cookies after control edits;
it does not keep a processor alive. See [Live dynamics meters](../PROTOCOL.md#live-dynamics-meters).

The Mac host comparison used the actual [32bit master DSP](https://github.com/bread-modular/big-modular/blob/2f2fe7c4d937274721a5d78047e54ac94ba934e5/modules/32bit/firmware/master/main/src/ms_dsp.c)
and its coefficient builder at the same revision, not a recreation of its
graphs. At 44.1/48/96/192 kHz, float DSP was exercised directly with a single
sample impulse, sustained and quiet probes, and the same parameters on both
sides:

- Compressor: −18 dB threshold, 4:1, the nominal 6 dB knee, 10/100 ms attack
  and release, 100% wet, no makeup. The isolated firmware parallel-bus gain
  computer and BreadMix differed by at most 0.000001 dB in applied gain.
  At 48 kHz: 0.5615 dB reduction at threshold, 12.0483 dB on the sustained
  0.8 FS input, 7.8230 dB at 10 ms into that step, and 4.4319 dB at 100 ms
  into release. Keying with the same detector sequence while processing a
  constant 0.08 FS program gave the same gain response. Track key routing
  itself is independently tested through the live mixer and WebSocket.
- Limiter: +12 dB drive, −2 dBFS ceiling, 1.25 ms look-ahead (within the
  firmware's ring limit even at 192 kHz), manual 80 ms or auto release.
  After aligning each implementation's latency, peak sample error was at
  most 3.0e−8 FS; neither exceeded the ceiling in these probes. At 48 kHz,
  auto reduction 30 ms / 1 s after a one-sample impulse was 2.8734 / 0.0316 dB;
  after a 500 ms step it was 11.1807 / 2.7822 dB (manual: 6.3698 / 0.0010 dB).
  Delay alignment matters: BreadMix retains its constant 5 ms latency and
  smooth parameter edits, versus the firmware's look-ahead-dependent latency.

These are matched-setting DSP checks, not a full device null test or a
measurement of converter/intersample peaks. The port's routing, stereo link,
parallel Mix, session parameters and DSP tuning were left unchanged.

## The devices

- **filter**: low cut and high cut, each 1, 2 or 4 state-variable sections
  (12, 24, 48 dB/oct) at the Butterworth Qs, the resonance scaling the
  sharpest; the product of a slope's Qs is 1/sqrt(2), so the gain at the
  cutoff is the resonance at every slope. The responses match the bilinear
  Butterworth within 0.1 dB at 44.1 to 192 kHz. The firmware's device
  switch is left out: the slot's bypass is that.
- **limiter**: the firmware's look-ahead limiter (sliding minimum, release,
  moving average as long as the look-ahead; auto release with a 30 ms fast
  and a 100 ms / 1 s slow stage) with two changes. (1) The audio is delayed
  by the longest look-ahead (5 ms) always, so `latency_frames` never
  changes; the look-ahead only moves where the gain computer reads the same
  delay line. When it changes the gain computer catches up (reads the frames
  it skipped) or waits, which keeps the guarantee below through the change.
  (2) Drive and ceiling ramp in dB; the ceiling a frame was divided by
  travels with it through the delay. The output is never above the
  ceiling: each released gain covers every frame within the look-ahead after
  it, so their average covers the frame that leaves; the clamp at the end
  only catches rounding (with the clamp removed every limiter test still
  passes within 1e-6). With 1.5 ms of look-ahead a sine driven 12 dB into
  the ceiling comes out a sine, its third harmonic 56 dB down.
- **multiband**: Linkwitz-Riley 24 dB/oct splits (adjustable, ramped) and an
  all pass on the low band: with no compression the bands add up to an all
  pass, flat within 0.02 dB. Each band is keyed by itself (the firmware's
  kick side chain has no place in an insert). Peak or RMS detector, 6 dB
  soft knee, 60 dB range, amount, output, band solo.
- **compressor**: a standard compressor, fully wet by default (mix 100 %):
  threshold, ratio (1 .. 20), soft knee of adjustable width (0 dB = hard; a
  quadratic across it), attack and release on the gain reduction in dB,
  make-up, 60 dB range; peak detector on the louder channel. The mix blends
  the input back in, sample aligned (no delay):
  `out = in x (1 - mix) + in x gain x make-up x mix`, so turning it down
  gives parallel compression; at 0 % the output is the input bit for bit and
  the gain computer does not run. It descends from the firmware's parallel
  bus (its kick and mix sends became the mix) and is a different device from
  `glue`. Attack and release are the same in seconds at every rate
  (`compressor_times_are_the_same_at_every_rate`: within 1 % at 44.1 to
  192 kHz).
- **glue**: the firmware's circuit model of a VCA bus compressor: feedback
  detector, RC timing network (release A: two capacitors), the gain cell's
  0.1 ms control low pass and the audio's 0.1 ms wait for it (the latency:
  round(0.1 ms x rate) frames), rectifier skew and gain cell colour, range,
  dry / wet, side-chain high pass, soft clip. The ratio and its knee are
  ramped together. The detector reads the louder channel, with its sign.

## Speed

Stereo at 48 kHz, this host under load (`devices_run_faster_than_realtime`
prints it): filter ~3400 x real time, limiter ~2300 x, compressor ~1950 x,
glue ~800 x, multiband ~290 x.

## Not here

- Gain reduction meters: `bm_processor` has no way to report them yet.
- Latency compensation of the strips (limiter 5 ms, glue 0.1 ms): the mixer's.
- Sessions, protocol, page: the inserts work of the modules that own them.

## Parameters

**`filter`** (Filter)

| # | id | label | kind | range | default | unit |
|---|---|---|---|---|---|---|
| 0 | `lc_on` | Low cut | bool | 0 .. 1 | 1 |  |
| 1 | `lc_freq` | Low cut frequency | log | 10 .. 20000 | 30 | Hz |
| 2 | `lc_q` | Low cut resonance | log | 0.5 .. 6 | 0.7071 | Q |
| 3 | `lc_slope` | Low cut slope | enum | 12 dB/oct,24 dB/oct,48 dB/oct | 0 |  |
| 4 | `hc_on` | High cut | bool | 0 .. 1 | 0 |  |
| 5 | `hc_freq` | High cut frequency | log | 10 .. 20000 | 16000 | Hz |
| 6 | `hc_q` | High cut resonance | log | 0.5 .. 6 | 0.7071 | Q |
| 7 | `hc_slope` | High cut slope | enum | 12 dB/oct,24 dB/oct,48 dB/oct | 0 |  |

**`limiter`** (Limiter)

| # | id | label | kind | range | default | unit |
|---|---|---|---|---|---|---|
| 0 | `drive` | Drive | lin | 0 .. 24 | 0 | dB |
| 1 | `ceiling` | Ceiling | lin | -24 .. 0 | -1 | dB |
| 2 | `release` | Release | log | 1 .. 1000 | 100 | ms |
| 3 | `auto` | Auto release | bool | 0 .. 1 | 1 |  |
| 4 | `lookahead` | Look-ahead | lin | 0 .. 5 | 1.5 | ms |

**`multiband`** (Multiband dynamics)

| # | id | label | kind | range | default | unit |
|---|---|---|---|---|---|---|
| 0 | `split_lo` | Low / mid split | log | 40 .. 800 | 120 | Hz |
| 1 | `split_hi` | Mid / high split | log | 1000 .. 10000 | 2500 | Hz |
| 2 | `detector` | Detector | enum | Peak,RMS | 0 |  |
| 3 | `knee` | Soft knee | bool | 0 .. 1 | 1 |  |
| 4 | `amount` | Amount | lin | 0 .. 100 | 100 | % |
| 5 | `output` | Output | lin | -24 .. 12 | 0 | dB |
| 6 | `solo` | Solo band | enum | Off,Low,Mid,High | 0 |  |
| 7 | `lo_on` | Low band | bool | 0 .. 1 | 1 |  |
| 8 | `lo_thr` | Low threshold | lin | -60 .. 0 | -24 | dB |
| 9 | `lo_ratio` | Low ratio | log | 1 .. 20 | 3 | :1 |
| 10 | `lo_attack` | Low attack | log | 0.1 .. 200 | 1 | ms |
| 11 | `lo_release` | Low release | log | 5 .. 2000 | 120 | ms |
| 12 | `lo_gain` | Low gain | lin | -24 .. 12 | 0 | dB |
| 13 | `mid_on` | Mid band | bool | 0 .. 1 | 1 |  |
| 14 | `mid_thr` | Mid threshold | lin | -60 .. 0 | -24 | dB |
| 15 | `mid_ratio` | Mid ratio | log | 1 .. 20 | 1.5 | :1 |
| 16 | `mid_attack` | Mid attack | log | 0.1 .. 200 | 3 | ms |
| 17 | `mid_release` | Mid release | log | 5 .. 2000 | 100 | ms |
| 18 | `mid_gain` | Mid gain | lin | -24 .. 12 | 0 | dB |
| 19 | `hi_on` | High band | bool | 0 .. 1 | 1 |  |
| 20 | `hi_thr` | High threshold | lin | -60 .. 0 | -24 | dB |
| 21 | `hi_ratio` | High ratio | log | 1 .. 20 | 1 | :1 |
| 22 | `hi_attack` | High attack | log | 0.1 .. 200 | 5 | ms |
| 23 | `hi_release` | High release | log | 5 .. 2000 | 80 | ms |
| 24 | `hi_gain` | High gain | lin | -24 .. 12 | 0 | dB |

**`compressor`** (Compressor)

| # | id | label | kind | range | default | unit |
|---|---|---|---|---|---|---|
| 0 | `threshold` | Threshold | lin | -60 .. 0 | -18 | dB |
| 1 | `ratio` | Ratio | log | 1 .. 20 | 4 | :1 |
| 2 | `knee` | Knee | lin | 0 .. 24 | 6 | dB |
| 3 | `attack` | Attack | log | 0.1 .. 200 | 10 | ms |
| 4 | `release` | Release | log | 5 .. 2000 | 100 | ms |
| 5 | `makeup` | Make-up | lin | 0 .. 36 | 0 | dB |
| 6 | `mix` | Mix | lin | 0 .. 100 | 100 | % |

**`glue`** (Glue compressor)

| # | id | label | kind | range | default | unit |
|---|---|---|---|---|---|---|
| 0 | `threshold` | Threshold | lin | -40 .. 0 | -10 | dB |
| 1 | `ratio` | Ratio | enum | 2,4,10 | 0 |  |
| 2 | `attack` | Attack (ms) | enum | .01,.1,.3,1,3,10,30 | 5 |  |
| 3 | `release` | Release (s) | enum | .1,.2,.4,.6,.8,1.2,A | 6 |  |
| 4 | `makeup` | Make-up | lin | 0 .. 20 | 0 | dB |
| 5 | `range` | Range (max reduction) | lin | 1 .. 40 | 40 | dB |
| 6 | `mix` | Dry / wet | lin | 0 .. 100 | 100 | % |
| 7 | `sc_hp` | Side-chain high pass (20 = off) | log | 20 .. 500 | 20 | Hz |
| 8 | `clip` | Soft clip | bool | 0 .. 1 | 0 |  |

## 32-bit FX rack: DelayVerb and Resonator

Both inserts replicate their respective mono hardware path independently per
stereo lane. DelayVerb (`delayverb`) crossfades the **wet-only comb** with the
**hall fed directly by the input**, not a reverb after the comb. Resonator
(`resonator`) is the right path: a short feedback comb, not an oscillator.
Neither has a dry tap or compensation latency. The rack feedback can reach
unity, as on the hardware; sustained input at that setting can build up.

| Device / parameter | Knob travel (44.1 kHz reference) | Startup |
| --- | --- | --- |
| DelayVerb Delay (CV1) | Linear, 10–88199 samples, displayed in ms | `0` (comb targets one sample) |
| DelayVerb Feedback (CV2) | Linear, 0–100% | 0% |
| DelayVerb Hall decay (CC20) | Logarithmic, 0.3–20 s | 3 s |
| DelayVerb Delay ↔ Reverb (CC21) | Linear, 0% comb to 100% hall | 0% |
| Resonator Delay (CC22) | Linear, 1 ms–2204 samples, target truncated to an integer | `0` (comb targets one sample) |
| Resonator Feedback (CC23) | Linear, 50–100% | 0% before the first CC |

Startup values are stored in sessions and can be restored by clicking the
knob label. Delay memory starts empty, with the read length at full capacity
(2 s / 50 ms); length and feedback then glide with the board's 0.0001 / 0.01
per-sample factors at 44.1 kHz. The hall has a 22 ms predelay, four signed
Hadamard diffusers and eight modulated/damped late lines; RT60 edits use the
board's 0.002 glide and snap after 4096 samples. Times and glide rates scale
with the host sample rate; comb taps themselves are never interpolated. No
allocation or bulk delay-buffer clearing takes place on the audio thread.

BreadMix does not expose transport BPM, MIDI clock or CV to inserts. DelayVerb
therefore uses the hardware's unclocked 2 s range. The rack's clocked maximum
is `min(2 s, half a beat)`; set the equivalent delay manually if needed. The
BPM oracle cases translate the clocked CV to manual time before processing,
not a test of automatic sync. Knob settings are portable and the normal
offline renderer uses the same C processors. As with other inserts, an export
starting mid-session reconstructs history only within the available pre-roll.

`test_fx_fxrack` checks independently generated outputs from FX Rack v0.1.0,
upstream `2f2fe7c4d937274721a5d78047e54ac94ba934e5`: exact S16 comb echo
positions and levels, reverb and blended impulse checkpoints, and six
4410-sample tail RMS windows per hall setting.
