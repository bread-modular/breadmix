# Phase g: playback, transport, live listening

What was built, what was decided, what was measured, and what the other
phases need to know. The description of the design is in ARCHITECTURE.md
11.4 and in the headers (`bm_transport.h`, `bm_playback.h`,
`bm_source_fade.h`); the commands are in PROTOCOL.md 4.3, 4.4 and 5.4.

## Files

| File | What |
|---|---|
| `include/breadmix/bm_transport.h`, `src/transport/transport.c` | the transport's states and transitions (pure logic); the session timeline |
| `include/breadmix/bm_source_fade.h`, `src/transport/source_fade.c` | the 10 ms fades on a track's source |
| `include/breadmix/bm_playback.h`, `src/playback/playback.c` | reader thread, ring, `bm_playback_rt_read` |
| `src/playback/replay_log.c` | `automation.bmal` as playback reads it: state at a frame, events after it |
| `tests/test_transport.c` | the state machine, with 300 000 random commands against a simulated engine |
| `tests/test_playback.c` | the stream reader: RIFF, RF64, repaired takes, missing and short files, seeks, underruns |
| `tests/test_playback_log.c` | the seek index for automation state against a scan from the start |
| `tests/test_source_fade.c` | the fades |
| `tests/test_playback_app.c` | the transport through `bm_app`: timeline, errors, automation, many clients |
| `tests/test_playback_roundtrip.c` | record, play back, compare with the live mix; random seeks |
| `tests/test_playback_slow.c` | read delays and read errors injected under a playing take |
| `tests/test_playback_server.c` | two WebSocket clients drive the transport |
| `tests/test_playback_long.c` | 60 s in `make test`; 8 h 20 min × 16 tracks in `make test-long` |
| `tests/test_playback_util.h` | test writers for takes and automation logs |
| `tests/web/transport.mjs` | the top bar on a real daemon in headless Firefox (not part of `make test`) |

## Decisions

- **A fader that is grabbed while it is replayed** (page or mapped MIDI
  controller): that one parameter belongs to the user from that moment. The
  take's later changes of it are dropped until the next play or seek, which
  begin with the take's values again. Everything else goes on being
  replayed. No "touch / latch / write" modes: there is no overdubbing, so
  nothing the user does during a play is recorded.
- **A take at another sample rate than the engine**: refused with
  `unsupported` and a sentence that says why (`take.select`, `play`,
  `seek`). Nothing is converted.
- **Record during playback**: refused with `state`. Record is accepted only
  from a full stop (also not while a stop is still being carried out); play
  and seek are refused while recording.
- **Seek while stopped** moves the position *and* the faders: every
  parameter of the take's log takes the value it has at that place at once.
  `take.select` is a seek to frame 0 of that take.
- **Seek while playing** is stop, locate, play: 10 ms fade-out, the ring is
  refilled, all tracks start on the same frame with a 10 ms fade-in.
- **End of take**: the transport stops by itself and the position goes back
  to the take's start. A play from the end starts at the beginning.
- **A slow disk is not waited for** by the audio thread, ever, and by the
  control thread only for a moment: a play whose 60 ms of prefill are not
  there after the patience starts anyway, with silence and a notice.
- **Seek and position were already defined** in PROTOCOL.md (5.4
  `transport.seek {frame}`, `transport_frame` in the 30 meter frames a
  second) and `phase3/arrange` uses exactly those (its section 9.6: "no new
  command"). Nothing was redefined. Added: `transport.seek {timeline}` as a
  second form, `transport.take_start` / `timeline_end` and `takes[].pos`,
  all on the arrangement's timeline (takes end to end in ascending number,
  its 9.1) and under its name `pos`.

## What the automation log reader assumes

Written against SESSION_FORMAT.md 6 while the capture side was a stub, then
compared with `phase3/midi` (its `autolog_format.h` and its wording of 6.2):
same header, same 24-byte record, same flags. Taken over from its wording:
a key frame group that is shorter than the one at frame 0 is not a group
(a writer that died in it); the state at frame 0 is the group *and* the
ordinary records at frame 0. Not assumed: that key frames exist at all
(without them the state is scanned from the start), or that the header's
interval is true (the search widens until it finds a group).

There are now three readers of this file: `src/automation/autolog.c` (phase
f, for the `.mid` export), `src/arrange/` (phase i, range queries) and
`src/playback/replay_log.c`. They want different things of it (a full scan,
ranges with min/max, state at a frame plus a cursor); one shared decoder of
the 24 bytes would be the part worth sharing in the integration phase.

## Measurements (this machine, NVMe, no sound card)

