import { legend, envelopeDraw, card, knobs, masterTools } from "../master-views.js";
import { el } from "../ui.js";
import { roles, ROLES } from "./master-model.js";
import { dynamics } from "./telemetry.js";

function mount(ed, desc) {
  const { P, has, isOn, isMobile, chart, knob, toggle, labelled, fixedWidth, fmtUnit, historyDraw } = masterTools(ed, desc, "lim", { drive: "gain", ceiling: "ceil", release: "rel", lookahead: "la" });
  const body = ed.body;
  const pre = "lim", p = (k) => P(`${pre}_${k}`);
  if (!has(...["gain", "ceil", "rel", "la"].map((k) => `${pre}_${k}`))) return false;
  const lines = [["input", "In", "#8f8e85"], ["output", "Out"]];
  const hist = chart("grow fxhistory", "Reduction and level, last 10 s", (ch) => historyDraw(ch, lines, "gr", isOn(`${pre}_on`) ? p("ceil").value : null));
  const auto = p("auto");
  const env = chart("env", "Release", (ch) => {
    const autoOn = auto && auto.value >= 0.5;
    if (autoOn) envelopeDraw(ch, 0.0005, 0.03, "auto: 30 ms to the slow stage, 1 s to 0", { att: 0.1, rel: 1.0 });
    else envelopeDraw(ch, 0.0005, p("rel").value / 1000, `${fmtUnit(p("rel"), p("rel").value)} release`);
  });
  env.box.style.flex = isMobile() ? "0 0 64px" : "0 0 92px";
  env.box.classList.add("extra");
  const left = el("div", "dcol grow");
  left.append(hist.box, env.box, legend([["#b9b8ae", "Level"], ["var(--accent)", "Gain reduction"], ["var(--critical)", "Ceiling", true]]));
  const right = el("div", "dcol fixed");
  fixedWidth(right, 280);
  right.append(card(null, knobs(knob(p("gain"), { label: "Gain" }), knob(p("ceil"), { label: "Ceiling" }), knob(p("la"), { label: "Look-ahead" }))),
    card("Release", knobs(ed.dim(knob(p("rel"), { label: "Release" }), () => !!auto && auto.value >= 0.5), auto ? labelled(auto, "Auto release", toggle(auto, "AUTO")) : null),
      el("div", "info", "Auto: the release follows the music: fast after a lone peak, held at the average reduction while the limiter works all the time.")));
  body.append(left, right);
}

function summary(desc, at, text) {
  const r = roles(desc, ROLES.limiter);
  return [r.gain && `gain ${text(r.gain)}`, r.ceil && `ceiling ${text(r.ceil)}`].filter(Boolean).join(" · ");
}

export const limiterUi = {
  type: "limiter",
  about: "Look-ahead peak limiter: nothing passes the ceiling",
  glyph: "M2 21L26 5H46",
  layout: "master",
  mount,
  summary,
  telemetry: dynamics,
};
