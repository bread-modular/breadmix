# External side-chain: contract and coordination

Work: a compressor insert on a bus (a group is a bus with the group role) or
on the master can be keyed by a track (the kick); with the switch off it
listens to itself. Branch `okbrain/breadmix/036-*`. This note is for the
workers on insert effects (DSP, app/model/mixer, server/session, page) and on
group tracks, so that the pieces fit when they meet on `main`.

## Scope of the first version

- **Keyed strips: buses (groups) and the master. Not tracks.** Every track is
  mixed before any bus and before the master in each segment, so a key taken
  from a track is always complete before a bus or master insert runs: no
  ordering, no cycle, no extra latency. Keying a track by a track would need
  a topological order of tracks and a refusal of cycles; left out on purpose.
- **Key sources: tracks.** Not buses, not the master.
- **Tap point: the track after its own inserts, before its mute, fader, pan,
  sends and `to_master`** (pre-fader). The key is the kick as its own inserts
  shape it, whether it is heard or not: a muted kick, or one at -inf, still
  keys (a "ghost" key). Its channels: the track's (1 or 2).
- **The key is only listened to.** It is copied into a buffer that only the
  keyed processor reads: no sum, no send, no meter, no output. Routing does
  not change: nothing is sent twice.
- **Timing.** Key frame *i* is the same instant as audio frame *i* in every
  segment of every block, live and offline (the offline renderer uses the
  same mixer). Output is bit-identical at any block size and wherever stamped
  automation cuts the block (`tests/test_mixer_sidechain.c`).
  No latency compensation exists in BreadMix: a key track with a look-ahead
  insert keys late by that insert's latency, exactly as late as it is heard.

## Realtime API (in this branch)

`include/breadmix/bm_insert.h`: a trailing, optional member of
`bm_processor_vtbl`:

```c
void (*process_keyed)(bm_processor *p, bm_sample_t *const *io, uint32_t channels,
                      const bm_sample_t *const *key, uint32_t key_channels,
                      uint32_t nframes);
```

NULL = no side-chain input. Same as `process()` except that the detector
reads `key` (1 or 2 channels, read-only, never the memory of `io`). Switching
between `process` and `process_keyed` is not a reset.

**Compile impact.** The project builds with `-Wextra -Werror`, which includes
`-Wmissing-field-initializers`: every *positional* `bm_processor_vtbl`
initializer needs one more member (`NULL`, or the keyed function). Designated
initializers (`.process = ...`) are unaffected. Known places:
`FX_VTBL` in `src/fx/fx_private.h` (DSP), `toy_vt` in
`tests/test_mixer_inserts.c` and `ti_vtbl` in `tests/test_insert_util.h`
(app/mixer), `src/fx/fx_stub.c` if it still exists. This branch fixes the ones
on `main` and fixes the others when it merges them.

`include/breadmix/bm_ctl.h`: `BM_CTL_INSERT_KEY = 9` (8 is `BM_CTL_TRACK_OUTPUT` of the group work)

| field | meaning |
|---|---|
| `strip_kind`, `strip`, `index` | the insert slot (bus or master; a track is ignored) |
| `value.u` | a track **slot**; `BM_KEY_SELF` (listen to itself); `BM_KEY_SILENT` (external, but the track is gone) |

`BM_CTL_INSERT_SET` leaves the slot `BM_KEY_SELF`, so a new processor never
inherits a key: whoever sends a processor sends its key after it. The engine
forwards the message to the mixer like `_BYPASS` and `_PARAM`.

## Control side (done, merged with the insert and group work of `main`)

- **Model** (`bm_fx_slot_model`): `bool sidechain` (the switch) and
  `uint32_t key_track` (stable **track id**, 0 = none chosen). The id is kept
  when the switch goes off (it comes back on with the same source) and when
  the track is removed (undo brings the key back; ids are never reused, so a
  new track cannot take it over). A switch that is on with no track, or with a
  track that is gone, keys by silence: the compressor does nothing rather
  than suddenly compressing the whole bus by itself. `bm_model_insert_init`
  (zero fill) is "off, none".
- **App**: `int bm_app_insert_sidechain(bm_app *, bm_strip_kind, uint32_t
  strip_id, uint32_t slot, bool on, uint32_t track_id)`. `BM_ERR_INVALID`
  for a track strip, an empty slot or an effect without a side-chain input;
  `BM_ERR_NOT_FOUND` for an unknown strip or track id (0 is allowed: none).
  bm_app resolves ids to slots and sends `BM_CTL_INSERT_KEY` after every
  `BM_CTL_INSERT_SET` it sends for a keyed slot, and again whenever a track
  is added, removed or restored (undo / redo, session open, engine restart).
- **Effects with a side-chain input**: `compressor` (the Compressor) and
  `glue` (the Glue compressor), and `multiband` (separate low/mid/high key
  bands at the program split frequencies; see PROTOCOL.md §5.9).
  `limiter` and `filter` have none. `bm_fx.h` has
  `bool bm_fx_sidechain(const bm_fx_desc *)`; the devices use
  `FX_VTBL_KEYED` and read their detector through `fx_det` (`fx_private.h`).
- **Wire** (state and `session.json`, per insert): `"sidechain": {"on": bool,
  "track": id}`; absent = off, none (older sessions and clients). `hello.fx`
  descriptors: `"sidechain": true` for those effects. Command:
  `insert_sidechain {strip, id, slot, on, track}`.
- **Page**: the bottom FX editor of a keyable effect on a bus or the master
  shows an "External side-chain" switch and a source list of the tracks.

## Tests

`test_fx_sidechain` (the devices), `test_mixer_sidechain` (frames, routing,
no key leak), `test_app_sidechain` (engine: master, bus, group; removal,
undo, redo, restart), `test_render_sidechain` (offline), `test_server_sidechain`
(protocol, session.json); smoke workflow 19; `tests/web/browser.mjs` (the
card on the master, a bus and a group; none on a track). Not run: macOS
(no Mac here; the code is portable C11 and the page, no OS file changed),
real sound cards.
