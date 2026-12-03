# Phase 4a: integration

The phases were built and tested one by one. This phase took the whole as
one product: the open items of the other notes, the acceptance list through
the page, the seams between the modules, and the long runs. Commits are
named by their subject (`git log --grep`), as in the other notes.

Files of phase 4b (the ALSA audio backend, the Linux MIDI backend) were not
changed. Phase 4b was merged first; this branch was rebased onto it
(section 4, "Phase 4b, merged before this").

## 1. The open items of `docs/notes/`

### Fixed

| From | Item | What was done (commit subject) |
|---|---|---|
| i-interface-requests 1 | `bm_ring_create` does not touch its pages (GCC makes `calloc` of `malloc` + `memset`); the audio thread faults for the first 41 s of a take | `bm_mem_touch` for every buffer and struct the realtime thread uses: ring, control queue, engine, mixer, recorder, playback, automation capture, the dummy backend's buffers, the realtime thread's stack. `tests/os/linux/test_rt_faults.c` counts the thread's page faults: 71 in the first 10000 blocks of a take before, 1 after. ("Realtime buffers are in memory before the audio thread sees them", "Dummy backend buffers and a realtime thread's stack are in memory first") |
| (same family) | The first call of `sin`, `powf`, `memmove` is resolved by the dynamic linker on the audio thread | `-Wl,-z,now` ("Makefile: functions are bound at start…") |
| g-playback, "left for integration" | The playback ring is created the same way | Covered by the same commit: the ring is touched when it is created |
| b-mixer, "a burst of messages can be split over two blocks" | A strip's configuration and its values could reach the audio thread in two blocks | `bm_ctlq_push_n`; the engine takes what is in the queue when the block begins and no more ("Control queue: a group of messages in one piece…"). Reading the mixer again showed that through `bm_app` nothing wrong could be heard before either; the group makes it hold for any caller |
| c-interface-requests 3 | A take that fails to start leaves a take of zero frames | `bm_recorder_cancel` ("Recorder: bm_recorder_cancel", "bm_app: open items of the phase notes") |
| c-interface-requests 4 | `disk_seconds_left` ignores the recorder's reserve | The recorder's number is reported ("bm_app: open items…") |
| d-server, f-midi | The session is not saved without being asked (PROTOCOL 5.6) | Saved before a take starts, after it ends, on close, before another session is opened or made, on exit ("bm_app: open items…"). `test_breadmixd`'s step that asserted the opposite of the protocol was changed, with the reason in that commit |
| d-server, f-midi | The `.mid` export of a long take holds up the server thread (6 to 8 s for 8 h) | A log above 4 MiB is exported on a thread of its own; `take.export_midi` waits for a running export ("bm_app: open items…") |
| d-server | `Takes` and `notice` events that are lost are not made good | TRANSPORT, MIDI, TAKES and DEVICES are delivered again after an overflow ("bm_app: open items…") |
| d-server | A long directory name is cut inside a character | "bm_app: a session's name that is cut is cut between two characters" |
| d-server | A named pipe under the web root blocks the server thread | `bm_fs_info.is_file` ("Platform: a regular file is told from a pipe…") |
| i-arrange, "what the view needs from playback" 4 | The timeline has one rule and two implementations | "Arrangement: the timeline is laid out by the transport's rule" |
| c-interface-requests 1, third detail | `rec_dropped_blocks` also counts blocks refused after the recorder gave a take up; the daemon exited with "queues overflowed" after a take the disk had ended | "breadmixd: a take that the disk ended is not a failed run" |

Already done by a later phase when this one began (checked, nothing to do):
c-interface-requests 1 and 2 (the transport stops when the recorder gives
up; the automation log is closed before the `RECORDING` marker goes) and
b-mixer's "a removed track does not fade", all by phase g.

### Left, with the reason

