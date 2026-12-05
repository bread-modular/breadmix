// The insert slots: four on every strip of the mixer, and the editor at the bottom of the mixer
// view for the slot that was clicked.  An empty slot offers the effects of `hello.fx`; a full one
// shows its graphs and controls, and can be bypassed, replaced or removed.  The look is the effect
// panel of the 32bit Master page (docs/UI_STYLE.md, section 9).
//
// Every value is a key of the store (protocol.js fxKey), so the controls are the shared ones
// (controls.js): a knob being turned is not pulled away by a `state`, the wire gets at most a value
// every 30 ms, and two pages stay in step.  The graphs are drawn from the parameters, the level
// history from the strip's meter frames.  The daemon sends no gain-reduction meter: none is drawn.

import {
  BANDS, ROLES, blendDb, compGr, cutDb, envelope, fText, findBand, fmtValue, fxSpec, lr4, numberOf, shortLabel,
  ratioText, roles, secondsOf, slopeOf, snap, summary,
} from "./fx.js";
import { clamp, minus } from "./levels.js";
import { SILENT, fxKey } from "./protocol.js";
import { $, btn, confirmBox, el, setText, setTitle } from "./ui.js";

const HISTORY = 300;                              // 10 s of meter frames
const NO_FRAMES_MS = 1000;

const SVG = "http://www.w3.org/2000/svg";
function svgEl(tag, attrs, parent) {
  const n = document.createElementNS(SVG, tag);
  for (const k in attrs) n.setAttribute(k, attrs[k]);
  parent?.append(n);
  return n;
}
const path = (pts) => pts.map(([x, y], i) => `${i ? "L" : "M"}${x.toFixed(1)} ${y.toFixed(1)}`).join("");
const LOG_F0 = Math.log10(10), LOG_F1 = Math.log10(20000);
const fX = (ch, f, l, r) => l + ((Math.log10(f) - LOG_F0) / (LOG_F1 - LOG_F0)) * (ch.w - l - r);
const xF = (ch, x, l, r) => Math.pow(10, LOG_F0 + ((x - l) / (ch.w - l - r)) * (LOG_F1 - LOG_F0));
const dbText = (v) => (v <= -100 ? "−∞" : minus(v.toFixed(1)));

// What each effect is for, under its name in the list to choose from.
const ABOUT = {
  filter: "Low cut and high cut, 12 to 48 dB/oct",
  glue: "Bus compressor that holds a mix together",
  limiter: "Look-ahead peak limiter: nothing passes the ceiling",
  compressor: "Standard compressor; less mix blends the dry signal back in",
  multiband: "Three bands, each with its own dynamics",
};
const GLYPH = {
  filter: "M2 20C8 20 9 6 15 6H33C39 6 40 20 46 20",
  glue: "M2 21L22 9C28 6 36 5 46 4",
  limiter: "M2 21L26 5H46",
  compressor: "M2 21L18 11Q21 9 26 8L46 5",
  multiband: "M2 18C6 6 12 6 16 18M16 18C20 4 28 4 32 18M32 18C36 9 42 9 46 18",
};
const DEFAULT_GLYPH = "M4 13H44M12 7V19M24 7V19M36 7V19";

const stripKey = (t, id) => `${t}:${t === "master" ? 0 : id}`;
// The side-chain of a slot in `state`: { on, track } (missing: off, none).
const sideChainOf = (x) => ({ on: x?.sidechain?.on === true, track: Number.isInteger(x?.sidechain?.track) ? x.sidechain.track : 0 });
const keyName = (store, id) => (id ? store.track(id)?.name ?? "a removed track" : "no track");
// A state arrives up to 30 times a second while a knob turns: the DOM only where something differs.
const setAttr = (n, a, v) => { v = String(v); if (n.getAttribute(a) !== v) n.setAttribute(a, v); };

// ---- the slots of one strip

class StripSlots {
  constructor(fx, strip) {
    this.fx = fx;
    this.strip = strip;
    this.slots = [];
    this.node = el("div", "sec inserts");
    this.list = el("div", "slots");
    this.list.setAttribute("role", "group");
    this.node.append(btn("cap fold", "Inserts", () => strip.mixer.toggleInserts(), "Effect slots: click to fold or unfold them on every strip"), this.list);
    for (let i = 0; i < fx.app.store.limits.inserts; i++) {
      const root = el("div", "fxslot free"), name = el("span", "fxname"), open = btn("fxopen", "", (e) => fx.open({ t: strip.kind, id: strip.id, slot: i }, { focus: e.detail === 0 }));
      open.append(name);
      open.setAttribute("aria-controls", "fxEditor");
      root.append(open);
      this.list.append(root);
      this.slots.push({ root, open, name, type: null, pwr: null });
    }
  }

  get key() { return stripKey(this.strip.kind, this.strip.id); }

  update() {
    const { store, controls } = this.fx.app, { kind, id } = this.strip, who = store.stripName({ t: kind, id });
    this.slots.forEach((s, i) => {
      const x = store.insert(kind, id, i), type = x?.type ?? "", desc = store.fx.get(type);
      if (type !== s.type) {
        if (s.pwr) { controls.unbind(s.pwr.view); s.pwr.node.remove(); s.pwr = null; }
        if (type) {
          s.pwr = controls.toggle(fxKey(kind, id, i, type, "on"), "pwr", "", "On / bypassed");
          s.root.prepend(s.pwr.node);
        }
        s.type = type;
      }
      const label = type ? desc?.label ?? type : "";
      setText(s.name, type ? label : "+");
      s.root.classList.toggle("free", !type);
      s.root.classList.toggle("byp", !!x?.bypass);
      s.root.classList.toggle("unknown", !!type && !desc);
      const key = kind !== "track" && desc?.sidechain ? sideChainOf(x) : null;
      s.root.classList.toggle("keyed", !!key?.on);
      const sum = desc ? summary(desc, x.params) : "";
      const keyed = key?.on ? `, keyed by ${keyName(store, key.track)}` : "";
      const help = type ? `${who}, insert ${i + 1}: ${label}${x.bypass ? " (bypassed)" : ""}${keyed}${sum ? `: ${sum}` : ""}. Click to edit` : `${who}, insert ${i + 1}: empty. Click to choose an effect`;
      setTitle(s.open, help);
      setAttr(s.open, "aria-label", help);
      if (s.pwr) {
        setTitle(s.pwr.node, `${who}, insert ${i + 1}: ${label} ${x.bypass ? "bypassed: click to switch it on" : "on: click to bypass it"}`);
        setAttr(s.pwr.node, "aria-label", `${label} on`);
      }
    });
    this.mark();
  }

  mark() {
    const sel = this.fx.isOpen && this.fx.sel && stripKey(this.fx.sel.t, this.fx.sel.id) === this.key ? this.fx.sel.slot : -1;
    this.slots.forEach((s, i) => { s.root.classList.toggle("sel", i === sel); setAttr(s.open, "aria-expanded", i === sel); });
    this.strip.root.classList.toggle("fxsel", sel >= 0);
  }

  destroy() {
    for (const s of this.slots) if (s.pwr) this.fx.app.controls.unbind(s.pwr.view);
    this.fx.strips.delete(this);
  }
}

// ---- the editor

