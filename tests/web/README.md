# Web UI tests

Node and Firefox only; no packages. Neither is needed to build BreadMix, and
`make test` does not run them. `make test-ui` runs the `*.test.js` files and
`browser.mjs`, `transport.mjs`, `arrange.mjs`, `acceptance.mjs`; `make check`
runs `logic`, `timeline` and `drag.test.js` in its smoke suite, every
`*.test.js` with every change to the page, and the browser tests that load
the changed file (docs/TESTING.md has the table).

- `node --test tests/web/logic.test.js`: levels and the fader taper, the
  binary meter frame (with the example of PROTOCOL.md), messages, revisions,
  and the client against the mock daemon (`web/js/mock.js`).
- `node --test tests/web/fx.test.js`: the insert slots: `hello.fx`
  descriptors, values and their text, the graphs' arithmetic, and
  `insert_set` / `insert_bypass` / `insert_param` against the mock daemon.
- `node tests/web/browser.mjs [directory]`: the page in headless Firefox in
  mock mode, driven by real mouse, touch and key events, the insert editor
  too (choose, knobs, bypass, replace, remove, another page, reconnect, keys,
  a laptop, a phone, a short window). Writes screenshots to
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

Group tracks:

- `node --test tests/web/groups.test.js`: the page's reading of the daemon's
  groups (`web/js/group_model.js`), the order of layout A, moves, meter
  offsets, and the mock daemon's groups (PROTOCOL.md 5.2.1: `group_create`,
  `group_assign`, `group_set`, `group_remove`, their errors). `browser.mjs`
  drives them on the page; `arrange.mjs` makes, folds, leaves, ungroups and
  undoes a group on the real daemon, with its fader, mute, meter and inserts,
  and its arrangement header's S and FX (the insert editor under the lanes).

Bus widths, outputs and roles:

- `node --test tests/web/buses.test.js`: the page's reading of the lists of
  outputs (`web/js/outputs.js`: the one line of each, what "+" offers, the
  commands) and of send and mix buses (`group_model.js`); the mock daemon's
  `bus.set`, `group_set` and `master.set` with `channels`, `outputs` (and the
  one `output` of before), `role` (PROTOCOL.md 5.2.2, 5.2.3), their errors,
  `state.engine.outs` and the store's `outputs()`, the one level of a mono
  bus in the meter frame, a bus without the master among its outputs missing
  from the master, a track heard through its mix bus. `browser.mjs` drives
  the strips: mono and stereo from the menu, one meter bar or two; the
  OUTPUTS section of a bus and of the master (a line, its form with card,
  left and right, "+", Remove, outputs that are not there); the Send / Mix
  switch and a track's output line.

The transport:

- `make && node tests/web/transport.mjs [directory]`: the top bar on a real
  daemon (`BREADMIXD=...`, default `build/breadmixd`) with two takes the test
  writes itself.

The whole product:

- `make && node tests/web/acceptance.mjs [directory]`: the acceptance list point by point on a
  real `breadmixd` (two dummy sound cards, a dummy MIDI controller fed through `--midi-file`),
  with mouse and keys: a session, tracks, a third send, a second card, learn, a take, the files
  on the disk, the arrangement view, playback, save, quit, start again, open, play. What the
  page shows is checked from outside the daemon: a second WebSocket connection that reads the
  meter frames, and the session's files. Screenshots `acceptance-*.png`.
