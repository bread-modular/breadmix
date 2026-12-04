# x: exports (WAV / MP3 of takes)

What was built, what it relies on, what is left. The contract is
PROTOCOL.md 10 (page), SESSION_FORMAT.md 13 (disk), ARCHITECTURE.md 19
(design).

## Pieces

| File | What |
|---|---|
| `include/breadmix/bm_export.h` | the module: jobs, snapshot of the mix, source interface, caps |
| `src/export/export.c` | job table (one mutex), the `bm-export` thread, `.part` directory, rename, manifest, cleanup |
| `src/export/export_wav.c` | WAV through `bm_rf64` (the recorder's writer: RF64 past 4 GiB), TPDF dither for 16 bit |
| `src/export/export_mp3.c` | LAME through `bm_dl_open`; CBR, joint stereo, q 2, Info tag rewritten at the end |
| `src/export/export_render.c` | `bm_export_render_source`: `bm_render.h`, built only with `-DBM_HAVE_RENDER` |
| `src/server/export_routes.c` | `export.start` checks and snapshot, `/api/exports`, downloads, `exports` message |
| `bm_platform.h` `bm_dl_*` | dlopen / dlsym / dlclose, POSIX (`src/os/posix/`) |
| Makefile | `-ldl` on Linux; `BM_HAVE_RENDER` for `export_render.o` when `src/render/*.c` exist, tracked in `$(BUILD)/obj/src/export/.render` so a reused build directory rebuilds it |
| `tools/test/check.sh` | routes `src/export/`, `bm_export.h`, `export_routes.c` to `test_export*`; `src/render/`, `bm_render.h` to `test_render*` and `test_export*` |

## Decisions

- **Start over the WebSocket, download over GET.** "No GET route changes
  anything" (PROTOCOL.md 8) stays true: starting, cancelling and deleting are
  commands; GET only reads the list and files.
- **Files in the session (`exports/`), not in a temporary directory.** `/tmp`
  is often RAM, and an 8-hour stem set is tens of GB; the session's disk is
  the one sized for takes. The free-space rule keeps 1 GiB for recordings.
- **The list lives in memory** (32 jobs). After a restart old exports are
  on the disk with their `export.json`, not in the page's list. Reading them
  back is easy to add if it is wanted (scan `exports/*/export.json`).
- **Strict renders.** An export refuses a take whose files or edits cannot
  be read completely (`bm_render_spec.strict`) instead of exporting silence
  where playback would play some.
- **LAME by dlopen.** Proven, on every Linux distribution and in Homebrew;
  the build stays free of third-party libraries. 3.99.5 or newer (for
  `lame_encode_buffer_interleaved_ieee_float`); older ones are reported and
  MP3 is off.
- **No ZIP, no HTTP ranges** for now (ROADMAP.md). The page downloads stems
  one by one (browsers may ask once to allow several downloads).

## Renderer (phase r) interface used

`bm_render_open(spec)` with `session_dir`, `take`, `target` (master /
track), `track_id`, `from`, `to`, `model`, `take_mix`, `muted`/`n_muted`,
`automation`, `strict = true`; `bm_render_read` interleaved stereo floats,
any `max_frames`; `bm_render_close`. `info.channels` must be 2 and
`info.frames` `to - from`, else the export fails (`format`). `info.problem`
becomes the export's error text. One renderer per file, pulled in step.

## Tests

- `test_export`: the module with a synthetic source. WAV 24 to the sample,
  16 bit within dither and bit-identical twice, exact ranges, stems with
  sanitised names, clip counts, cancel (queued and running), delete
  (finished and running), source failures, a disk that fills up mid-way
  (fault hook), the free space rule, the stale `.part` of a crash, queue
  limits, the slow-down while recording, MP3 frames / Info tag / exact
  sample count with LAME (SKIP without it).
- `test_export_server`: through the server: `export.start` and its
  refusals, `exports` to every page, downloads with their headers and bytes,
  file names the export did not make (404), the session boundary, cancel and
  delete, a page on another computer (`--bind 0.0.0.0`, Host by address);
  with the renderer: the download equals the renderer's own output for the
  master and a stem range (SKIP without it).

## Left for the page (web UI, another worker)

- Ask `/api/exports` when the export panel opens (no `exports` on connect);
  follow `exports`; offer MP3 only when `formats.mp3.available`.
- Ranges in take frames, as the arrangement's selection already is.
- Downloads: an `<a href=url download>` per file.
