# Phase a: the Linux audio backend

Notes for whoever works on `src/os/linux/audio/` next. The contract is in
ARCHITECTURE.md, sections 9 and 10; this file has the reasons, the kernel
details and what was measured. Measurements are from the development
machine (HOST.md) on 2026-12-03: kernel 7.3.6, `sound/asound.h` protocol
2.0.18, the onboard HDA codec, audio thread at normal priority (no realtime
permission here).

## Files

| File | What |
|---|---|
| `alsa_io.h` | The table of PCM operations the backend is written against, and the three results a realtime thread tells apart: a frame count, `ALSA_XRUN`, `ALSA_GONE`. |
| `alsa_kernel.c` | That table on the kernel: the only file that includes `<sound/asound.h>` and calls `ioctl`. |
| `alsa_backend.c` | `bm_audio_backend`: enumeration, open, the audio thread, the capture threads, the supervisor. No OS header. |
| `pcm_convert.c/.h` | S16_LE / S24_3LE / S24_LE / S32_LE to and from float. Plain C; can move to portable code when another backend wants it. |
| `tests/os/linux/test_alsa_convert.c` | The conversion, including every 24-bit value in every 24-bit capable format. |
| `tests/os/linux/test_alsa_sim.c` | The backend's real threads on simulated cards (the same table): errors, duplex, xruns, two cards, unplugging. |
| `tests/os/linux/test_alsa.c` | The backend on this machine's cards; skips when nothing can be opened. |

## The kernel interface without alsa-lib

- **"Any" parameters.** `struct snd_pcm_hw_params` with every mask bit set,
  every interval `0..UINT_MAX`, `rmask = ~0`, `info = ~0`. Constraints are
  written into it (a mask with one bit, an interval with `min = max` and
  `integer = 1`); `HW_REFINE` narrows and fails with `EINVAL` when nothing
  is left; `HW_PARAMS` narrows and then *chooses*: first access, first
  format, lowest rate, smallest period, largest buffer of what is left.
  That is why the backend fixes format, channels, rate and period itself
  and gives the buffer a range (the minimum it needs up to 16 periods): it
  gets the largest buffer the card has in that range. A deep capture buffer
  costs no latency and is the time a late thread has before an overrun.
- **Period.** Asked for as exactly the block. If the card refuses: the
  largest period it has that is not above the block; if that fails too,
  whatever it picks. The backend reads and writes in blocks in every case
  (`avail_min` = the block); with a card period longer than the block,
  blocks arrive in bursts and the playback prefill is made to cover that.
- **Software parameters** are set twice: the first `SW_PARAMS` returns
  `boundary` (where the kernel's frame pointers wrap), which is the value
  that means "never" for `start_threshold`. `stop_threshold` = the buffer
  size (an xrun stops the stream; we want to know). `tstamp_mode` =
  `ENABLE`, `tstamp_type` = `MONOTONIC` (needs `proto` >= 2.0.12 in the
  struct; `SNDRV_PCM_IOCTL_TTSTAMP` is sent as well for older kernels).
- **Opening.** `O_NONBLOCK` is not optional: without it `open()` of a
  device whose substreams are all in use *waits* for one. With it the
  answer is `EBUSY` at once, and later reads and writes never block.
- **Transfer.** `READI_FRAMES` / `WRITEI_FRAMES` with `struct snd_xferi`;
  the ioctl returns 0 and the count is in `result`, also for a partial
  transfer; `EAGAIN` when nothing could be moved. mmap was considered and
  left out: it is optional for a driver, needs the status/control pages or
  `SYNC_PTR` (with two layouts) and saves one copy of one period.
- **Time stamps.** `SNDRV_PCM_IOCTL_STATUS` gives `avail` and `tstamp`
  together; with `tstamp_mode` enabled `tstamp` is the time the hardware
  pointer was last seen to move, not the time of the call. The block's time
  stamp is `tstamp - avail / rate` (when its first frame was captured); a
  capture thread's push is stamped `tstamp - (avail - block) / rate` (when
  its last frame was). Checked on hardware: the stamps are on the clock of
  `bm_time_ns()` and give the card's rate against it to a few ppm over 3 s.
- **Linking.** `ioctl(capture_fd, SNDRV_PCM_IOCTL_LINK, playback_fd)`; then
  `START`, `DROP` and `PREPARE` on one act on both and an xrun stops both.
  If linking fails the streams are started one after the other.
