// Detail views ported from bread-modular/big-modular 2f2fe7c, master/web/index.html.
// No transport or demo state from the firmware page runs in BreadMix. Each mount owns
// its adapter; descriptor indices, control locking and telemetry belong to the insert.
import { fmtValue } from "./fx.js";
import { blendDb } from "./effects/master-model.js";
import { clamp, minus } from "./levels.js";
import { el } from "./ui.js";
const SVG = "http://www.w3.org/2000/svg";
export function svgEl(tag, attrs, parent) {
  const n = document.createElementNS(SVG, tag);
  for (const k in attrs) n.setAttribute(k, attrs[k]);
  parent?.append(n);
  return n;
}
export const path = (pts) => pts.map(([x, y], i) => (i ? "L" : "M") + x.toFixed(1) + " " + y.toFixed(1)).join("");
const LOG_F0 = Math.log10(10), LOG_F1 = Math.log10(20000);
export const fX = (ch, f, l, r) => l + (Math.log10(f) - LOG_F0) / (LOG_F1 - LOG_F0) * (ch.w - l - r);
export const xF = (ch, x, l, r) => Math.pow(10, LOG_F0 + (x - l) / (ch.w - l - r) * (LOG_F1 - LOG_F0));
export const fText = (f) => (f >= 1000 ? +(f / 1000).toFixed(f >= 10000 ? 1 : 2) + " kHz" : +f.toFixed(f >= 100 ? 0 : 1) + " Hz");

// Frequency grid (10 Hz .. 20 kHz) and dB grid.
export function freqGrid(ch, L, R, T, B, dbs, y) {
  for (const f of [20, 50, 100, 200, 500, 1000, 2000, 5000, 10000]) {
    const x = fX(ch, f, L, R);
    svgEl("line", { class: "gl", x1: x, x2: x, y1: T, y2: ch.h - B }, ch.svg);
    svgEl("text", { class: "ax", x, y: ch.h - 5, "text-anchor": "middle" }, ch.svg).textContent = f >= 1000 ? f / 1000 + "k" : f;
  }
  for (const db of dbs) {
    svgEl("line", { class: db === 0 ? "gl0" : "gl", x1: L, x2: ch.w - R, y1: y(db), y2: y(db) }, ch.svg);
    svgEl("text", { class: "ax", x: L - 4, y: y(db) + 3, "text-anchor": "end" }, ch.svg).textContent = minus(String(db));
  }
}

// Second-order sections of a cut (as ms_cut_set in the firmware): slope 0 / 1 / 2 =
// 12 / 24 / 48 dB/oct, Butterworth, the sharpest section scaled by q / 0.707.
const BUTTER = [[0.70710678], [0.5411961, 1.30656296], [0.50979558, 0.60134489, 0.89997622, 2.56291545]];
export const cutQs = (slope, q) => BUTTER[slope].map((b, i, all) => (i === all.length - 1 ? b * q * Math.SQRT2 : b));
// Gain in dB of a cut at f: the firmware's filters are trapezoidal (bilinear), so
// the analog response at the pre-warped frequency is exact.
export function legend(items) {
  const box = el("div", "legend");
  for (const [color, text, dash] of items) {
    const it = el("span"), sw = el("i");
    sw.style.background = dash ? `repeating-linear-gradient(90deg, ${color} 0 4px, transparent 4px 7px)` : color;
    it.append(sw, text);
    box.append(it);
  }
  return box;
}
export function envelopeDraw(ch, att, rel, label, slow) {
  const L = 8, R = 8, T = 24, B = 16, total = 1.6, burst = 0.4, depth = 10;
  const x = (t) => L + t / total * (ch.w - L - R), y = (gr) => T + gr / (depth * 1.1) * (ch.h - T - B);
  svgEl("line", { class: "gl0", x1: L, x2: ch.w - R, y1: y(0), y2: y(0) }, ch.svg);
  svgEl("rect", { x: x(0.05), y: ch.h - 10, width: x(0.05 + burst) - x(0.05), height: 3, rx: 1.5, fill: "#6a6a63" }, ch.svg);
  svgEl("text", { class: "ax", x: x(0.05 + burst) + 6, y: ch.h - 5 }, ch.svg).textContent = "signal over the threshold";
  svgEl("text", { class: "ax", x: ch.w - R, y: ch.h - 4, "text-anchor": "end" }, ch.svg).textContent = total + " s";
  const dt = 0.002, pts = [], k = (tau) => 1 - Math.exp(-dt / tau);
  let g = 0, s = 0;
  for (let t = 0; t <= total; t += dt) {
    const want = t >= 0.05 && t < 0.05 + burst ? depth : 0;
    g += k(want > g ? att : rel) * (want - g);
    if (slow) s += k(want > s ? slow.att : slow.rel) * (want - s);
    // with a slow stage the reduction is the larger of the two (the gain the lower)
    pts.push([x(t), y(slow ? Math.max(g, s) : g)]);
  }
  svgEl("path", { d: path(pts) + `L${x(total)} ${y(0)}L${x(0)} ${y(0)}Z`, fill: "var(--accent)", "fill-opacity": 0.22 }, ch.svg);
  svgEl("path", { class: "cv", d: path(pts), fill: "none", stroke: "var(--accent)", "stroke-width": 1.5 }, ch.svg);
  ch.readout.textContent = label;
}