export class Inserts {
  constructor(app) {
    this.app = app;
    this.root = $("fxEditor");
    this.strips = new Set();
    this.sel = null;                              // { t, id, slot }: the slot shown
    this.isOpen = false;
    this.choosing = false;                        // the list of effects in place of a full slot's controls
    this.built = "";
    this.parts = [];                              // views bound to the store, unbound when the body is built again
    this.charts = [];
    this.dims = [];                               // [node, () => off]: controls that do nothing just now
    this.updaters = [];                           // parts that follow every `state` (the side-chain)
    this.observers = [];
    this.sig = "";
    this.gen = 0;                                 // counts hello messages: the effects may be others
    this.hist = { in: new Float32Array(HISTORY).fill(-120), out: new Float32Array(HISTORY).fill(-120), n: 0, at: 0, dirty: false, last: 0, drawn: 0 };

    this.head = el("div", "dhead fxhead");
    this.back = btn("bbtn ico dback", "", () => this.close(), "Back to the mixer (Esc)");
    this.back.innerHTML = '<svg width="12" height="12" viewBox="0 0 12 12" aria-hidden="true"><path d="M8 1L3 6l5 5"/></svg>';
    this.back.setAttribute("aria-label", "Back to the mixer");
    this.where = el("span", "dpath");
    this.nav = el("div", "seg fxnav");
    this.nav.setAttribute("role", "group");
    this.nav.setAttribute("aria-label", "Insert slot");
    this.name = el("span", "dname");
    this.name.id = "fxName";
    this.hint = el("span", "dhint");
    this.acts = el("div", "fxacts");
    this.closer = btn("mini ico fxclose", "", () => this.close(), "Close the insert editor (Esc)");
    this.closer.innerHTML = '<svg width="10" height="10" viewBox="0 0 10 10" aria-hidden="true"><path d="M1.5 1.5l7 7M8.5 1.5l-7 7"/></svg>';
    this.closer.setAttribute("aria-label", "Close the insert editor");
    this.head.append(this.back, this.where, this.nav, this.name, this.hint, this.acts, this.closer);
    this.body = el("div", "dbody");
    this.grip = el("div", "fxgrip");
    this.root.append(this.grip, this.head, this.body);
    this.#grip();
    this.root.setAttribute("aria-labelledby", "fxName");

    // a narrow editor puts its graphs above its controls and scrolls
    new ResizeObserver(() => {
      const narrow = this.root.clientWidth > 0 && this.root.clientWidth < 760;
      if (narrow !== this.root.classList.contains("narrow")) { this.root.classList.toggle("narrow", narrow); this.refresh(); }
    }).observe(this.root);
    // Esc closes it; Tab and Shift + Tab go round its controls (elsewhere in the mixer Tab switches the view)
    this.root.addEventListener("keydown", (e) => {
      if (e.defaultPrevented || document.querySelector("dialog[open]") || e.target.closest(".popover")) return;
      if (e.key === "Escape" && !e.target.closest("input, select")) {
        e.preventDefault();
        e.stopPropagation();
        this.close();
      } else if (e.key === "Tab" && !e.ctrlKey && !e.metaKey && !e.altKey) {
        const all = [...this.root.querySelectorAll("button, input, select, [tabindex]")].filter((n) => n.tabIndex >= 0 && !n.disabled && n.getClientRects().length && !n.closest("[hidden], [inert]"));
        if (!all.length) return;
        const i = all.indexOf(document.activeElement), next = all[i < 0 ? 0 : (i + (e.shiftKey ? -1 : 1) + all.length) % all.length];
        e.preventDefault();
        e.stopPropagation();
        next.focus();
      }
    });
  }

