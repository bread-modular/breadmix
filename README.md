# BreadMix

BreadMix records many tracks at once and mixes them live. It is made for
sessions that last for hours, with one or more sound cards as inputs.

It has two parts:

- `breadmixd`, a program that runs on your computer, talks to the sound
  cards and writes the recordings.
- A web page that `breadmixd` serves to your own browser. This is where you
  work. With `make run`, other computers on your network can open it too.

The BreadMix core is C11. macOS uses a small Objective-C adapter for
microphone consent. MP3 export uses LAME 3.100, built offline from the
verified source archive in this repository. There is no system LAME to install.

## What it does today

- **Tracks.** Each track takes one sound card input (mono) or two adjacent
  inputs (stereo). Up to 64 tracks.
- **Mixer.** Every track has a fader, pan, mute, solo, and one send per bus.
  There are 2 buses to begin with, up to 8, and one master.
- **Insert effects.** Add **Contour EQ** to a track, bus or master for a five-band filter with live input and output spectra. [Using the EQ](docs/USER_GUIDE.md#contour-eq).
- **Live monitoring.** You hear the inputs through the mixer.
- **Recording.** Each armed track goes to its own file, before the fader.
  48 kHz / 24 bit unless you choose otherwise. Fader, pan, send, mute and
  solo moves are recorded with the audio, on the same sample clock.
- **Playback.** A take plays through the same mixer, with the fader, mute and
  solo moves of the recording. The controls in the mixer stay where you have
  them. **LIVE / TAKE** in the top bar switches between your mixer with the
  live inputs and the take, which you can mute, solo and level afterwards.
- **MIDI learn.** Faders, sends, pans, mutes and solos can follow a MIDI
  controller.
- **Several input cards.** On Linux, further cards are matched to the clock
  of the first while you record. On macOS, select a manual Aggregate Device
  to combine cards.
- **Crash recovery.** A take that was cut short is repaired when you open its
  session.
- **Two views.** A mixer, and an arrangement view that shows one take on a
  timeline, with waveforms and automation lanes.
- **Naming.** Double-click a take’s name in the Session side panel to rename it.
- **Deleting.** A whole take, or inside a take a clip, a track or a range over
  several tracks, with undo.

## What it does not do

- No overdubbing: it records or it plays, never both.
- It does not record the master or the buses. Only tracks are recorded.
- No other editing: clips cannot be moved, copied or trimmed.

Planned work, open questions and known problems are in
[docs/ROADMAP.md](docs/ROADMAP.md).

## Platforms

| System | State |
|---|---|
| Linux | Works. Uses the kernel's ALSA interface directly, without alsa-lib. |
| macOS | Native CoreAudio and CoreMIDI. [Mac setup](docs/MACOS.md); virtual MIDI tested, physical audio and MIDI checks pending. |
| Windows | Planned later. |

On Linux, the sound card support has been run on one laptop with a built-in
codec and HDMI outputs. USB cards, cards with more than 2 inputs and real MIDI
controllers have not been tried yet. The list is in
[docs/ROADMAP.md](docs/ROADMAP.md#4-not-verified-yet-and-open-questions).

## What you need

- Linux: GCC or Clang, GNU Make, `sha256sum`, and the kernel sound headers
  (`/usr/include/sound/asound.h`).
- macOS: Apple Command Line Tools (Clang and `make`); see
  [Mac setup](docs/MACOS.md).
- A web browser. Only Firefox has been tested.
- A sound card. Without one you can use built-in test signals.
- Disk space: about 0.52 GB per mono track and hour at 48 kHz / 24 bit.

Node and Python are needed only for some tests and measuring tools.

## Build

On macOS, `make build` creates `build/BreadMix.app`. Open it to start the
engine automatically in the menu bar, then click the BreadMix icon and choose
**Open UI**. The app bundles its engine, MP3 encoder, and web files. See [Mac
setup](docs/MACOS.md) for signing and distribution.

For the command-line build on either platform:

```sh
make
```

This builds `build/breadmixd`, its required shared encoder under `build/lib/`,
and the tests. Run the development build from this directory because it looks
for the page in `web/`, or pass `--web DIR`.

To package for the current OS and architecture, run `make dist`. Extract
`build/dist/breadmix-<OS>-<arch>.tar.gz` anywhere and keep `breadmixd`, `lib/`,
and `web/` together. From the extracted directory, run
`./breadmixd --backend coreaudio` on macOS or `./breadmixd --backend alsa` on
Linux. From another working directory, use `--web /path/to/extracted/web`.
The tarball includes the LAME source, license, and rebuild instructions in
[`third_party/lame`](third_party/lame/NOTICE.md).

## Start it

```sh
make run
```

This builds `breadmixd` if needed and opens <http://localhost:8686/> in your
browser. It selects ALSA on Linux and CoreAudio on macOS. Ctrl-C in the
terminal ends it. See [Mac setup](docs/MACOS.md) for `--backend coreaudio`,
microphone permission, and choosing devices.

Other computers on the network can open the page at the addresses the terminal
prints (`from other machines: http://192.168.1.20:8686/`). **There is no
password**: anyone on the network can control BreadMix. On a network you do not
trust, use `make run BIND=127.0.0.1`.

> **Turn your speakers down first, or use headphones.** BreadMix starts
> with no tracks, so nothing is heard at first. A track you add is at 0 dB, and
> you hear its input as soon as you choose one. On a laptop, the microphone and
> the speakers can feed back.

To look around without a sound card:

```sh
make run RUN_BACKEND=dummy
```

The inputs are then test tones, and the output is thrown away.

Other ways to start it:

```sh
make run PORT=9000                              # another port
make run BIND=127.0.0.1                         # only this computer can open the page
make run OPEN=                                  # do not open a browser
make run RUN_ARGS="--sessions /mnt/takes"       # keep sessions somewhere else
make run RUN_ARGS="--tracks 16"                 # start with 16 tracks (default: none)
build/breadmixd --backend alsa --list-devices   # which sound cards are there
build/breadmixd --backend alsa --device alsa:PCH:0
build/breadmixd --help                          # every option
```

Running `build/breadmixd` directly with no `--backend` uses test signals,
not your sound card. By default it listens on this computer only.

On Linux, if another program holds the sound card, the page opens all the same.
See [docs/SOUND_CARDS.md](docs/SOUND_CARDS.md).

## Your first session, in five minutes

1. Start BreadMix with `make run` and look at the page.
2. If the side panel is not open, click the menu button (three lines, top
   right). On its **Session** tab click **New…**, type a name and click **Create**. Recording needs an open
   session. It becomes a directory under `~/BreadMix`.
3. Click **+ Track**. The new strip says "no input". Click that text, choose the
   card, mono or stereo, and the channel, then click **Set**.
4. Make a sound. The track's meters move, and you hear it. Use the fader to set
   how loud you hear it. The fader does not change what is recorded. Set the
   recording level on the sound card.
5. Check that **R** (record arm) is lit on the track. It is lit on new tracks.
   Click R on the tracks you do not want.
6. Click **REC**. Play something and move the fader.
7. Click the stop button. The take is finished and selected.
8. Click the play button. You hear the take with the moves you made.
9. Press **Tab** to see the take on the timeline. Press Tab again for the mixer.
10. Stop, and click **LIVE** to hear the inputs again.

The files are in `~/BreadMix/<session name>/takes/0001/`, one WAV file per
track.

## Documentation

For users:

- [docs/USER_GUIDE.md](docs/USER_GUIDE.md): the two views, the mixer, MIDI
  learn, recording, playback, files on disk, crash recovery.
- [docs/MACOS.md](docs/MACOS.md): Mac launch, mic permissions, safe
  monitoring, Aggregate Devices and MIDI inputs.
- [docs/SOUND_CARDS.md](docs/SOUND_CARDS.md): choosing sound cards on Linux,
  several cards, PipeWire, permissions, realtime priority, latency.
- [docs/TROUBLESHOOTING.md](docs/TROUBLESHOOTING.md): what to do when something
  is wrong.
- [docs/ROADMAP.md](docs/ROADMAP.md): planned work, what has not been
  verified, known problems.

For developers:

- [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md): the spec. Threads, mixer, clocks,
  recording, playback, which file does what.
- [docs/PROTOCOL.md](docs/PROTOCOL.md): HTTP and WebSocket between page and
  daemon.
- [docs/SESSION_FORMAT.md](docs/SESSION_FORMAT.md): files on disk.
- [docs/UI_STYLE.md](docs/UI_STYLE.md): how the page looks.
- [docs/TESTING.md](docs/TESTING.md): which tests to run when, what they
  cover.
- [docs/HOST.md](docs/HOST.md): the development machine.
- [docs/notes/](docs/notes/): measurements and decisions of each phase. Real
  sound cards: [hardware.md](docs/notes/hardware.md). The whole program:
  [integration.md](docs/notes/integration.md).

## Tests

After a fix, run:

```sh
make check      # lint, a smoke suite of common workflows, and the tests of what you changed
```

It looks at what `git` shows as changed in your working tree (staged,
unstaged and untracked files), builds only what it runs, and takes a few
seconds when the change is in one module; changes to shared code or to files
it does not know run every test (about 40 s). For committed work, name the
change: `make check BASE=main` or `make check FILES="src/mixer/mixer.c"`.
`make smoke` runs only the smoke suite (about 3 s).

`make check-plan` (on a branch: `make check-plan BASE=main`) shows what would
run and decides: the scope the change needs, why, the exact command to run
next and when to stop. When that command passes, the change is tested, for
merging and pushing too ([AGENTS.md](AGENTS.md)). Which workflows the smoke
suite covers, and what it leaves out: [docs/TESTING.md](docs/TESTING.md).

For a release, when asked for, and for everything else:

```sh
make test       # every unit test and a short run of the daemon
make san        # the same with AddressSanitizer and UBSan
make tsan       # the same with ThreadSanitizer
make soak       # 8 hours x 16 tracks of test signals, faster than real time
make test-ui    # the page: Node unit tests and headless Firefox (Node 22, Firefox)
make test-full  # make test and make test-ui
make test-long  # very long takes, kill -9, a full disk; see below
make clean      # removes build/, build-san/ and build-tsan/
```

- On Linux, `make test` can open the sound card for a few seconds if it is free.
  For what Mac automated tests do and do not establish, see
  [macOS validation](docs/ROADMAP.md#macos-validation).
- `make test-long` records, kills, repairs and plays takes of hours through the
  recorder, the automation log, the playback reader, the arrangement view and
  the whole daemon. It needs about 80 GB free under `build/`. Its takes shorten
  themselves when there is less. It takes about a quarter of an hour on an NVMe
  drive and deletes what it wrote. With Node and Firefox installed, a browser
  looks on.
- `make CC=clang BUILD=build-clang test` uses another compiler and another
  directory.
- `build/tests/test_ring` runs one test program, `build/tests/test_ring wrap`
  one case of it.
- `build/breadmixd --backend dummy --mode fast --duration 3600 --tracks 16 --exercise --no-server`
  runs an hour of test signals as fast as the CPU allows, with moving faders and
  without the page. `--mode fast` needs `--duration`. With `--duration` the exit
  status is 0 only if every frame was processed and nothing was dropped.
- The tests of the page need Node 22 and Firefox and are not part of
  `make test`; `make test-ui` runs them, and `make check` runs those of the
  part of the page you changed (`UI=1` in the plan's command: they cannot be
  skipped without the check saying so): [tests/web/README.md](tests/web/README.md).

## Source layout

```
docs/               the documents above
include/breadmix/   public headers (bm_*.h): the contracts between modules
src/core/           ring buffer, control queue, insert chain, model, utilities
src/os/             the only code that includes OS headers (posix/, linux/)
src/backend/        dummy audio and MIDI backends, the list of backends
src/engine/         realtime engine and controller
src/daemon/         breadmixd
src/{resample,mixer,recorder,json,session,server,midi,automation,playback,transport}/
                    the modules
src/arrange/        what the arrangement view is fed from
web/                the page
tests/              the test harness and the tests
tools/hw/           scripts for runs on real sound cards
tools/test/         make check and make smoke (docs/TESTING.md)
```
