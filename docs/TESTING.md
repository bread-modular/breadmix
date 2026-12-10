# Testing BreadMix

Which tests to run when, what the everyday run covers, and what it leaves
out. The test harness itself is described in `tests/bm_test.h`, the page's
tests in [tests/web/README.md](../tests/web/README.md), the long and
hardware runs in [ARCHITECTURE.md, section 16](ARCHITECTURE.md#16-testing-and-soak).

## Which command

| When | Command | Time (24-thread dev machine, warm build) |
|---|---|---|
| What this change needs | `make check-plan` (a branch: `make check-plan BASE=main`) | under a second, runs nothing; ends with the [decision](#the-decision) |
| After every fix, and before merging or pushing | the `next:` command of the plan: `make check` with the same `BASE` or `FILES`, `UI=1` when browser tests are needed | 3.2 s with nothing routed; about 5 to 45 s with module tests; 40 s when it falls back to every test; a page file adds its browser tests, 15 to 35 s each (`drag.js`: three, 83 s) |
| Only the smoke suite | `make smoke` | 3.2 s warm; 7.6 s from an empty build directory |
| Every test program, one at a time | `make test` | 3 min 10 s to 3 min 20 s; part of the release gate, or when asked |
| The whole page | `make test-ui` | about 1 min 45 s (Node, headless Firefox); part of the release gate, or when asked |
| Before a release | `make test-full` (`test` + `test-ui`), `make san`, `make tsan`, with GCC and Clang | several minutes each |
| Long takes, kill -9, full disks | `make test-long` | about 15 min, about 80 GB of disk |

A routine merge or push needs no more than the plan's `next:` command
passing. `make test`, `make test-ui` and `make test-full` are for a release,
for the end of a phase of the module map (ARCHITECTURE.md, section 14) and
for when someone asks for them; [AGENTS.md](../AGENTS.md) has the short
procedure and when to do more.

## The decision

`make check-plan` ends with a block that says what testing the change needs,
read off the same routing `make check` uses (below):

```
$ make check-plan FILES=src/mixer/mixer.c
...
== decision
   scope: targeted: the smoke suite, 6 test program(s) of the change; no browser tests (no file the browser tests load changed)
   why:   1 path(s) routed to their own tests (the routing above); nothing shared or unknown changed
   next:  make check FILES=src/mixer/mixer.c
   stop:  when it ends with CHECK PASSED this change is tested, for merging and pushing too: do not add make test, make test-ui or make test-full
   more:  only for the cases of AGENTS.md, When to do more: a release, a request, threads, locks, ring buffers or memory ownership (make san, make tsan), ...
```

| Scope | When | `next:` runs |
|---|---|---|
| `smoke` | documents, `tools/hw/`, code of another OS: nothing has tests of its own | the smoke suite |
| `targeted` | each path routes to its own module's tests, a test program, `tools/test/` (its self-test) or a page unit test | the smoke suite and those tests |
| `targeted+browser` | a file the browser tests load changed (`web/`, `tests/web/*.mjs`, the arrangement's server code) | the above, the page unit tests it selects and those browser tests, with `UI=1` |
| `full-native` | shared code, the build or the harness, an unknown path, an odd file name, no git | every test program and the smoke suite: what `make test` runs, in parallel; `make test` after it repeats it |
| `full-native+browser` | both of the last two | every test program, and the browser tests of the changed page files, with `UI=1` |
| `none-yet` | a clean working tree on a branch with commits not in `main` | `make check-plan BASE=main`: decide from that |

`next:` keeps the `FILES`, `BASE`, `BUILD` and `SMOKE_LIST` given, exactly:
a `BASE` such as `main~1` is given as its commit, and a `FILES` or
`SMOKE_LIST` name outside `[A-Za-z0-9._/@+-]` gets `next: none` and what to
do instead, never a copy with `?` in it. Browser tests are added only when the
routing selects them, never because the change is large. When the plan looks
at the working tree only and the branch has commits not in `main`, `stop:`
and a `note:` say the branch is not covered and give
`make check-plan BASE=main`; `make check` then ends
`CHECK PASSED ... for the WORKING TREE ONLY`.

**Stop** when the `next:` command ends with `CHECK PASSED`; the line after it
says the scope passed. `CHECK FAILED`: fix and run it again (a test that fails
only under parallel load: `JOBS=1`). `CHECK INCOMPLETE` (exit status 3):
browser tests or page unit tests that the change needs could not run (no Node
or Firefox; `UI=auto`); that is not a pass. With `UI=1` the same situation
fails before building. `UI=0` leaves the browser tests out on purpose: the run
ends `CHECK PARTIAL` (exit status 0, as asked), not a pass of the change nor
ready to merge. Through `make`, a non-zero status shows as `Error N` and make
exits 2: read the last line.

Nothing here needs a package from outside: bash, git, make, xargs and the C
compiler. Node 22 and Firefox are used when they are there.

## `make check`

1. **The change.** Without arguments: what `git` shows in the working tree
   against `HEAD`: staged files (the index against `HEAD`, so a staged change
   undone in the working tree still counts), unstaged files (the working tree
   against the index) and untracked files (not ignored ones). Committed work is not looked at unless you name it:
   - `make check BASE=main`: everything since the branch left `main`
     (commits, staged, unstaged, untracked).
   - `make check FILES="src/mixer/mixer.c web/js/strips.js"`: exactly these
     paths, for example the files of the last commit
     (`FILES="$(git diff --name-only HEAD~1)"`).
2. **The routing.** Each path is mapped to tests (`tools/test/check.sh`,
   `route_path`):
   - A module's file (`src/mixer/`, `include/breadmix/bm_mixer.h`, ...): the
     test programs named after the module, and every test program that
     includes one of the module's headers, directly, through a test header
     (`tests/test_*_util.h`, rigs) or through another public header. The two
     headers that include every module, `bm_app.h` and `bm_engine.h`, are not
     followed; the smoke suite drives the whole program through them.
   - A test program (`tests/test_x.c`): that program. A test header: every
     program that includes it.
   - The page (`web/`): every Node unit test (`tests/web/*.test.js`), and the
     browser tests that load the file. `browser.mjs` is the page in mock
     mode; `transport.mjs`, `arrange.mjs` and `acceptance.mjs` run it against
     a real daemon:

     | Page file | Browser tests |
     |---|---|
     | `mock.js`, `mock_arrange.js` (mock mode only) | `browser.mjs` |
     | `transport.js`, `modes.js` | `browser.mjs`, `transport.mjs` |
     | `drag.js` (seek line, ruler, overview, lane grips) | `browser.mjs`, `transport.mjs`, `arrange.mjs` |
     | `arrange.js`, `raster.js`, `tiles.js`, `timeline.js`, `selection.js` | `browser.mjs`, `arrange.mjs` |
     | `strips.js`, `panel.js`, `folders.js` (the mixer view, the side panel) | `browser.mjs`, `acceptance.mjs` |
     | `controls.js`, `meters.js` (both views) | `browser.mjs`, `arrange.mjs`, `acceptance.mjs` |
     | anything else: `index.html`, `style.css`, `main.js`, `client.js`, `protocol.js`, `store.js`, `ui.js`, `levels.js`, new files | all four |

     A browser test file in `tests/web/` runs itself; `bidi.mjs`, the
     browser driver, runs all four.
   - The export (`src/export/`, `bm_export.h`, `src/server/export_routes.c`):
     `test_export*`. The offline renderer (`src/render/`, `bm_render.h`): its
     own `test_render*` and the export's tests, which render through it.
   - The effects (`src/fx/`, `bm_fx.h`): `test_fx*`.
   - Documents (`*.md`, `docs/`), `tools/hw/`: nothing beyond the smoke suite.
   - `tools/test/`: the self-test of this machinery (`tools/test/selftest.sh`).
   - **Safe fallback**: the build (`Makefile`), the harness
     (`tests/bm_test.h`, `tests/bm_test_util.h`), the code every module stands
     on (`src/core/`, `src/os/posix/`, `src/engine/`, `src/backend/`, the
     shared headers of ARCHITECTURE.md section 14), a new directory under
     `src/` or under this OS's `src/os/<os>/`, **any path the script does not
     know**, and any path with characters outside `A-Z a-z 0-9 . _ / @ + -`
     (white space, quotes, `;`, `$`, ...) run every test program. Running too
     much is the safe mistake. (Code of another OS, `src/os/macos/` on Linux,
     is not built and runs nothing.)
3. **Build** the library, the daemon and only the test programs that will
   run (`make -j`), then `make lint`.
4. **Run** the smoke suite and the routed programs, several at a time
   (`JOBS`, default the number of CPUs, at most 8). A program that is in both
   runs once, whole. Then the routed browser tests, one at a time.
5. **Report**: one line per program, the failed checks of each failure, the
   table of smoke workflows with ok / FAIL, and the exit status: non-zero if
   a build, the lint or any test failed.

**Logs.** Each `make check` or `make smoke` makes a new directory for its
logs, `build/check-logs/run-<date>-<time>-<mode>.XXXXXX` (by `mktemp`; the
run prints its name): `jobs/<n>.log` per program, `build.log`, `route`,
browser screenshots in `shots/`. Two runs at once never share one. The 10
newest are kept (`CHECK_KEEP=n`); older ones are removed only if they hold
the marker file `.breadmix-check-run` that the script writes, so nothing else
in the directory is touched. `CHECK_DIR=dir` puts the run directories in
`dir` instead, with the same rules. `make check-plan` writes nothing there:
it works in a temporary directory and removes it. (`build/check/`, where an
earlier version wrote, is no longer used; remove it by hand.)

**Nothing is run as shell text.** Every command (test programs, `node`,
`@run` lines) is run as a list of arguments, without a shell between, and the
settings reach the script through the environment, not spliced into a
command line. File names, `BASE`, `BUILD` and the words of
`tools/test/smoke.list` are checked first: odd file names fall back to every
test (above), a `BASE` that is not a commit, a `BUILD` or `JOBS` with odd
characters, or a smoke list word with shell syntax stop the run with exit
status 2.

Options: `UI=0` never runs browser tests, `UI=1` runs them and fails without
Node and Firefox, the default runs them when both are there and ends
`CHECK INCOMPLETE` (exit status 3), not `CHECK PASSED`, when they are not;
with `UI=0` a change that needs them ends `CHECK PARTIAL`.
`FIREFOX=...` picks the browser, as in `make test-ui`. `JOBS=1` runs one program at a time. `BUILD=build-clang
CC=clang` works as with `make test`.

`make check-plan` prints the routing of every path, the list of programs and
[the decision](#the-decision), without building or running anything:

```
$ make check-plan FILES=src/transport/transport.c
== change (FILES): 1 path(s)
   src/transport/transport.c -> module transport: test_playback_app test_source_fade test_transport
...
```

## The smoke suite

`tools/test/smoke.list`: chosen cases of existing test programs, a 10-minute
fast-mode run of `breadmixd` with 16 tracks, the page's Node unit tests and
the packaged daemon (`make dist`) run away from the repository.
No browser, no sound card (the dummy backend), about 3 s of tests on 8 at a
time. The cases are picked by name; a name that matches no test fails the run
(`tests/bm_test.h` exits 2), so a renamed test cannot silently drop out.

The workflows it checks, as `make smoke` prints them:

| # | Workflow | Checked by |
|---|---|---|
| 1 | Start breadmixd and open its page; only this machine unless told otherwise | `test_breadmixd` (the real daemon: page, files, refusals), `test_server` (Host/Origin, binding) |
| 2 | Build a mix from the page: tracks, inputs, buses, fader, pan, mute, solo, sends | `test_breadmixd` over the WebSocket, `test_app` |
| 3 | The mix is what the controls say: gains, pan law, sends, solo rules, ramps | `test_mixer` (all of it, 50 ms) |
| 4 | Two pages open at once stay in step | `test_server`, `test_playback_server` |
| 5 | Sessions: new, list, open, save, saved without being asked, damaged files | `test_breadmixd`, `test_session`, `test_integration` |
| 6 | Record a take: one file per armed track, sample-exact start and stop | `test_recorder`, `test_integration` |
| 7 | The first session of the README: tracks, learn, record, play, quit, start again, open, play | `test_integration record_play_quit_open_play` (every module real, compared to the sample) |
| 8 | Play a take with its moves; Play, Stop, seek; LIVE / TAKE | `test_playback_app`, `test_playback_roundtrip`, `test_transport`, `test_breadmixd` |
| 9 | Mix a take afterwards (mute, solo, level in TAKE), kept with the take | `test_playback_app`, `test_take_mix` |
| 10 | Delete a clip, a track or a range, undo and redo; delete a whole take | `test_edits`, `test_playback_app`, `test_playback_server` |
| 11 | MIDI learn; controller moves recorded with the take; the .mid export | `test_midi_e2e`, `test_midi_control`, `test_automation_mid` |
| 12 | The arrangement view's data: takes, waveforms, automation lanes | `test_arrange_server`, `test_arrange` |
| 13 | A take cut short is repaired when its session is opened | `test_recover` |
| 14 | 16 tracks for ten minutes of audio, nothing dropped | `breadmixd --mode fast` |
| 15 | The page's own logic: levels and fader taper, meter frames, messages, the client, the timeline, dragging | `node --test tests/web/logic.test.js timeline.test.js drag.test.js` |
| 16 | Export a take: the master, its stems or one track, a range, WAV or MP3; download it | `test_export_server` (over the WebSocket and HTTP; compared with the renderer when the build has it), `test_export` (WAV to the sample, MP3 frames and the bundled encoder's LAME tag) |
| 17 | The package of `make dist`, moved anywhere: its own encoder, its page, an MP3 export | `tools/test/dist_check.sh`: the tarball extracted outside the repository and started from another folder with no library path variables; the running daemon must have loaded `lib/`'s encoder and no other LAME; with Node a take is exported as MP3 and its LAME tag (and ffmpeg, when present) must give the take's exact length |
| 18 | Group tracks: make a group of the selected tracks, move tracks, ungroup; heard once, through the group, live, in a take and in an export | `test_mixer_groups` (exact values, every mute and solo combination against a reference, crossovers), `test_app_groups` (the operations, undo, refused while recording, the live and the take's audio through the engine), `test_server_groups` (the messages), `test_session_groups`, `test_render_groups` |
| 19 | Duck a bus, a group or the master by a kick (external side-chain): measured, heard once, the key never heard; removed, undone, saved and opened; offline the same | `test_fx_sidechain` (the compressors keyed: the reduction against the curve), `test_mixer_sidechain` (the key's frames at any block size, no trace of the key, nothing heard twice), `test_app_sidechain` (through the engine: removal, undo, redo, restart, groups), `test_server_sidechain` (the message, every client, session files), `test_render_sidechain` |
| 20 | Mono or stereo buses and groups; a bus on direct outs of the sound card, with the master or instead of it, on any two channels; several outputs of a bus and of the master; a bus as send bus or mix bus with tracks routed to it: heard where it plays, undone, saved and opened; offline the same | `test_mixer_buses` (exact values of both widths, every output with a switch of its own, the crossover between the master and a direct out, an output that stays untouched while another goes, the master's further outputs, the same samples at any block size), `test_engine` (which channels each switch has, kept until a fade is over), `test_app_buses` (through the engine: which output of the dummy card carries what, lists of outputs, the master's, a mix bus and its tracks, undo, redo, restart, refused while recording, a bus's effects made again for its width), `test_server_buses` (the messages, `state.engine.outs`), `test_session_buses` (the files, those of before, the model's rules), `test_render_buses` |

### How much of what users do

Measured against a list of 28 things a user commonly does, taken from the
README's first session and the sections of the [user guide](USER_GUIDE.md):

| | Workflow | Smoke |
|---|---|---|
| 1 | Start BreadMix, open the page | yes (1) |
| 2 | Open it from another computer, or only from this one | yes (1) |
| 3 | Create, list and open sessions | yes (5) |
| 4 | Add a track, choose its input, mono or stereo | yes (2) |
| 5 | Fader, pan, mute, solo, sends; add a bus | yes (2, 3) |
| 6 | Hear the inputs through the mixer | yes (3, 7) |
| 7 | Sample rate, block size, 16 or 24 bit | yes (2, 6) |
| 8 | Arm tracks, record a take | yes (6, 7) |
| 9 | Stop: one WAV file per track on the disk | yes (6) |
| 10 | Play the take with the moves of the recording | yes (7, 8) |
| 11 | Play, stop, seek | yes (8) |
| 12 | LIVE / TAKE | yes (8) |
| 13 | Mix a take afterwards | yes (9) |
| 14 | Arrangement view: waveforms, automation lanes | data only (12): the drawing is `make test-ui` |
| 15 | Delete a clip, a track, a range; undo, redo | yes (10) |
| 16 | Delete a whole take | yes (10) |
| 17 | MIDI learn | yes (11), with the dummy MIDI backend |
| 18 | Download the automation as .mid | yes (11) |
| 19 | Quit, start again, open the session, play | yes (7) |
| 20 | Crash recovery of a take | yes (13) |
| 21 | Two pages at once | yes (4) |
| 22 | Long sessions with many tracks | partly (14): 10 minutes, fast mode; hours are `make test-long` |
| 23 | Choose a real sound card | no: `make test` (ALSA on a simulated kernel), real cards by hand |
| 24 | Several input cards, clock matching | no: `make test` (`test_alsa_sim`, `test_resample_drift`) |
| 25 | Disk nearly full, slow disk | no: `make test`, `make test-long` |
| 26 | Work in the page: mouse, touch, keys | no: `make test-ui` |
| 27 | A real MIDI controller | no: `test_rawmidi` in `make test` (named pipes), hardware by hand |
| 28 | Export a take as WAV or MP3 and download it, also from another computer | yes (16) |

**23 of 28, about 80 %**, counting 14 and 22 as partly. All 23 are checked
below the page: through `bm_app` and through the WebSocket messages the page
sends, never by clicking in a browser.

### Limitations

- **No browser in the smoke suite.** A page that does not load, a button that
  sends the wrong message or a broken layout is found by `make test-ui` (or by
  `make check` when a file of the page changed and Firefox is installed), not
  by `make smoke`.
- **No sound card in smoke.** The dummy backend stands in. Passing the suite
  does not validate real-device timing, drivers, routing, or permissions.
  See [Linux hardware runs](notes/hardware.md) and the
  [macOS validation](ROADMAP.md#macos-validation). Mac device listing,
  prompt-free consent tests and virtual MIDI are not physical-device tests.
- **Short.** Ten minutes of audio, takes of seconds. Hours, 4 GiB files,
  `kill -9` and full disks are in `make test` (short forms) and
  `make test-long`.
- **Routing is by module, not by line.** A change in `src/server/ws.c` runs
  every server test. Callers that reach a module only through `bm_app.h` or
  `bm_engine.h` (most whole-program tests) are not routed; the smoke suite
  covers them on its common paths, `make test` completely. Changes to the
  code under every module (`src/core/`, `src/engine/`, ...) fall back to
  every test program; for the rest, `make test` is part of the release gate.
- **Parallel runs.** `make check` runs programs at the same time; `make test`
  runs them one after another, which is what the timing-sensitive tests were
  written for. All programs passed three runs out of three with 12 at a time
  on the development machine, but a loaded or small machine can make a timing
  test fail in `make check` that passes in `make test`. `JOBS=1` rules that
  out.
- **The change is what git sees.** Files ignored by `.gitignore` are not
  changes. Without `BASE` or `FILES`, commits are not changes: a clean tree
  runs the smoke suite only, and says so.

## Adding tests

- A new `tests/test_<module>*.c` is built and run by `make test` without a
  Makefile edit, and routed by `make check` when it is named after its module
  or includes the module's header.
- A new `tests/web/<name>.test.js` (Node, no browser) runs with every change
  to the page and in `make test-ui`. A new browser test `tests/web/<name>.mjs`
  runs when it changes; add it to `UI_TESTS` in the Makefile to make it part
  of `make test-ui`.
- A workflow that users do often and the smoke suite does not cover: add a
  `## ` line and the cases that check it to `tools/test/smoke.list`. Its words
  are plain: program names, case names of `A-Z a-z 0-9 _`, `@run` arguments
  of `A-Z a-z 0-9 . _ / @ + = : , -` (and `$BUILD`); no quoting, no shell. Keep the
  suite to seconds: pick cases, not whole slow programs (`build/tests/test_x`
  prints nothing per case; time one with `time build/tests/test_x case_name`).
- A new module or directory: add it to `route_path` in `tools/test/check.sh`
  (until then its files fall back to every test), and a line to
  `tools/test/selftest.sh`.
