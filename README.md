# BreadMix

A multi-track audio recorder and live mixer with MIDI automation: a C daemon
(`breadmixd`) and a web page it serves on `127.0.0.1`.

Sound card inputs → tracks (fader, pan, mute, solo, sends) → buses → master →
outputs, heard live; armed tracks recorded pre-fader to one RF64 file each
for hours, with fader and send moves recorded on the same sample clock;
takes played back through the same mixer. MIDI controllers are bound to
faders with "learn".

C11 with libc, libm and pthreads only. No third-party libraries: audio I/O,
file formats, resampling, HTTP, WebSocket and JSON are all in this
repository. Linux first, macOS next, Windows later.

## Quick start

Needs a C11 compiler (GCC or Clang) and GNU Make; nothing else.

```sh
make run
```

builds `build/breadmixd`, starts it on the machine's sound card and opens
`http://127.0.0.1:8686/` in the browser. Ctrl-C ends it. If another program
holds the card (PipeWire, a browser tab that plays), the page comes up all
the same and says so: choose the card in the side panel (☰, Audio) and
press Apply.

Without a sound card, or just to look around:

```sh
make run RUN_BACKEND=dummy     # test tones as inputs, the output is discarded
```

On the page:

1. ☰ (top right) → Session → "New…": a name. Sessions are directories
   under `~/BreadMix` (`make run RUN_ARGS="--sessions /somewhere/else"`).
2. "+ Track" adds a track; the button under its name chooses its input
   (card, channel, mono or stereo). "+ Bus" adds a bus, and with it a send
   on every track; there are two to begin with, and one master. M and S
   are mute and solo.
3. LEARN, click a fader or a send, move a knob on the MIDI controller,
   "Done": the control follows the controller from then on.
4. R on a strip arms the track (a new track is armed). Record: each armed
   track goes to a file of its own, before its fader, 48 kHz / 24 bit;
   fader and send moves are recorded with it. Stop ends the take.
5. MIXER / ARRANGE (or the key V) switches between the mixer and the
   arrangement view: the takes on a timeline, with waveforms and
   automation lanes. Click a place, press Play: the take is heard through
   the mixer and the faders move as recorded.
6. A take is on the disk under `~/BreadMix/<session>/takes/`, one WAV file
   per track (RF64 above 4 GiB) with `automation.mid` next to them
   (`docs/SESSION_FORMAT.md`).

`make run PORT=9000 RUN_ARGS="--tracks 16"` and `build/breadmixd --help`
for the rest.

## Status

Everything the first version was to have is built and tested as one
program (`docs/notes/integration.md`): the mixer with sends, buses, master,
mute and solo; several sound cards as inputs, each on its own clock; MIDI
learn for every fader and send; recording with automation, crash recovery
and RF64; playback with the automation replayed; the two views of the page.
There are no effects yet; every strip has the insert slots for them
(`bm_insert.h`).

Linux (ALSA, without alsa-lib) is the one platform so far. What was tried
on real sound cards is in `docs/notes/` (the files of phase 4b).

## Build and test

```sh
make            # build/libbreadmix.a, build/breadmixd, build/tests/*
make test       # lint + every test + a 10 minute x 16 track fast-mode run
make san        # the same under AddressSanitizer + UBSan
make tsan       # the same under ThreadSanitizer
make test-long  # hours and gigabytes: see below
make soak       # 8 hours x 16 tracks through the dummy backend, fast mode
make clean
```

`make CC=clang BUILD=build-clang test` builds with another compiler into
another directory. One test: `build/tests/test_ring`; one case of it:
`build/tests/test_ring wrap`.

`make test-long` records, kills, repairs and plays takes of hours through
the recorder, the automation log, the playback reader, the arrangement
view and the whole daemon (an 8 h 20 min take of 16 tracks, 78 GB; every
file past 4 GiB). It needs about 80 GB free under `build/` (a take
shortens itself, and says so, when there is less), a quarter of an hour on
an NVMe drive, and deletes what it wrote. With Node and Firefox installed
a browser looks on.

The tests of the page (`tests/web/`, Node 22 and Firefox, no packages) are
not part of `make test`; `tests/web/README.md` says how they are run.

## The daemon by hand

```sh
build/breadmixd --help
build/breadmixd --backend alsa --list-devices                       # Linux sound cards
build/breadmixd --backend alsa --device alsa:PCH:0 --tracks 2       # one card
build/breadmixd --backend alsa --device alsa:A:0 --extra alsa:B:0   # a second card for inputs
build/breadmixd --backend dummy --mode realtime --tracks 8          # test tones, until Ctrl-C
build/breadmixd --backend dummy --mode fast --duration 3600 --tracks 16 --exercise --no-server
```

The dummy backend generates test signals and discards the output. In `fast`
mode it runs as fast as the CPU allows, which is how hours of session are
tested in minutes. With `--duration` the exit status is 0 only if every
frame was processed and nothing was dropped.

## Layout

```
docs/               ARCHITECTURE, PROTOCOL, SESSION_FORMAT, UI_STYLE, HOST
include/breadmix/   public headers (bm_*.h): the contracts between modules
src/core/           ring buffer, control queue, insert chain, model, utilities
src/os/             the only code that includes OS headers (posix/, linux/)
src/backend/        dummy audio and MIDI backends
src/engine/         realtime engine and controller
src/daemon/         breadmixd
src/{resample,mixer,recorder,json,session,server,midi,automation,playback,transport}/
                    the modules
src/arrange/        what the arrangement view is fed from: peak cache, automation queries
web/                the UI page: mixer view and arrangement view
tests/              our own test harness (bm_test.h) and the unit tests
```

## Documents

- [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md): threads, data flow, mixer
  graph, clock model, drift correction, recording and recovery, playback,
  insert slots, the module map.
- [docs/PROTOCOL.md](docs/PROTOCOL.md): HTTP endpoints, WebSocket messages,
  the binary meter frame.
- [docs/SESSION_FORMAT.md](docs/SESSION_FORMAT.md): session directories,
  track files, the automation log, recovery.
- [docs/UI_STYLE.md](docs/UI_STYLE.md): design tokens and control shapes for
  the web page.
- [docs/HOST.md](docs/HOST.md): the development machine's hardware.
