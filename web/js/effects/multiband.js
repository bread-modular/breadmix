import { svgEl, path, fX, xF, fText, freqGrid, card, knobs, masterTools } from "../master-views.js";
import { el, setText } from "../ui.js";
import { clamp } from "../levels.js";
import { roles, ROLES } from "./master-model.js";
import { bandDynamics } from "./telemetry.js";

function mount(ed, desc) {
  const { P, has, isOn, isMobile, chart, knob, toggle, labelled, segmented, lr4 } = masterTools(ed, desc, "mb", { split_lo: "f1", split_hi: "f2", output: "out", detector: "mode" });
  const body = ed.body;
  const ids = ["mb_f1", "mb_f2", "mb_out", "mb_amount"];
  const bands = [["lo", "Low", "gr_lo"], ["mid", "Mid", "gr_mid"], ["hi", "High", "gr_hi"]];
  if (!has(...ids, ...bands.flatMap(([b]) => ["on", "thr", "ratio", "att", "rel", "gain"].map((k) => `mb_${b}_${k}`)))) return false;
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
    if (e.button !== 0 || drag) return;
    const r = svg.getBoundingClientRect(), mx = e.clientX - r.left;
    e.preventDefault();
    try { svg.setPointerCapture(e.pointerId); } catch (err) {}
    const split = (graph.splits ?? []).findIndex((x) => Math.abs(x - mx) < 7);
    if (split < 0) { selBand = bandAt(mx); selectBand(); }
    const p = P(split >= 0 ? (split ? "mb_f2" : "mb_f1") : `mb_${bands[selBand][0]}_gain`);
    drag = { id: e.pointerId, split, p, x0: e.clientX, y0: e.clientY, v0: p.value, gesture: ed.beginGesture(p) };
    graph.render();
  });
  svg.addEventListener("pointermove", (e) => {
    const r = svg.getBoundingClientRect(), mx = e.clientX - r.left;
    if (!drag) { svg.style.cursor = graph.splits && graph.splits.some((x) => Math.abs(x - mx) < 7) ? "ew-resize" : "ns-resize"; return; }
    if (e.pointerId !== drag.id) return;
    const fine = e.shiftKey ? 0.2 : 1, { p, gesture, v0 } = drag;
    if (drag.split >= 0) {
      gesture.set(p, +clamp(xF(graph, fX(graph, v0, L, R) + (e.clientX - drag.x0) * fine, L, R), p.min, p.max).toPrecision(3));
    } else {
      const perDb = (graph.h - T - B) / (HI - LO);
      gesture.set(p, Math.round((v0 - (e.clientY - drag.y0) * fine / perDb) / p.step) * p.step);
    }
  });
  const end = (e) => {
    if (drag?.id !== e.pointerId) return;
    drag.gesture.end();
    drag = null;
    graph.render();
  };
  for (const type of ["pointerup", "pointercancel", "lostpointercapture"]) svg.addEventListener(type, end);

  const rows = [];

  const selectBand = () => {
    rows.forEach((r,i) => r.classList.toggle("sel", i === selBand));
  };
  const left = el("div", "dcol grow");
  left.append(graph.box);
  if (desc.sidechain) left.append(ed.sideChain());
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
      rows.push({ classList: { toggle(cls, on) { tab.classList.toggle(cls, on); tab.setAttribute("aria-pressed", on); c.hidden = !on; } } });
      right.append(c);
    });
    left.append(tabs);
    right.append(common);
    selectBand();
    body.append(left, right);
    return;
  }
  left.append(common);
  bands.forEach(([b, name, gm], i) => {
    const row = el("div", "bandrow"), nm = el("div", "bname"), gr = el("div", "grcell");
    nm.append(toggle(P(`mb_${b}_on`), name.toUpperCase()));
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

function summary(desc, at, text) {
  const r = roles(desc, ROLES.multiband);
  return [text(r.f1), text(r.f2)].filter(Boolean).join(" · ");
}

export const multibandUi = {
  type: "multiband",
  about: "Three bands, each with its own dynamics",
  glyph: "M2 18C6 6 12 6 16 18M16 18C20 4 28 4 32 18M32 18C36 9 42 9 46 18",
  layout: "master",
  mount,
  summary,
  telemetry: bandDynamics,
};