- **Errors.** `EPIPE` (xrun), `ESTRPIPE` (suspended), `EBADFD` (stopped:
  the linked stream's xrun, a drop) and `EIO` are recovered in place;
  anything else from a running stream (`ENODEV` after an unplug) means the
  device is gone. At open: `EBUSY` → `BM_ERR_BUSY`, `ENOENT` / `ENODEV` →
  `BM_ERR_NOT_FOUND`, `EACCES` → `BM_ERR_ACCESS`, `EINVAL` from the
  parameters → `BM_ERR_UNSUPPORTED`.

## Duplex timing

Capture and playback start on the same sample with a prefill of silence in
the playback buffer. Each capture period: read a block, run the engine,
write a block. The playback buffer therefore always holds about the prefill
(less what was played while the block was on its way), and the prefill is
the output latency.

The prefill has to cover one block (played while the next is made), the
card's own lead, and the audio thread's lateness. With two blocks and
nothing else, blocks of 64 frames underran on **every period** on the HDA
codec (2576 xruns in 6.7 s): the codec's FIFO and the delay between a
period boundary and its interrupt are about a millisecond, more than the
slack two 64-frame blocks leave. The rule is now: two blocks, and at least
one block (or the card's period, if longer) plus 4 ms, rounded up to whole
blocks. At 48 kHz: 32 → 224 frames, 64 → 256, 128 → 384, 256 → 512,
1024 → 2048.

Measured on `alsa:PCH:0` (2 in, 2 out, S32_LE, 48 kHz, linked), audio thread
at normal priority, machine otherwise idle:

| Block | Run | Xruns | Callback interval: mean (nominal) | min | max | sd |
|---|---|---|---|---|---|---|
| 256 | 3 s | 0 | 5.333 ms (5.333) | 4.76 | 5.96 | 0.32 ms |
| 64 | 0.7 s | 0 | 1.336 ms (1.333) | 0.007 | 2.93 | 0.44 ms |
| 1024 | 0.7 s | 0 | 21.331 ms (21.333) | 20.99 | 21.73 | 0.28 ms |
| 32, 64, 128 | 3 s each (`breadmixd`) | 0 | | | | |

(At 64 frames the codec hands over periods in pairs now and then: the
minimum interval is two callbacks back to back.) The card's rate by the
driver's time stamps was within ±85 ppm of the system clock over these
short runs. A round trip through a cable was not measured: nothing is
plugged into the laptop's jack and nothing was played (the tests leave the
outputs silent).

## Losing a device

Each device has a state, and the state says which thread may touch its
streams (comment at the top of `alsa_backend.c`): `DEV_RUN` its realtime
thread, `DEV_FAILED` the supervisor, `DEV_READY` prepared streams waiting
for the realtime thread. The realtime threads never open or close a
device; the supervisor never touches a stream that is running. The states
are atomics, and ThreadSanitizer runs the unplug tests.

A stream that delivers nothing for a second is restarted (`DROP`,
`PREPARE`, `START`) like an xrun; if that fails it counts as gone.
A master that restarts and still delivers nothing (a card waiting for a
word clock) counts as gone after two such restarts, so that the engine's
clock runs on. After every break in the master's stream the other cards'
drift correctors re-centre (`bm_drift_pull_reset`), so the break does not
stay in their buffers as delay.

A master without capture is paced by its playback stream: it wakes when
the queue is down to the prefill (`alsa_hw.queue_frames`), not whenever a
block fits, which would fill the whole deep buffer.

These came from a code review after the tests were written. The existing
tests pass with them, but none of them has a test of its own yet: the
playback-only queue depth, the stuck master, the re-centre after a short
master xrun, a slave period longer than the block, and the drift loop
after hours of lock (bounded `lock_age`, no integrator windup).

## Not verified on this machine

- **USB cards.** None attached. S24_3LE and S24_LE were exercised only by
  the unit tests and the simulated cards; the real card here offers S16_LE
  and S32_LE. A card that refuses period = block was not met.
- **A second real card**, hence real drift between two crystals. `sudo -n
  modprobe snd-aloop` needs a password here, so the loopback card and its
  `PCM Rate Shift 100000` control were not used. `test_alsa.c` has a
  two-card test that runs when a second card with inputs exists.
- **Unplugging a real card.** The path is tested with simulated cards that
  answer as the kernel does after a disconnect (`ENODEV`).
- **Realtime priority.** Not permitted for this user; every number above is
  at normal priority.
- **PipeWire holding the device.** At the time of the tests it had the card
  closed. `EBUSY` was produced for real by opening the card a second time
  from a second backend (`hw_duplex`).
- **Input levels.** The codec's capture as found (mixer untouched) reaches
  full scale; the tests only report the peaks.

## Changes outside phase a's files

- `src/daemon/main.c`: `--list-devices`, `--device`, `--extra`; tracks take
  their inputs from the devices in use (commit "breadmixd: choose the audio
  devices").
- `docs/ARCHITECTURE.md` (sections 3, 9, 10, 16), `docs/HOST.md`
  (section 7), `README.md` (three example lines): brought in line with what
  was built.
- No shared header was changed. `bm_resample.h` is phase a's own and grew
  (see a-resampler.md); its GLUE functions kept their signatures.

## Things a later phase may want

- The prefill slack (4 ms) and the drift margin are constants. A machine
  with realtime priority and a good card can run tighter; a setting would
  belong in `bm_settings`.
- A busy device's channel counts are not known (listed as stereo).
  `/proc/asound/card<n>/stream0` has them for USB cards.
- An extra card that is missing when the stream is *opened* is an error.
  Opening with the card absent and waiting for it would need its channel
  count from the session.
- There is no hot-plug notification: a new card shows at the next
  enumeration (PROTOCOL.md, `devices.get`).
