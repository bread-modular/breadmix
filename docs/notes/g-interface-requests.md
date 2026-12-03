# Phase g (playback, transport): requests, and changes made to shared files

The task of this phase included the transport in `bm_app` and the engine's
routing, so the changes below were made, not only asked for: each in a
commit of its own, as small as it could be. Nothing here is still open as a
request; what is left open is in `g-playback.md` ("Left for the integration
phase").

## Requests of other phases that are resolved here

- `c-interface-requests.md` 1: `bm_app` stops the transport when the
  recorder gives up (`bm_recorder_stats.error`); the take is as long as
  `frames_written`, the automation log is closed at that length, and the
  notice says "Take N was stopped early after … s: the disk is full".
- `c-interface-requests.md` 2: `finish_take_locked` closes the automation
  log before `bm_recorder_stop` removes the `RECORDING` marker.
- `b-mixer.md`, "a removed track does not fade": the engine keeps a removed
  track's source coming for the 10 ms the mixer fades the strip; a changed
  input or channel count crossfades from the old input to the new one; the
  source switch (live / take) crossfades (`bm_source_fade.h`).
- `i-arrange.md`, "what playback has to deliver" 1 to 4.

## Changes to shared files

| File | Change | Commit subject |
|---|---|---|
| `include/breadmix/bm_platform.h`, `src/os/posix/platform_posix.c` | `bm_fs_set_read_hook`: fault injection for reads (delay or error per `pread`; one atomic load per read when unused). The existing hook covers disk-changing calls only. A port of the platform layer has to implement it. | Platform: a fault-injection hook for reads |
| `include/breadmix/bm_app.h` | `bm_transport_info.take_start`, `.timeline_end`; `bm_app_seek_timeline`; the comments of play / seek / take_select say what they do in every state | bm_app: the transport runs on bm_transport …; Timeline: takes lie end to end … |
| `src/engine/app.c` | the transport no longer keeps a state of its own (`bm_tp`); timeline; recorder errors stop the transport; playback notices; a seek while stopped shows the place's automation state; `held_*` | the `bm_app:` commits |
| `src/engine/engine.c`, `tests/test_engine.c` | source fades (play, stop, seek, source switch, input change, removed track); the stop of a play is carried out after its fade; a parameter moved by hand leaves the replay; replayed changes carry their play's epoch | Engine: sources fade instead of cutting; a grabbed fader leaves the replay |
| `src/server/commands.c`, `messages.c`, `server.c` | `transport.seek` by `timeline`; `take_start`, `timeline_end`, `takes[].pos`; `play.underrun_frames`, `play.read_errors`; the sentences for `unsupported` | the `Server:` commits |
| `Makefile` | `test-long` also runs `test_playback_long` | Makefile: test-long also runs playback's long test |
| `web/js/main.js` | one line: `?test=1` (identical to `phase3/arrange`'s) | web: ?test=1 shows the page to a test on a real daemon |
| `docs/PROTOCOL.md` (4.3, 4.4, 4.7, 4.8, 5.4), `docs/ARCHITECTURE.md` (11.4, 14) | as built | the `docs/` commits |

`docs/SESSION_FORMAT.md` is unchanged: nothing on disk is new.
`web/` is otherwise unchanged: the top bar's transport (play, stop, clock,
seek line, take selector) was there and works as it is against the real
transport.
