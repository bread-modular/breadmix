# Phase i: the arrangement view

Contracts: PROTOCOL.md 9, SESSION_FORMAT.md 11, ARCHITECTURE.md 18,
UI_STYLE.md 8. This file is the commentary: why, what was measured, what the
neighbours have to deliver.

## Where things are

| File | What |
|---|---|
| `src/arrange/peaks.c` | one track file's peak cache: build, continue, finish, check, query |
| `src/arrange/autoindex.c` | range queries on an automation log |
| `src/arrange/arrange.c` | the threads `bm-peaks` and `bm-view`, the list of takes, the answers |
| `src/server/arrange_routes.c` | routes, the `arrange` message |
| `web/js/timeline.js` `tiles.js` `raster.js` `arrange.js` | arithmetic, tile cache, painting, the view |
| `web/js/mock_arrange.js` | the routes for `?mock=1` |
| `tests/test_arrange_peaks.c` `_auto.c` `_server.c`, `test_arrange.c` | unit tests |
| `tests/test_arrange_rig.c` | the whole daemon on the dummy backend; `--serve` for the browser tests |
| `tests/test_arrange_long.c` | 8 h × 16 tracks (`make test-long`) |
| `tests/web/arrange.mjs` `timeline.test.js` | browser and Node tests |

## Decisions

**The cache is built by reading the track files, not by the recorder.** The
recorder would have had the samples in hand, but then a slow or failing cache
would be one more thing that can go wrong in the disk thread. Reading back
what was written half a second ago costs no disk access and 0.3 % of a core,
and the same code builds, continues and rebuilds.

**An incomplete cache is thrown away, not repaired.** After a power cut any
page of an unsynced file may be zeros. Checkpoints would need syncs during
the take, which compete with the recorder's. Building 8 hours anew takes
under a minute on this NVMe drive; on a 150 MB/s disk about 9 minutes
(calculated, not measured).

**Takes lie end to end on the timeline.** The session format has no positions
and the wall clock must not place audio. The rule is in one place
(`answer_layout`) and the page takes every position from there. The
alternative, wall-clock gaps, is a few lines there if the owner prefers it.

**Tab switches the views** (V too; UI_STYLE.md 8). First it was V only, to
leave Tab to the browser; the owner chose Tab. Shift + Tab still moves the focus.

**At the deepest zoom the page gets single frames** as min/max pairs: at most
4096 per request. A screen of a few milliseconds cannot be drawn from less.

## Measurements

Development machine (HOST.md), NVMe, ext4, other chats' builds running.
`tests/test_arrange_long`, 2026-12-03, before the rebase onto the mixer and
ALSA work:

- 8 h × 16 tracks (14 mono, 2 stereo), 24 bit: 74.6 GB recorded in 115 s
  (250 × real time), ring peak 50 % (the throttle's set point), 0 dropped
  blocks, with 23 155 200 automation records (556 MB: 16 faders at 50 changes
  a second) and 1130 page requests meanwhile (slowest 0.5 ms).
- Caches complete 44.7 s after the stop: at this speed the follower's limit
  (35 × real time) leaves most of the work for afterwards.
- Peak cache 414.6 MB = 0.56 % of the audio.
- New service, caches there: first whole-session waveform of all 16 tracks
  after 5.9 ms. The page: 100 ms from the click to the finished picture.
- 1600 columns of 16 tracks: 0.1–0.3 ms from the coarse level, 2–7 ms from
  the finer ones, 2.2 ms for single frames, 18 ms (worst 25.5) at 128 frames
  a column, where the most audio is read.
- 3 379 200 columns at 11 resolutions compared with the formula of the test
  signal: none wrong.
- Automation index of the 556 MB log: 0.39 s, 22.6 MB. 1600 columns of 16
  sweeping faders: 0.2–12 ms on average, worst 17 ms.
- Browser (headless Firefox, no GPU), every automation lane unfolded:
  60 frames a second scrolling and zooming; drawing 2–3 ms (median) at
  1600 × 900, 8–9 ms (worst 13) at 2560 × 1440 with the lowest lanes. Tile
  cache at most 12.6 MB in the test.
- The daemon with that session open: 25 MB resident. It grows by up to
  128 MB while recording, as the recorder's ring is used for the first time
  (see i-interface-requests.md).
- Following a 16-track take in real time: `bm-peaks` 0.06 s of CPU in 20 s,
  `bm-view` 0.03 s with a page asking 4 times a second; about 0.02 MB/s
  written besides the 2.45 MB/s of audio. (On a RAM disk: the CPU and byte
  counts hold anywhere, a real disk's reads were not measured on their own.)

Again after the rebase onto the mixer, ALSA and MIDI work, with `make test`,
`san` and `tsan` running beside it: recorded at 123 × real time, 0 dropped;
caches complete 63 s after the stop; first whole-session waveform 8.7 ms, the
page 97 ms; worst request 36.2 ms (128 frames a column, 16 tracks); 0 of
3 379 200 columns wrong; 60 frames a second; daemon 30 MB.

The page cache was warm for parts of this; it cannot be emptied without root.

## What the view needs from the automation capture (phase f, on `main`)

Delivered; listed so that it stays so.

1. `automation.bmal` exactly as in SESSION_FORMAT.md 6, records in
   non-decreasing frame order, key frames once a minute (they are also what
   keeps finding "the value before this range" short).
2. **Records handed to the OS a few times a second** (`bm_file_write`, no
   sync needed): that alone makes the automation live in the view.
3. Nothing else: no call, no event. MIDI badges come from the mappings the
   page already has.

`test_arrange_rig` and `tests/web/arrange.mjs` run on the real capture.

## What the view needs from playback (phase g, on `main`)

Delivered; listed so that it stays so.

1. `take.select` works; `transport.take`, `.frame` and `.length` are as
   PROTOCOL.md 4.4 says.
2. `transport_frame` in the meter frames while playing: the playhead.
3. `transport.seek` stopped and playing (5.4). The page sends
   `transport.stop` (if playing), `take.select`, `transport.seek` for a click
   in another take. Phase g's `transport.seek {"timeline": f}` would do the
   three in one; the page does not use it yet.
4. The timeline has one rule and two implementations: `answer_layout` here and
   `bm_timeline_layout` (`bm_transport.h`). Same order, same rounding, a take
   without a length takes no room in both. A take being recorded is the last
   one, so its room matters to nobody. Sharing one function is for the
   integration phase.
5. The view throttles its background work while `transport.state` is
   `playing` (200 ms pause per 8 MB read).

`test_arrange_rig` and `tests/web/arrange.mjs` run on the real capture and the
real playback, without stand-ins.

## Not done, not verified

- No real sound card, no real MIDI controller, no real power cut, no spinning
  disk, no network file system.
- Only Firefox (161, headless, software drawing). Not Chrome, not Safari, not
  a touch screen: pinch and touch dragging are written but untested.
- No undo, editing, clip selection or loop: read-only by design.
- A daemon that exits during a recording leaves that take's cache incomplete;
  it is built again at the next open.
- The sessions' `cache/` is never cleaned up when a take directory is deleted
  by hand.