| From | Item | Why it is left |
|---|---|---|
| d-server | Commands run on the server thread: `engine.start`, `session.open` with its recovery pass | They are short (a recovery pass of an 8 h take reads headers and the tails of the files: 0.02 s for the session of the long run). What made a stall harmful is fixed: clients were dropped after one ("Server: its own busy time is not the clients' silence…"), and the `.mid` export is off the thread |
| d-server | `bm_app_get_status` resets the load peak for whoever asks | Only `--verbose` and `--duration` with a real card ask besides the server; both are diagnostic runs. A peak per asker would need state per asker |
| b-mixer | The meter frame sends peaks only (no RMS, no clip count) | A version 2 of the binary frame and of the page's meters: a feature, not a fault. The clip lamp from "peak above 0 dB" is right |
| b-mixer | Solo of a bus: the page does not dim the tracks | The tracks are not silent then: they are heard through the soloed bus. Dimming them would say the opposite |
| f-midi | No pick-up mode, 14-bit controllers, NRPN, UMP, controller feedback | Features |
| f-midi | A caught controller becomes a mapping at the next `bm_app_poll` | At most 8 ms with a page connected |
| f-midi | Two identical controllers get their ids by the order of plugging in | Needs a stable id from the OS (the USB path); belongs to the MIDI backend (4b) |
| f-midi | The automation thread runs at normal priority | It only writes a queue to the disk; the queue was at most 50 % full at 200 times a card's density (section 4) |
| g-playback | One decoder for `automation.bmal` (playback, arrangement index and `.mid` export each read it) | Three readers with three different needs (stream, index, convert); all three are checked against the same written log in `test_integration` and `test_integration_long`. A refactoring without a fault behind it |
| g-playback | Sample-rate conversion of takes | A take of another rate than the engine's is refused with a sentence that says so. Converting belongs to a later version |
| g-playback | Playing across take boundaries | The transport stops at the end of a take, by design of phase g. For the user guide |
| i-arrange | `cache/` is not cleaned when a take directory is deleted by hand | Stale files only (0.56 % of the audio's size); nothing reads them |
| i-arrange | Only Firefox; touch untested | No other browser and no touch screen on this machine |
| a-alsa, a-resampler, f-midi ("no real MIDI device") | Everything about real cards, real controllers, realtime priority, PipeWire | Phase 4b |

## 2. The acceptance list, through the page

`tests/web/acceptance.mjs` is the walk-through that stays: the real
`breadmixd` (two dummy cards, the dummy MIDI controller fed through
`--midi-file`), real disk, the real page in headless Firefox, driven with
mouse and keys. 18 steps. `tests/test_integration.c` does the same below
the page, to the sample.

| # | Point | Result | How it was checked |
|---|---|---|---|
| 1 | Tracks, sends (2, more can be added), buses, master, mute, solo, live inputs heard | works through the page | "+ Track", the input menu (one stereo), "+ Bus" gives every track a third send; mute, solo, master mute and a send checked on the meter frames of a second connection |
| 2 | Every fader and send bound to a CC by learn | works through the page | LEARN, click, a move of the controller, Done: a track fader, a send, a bus fader, the master. `test_integration` binds 28, `test_integration_long` 68 |
| 3 | Recording: audio pre-fader, tracks only, 48 kHz / 24 bit, with the automation | works through the page | The files on the disk: one per armed track and no other, no master file, the format, the samples those of the input whatever the fader did; the log's records on the take's frames; `automation.mid` |
| 4 | Several cards as inputs | works through the page (dummy cards) | Side panel, Audio: a second card added; a track takes its input; the second card's tone is in that track's file. With real cards: phase 4b |
| 5 | Playback with the automation; live inputs still heard; no overdub | works through the page | Play: the faders move, the master's level follows the recording's within 1.5 dB along the take (`test_integration`: the played mix is the heard mix block for block); a track switched to TAKE by hand while the others stay live; Record is refused while playing |
| 6 | Mixer view and arrangement view | works through the page | The take on the timeline while it is recorded and after, a waveform per recorded track, automation lanes; `tests/web/arrange.mjs` for the frame rates |
| 7 | Hours of multitrack | see section 4 | |
| 8 | Room for effects | present, not reachable from the page (by design) | Every strip has its insert chain (`bm_insert.h`, `tests/test_insert.c`); the mixer runs it. No processor exists and the page shows no slots |

Save, quit, start, Open, play again: works through the page (steps 15 and
16), and without Save too, since the session saves itself.

What the walk-through found is in section 3 (marked "walk-through").

## 3. Defects found and fixed

In the order of the commits. "walk-through": found by going through the
page; "reading": found by reading the code at a seam; "long run": found by
a long test.

1. **Realtime buffers were not in memory** (the known one, and six more
   places of the same pattern). "Realtime buffers are in memory before the
   audio thread sees them".
2. **The playback ring could be emptied under the audio thread** (reading):
   after 2 s of waiting for a locate `bm_app` let the engine play; a reader
   held up in a read then reset the ring while the audio thread read it.
   "Playback: the ring is never emptied under the audio thread".
3. **A take that could not start stayed as a take of zero frames; the
   session was never saved by itself; lost events; the `.mid` export on the
   server thread.** "bm_app: open items of the phase notes".
4. **Lazy binding on the audio thread.** "Makefile: functions are bound at
   start…".
5. **The daemon ended when the card could not be opened** (walk-through:
   PipeWire holds the card on a desktop, and a new user saw no page).
   "breadmixd: the page also when the card cannot be opened…".
6. **Play was silent after a recording** (walk-through): every source
   switch stands on IN after a take; the faders moved and nothing was
   heard. "Play is heard without throwing every source switch first".
7. **`--mode fast` could hang on stop** (reading): the throttle asked for
   the status on the backend's thread, which `bm_app` joins with its lock
   held. "breadmixd --mode fast: the throttle takes no lock".
8. **An error of the recorder was seen with the wrong length** (reading).
   "Recorder: an error that is seen comes with the length that belongs to
   it".
9. **A session of some hundred takes ran out of file descriptors**
   (reading). "Platform: as many open files as the system allows".
10. **Every WebSocket client was dropped after a command that kept the
    server thread for 30 s** (reading); a refused transport command said
    only "state". "Server: its own busy time is not the clients' silence…".
11. **A page asked for ever for the automation of a take that was cut
    short and not repaired.** "Arrangement: a take that was cut short…".
12. **Seams of `bm_app`** (reading; one commit, "bm_app: what reading the
    seams between the modules found"): the engine stopped before a take's
    first block closed the take at the length of the take before; a new
    session restarted the count of plays, so the engine dropped the first
    automation of a later play; a card that went away was not said (phase
    4b found the same; its notice is the one that stayed, section 4); a
    session saved during a play was saved with the tracks on TAKE; the
    open session's path compared as text; `engine.set` with the engine
    stopped left the timeline in the old rate; an armed track without an
    open input records silence and nobody said so.
13. **A toast covered the learn bar's Done and Cancel** (walk-through).
    "web: a toast does not cover the learn bar".
14. **An answer worked out by another thread waited for the server's next
    round** (long run: 30 ms for every waveform request without a page
    connected). "Server: an answer that another thread works out…".
15. **Memory was locked by user id** (long run, the small-disk step):
    "root" in a user namespace or a rootless container got
    `mlockall(MCL_FUTURE)` with a finite limit, and then nothing could be
    allocated. "Platform: memory is locked where the kernel allows it…".
16. **The daemon's exit status after a take the disk had ended.**
    "breadmixd: a take that the disk ended is not a failed run".
17. The small ones of section 1: the name cut inside a character, the
    named pipe, the two timeline rules.

Tests of other phases that were changed, each with its reason in the
commit: phase d's `test_breadmixd` step "save, change, close, open" (it
asserted that closing does not save, against PROTOCOL 5.6), and phase d's
`test_server`, `create_start_stop` (it took the next frame after a stop
for the goodbye; a status message can be on its way).

### For phase 4b (its files; written down, not changed)

- `tests/os/linux/test_rawmidi.c`, `refused_ports_are_tried_again`:
  failed once in three runs of `make tsan` on a busy machine
  (`atomic_load(&x.s.changes) >= 1` at line 339), 0 of 15 times alone. The
  check comes directly after the port list was seen to change; the
  `changes` callback may not have run yet. A wait for the count would
  close it.
- `bm_mem_lock_all` no longer locks by user id (defect 15): a daemon
  started as root with a finite `RLIMIT_MEMLOCK` and without
  `CAP_IPC_LOCK` now runs unlocked instead of failing; with the capability
  it locks as before.
- `breadmixd` goes on and serves the page when the card cannot be opened
  (defect 5), and without `--tracks` it made one track per input, at most
  8: both change what a hardware script sees when a card is busy. (Since
  then the default has become no tracks.)
- A card that goes away or comes back is now a notice on the page: both
  phases had made one, 4b's stayed (section 4).

## 4. The seams, as read

- **Order of threads at start and stop.** `bm_app` holds its lock while it
  stops the stream and joins the backend's thread: nothing that thread
  calls may take that lock (defect 7 was the one place). The disk thread,
  the reader, the automation writer and the `.mid` thread are joined before
  their modules are destroyed; the server thread goes first.
- **A recording stopped by a disk error while the arrangement view builds
  its caches.** The recorder closes valid files and reports the error with
  the length (defect 8); `bm_app` stops the transport at that length and
  says "Take N was stopped early after … s: the disk is full"; the peak
  builder fails on its own writes, says "no waveform" per track and the
  view shows the take without one. Run for real on a 76 MiB file system
  (section 5).
- **Play while a take is being repaired.** The repair runs inside
  `session.open` on the server thread with `bm_app`'s lock: no command is
  taken up before it is done. A take that was cut short and is not yet
  repaired has no length and is not played.
- **A session with another sample rate or track count than the device.**
  The session's rate restarts the engine at that rate; a card that refuses
  it gives an error on the page and the engine stays stopped with the page
  up. A track whose input the open cards do not have is kept, shows no
  input and records silence, which is said when the take starts
  (defect 12). A take of another rate than the engine's is not played
  (the sentence says why) and lies on the timeline at its converted
  length.
- **A device that disappears while recording.** The backend's contract
  (a-alsa.md, "Losing a device") is that the engine's clock runs on: the
  take goes on with silence on the lost card's tracks, stays sample-aligned
  and ends cleanly on Stop. `bm_app` now says that the card went and when
  it is back (defect 12). With a fake kernel and simulated cards only, here
  and in phase 4b (hardware.md, section 6).
- **Transport commands in quick succession from two windows.** Every
  command is carried out on the server thread in the order of arrival; one
  that meets a transport that is still stopping is refused with a sentence
  (defect 10), not queued. Acceptance step 14 does it with a second client
  and checks that both end with the same state.

- **Phase 4b, merged before this.** Git merged the two without a conflict
  and the result did not compile: both phases had found that nobody says
  when a card goes away, and both had added a `dev_gone` to `bm_app` and a
  notice. 4b's stayed (`watch_devices_locked`, every 100 ms, tested by
  `kernel_take_while_cards_go`, its sentences in PROTOCOL.md 4.9); this
  phase's, made while the status was put together, was taken out of its
  commit, so that every commit builds. The other file both changed,
  `src/server/commands.c`, has both changes: the sentences for a card that
  cannot be opened, and the one for a transport that is still stopping.

