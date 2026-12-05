// Detail views ported from bread-modular/big-modular 2f2fe7c, master/web/index.html.
// No transport or demo state from the firmware page runs in BreadMix. Each mount owns
// its adapter; descriptor indices, control locking and telemetry belong to the insert.
import { blendDb, compGr, fmtValue } from "./fx.js";
import { clamp, minus } from "./levels.js";
import { el, setText } from "./ui.js";
const SVG = "http://www.w3.org/2000/svg";
function svgEl(tag, attrs, parent) {
  const n = document.createElementNS(SVG, tag);
  for (const k in attrs) n.setAttribute(k, attrs[k]);
  parent?.append(n);
  return n;
}
const path = (pts) => pts.map(([x, y], i) => (i ? "L" : "M") + x.toFixed(1) + " " + y.toFixed(1)).join("");
const LOG_F0 = Math.log10(10), LOG_F1 = Math.log10(20000);
const fX = (ch, f, l, r) => l + (Math.log10(f) - LOG_F0) / (LOG_F1 - LOG_F0) * (ch.w - l - r);
const xF = (ch, x, l, r) => Math.pow(10, LOG_F0 + (x - l) / (ch.w - l - r) * (LOG_F1 - LOG_F0));
const fText = (f) => (f >= 1000 ? +(f / 1000).toFixed(f >= 10000 ? 1 : 2) + " kHz" : +f.toFixed(f >= 100 ? 0 : 1) + " Hz");

