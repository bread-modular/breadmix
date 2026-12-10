// The insert chains on the mixer strips, and the editor at the bottom of the mixer
// view for the slot that was clicked.  An empty slot offers the effects of `hello.fx`; a full one
// shows its graphs and controls, and can be bypassed, replaced or removed.  The look is the effect
// panel of the 32bit Master page (docs/UI_STYLE.md, section 9).
//
// Every value is a key of the store (protocol.js fxKey), so the controls are the shared ones
// (controls.js): a knob being turned is not pulled away by a `state`, the wire gets at most a value
// every 30 ms, and two pages stay in step. Static curves show settings; only the selected
// insert telemetry can drive the live histories, working point and gain-reduction readout.

import { fmtValue, ratioText, shortLabel, snap } from "./fx.js";
import { builtInFxUi } from "./fx-ui-registry.js";
import { clamp } from "./levels.js";
import { fxKey } from "./protocol.js";
import { $, btn, confirmBox, el, setText, setTitle } from "./ui.js";

const HISTORY_MS = 10000;
const NO_FRAMES_MS = 250;
const MIN_EDITOR_PX = 235;

const SVG = "http://www.w3.org/2000/svg";
function svgEl(tag, attrs, parent) {
  const n = document.createElementNS(SVG, tag);
  for (const k in attrs) n.setAttribute(k, attrs[k]);
  parent?.append(n);
  return n;
}
const stripKey = (t, id) => `${t}:${t === "master" ? 0 : id}`;
// The side-chain of a slot in `state`: { on, track } (missing: off, none).
const sideChainOf = (x) => ({ on: x?.sidechain?.on === true, track: Number.isInteger(x?.sidechain?.track) ? x.sidechain.track : 0 });
const keyName = (store, id) => (id ? store.track(id)?.name ?? "a removed track" : "no track");
// A state arrives up to 30 times a second while a knob turns: the DOM only where something differs.
const setAttr = (n, a, v) => { v = String(v); if (n.getAttribute(a) !== v) n.setAttribute(a, v); };

// ---- the slots of one strip

// Slot numbers belong to the session. Hiding a hole must not renumber the chain.
function insertPositions(store, t, id) {
  const used = [], limit = store.limits.inserts;
  let hole = -1;
  for (let i = 0; i < limit; i++) {
    if (store.insert(t, id, i)) used.push(i);
    else if (hole < 0) hole = i;
  }
  const end = (used.at(-1) ?? -1) + 1;
  // Append by default; at the end of the address range reuse an earlier hole.
  return { used, add: end < limit ? end : hole };
}

class StripSlots {
  constructor(fx, strip) {
    this.fx = fx;
    this.strip = strip;
    this.slots = new Map();
    this.node = el("div", "sec inserts");
    this.list = el("div", "slots");
    this.used = el("div", "fxused");
    this.add = this.makeSlot(() => this.next);
    setText(this.add.name, "+");
    this.list.setAttribute("role", "group");
    this.list.setAttribute("aria-label", "Inserts");
    this.list.append(this.used, this.add.root);
    this.node.append(el("div", "cap", "Inserts"), this.list);
  }

  makeSlot(at) {
    const root = el("div", "fxslot free"), name = el("span", "fxname");
    const open = btn("fxopen", "", (e) => this.fx.open({ t: this.strip.kind, id: this.strip.id, slot: at() }, { focus: e.detail === 0 }));
    open.append(name);
    open.setAttribute("aria-controls", "fxEditor");
    root.append(open);
    return { root, open, name, type: null, pwr: null };
  }

