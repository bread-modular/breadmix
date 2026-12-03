# Phase c (recorder): requests to the owners of other files

Nothing here blocks the recorder. These are places where another module's
file would have to change for the whole to be as good as its parts; they are
written down instead of made, as section 14 of ARCHITECTURE.md asks.

## 1. `src/engine/app.c`: stop the transport when the recorder gives up

`bm_recorder_stats.error` becomes `BM_ERR_NO_SPACE` or `BM_ERR_IO` when the
disk thread has ended a take by itself (the files are already closed and
valid at that moment). The transport keeps running until someone stops it;
`bm_app` has this on its list as "(h) stop automatically when
`bm_recorder_stats.error` is set". Two details for whoever writes it:

- The take's real length is then `bm_recorder_stats.frames_written`, not
  the frame count of the engine's `BM_EVT_TRANSPORT`. `bm_automation_stop`
  should be given that shorter length, so the log ends where the audio
  ends. (If it is given the longer one nothing breaks: events past the end
  of the audio are never reached.)
- `bm_recorder_stop` returns the error in this case although the files are
  fine. `finish_take_locked` reports "closing the audio files failed", which
  is the wrong sentence for it; "the take was stopped early: <error>" is
  what happened.
- After the error the engine goes on offering blocks, the recorder refuses
  them, and the engine counts them in `rec_dropped_blocks`. That counter is
  therefore "blocks not recorded", not only "ring full". The recorder's own
  `dropped_blocks` counts ring-full only.

## 2. `src/engine/app.c`: order of closing a take

SESSION_FORMAT.md 2.4 says the `RECORDING` marker is removed "last of all",
after the automation log is closed and `automation.mid` is written. The
glue is `bm_recorder_stop` (which removes the marker, as its GLUE comment
says) followed by `bm_automation_stop`. A crash between the two leaves a
take without a marker whose log was not closed.

The smallest fix is in `finish_take_locked`: call `bm_automation_stop`
before `bm_recorder_stop`. The recorder does not care about the order. The
`.mid` export can stay last: it is a convenience file that is rebuilt from
the log.

## 3. `src/engine/app.c`: a take that fails to start leaves a directory

`start_take_locked` calls `bm_recorder_stop(recorder, 0)` when
`bm_automation_start` or the push of `BM_CTL_TRANSPORT_RECORD` fails. The
result is a complete, valid take of zero frames: a directory with
`take.json` and empty track files, which then shows up in the take list
(and, until the automation module exists, every press of Record makes one).
`bm_recorder_start` itself removes what it created when it fails; for a
failure after it, the recorder would need a `bm_recorder_cancel()` that
deletes the take instead of finishing it. Say so and phase c adds it; it is
ten lines.

## 4. `bm_app_get_status`: time left

`disk_seconds_left` is free bytes divided by the byte rate. The recorder
stops a take when less than its reserve is free (64 MiB plus ten seconds of
the take), so the honest number is a little smaller:

- no take active: `bm_recorder_time_left(session_dir, rate, bits,
  armed_channels, &free, &seconds)`;
- during a take: `bm_recorder_stats.seconds_left` (it is in `bm_status.rec`
  already).

## 5. `tests/bm_test_util.h`

`bm_test_rmtree` is fine. Nothing needed; the recorder tests bring their own
helpers (`tests/test_recorder_util.h`, `tests/test_recorder_engine.h`).

## Changes phase c did make to shared files

Each in a commit of its own, with the reason in the commit message:

- `include/breadmix/bm_platform.h`, `src/os/posix/platform_posix.c`:
  `bm_fs_set_fault_hook` (fault injection for every disk-changing file
  call; one atomic load per call when unused), `bm_file` keeps its path,
  and the comment of `bm_file_truncate` now promises zero-filled extension.
  A Windows port of the platform layer has to implement the hook too: the
  recorder's and the recovery pass's fault tests are portable and depend on
  it.
- `Makefile`: the `test-long` target.
- `docs/ARCHITECTURE.md` (11.1, 16), `docs/SESSION_FORMAT.md` (2, 5.3, 9):
  brought in line with what the recorder does; listed in
  `c-recorder.md`.