- **Round trip** (`test_playback_roundtrip`, 14 tracks, block 64 / 256 /
  1000): 382 560 frames × 2 outputs of the played-back mix compared with
  the live mix: **0 differ, tolerance 0**. Excluded by design: the first
  20 ms after a start (take fade-in 10 ms, the mixer's ramps from where the
  faders stood) and the last 10 ms (playback's fade-out). After 60 random
  seeks per block size: 0 of 633 104 frames differ once the mixer has
  settled (27 ms on average, 99 ms at most with a change every 30 ms), and
  every parameter has the take's value (brute-force reference).
- **Long run** (`make test-long`): a take of 30 000 s (8 h 20 min) × 16
  tracks, 77.76 GB, played at 349× real time with 61 random seeks: 0 of
  1 439 845 120 output frames differ; locate 9.2 ms on average, 89.8 ms
  worst (cold cache at 349×; at a sound card's pace a seek while playing
  takes 12 to 16 ms, 10 of them the fade-out); reader 907 MB/s against
  2.59 MB/s needed, headroom 350×; underruns 0, late blocks 0, read errors
  0; 1 449 793 automation messages, 0 late; resident memory 13.5 MB after
  playing (3.8 MB before the take was opened).
- **Automation state at a seek**: in a log of 1 550 880 records (37 MB) a
  seek reads at most 6 686 records and 42 probes, 180 µs on average,
  whatever the position.
- **Slow disk** (`test_playback_slow`, real-time pace): reads delayed 9
  times by 120 ms and failed twice: 175 blocks silent, the take in place
  again afterwards, one block faded in after the gap; the longest engine
  block took 0.021 ms; the gap is in `status.play` and in a notice.
- **Transport**: 299 786 random commands, 35 180 plays, 55 767 locates,
  11 055 recordings, none out of order.

## Not verified

- No listening test and no sound card: "no click" is the shape of the
  fades, checked sample by sample, not an ear.
- Record → play through the whole daemon was written while the automation
  module was a stub (`bm_automation_start` said "not implemented"); the
  round trip is therefore at engine level (`test_playback_roundtrip` takes
  what the engine hands to `bm_automation_rt_capture` and writes the log
  with the test writer). Since the rebase onto phase f's merge the two
  tests that had to skip run for real: `record_then_play` in
  `test_playback_app` (a take recorded through `bm_app`, its log written by
  phase f's capture, played back through `replay_log.c`) and the Record
  step of `tests/web/transport.mjs`. That is the only time the reader has
  met a log of the real writer: a short take, no key frame but the one at
  frame 0.
- Clang, macOS: not built here.

## For the arrangement view (phase i)

- `transport.seek {frame}` after `take.select`, as your 9.6 has it, works
  stopped and playing. `transport.seek {"timeline": f}` does the three steps
  in one (it selects the take that lies at `f`); use either.
- `transport.take_start` + `transport_frame` of the meter frames is the
  playhead on the timeline; it equals your `pos` of `transport.take`. The
  layout is computed in one place, `bm_timeline_layout` (`bm_transport.h`),
  by your rule; `src/arrange/` could call it instead of adding up itself.
  One difference to check: a take that is being recorded, or whose files
  cannot be read, takes no room on my timeline.
- The playback stand-ins in `test_arrange_rig.c` can go (your note 5).
- A seek while stopped now sends `param` messages (`src` = `auto`) for the
  faders that differ at that place: automation lanes and faders agree
  without a play.
- `web/js/main.js` has your `?test=1` line (same text) because
  `tests/web/transport.mjs` needs it; `tests/web/README.md` is yours and
  does not list `transport.mjs` yet.

## For MIDI and automation (phase f)

- Replayed changes reach the engine with `BM_ORIGIN_AUTOMATION` and are not
  handed to `bm_automation_rt_capture`. A controller move during a play
  (`midi_set_param` → `set_param_v`, `BM_ORIGIN_MIDI`) takes the parameter
  out of the replay like a move from the page (see Decisions).
- `app.c` after the rebase onto your merge: the transport functions no
  longer keep a state of their own (`tstate`, `tframe`, `take`, `epoch`,
  `seek_pending` are gone; `a->tp` is all there is). Your block in
  `start_take_locked` that sends the order to record under `vlock`
  (`sync_all_v`, `bm_automation_update_start`, push) is now the
  `BM_TP_RECORD` step of `transport_do_locked`, unchanged in what it does.
  `finish_take_locked` has both sides: your notices and the copy of the
  model for the `.mid`, my "stopped early" sentence.
- Your note that "a replayed move that was reported late can have put an
  older value into the model than the mixer has" has a fix at the root now:
  `held_*` (under `vlock`, set in `set_param_v`): a report of a replayed
  change is dropped once the user has moved that parameter. `sync_all_v`
  before a recording is still there.
- `replayed_param_locked` and `strips_changed_locked` read and write strip
  values: the first takes `vlock` for its look-and-write, the second is
  only called between `structure_begin` and `structure_end`.
- Soft takeover of a controller after a replay moved its fader is yours;
  the model has the replayed value, so it should work as it does after a
  move from the page.

## Left for the integration phase

- `c-interface-requests.md` 3 (a take that fails to start leaves a
  directory; needs `bm_recorder_cancel`) and 4 (`disk_seconds_left` with
  the recorder's reserve).
- `b-mixer.md`, "a burst of messages can be split over two blocks" (a
  marker message that groups them).
- `phase3/arrange`'s request 1 (`bm_ring_create` does not touch its pages):
  the playback ring is created the same way; its first two seconds of
  records take page faults on the reader thread, not on the audio thread
  (which only reads what the reader has written).
- One decoder for `automation.bmal` (above).
- Sample-rate conversion of takes, if wanted.
- Playing across take boundaries (the transport stops at the end of a
  take).
