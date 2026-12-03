# Phase f: MIDI input, learn, automation, `.mid` — notes

The contracts are in `bm_midi.h`, `bm_automation.h`, PROTOCOL.md (4.5, 4.6,
5.4, 5.5), SESSION_FORMAT.md (6, 7, 8) and ARCHITECTURE.md (8, 10, 11.3, 13).
This file has what was measured, what was changed elsewhere and what is open.

## Files

| File | What |
|---|---|
| `src/midi/parser.c` | byte stream → messages |
| `src/midi/control.c` | mapping table, learn, one parser per port |
| `src/os/linux/midi/rawmidi.c` | the MIDI thread: ports, hot-plug, reading |
| `src/os/linux/midi/rawmidi_kernel.c` | the ioctls; the only file that includes `<sound/asound.h>` |
| `src/automation/capture.c` | audio thread → queue → writer thread → `automation.bmal` |
| `src/automation/autolog.c` | reading the log, seeking |
| `src/automation/midifile.c` | `automation.mid` |
| `tests/test_automation_util.h` | independent readers for the log and for Standard MIDI Files |
| `tests/test_automation_rig.h` | a take with constant movement as a pure function of the event number |

## For playback (g) and the arrangement view

- **The format did not change.** Format number, header, record are those of
  phase 1. SESSION_FORMAT 6.2 only says more than before:
  - Ordinary records can stand at **frame 0**, behind the key frame. The
    state at frame 0 is both together. A timeline should not draw them as
    moves.
  - A key frame group counts only when complete (as many records as the one
    at frame 0). The last one may be cut short in a log that is being
    written or was not repaired; recovery removes it.
  - After a crash the last key frame groups may be missing. "The last group
    at or before F" always works; computing a group's place from the
    interval alone does not.
  - Several records of one parameter can have the same frame; the last one
    counts.
- `bm_autolog_*` is a complete reader (seek gives the state, then the events
  come in order; `BM_AUTOLOG_MAX_STATE` entries are always enough).
  `tests/test_automation_replay.c` shows the whole way from the log into the
  engine's timed queue, with the sample-exact result.
- `bm_app.c` has three locks now (the comment at its head). Code that hands
  `a->model` to something slow, or reads a fader value, needs
  `copy_model_locked`; a push to the control queue is `push_locked` as
  before, or `push_v` with `vlock` held.
- A MIDI move while a take plays goes into the model like any other. If the
  take has automation for the parameter it is heard after the stop
  (ARCHITECTURE.md, "Automation replay").

## Measurements (development machine, 2026-12-03)

- **8 hours**, `test_automation_long`: 16 tracks recorded at 24 bits (66 GB)
  with 51 parameters moving 100 times a second each, 146 880 000 moves.
  Recorded in 129 s, 223 × real time, 82 % of that waiting for the disk with
  the audio (an earlier run: 158 s, 182 ×). Log 3.53 GB, 24 bytes a move, 5.3 % of the audio. Every record
  read back and compared: 0 wrong, 0 dropped. Peak memory 39 MiB after the
  first 5 % and at the end. Seek 3.2 ms at worst. `.mid` 0.59 GB, made in
  7.7 s without more memory. The mixer was not in this run.
- **In real time** the queue covers 25 s of a disk that does not answer at
  5100 moves a second (131072 places).
- **kill -9**, 120 runs on ext4 (`BM_TEST_LONG=1`): 1 156 503 moves compared,
  all an exact prefix. At worst the log ended 16.0 ms before the audio that
  was kept (26.7 ms in an earlier 120). Audio lost: 506.7 ms at worst, which
  is the recorder's.
- **A controller move** while a take was being started on a disk that takes
  0.4 s for every sync: 906 moves, the slowest 10 µs. With the one lock
  there was before it would have been the whole start.
- **Backend thread** on named pipes: 0.02 ms of CPU time in a second without
  movement; device to callback 8 to 100 µs, worst 170 µs (normal priority).
- **`.mid` timing**: worst offset half a tick, 12 samples at 48 kHz
  (0.25 ms), over 9 hours, at 44.1, 48 and 96 kHz.
- **Replay**: 20 s with 5534 moves on all kinds of parameters, replayed with
  blocks of 64, 256 and 1024: 1 916 160 samples each, 0 differ (from 40 ms
  on; before that the opening ramps differ, as they must).

## Changes outside the module's files

Each its own commit.

1. `src/engine/app.c`: the locks; learn ends with its target; start and end
   of a take; `bm_app_take_export_mid`. `include/breadmix/bm_app.h`: that
   function, and a comment.
2. `src/server/commands.c`: `take.export_midi`.
3. `src/recorder/recover.c`: the log is also scanned from the start; an
   incomplete last key frame and a record torn at a page boundary are cut.
4. `web/js/panel.js`, `web/js/mock.js`: a take's MIDI link has a missing file
   made first. Everything else about learn was already there and works.
   `web/style.css`: two lines, so the clip label fits beside the CC badge.
5. `Makefile`: two more tests in `test-long`.
6. ARCHITECTURE.md, PROTOCOL.md, SESSION_FORMAT.md, README.md.

## Open

- **No real MIDI device.** The machine has none, and loading `snd-virmidi`
  needs root. `rawmidi_kernel.c` (the ioctls: card and port names, choosing
  a subdevice, buffer size, overruns) was compiled and run only where there
  is nothing to find. To try it: `sudo modprobe snd-virmidi`, start
  `breadmixd --backend alsa`, `cat` bytes into another `midiC*D*`.
- **PipeWire** may hold a controller's input when something in its graph is
  connected to it; the port then shows `(in use)`. `/proc/asound/seq/clients`
  shows it connects to no port on its own here.
- **The session is not saved without being asked** (PROTOCOL 5.6, marked (h)):
  mappings are in `session.json` after `session.save` only.
- `.mid` export runs on the server thread, at the end of a take also under
  `bm_app`'s `lock`: the page waits for it (6 to 8 s for the 8 hours above, not
  noticeable for a normal take); audio and controllers do not.
- A caught controller becomes a mapping at the next `bm_app_poll` (the
  server's next tick); moves in between do nothing yet.
- No pick-up mode, no 14-bit controllers (the first half of a pair is what
  learn catches), no NRPN, no MIDI 2.0 (UMP) nodes, no controller feedback.
- Two identical controllers get their ids by the order of plugging in.
- The automation thread runs at normal priority.
