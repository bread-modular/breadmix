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

## Status: phase 1

The shared interfaces, the lock-free primitives, the platform layer, a dummy
audio backend, the realtime engine and the controller are implemented and
tested. The mixer is implemented and tested (phase b), and so are the
recorder, the server, the web UI, and MIDI input with learn, automation
capture and the `.mid` export (phase f). Playback is a documented interface
with a stub.
See `docs/ARCHITECTURE.md`, section 14, for who builds what.

## Build

Needs a C11 compiler (GCC or Clang) and GNU Make.

```sh
make            # build/libbreadmix.a, build/breadmixd, build/tests/*
make test       # lint + unit tests + a 10 minute x 16 track fast-mode run
make san        # the same under AddressSanitizer + UBSan
make tsan       # the same under ThreadSanitizer
make soak       # 8 hours x 16 tracks through the dummy backend, fast mode
make clean
```

`make CC=clang BUILD=build-clang test` builds with another compiler into
another directory. One test: `build/tests/test_ring`; one case of it:
`build/tests/test_ring wrap`.

## Run

```sh
build/breadmixd --help
build/breadmixd --backend dummy --mode realtime --tracks 8          # until Ctrl-C
build/breadmixd --backend dummy --mode fast --duration 3600 --tracks 16 --exercise
build/breadmixd --backend alsa --list-devices                       # Linux sound cards
build/breadmixd --backend alsa --device alsa:PCH:0 --tracks 2       # one card
build/breadmixd --backend alsa --device alsa:A:0 --extra alsa:B:0   # a second card for inputs
```

The dummy backend generates test signals and discards the output. In `fast`
mode it runs as fast as the CPU allows, which is how hours of session are
tested in seconds. The exit status is 0 only if every frame was processed
and no queue overflowed.

## Layout

```
docs/               ARCHITECTURE, PROTOCOL, SESSION_FORMAT, UI_STYLE, HOST
include/breadmix/   public headers (bm_*.h): the contracts between modules
src/core/           ring buffer, control queue, insert chain, model, utilities
src/os/             the only code that includes OS headers (posix/, linux/)
src/backend/        dummy audio and MIDI backends
src/engine/         realtime engine and controller
src/daemon/         breadmixd
src/{resample,mixer,recorder,json,session,server,midi,automation,playback}/
                    modules of the later phases (stubs today)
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
