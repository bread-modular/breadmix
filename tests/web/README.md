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
