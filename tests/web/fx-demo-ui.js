// Standalone UI fixture. Only `gainDemoUi` is needed to install this view.
import { fxSpec } from "../../web/js/fx.js";

export const gainDemoDescriptor = {
  type: "gain_demo", label: "Gain Demo",
  params: [{ id: "gain", label: "Gain", unit: "x", kind: "lin", options: "", min: 0, max: 2, def: 1, step: 0.01 }],
};

export const gainDemoUi = {
  type: "gain_demo",
  about: "A teaching example: unity at 1×",
  glyph: "M3 20L45 4M3 12H45",
  control: (p) => p.id === "gain" ? fxSpec(p, { format: (v) => Number.isFinite(v) ? `${v.toFixed(2)}×` : undefined }) : undefined,
  summary: (desc, at, text) => `Multiplier ${text(desc.params.find((p) => p.id === "gain"))}`,
  mount(ed, desc) {
    const gain = desc.params.find((p) => p.id === "gain");
    if (!gain) return false;
    const controls = ed.controlPages("Demo gain", [[gain, "Multiply"]]);
    ed.mount([], controls);
  },
};
