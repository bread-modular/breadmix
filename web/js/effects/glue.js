import { svgEl, fText, envelopeDraw, card, graphs, knobs, masterTools } from "../master-views.js";
import { el } from "../ui.js";
import { clamp } from "../levels.js";
import { compGr, compressorSummary as summary } from "./master-model.js";
import { dynamics } from "./telemetry.js";

const GLUE_KNEE = [6, 4, 4];

function mount(ed, desc) {
  const { P, has, isMobile, chart, knob, toggle, labelled, fixedWidth, segmented, transferDraw } = masterTools(ed, desc, "glue", { threshold: "thr", attack: "att", release: "rel", mix: "wet" });
  const body = ed.body;
  const p = (k) => P(`glue_${k}`);
  if (!has("glue_thr", "glue_ratio", "glue_att", "glue_rel", "glue_makeup", "glue_range")) return false;
  const ratioOf = () => +p("ratio").options[Math.round(p("ratio").value)] || 2;
  const curve = chart("sq", "Curve (in → out)", (ch) => transferDraw(ch, (x) => compGr(x, p("thr").value, ratioOf(), GLUE_KNEE[Math.round(p("ratio").value)] ?? 4, p("range").value), p("thr").value, p("wet")?.value, p("makeup").value));
  curve.box.style.flex = "0 0 230px";
  // The needle: 0 .. 20 dB like the meter of such a compressor, with VU-like ballistics.
  let needle = 0, lastT = performance.now();
  const meter = chart("", "Gain reduction", (ch) => {
    const frame = ed.currentFrame(), now = performance.now();
    needle = frame ? needle + (1 - Math.exp(-(now-lastT)/120)) * (frame.gr-needle) : 0;
    lastT = now;
    const cx = ch.w / 2, cy = ch.h - 22, r = Math.max(1, Math.min(ch.w / 2 - 20, ch.h - 50));
    const ang = (db) => (-50 + 100 * clamp(db, 0, 20) / 20) * Math.PI / 180;
    const pt = (db, rr) => [cx + rr * Math.sin(ang(db)), cy - rr * Math.cos(ang(db))];
    const [a0x, a0y] = pt(0, r), [a1x, a1y] = pt(20, r);
    svgEl("path", { d: `M${a0x} ${a0y}A${r} ${r} 0 0 1 ${a1x} ${a1y}`, fill: "none", stroke: "#5a5a54", "stroke-width": 1.5 }, ch.svg);
    for (let db = 0; db <= 20; db += 2) {
      const [x0, y0] = pt(db, r), [x1, y1] = pt(db, r - (db % 4 ? 5 : 9));
      svgEl("line", { x1: x0, y1: y0, x2: x1, y2: y1, stroke: "#8f8e85", "stroke-width": db % 4 ? 1 : 1.5 }, ch.svg);
      if (db % 4 === 0) { const [tx, ty] = pt(db, r + 10); svgEl("text", { class: "ax", x: tx, y: ty + 3, "text-anchor": "middle" }, ch.svg).textContent = db; }
    }
    const [nx, ny] = pt(needle, r - 4);
    svgEl("line", { x1: cx, y1: cy, x2: nx, y2: ny, stroke: "var(--accent)", "stroke-width": 2, "stroke-linecap": "round" }, ch.svg);
    svgEl("circle", { cx, cy, r: 5, fill: "var(--surface-3)", stroke: "#5a5a54" }, ch.svg);
    svgEl("text", { class: "ax", x: cx, y: ch.h - 5, "text-anchor": "middle" }, ch.svg).textContent = "dB";
    ch.readout.textContent = frame ? `GR ${frame.gr.toFixed(1)} dB` : "GR —";
  });
  const attS = () => [0.01, 0.1, 0.3, 1, 3, 10, 30][Math.round(p("att").value)] / 1000;
  const env = chart("env", "Attack / release", (ch) => {
    const rel = Math.round(p("rel").value), rs = [0.1, 0.2, 0.4, 0.6, 0.8, 1.2][rel];
    if (rs) envelopeDraw(ch, attS(), rs, `${p("att").options[Math.round(p("att").value)]} ms / ${rs} s`);
    else envelopeDraw(ch, attS(), 0.0428, `${p("att").options[Math.round(p("att").value)]} ms / auto (43 ms + 5.1 s)`, { att: 0.15, rel: 5.1 });
  });
  env.box.style.flex = isMobile() ? "0 0 64px" : "0 0 86px";
  env.box.classList.add("extra");
  meter.box.style.flex = "1 1 0";
  const mid = el("div", "dcol grow");
  if (isMobile()) {
    curve.box.style.flex = "1 1 0";
    mid.append(graphs(curve.box, meter.box), env.box);
  } else mid.append(meter.box, env.box);
  const right = el("div", "dcol fixed");
  fixedWidth(right, 330);
  const ms = (v) => p("att").options[Math.round(v)] + " ms", sec = (v) => { const o = p("rel").options[Math.round(v)]; return o === "A" ? "Auto" : o + " s"; };
  const compressor = card("Compressor",
    labelled(p("ratio"), "Ratio", segmented(p("ratio"), p("ratio").options.map((o) => o + ":1"))),
    knobs(knob(p("thr"), { label: "Threshold" }), knob(p("att"), { label: "Attack", text: ms }), knob(p("rel"), { label: "Release", text: sec }), knob(p("makeup"), { label: "Make-up" })));
  const character = card("Character", knobs(knob(p("range"), { label: "Range" }), P("glue_wet") && knob(p("wet"), { label: "Dry / wet" }), P("glue_sc_hp") && knob(p("sc_hp"), { label: "SC high pass", text: (v) => (v <= 20.5 ? "off" : fText(v)) }),
    P("glue_clip") && labelled(p("clip"), "Soft clip", toggle(p("clip"), "CLIP"))));
  character.classList.add("character");
  right.append(compressor, character);
  if (isMobile()) body.append(mid, right); else body.append(curve.box, mid, right);
  if (desc.sidechain) right.append(ed.sideChain());
}

export const glueUi = {
  type: "glue",
  about: "Bus compressor that holds a mix together",
  glyph: "M2 21L22 9C28 6 36 5 46 4",
  layout: "master",
  mount,
  summary,
  telemetry: dynamics,
};
