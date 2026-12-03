# Web UI tests

Node and Firefox only; no packages. Neither is needed to build BreadMix, and
`make test` does not run them.

- `node --test tests/web/logic.test.js`: levels and the fader taper, the
  binary meter frame (with the example of PROTOCOL.md), messages, revisions,
  and the client against the mock daemon (`web/js/mock.js`).
- `node tests/web/browser.mjs [directory]`: the page in headless Firefox in
  mock mode, driven by real mouse, touch and key events. Writes screenshots to
  the directory (default `/tmp/breadmix-shots`). `FIREFOX=...` picks the binary.

By hand: serve `web/` with any static server and open `/?mock=1&tracks=32`.

The arrangement view:

- `node --test tests/web/timeline.test.js`: zoom, ruler, waveform and
  automation columns, the tile cache.
- `make && node tests/web/arrange.mjs [directory]`: the view on a real daemon
  (`build/tests/test_arrange_rig --serve`: dummy card, real recorder and
  server), recording a take and looking at the painted pixels. Screenshots
  `arrange-*.png`. With `ARR_SESSION=<session>` it measures frame times on
  that session instead; `make test-long` does so with an 8 h take.

The transport:

- `make && node tests/web/transport.mjs [directory]`: the top bar on a real
  daemon (`BREADMIXD=...`, default `build/breadmixd`) with two takes the test
  writes itself.