// Frequency grid (10 Hz .. 20 kHz) and dB grid.
function freqGrid(ch, L, R, T, B, dbs, y) {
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
const cutQs = (slope, q) => BUTTER[slope].map((b, i, all) => (i === all.length - 1 ? b * q * Math.SQRT2 : b));
// Gain in dB of a cut at f: the firmware's filters are trapezoidal (bilinear), so
// the analog response at the pre-warped frequency is exact.
function legend(items) {
  const box = el("div", "legend");
  for (const [color, text, dash] of items) {
    const it = el("span"), sw = el("i");
    sw.style.background = dash ? `repeating-linear-gradient(90deg, ${color} 0 4px, transparent 4px 7px)` : color;
    it.append(sw, text);
    box.append(it);
  }
  return box;
}
function envelopeDraw(ch, att, rel, label, slow) {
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

function card(title, ...children) {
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
function graphs(...nodes) { const g = el("div", "dgraphs"); g.append(...nodes); return g; }
function knobs(...nodes) { const k = el("div", "knobs"); k.append(...nodes.filter(Boolean)); return k; }

export function masterView(ed, desc, fallback) {
  const pre = { filter: "flt", limiter: "lim", compressor: "par", glue: "glue", multiband: "mb" }[desc.type];
  const aliases = { threshold: "thr", attack: "att", release: "rel", drive: "gain", ceiling: "ceil", lookahead: "la", split_lo: "f1", split_hi: "f2", output: "out", detector: "mode", lc_freq: "lc_f", hc_freq: "hc_f", mix: pre === "glue" ? "wet" : "mix" };
  const params = new Map(desc.params.map(p => [`${pre}_${aliases[p.id] ?? p.id.replace(/_attack$/, "_att").replace(/_release$/, "_rel")}`, { ...p, get value() { return ed.value(p); } }]));
  const P = id => params.get(id), has = (...ids) => ids.every(id => P(id));
  const isOn = id => id === `${pre}_on` ? !ed.bypassed() : !P(id) || P(id).value >= 0.5;
  const isMobile = () => ed.root.clientWidth < 800;
  const chart = (cls, title, draw) => ed.chart(cls, title, draw, { live: /last 10 s|Curve|Gain reduction|Bands|Response/.test(title) });
  const userSet = (p,v) => ed.set(p,v), knob = (p,o) => p && ed.knob(p,o?.label,o?.text);
  const toggle = (p,text) => ed.tg(p,text), labelled = (p,label,node) => ed.labelled(label,node,p);
  const fixedWidth = (node,px) => { node.style.setProperty("--column", px + "px"); };
  const fmtUnit = fmtValue;
  const viewGeneric = () => fallback(ed, desc);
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
  function transferDraw(ch, grAt, thr, grName, makeup) {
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
    const mix = ((P("glue_wet") ?? P("par_mix"))?.value ?? 100) / 100;
    const pts = [];
    for (let db = lo; db <= hi; db += 0.5) pts.push([x(db), y(clamp(ed.bypassed() ? db : blendDb(db, grAt(db), makeup, mix), lo, hi))]);
    svgEl("path", { d: path(pts), class: "cv", fill: "none", stroke: "var(--accent)", "stroke-width": 2 }, ch.svg);
    const at = ed.currentFrame();
    if (at) svgEl("circle", { class: "working-point", cx: x(clamp(at.input,lo,hi)), cy: y(clamp(at.output,lo,hi)), r: 5 }, ch.svg);
    ch.readout.textContent = at ? `GR ${at.gr.toFixed(1)} dB` : "GR —";
  }
  function viewFilter(dev, body) {
    const pre = dev.pre, cuts = ["lc", "hc"], names = { lc: "Low cut", hc: "High cut" };
    const q = (cut, k) => P(`${pre}_${cut}_${k}`);
    if (!has(...cuts.flatMap((c) => ["on", "f", "q", "slope"].map((k) => `${pre}_${c}_${k}`)))) return viewGeneric(dev, body);
    let selCut = "lc", drag = null, hover = null;
    const L = 32, R = 10, T = 22, B = 18, LO = -36, HI = 24;
    const cards = {};
    const graph = chart("grow", "Response", (ch) => {
      const y = (db) => T + (HI - clamp(db, LO, HI)) / (HI - LO) * (ch.h - T - B);
      freqGrid(ch, L, R, T, B, [18, 12, 6, 0, -12, -24], y);
      const on = isOn(`${pre}_on`);
      const resp = (f, only) => cuts.reduce((db, c) => (on && (only ? c === only : isOn(`${pre}_${c}_on`)) ? db + cutDb(c, q(c, "f").value, Math.round(q(c, "slope").value), q(c, "q").value, f) : db), 0);
      const pts = [];
      for (let x = L; x <= ch.w - R; x += 2) pts.push([x, y(resp(xF(ch, x, L, R)))]);
      svgEl("path", { d: path(pts) + `L${ch.w - R} ${ch.h - B}L${L} ${ch.h - B}Z`, fill: "var(--accent)", "fill-opacity": on ? 0.14 : 0.05 }, ch.svg);
      svgEl("path", { d: path(pts), fill: "none", stroke: on ? "var(--accent)" : "#6a6a63", "stroke-width": 2 }, ch.svg);
      ch.dots = {};
      for (const c of cuts) {
        const f = q(c, "f").value, x = fX(ch, f, L, R), active = on && isOn(`${pre}_${c}_on`);
        // the point sits on the cut's own curve at its frequency
        const yy = y(clamp(cutDb(c, f, Math.round(q(c, "slope").value), q(c, "q").value, f), LO, HI));
        ch.dots[c] = [x, yy];
        if (c === selCut) svgEl("line", { x1: x, x2: x, y1: T, y2: ch.h - B, stroke: "var(--accent-dim)", "stroke-dasharray": "2 3" }, ch.svg);
        svgEl("circle", { class: active ? "dot on" : "dot", cx: x, cy: yy, r: c === selCut ? 8 : 7, fill: active ? "var(--accent)" : "var(--surface-0)", stroke: active ? "var(--surface-0)" : "var(--accent)", "stroke-width": 2 }, ch.svg);
        svgEl("text", { x, y: yy + 3.5, "text-anchor": "middle", "font-size": 10, "font-weight": 700, fill: active ? "var(--accent-ink)" : "var(--accent)", "pointer-events": "none" }, ch.svg).textContent = c === "lc" ? "L" : "H";
      }
      if (drag) ch.readout.textContent = `${names[drag.cut]}: ${fText(q(drag.cut, "f").value)} · Q ${q(drag.cut, "q").value.toFixed(2)}`;
      else if (hover) ch.readout.textContent = `${fText(hover[0])}  ${minus(hover[1].toFixed(1))} dB`;
      else { const m = ed.currentFrame(); ch.readout.textContent = m ? `In ${m.input.toFixed(1)} · Out ${m.output.toFixed(1)} dB` : ""; }
      ch.yOf = y;
    });
    const svg = graph.svg;
    const nearest = (e) => {
      const r = svg.getBoundingClientRect(), mx = e.clientX - r.left, my = e.clientY - r.top;
      let best = null, bd = 16;
      for (const c of cuts) { const [x, y] = graph.dots?.[c] ?? [-100, -100]; const d = Math.hypot(mx - x, my - y); if (d < bd) { bd = d; best = c; } }
      return { cut: best, mx, my };
    };
    const qFromDb = (c, db) => {
      // dB at the cut frequency = sum of 20 log10(section Q): solve for the scale.
      const slope = Math.round(q(c, "slope").value), base = cutQs(slope, 0.70710678).reduce((s, qi) => s + 20 * Math.log10(qi), 0);
      return clamp(0.70710678 * Math.pow(10, (db - base) / 20), q(c, "q").min, q(c, "q").max);
    };
    svg.style.touchAction = "none";
    svg.addEventListener("pointerdown", (e) => {
      if (e.button !== 0) return;
      const { cut } = nearest(e);
      if (!cut) return;
      e.preventDefault();
      selCut = cut;
      for (const c of cuts) cards[c].classList.toggle("sel", c === selCut);
      try { svg.setPointerCapture(e.pointerId); } catch (err) {}
      drag = { cut, x0: e.clientX, y0: e.clientY, f0: q(cut, "f").value, d0: graph.dots[cut][1] };
      graph.render();
    });
    svg.addEventListener("pointermove", (e) => {
      const r = svg.getBoundingClientRect(), mx = e.clientX - r.left, my = e.clientY - r.top;
      if (!drag) {
        hover = mx > L && mx < graph.w - R && my > T && my < graph.h - B ? [xF(graph, mx, L, R), HI - (my - T) / (graph.h - T - B) * (HI - LO)] : null;
        svg.style.cursor = nearest(e).cut ? "grab" : "crosshair";
        graph.readout.textContent = hover ? `${fText(hover[0])}  ${minus(hover[1].toFixed(1))} dB` : "";
        return;
      }
      const fine = e.shiftKey ? 0.2 : 1;
      const x = fX(graph, drag.f0, L, R) + (e.clientX - drag.x0) * fine;
      userSet(q(drag.cut, "f"), +clamp(xF(graph, x, L, R), 10, 20000).toPrecision(3));
      const yy = drag.d0 + (e.clientY - drag.y0) * fine;
      const db = HI - (yy - T) / (graph.h - T - B) * (HI - LO);
      userSet(q(drag.cut, "q"), +qFromDb(drag.cut, db).toPrecision(3));
    });
    const end = () => { if (drag) { drag = null; graph.render(); } };
    svg.addEventListener("pointerup", end);
    svg.addEventListener("pointercancel", end);
    svg.addEventListener("pointerleave", () => { hover = null; if (!drag) graph.readout.textContent = ""; });
    svg.addEventListener("dblclick", (e) => { const { cut } = nearest(e); if (cut) { const sw = q(cut, "on"); userSet(sw, sw.value >= 0.5 ? 0 : 1); } });
    svg.addEventListener("wheel", (e) => {
      const { cut } = nearest(e);
      if (!cut) return;
      e.preventDefault();
      const p = q(cut, "q");
      userSet(p, +clamp(p.value * Math.pow(1.1, e.deltaY < 0 ? 1 : -1), p.min, p.max).toPrecision(3));
    }, { passive: false });

    const left = el("div", "dcol grow");
    left.append(graph.box, el("div", "legend", isMobile() ? "Drag a point: ↔ frequency, ↕ resonance. Double-tap a point: that cut on / off."
      : "Drag a point: left / right = frequency, up / down or the wheel = resonance (Shift = fine). Double-click a point: that cut on / off."));
    for (const c of cuts) {
      const k = card([toggle(q(c, "on"), names[c].toUpperCase())]);
      k.append(labelled(q(c, "slope"), "Slope", segmented(q(c, "slope"), ["12", "24", "48 dB/oct"])),
        knobs(knob(q(c, "f"), { label: "Frequency" }), knob(q(c, "q"), { label: "Resonance", text: (v) => "Q " + v.toFixed(2) })));
      k.onclick = () => { selCut = c; for (const d of cuts) cards[d].classList.toggle("sel", d === c); graph.render(); };
      cards[c] = k;
    }
    cards.lc.classList.add("sel");
    const row = el("div", "dcol fixed");
    row.append(cards.lc, cards.hc);
    body.append(left, row);
  }

  // Limiter: reduction and level over time against the ceiling, the release as a
  // shape (auto: the two stages), and the settings.
  function viewLimiter(dev, body) {
    const pre = dev.pre, p = (k) => P(`${pre}_${k}`);
    if (!has(...["gain", "ceil", "rel", "la"].map((k) => `${pre}_${k}`))) return viewGeneric(dev, body);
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
    right.append(card("Limiter", knobs(knob(p("gain"), { label: "Gain" }), knob(p("ceil"), { label: "Ceiling" }), knob(p("la"), { label: "Look-ahead" }))),
      card("Release", knobs(ed.dim(knob(p("rel"), { label: "Release" }), () => !!auto && auto.value >= 0.5), auto ? labelled(auto, "Auto release", toggle(auto, "AUTO")) : null),
        el("div", "info", "Auto: the release follows the music: fast after a lone peak, held at the average reduction while the limiter works all the time.")));
    body.append(left, right);
  }

  // Compressor (parallel bus): the static curve with the working point, the reduction
  // over time, the attack / release shape, then the settings and the bus levels.
  function viewCompressor(dev, body) {
    const p = (k) => P(`par_${k}`);
    if (!has("par_thr", "par_ratio", "par_att", "par_rel", "par_makeup")) return viewGeneric(dev, body);
    const curve = chart("sq", "Curve (in → out)", (ch) => transferDraw(ch, (x) => compGr(x, p("thr").value, p("ratio").value, p("knee")?.value ?? 6, 60), p("thr").value, "gr", p("makeup").value));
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
    right.append(card("Compressor", knobs(knob(p("thr"), { label: "Threshold" }), knob(p("ratio"), { label: "Ratio" }), knob(p("makeup"), { label: "Make-up" }),
      knob(p("att"), { label: "Attack" }), knob(p("rel"), { label: "Release" }))),
      card("Mix", knobs(knob(p("knee"), { label: "Knee" }), knob(p("mix"), { label: "Dry / wet" }))));
    if (isMobile()) body.append(mid, right); else body.append(curve.box, mid, right);
  }

  // Glue: static curve, an analog reduction needle, the timing, the settings.
  const GLUE_KNEE = [6, 4, 4];
  function viewGlue(dev, body) {
    const p = (k) => P(`glue_${k}`);
    if (!has("glue_thr", "glue_ratio", "glue_att", "glue_rel", "glue_makeup", "glue_range")) return viewGeneric(dev, body);
    const ratioOf = () => +p("ratio").options[Math.round(p("ratio").value)] || 2;
    const curve = chart("sq", "Curve (in → out)", (ch) => transferDraw(ch, (x) => compGr(x, p("thr").value, ratioOf(), GLUE_KNEE[Math.round(p("ratio").value)] ?? 4, p("range").value), p("thr").value, "gr_glue", p("makeup").value));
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
  }

  // Multiband: the three bands over frequency (split points drag left / right, a
  // band drags up / down for its gain), live reduction drawn into them; the bands' rows.
  function viewMultiband(dev, body) {
    const ids = ["mb_f1", "mb_f2", "mb_out", "mb_amount"];
    const bands = [["lo", "Low", "gr_lo"], ["mid", "Mid", "gr_mid"], ["hi", "High", "gr_hi"]];
    if (!has(...ids, ...bands.flatMap(([b]) => ["on", "thr", "ratio", "att", "rel", "gain"].map((k) => `mb_${b}_${k}`)))) return viewGeneric(dev, body);
    const L = 30, R = 10, T = 22, B = 18, LO = -30, HI = 18;
    const fills = ["#e3a443", "#b07c30", "#7d5a26"];
    const meters = [];
    function meter(host, prefix) {
      const text = el("span"), bar = el("div", "band-gr"), fill = el("i");
      bar.append(fill); host.append(text, bar);
      return v => {
        setText(text, prefix + (v == null ? "—" : v.toFixed(1) + " dB"));
        fill.style.width = `${Math.min(100, (v ?? 0) * 100 / 24)}%`;
      };
    }
    let drag = null, selBand = 0;
    const graph = chart("grow", "Bands", (ch) => {
      const y = (db) => T + (HI - clamp(db, LO, HI)) / (HI - LO) * (ch.h - T - B);
      freqGrid(ch, L, R, T, B, [12, 0, -12, -24], y);
      const f1 = P("mb_f1").value, f2 = P("mb_f2").value, out = P("mb_out").value, on = isOn("mb_on"), solo = Math.round(P("mb_solo")?.value || 0);
      bands.forEach(([b, name, gm], i) => {
        const gr = on && isOn(`mb_${b}_on`) ? ed.currentFrame()?.[gm] ?? 0 : 0;
        meters[i]?.(ed.currentFrame()?.[gm]);
        const gain = (on ? P(`mb_${b}_gain`).value + out : 0) - gr;
        const muted = solo && solo !== i + 1;
        const resp = (f) => (i === 0 ? lr4("hc", f1, f) : i === 1 ? lr4("lc", f1, f) + lr4("hc", f2, f) : lr4("lc", f1, f) + lr4("lc", f2, f)) + gain;
        const pts = [];
        for (let x = L; x <= ch.w - R; x += 2) pts.push([x, y(resp(xF(ch, x, L, R)))]);
        svgEl("path", { d: path(pts) + `L${ch.w - R} ${ch.h - B}L${L} ${ch.h - B}Z`, fill: fills[i], "fill-opacity": muted ? 0.04 : i === selBand ? 0.32 : 0.18 }, ch.svg);
        svgEl("path", { d: path(pts), fill: "none", stroke: fills[i], "stroke-width": i === selBand ? 2 : 1.2, "stroke-opacity": muted ? 0.3 : 1 }, ch.svg);
        const fc = i === 0 ? Math.sqrt(10 * f1) : i === 1 ? Math.sqrt(f1 * f2) : Math.sqrt(f2 * 20000);
        const lx = fX(ch, fc, L, R), ly = y(gain) - 8;
        svgEl("text", { x: lx, y: Math.max(T + 10, ly), "text-anchor": "middle", "font-size": 10, "font-weight": 700, fill: "var(--text-secondary)" }, ch.svg).textContent = name.toUpperCase() + (gr > 0.05 ? "  −" + gr.toFixed(1) : "");
      });
      ch.splits = [f1, f2].map((f) => fX(ch, f, L, R));
      ch.splits.forEach((x, i) => {
        svgEl("line", { x1: x, x2: x, y1: T, y2: ch.h - B, stroke: "var(--text-secondary)", "stroke-width": drag?.split === i ? 2 : 1, "stroke-dasharray": "3 3" }, ch.svg);
        svgEl("rect", { class: "grip", x: x - 5, y: T - 2, width: 10, height: 14, rx: 2, fill: "var(--surface-3)", stroke: "var(--text-secondary)" }, ch.svg);
      });
      ch.readout.textContent = `${fText(f1)} · ${fText(f2)}`;
      ch.yOf = y;
    });
    const svg = graph.svg;
    svg.style.touchAction = "none";
    const bandAt = (mx) => { const f = xF(graph, mx, L, R); return f < P("mb_f1").value ? 0 : f < P("mb_f2").value ? 1 : 2; };
    svg.addEventListener("pointerdown", (e) => {
      if (e.button !== 0) return;
      const r = svg.getBoundingClientRect(), mx = e.clientX - r.left;
      e.preventDefault();
      try { svg.setPointerCapture(e.pointerId); } catch (err) {}
      const s = (graph.splits ?? []).findIndex((x) => Math.abs(x - mx) < 7);
      if (s >= 0) drag = { split: s, x0: e.clientX, f0: P(s ? "mb_f2" : "mb_f1").value };
      else { selBand = bandAt(mx); selectBand(); drag = { band: selBand, y0: e.clientY, g0: P(`mb_${bands[selBand][0]}_gain`).value }; }
      graph.render();
    });
    svg.addEventListener("pointermove", (e) => {
      const r = svg.getBoundingClientRect(), mx = e.clientX - r.left;
      if (!drag) { svg.style.cursor = graph.splits && graph.splits.some((x) => Math.abs(x - mx) < 7) ? "ew-resize" : "ns-resize"; return; }
      const fine = e.shiftKey ? 0.2 : 1;
      if (drag.split !== undefined) {
        const p = P(drag.split ? "mb_f2" : "mb_f1");
        userSet(p, +clamp(xF(graph, fX(graph, drag.f0, L, R) + (e.clientX - drag.x0) * fine, L, R), p.min, p.max).toPrecision(3));
      } else {
        const p = P(`mb_${bands[drag.band][0]}_gain`), perDb = (graph.h - T - B) / (HI - LO);
        userSet(p, Math.round((drag.g0 - (e.clientY - drag.y0) * fine / perDb) / p.step) * p.step);
      }
    });
    const end = () => { if (drag) { drag = null; graph.render(); } };
    svg.addEventListener("pointerup", end);
    svg.addEventListener("pointercancel", end);

    const rows = [];
    const source = ed.bandSource(), hosts = [];
    const selectBand = () => {
      rows.forEach((r,i) => r.classList.toggle("sel", i === selBand));
      hosts[selBand].append(source);
    };
    const left = el("div", "dcol grow");
    const common = card(null, knobs(
      knob(P("mb_sc_gain"), { label: "SC gain" }),
      P("mb_mode") && labelled(P("mb_mode"), "Detector", segmented(P("mb_mode"))), P("mb_knee") && labelled(P("mb_knee"), "Knee", toggle(P("mb_knee"), "SOFT")),
      knob(P("mb_f1"), { label: "Low / mid" }), knob(P("mb_f2"), { label: "Mid / high" }), knob(P("mb_amount"), { label: "Amount" }), knob(P("mb_out"), { label: "Output" }),
      P("mb_solo") && labelled(P("mb_solo"), "Solo", segmented(P("mb_solo")))));
    const right = el("div", "dcol fixed");
    if (isMobile()) {
      // phone: the bands as tabs under the graph (with their reduction), one band's knobs at a time
      const tabs = el("div", "btabs");
      bands.forEach(([b, name, gm], i) => {
        const tab = el("button", "btab");
        meters[i] = meter(tab, name.toUpperCase() + "  ");
        tab.onclick = () => { selBand = i; selectBand(); graph.render(); };
        tabs.append(tab);
        const c = card([toggle(P(`mb_${b}_on`), name.toUpperCase())], knobs(knob(P(`mb_${b}_thr`), { label: "Threshold" }), knob(P(`mb_${b}_ratio`), { label: "Ratio" }),
          knob(P(`mb_${b}_att`), { label: "Attack" }), knob(P(`mb_${b}_rel`), { label: "Release" }), knob(P(`mb_${b}_gain`), { label: "Gain" })));
        hosts.push(c.querySelector("h5"));
        rows.push({ classList: { toggle(cls, on) { tab.classList.toggle(cls, on); tab.setAttribute("aria-pressed", on); c.hidden = !on; } } });
        right.append(c);
      });
      left.append(graph.box, tabs);
      right.append(common);
      selectBand();
      body.append(left, right);
      return;
    }
    left.append(graph.box, common);
    bands.forEach(([b, name, gm], i) => {
      const row = el("div", "bandrow"), nm = el("div", "bname"), gr = el("div", "grcell");
      nm.append(toggle(P(`mb_${b}_on`), name.toUpperCase()));
      hosts.push(nm);
      meters[i] = meter(gr, "GR ");
      row.append(nm, knob(P(`mb_${b}_thr`), { label: "Threshold" }), knob(P(`mb_${b}_ratio`), { label: "Ratio" }), knob(P(`mb_${b}_att`), { label: "Attack" }),
        knob(P(`mb_${b}_rel`), { label: "Release" }), knob(P(`mb_${b}_gain`), { label: "Gain" }), gr);
      row.onclick = () => { selBand = i; selectBand(); graph.render(); };
      rows.push(row);
      right.append(row);
    });
    selectBand();
    body.append(left, right);

  }

  const views = { filter: viewFilter, limiter: viewLimiter, compressor: viewCompressor, glue: viewGlue, multiband: viewMultiband };
  views[desc.type]({pre}, ed.body);
  if (desc.type !== "multiband" && desc.sidechain && ed.sel.t !== "track") ed.body.lastElementChild.append(ed.sideChain());
}
