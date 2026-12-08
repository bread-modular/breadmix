# Developing an insert effect

Insert FX are linked C modules, not runtime plugins. The daemon advertises the
modules in `hello.fx`; the UI can build an editor from that descriptor alone.
A specialized editor is a separate, optional ES module keyed by the same type.

## Native module

1. Add `src/fx/my_effect.c`. Export `const bm_fx_module bm_fx_my_effect_module`.
   Its `.desc` contains the wire type, label and ordered parameters; `.vt` is
   the processor vtable; `.create` constructs an unprepared instance using
   `module->vt` and `module->desc`. For the shared control tick, see the small
   [Gain Demo](../src/fx/examples/gain_demo.c) using `fx_private.h` / `fx_new`.
   An effect can use its own implementation of `bm_processor` instead.
2. Call `bm_fx_instantiate(&bm_fx_my_effect_module)` in a DSP-only fixture;
   there is no need to register it yet. Test prepare/reset, parameter bounds,
   mono/stereo, finiteness, latency, and bit-for-bit block-size independence
   with edits at the same sample positions.
3. To ship it, append `FX_MODULE(my_effect)` to [registry.def](../src/fx/registry.def).
   `make` discovers the C source automatically. A specialized UI is not required.
   Add the new type to the registry-order assertion in `tests/test_fx.c` and
   give it its own `tests/test_fx_my_effect.c` for DSP behavior. For a local
   candidate catalog, use `BM_FX_CATALOG` in a separate `BUILD` as below instead
   of editing the production list.

Use a unique, short lowercase type and stable parameter IDs (letters, digits,
underscores; no colons). Session arrays, automation, and the wire use **parameter
positions**; never rename, reorder, or reuse shipped IDs or enum indices.
New parameters go at the end. Use the descriptor for ranges/defaults, and do
not change its saved values merely to change a UI's control travel.

`create`, `prepare`, and `destroy` are control-thread operations. Allocate and
free buffers there. `set_param`, `reset`, and processing may be called on the
realtime path: no allocation, locks, I/O or system calls. Shared `fx_ops` needs
`tick`, `run`, and `clear` (a no-op for stateless DSP); `alloc` and `release`
are optional. Use the `at` offset inside a tick, not block-relative ramps.
Report a fixed latency per preparation. Keyed support is inferred from
`process_keyed`; monitored audio must remain identical to unmonitored audio.
See [`bm_insert.h`](../include/breadmix/bm_insert.h) for call contracts.

## Optional specialized editor

Create `web/js/effects/my-effect.js`; import the exported entry and add it to
[`fx-ui-registry.js`](../web/js/fx-ui-registry.js). Do not edit `inserts.js` or
the mixer. The chooser still follows `hello.fx`, not the UI catalog. Hooks:

| Hook | Contract |
| --- | --- |
| `type` | Required: exact descriptor type. Duplicate entries are rejected. |
| `mount(ed, desc)` | Build the panel. Return `false` **before binding or appending anything** if the descriptor is incompatible. With no hook or a declined hook, the host renders all parameters in order, plus a sidechain page if advertised. |
| `layout: "master"` | Optional legacy Master panel layout. Leave unset for the standard editor/pager. |
| `about`, `glyph` | Optional chooser caption and SVG path (48×24). |
| `control(param)` | Optional override returning an `fxSpec(param, options)` spec. Return `undefined` for ordinary controls. |
| `summary(desc, at, text)` | Optional tooltip. `at(param)` reads by descriptor index; `text(param)` formats through the registered spec. |
| `telemetry: { decode, history }` | Opt into selected-slot metering. `decode(message)` returns the view's payload or `null` for an invalid payload. `history: true` records timed samples; otherwise the view gets the latest frame only. Use existing wire fields; adding a new wire payload still requires a protocol/encoder change. |

Use `ed.value(param)`, `ed.set(param, value)`, `ed.ctl(param)`, `ed.knob(param)`,
`ed.controlPages(title, parameters)`, and `ed.mount(graphPages, settingsPages)`.
Pages are `[title, node]` pairs; use `ed.chart(...)` for redraws and sidechain
panels can call `ed.sideChain()` if `desc.sidechain`. The host owns value
bindings, slot identity, bypass, telemetry stream validation and teardown.
Look up parameters by stable ID in the view, but always pass the actual
parameter descriptor (including its `index`) back to the editor.

For a custom graph drag, call `const drag = ed.beginGesture(freq, q)` on
pointerdown with all the parameters that gesture can change. Call
`drag.set(param, value)` on moves and `drag.end()` on pointerup, pointercancel,
or lost pointer capture. The host shares one undo token and throttle across
those parameters, flushes the last values on end, and ends the gesture if the
editor is rebuilt or closed. Use `ed.set(param, value)` for one-off changes.

## Run the reference fixtures

From the repository root, a DSP-only build (no mixer, daemon, or registry):

```sh
mkdir -p build/fx-fixture
cc -std=c11 -O2 -ffp-contract=off -Iinclude \
  src/fx/fx.c src/fx/examples/gain_demo.c tests/test_fx_extension.c \
  -lm -o build/fx-fixture/test_fx_extension
build/fx-fixture/test_fx_extension
```

Test UI dispatch without a browser, then the actual editor without a daemon:

```sh
node --test tests/web/fx-extension.test.js
node tests/web/fx-extension.mjs             # needs Firefox on PATH (or FIREFOX=...)
```

For interactive UI work, run `python3 -m http.server 8000 --bind 127.0.0.1`,
open `http://127.0.0.1:8000/tests/web/fx-fixture.html`, and select Gain Demo.
Switch between Generic and Specialized to use the same fixture state with and
without the optional entry. No mixer view, daemon or audio device is involved.

To prove the unchanged native host can install the example, use the opt-in
catalog (not shipped by default). Run these in one terminal:

```sh
make BUILD=build-fx-demo CFLAGS='-DBM_FX_CATALOG=\"examples/catalog.def\"' build-fx-demo/breadmixd
mkdir -p build-fx-demo/sessions
build-fx-demo/breadmixd --backend dummy --mode realtime --bind 127.0.0.1 \
  --port 7077 --web web --sessions build-fx-demo/sessions
```

Then run `node tests/web/fx-extension.mjs --wire ws://127.0.0.1:7077/ws`.
It verifies the daemon advertises the appended type, installs it on the master,
accepts an indexed gain edit reflected in state, and removes it. At
`http://127.0.0.1:7077/` the normal page offers Gain Demo in the insert chooser
and uses the generic editor because the specialized example is fixture-only.

Before shipping, use `make check-plan BASE=main` and run its printed `next:`.
