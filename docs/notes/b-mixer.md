# Phase b (mixer): notes

What the next phases should know about the mixer. The rules themselves are
in `docs/ARCHITECTURE.md` section 5 and in `include/breadmix/bm_mixer.h`;
this file has the measurements, the changes made outside the mixer's own
files, and what is left open.

## Files

- `src/mixer/mixer.c`: the whole mixer.
- `tests/test_mixer.c`: unit tests with exact values (23 tests).
- `tests/test_mixer_bench.c`: cost per block, prints a table.
- `tests/test_mixer_soak.c`: hours through dummy backend, engine and mixer.
- `tests/test_mixer_rig.h`: the rig the three share.

## Cost per block

64 tracks and 8 buses, GCC 16 at `-O2` (the Makefile's flags, SSE2 only),
Intel Core Ultra 9 275HX, normal scheduling priority, other work running on
the machine (load average 4, so the figures move by a third between runs). `BM_BENCH_MS=600 build/tests/test_mixer_bench`:

```
   mixer benchmark: 64 tracks, 8 buses, one block (normal build)
   load       rate  block   us/block   worst us  ns/frame   period    load
   typical   48000     64       12.0      157.3     187.0   1333 us   0.90%
   typical   48000    128       21.0       34.2     164.3   2667 us   0.79%
   typical   48000    256       43.9       59.1     171.6   5333 us   0.82%
   typical   48000    512       86.3      107.3     168.5  10667 us   0.81%
   typical   48000   1024      165.1      213.5     161.3  21333 us   0.77%
   typical   48000   2048      333.0      443.9     162.6  42667 us   0.78%
   typical   96000     64       11.9       21.4     186.5    667 us   1.79%
   typical   96000    128       23.3       31.0     181.8   1333 us   1.75%
   typical   96000    256       49.7       64.8     194.1   2667 us   1.86%
   typical   96000    512      100.2      129.5     195.7   5333 us   1.88%
   typical   96000   1024      192.1      242.6     187.6  10667 us   1.80%
   typical   96000   2048      335.8      454.9     164.0  21333 us   1.57%
   full      48000     64       20.4       45.1     318.6   1333 us   1.53%
   full      48000    128       35.1       45.7     274.5   2667 us   1.32%
   full      48000    256       78.1       99.8     305.2   5333 us   1.46%
   full      48000    512      159.3      183.7     311.1  10667 us   1.49%
   full      48000   1024      270.3      357.3     264.0  21333 us   1.27%
   full      48000   2048      515.8      644.5     251.9  42667 us   1.21%
   full      96000     64       20.2       25.9     315.1    667 us   3.03%
   full      96000    128       32.9       42.5     257.0   1333 us   2.47%
   full      96000    256       64.5       79.3     251.8   2667 us   2.42%
   full      96000    512      128.9      174.5     251.8   5333 us   2.42%
   full      96000   1024      271.0      363.2     264.6  10667 us   2.54%
   full      96000   2048      618.0      867.3     301.7  21333 us   2.90%
   moving    48000     64      130.8      168.5    2044.4   1333 us   9.81%
   moving    48000    128      134.5      182.0    1050.5   2667 us   5.04%
   moving    48000    256      175.2      221.6     684.5   5333 us   3.29%
   moving    48000    512      251.6      308.0     491.4  10667 us   2.36%
   moving    48000   1024      408.4      541.0     398.8  21333 us   1.91%
   moving    48000   2048      730.0      869.6     356.4  42667 us   1.71%
   moving    96000     64      134.3      162.1    2098.3    667 us  20.14%
   moving    96000    128      146.3      191.3    1143.0   1333 us  10.97%
   moving    96000    256      177.3      230.1     692.5   2667 us   6.65%
   moving    96000    512      251.2      305.8     490.6   5333 us   4.71%
   moving    96000   1024      418.2      511.6     408.4  10667 us   3.92%
   moving    96000   2048      715.2      852.5     349.2  21333 us   3.35%
   highest load: 20.14% of the block period (3.03% with nothing moving)
```

- **typical**: 32 mono and 32 stereo tracks, each to the master and to two
  buses, nothing moving. Under 1 % of a block at 48 kHz, under 2 % at 96 kHz.
- **full**: 64 stereo tracks, each to the master and to all 8 buses, nothing
  moving: about 1.5 % and 3 %.
- **moving**: `full` with every gain of the mixer on a ramp all the time and
  16 frame-stamped changes cutting every block into segments. This is the
  worst the mixer can be asked to do; at 64-frame blocks the 17 segments of
  four frames each dominate (20 % at 96 kHz). Real automation has a few
  stamped changes per block at most.
- The cost is linear in the frames (160 to 320 ns per frame for all 64
  tracks) and does not depend on the block size except for the fixed part
  visible at 64 frames. Clang 23 at the same flags is 1.3 to 1.6 times
  as fast with nothing moving (it vectorises more at `-O2`) and no faster
  on `moving`.
- "worst us" is the slowest single block seen; on this machine (no realtime
  priority, see HOST.md) that is scheduling noise, not the mixer.

## Soak runs

`tests/test_mixer_soak.c`, all passed (no NaN, Inf or denormal in output or
meters; every checkpoint bit-identical to a mixer made from the parameter
values; no ramp that outlived its time; dirty input under three times the cost
of clean input, which is the test's bound; measured within 20 %):

| Audio | Tracks, buses | Block | Rate | Wall time | Changes (now / stamped / strips on-off) | Checkpoints |
|---|---|---|---|---|---|---|
| 24 h | 64, 8 | 256 | 48 kHz | 413 s (209x) | 24.3 M / 8.1 M / 34 k | 10778 |
| 6 h | 64, 8 | 64 | 96 kHz | 327 s (66x) | 47.7 M / 15.9 M / 67 k | 21210 |
| 8 h | 32, 8 | 2048 | 48 kHz | 94 s (308x) | 1.0 M / 0.34 M / 1.4 k | 449 |
| 2 h (`make test`) | 16, 4 | 256 | 48 kHz | 22 s (334x) | 2.0 M / 0.67 M / 2.9 k | 898 |

Set with `BM_SOAK_HOURS`, `BM_SOAK_TRACKS`, `BM_SOAK_BLOCK`, `BM_SOAK_RATE`
(see the head of the test). Microseconds per block with clean input, with
three channels of NaN/Inf/denormal input, and with all input denormal: 11.5
/ 11.6 / 9.5 (first row), 4.4 / 4.4 / 3.8, 39.6 / 46.5 / 36.7, 3.5 / 3.5 /
3.2.

On this CPU arithmetic on denormals is slow: the test's own input generator
made the first version of the soak run five times longer while it still
computed its denormal samples instead of building them from bits. The mixer
with the same input costs what it costs with clean input, within the noise
of a busy machine (the "us per block" line of the test).

## Changes outside the mixer's files

Each is its own commit with the reason in the message.

1. `include/breadmix/bm_meters.h`: `bm_meter_snapshot` got RMS and clip
   count arrays after the four peak arrays. Appended only; code that reads
   the peaks is unaffected.
2. `src/engine/engine.c` (`rt_apply`): a timed `BM_CTL_PARAM` is handed to
   the mixer with the engine frame of its sample instead of its take frame,
   so replayed automation starts on its sample. `tests/test_engine.c` checks
   the frame the mixer spy gets.
3. `docs/ARCHITECTURE.md`: section 5 rewritten for the mixer as built (5.1
   solo rules, 5.2 smoothing and timing), two sentences in sections 6 and 7
   about when changes happen, section 16 (tests), section 17 (decisions 14
   to 18), the module map row. `README.md`: the status paragraph.

## For the other phases

**Server and page (d, e).**
- The snapshot now has `*_rms` and `*_clip` next to every peak. Version 1 of
  the binary meter frame sends the peaks only, and PROTOCOL.md still says
  so. A version 2 frame could add them; the clip counts make a clip lamp
  exact (a lamp driven by "peak above 0 dB" is equivalent, the count says
  how many samples).
- Solo of a bus silences the dry tracks (ARCHITECTURE 5.1). A page that
  dims "not soloed" strips should dim the tracks too when only a bus is
  soloed.
- The first 20 ms after the engine starts are a fade-in; meters read low
  there.

**Automation and playback (f, g).**
- A replayed change starts its ramp on the sample of its take frame. What is
  captured while recording is stamped with the take frame of the block in
  which it was applied (the engine's rule, unchanged), so a replay places a
  change at the start of the block it was made in, exactly, whatever the
  block size of the replaying engine.
- The mixer keeps up to `BM_MIX_MAX_TIMED` (1024) stamped changes that are
  not due yet. The engine only hands over the changes of the coming block,
  so this bounds the changes per block; beyond it the earliest one is
  applied early and `bm_mixer_timed_overflows` counts it.
- The state the reader queues after a seek (hundreds of changes on one
  frame) is applied at once and ramps like any change: 20 ms after a seek
  the mix is at the take's values.

**Effects (later).**
- A processor's `process` is called with fewer frames than the block when a
  stamped change falls inside the block (down to one frame), and several
  times per block then. `max_block` in `bm_proc_setup` is still the upper
  bound.
- A strip's chain is run also when its input is silent, if a slot is
  occupied.
- What a processor writes is passed through the signal floor: NaN, Inf,
  anything below 1e-15 or above 1e9 becomes 0.

**Integration (h).**
- *A removed track does not fade.* The mixer fades a strip that is switched
  off over 10 ms, but `engine.c` sets the track's channel count to 0 in the
  same block and stops handing over its source, so there is nothing left to
  fade and the track's signal ends at the block boundary. The same goes for
  a change of input or of channel count. To make them click-free the engine
  would keep the old routing for `bm_mixer_ramp_frames(mixer,
  BM_PARAM_MUTE)` more frames after such a message. Not done: it changes
  the engine's routing state, which is phase h's.
- *A burst of messages can be split over two blocks.* `bm_app` pushes a
  track's configuration and its parameters one by one; the audio thread may
  drain the queue in between. A track added while audio runs can then be
  heard for one block fading in with default values (0 dB, unmuted) before,
  say, its mute arrives. At engine start this cannot happen (the queue is
  filled before the stream starts). A marker message that makes the engine
  apply a group in one block would close it.
- The daemon's `--exercise` run now goes through the real mixer; `make
  test` takes about 20 s longer than in phase 1 because of the mixer's soak
  (2 h of audio; `BM_SOAK_HOURS=0.2 make test` shortens it).

## Not verified

- No listening test and no sound card: everything is measured on the dummy
  backend. "Click-free" is asserted as a bound on the step between
  neighbouring output samples, not by ear.
- The cost per block was measured at normal priority on a machine doing
  other work; no worst-case latency under realtime scheduling.
- Denormal behaviour was measured on this one Intel CPU. The rule that
  keeps denormals out does not depend on the CPU, the measured "no
  slowdown" does.
- Only GCC 16 and Clang 23 on x86-64 Linux were built and run.