  // Master slotDrag: cross a row centre to change the destination. A tap
  // still edits, and the power button never starts a move.
  bindOrder(s, from) {
    const siblings = () => [...this.used.children];
    const at = (slot) => this.fx.app.store.slotInstance(this.strip.kind, this.strip.id, slot);
    const moveTo = (node, instances) => {
      if (node && node !== s.root) this.fx.app.run("insert_move", {
        strip: this.strip.kind, id: this.strip.id, slot: from, to: Number(node.dataset.slot),
        instance: instances ? instances.get(from) : at(from),
        to_instance: instances ? instances.get(Number(node.dataset.slot)) : at(Number(node.dataset.slot)),
      }, "Move insert");
    };
    s.open.addEventListener("keydown", (e) => {
      if (!e.altKey || !["ArrowUp", "ArrowDown"].includes(e.key)) return;
      e.preventDefault();
      moveTo(e.key === "ArrowUp" ? s.root.previousElementSibling : s.root.nextElementSibling);
    });
    s.open.addEventListener("pointerdown", (e) => {
      if (e.button || !e.isPrimary) return;
      // A finger swipes through long chains; the mouse and keyboard can still reorder them.
      if (e.pointerType === "touch" && this.used.scrollHeight > this.used.clientHeight) return;
      const rows = siblings();
      if (rows.length < 2) return;
      const instances = new Map(rows.map((n) => [Number(n.dataset.slot), at(Number(n.dataset.slot))]));
      const centres = rows.map((n) => { const r = n.getBoundingClientRect(); return r.y + r.height / 2; });
      const i = rows.indexOf(s.root);
      let dest = i, dragging = false;
      s.open.setPointerCapture(e.pointerId);
      const move = (ev) => {
        if (ev.pointerId !== e.pointerId) return;
        const dy = ev.clientY - e.clientY;
        if (!dragging && Math.abs(dy) < 5) return;
        dragging = true;
        s.root.classList.add("dragging");
        s.root.style.transform = `translateY(${dy}px)`;
        dest = centres.filter((y, j) => j !== i && y < centres[i] + dy).length;
        rows.forEach((n, j) => {
          if (j !== i) n.style.transform = j > i && j <= dest ? `translateY(${centres[j-1]-centres[j]}px)`
            : j < i && j >= dest ? `translateY(${centres[j+1]-centres[j]}px)` : "";
        });
      };
      const end = (ev) => {
        if (ev.pointerId !== e.pointerId) return;
        s.open.removeEventListener("pointermove", move);
        for (const t of ["pointerup", "pointercancel", "lostpointercapture"]) s.open.removeEventListener(t, end);
        if (!dragging) return;
        s.root.classList.remove("dragging");
        rows.forEach((n) => { n.style.transform = ""; });
        if (ev.type !== "pointerup") return;
        const swallow = (click) => click.stopImmediatePropagation();
        s.open.addEventListener("click", swallow, true);
        setTimeout(() => s.open.removeEventListener("click", swallow, true), 0);
        moveTo(rows[dest], instances);
      };
      s.open.addEventListener("pointermove", move);
      for (const t of ["pointerup", "pointercancel", "lostpointercapture"]) s.open.addEventListener(t, end);
    });
  }

  get key() { return stripKey(this.strip.kind, this.strip.id); }

