import { envelopeDraw, card, graphs, knobs, masterTools } from "../master-views.js";
import { el } from "../ui.js";
import { compGr, compressorSummary as summary } from "./master-model.js";
import { dynamics } from "./telemetry.js";

function mount(ed, desc) {
  const { P, has, isMobile, chart, knob, fixedWidth, fmtUnit, historyDraw, transferDraw } = masterTools(ed, desc, "par", { threshold: "thr", attack: "att", release: "rel" });
  const body = ed.body;
  const p = (k) => P(`par_${k}`);
  if (!has("par_thr", "par_ratio", "par_att", "par_rel", "par_makeup")) return false;
  const curve = chart("sq", "Curve (in → out)", (ch) => transferDraw(ch, (x) => compGr(x, p("thr").value, p("ratio").value, p("knee")?.value ?? 6, 60), p("thr").value, p("mix")?.value, p("makeup").value));
  curve.box.style.flex = "0 0 230px";
  const hist = chart("grow fxhistory", "Reduction and level, last 10 s", (ch) => historyDraw(ch, [["output", "Out"]], "gr", null));
  const env = chart("env", "Attack / release", (ch) => envelopeDraw(ch, p("att").value / 1000, p("rel").value / 1000, `${fmtUnit(p("att"), p("att").value)} / ${fmtUnit(p("rel"), p("rel").value)}`));
  env.box.style.flex = isMobile() ? "0 0 64px" : "0 0 86px";
  env.box.classList.add("extra");
  const mid = el("div", "dcol grow");
  if (isMobile()) {
    // phone: the curve beside the history, the timing under both
    curve.box.style.flex = "1 1 0";
    hist.box.style.flex = "1.5 1 0";
    mid.append(graphs(curve.box, hist.box), env.box);
  } else mid.append(hist.box, env.box);
  const right = el("div", "dcol fixed");
  fixedWidth(right, 300);
  right.append(card(null, knobs(knob(p("thr"), { label: "Threshold" }), knob(p("ratio"), { label: "Ratio" }), knob(p("makeup"), { label: "Make-up" }),
    knob(p("att"), { label: "Attack" }), knob(p("rel"), { label: "Release" }))),
    card("Mix", knobs(knob(p("knee"), { label: "Knee" }), knob(p("mix"), { label: "Dry / wet" }))));
  if (isMobile()) body.append(mid, right); else body.append(curve.box, mid, right);
  if (desc.sidechain) right.append(ed.sideChain());
}

export const compressorUi = {
  type: "compressor",
  about: "Standard compressor; less mix blends the dry signal back in",
  glyph: "M2 21L18 11Q21 9 26 8L46 5",
  layout: "master",
  mount,
  summary,
  telemetry: dynamics,
};
