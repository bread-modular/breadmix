# BreadMix roadmap

Work that was put off on purpose, what has not been verified, and known problems.
Each item is written so that it can be picked up without other context. Read
[ARCHITECTURE.md](ARCHITECTURE.md) first, especially sections 2 (hard rules), 3
(threads) and 10 (backends).

Contents:
[1. macOS](#1-macos-backend-next) ·
[2. Windows](#2-windows-backend-later) ·
[3. Effects](#3-effects-later) ·
[4. Not verified, open questions](#4-not-verified-yet-and-open-questions) ·
[5. Smaller features left out](#5-smaller-features-left-out) ·
[6. Known problems](#6-known-problems) ·
[7. Out of scope by decision](#7-out-of-scope-by-decision)

## 1. macOS backend (next)

**It has to be built and tested on a Mac.** Nothing of it was compiled so far. The
`__APPLE__` branches in `src/os/posix/platform_posix.c` were written but never built.

**Libraries.** CoreAudio and CoreMIDI are system frameworks. They are the allowed
exception to "no third-party libraries". Nothing else is.

### 1.1 Interfaces to implement

| Interface | Header | Functions |
|---|---|---|
| Audio | `include/breadmix/bm_audio_backend.h` | `bm_audio_backend_vtbl`: `name` ("coreaudio"), `enumerate`, `open`, `start`, `stop`, `close`, `get_stats`, `destroy` |
| MIDI (input only) | `include/breadmix/bm_midi_backend.h` | `bm_midi_backend_vtbl`: `name` ("coremidi"), `enumerate`, `start`, `stop`, `destroy` |
| Platform | `include/breadmix/bm_platform.h` | already in `src/os/posix/platform_posix.c`, for Linux and macOS; to be compiled and checked |

What the rest of the program relies on (from the headers,
[a-alsa.md](notes/a-alsa.md) and [integration.md](notes/integration.md)):

- The callback gets exactly `block_frames` frames every time. If the device does not
  deliver that, the backend has a FIFO of its own.
- The callback thread takes no lock, allocates nothing and does not block. It never
  takes `bm_app`'s lock: `bm_app` holds it while `stop` waits for the stream to end.
- `bm_audio_block.frame` is continuous, also after a lost block
  (`BM_BLOCK_XRUN` is set once).
- When a card is lost the engine's clock runs on, with silence, and
  `bm_audio_stats.dev[].present` is false until it is back.
- `get_stats` can be called from any thread.
- Device and port ids are stable over a replug and a reboot (`bm_audio_device_info.id`,
  `bm_midi_port_info.id`). Sessions and MIDI bindings store them.
- A MIDI backend delivers raw bytes, and opens every input by itself, also one that
  appears later. The parser is portable (`src/midi/parser.c`).
- Buffers that the audio thread uses are in memory before the stream starts
  (`bm_mem_touch`, `include/breadmix/bm_util.h`).

### 1.2 Files to add or change

| File | What |
|---|---|
| `src/os/macos/audio/coreaudio.c` | new: the audio backend, with `bm_audio_backend *bm_audio_coreaudio_create(void)` |
| `src/os/macos/midi/coremidi.c` | new: the MIDI backend, with `bm_midi_backend *bm_midi_coremidi_create(void)` |
| `include/breadmix/bm_audio_backend.h`, `bm_midi_backend.h` | declare the two functions (next to `bm_audio_alsa_create` and `bm_midi_rawmidi_create`) |
| `src/backend/backends.c` | an `__APPLE__` branch in both `..._create` functions. The daemon asks for the MIDI backend by the *audio* backend's native name (`src/daemon/main.c`), so `bm_midi_backend_create` has to accept "coreaudio" as well as "coremidi", as it accepts "alsa" today |
| `tests/os/macos/test_coreaudio*.c`, `test_coremidi*.c` | new. They skip, and say so, when there is no device |
| `docs/ARCHITECTURE.md` section 10, `docs/HOST.md`, `README.md` | what was built and on which machine |

Keep the OS calls in as few files as possible, and put a table between them and the rest,
so that tests can use simulated devices. `src/os/linux/audio/alsa_io.h` is the example.

### 1.3 Build

`Makefile` already chooses `src/os/posix` and `src/os/macos` when `uname -s` is
`Darwin`, and finds `*.c` files by itself. To add:

- The frameworks: `-framework CoreAudio -framework CoreMIDI -framework CoreFoundation`
  in `ALL_LDLIBS`, for Darwin only.
- `-Wl,-bind_at_load` in `ALL_LDFLAGS`, the counterpart of the Linux `-Wl,-z,now`.
- `RUN_BACKEND`: it is `dummy` on every system but Linux. Set it to `coreaudio`.
- Only `*.c` files are compiled. If a part needs Objective-C (`*.m`), the Makefile
  needs a rule for it.
- `make lint` already refuses `<CoreAudio/...>`, `<CoreMIDI/...>`,
  `<CoreFoundation/...>` and `<AudioToolbox/...>` outside `src/os/` and `tests/os/`.

Not known: whether the GNU Make that comes with macOS runs this Makefile.

### 1.4 Several input cards: use the Aggregate Device

Decided: on macOS the system combines the cards into an Aggregate Device and
corrects their drift. Our resampler (`src/resample/`) is not used there.

- The engine sees one device. All its inputs are on one clock.
- The user makes the Aggregate Device in the system's "Audio MIDI Setup", with drift
  correction on for all cards but the clock master, and chooses it in BreadMix as the
  clock master. That is the smallest version, and it needs no code beyond `n_extra` = 0.
- `open` with `n_extra` > 0 (a session from Linux, `--extra`): either refuse with
  `BM_ERR_UNSUPPORTED` and a sentence, or build a private Aggregate Device in the
  backend. Decide that first. The Audio tab of the page offers "Input" for further cards
  on every system.
- `drift_ppm`, `resyncs` and `buffer_frames` are not known then
  (`bm_audio_device_stats`). The header has no value for "unknown", so `0` would look
  like a measured figure.
- [hardware.md, section 10, item 8](notes/hardware.md#10-what-the-macos-backend-will-need-that-the-interface-does-not-have)
  names another way: one callback per device with `bm_drift`. It was not chosen.

### 1.5 What the interface lacks

[hardware.md, section 10](notes/hardware.md#10-what-the-macos-backend-will-need-that-the-interface-does-not-have)
has ten points with the CoreAudio names. The most important:

1. A reason why a device cannot be used. Without the microphone permission macOS
   delivers silence, not an error.
2. Words for an error from `open`.
3. A notification that the device list changed.
4. The device's own latency.
5. The audio thread's timing in `bm_audio_stats`.
6. Sample rate and block size belong to the device and are shared with other programs.

The shared headers are frozen by the rules in ARCHITECTURE.md section 14. This phase has
to unfreeze `bm_audio_backend.h` and say so there.

### 1.6 Tests

| Tests | On a Mac |
|---|---|
| `tests/test_*.c` (portable; dummy backend) | should carry over. `tests/test_integration_long.c`, `test_playback_long.c` and `test_arrange_long.c` read memory figures from `/proc/self`, which are 0 on a Mac, so those checks say nothing there |
| `tests/os/posix/test_*.c` (`kill -9`, sessions, the daemon from outside) | should carry over; the parts that read `/proc/<pid>` are for Linux only |
| `make test-long`, the small-disk step | Linux only (`unshare`, tmpfs). It is skipped with a message. A RAM disk from `hdiutil` could replace it |
| `tests/os/linux/*` | not built on a Mac |
| `bm_thread_self_usage` | returns `BM_ERR_UNSUPPORTED` where there is no `RUSAGE_THREAD`; tests then report all blocks together |
| `tests/web/*` | need Node 22 and Firefox |

**These need a Mac and cannot be replaced by tests:** a run with a real interface, an
Aggregate Device of two interfaces for an hour, unplug and replug, sleep and wake, the
microphone permission, a real MIDI controller, and the file system (`F_FULLFSYNC` is used
in `bm_file_sync`; how long it takes while 16 tracks are recorded has to be measured).

**Done when:** `make test` passes on a Mac, `make run` opens the page with the default
device, two interfaces record an hour through an Aggregate Device with no gap, a real
controller is learned, and the README and SOUND_CARDS.md say how it works there.

## 2. Windows backend (later)

It has to be built and tested on Windows. Nothing exists. WASAPI and the system MIDI
API are parts of the system and so allowed.

### 2.1 Interfaces and files

| Part | Interface | File to add |
|---|---|---|
| Audio: WASAPI | `bm_audio_backend_vtbl` (as in 1.1), name "wasapi" | `src/os/windows/audio/wasapi.c` |
| MIDI: the system MIDI API | `bm_midi_backend_vtbl`, name "winmm" in the header's list | `src/os/windows/midi/winmm.c` |
| Platform | all of `bm_platform.h` | `src/os/windows/platform_windows.c` |

Also: `_WIN32` branches in `src/backend/backends.c` (`bm_audio_backend_native_name` has
one already) and declarations in the two backend headers. As on macOS, the MIDI backend
is asked for by the audio backend's native name ("wasapi").

### 2.2 What the platform layer has to provide

All of `bm_platform.h`. What needs thought:

| Area | Requirement |
|---|---|
| Threads | `bm_thread_create` with the three priorities. `BM_PRIO_REALTIME` is the multimedia class scheduler; `BM_PRIO_HIGH` for the disk and MIDI threads. `bm_thread_priority` must report what was really granted. Mutexes and condition variables with a timeout on a monotonic clock |
| Memory | `bm_mem_lock_all` may return `BM_ERR_UNSUPPORTED` |
| Time | `bm_time_ns` monotonic and safe on the audio thread; `bm_sleep_until_ns` with a resolution of about 1 ms |
| Files | 64-bit offsets, `bm_file_pread` and `bm_file_pwrite` that do not move the position, `bm_file_truncate` that extends with zeros (a hole where possible), `bm_file_sync`, atomic `bm_fs_rename` over an existing file, `bm_fs_sync_dir`, `bm_fs_free_bytes`. Paths are UTF-8 with `/`; the layer converts |
| Fault hooks | `bm_fs_set_fault_hook` and `bm_fs_set_read_hook`: the portable tests of the recorder and playback depend on them |
| Sockets | non-blocking TCP over IPv4, `bm_net_hostname`, `bm_net_addresses`, `bm_socket_poll`, `bm_socket_shutdown_write`, start and end of the socket library |
| Stop | `bm_platform_install_stop_handler` for Ctrl-C events |

### 2.3 Outside the platform layer

- `Makefile`: `OS_DIRS` is empty for every system but Linux and macOS. It uses `find`,
  `mkdir -p` and `-pthread`. The code uses C11 atomics (`stdatomic.h`). Decide on a
  compiler first.
- **Absolute paths are recognised by a leading `/`** in `src/server/commands.c` (the `dir` of
  `session.open` and `session.new`) and `bm_app_session_new` in `src/engine/app.c`. A
  path such as `C:/takes` is refused today. This needs a platform function.
- Several input cards: no Aggregate Device exists there, so the backend needs the same
  drift path as the ALSA backend (`bm_drift` from `bm_resample.h`, which is portable).
- Shared mode runs through the system mixer. Exclusive mode needs the interface to ask for
  one (hardware.md, section 10, item 7).
- `make lint` forbids `<windows...>` outside `src/os/` only for names that start with
  `windows`. Extend the list (`mmdeviceapi.h`, `winsock2.h` and so on).

**Tests:** the portable `tests/test_*.c` have to pass. `tests/os/posix/*` (`fork`, `kill -9`)
need a Windows counterpart for the crash tests. New tests go to `tests/os/windows/`.

## 3. Effects (later)

### 3.1 What exists

- **The interface:** `include/breadmix/bm_insert.h`. An effect is a `bm_processor` with the
  functions of `bm_processor_vtbl`: `prepare` and `destroy` on the control side, `reset`,
  `process` and `set_param` on the audio thread, `latency_frames` anywhere.
- **Slots:** 4 per strip (`BM_MAX_INSERTS`), on tracks, buses and the master. The mixer
  (`src/mixer/mixer.c`) calls `bm_insert_chain_process` before the fader on every strip.
  Place in the signal path: ARCHITECTURE.md, section 5.
- **Getting a processor to the audio thread:** control message `BM_CTL_INSERT_SET`, with
  a pointer. The old processor comes back as `BM_EVT_INSERT_RETIRED`, and
  `src/engine/app.c` destroys it. `BM_CTL_INSERT_BYPASS` and `BM_CTL_INSERT_PARAM`
  exist too. `tests/test_insert.c` tests the chain.

Recording is before the inserts, so takes stay dry and play back through the effects.

### 3.2 Rules for a processor

- `process` works in place on planar float samples. `max_block` is the upper bound. It can
  be called several times per block with fewer frames, down to one, when automation
  falls inside the block. (See [b-mixer.md](notes/b-mixer.md), "Effects".)
- It is also called when the input is silent.
- The mixer replaces NaN, Inf and values outside its limits in the output by 0.
- `prepare` allocates everything. `set_param` smooths its own changes.

### 3.3 What is missing

| Missing | Where |
|---|---|
| Any effect, and a list of types by name (`type` is meant to be stored in sessions) | new module, for example `src/fx/` |
| Inserts in the model and in the session file: nothing in `bm_model.h` or `session.json` describes a slot | `include/breadmix/bm_model.h`, `src/core/model.c`, `src/session/`, SESSION_FORMAT.md section 3 |
| Functions in `bm_app` to set, remove, bypass and change. Nobody sends the `BM_CTL_INSERT_*` messages today. When the engine restarts, the mixer is made anew, so the processors have to be installed again | `src/engine/app.c`, `include/breadmix/bm_app.h` |
| The parameter protocol. The names `insert.*` are reserved (PROTOCOL.md, section 7). It needs a description of each parameter (name, range, unit, curve) for the page | `docs/PROTOCOL.md`, `src/server/` |
| The UI. The strips show 4 empty boxes; the `Inserts` caption folds them | `web/js/strips.js`, `web/style.css` |
| Automation of effect parameters. A log record has one byte for the parameter and one reserved byte, and the bus id for sends; there is no slot or effect parameter. The engine captures `BM_CTL_PARAM` only, and the timed queue and the replay carry only `BM_CTL_PARAM`. `automation.mid` has fixed CC numbers | `src/automation/`, `src/playback/replay_log.c`, `src/arrange/autoindex.c`, `src/engine/engine.c`, SESSION_FORMAT.md section 6 |
| MIDI learn for effect parameters. The targets are strip parameters only | `bm_midi.h`, `src/engine/app.c`, the page |
| Latency. `bm_insert_chain_latency` sums a chain, but nobody calls it. Nothing compensates a track with a look-ahead effect against the others, and nothing reports it to the page | `src/mixer/`, PROTOCOL.md |
| Reset on seek. `bm_insert_chain_reset` exists and is called by nobody; only switching bypass off resets a processor | `src/mixer/`, `src/engine/engine.c` |

## 4. Not verified yet, and open questions

"Not verified" means: not seen working on real equipment. It does not mean broken.

### 4.1 Sound cards and MIDI

From [hardware.md, section 11](notes/hardware.md#11-not-verified-on-this-machine). What stands
in for each item (fake kernel, simulated cards) is there.

| Not verified | To check it |
|---|---|
| A real MIDI device: learn from a real port, running status, a port that appears later, `rawmidi_kernel.c` at all | a controller; or as root `modprobe snd-virmidi` ([f-midi-automation.md](notes/f-midi-automation.md), "Open") |
| A USB audio interface: 24-bit samples in 3 bytes (`S24_3LE`) and in 4 (`S24_LE`), different input and output counts, periods that are not the block | a USB interface, `tools/hw/run.sh` |
| More than 2 inputs on one card; 16 tracks from hardware inputs | the same |
| Several input cards beside the clock master; alignment between two cards measured by signal; clock differences above 3 ppm | two interfaces and one sound in both |
| More than 32 minutes on two clocks, more than one hour on one | time |
| A real unplug and replug, and whether the card returns under the same id | a removable card |
| Suspend and resume of the computer | |
| Realtime priority: that the daemon gets it, and the figures with it | the limits of [SOUND_CARDS.md, section 7](SOUND_CARDS.md#7-realtime-priority) |
| A card that the user may not open | another user without the group `audio` |
| Channel order by signal; capture at rates other than 48000 Hz | a card that can do it |
| A plain PulseAudio system, JACK | |

### 4.2 Recording, playback and the whole program

From [integration.md, section 6](notes/integration.md#6-not-verified),
[c-recorder.md](notes/c-recorder.md), [g-playback.md](notes/g-playback.md) and
[i-arrange.md](notes/i-arrange.md):

- A power cut, a spinning disk, a USB stick, a network file system.
- A full disk on a real file system. It was run on a small tmpfs.
- Hours in real time through the whole program. The 8-hour takes were made about 100 times
  faster than real time.
- Listening. Everything is checked by numbers; nobody judged the sound, the fades or the
  resampler by ear.
- Browsers other than Firefox 161, and touch screens.

### 4.3 Open questions

1. **Should a take stop when its clock master disappears?** Today it goes on with silence, on
   the computer's clock. If it should stop: one call in `bm_app`, where the notice is made
   (`watch_devices_locked` in `src/engine/app.c`). Tests that describe today's
   behaviour: `kernel_take_while_cards_go`, `kernel_shutdown_while_master_gone`.
   (hardware.md, section 12.)
2. **The output latency is not in the protocol.** `bm_audio_stream_info.out_latency_frames`
   is sent nowhere. A member such as `engine.out_latency` in `state`, and a hint beside
   the "No realtime priority" badge, would show what the missing priority costs.
   (hardware.md, section 12.)
3. **The audio thread's timing** (block times, gaps) is only in the daemon's log, not in the
   status. (hardware.md, sections 10 and 12.)
4. **Inputs of further cards are later than the master's and are not aligned.**
   Should the recorder or the engine compensate the known difference? (ARCHITECTURE.md,
   section 9, "Latency".)
5. **Should BreadMix ask PipeWire for a card** (the device reservation protocol)? It needs a
   D-Bus client, so a library or our own. (hardware.md, section 4.)
6. **Memory of the automation index.** It grows with dense automation: 360 MB for a log of
   3.5 GB. A limit needs an index on disk. (integration.md, section 5.)
7. **The slack without realtime priority** (12 ms) and the prefill (4 ms with it) are constants
   in `src/os/linux/audio/alsa_backend.c`. Should they be settings? (a-alsa.md.)

## 5. Smaller features left out

From the phase notes. Each note has the reason.

- MIDI: pick-up mode, 14-bit controllers, NRPN, MIDI 2.0, feedback to the controller, stable
  ids for two identical controllers. (f-midi-automation.md, integration.md section 1)
- Conversion of takes with another sample rate. Playing on into the next take.
  (g-playback.md)
- The loop (USER_GUIDE.md 4, "Looping") is not saved with the session, and a change while it
  plays is a seek (a 10 ms dip) rather than a seamless change of the read-ahead. A loop across
  two takes of the timeline. Crossfading at the seam instead of fading out and in.
- RMS and clip counts in the meter frame (version 2 of it). (b-mixer.md)
- One decoder for `automation.bmal` instead of three. (integration.md section 1)
- Renaming takes, and downloading audio files. (PROTOCOL.md, section 7)
- Removing `cache/` of a take that was deleted by hand while its session was closed. (i-arrange.md)
- More editing in the arrangement view than deleting: moving, copying and trimming clips, drawing
  automation, deleting time (so that what is behind it moves up). ARCHITECTURE.md section 18 says
  where it would start.
- Getting back the disk space of what was deleted inside a take. Its files stay whole, so that
  undo works; only deleting the take frees the space. (SESSION_FORMAT.md, section 12)
- A notification when a sound card is plugged in. The list is read when the Audio tab is
  opened. (a-alsa.md)

## 6. Known problems

Found while these documents were written. The code was not changed.

1. **Two daemons on one session can damage a take.** `session.open` runs the recovery pass. It
   takes every take with a `RECORDING` marker for unfinished
   (`bm_recover_session`, `src/recorder/recover.c`), also one that another `breadmixd` (on
   another port) is recording at that moment: it cuts its files and removes the marker.
   Tried with two daemons on the dummy backend: the second one said "Repaired 1
   unfinished take(s)", and at the stop the first one said "closing the audio files
   failed: not found". The files had the full length; the samples were not compared,
   so whether a piece was lost is not known. If the first daemon then crashes, the
   take is never repaired, because the marker is gone.
   There is no lock file (ARCHITECTURE.md, section 17, decision 12 counts on the port, and
   `--port` gets round that).
2. **A card without permission is called "in use by another program"** on the Audio tab,
   because there is one flag for both. The name says "(no permission)". (`web/js/panel.js`;
   it needs the flag of hardware.md section 10, item 1.)
3. **The version still says "0.1.0-phase1"** (`BM_VERSION_STRING` in
   `include/breadmix/bm_types.h`). It is shown in the page and written into sessions.
4. **`breadmixd` without `--backend` uses the test signals,** also where a sound card is
   there. `make run` passes `--backend alsa`.
5. **Space after a click on a transport button presses that button again** and does not play
   or stop. `web/js/main.js` handles Space only when the page itself has the focus, and
   nothing takes the focus off a clicked button. Seen in Firefox 161: click Stop, press
   Space, no play.
6. **In the arrangement view the S button of a bus is partly under the meters** at the
   default lane height (Firefox, 1500 x 950).

## 7. Out of scope by decision

- **Overdubbing.** Recording and playing at the same time is refused on purpose, in the engine,
  in `bm_app` and in the protocol. While a take plays the live inputs are not heard.
- **Recording the master.** Only tracks are recorded, before their faders.
  A mix is made by playing the take.