export function card(title, ...children) {
  const c = el("div", "card");
  if (title !== null) {
    const h = el("h5");
    if (typeof title === "string") h.append(title); else h.append(...title);
    c.append(h);
  }
  c.append(...children);
  return c;
}
// A column of controls of fixed width beside the graphs (desktop and a phone on its side).
export function graphs(...nodes) { const g = el("div", "dgraphs"); g.append(...nodes); return g; }
export function knobs(...nodes) { const k = el("div", "knobs"); k.append(...nodes.filter(Boolean)); return k; }

export function masterTools(ed, desc, pre, aliases = {}) {
  const params = new Map(desc.params.map(p => [`${pre}_${aliases[p.id] ?? p.id.replace(/_attack$/, "_att").replace(/_release$/, "_rel")}`, { ...p, get value() { return ed.value(p); } }]));
  const P = id => params.get(id), has = (...ids) => ids.every(id => P(id));
  const isOn = id => id === `${pre}_on` ? !ed.bypassed() : !P(id) || P(id).value >= 0.5;
  const isMobile = () => ed.root.clientWidth < 800;
  const chart = (cls, title, draw) => ed.chart(cls, title, draw, { live: /last 10 s|Curve|Gain reduction|Bands|Response/.test(title) });
  const userSet = (p,v) => ed.set(p,v), knob = (p,o) => p && ed.knob(p,o?.label,o?.text);
  const toggle = (p,text) => ed.tg(p,text), labelled = (p,label,node) => ed.labelled(label,node,p);
  const fixedWidth = (node,px) => { node.style.setProperty("--column", px + "px"); };
  const fmtUnit = fmtValue;
  function segmented(p, names = p.options) {
    const box = el("div", "seg"); box.dataset.param = p.id;
    box.setAttribute("role", "group"); box.setAttribute("aria-label", p.label);
    names.forEach((name,i) => {
      const b = el("button", "", name), v = p.min+i;
      b.onclick = () => ed.set(p,v);
      ed.parts.push(ed.app.controls.bind(ed.key(p),b,{ lock: off => { b.disabled = off; }, show: val => {
        b.classList.toggle("sel", val === v); b.setAttribute("aria-pressed", val === v);
      }})); box.append(b);
    });
    return box;
  }
  function cutDb(type, f0, slope, q, f) {
    const fs = ed.app.store.state?.engine.sample_rate || 48000;
    const w = Math.tan(Math.PI * Math.min(f, 0.499 * fs) / fs) / Math.tan(Math.PI * Math.min(f0, 0.45 * fs) / fs);
    let db = 0;
    for (const qi of cutQs(slope, q)) {
      const re = 1 - w * w, im = w / qi, den = re * re + im * im;
      db += 10 * Math.log10((type === "lc" ? w ** 4 : 1) / den);
    }
    return db;
  }
  // Linkwitz-Riley 24 dB/oct crossover halves.
  const lr4 = (type, f0, f) => 2 * cutDb(type, f0, 0, 0.70710678, f);

  function historyDraw(ch, lines, grName, ceiling) {
    const L = 30, R = 8, T = 22, B = 8, lo = -48, hi = 3;
    const y = (db) => T + (hi - clamp(db, lo, hi)) / (hi - lo) * (ch.h - T - B);
    for (const db of [0, -12, -24, -36]) {
      svgEl("line", { class: db === 0 ? "gl0" : "gl", x1: L, x2: ch.w - R, y1: y(db), y2: y(db) }, ch.svg);
      svgEl("text", { class: "ax", x: L - 4, y: y(db) + 3, "text-anchor": "end" }, ch.svg).textContent = minus(String(db));
    }
    const h = ed.history, x = i => L + (1 + (h[i].ms - h.at(-1).ms) / 10000) * (ch.w - L - R);
    if (h.length > 1) {
      lines.forEach(([name, , style], li) => {
        const pts = h.map((m, i) => [x(i), y(m[name] ?? -120)]);
        if (li === 0) svgEl("path", { d: path(pts) + `L${x(h.length - 1)} ${ch.h - B}L${x(0)} ${ch.h - B}Z`, fill: "#b9b8ae", "fill-opacity": 0.16 }, ch.svg);
        svgEl("path", { class: name === "input" ? "hin" : "hout", d: path(pts), fill: "none", stroke: style || "#b9b8ae", "stroke-width": li === lines.length - 1 ? 1.5 : 1, "stroke-opacity": li === lines.length - 1 ? 0.95 : 0.5 }, ch.svg);
      });
      if (grName) {
        const pts = h.map((m, i) => [x(i), y(-(m[grName] ?? 0))]);
        svgEl("path", { d: path(pts) + `L${x(h.length - 1)} ${y(0)}L${x(0)} ${y(0)}Z`, fill: "var(--accent)", "fill-opacity": 0.35 }, ch.svg);
        svgEl("path", { class: "hgr", d: path(pts), fill: "none", stroke: "var(--accent)", "stroke-width": 1.5 }, ch.svg);
      }
    }
    if (ceiling !== null && ceiling !== undefined) {
      svgEl("line", { class: "ceil", x1: L, x2: ch.w - R, y1: y(ceiling), y2: y(ceiling), stroke: "var(--critical)", "stroke-dasharray": "4 3", "stroke-width": 1 }, ch.svg);
    }
    ch.readout.textContent = ed.currentFrame() ? `GR ${ed.lastFrame.gr.toFixed(1)} dB` : ed.bypassed() ? "Bypassed" : "GR —";
  }
  function transferDraw(ch, grAt, thr, mixPercent, makeup) {
    const L = 30, R = 10, T = 22, B = 18, lo = -60, hi = 6;
    const side = Math.min(ch.w - L - R, ch.h - T - B);
    const x = (db) => L + (db - lo) / (hi - lo) * side, y = (db) => T + (hi - db) / (hi - lo) * side;
    for (const db of [0, -12, -24, -36, -48]) {
      svgEl("line", { class: db === 0 ? "gl0" : "gl", x1: x(lo), x2: x(hi), y1: y(db), y2: y(db) }, ch.svg);
      svgEl("line", { class: db === 0 ? "gl0" : "gl", x1: x(db), x2: x(db), y1: y(lo), y2: y(hi) }, ch.svg);
      svgEl("text", { class: "ax", x: L - 4, y: y(db) + 3, "text-anchor": "end" }, ch.svg).textContent = minus(String(db));
      svgEl("text", { class: "ax", x: x(db), y: y(lo) + 12, "text-anchor": "middle" }, ch.svg).textContent = minus(String(db));
    }
    svgEl("line", { x1: x(lo), y1: y(lo), x2: x(hi), y2: y(hi), stroke: "#5a5a54", "stroke-dasharray": "3 3" }, ch.svg);
    svgEl("line", { x1: x(thr), x2: x(thr), y1: y(lo), y2: y(hi), stroke: "var(--accent-dim)", "stroke-dasharray": "2 3" }, ch.svg);
    const mix = (mixPercent ?? 100) / 100;
    const pts = [];
    for (let db = lo; db <= hi; db += 0.5) pts.push([x(db), y(clamp(ed.bypassed() ? db : blendDb(db, grAt(db), makeup, mix), lo, hi))]);
    svgEl("path", { d: path(pts), class: "cv", fill: "none", stroke: "var(--accent)", "stroke-width": 2 }, ch.svg);
    const at = ed.currentFrame();
    if (at) svgEl("circle", { class: "working-point", cx: x(clamp(at.input,lo,hi)), cy: y(clamp(at.output,lo,hi)), r: 5 }, ch.svg);
    ch.readout.textContent = at ? `GR ${at.gr.toFixed(1)} dB` : "GR —";
  }
  return { P, has, isOn, isMobile, chart, userSet, knob, toggle, labelled, fixedWidth, fmtUnit, segmented, cutDb, lr4, historyDraw, transferDraw };
}
