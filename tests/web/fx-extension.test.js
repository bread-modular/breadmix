import test from "node:test";
import assert from "node:assert/strict";
import { parseFx } from "../../web/js/fx.js";
import { createFxUi } from "../../web/js/fx-ui.js";
import { gainDemoDescriptor, gainDemoUi } from "./fx-demo-ui.js";

const desc = parseFx([gainDemoDescriptor]).get("gain_demo");

function editor() {
  const classes = new Set(), calls = [];
  return {
    classes, calls, body: { classList: {
      toggle: (name, on) => on ? classes.add(name) : classes.delete(name),
      remove: (name) => classes.delete(name),
    } },
    controlPages: (name, params) => [[name, params]],
    sideChain: () => "sidechain picker",
    mount: (plots, pages) => calls.push({ plots, pages }),
  };
}

test("a new wire descriptor can use the built-in generic editor without a UI entry", () => {
  const ui = createFxUi(), ed = editor();
  ui.mount(ed, desc);
  assert.deepEqual(ed.calls, [{ plots: [], pages: [["Settings", desc.params]] }]);
  assert.equal(ui.info(desc).about, "1 settings");
  assert.equal(ui.summary(desc, [1.25]), "Gain 1.25 x");
  assert.equal(ui.control(desc.params[0], desc.type).parse("1.57"), 1.57);
  assert.equal(ui.telemetry(desc.type), undefined);
});

test("a specialized entry mounts with only a descriptor and editor adapter", () => {
  const ui = createFxUi([gainDemoUi]), ed = editor();
  ui.mount(ed, desc);
  assert.deepEqual(ed.calls, [{ plots: [], pages: [["Demo gain", [[desc.params[0], "Multiply"]]]]}]);
  assert.equal(ui.info(desc).glyph, gainDemoUi.glyph);
  assert.equal(ui.summary(desc, [1.25]), "Multiplier 1.25×");
  assert.equal(ui.control(desc.params[0], desc.type).def, 1);
  assert.equal(ui.control(desc.params[0], desc.type).text(1.25), "1.25×");
  assert.throws(() => createFxUi([gainDemoUi, gainDemoUi]), /duplicate/);
});

test("a declined specialized descriptor falls back, including a keyed settings page", () => {
  const ui = createFxUi([{ type: desc.type, layout: "master", mount: () => false }]), ed = editor();
  ui.mount(ed, { ...desc, sidechain: true });
  assert.equal(ed.classes.has("master-view"), false);
  assert.deepEqual(ed.calls[0].pages, [["Settings", desc.params], ["Sidechain", "sidechain picker"]]);
});
