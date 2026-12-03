# Phase i (arrangement view): requests to the owners of other files

## 1. `src/core/ring.c`: the ring's pages are not touched

`bm_ring_create` does `malloc` + `memset(0)` "to touch every page now". GCC
at -O2 turns the pair into `calloc`, which touches nothing for a large block
(`objdump -dr build/obj/src/core/ring.o`: two calls of `calloc`, no `memset`).
So the audio thread takes a page fault for every new 4 KiB of the recorder's
ring until it has gone round once. Seen in `test_arrange_rig` with 16 tracks:
the block load's peak is 5.8 % for the first 41 s of a take and 0.1 % after
it, and the daemon's resident memory grows from 5 MB to 137 MB over that time.

Fix: write a byte per page through a `volatile` pointer, or `memset` to a
value that is not 0 and then to 0 through `volatile`. The same pattern may be
elsewhere (`calloc` + `memset` in `recorder.c`, `app.c`); the ALSA phase did
it for its own buffers in "Touch the realtime buffers' pages".

## Changes phase i did make to shared files

Each in a commit of its own:

- `src/server/http.c`, `http.h`: a request keeps its query string.
- `src/server/conn.c`, `server.c`, `server_private.h`: the state
  `BM_CONN_WAIT` (an answer another thread works out), one route line, two
  responders for other files; create, destroy, tick and three "something
  changed" notes. The routes are in `arrange_routes.c`.
- `Makefile`: `test-long` also runs `test_arrange_long`.
- `docs/PROTOCOL.md` (9), `SESSION_FORMAT.md` (1, 11), `ARCHITECTURE.md`
  (3, 14, 15, 18), `UI_STYLE.md` (8), `README.md`.
- `web/index.html`, `style.css`, `js/main.js`, `js/mock.js`: the view's
  markup, styles, wiring and mock.
- `tests/test_midi_e2e.c` (phase f's file): the fault hook is set while no
  daemon thread runs.
- `tests/web/browser.mjs`: three steps wait for a condition instead of reading
  the page at once or after a fixed delay. "Connection lost" failed now and
  then on `main` too (the fader's box is painted with the next animation
  frame), the track's subtitle once on this branch (same kind of race). The
  long press had failed in an earlier run; it could not be made to fail again
  and its cause is not known.
- `tests/test_recorder.c` (phase c's file): `feed_until_error` sleeps after a
  refused block. `disk_nearly_full_stops_the_take_cleanly` failed once in
  `make test-long`; on `main` too when a sync takes 1.5 s (2 of 3 runs): a
  stopping recorder refuses blocks before it reports the error, and the test
  used up its 2,000,000 blocks while the files were being closed. No check
  was changed.
