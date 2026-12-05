# Phase h: insert effects in the controller, the mixer and the renderer

How the insert slots of the model (`bm_fx_slot_model`, `bm_model.h`) become
processors on the realtime side and offline, and how those processors live
and die.  Code: `src/engine/app.c` ("Insert effects"), `src/mixer/mixer.c`,
`src/render/render.c`.  Tests: `tests/test_app_inserts.c`,
`tests/test_mixer_inserts.c`, `tests/test_render_inserts.c` (the processors
are the build's real effects wrapped by `tests/test_insert_util.h`, which
counts every call and checks it against `bm_insert.h`).

## Where they run

Section 5 of ARCHITECTURE.md has the place: a track's chain after its source
is copied (the recorder and the input meter see the dry source), a bus's and
the master's on their sums, all before the faders.  An occupied slot runs also
on silence (an effect's tail), for every segment of a block (`nframes` from 1
to the block size: the mixer cuts blocks at stamped changes); a bypassed one
does not run and is reset when bypass is switched off.  Latency is not
compensated in v1.  NaN or garbage out of an effect stops at its strip (the
mixer sanitises after the chain).

**The model.** Each `bm_track_model`, `bm_bus_model` and `bm_master_model`
has `inserts[BM_MAX_INSERTS]` of `bm_fx_slot_model`: the type name (`""` =
empty), bypass, and the values of the effect's parameters, within their
ranges (`bm_model_insert_clamp`: a `bool` or `enum` is a whole number).
Inserts are not automated: a take plays, and exports, through the inserts the
strips have now. With them `bm_model` is about 92 KB: it is copied into memory
of its own, never onto the stack of a thread other than main (512 KB on
macOS).

**The calls** (`bm_app_insert_set`, `_bypass`, `_param`) change the model and,
while the engine runs, the realtime side; they are allowed while recording,
are undoable (consecutive moves of one parameter are one step) and mark the
session for saving. They raise no revision and queue no event: the server
broadcasts the `state` itself.

**Life of a processor** (`src/engine/app.c`, "Insert effects"):

1. *Made* on a control thread under `lock`: `bm_fx_create`, `prepare` for the
   stream's rate, block size and the strip's channel count, every parameter
   set, `reset` (so it starts at its values, without a ramp).  Outside `vlock`,
   so a controller's move does not wait for it, except in undo and redo (the
   history may only be read under `vlock`; an undo is rare).
2. *Registered* in `fx_owned` and *sent* in `BM_CTL_INSERT_SET` (with the slot's
   `BM_CTL_INSERT_BYPASS`), after the strip's own configuration and in the same
   group, so the audio thread never sees one without the other.
3. *Running*: parameters as `BM_CTL_INSERT_PARAM`, bypass as `_BYPASS`.
4. *Given back*: a replaced or cleared processor comes back in
   `BM_EVT_INSERT_RETIRED` (held by the engine when the event queue is full),
   leaves `fx_owned` and is destroyed on the control side.
5. *Engine gone* (stop, a failed start, a restart for new settings, a session
   opened or closed): once the stream has stopped and its events have been
   read, whatever is still in `fx_owned` (in the mixer, in the unread control
   queue, or in an event that was lost) is destroyed, before the mixer is. The
   next start makes all of them again from the model.

So every processor is destroyed exactly once, on the control side, and only
when the audio thread can no longer reach it; nothing is freed on the audio
thread and nothing it uses is allocated there. A processor stays in its slot
while its type, its strip and the strip's channel count stay: a removed strip
gives its processors back, a track changed between mono and stereo gets new
ones prepared for its new count (the mixer runs a track's processor only on
the channel count the track had when it got it, so the old ones are left out
until replaced), undo and redo compare the restored model with what runs and
change only what differs.

**What cannot be made.** An effect whose processor cannot be made or
prepared (out of memory, a type this build does not have) at an engine start,
an undo or a channel change leaves its slot empty on the realtime side with a
notice to the user; the model keeps it and the next start tries again. A call
that cannot make its effect fails (`BM_ERR_NOMEM`, the prepare's error) and
changes nothing. An offline render (`bm_render.h`) fails instead: an export is
never silently without an effect.

**Offline** (`src/render/`): the renderer makes the model's processors for
the take's rate and `BM_RENDER_BLOCK`, puts them into its own mixer after the
strips' configuration and destroys them with it; a bypassed slot is not made.
A stem has its track's inserts but not those of the buses or the master. With
effects, the pre-roll of a range is mixed with the take's audio from at least
`BM_RENDER_FX_PREROLL_MS` before it, so the effects have heard what comes
before (exact when that reaches the take's start).

## The stack

`bm_model` grew from 34 KB to about 92 KB (4 slots of 196 bytes on 73
strips).  The copies `app.c` made on the stack (opening a take, saving the
session, starting a take, undo, a new session) are on the heap now; nothing
in `src/` keeps a `bm_model` on a thread's stack (checked with
`-fstack-usage`: the largest frame in `src/` is the realtime thread's warm-up
array).  macOS gives other threads than main 512 KB.