  update() {
    const { store, controls } = this.fx.app, { kind, id } = this.strip, who = store.stripName({ t: kind, id });
    const { used, add } = insertPositions(store, kind, id);
    this.next = add;
    this.rows = Math.min(4, used.length) + (add >= 0 ? 1 : 0);
    this.used.hidden = !used.length;
    this.add.root.hidden = add < 0;
    this.add.root.dataset.slot = add;
    const addLabel = `${who}: Add insert at slot ${add + 1}`;
    setTitle(this.add.open, addLabel);
    setAttr(this.add.open, "aria-label", addLabel);
    for (const [i, s] of this.slots) {
      if (!store.insert(kind, id, i)) {
        if (s.pwr) controls.unbind(s.pwr.view);
        const held = s.root.contains(document.activeElement);
        s.root.remove();
        this.slots.delete(i);
        if (held && add >= 0) this.add.open.focus({ preventScroll: true });
      }
    }
    used.forEach((i, row) => {
      let s = this.slots.get(i);
      if (!s) {
        s = this.makeSlot(() => i);
        s.root.dataset.slot = i;
        this.used.insertBefore(s.root, this.used.children[row] ?? null);
        this.slots.set(i, s);
        this.bindOrder(s, i);
      }
      const x = store.insert(kind, id, i), type = x.type, desc = store.fx.get(type);
      if (type !== s.type) {
        if (s.pwr) { controls.unbind(s.pwr.view); s.pwr.node.remove(); s.pwr = null; }
        if (type) {
          s.pwr = controls.toggle(fxKey(kind, id, i, type, "on"), "pwr", "", "On / bypassed");
          s.root.prepend(s.pwr.node);
        }
        s.type = type;
      }
      const label = type ? desc?.label ?? type : "";
      setText(s.name, label);
      s.root.classList.remove("free");
      s.root.classList.toggle("byp", !!x?.bypass);
      s.root.classList.toggle("unknown", !!type && !desc);
      const key = desc?.sidechain ? sideChainOf(x) : null;
      s.root.classList.toggle("keyed", !!key?.on);
      const sum = desc ? this.fx.ui.summary(desc, x.params) : "";
      const keyed = key?.on ? `, keyed by ${keyName(store, key.track)}` : "";
      const help = `${who}, insert ${i + 1}: ${label}${x.bypass ? " (bypassed)" : ""}${keyed}${sum ? `: ${sum}` : ""}. Click to edit; drag or Alt+↑/↓ to reorder`;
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
    const mark = (s, on) => { s.root.classList.toggle("sel", on); setAttr(s.open, "aria-expanded", on); };
    this.slots.forEach((s, i) => mark(s, i === sel));
    mark(this.add, sel >= 0 && sel === this.next);
    this.strip.root.classList.toggle("fxsel", sel >= 0);
  }

  destroy() {
    for (const s of this.slots.values()) if (s.pwr) this.fx.app.controls.unbind(s.pwr.view);
    this.fx.strips.delete(this);
  }
}

// ---- the editor

export class Inserts {
  constructor(app, ui = builtInFxUi) {
    this.ui = ui;
    this.app = app;
    this.root = $("fxEditor");
    this.strips = new Set();
    this.sel = null;                              // { t, id, slot }: the slot shown
    this.isOpen = false;
    this.choosing = false;                        // the list of effects in place of a full slot's controls
    this.built = "";
    this.parts = [];                              // views bound to the store, unbound when the body is built again
    this.gestures = new Set();                     // active custom editor gestures
    this.charts = [];
    this.dims = [];                               // [node, () => off]: controls that do nothing just now
    this.updaters = [];                           // parts that follow every `state` (the side-chain)
    this.observers = [];
    this.sig = "";
    this.gen = 0;                                 // counts hello messages: the effects may be others
    this.history = [];
    this.lastFrame = null;
    this.liveDirty = false;
    this.watchKey = "";
    this.watchSeq = 0;

    this.head = el("div", "dhead fxhead");
    this.back = btn("bbtn ico dback", "", () => this.close(), "Close the insert editor (Esc)");
    this.back.innerHTML = '<svg width="12" height="12" viewBox="0 0 12 12" aria-hidden="true"><path d="M8 1L3 6l5 5"/></svg>';
    this.back.setAttribute("aria-label", "Close the insert editor");
    this.power = el("div", "fxpower");
    this.title = el("h4", "fxtitle");
    this.title.id = "fxName";
    this.title.hidden = true;
    this.acts = el("div", "fxacts");
    this.closer = btn("mini ico fxclose", "", () => this.close(), "Close the insert editor (Esc)");
    this.closer.innerHTML = '<svg width="10" height="10" viewBox="0 0 10 10" aria-hidden="true"><path d="M1.5 1.5l7 7M8.5 1.5l-7 7"/></svg>';
    this.closer.setAttribute("aria-label", "Close the insert editor");
    this.expand = btn("mini ico fxexpand", "", () => {
      this.#setExpanded(!this.expanded);
      this.expand.focus({ preventScroll: true });
    });
    this.expand.setAttribute("aria-controls", this.root.id);
    this.expand.innerHTML = '<svg width="12" height="12" viewBox="0 0 12 12" aria-hidden="true"><path/></svg>';
    this.head.append(this.power, this.title, this.acts, this.expand, this.closer, this.back);
    this.body = el("div", "dbody");
    this.grip = el("div", "fxgrip");
    this.root.append(this.grip, this.head, this.body);
    this.#grip();
    this.#layoutEvents();

    this.root.addEventListener("keydown", (e) => {
      if (e.defaultPrevented || document.querySelector("dialog[open]") || e.target.closest(".popover")) return;
      if (e.key === "Escape") this.escape(e);
      else if (e.key === "Tab" && this.root.dataset.layout === "compact" && !e.ctrlKey && !e.metaKey && !e.altKey) {
        const all = [...this.root.querySelectorAll("button, input, select, [tabindex]")].filter((n) => n.tabIndex >= 0 && !n.disabled && n.getClientRects().length && !n.closest("[hidden], [inert]"));
        if (!all.length) return;
        const i = all.indexOf(document.activeElement), next = all[i < 0 ? 0 : (i + (e.shiftKey ? -1 : 1) + all.length) % all.length];
        e.preventDefault();
        e.stopPropagation();
        next.focus();
      }
    });
  }

  // Give the effect first refusal, then unwind the shell one level at a time.
  escape(e) {
    if (!this.isOpen || e.defaultPrevented || e.isComposing || e.target.isContentEditable ||
        e.target.closest?.("input, select, textarea, dialog, .popover")) return;
    e.preventDefault();
    e.stopPropagation();
    if (e.repeat || this.escapeBody?.()) return;
    if (this.root.dataset.layout === "expanded") {
      this.#setExpanded(false);
      this.expand.focus({ preventScroll: true });
    } else this.close();
  }

  // Keep shell geometry independent of the effect currently mounted in the body.
  #layoutEvents() {
    this.narrow = matchMedia("(max-width: 760px), (max-height: 560px)");
    this.#setExpanded(false);
    this.narrow.addEventListener("change", () => this.#setExpanded(this.expanded));

    // Leaving the mixer closes the insert editor: FX is only accessible in the mixer view.
    const mixer = $("mixer");
    let wasHidden = mixer.hidden;
    new MutationObserver(() => {
      if (wasHidden === mixer.hidden) return;
      wasHidden = mixer.hidden;
      if (mixer.hidden && this.isOpen) this.close();
      else if (this.expanded) this.#setExpanded(false);
    }).observe(mixer, { attributes: true, attributeFilter: ["hidden"] });

    // The overlay is non-modal. Let native Tab reach transport, settings and the drawer
    // instead of letting the app's document shortcut treat it as a view switch.
    $("app").addEventListener("keydown", (e) => {
      if (e.key === "Tab" && this.isOpen && this.root.dataset.layout !== "compact") e.stopPropagation();
    });

    let narrowBody;
    new ResizeObserver(() => {
      if (!this.isOpen) return;
      const next = this.root.clientWidth < 800;
      if (next !== narrowBody) { narrowBody = next; this.refresh(); }
    }).observe(this.root);
  }

  #setExpanded(on) {
    const active = document.activeElement, overlay = this.narrow.matches;
    this.expanded = on;
    this.root.dataset.layout = overlay ? "overlay" : on ? "expanded" : "compact";
    this.grip.hidden = overlay || on;
    this.expand.hidden = this.closer.hidden = overlay;
    this.back.hidden = !overlay;
    const label = on ? "Restore insert editor" : "Expand insert editor";
    this.expand.setAttribute("aria-expanded", String(on));
    this.expand.setAttribute("aria-label", label);
    this.expand.title = on ? `${label} (Esc)` : label;
    this.expand.firstElementChild.firstElementChild.setAttribute("d", on
      ? "M1 4h3V1M8 1v3h3M11 8H8v3M4 11V8H1"
      : "M1 4V1h3M8 1h3v3M11 8v3H8M4 11H1V8");
    if ([this.grip, this.expand, this.closer, this.back].some((n) => n === active && n.hidden)) {
      (overlay ? this.back : this.expand).focus({ preventScroll: true });
    }
  }

  // Maximum compact editor height that leaves the channel strips intact above it.
  #maxHeight() {
    const work = $("work");
    if (!work) return Math.max(MIN_EDITOR_PX, $("main").clientHeight - 160);
    const minMixer = this.app.mixer?.minHeight || 0;
    if (minMixer > 0) return Math.max(MIN_EDITOR_PX, Math.floor(work.clientHeight - 10 - minMixer));
    return Math.max(MIN_EDITOR_PX, work.clientHeight - 300);
  }