  // The editor's upper edge sets its height (kept in this browser); a double-click, the default.
  #grip() {
    const g = this.grip, root = document.documentElement, KEY = "bm-fx-h";
    const put = (px) => {
      if (px === null) { root.style.removeProperty("--fx-h"); localStorage.removeItem(KEY); return; }
      const max = Math.max(160, this.root.parentElement.clientHeight - 160);
      px = Math.round(clamp(px, 160, max));
      root.style.setProperty("--fx-h", `${px}px`);
      localStorage.setItem(KEY, String(px));
    };
    const saved = Number(localStorage.getItem(KEY));
    if (saved >= 160) root.style.setProperty("--fx-h", `${saved}px`);
    g.tabIndex = 0;
    g.setAttribute("role", "separator");
    g.setAttribute("aria-orientation", "horizontal");
    g.setAttribute("aria-label", "Height of the insert editor");
    g.title = "Drag: the editor's height (arrow keys too); double-click: the default";
    g.addEventListener("pointerdown", (e) => {
      if (e.button !== 0) return;
      e.preventDefault();
      try { g.setPointerCapture(e.pointerId); } catch { /* scripted */ }
      const y0 = e.clientY, h0 = this.root.offsetHeight;
      const move = (ev) => put(h0 + y0 - ev.clientY);
      const up = () => { g.removeEventListener("pointermove", move); g.removeEventListener("pointerup", up); g.removeEventListener("pointercancel", up); };
      g.addEventListener("pointermove", move);
      g.addEventListener("pointerup", up);
      g.addEventListener("pointercancel", up);
    });
    g.addEventListener("dblclick", () => put(null));
    g.addEventListener("keydown", (e) => {
      const d = { ArrowUp: 20, ArrowDown: -20, PageUp: 80, PageDown: -80 }[e.key];
      if (!d) return;
      e.preventDefault();
      put(this.root.offsetHeight + d);
    });
  }

  // ---- slots in the strips

  strip(strip) { const s = new StripSlots(this, strip); this.strips.add(s); return s; }

  // ---- opening and closing

  open(sel, { focus = false } = {}) {
    const same = this.sel && this.sel.t === sel.t && this.sel.id === sel.id && this.sel.slot === sel.slot;
    if (!same) {
      if (!this.sel || stripKey(this.sel.t, this.sel.id) !== stripKey(sel.t, sel.id)) this.#resetHistory();
      this.sel = { t: sel.t, id: sel.t === "master" ? 0 : sel.id, slot: sel.slot };
      this.choosing = false;
    }
    const was = this.isOpen;
    this.isOpen = true;
    this.root.hidden = false;
    document.body.classList.add("fxed-open");
    this.refresh();
    for (const s of this.strips) s.mark();
    if (!was) this.app.mixer.layout();
    // the strip stays in sight above the editor
    requestAnimationFrame(() => this.#slotNode()?.scrollIntoView({ block: "nearest", inline: "nearest" }));
    if (focus) this.#focusInside();
  }

  close() {
    if (!this.isOpen) return;
    const inside = this.root.contains(document.activeElement), slot = this.#slotNode();
    this.isOpen = false;
    this.choosing = false;
    this.root.hidden = true;
    document.body.classList.remove("fxed-open");
    this.#clear();
    this.built = "";
    for (const s of this.strips) s.mark();
    this.app.mixer.layout();
    if (inside) slot?.querySelector(".fxopen")?.focus({ preventScroll: true });
  }

  #slotNode() {
    if (!this.sel) return null;
    for (const s of this.strips) if (s.key === stripKey(this.sel.t, this.sel.id)) return s.slots[this.sel.slot]?.root ?? null;
    return null;
  }

  #focusInside() {
    requestAnimationFrame(() => (this.body.querySelector(".fxpick:not(:disabled), [role=slider], button:not(:disabled)") || this.closer).focus({ preventScroll: true }));
  }

  // A new `hello`: the effects may be others.
  hello() { this.gen++; if (this.isOpen) this.refresh(); }

  // A new `state` (the strips have updated their slots themselves): the editor.
  update() {
    if (!this.isOpen) return;
    if (!this.app.store.strip(this.sel.t, this.sel.id)) { this.close(); return; }   // the strip was removed
    this.refresh();
  }

  // Builds the body again when what it shows changed; the header every time.
  refresh() {
    if (!this.isOpen) return;
    const { store } = this.app, { t, id, slot } = this.sel, x = store.insert(t, id, slot), type = x?.type ?? "";
    if (!type) this.choosing = false;
    const sig = `${t}:${id}:${slot}:${type}:${this.choosing}:${this.gen}:${this.root.classList.contains("narrow")}`;
    if (sig !== this.built) { this.built = sig; this.#build(x); }
    this.#header(x);
    for (const u of this.updaters) u(x);
  }

  #header(x) {
    const { store } = this.app, { t, id, slot } = this.sel, desc = x && store.fx.get(x.type), n = store.limits.inserts;
    setText(this.where, `${store.stripName({ t, id })} · insert ${slot + 1}`);
    setText(this.name, x ? desc?.label ?? x.type : this.choosing ? "" : "Empty slot");
    setText(this.hint, x ? (this.choosing ? `Replace ${desc?.label ?? x.type} with:` : `${x.bypass ? "Bypassed. " : ""}${ABOUT[x.type] ?? ""}`) : "Choose an effect for this slot");
    this.root.classList.toggle("byp", !!x?.bypass);
    if (this.nav.children.length !== n) {
      this.nav.replaceChildren(...Array.from({ length: n }, (_, i) => btn("", String(i + 1), () => this.open({ t: this.sel.t, id: this.sel.id, slot: i }))));
    }
    [...this.nav.children].forEach((b, i) => {
      const y = store.insert(t, id, i), what = y ? store.fx.get(y.type)?.label ?? y.type : "empty";
      b.classList.toggle("sel", i === slot);
      b.classList.toggle("used", !!y);
      setAttr(b, "aria-pressed", i === slot);
      setTitle(b, `Insert ${i + 1}: ${what}`);
      setAttr(b, "aria-label", `Insert ${i + 1}: ${what}`);
    });
  }

  // ---- the body

  #clear() {
    for (const v of this.parts) this.app.controls.unbind(v);
    for (const o of this.observers) o.disconnect();
    this.parts = [];
    this.observers = [];
    this.charts = [];
    this.dims = [];
    this.updaters = [];
    this.keys = [];
    this.sig = "";
  }

  #build(x) {
    const had = this.root.contains(document.activeElement);
    this.#clear();
    this.acts.replaceChildren();
    this.body.replaceChildren();
    const { store } = this.app, desc = x && store.fx.get(x.type);
    this.desc = desc;
    this.type = x?.type ?? "";
    if (x) {
      const { t, id, slot } = this.sel;
      this.keys = [fxKey(t, id, slot, x.type, "on"), ...(desc?.params ?? []).map((p) => this.key(p))];
      const pwr = this.app.controls.toggle(this.keys[0], "tg fxpow", "", "On, or bypassed: the signal passes the effect untouched", ["BYPASSED", "ON"]);
      this.parts.push(pwr.view);
      pwr.node.setAttribute("aria-label", "Effect on");
      this.acts.append(pwr.node,
        btn(`mini${this.choosing ? " on" : ""}`, this.choosing ? "Cancel" : "Replace…", () => { this.choosing = !this.choosing; this.refresh(); this.#focusInside(); },
          this.choosing ? "Keep this effect" : "Put another effect in this slot: this one's settings are lost"),
        btn("mini danger", "Remove", () => this.#remove(), "Take the effect out of this slot"));
    }
    if (!x || this.choosing) this.#chooser(x);
    else if (!desc) this.body.append(el("div", "pempty", `This breadmixd does not describe the effect "${x.type}" any more. Replace or remove it.`));
    else (VIEWS[x.type] ?? viewGeneric)(this, desc);
    this.sig = "";
    if (had && !this.root.contains(document.activeElement)) this.#focusInside();
  }

  // The effects there are, to put in the slot.
  #chooser(x) {
    const list = [...this.app.store.fx.values()], box = el("div", "fxchoose");
    if (!list.length) {
      box.append(el("div", "pempty", "This breadmixd offers no effects."));
      this.body.append(box);
      return;
    }
    const picks = el("div", "fxpicks");
    picks.setAttribute("role", "group");
    picks.setAttribute("aria-label", x ? "Replace with" : "Effects");
    for (const d of list) {
      const b = btn("fxpick", "", () => { if (!picks.classList.contains("busy")) this.#choose(d.type, picks); }, `${d.label}: ${ABOUT[d.type] ?? `${d.params.length} settings`}`);
      const g = svgEl("svg", { viewBox: "0 0 48 24", width: 48, height: 24, "aria-hidden": "true", class: "fxglyph" });
      svgEl("path", { d: GLYPH[d.type] ?? DEFAULT_GLYPH }, g);
      b.append(g, el("b", "", d.label), el("span", "", ABOUT[d.type] ?? `${d.params.length} settings`));
      b.dataset.type = d.type;
      if (x?.type === d.type) { b.disabled = true; b.classList.add("cur"); b.title = `${d.label} is in this slot now`; }
      picks.append(b);
    }
    picks.addEventListener("keydown", (e) => {
      const all = [...picks.querySelectorAll(".fxpick:not(:disabled)")], i = all.indexOf(document.activeElement);
      const d = { ArrowRight: 1, ArrowDown: 1, ArrowLeft: -1, ArrowUp: -1, Home: -Infinity, End: Infinity }[e.key];
      if (i < 0 || d === undefined) return;
      e.preventDefault();
      all[d === -Infinity ? 0 : d === Infinity ? all.length - 1 : (i + d + all.length) % all.length].focus();
    });
    box.append(picks);
    this.body.append(box);
  }

  async #choose(type, picks) {
    const { t, id, slot } = this.sel;
    // busy, not disabled: the key focus stays where it is
    picks.classList.add("busy");
    picks.setAttribute("aria-busy", "true");
    const ok = await this.app.run("insert_set", { strip: t, id, slot, type }, "Insert");
    if (!picks.isConnected) return;
    picks.classList.remove("busy");
    picks.removeAttribute("aria-busy");
    if (!ok) return;
    if (this.sel.t === t && this.sel.id === id && this.sel.slot === slot) this.choosing = false;
    this.refresh();
  }

  async #remove() {
    const { t, id, slot } = this.sel, x = this.app.store.insert(t, id, slot);
    if (!x) return;
    const label = this.app.store.fx.get(x.type)?.label ?? x.type;
    if (!(await confirmBox(`Remove ${label}?`, `${this.app.store.stripName({ t, id })}, insert ${slot + 1}: the effect and its settings go.`, "Remove"))) return;
    if (await this.app.run("insert_set", { strip: t, id, slot, type: "" }, "Remove effect")) this.#focusInside();
  }

  // ---- the parts of a view

  key(p) { return fxKey(this.sel.t, this.sel.id, this.sel.slot, this.type, p.index); }
  value(p) { const v = p && this.app.store.value(this.key(p)); return v === undefined ? p?.def : v; }
  on(p) { return !p || this.value(p) >= 0.5; }
  set(p, v) { this.app.controls.set(this.key(p), snap(p, v), null); }
  #label(p) { return `${this.app.store.stripName(this.sel)} ${this.desc.label} ${p.label}`; }

  // A panel knob: name (click = its default), arc, value (click to type one).
  knob(p, label = shortLabel(p.label)) {
    const { controls } = this.app, key = this.key(p), s = fxSpec(p), k = controls.knob(key, this.#label(p), s);
    const box = el("div", "kn"), name = btn("klabel", label, () => this.set(p, p.def), `${p.label}: click for ${fmtValue(p, p.def)}`), value = btn("kvalue", "");
    this.parts.push(k.view);
    value.title = "Click to type a value";
    value.setAttribute("aria-label", `${p.label}: type a value`);
    const view = controls.bind(key, null, { plain: true, show: (v) => setText(value, fmtValue(p, v)) });
    this.parts.push(view);
    value.addEventListener("click", () => {
      const input = el("input", "kinput");
      input.value = p.kind === "log" ? String(+Number(this.value(p)).toPrecision(4)) : fmtValue(p, this.value(p)).replace(/\s*[^\d.:−-]*$/, "");
      input.setAttribute("aria-label", p.label);
      input.autocomplete = "off";
      input.spellcheck = false;
      value.hidden = true;
      value.after(input);
      input.focus();
      input.select();
      let done = false;
      const finish = (apply) => {
        if (done) return;
        done = true;
        const v = s.parse(input.value);
        input.remove();
        value.hidden = false;
        if (apply && !Number.isNaN(v)) this.set(p, v);
        value.focus({ preventScroll: true });
      };
      input.addEventListener("keydown", (e) => { e.stopPropagation(); if (e.key === "Enter") finish(true); else if (e.key === "Escape") finish(false); });
      input.addEventListener("blur", () => finish(true));
    });
    box.append(name, k.node, value);
    box.dataset.param = p.id;
    return box;
  }

  // An on / off button.
  tg(p, text = "ON") {
    const t = this.app.controls.toggle(this.key(p), "tg", text, `${p.label}: on / off`);
    this.parts.push(t.view);
    t.node.dataset.param = p.id;
    t.node.setAttribute("aria-label", p.label);
    return t.node;
  }

  // One of a few choices, side by side.
  seg(p, names = p.options) {
    const seg = el("div", "seg"), lo = Math.ceil(p.min);
    seg.setAttribute("role", "group");
    seg.setAttribute("aria-label", p.label);
    seg.dataset.param = p.id;
    const buttons = names.map((n, i) => btn("", n, () => this.set(p, lo + i), `${p.label}: ${p.options[i] ?? n}`));
    seg.append(...buttons);
    const view = this.app.controls.bind(this.key(p), null, { plain: true, show: (v) => buttons.forEach((b, i) => { b.classList.toggle("sel", i === Math.round(v) - lo); b.setAttribute("aria-pressed", i === Math.round(v) - lo); }) });
    this.parts.push(view);
    return seg;
  }

  labelled(label, control, p) {
    const box = el("div", "ctl"), name = p ? btn("klabel", label, () => this.set(p, p.def), `${p.label}: click for ${fmtValue(p, p.def)}`) : el("div", "klabel", label);
    box.append(name, control);
    return box;
  }

  // Whatever suits the parameter.
  ctl(p, label = shortLabel(p.label)) {
    if (!p) return null;
    if (p.kind === "bool") return this.labelled(label, this.tg(p), p);
    if (p.kind === "enum" && p.options.length > 1 && p.options.length <= 4 && p.options.join("").length <= 26) return this.labelled(label, this.seg(p), p);
    return this.knob(p, label);
  }

  dim(node, off) { if (node) this.dims.push([node, off]); return node; }

  // The parameters a view did not place, as plain controls: nothing is out of reach.
  rest(desc, used, title = "More") {
    const left = desc.params.filter((p) => !used.has(p));
    return left.length ? card(title, knobs(...left.map((p) => this.ctl(p)))) : null;
  }

  // The external side-chain of a compressor on a bus or the master: a switch (its detector listens
  // to a track instead of to the slot's own input) and the track.  Picking a track switches it on;
  // the switch off keeps the track for next time.  What the daemon has is shown after each `state`.
  sideChain() {
    const { app } = this, { t, id, slot } = this.sel, who = `${app.store.stripName(this.sel)} insert ${slot + 1}`;
    const sw = btn("tg sc", "EXTERNAL", () => send({ on: !cur().on }), "");
    const pick = el("select", "vsel scsrc"), hint = el("div", "info schint");
    pick.setAttribute("aria-label", `${who}: side-chain source`);
    pick.title = "The track the detector listens to, after its own inserts and before its fader: it is not heard through here";
    sw.setAttribute("aria-label", `${who}: external side-chain`);
    const cur = () => sideChainOf(app.store.insert(t, id, slot));
    let busy = false, list = "";
    const send = async (change) => {
      if (busy) return;
      busy = true;
      const now = cur(), on = change.on ?? now.on, track = change.track ?? now.track;
      await app.run("insert_sidechain", { strip: t, id, slot, on, track }, "Side-chain");
      busy = false;
      show(app.store.insert(t, id, slot));
    };
    pick.addEventListener("change", () => { const track = Number(pick.value); send({ track, on: track ? true : cur().on }); });
    const show = (x) => {
      if (!x || !sw.isConnected) return;
      const k = sideChainOf(x), tracks = app.store.state?.tracks ?? [], gone = k.track && !tracks.some((tr) => tr.id === k.track);
      const sig = `${tracks.map((tr) => `${tr.id}=${tr.name}`).join("|")}|${gone ? k.track : ""}`;
      if (sig !== list) {
        list = sig;
        const opts = [new Option("Choose a track…", "0"), ...tracks.map((tr) => new Option(tr.name, String(tr.id)))];
        if (gone) opts.push(new Option("A removed track", String(k.track)));
        pick.replaceChildren(...opts);
      }
      if (pick.value !== String(k.track)) pick.value = String(k.track);
      sw.classList.toggle("on", k.on);
      setAttr(sw, "aria-pressed", k.on);
      setText(sw, k.on ? "EXTERNAL" : "SELF");
      setTitle(sw, k.on ? "The detector listens to the track below: click to let it listen to its own input" : "The detector listens to its own input: click to key it by the track below");
      setText(hint, !k.on ? "Off: compresses by its own input." : !k.track ? "Choose the track that keys it." : gone ? "Its track was removed: it hears silence and does not compress." : `Ducks by ${keyName(app.store, k.track)}: heard only by the detector, before its fader.`);
      hint.classList.toggle("warn", k.on && (!k.track || gone));
    };
    this.updaters.push(show);
    const box = card("Side-chain", this.labelled("Key", sw), this.labelled("Source", pick), hint);
    box.classList.add("sccard");
    queueMicrotask(() => show(app.store.insert(t, id, slot)));
    return box;
  }

  // A graph that fills its box and is drawn again when the box or a value changes.
  chart(cls, title, draw, { live = false } = {}) {
    const box = el("div", `chart ${cls}`), svg = svgEl("svg", {}, box), readout = el("div", "readout");
    if (title) box.append(el("div", "ctitle", title));
    box.append(readout);
    const ch = { box, svg, readout, w: 0, h: 0, live };
    ch.render = () => {
      if (!ch.w || !ch.h) return;
      svg.replaceChildren();
      draw(ch);
    };
    const ro = new ResizeObserver(() => {
      const w = box.clientWidth, h = box.clientHeight;
      if (w === ch.w && h === ch.h) return;
      ch.w = w;
      ch.h = h;
      svg.setAttribute("width", w);
      svg.setAttribute("height", h);
      svg.setAttribute("viewBox", `0 0 ${w} ${h}`);
      ch.render();
    });
    ro.observe(box);
    this.observers.push(ro);
    this.charts.push(ch);
    return ch;
  }

  // ---- drawing, once a frame at most

  tick(now) {
    if (!this.isOpen || this.root.offsetParent === null) return;
    const sig = this.keys?.map((k) => this.app.store.value(k)).join(",") ?? "";
    if (sig !== this.sig) {
      this.sig = sig;
      for (const ch of this.charts) ch.render();
      for (const [node, off] of this.dims) node.classList.toggle("off", !!off());
    } else if (this.hist.dirty || (now - this.hist.last > NO_FRAMES_MS && this.hist.drawn !== this.hist.last)) {
      this.hist.dirty = false;
      this.hist.drawn = this.hist.last;
      for (const ch of this.charts) if (ch.live) ch.render();
    }
  }

  // ---- the strip's levels over the last ten seconds: what the meter frames say, nothing else

  #resetHistory() { const h = this.hist; h.in.fill(-120); h.out.fill(-120); h.n = 0; h.at = 0; h.dirty = true; }

  frame(f) {
    if (!this.isOpen) return;
    const { t, id } = this.sel, { tracks, buses } = this.app.mixer.order;
    let at, input = false;
    if (t === "track") { const i = tracks.findIndex((s) => s.id === id); if (i < 0) return; at = 4 * i; input = true; }
    else if (t === "bus") { const i = buses.findIndex((s) => s.id === id); if (i < 0) return; at = 4 * f.nTracks + 2 * i; }
    else at = 4 * f.nTracks + 2 * f.nBuses;
    const db = (a, b) => { const v = Math.max(a, b); return a === SILENT && b === SILENT ? -120 : v === SILENT ? -120 : v / 100; };
    const h = this.hist, L = f.levels;
    h.in[h.at] = input ? db(L[at], L[at + 1]) : -120;
    h.out[h.at] = input ? db(L[at + 2], L[at + 3]) : db(L[at], L[at + 1]);
    h.at = (h.at + 1) % HISTORY;
    h.n = Math.min(HISTORY, h.n + 1);
    h.dirty = true;
    h.last = performance.now();
  }

  // Level history of the strip: its input (tracks: before the inserts) and output (after the fader).
  levels(title = "Strip level, last 10 s") {
    const track = this.sel.t === "track";
    const ch = this.chart("grow", title, (c) => {
      const L = 30, R = 8, T = 22, B = 8, lo = -48, hi = 3, h = this.hist;
      const y = (d) => T + ((hi - clamp(d, lo, hi)) / (hi - lo)) * (c.h - T - B);
      for (const d of [0, -12, -24, -36]) {
        svgEl("line", { class: d === 0 ? "gl0" : "gl", x1: L, x2: c.w - R, y1: y(d), y2: y(d) }, c.svg);
        svgEl("text", { class: "ax", x: L - 4, y: y(d) + 3, "text-anchor": "end" }, c.svg).textContent = minus(String(d));
      }
      const x = (i) => L + ((i + HISTORY - h.n) / (HISTORY - 1)) * (c.w - L - R), at = (arr, i) => arr[(h.at - h.n + i + HISTORY) % HISTORY];
      if (h.n > 1) {
        const line = (arr) => Array.from({ length: h.n }, (_, i) => [x(i), y(at(arr, i))]);
        const out = line(h.out);
        svgEl("path", { d: `${path(out)}L${x(h.n - 1)} ${c.h - B}L${x(0)} ${c.h - B}Z`, class: "hfill" }, c.svg);
        if (track) svgEl("path", { d: path(line(h.in)), class: "hin" }, c.svg);
        svgEl("path", { d: path(out), class: "hout" }, c.svg);
      }
      const stale = performance.now() - h.last > NO_FRAMES_MS;
      c.readout.textContent = !h.n || stale ? "no meter frames" : `${track ? `in ${dbText(at(h.in, h.n - 1))}  ` : ""}out ${dbText(at(h.out, h.n - 1))} dB`;
    }, { live: true });
    ch.box.title = track ? "Track input (before the inserts) and output (after the fader), from the daemon's meters" : "Output (after the fader), from the daemon's meters";
    return ch;
  }
}

// ---- small builders

function card(title, ...children) {
  const c = el("div", "card");
  if (title !== null) { const h = el("h5"); if (typeof title === "string") h.append(title); else h.append(...title.filter(Boolean)); c.append(h); }
  c.append(...children.filter(Boolean));
  return c;
}
const knobs = (...nodes) => { const k = el("div", "knobs"); k.append(...nodes.filter(Boolean)); return k; };
const col = (cls, ...nodes) => { const c = el("div", `dcol ${cls}`); c.append(...nodes.filter(Boolean)); return c; };
function legend(items) {
  const box = el("div", "legend");
  for (const [cls, text] of items) { const it = el("span"), sw = el("i", cls); it.append(sw, text); box.append(it); }
  return box;
}

// What the lines of the level history are.
const levelKeys = (ed) => [...(ed.sel.t === "track" ? [["hin", "In: before the inserts"]] : []), ["lin", "Out: after the fader"]];

// Frequency grid (10 Hz .. 20 kHz) and dB grid.
function freqGrid(ch, L, R, T, B, dbs, y) {
  for (const f of [20, 50, 100, 200, 500, 1000, 2000, 5000, 10000]) {
    const x = fX(ch, f, L, R);
    svgEl("line", { class: "gl", x1: x, x2: x, y1: T, y2: ch.h - B }, ch.svg);
    svgEl("text", { class: "ax", x, y: ch.h - 5, "text-anchor": "middle" }, ch.svg).textContent = f >= 1000 ? `${f / 1000}k` : f;
  }
  for (const d of dbs) {
    svgEl("line", { class: d === 0 ? "gl0" : "gl", x1: L, x2: ch.w - R, y1: y(d), y2: y(d) }, ch.svg);
    svgEl("text", { class: "ax", x: L - 4, y: y(d) + 3, "text-anchor": "end" }, ch.svg).textContent = minus(String(d));
  }
}

// Transfer curve: input level -> output level, the 1:1 line dashed, the threshold marked.
function transferDraw(ch, out, { thr = null, ceiling = null, wet = null } = {}) {
  const L = 30, R = 10, T = 22, B = 18, lo = -60, hi = 6, side = Math.max(10, Math.min(ch.w - L - R, ch.h - T - B));
  const x = (d) => L + ((d - lo) / (hi - lo)) * side, y = (d) => T + ((hi - clamp(d, lo, hi)) / (hi - lo)) * side;
  for (const d of [0, -12, -24, -36, -48]) {
    svgEl("line", { class: d === 0 ? "gl0" : "gl", x1: x(lo), x2: x(hi), y1: y(d), y2: y(d) }, ch.svg);
    svgEl("line", { class: d === 0 ? "gl0" : "gl", x1: x(d), x2: x(d), y1: y(lo), y2: y(hi) }, ch.svg);
    svgEl("text", { class: "ax", x: L - 4, y: y(d) + 3, "text-anchor": "end" }, ch.svg).textContent = minus(String(d));
    svgEl("text", { class: "ax", x: x(d), y: y(lo) + 12, "text-anchor": "middle" }, ch.svg).textContent = minus(String(d));
  }
  svgEl("line", { x1: x(lo), y1: y(lo), x2: x(hi), y2: y(hi), class: "unity" }, ch.svg);
  if (thr !== null) svgEl("line", { x1: x(thr), x2: x(thr), y1: y(lo), y2: y(hi), class: "mark" }, ch.svg);
  if (ceiling !== null) svgEl("line", { x1: x(lo), x2: x(hi), y1: y(ceiling), y2: y(ceiling), class: "ceil" }, ch.svg);
  const pts = (f) => { const p = []; for (let d = lo; d <= hi; d += 0.5) p.push([x(d), y(f(d))]); return p; };
  if (wet) svgEl("path", { d: path(pts(wet)), class: "cv2" }, ch.svg);
  svgEl("path", { d: path(pts(out)), class: "cv" }, ch.svg);
}

// Gain reduction of a burst over time, from attack / release (s).
function envelopeDraw(ch, att, rel, label, slow = null) {
  const L = 8, R = 8, T = 24, B = 16, total = 1.6, burst = 0.4, depth = 10;
  const x = (t) => L + (t / total) * (ch.w - L - R), y = (gr) => T + (gr / (depth * 1.1)) * (ch.h - T - B);
  svgEl("line", { class: "gl0", x1: L, x2: ch.w - R, y1: y(0), y2: y(0) }, ch.svg);
  svgEl("rect", { x: x(0.05), y: ch.h - 10, width: x(0.05 + burst) - x(0.05), height: 3, rx: 1.5, class: "burst" }, ch.svg);
  svgEl("text", { class: "ax", x: x(0.05 + burst) + 6, y: ch.h - 5 }, ch.svg).textContent = "signal over the threshold";
  svgEl("text", { class: "ax", x: ch.w - R, y: ch.h - 4, "text-anchor": "end" }, ch.svg).textContent = `${total} s`;
  if (Number.isFinite(att) && Number.isFinite(rel)) {
    const pts = envelope(att, rel, { total, burst, depth, slow }).map(([t, g]) => [x(t), y(g)]);
    svgEl("path", { d: `${path(pts)}L${x(total)} ${y(0)}L${x(0)} ${y(0)}Z`, class: "cvfill" }, ch.svg);
    svgEl("path", { d: path(pts), class: "cv thin" }, ch.svg);
  }
  ch.readout.textContent = label;
}

// ---- the views of the effects

// Filter: the response with a point per cut to drag (left / right = frequency, up / down or the
// wheel = resonance, double-click = that cut on / off), and the two cuts' settings.
function viewFilter(ed, desc) {
  const r = roles(desc, ROLES.filter), names = { lc: "Low cut", hc: "High cut" };
  const cuts = ["lc", "hc"].filter((c) => r[`${c}_f`]);
  if (!cuts.length) return viewGeneric(ed, desc);
  const fs = () => ed.app.store.state?.engine.sample_rate || 48000;
  const q = (c, k) => r[`${c}_${k}`];
  const qOf = (c) => (q(c, "q") ? ed.value(q(c, "q")) : Math.SQRT1_2);
  const active = (c) => ed.on(r.on) && ed.on(q(c, "on"));
  const curve = (c, f) => cutDb(c, ed.value(q(c, "f")), slopeOf(q(c, "slope"), ed.value(q(c, "slope"))), qOf(c), f, fs());
  let selCut = cuts[0], drag = null, hover = null;
  const L = 32, R = 10, T = 22, B = 18, LO = -36, HI = 24;
  const graph = ed.chart("grow", "Response", (ch) => {
    const y = (d) => T + ((HI - clamp(d, LO, HI)) / (HI - LO)) * (ch.h - T - B);
    freqGrid(ch, L, R, T, B, [18, 12, 6, 0, -12, -24], y);
    const on = ed.on(r.on), pts = [];
    for (let x = L; x <= ch.w - R; x += 2) { const f = xF(ch, x, L, R); pts.push([x, y(cuts.reduce((d, c) => (active(c) ? d + curve(c, f) : d), 0))]); }
    svgEl("path", { d: `${path(pts)}L${ch.w - R} ${ch.h - B}L${L} ${ch.h - B}Z`, class: on ? "cvfill" : "cvfill dim" }, ch.svg);
    svgEl("path", { d: path(pts), class: on ? "cv" : "cv off" }, ch.svg);
    ch.dots = {};
    for (const c of cuts) {
      const f = ed.value(q(c, "f")), x = fX(ch, f, L, R), yy = y(curve(c, f)), act = active(c);
      ch.dots[c] = [x, yy];
      if (c === selCut) svgEl("line", { x1: x, x2: x, y1: T, y2: ch.h - B, class: "mark" }, ch.svg);
      svgEl("circle", { cx: x, cy: yy, r: c === selCut ? 8 : 7, class: act ? "dot on" : "dot" }, ch.svg);
      svgEl("text", { x, y: yy + 3.5, "text-anchor": "middle", class: act ? "dotl on" : "dotl" }, ch.svg).textContent = c === "lc" ? "L" : "H";
    }
    if (drag) ch.readout.textContent = `${names[drag.cut]}: ${fText(ed.value(q(drag.cut, "f")))}${q(drag.cut, "q") ? ` · Q ${qOf(drag.cut).toFixed(2)}` : ""}`;
    else if (hover) ch.readout.textContent = `${fText(hover[0])}  ${minus(hover[1].toFixed(1))} dB`;
    else ch.readout.textContent = cuts.map((c) => `${names[c]} ${active(c) ? fText(ed.value(q(c, "f"))) : "off"}`).join(" · ");
  });
  const svg = graph.svg;
  svg.style.touchAction = "none";
  const nearest = (e) => {
    const b = svg.getBoundingClientRect(), mx = e.clientX - b.left, my = e.clientY - b.top;
    let best = null, bd = e.pointerType === "touch" ? 28 : 16;
    for (const c of cuts) { const [x, y] = graph.dots?.[c] ?? [-99, -99], d = Math.hypot(mx - x, my - y); if (d < bd) { bd = d; best = c; } }
    return best;
  };
  const qFromDb = (c, d) => {
    const p = q(c, "q"), f = ed.value(q(c, "f")), base = cutDb(c, f, slopeOf(q(c, "slope"), ed.value(q(c, "slope"))), Math.SQRT1_2, f, fs());
    return clamp(Math.SQRT1_2 * Math.pow(10, (d - base) / 20), p.min, p.max);
  };
  const keysOf = (c) => [q(c, "f"), q(c, "q")].filter(Boolean).map((p) => ed.key(p));
  svg.addEventListener("pointerdown", (e) => {
    if (e.button !== 0) return;
    const cut = nearest(e);
    if (!cut) return;
    e.preventDefault();
    selCut = cut;
    for (const c of cuts) cards[c].classList.toggle("sel", c === selCut);
    try { svg.setPointerCapture(e.pointerId); } catch { /* scripted */ }
    for (const k of keysOf(cut)) ed.app.client.hold(k);
    drag = { cut, id: e.pointerId, x0: e.clientX, y0: e.clientY, f0: ed.value(q(cut, "f")), d0: graph.dots[cut][1] };
    graph.render();
  });
  svg.addEventListener("pointermove", (e) => {
    const b = svg.getBoundingClientRect(), mx = e.clientX - b.left, my = e.clientY - b.top;
    if (!drag) {
      hover = mx > L && mx < graph.w - R && my > T && my < graph.h - B ? [xF(graph, mx, L, R), HI - ((my - T) / (graph.h - T - B)) * (HI - LO)] : null;
      svg.style.cursor = nearest(e) ? "grab" : "crosshair";
      graph.readout.textContent = hover ? `${fText(hover[0])}  ${minus(hover[1].toFixed(1))} dB` : "";
      return;
    }
    if (e.pointerId !== drag.id) return;
    const fine = e.shiftKey ? 0.2 : 1, fp = q(drag.cut, "f");
    ed.set(fp, Number(clamp(xF(graph, fX(graph, drag.f0, L, R) + (e.clientX - drag.x0) * fine, L, R), fp.min, fp.max).toPrecision(3)));
    if (q(drag.cut, "q") && e.clientY !== drag.y0) {
      const yy = drag.d0 + (e.clientY - drag.y0) * fine, d = HI - ((yy - T) / (graph.h - T - B)) * (HI - LO);
      ed.set(q(drag.cut, "q"), Number(qFromDb(drag.cut, d).toPrecision(3)));
    }
  });
  const end = (e) => {
    if (!drag || e.pointerId !== drag.id) return;
    const keys = keysOf(drag.cut);
    drag = null;
    for (const k of keys) ed.app.client.release(k);
    ed.app.controls.changed(keys);
    graph.render();
  };
  for (const t of ["pointerup", "pointercancel", "lostpointercapture"]) svg.addEventListener(t, end);
  svg.addEventListener("pointerleave", () => { hover = null; if (!drag) graph.render(); });
  svg.addEventListener("dblclick", (e) => { const c = nearest(e), p = c && q(c, "on"); if (p) ed.set(p, ed.on(p) ? 0 : 1); });
  svg.addEventListener("wheel", (e) => {
    const c = nearest(e), p = c && q(c, "q");
    if (!p) return;
    e.preventDefault();
    ed.set(p, Number(clamp(ed.value(p) * Math.pow(1.1, e.deltaY < 0 ? 1 : -1), p.min, p.max).toPrecision(3)));
  }, { passive: false });

  const used = new Set(Object.values(r).filter(Boolean)), cards = {};
  for (const c of cuts) {
    const on = q(c, "on"), slope = q(c, "slope");
    const k = card([on ? ed.tg(on, names[c].toUpperCase()) : names[c]],
      slope && ed.labelled("Slope", slope.kind === "enum" ? ed.seg(slope, slope.options.map((o, i, all) => (i < all.length - 1 ? o.replace(/\s*dB\/oct$/i, "") : o))) : ed.knob(slope, "Slope"), slope),
      knobs(ed.knob(q(c, "f"), "Frequency"), q(c, "q") && ed.knob(q(c, "q"), "Resonance")));
    k.addEventListener("pointerdown", () => { selCut = c; for (const d of cuts) cards[d].classList.toggle("sel", d === c); graph.render(); });
    for (const node of k.querySelectorAll(".kn, .ctl")) ed.dim(node, () => !active(c));
    cards[c] = k;
  }
  cards[selCut].classList.add("sel");
  const mob = ed.root.classList.contains("narrow");
  ed.body.append(col("grow", graph.box, el("div", "legend", mob ? "Drag a point: ↔ frequency, ↕ resonance. Double-tap: that cut on / off."
    : "Drag a point: left / right = frequency, up / down or the wheel = resonance (Shift = fine). Double-click a point: that cut on / off.")),
  col("fixed row", ...cuts.map((c) => cards[c]), r.on && card(null, ed.ctl(r.on, "Filter")), ed.rest(desc, used)));
}

// A compressor: glue, compressor, or any effect with a threshold and a ratio.  The static curve
// (with the dry signal mixed in when the mix is below 100 %), the attack / release shape, the strip's real
// levels, then the settings.
function viewComp(ed, desc) {
  const r = roles(desc, ROLES.comp);
  if (!r.thr || !r.ratio) return viewGeneric(ed, desc);
  const ratio = () => numberOf(r.ratio, ed.value(r.ratio)) || 1;
  const mixOf = () => { if (!r.mix) return 1; const m = ed.value(r.mix); return clamp(r.mix.max > 1 ? m / 100 : m, 0, 1); };
  const gr = (d) => compGr(d, ed.value(r.thr), ratio(), r.knee ? ed.value(r.knee) : 6, r.range ? ed.value(r.range) : Infinity);
  const makeup = () => (r.makeup ? ed.value(r.makeup) : 0);
  const curve = ed.chart("sq", "Curve (in → out)", (ch) => {
    const m = mixOf(), on = ed.on(r.on);
    transferDraw(ch, (d) => (on ? blendDb(d, gr(d), makeup(), m) : d), { thr: ed.value(r.thr), wet: m < 1 && on ? (d) => d - gr(d) + makeup() : null });
    ch.readout.textContent = ratioText(r.ratio, ed.value(r.ratio));
  });
  const autoRel = () => (r.auto ? ed.on(r.auto) : r.rel?.kind === "enum" && !Number.isFinite(numberOf(r.rel, ed.value(r.rel))));
  const env = r.att && r.rel ? ed.chart("env extra", "Attack / release", (ch) => {
    const a = secondsOf(r.att, ed.value(r.att)), label = fmtValue(r.att, ed.value(r.att));
    if (autoRel()) envelopeDraw(ch, a, 0.0428, `${label} / auto release`, { att: 0.15, rel: 5.1 });
    else envelopeDraw(ch, a, secondsOf(r.rel, ed.value(r.rel)), `${label} / ${fmtValue(r.rel, ed.value(r.rel))}`);
  }) : null;
  const hist = ed.levels();
  const used = new Set(Object.values(r).filter(Boolean));
  const relKnob = r.rel && ed.ctl(r.rel, "Release");
  if (r.auto) ed.dim(relKnob, () => ed.on(r.auto));
  const main = card("Compressor", r.ratio.kind === "enum" && r.ratio.options.length <= 6 ? ed.labelled("Ratio", ed.seg(r.ratio, r.ratio.options.map((o) => (o.includes(":") ? o : `${o}:1`))), r.ratio) : null,
    knobs(ed.knob(r.thr, "Threshold"), r.ratio.kind === "enum" && r.ratio.options.length <= 6 ? null : ed.knob(r.ratio, "Ratio"), r.att && ed.ctl(r.att, "Attack"), relKnob, r.auto && ed.ctl(r.auto, "Auto release"), r.makeup && ed.knob(r.makeup, "Make-up")));
  const more = [r.mix, r.range, r.knee, r.sc_hp, r.clip, r.on].filter(Boolean);
  const character = more.length ? card("Character", knobs(...more.map((p) => ed.ctl(p, p === r.mix ? (p.id === "wet" ? "Dry / wet" : "Mix") : p === r.sc_hp ? "SC high pass" : shortLabel(p.label))))) : null;
  // a track cannot be keyed (the daemon keys buses and the master only)
  const side = desc.sidechain && ed.sel.t !== "track" ? ed.sideChain() : null;
  ed.body.append(curve.box, col("grow", hist.box, env?.box, legend(levelKeys(ed))),
    col("fixed", main, side, character, ed.rest(desc, used)));
}

// Limiter: its static curve against the ceiling, the release as a shape, the strip's real levels,
// and the settings.
function viewLimiter(ed, desc) {
  const r = roles(desc, ROLES.limiter);
  if (!r.ceil) return viewGeneric(ed, desc);
  const gain = () => (r.gain ? ed.value(r.gain) : 0);
  const curve = ed.chart("sq", "Curve (in → out)", (ch) => {
    const c = ed.value(r.ceil), on = ed.on(r.on);
    transferDraw(ch, (d) => (on ? Math.min(d + gain(), c) : d), { ceiling: on ? c : null });
    ch.readout.textContent = `ceiling ${fmtValue(r.ceil, c)}`;
  });
  const env = r.rel || r.auto ? ed.chart("env extra", "Release", (ch) => {
    if (ed.on(r.auto) && r.auto) envelopeDraw(ch, 0.0005, 0.03, "auto: 30 ms to the slow stage, 1 s to 0", { att: 0.1, rel: 1.0 });
    else envelopeDraw(ch, 0.0005, secondsOf(r.rel, ed.value(r.rel)), `${fmtValue(r.rel, ed.value(r.rel))} release`);
  }) : null;
  const hist = ed.levels();
  const used = new Set(Object.values(r).filter(Boolean)), relKnob = r.rel && ed.knob(r.rel, "Release");
  if (r.auto) ed.dim(relKnob, () => ed.on(r.auto));
  ed.body.append(curve.box, col("grow", hist.box, env?.box, legend([...levelKeys(ed), ["ceil", "Ceiling"]])),
    col("fixed", card(desc.label, knobs(r.gain && ed.knob(r.gain, "Gain"), ed.knob(r.ceil, "Ceiling"), r.la && ed.knob(r.la, "Look-ahead"))),
      relKnob || r.auto ? card("Release", knobs(relKnob, r.auto && ed.labelled("Auto release", ed.tg(r.auto, "AUTO"), r.auto)),
        r.auto ? el("div", "info", "Auto: the release follows the music: fast after a lone peak, held at the average reduction while the limiter works all the time.") : null) : null,
      r.on && card(null, ed.ctl(r.on, "Limiter")), ed.rest(desc, used)));
}

// Multiband: the three bands over frequency (the split points drag left / right, a band drags up /
// down for its gain); a row of settings per band.
function viewMultiband(ed, desc) {
  const r = roles(desc, ROLES.multiband);
  const bands = BANDS.map((b) => { const x = {}; for (const k in ROLES.band) x[k] = findBand(desc, b, ...ROLES.band[k]); return { ...b, p: x }; });
  if (!r.f1 || !r.f2) return viewGeneric(ed, desc);
  const fs = () => ed.app.store.state?.engine.sample_rate || 48000;
  const L = 30, R = 10, T = 22, B = 18, LO = -30, HI = 18, tones = ["band0", "band1", "band2"];
  let drag = null, selBand = 0;
  const graph = ed.chart("grow", "Bands", (ch) => {
    const y = (d) => T + ((HI - clamp(d, LO, HI)) / (HI - LO)) * (ch.h - T - B);
    freqGrid(ch, L, R, T, B, [12, 0, -12, -24], y);
    const f1 = ed.value(r.f1), f2 = ed.value(r.f2), on = ed.on(r.on), out = r.out ? ed.value(r.out) : 0, solo = r.solo ? Math.round(ed.value(r.solo)) : 0;
    bands.forEach((b, i) => {
      const gain = on && ed.on(b.p.on) ? (b.p.gain ? ed.value(b.p.gain) : 0) + out : 0, muted = solo && solo !== i + 1;
      const resp = (f) => (i === 0 ? lr4("hc", f1, f, fs()) : i === 1 ? lr4("lc", f1, f, fs()) + lr4("hc", f2, f, fs()) : lr4("lc", f2, f, fs())) + gain;
      const pts = [];
      for (let x = L; x <= ch.w - R; x += 2) pts.push([x, y(resp(xF(ch, x, L, R)))]);
      svgEl("path", { d: `${path(pts)}L${ch.w - R} ${ch.h - B}L${L} ${ch.h - B}Z`, class: `bfill ${tones[i]}${muted ? " muted" : i === selBand ? " sel" : ""}` }, ch.svg);
      svgEl("path", { d: path(pts), class: `bline ${tones[i]}${muted ? " muted" : i === selBand ? " sel" : ""}` }, ch.svg);
      const fc = i === 0 ? Math.sqrt(10 * f1) : i === 1 ? Math.sqrt(f1 * f2) : Math.sqrt(f2 * 20000);
      svgEl("text", { x: fX(ch, fc, L, R), y: Math.max(T + 10, y(gain) - 8), "text-anchor": "middle", class: "bname" }, ch.svg).textContent = b.name.toUpperCase();
    });
    ch.splits = [f1, f2].map((f) => fX(ch, f, L, R));
    ch.splits.forEach((x, i) => {
      svgEl("line", { x1: x, x2: x, y1: T, y2: ch.h - B, class: drag?.split === i ? "split on" : "split" }, ch.svg);
      svgEl("rect", { x: x - 5, y: T - 2, width: 10, height: 14, rx: 2, class: "grip" }, ch.svg);
    });
    ch.readout.textContent = `${fText(f1)} · ${fText(f2)}`;
  });
  const svg = graph.svg;
  svg.style.touchAction = "none";
  const bandAt = (mx) => { const f = xF(graph, mx, L, R); return f < ed.value(r.f1) ? 0 : f < ed.value(r.f2) ? 1 : 2; };
  const near = (e, mx) => graph.splits?.findIndex((x) => Math.abs(x - mx) < (e.pointerType === "touch" ? 14 : 7)) ?? -1;
  const keyOf = (d) => ed.key(d.split !== undefined ? (d.split ? r.f2 : r.f1) : bands[d.band].p.gain);
  svg.addEventListener("pointerdown", (e) => {
    if (e.button !== 0) return;
    const b = svg.getBoundingClientRect(), mx = e.clientX - b.left, s = near(e, mx);
    if (s < 0) { selBand = bandAt(mx); select(); }
    const d = s >= 0 ? { split: s, x0: e.clientX, f0: ed.value(s ? r.f2 : r.f1) } : bands[selBand].p.gain ? { band: selBand, y0: e.clientY, g0: ed.value(bands[selBand].p.gain) } : null;
    graph.render();
    if (!d) return;
    e.preventDefault();
    try { svg.setPointerCapture(e.pointerId); } catch { /* scripted */ }
    drag = { ...d, id: e.pointerId };
    ed.app.client.hold(keyOf(drag));
  });
  svg.addEventListener("pointermove", (e) => {
    const b = svg.getBoundingClientRect(), mx = e.clientX - b.left;
    if (!drag) { svg.style.cursor = near(e, mx) >= 0 ? "ew-resize" : "ns-resize"; return; }
    if (e.pointerId !== drag.id) return;
    const fine = e.shiftKey ? 0.2 : 1;
    if (drag.split !== undefined) {
      const p = drag.split ? r.f2 : r.f1;
      ed.set(p, Number(clamp(xF(graph, fX(graph, drag.f0, L, R) + (e.clientX - drag.x0) * fine, L, R), p.min, p.max).toPrecision(3)));
    } else {
      const p = bands[drag.band].p.gain, perDb = (graph.h - T - B) / (HI - LO);
      ed.set(p, drag.g0 - ((e.clientY - drag.y0) * fine) / perDb);
    }
  });
  const end = (e) => {
    if (!drag || e.pointerId !== drag.id) return;
    const k = keyOf(drag);
    drag = null;
    ed.app.client.release(k);
    ed.app.controls.changed([k]);
    graph.render();
  };
  for (const t of ["pointerup", "pointercancel", "lostpointercapture"]) svg.addEventListener(t, end);

  const used = new Set([...Object.values(r), ...bands.flatMap((b) => Object.values(b.p))].filter(Boolean));
  const common = card(null, knobs(r.sc && ed.ctl(r.sc, "Sidechain"), r.sc_gain && ed.knob(r.sc_gain, "SC gain"), r.mode && ed.ctl(r.mode, "Detector"), r.knee && ed.ctl(r.knee, "Knee"),
    ed.knob(r.f1, "Low / mid"), ed.knob(r.f2, "Mid / high"), r.amount && ed.knob(r.amount, "Amount"), r.out && ed.knob(r.out, "Output"), r.solo && ed.ctl(r.solo, "Solo"), r.on && ed.ctl(r.on, "Multiband")));
  const rows = bands.map((b, i) => {
    const row = el("div", "bandrow"), nm = el("div", "bname");
    nm.append(b.p.on ? ed.tg(b.p.on, b.name.toUpperCase()) : el("b", "", b.name.toUpperCase()));
    row.append(nm, ...["thr", "ratio", "att", "rel", "gain"].map((k) => b.p[k] && ed.dim(ed.knob(b.p[k], { thr: "Threshold", ratio: "Ratio", att: "Attack", rel: "Release", gain: "Gain" }[k]), () => !ed.on(r.on) || !ed.on(b.p.on))).filter(Boolean));
    row.addEventListener("pointerdown", () => { selBand = i; select(); graph.render(); });
    return row;
  });
  const select = () => rows.forEach((row, i) => row.classList.toggle("sel", i === selBand));
  select();
  ed.body.append(col("grow", graph.box, common), col("fixed bands", ...rows, ed.rest(desc, used)));
}

// Anything else: its settings as knobs, switches and choices, grouped by the start of their ids.
function viewGeneric(ed, desc) {
  const groups = new Map();
  for (const p of desc.params) {
    const pre = /^([a-z0-9]+)_/i.exec(p.id)?.[1] ?? "", n = desc.params.filter((x) => x.id.startsWith(`${pre}_`)).length;
    const g = pre && n > 1 ? pre : "";
    if (!groups.has(g)) groups.set(g, []);
    groups.get(g).push(p);
  }
  const box = col("grow scroll");
  if (!desc.params.length) box.append(el("div", "pempty", `${desc.label} has no settings.`));
  for (const [g, list] of groups) box.append(card(g ? g.toUpperCase() : desc.params.length > list.length ? "Settings" : null, knobs(...list.map((p) => ed.ctl(p)))));
  ed.body.append(box);
}

const VIEWS = { filter: viewFilter, glue: viewComp, compressor: viewComp, limiter: viewLimiter, multiband: viewMultiband };