## 5. The long runs

The machine: `docs/HOST.md` (24 CPUs, 30 GiB, NVMe, ext4), doing other work
at the same time (the hardware phase's tests and builds). No realtime
priority is permitted here: every time is at normal priority.

Three runs of `tests/test_integration_long.c` in its long form (8 h 20 min,
16 tracks = 14 mono + 2 stereo, 48 kHz / 24 bit, 77.76 GB, 68 faders and
sends bound by learn and moved 4900 times a second = 147 656 400 moves;
`bm_app` with every module real, the server, the real disk; recorded
faster than real time with the disk setting the pace):

- **run 1**: with a browser on the arrangement view (`tests/web/watch.mjs`)
  and `tests/web/arrange.mjs` afterwards; before the block times were
  split (below).
- **run 2**: without a browser.
- **run 3**: `make test-long` in a clean clone of the branch, with the
  browser, while `make san` ran on the same machine. Everything in the
  tables below passed; its last step, the frame rate of the page on the
  finished session, did not (37 to 57 frames a second with the CPUs busy,
  against the 60 of run 1) and was repeated: "Runs 4 to
  7" below.

| | run 1 | run 2 | run 3 |
|---|---|---|---|
| Recorded in | 293.7 s (102 x) | 274.8 s (109 x) | 343.6 s (87 x) |
| Blocks / controller moves dropped | 0 / 0 | 0 / 0 | 0 / 0 |
| Recorder ring, log queue at most | 50 %, 50 % | 50 %, 50 % | 50 %, 50 % |
| Files past 4 GiB and valid RF64 | 16 of 16 | 16 of 16 | 16 of 16 |
| Samples read back and compared | 25 920 000 000, all equal | the same | the same |
| Log records on their frame | 147 656 400 + 500 key frames, all | the same | the same |
| `.mid` events on their tick | 147 656 526, all | the same | the same |
| Played back whole, blocks compared with the mix heard | 5 624 868, 0 differ (132 x) | 0 differ (271 x) | 0 differ (174 x) |
| Played from 6 other places (both 4 GiB borders, the very end, the start) | 3333 blocks, 0 differ; 0 underruns | the same | the same |
| A new daemon opens the session, plays its end and its start | 3741 blocks, 0 differ | the same | the same |
| Open files, at 5 % and at the end | 88, 88 | 87, 87 | 88, 88 |

"Aligned at the end as at the start" is the same check as "every sample"
and "every record": each sample of the counter signal and each controller
move is a pure function of its frame, and each was found on its frame in
all 8 h 20 min. "No gap" likewise.

**The audio thread's block time** (a block lasts 5333 µs). The test's
thread plays the audio thread at normal priority, 100 times faster than a
sound card, while the machine does other work. Run 1 measured all blocks
together: mean 32.5 µs, worst 13.6 ms, and more than 0.01 % above 1 ms;
its two time checks failed. The rig now asks the kernel around every
block (`bm_thread_self_usage`) and counts apart the blocks during which
the scheduler took the CPU away:

| | run 2 | run 3 |
|---|---|---|
| Undisturbed blocks | 5 619 582 | 5 623 086 |
| mean | 16.7 µs | 21.8 µs |
| 99.99th percentile | 62 µs | 71.25 µs |
| worst | 589.8 µs | 540.6 µs |
| Blocks with the CPU taken away, their worst | 5418, 785 µs | 1914, 324 µs |
| Times the thread waited / page faults / of them with a disk read | 5 / 5 / not counted | 1 / 1 / 0 |

The waits are page faults, one each: the kernel's memory management while
78 GB go through the page cache of a 30 GB machine, with the memory not
locked (this user's limit does not allow it). A lock or a sleep in the code
would be a wait without a fault. With a realtime priority and locked
memory, which this machine does not permit, the numbers are for phase 4b.

**Memory.** Resident: 223 MB at 5 % of the take, 585 MB at its end (runs 1
and 2; 222 and 587 in run 3). All of the growth is one thing: the
arrangement view's index of the automation log, in memory from the first
time a page asks for the view (an entry of 20 bytes per lane that moves in
every 512 records). With 68 controls moved 4900 times a second for 8 hours
that is about 360 MB for a log of 3.5 GB; phase i measured 22.6 MB for 16
faders at 50 changes a second for 8 hours. Nothing else grows: the test
checks the rest (`bm_server_arrange_index_bytes`). It is left as it is: a
user's automation is hundreds of times thinner than the test's; a bound
would mean an index on the disk, which is a design change for a later
phase if dense automation for days turns out to be real.
A daemon that opens that session afresh: 520 MB (run 2: the test's process
56 MB without a daemon, 576 MB with one and the arrangement read).

**The arrangement view at 8 hours.** Server side (run 1 / run 2): the
whole take as 1500 columns of 16 tracks 33.7 / 44.4 ms; 1600 columns
anywhere at 5 zooms down to single frames, worst 103.8 / 26.0 ms; three
automation lanes over the whole take 162.0 / 102.9 ms; waveforms and
automation ready 0.0 s after the stop. A new daemon has them 4.4 s after
the session is open. In the browser (run 1, Firefox 161 headless, software
drawing, 20 strips, 68 lanes unfolded): 60.0 frames a second scrolling and
zooming at every zoom, frame gap p95 17.2 ms, drawing median 3 ms (10 ms at
2560 x 1440); first whole picture 105 ms after the page loads. While the
take was recorded at 102 times real time the page drew 15.7 frames a
second in run 1 and 28.5 in run 3 (it is sent the whole mixer state many
times a second then, in place of single moves: not what a sound card's
pace does to it); the growing waveform was seen live up to 8.30 h.

**`.mid` export**: ready 5.8 s (run 1) and 2.5 s (run 2) after the stop was
answered, on its own thread.

**`kill -9`** (`tests/os/posix/test_integration_kill.c`: the `breadmixd`
binary at a sound card's pace, 16 tracks, the dummy controller moving four
learned controls, killed at a random moment; the next daemon opens the
session). 40 kills, run on the real disk while run 2 wrote 270 MB/s to it:
24 in the middle of a take, 8 while it was started, 8 while it was closed.
40 takes looked at after the repair (38 repaired, 2 had been closed in
time, 9 without audio because they were killed before the first flush):
every one valid, its 16 tracks of equal length and of one stretch of the
input (68 million samples exact), 11 898 automation records in order, the
automation ending at most 48 ms before the audio, the mappings learned
before still bound. Lost at the end of a take killed in its middle: 236 ms
on average, 1861 ms at worst (the flush interval is 2000 ms). On an idle
disk (4 kills, `make test`): 52 ms on average, 112 ms at worst.
The older crash tests of the modules ran as part of `make test-long`
(`test_recover_crash`, `test_automation_kill`).

**A full disk** (the same test, `small_disk`, on a tmpfs of 76 MiB mounted
in a user namespace; no `sudo`): a 4-track take ended by itself after
12.1 s when less than the recorder's reserve was free (the page had shown
11.8 s left), with "Take 1 was stopped early after 12.1 s: the disk is
full", 4 valid files of equal length, and Record refused afterwards
(`no_space`). Then the disk filled to the last byte by another program
1.5 s into a take: the same sentence, 1.50 s of audio in 4 valid, equal
files; the session file could not be saved and the view had no waveform
for it, both said in the log, nothing else failed.

**Runs 4 to 7: the repeats in clean clones** (`make all`, `test`, `san`,
`tsan`, `test-long`, one after the other).

- **Run 4**, before the rebase: `test`, `tsan` and `test-long` passed, with
  60 frames a second where run 3 had 37 to 57, although `make san` and
  `make tsan` of another tree ran during the first part of its
  `test-long`. `make san` failed on one check: 88 open files at the end of
  the short take against 87 early in it. Not a leak: the arrangement view
  looks through the growing session every 30 ms and has a file open for a
  moment each time, and the test counted once. Both counts are now taken
  when the number stands still, and have to be equal ("tests: the open
  files of the long take are equal again…", with what the trace showed and
  what is inferred); 40 of 40 sanitized runs 87 and 87 afterwards.
- **Run 5**, with that: `test`, `san` and `tsan` passed; its `test-long` was
  stopped by hand when phase 4b reached `main`, since the tree to be merged
  was then another one.
- **Run 6**, the plain rebase: did not compile (section 4, "Phase 4b, merged
  before this").
- **Run 7**, the rebased branch with that put right, nothing else of this
  phase running: **all five targets passed**. It is the evidence for the
  merge. A clean clone once more, and all targets, because the rebase
  brought 4b's changes to `src/` under this phase's: what had passed before
  was another program. Only this file was changed after it.

Run 7's `make test-long`, the whole daemon with the browser: recorded in
328.5 s (91 x), 0 blocks and 0 moves dropped, ring and log queue at most
50 % full; 16 of 16 files past 4 GiB and RF64, 25 920 000 000 samples equal;
147 656 400 moves and 500 key frames on their frames, 147 656 526 `.mid`
events on their ticks; played back whole at 266 x, 5 624 868 blocks, 0
differ; 3333 blocks from 6 other places and 3741 from a new daemon, 0
differ, 0 underruns; open files 88 and 88; memory 222 MB and 586 MB.
Undisturbed blocks 5 621 851: mean 19.7 µs, 99.99 % under 57.5 µs, worst
200.0 µs; 3149 with the CPU taken away, worst 232.9 µs; 0 waits, 0 page
faults. The finished session in the browser: 60.0 frames a second at every
zoom, also at 2560 x 1440.

Run 7's `kill -9`: 40 kills of `breadmixd` (24 in the middle of a take, 8
while it was started, 8 while it was closed), 40 takes looked at, 39
repaired, 1 closed in time, 11 without audio, every one valid: 66.0 million
samples exact, 11 567 automation records in order. Lost at the end of a
take killed in its middle: 222 ms on average, 453 ms at worst; the
automation ends at most 37 ms before the audio. `test_automation_kill`: 120
kills, 114 logs, 1 230 587 moves exact, at most 506.7 ms of audio lost.
`test_recover_crash`: 600 kills with a 100 ms flush interval, 495 takes
recovered (94 of them empty, the pass itself killed 188 times), 172.0 ms
lost at worst and 19.6 ms on average, 438.4 million samples exact; 48 kills
with 2 s, 43 takes recovered (13 empty), 504.0 ms at worst and 179.7 ms on
average, 180.7 million samples exact. The full disks behaved as above
(the 4-track take ended by itself after 12.1 s, 11.8 s had been shown).

The web tests on the same tree: `logic` and `timeline` 23, `browser.mjs` 28,
`transport.mjs` 10, `acceptance.mjs` 18, `arrange.mjs` 17 passed, 0 failed.

## 6. Not verified

- **Real sound cards, real MIDI controllers, real unplugging, realtime
  priority**: phase 4b, with what it could not verify in hardware.md,
  section 11. Everything here is the dummy backends.
- **Hearing.** "What was heard" is the mixer's output compared block for
  block; nobody listened.
- **Real time for hours.** The 8 hour takes were recorded about 100 times
  faster than a sound card delivers them. What a faster run cannot show:
  eight real hours of timers, of the kernel's page cache writing back at
  2.6 MB/s instead of 270 MB/s, of a browser tab left open that long. The
  one-hour real-time soak of the recorder (c-recorder.md) and the
  realtime-paced kill test are the nearest to it.
- **A power cut**, a spinning disk, a network file system: as in
  c-recorder.md. `kill -9` leaves the page cache to the kernel; a power cut
  does not, and can then cost up to the flush interval (2 s) and what the
  drive had not written.
- **A full disk on a real file system**: the tmpfs of the user namespace
  only (no `sudo`, so no loop device).
- **Browsers other than Firefox 161**, touch.
- **macOS, Windows, Clang in this phase**: only GCC on Linux was built.

## 7. For the user guide

What a user has to be told, because the page does not say it by itself:

- Sessions live under `~/BreadMix` (`--sessions`); a take is a directory of
  WAV files that any editor opens; `automation.mid` next to them.
- The source switch IN / TAKE of a track, and what Play does when none is
  on TAKE (it plays the take on every recorded track and puts the switches
  back).
- Playing stops at the end of a take; a take recorded at another sample
  rate is not played.
- The session saves itself at the start and end of a take, on close and on
  exit; Save is for the moments in between. Opening the open session again
  gives up the changes since the last save.
- A control moved during a play with automation is heard after the stop.
- What "stopped early" means (the disk; the reserve of 64 MiB plus ten
  seconds), and that a take cut short by a crash is repaired when the
  session is opened ("Repaired").
- The disk-time display, the load display, what an xrun is.
- PipeWire holding the card: how to free it, or how to choose another.
- Realtime priority: how to permit it (`limits.d`; rtkit does not help, see
  hardware.md, section 2), and memory
  locking (`ulimit -l unlimited`), which the daemon uses only when the
  limit allows it.
- `make test-long` needs 80 GB.

## 8. For the macOS backend

- `src/os/posix/platform_posix.c` is meant to serve both. What is Linux in
  it today: `bm_thread_self_usage` (`RUSAGE_THREAD`; returns
  `BM_ERR_UNSUPPORTED` elsewhere, and the tests then report all blocks
  together), the realtime priorities (`SCHED_FIFO` numbers; a CoreAudio
  callback thread is the OS's, see `bm_thread_set_self_priority`), the
  probe in `bm_mem_lock_all`.
- `-Wl,-z,now` is set for Linux only; the macOS equivalent
  (`-Wl,-bind_at_load`) has to be added with the port, for the same reason.
- `bm_mem_touch` is portable; the backend's own buffers have to go through
  it (the ALSA backend touches its own).
- The backend's contract that the rest relies on: the engine's clock runs
  on when a card is lost (`bm_audio_stats.present` says which); the
  callback thread never takes `bm_app`'s lock; `get_stats` may be called
  from any thread.
- Tests that are Linux or POSIX only: `tests/os/linux/test_rt_faults.c`,
  the small-disk steps (a tmpfs in a user namespace; on macOS a RAM disk
  from `hdiutil`), the memory and open-file numbers of
  `tests/test_integration_rig.h` (`/proc/self`; they read 0 elsewhere and
  the checks on them then say nothing).
- `make run` uses `open` where there is no `xdg-open`, and the dummy
  backend where the system is not Linux, until there is a CoreAudio one.