  // The editor's upper edge sets its height (kept in this browser); a double-click, the default.
  #grip() {
    const g = this.grip, root = document.documentElement, KEY = "bm-fx-h";
    const put = (px) => {
      if (px === null) { root.style.removeProperty("--fx-h"); localStorage.removeItem(KEY); return; }
      px = Math.round(clamp(px, MIN_EDITOR_PX, this.#maxHeight()));
      root.style.setProperty("--fx-h", `${px}px`);
      localStorage.setItem(KEY, String(px));
    };
    const saved = Number(localStorage.getItem(KEY));
    if (saved > 0) root.style.setProperty("--fx-h", `${Math.max(saved, MIN_EDITOR_PX)}px`);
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
    if (this.app.views?.current === "arrange" || $("mixer")?.hidden) return;
    const same = this.sel && this.sel.t === sel.t && this.sel.id === sel.id && this.sel.slot === sel.slot;
    if (!same) {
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
    // Only the visible mixer can reveal its strip; never scroll a covered view.
    const target = this.sel;
    requestAnimationFrame(() => {
      if (this.isOpen && this.sel === target && this.root.dataset.layout === "compact" && !$("mixer").hidden)
        this.#slotNode()?.scrollIntoView({ block: "nearest", inline: "nearest" });
    });
    if (focus || this.root.dataset.layout === "overlay") this.#focusInside();
  }

  close() {
    if (!this.isOpen) return;
    const inside = this.root.contains(document.activeElement), slot = this.#slotNode();
    this.isOpen = false;
    this.choosing = false;
    this.#watch();
    this.root.hidden = true;
    this.#setExpanded(false);
    document.body.classList.remove("fxed-open");
    this.#clear();
    this.built = "";
    for (const s of this.strips) s.mark();
    this.app.mixer.layout();
    if (inside) {
      const arrange = this.app.views?.current === "arrange";
      if (!arrange) slot?.querySelector(".fxopen")?.focus({ preventScroll: true });
      if (document.activeElement === document.body || this.root.contains(document.activeElement))
        $(arrange ? "viewArrange" : "viewMixer")?.focus({ preventScroll: true });
    }
  }

  #slotNode() {
    if (!this.sel) return null;
    for (const s of this.strips) if (s.key === stripKey(this.sel.t, this.sel.id)) return s.slots.get(this.sel.slot)?.root ?? (!s.add.root.hidden ? s.add.root : null);
    return null;
  }

  #focusInside() {
    const from = document.activeElement, target = this.sel;
    requestAnimationFrame(() => {
      if (!this.isOpen || this.sel !== target || (document.activeElement !== from && document.activeElement !== document.body)) return;
      const first = this.body.querySelector(".fxpick:not(:disabled), .eq-add:not(:disabled), .master-view [role=slider], .fxpage:not([hidden]) [role=slider], .fxpage:not([hidden]) button:not(:disabled)");
      (first || (this.closer.hidden ? this.back : this.closer)).focus({ preventScroll: true });
    });
  }

