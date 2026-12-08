import { fxSpec } from "../fx.js";
import { card, knobs } from "../master-views.js";

function mount(ed, desc) {
  const row = knobs(...desc.params.map((p) => ed.ctl(p)));
  row.classList.add("rackknobs");
  ed.mount([], [["Settings", card(desc.label, row)]]);
}

// Firmware defaults can be outside physical knob travel. Leave the startup
// values in the wire descriptor and session, but don't put them on the sweep.
function rackControl(p, min) {
  return fxSpec(p, {
    min, continuous: true, input: (v) => String(+Number(v).toPrecision(7)),
    format(v) {
      if (min !== undefined && v === 0) return p.id === "delay" ? "Startup" : "0 % (start)";
      if (p.id === "delay" && Number.isFinite(v)) return `${+v.toFixed(v < 10 ? 3 : 2)} ms`;
    },
    parse(t) {
      if (min !== undefined && /^\s*(start(?:up)?|0(?:[.,]0+)?\s*(?:ms|%)?)\s*$/i.test(t)) return 0;
    },
  });
}

export const delayverbUi = {
  type: "delayverb",
  about: "FX Rack: blend a comb delay with a hall",
  glyph: "M4 21V3M14 21V8M24 21V12M30 16Q38 15 45 20",
  mount,
  control: (p) => rackControl(p, p.id === "delay" ? 10 / 44.1 : undefined),
};

export const resonatorUi = {
  type: "resonator",
  about: "FX Rack: short wet-only feedback comb",
  glyph: "M3 19L8 5L13 19L18 8L23 19L28 11L33 19L38 14L43 19",
  mount,
  control: (p) => rackControl(p, p.id === "delay" ? 1 : p.id === "feedback" ? 50 : undefined),
};
