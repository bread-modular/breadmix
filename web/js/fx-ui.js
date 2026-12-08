// UI extension contract, independent of the mixer, built-in views, and daemon.
import { fxSpec } from "./fx.js";

const DEFAULT_GLYPH = "M4 13H44M12 7V19M24 7V19M36 7V19";

function genericEditor(ed, desc) {
  const pages = ed.controlPages("Settings", desc.params);
  if (!pages.length) {
    const empty = document.createElement("div");
    empty.className = "pempty";
    empty.textContent = `${desc.label} has no settings.`;
    pages.push(["Settings", empty]);
  }
  if (desc.sidechain) pages.push(["Sidechain", ed.sideChain()]);
  ed.mount([], pages);
}

export function createFxUi(entries = []) {
  const views = new Map();
  for (const entry of entries) {
    const { type } = entry;
    if (typeof type !== "string" || !type || type.includes(":") || views.has(type)) {
      throw new Error(`Invalid or duplicate FX UI type: ${type}`);
    }
    views.set(type, Object.freeze({ ...entry }));
  }
  const control = (p, type) => views.get(type)?.control?.(p) ?? fxSpec(p);
  return Object.freeze({
    info(desc) {
      const view = views.get(desc.type);
      return { about: view?.about ?? `${desc.params.length} settings`, glyph: view?.glyph ?? DEFAULT_GLYPH };
    },
    control,
    summary(desc, values) {
      const at = (p) => p ? values[p.index] : undefined;
      const text = (p) => p ? control(p, desc.type).text(at(p)) : null;
      return views.get(desc.type)?.summary?.(desc, at, text) ??
        desc.params.slice(0, 2).map((p) => `${p.label} ${text(p)}`).join(" · ");
    },
    mount(ed, desc) {
      const view = views.get(desc.type);
      ed.body.classList.toggle("master-view", view?.layout === "master");
      if (view?.mount && view.mount(ed, desc) !== false) return;
      ed.body.classList.remove("master-view");
      genericEditor(ed, desc);
    },
    telemetry(type) { return views.get(type)?.telemetry; },
  });
}
