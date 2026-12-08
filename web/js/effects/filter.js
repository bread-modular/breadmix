import { svgEl, path, fX, xF, fText, freqGrid, cutQs, card, knobs, masterTools } from "../master-views.js";
import { el } from "../ui.js";
import { clamp, minus } from "../levels.js";
import { roles, ROLES } from "./master-model.js";
import { levels } from "./telemetry.js";

function mount(ed, desc) {
  const { P, has, isOn, isMobile, chart, userSet, knob, toggle, labelled, segmented, cutDb } = masterTools(ed, desc, "flt", { lc_freq: "lc_f", hc_freq: "hc_f" });
  const body = ed.body;
  const pre = "flt", cuts = ["lc", "hc"], names = { lc: "Low cut", hc: "High cut" };
  const q = (cut, k) => P(`${pre}_${cut}_${k}`);
  if (!has(...cuts.flatMap((c) => ["on", "f", "q", "slope"].map((k) => `${pre}_${c}_${k}`)))) return false;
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
    if (e.button !== 0 || drag) return;
    const { cut } = nearest(e);
    if (!cut) return;
    e.preventDefault();
    selCut = cut;
    for (const c of cuts) cards[c].classList.toggle("sel", c === selCut);
    try { svg.setPointerCapture(e.pointerId); } catch (err) {}
    const freq = q(cut, "f"), resonance = q(cut, "q");
    const gesture = ed.beginGesture(freq, resonance);
    drag = { id: e.pointerId, cut, x0: e.clientX, y0: e.clientY, f0: freq.value, d0: graph.dots[cut][1], freq, resonance, gesture };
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
    if (e.pointerId !== drag.id) return;
    const fine = e.shiftKey ? 0.2 : 1;
    const x = fX(graph, drag.f0, L, R) + (e.clientX - drag.x0) * fine;
    drag.gesture.set(drag.freq, +clamp(xF(graph, x, L, R), 10, 20000).toPrecision(3));
    const yy = drag.d0 + (e.clientY - drag.y0) * fine;
    const db = HI - (yy - T) / (graph.h - T - B) * (HI - LO);
    drag.gesture.set(drag.resonance, +qFromDb(drag.cut, db).toPrecision(3));
  });
  const end = (e) => {
    if (drag?.id !== e.pointerId) return;
    drag.gesture.end();
    drag = null;
    graph.render();
  };
  for (const type of ["pointerup", "pointercancel", "lostpointercapture"]) svg.addEventListener(type, end);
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

function summary(desc, at, text) {
  const r = roles(desc, ROLES.filter);
  const cut = (name, f, on) => f ? `${name} ${!on || at(on) >= 0.5 ? text(f) : "off"}` : null;
  return [cut("low cut", r.lc_f, r.lc_on), cut("high cut", r.hc_f, r.hc_on)].filter(Boolean).join(" · ");
}

export const filterUi = {
  type: "filter",
  about: "Low cut and high cut, 12 to 48 dB/oct",
  glyph: "M2 20C8 20 9 6 15 6H33C39 6 40 20 46 20",
  layout: "master",
  mount,
  summary,
  telemetry: levels,
};