  // A new `hello`: the effects may be others.
  hello() { this.gen++; this.linkChanged("connecting"); if (this.isOpen) this.refresh(); }

  linkChanged(link) {
    if (link === "synced" || link === "quiet") return;
    this.watchKey = "";
    this.watchSeq = 0;
    this.resetHistory();
  }

  #watch() {
    const { client, store } = this.app;
    if (!client || !["synced", "quiet"].includes(client.link) || store.hello?.insert_meter !== 1) return;
    const { t, id, slot } = this.sel ?? {}, x = this.sel && store.insert(t, id, slot), session = store.state?.session;
    const watch = this.isOpen && !this.choosing && this.ui.telemetry(x?.type) && !x.bypass && store.value(fxKey(t, id, slot, x.type, "on"));
    const key = watch ? JSON.stringify([t, id, slot, x.type, session?.open, session?.dir]) : "";
    if (key === this.watchKey) return;
    this.watchKey = key;
    this.resetHistory();
    this.watchSeq = client.watchInsert(watch ? { strip: t, id, slot } : { strip: null });
  }

  meter(m) {
    if (!this.watchKey || m.seq !== this.watchSeq || !this.isOpen) return;
    const { t, id, slot } = this.sel, { store } = this.app, x = store.insert(t, id, slot);
    if (m.strip !== t || m.id !== id || m.slot !== slot || !x || x.bypass || !store.value(fxKey(t, id, slot, x.type, "on"))) return;
    if (m.active === false) { this.resetHistory(); return; }
    if (m.active !== true || m.type !== x.type || !Number.isSafeInteger(m.frame) || m.frame < 0 ||
        !Number.isInteger(m.rate) || m.rate <= 0 || !Number.isSafeInteger(m.stream) ||
        ![m.input_db, m.output_db].every(Number.isFinite)) return;
    const telemetry = this.ui.telemetry(x.type), data = telemetry?.decode(m);
    if (!data) return;
    const last = this.lastFrame, at = performance.now();
    if (last?.stream === m.stream && last.rate === m.rate && m.frame <= last.frame) return;
    if (last && (at - last.at > NO_FRAMES_MS || last.stream !== m.stream || last.rate !== m.rate)) this.resetHistory();
    const sample = { ...data, at, frame: m.frame, rate: m.rate, stream: m.stream };
    if (telemetry.history) this.recordFrame({ ...sample, ms: 1000 * m.frame / m.rate });
    else { this.lastFrame = sample; this.liveDirty = true; }
  }

  // A new `state` (the strips have updated their slots themselves): the editor.
  update() {
    if (!this.isOpen) return;
    if (!this.app.store.strip(this.sel.t, this.sel.id)) { this.close(); return; }   // the strip was removed
    this.refresh();
  }

  // Rebuild when the selected effect or mode changes.
  refresh() {
    if (!this.isOpen) return;
    const { store } = this.app, { t, id, slot } = this.sel, x = store.insert(t, id, slot), type = x?.type ?? "";
    if (!type) this.choosing = false;
    const sig = `${t}:${id}:${slot}:${type}:${x?.instance}:${this.choosing}:${this.gen}:${this.root.clientWidth < 800}`;
    if (sig !== this.built) { this.built = sig; this.#build(x); }
    this.root.classList.toggle("byp", !!x && this.bypassed());
    this.#watch();
    for (const u of this.updaters) u(x);
  }

  // ---- the body

  #clear() {
    for (const end of this.gestures) end();
    for (const v of this.parts) this.app.controls.unbind(v);
    for (const o of this.observers) o.disconnect();
    this.parts = [];
    this.observers = [];
    this.charts = [];
    this.dims = [];
    this.updaters = [];
    this.keys = [];
    this.escapeBody = null;
    this.sig = "";
  }

  #build(x) {
    const had = this.root.contains(document.activeElement);
    this.#clear();
    this.acts.replaceChildren();
    this.power.replaceChildren();
    this.body.replaceChildren();
    const { store } = this.app, desc = x && store.fx.get(x.type);
    this.desc = desc;
    this.type = x?.type ?? "";
    if (x) {
      const { t, id, slot } = this.sel;
      this.keys = [fxKey(t, id, slot, x.type, "on"), ...(desc?.params ?? []).map((p) => this.key(p))];
      const { controls, store } = this.app, key = this.keys[0];
      const bypass = btn("tg fxpow", "Bypass", () => controls.set(key, store.value(key) ? 0 : 1, null),
        "Bypass this insert without removing it; press again to re-enable processing");
      this.parts.push(controls.bind(key, bypass, {
        lock: (off) => { bypass.disabled = off; },
        show: (on) => { bypass.classList.toggle("on", !on); setAttr(bypass, "aria-pressed", !on); },
      }));
      this.power.append(bypass);
      this.acts.append(
        btn(`mini${this.choosing ? " on" : ""}`, this.choosing ? "Cancel" : "Replace…", () => { this.choosing = !this.choosing; this.refresh(); this.#focusInside(); },
          this.choosing ? "Keep this effect" : "Put another effect in this slot: this one's settings are lost"),
        btn("mini danger", "Remove", () => this.#remove(), "Take the effect out of this slot"));
    }
    this.body.classList.remove("master-view");
    this.body.dataset.type = this.type;
    if (!x || this.choosing) this.#chooser(x);
    else if (!desc) this.body.append(el("div", "pempty", `This breadmixd does not describe the effect "${x.type}" any more. Replace or remove it.`));
    else this.ui.mount(this, desc);
    const name = desc?.label ?? x?.type;
    setText(this.title, name ?? "");
    this.title.hidden = !name;
    if (name && !this.choosing) {
      this.root.setAttribute("aria-labelledby", this.title.id);
      this.root.removeAttribute("aria-label");
    } else {
      this.root.removeAttribute("aria-labelledby");
      this.root.setAttribute("aria-label", name ? `Replace ${name}` : "Choose an effect");
    }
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
      const { about, glyph } = this.ui.info(d);
      const b = btn("fxpick", "", () => { if (!picks.classList.contains("busy")) this.#choose(d.type, picks, x ? x.instance : 0); }, `${d.label}: ${about}`);
      const g = svgEl("svg", { viewBox: "0 0 48 24", width: 48, height: 24, "aria-hidden": "true", class: "fxglyph" });
      svgEl("path", { d: glyph }, g);
      b.append(g, el("b", "", d.label), el("span", "", about));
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

  async #choose(type, picks, instance) {
    const { t, id, slot } = this.sel;
    // busy, not disabled: the key focus stays where it is
    picks.classList.add("busy");
    picks.setAttribute("aria-busy", "true");
    const ok = await this.app.run("insert_set", { strip: t, id, slot, type, instance }, "Insert");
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
    if (await this.app.run("insert_set", { strip: t, id, slot, type: "", instance: x.instance }, "Remove effect")) this.#focusInside();
  }

  // ---- the parts of a view

  key(p) { return fxKey(this.sel.t, this.sel.id, this.sel.slot, this.type, p.index); }
  value(p) { const v = p && this.app.store.value(this.key(p)); return v === undefined ? p?.def : v; }
  on(p) { return !p || this.value(p) >= 0.5; }
  bypassed() { return !this.app.store.value(this.keys?.[0]); }
  set(p, v, gesture) { this.app.controls.set(this.key(p), snap(p, v), null, gesture); }
  // Capture the slot and its occupant at pointerdown, before the first move.
  // A rebuild ends the holds; a same-type replacement also invalidates them.
  beginGesture(...params) {
    const { client, controls, store } = this.app;
    const { t, id, slot } = this.sel;
    const original = store.insert(t, id, slot);
    const keys = new Map(params.map(p => [p.index, this.key(p)]));
    const token = client.newGesture();
    for (const key of keys.values()) client.hold(key, token);
    const end = () => {
      if (!this.gestures.delete(end)) return;
      for (const key of keys.values()) client.release(key, token);
      controls.changed(keys.values());
    };
    this.gestures.add(end);
    return {
      set: (p, v) => {
        const key = keys.get(p.index);
        const current = store.insert(t, id, slot);
        if (key && original && current?.type === original.type && current.instance === original.instance &&
            client.isHolding(key, token)) controls.set(key, snap(p, v), null, token);
      },
      end,
    };
  }

  #label(p) { return `${this.app.store.stripName(this.sel)} ${this.desc.label} ${p.label}`; }

  // A panel knob: name (click = its default), arc, value (click to type one).
  knob(p, label = shortLabel(p.label), format) {
    const { controls } = this.app, key = this.key(p), s = this.ui.control(p, this.type), k = controls.knob(key, this.#label(p), s);
    const box = el("div", "kn"), name = btn("klabel", label, () => this.set(p, p.def), `${p.label}: click for ${s.word}`), value = btn("kvalue", "");
    this.parts.push(k.view);
    value.title = "Click to type a value";
    value.setAttribute("aria-label", `${p.label}: type a value`);
    const view = controls.bind(key, null, { plain: true, show: (v) => setText(value, format ? format(v) : s.text(v)) });
    this.parts.push(view);
    value.addEventListener("click", () => {
      const input = el("input", "kinput");
      const v = this.value(p);
      input.value = s.input(v);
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

  labelled(label, control, p) {
    const box = el("div", "ctl"), name = p ? btn("klabel", label, () => this.set(p, p.def), `${p.label}: click for ${fmtValue(p, p.def)}`) : el("div", "klabel", label);
    box.append(name, control);
    return box;
  }

  // Whatever suits the parameter.
  ctl(p, label = shortLabel(p.label)) {
    if (!p) return null;
    if (p.kind === "bool") return this.labelled(label, this.tg(p), p);
    if (p.kind === "enum" && p.options.length) {
      const select = el("select", "vsel fxenum");
      select.dataset.param = p.id;
      select.setAttribute("aria-label", p.label);
      const format = label === "Ratio" ? ratioText : fmtValue, min = Math.ceil(p.min);
      select.append(...p.options.map((_, i) => new Option(format(p, min + i), min + i)));
      select.addEventListener("change", () => this.set(p, Number(select.value)));
      this.parts.push(this.app.controls.bind(this.key(p), select, {
        show: (v) => { select.value = String(v); }, lock: (off) => { select.disabled = off; },
      }));
      return this.labelled(label, select, p);
    }
    return this.knob(p, label);
  }

  dim(node, off) { if (node) this.dims.push([node, off]); return node; }

  // Keep each settings page to one row of at most three controls, even at phone width.
  controlPages(title, parameters) {
    const list = parameters.filter(Boolean).map((item) => Array.isArray(item) ? item : [item]);
    const pages = [];
    for (let i = 0; i < list.length; i += 3) {
      const label = list.length > 3 ? `${title} ${i / 3 + 1}` : title;
      pages.push([label, card(label, knobs(...list.slice(i, i + 3).map(([p, name]) => this.ctl(p, name))))]);
    }
    return pages;
  }


  // Wide/tall panels keep all plots in sight while settings are paged. Compact panels page
  // through the plots and settings in the same navigator; hidden panels cannot receive focus.
  mount(graphs, settings) {
    const stage = el("div", "fxstage"), plots = el("div", "fxplots"), work = el("div", "fxwork"),
      pager = el("div", "fxpager"), select = el("select", "vsel fxpagesel");
    if (graphs.length) { stage.append(plots); plots.dataset.count = graphs.length; }
    stage.append(work);
    this.body.append(stage);
    select.setAttribute("aria-label", "Effect page");
    const prev = btn("mini fxprev", "‹", () => choose(select.selectedIndex - 1));
    const next = btn("mini fxnext", "›", () => choose(select.selectedIndex + 1));
    prev.setAttribute("aria-label", "Previous effect page");
    next.setAttribute("aria-label", "Next effect page");
    pager.append(prev, select, next);
    work.append(pager);
    const makePages = (entries, host) => entries.map(([name, node], i) => {
      const panel = el("section", "fxpage");
      panel.setAttribute("aria-label", name);
      panel.dataset.page = name;
      panel.append(node);
      host.append(panel);
      return { name, panel, i };
    });
    const views = makePages(graphs, plots), cards = makePages(settings, work);
    let compact, cardIndex = 0, viewIndex = 0, selected = null, options = [];
    const render = () => {
      stage.classList.toggle("compact", compact);
      for (const p of views) p.panel.hidden = compact && selected !== p;
      for (const p of cards) p.panel.hidden = compact ? selected !== p : cardIndex !== p.i;
      plots.hidden = compact && !views.includes(selected);
      work.classList.toggle("charts", compact && views.includes(selected));
      pager.hidden = options.length < 2;
      select.selectedIndex = options.indexOf(selected);
      setAttr(prev, "aria-disabled", select.selectedIndex <= 0);
      setAttr(next, "aria-disabled", select.selectedIndex >= options.length - 1);
    };
    const choose = (index) => {
      if (!options[index]) return;
      selected = options[index];
      if (cards.includes(selected)) cardIndex = selected.i;
      else viewIndex = selected.i;
      render();
    };
    select.addEventListener("change", () => choose(select.selectedIndex));
    const layout = () => {
      stage.classList.toggle("short", this.root.clientHeight < 250);
      const small = this.root.clientWidth < 830 || this.root.clientHeight < 225;
      if (small === compact) return;
      const active = document.activeElement;
      compact = small;
      options = compact ? [...views, ...cards] : cards;
      selected = compact ? (selected ?? views[viewIndex] ?? cards[cardIndex]) : cards[cardIndex];
      select.replaceChildren(...options.map((p) => new Option(p.name)));
      render();
      if (stage.contains(active) && active.closest("[hidden]")) (pager.hidden ? this.closer : select).focus({ preventScroll: true });
    };
    const ro = new ResizeObserver(layout);
    ro.observe(this.root);
    this.observers.push(ro);
    layout();
  }

  // One external key per slot. Picking a source engages it; Off keeps the source.
  sideChain() {
    const { app, sel: { t, id, slot } } = this;
    const instance = app.store.slotInstance(t, id, slot);
    const cur = () => sideChainOf(app.store.insert(t, id, slot));
    const sw = btn("tg sc", "Off", () => send(!cur().on, cur().track));
    const pick = el("select", "scsrc"), face = el("label", "vsel key-face"), name = el("span");
    sw.setAttribute("aria-label", "External sidechain");
    pick.setAttribute("aria-label", "Sidechain source track");
    name.setAttribute("aria-hidden", "true");
    face.append(name, pick);
    let busy = false, list;
    const show = () => {
      const k = cur(), tracks = app.store.state?.tracks ?? [];
      const gone = k.track && !tracks.some((tr) => tr.id === k.track);
      const sig = JSON.stringify([tracks.map(tr => [tr.id, tr.name]), gone || 0]);
      if (sig !== list) {
        list = sig;
        pick.replaceChildren(new Option("Choose a track…", "0"), ...tracks.map(tr => new Option(tr.name, String(tr.id))));
        if (gone) pick.add(new Option("Removed track", String(k.track)));
      }
      pick.value = String(k.track);
      setText(name, pick.selectedOptions[0]?.text ?? "");
      const tap = t === "track" ? "before its inserts and fader" : "after its inserts, before its fader";
      setTitle(face, gone ? "Source removed: the detector hears silence when enabled." :
        !k.track ? "Choose a track to enable sidechaining." : `${name.textContent} — the detector listens ${tap}.`);
      setTitle(sw, k.on ? "Turn off: the detector returns to the effect's own input." :
        "Turn on external sidechaining using the selected track.");
      sw.disabled = busy || (!k.on && (!k.track || !!gone));
      pick.disabled = busy;
      sw.classList.toggle("on", k.on);
      setAttr(sw, "aria-pressed", k.on);
      setText(sw, k.on ? "On" : "Off");
    };
    const send = async (on, track) => {
      if (busy) return;
      busy = true; show();
      try { await app.run("insert_sidechain", { strip: t, id, slot, on, track, instance }, "Sidechain"); }
      finally { busy = false; show(); }
    };
    pick.onchange = () => { const track = Number(pick.value); send(!!track, track); };
    const box = card("Sidechain", sw, face);
    box.classList.add("sccard");
    this.updaters.push(show);
    show();
    return box;
  }

  // A graph that fills its box and is drawn again when the box or a value changes.
  chart(cls, title, draw, { live = false } = {}) {
    const box = el("div", `chart ${cls}`), svg = svgEl("svg", { role: "img", "aria-label": title }, box), readout = el("div", "readout");
    if (title) box.append(el("div", "ctitle", title));
    box.append(readout);
    const ch = { box, svg, readout, w: 0, h: 0, live };
    ch.render = () => {
      if (!ch.w || !ch.h || box.closest("[hidden]")) return;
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
    if (this.lastFrame && now - this.lastFrame.at > NO_FRAMES_MS) this.resetHistory();
    if (sig !== this.sig) {
      this.sig = sig;
      this.#watch();
      this.root.classList.toggle("byp", !!this.type && this.bypassed());
      for (const ch of this.charts) ch.render();
      for (const [node, off] of this.dims) node.classList.toggle("off", !!off());
    } else if (this.liveDirty) {
      this.liveDirty = false;
      for (const ch of this.charts) if (ch.live) ch.render();
    }
  }

  currentFrame() {
    return this.lastFrame && performance.now() - this.lastFrame.at <= NO_FRAMES_MS ? this.lastFrame : null;
  }

  resetHistory() {
    this.history = [];
    this.lastFrame = null;
    this.liveDirty = true;
  }

  // Only called for a validated selected-slot frame; no strip levels or inferred GR.
  recordFrame(sample) {
    this.history.push(sample);
    while (this.history[0].ms < sample.ms - HISTORY_MS || this.history.length > 1200) this.history.shift();
    this.lastFrame = sample;
    this.liveDirty = true;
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
