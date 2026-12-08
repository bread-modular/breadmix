// Faders, knobs, switches and value boxes, and the one place that keeps them in step with
// the store.  A control is bound to a parameter key; several views may show one key.

import { clamp01, fmtDb, fmtPan, minus, parseDb, parsePan } from "./levels.js";
import { CHOICES, keyTarget, paramKey } from "./protocol.js";
import { el, setText, setTitle } from "./ui.js";

const DRAG_PX = { fader: 150, knob: 180 };       // the full range, whatever the control's size
const FINE = 0.2;
const TOUCH_SLOP = 10;
const GLIDE_MS = 45;                             // time constant of a control that is moved from elsewhere
const THUMB = 24;

const SVG = "http://www.w3.org/2000/svg";
function svgEl(tag, attrs, parent) {
  const n = document.createElementNS(SVG, tag);
  for (const k in attrs) n.setAttribute(k, attrs[k]);
  parent?.append(n);
  return n;
}

// What a parameter's range looks like.
export function spec(p, taper) {
  if (p === "trim") {
    const snap = (v) => Math.round(v * 2) / 2;
    return { def: 0, origin: 0.5, norm: (v) => clamp01((v + 24) / 48), denorm: (n) => snap(48 * n - 24),
      text: (v) => fmtDb(v, -Infinity), parse: (s) => snap(parseDb(s, -24, 24)), word: "0.0 dB", step: 0.5 };
  }
  if (p === "pan") {
    return { def: 0, origin: 0.5, norm: (v) => clamp01((v + 1) / 2), denorm: (n) => Math.round((n * 2 - 1) * 100) / 100, text: fmtPan, parse: parsePan, word: "centre", step: 0.02 };
  }
  const off = p === "send" ? "off" : undefined;
  return {
    def: p === "send" ? taper.min : 0, origin: 0, norm: (v) => taper.toPos(v),
    denorm: (n) => { const r = Math.round(taper.toDb(n) * 100) / 100; return r < taper.min + 0.05 ? taper.min : r; },
    text: (v) => fmtDb(v, taper.min, off), parse: (s) => parseDb(s, taper.min, taper.max), word: p === "send" ? "off" : "0.0 dB", step: 0.5,
  };
}

export class Controls {
  constructor(client, store) {
    this.client = client;
    this.store = store;
    this.views = new Map();                      // key -> [view]
    this.dirty = new Set();
    this.gliding = new Set();
  }

  // view: { show(v, n), n?, glide? }  n = normalised value a gliding view shows
  bind(key, node, view) {
    let list = this.views.get(key);
    if (!list) this.views.set(key, list = []);
    list.push(view);
    view.key = key;
    view.node = node;
    if (node && CHOICES.learnable.includes(keyTarget(key).p) && !view.plain) node.dataset.map = key;
    this.#render(view, true);
    return view;
  }

  unbind(view) {
    view.endNudges?.();
    const list = this.views.get(view.key)?.filter((v) => v !== view);
    if (list?.length) this.views.set(view.key, list); else this.views.delete(view.key);
    this.gliding.delete(view);
  }

  // Values changed elsewhere; drawn in the next animation frame.
  changed(keys) { for (const k of keys) this.dirty.add(k); }
  refreshAll() { for (const k of this.views.keys()) this.dirty.add(k); }

  // Called by this page's own controls.
  set(key, v, from, gesture) {
    if (!this.store.canSet(key)) return;
    this.client.set(key, v, gesture ?? null);
    from?.node?.classList.toggle("edited", this.store.isEdited(key));
    for (const view of this.views.get(key) || []) if (view !== from) this.#render(view, true);
  }

  #render(view, atOnce) {
    const v = this.store.value(view.key);
    if (v === undefined) return;
    view.node?.classList.toggle("edited", this.store.isEdited(view.key));
    view.lock?.(!this.store.canSet(view.key));
    if (view.glide && view.norm) {
      const n = view.norm(v);
      view.value?.(v);
      if (atOnce || view.n === undefined) { view.n = n; this.gliding.delete(view); view.show(v, n); }
      else { view.target = n; this.gliding.add(view); }
    } else view.show(v);
  }

  tick(dt) {
    if (this.dirty.size) {
      for (const k of this.dirty) for (const view of this.views.get(k) || []) this.#render(view, false);
      this.dirty.clear();
    }
    if (this.gliding.size) {
      const a = 1 - Math.exp(-dt / GLIDE_MS);
      for (const view of this.gliding) {
        view.n += (view.target - view.n) * a;
        if (Math.abs(view.target - view.n) < 0.0008) { view.n = view.target; this.gliding.delete(view); }
        view.show(null, view.n);
      }
    }
  }

  // ---- mapping tags: "CC7" on everything bound to a MIDI controller

  // Controls carry data-map=key (what learn mode acts on), the thing that shows the badge
  // carries data-tag=key: a caption, or the button itself.
  tag(key) {
    const m = this.store.mapByKey.get(key), learning = this.store.midi.learn && paramKey(this.store.midi.learn) === key;
    const at = CSS.escape(key);
    for (const node of document.querySelectorAll(`[data-map="${at}"]`)) node.classList.toggle("learning", !!learning);
    for (const node of document.querySelectorAll(`[data-tag="${at}"]`)) {
      const help = node.dataset.help || "";
      if (m) { node.dataset.maps = `CC${m.cc}`; node.title = help ? `${help}\n${this.mapText(m)}` : this.mapText(m); }
      else { delete node.dataset.maps; node.title = help; }
    }
  }
  tagAll() { for (const n of document.querySelectorAll("[data-map]")) this.tag(n.dataset.map); }
  mapText(m) { return `MIDI controller ${m.cc}, channel ${m.channel + 1}, ${this.portName(m.port)}`; }
  portName(id) { return id === "" ? "any port" : this.store.devices.midi.find((p) => p.id === id)?.name ?? id; }

  // ---- gestures shared by faders and knobs

  #gestures(node, key, s, view, px, label) {
    const { client, store } = this;
    node.tabIndex = 0;
    node.setAttribute("role", "slider");
    node.setAttribute("aria-label", label);
    node.setAttribute("aria-valuemin", 0);
    node.setAttribute("aria-valuemax", 100);
    const put = (v, gesture) => { if (!store.canSet(key)) return; view.n = s.norm(v); this.gliding.delete(view); view.value(v); view.show(v, view.n); this.set(key, v, view, gesture); };
    const midi = CHOICES.learnable.includes(keyTarget(key).p) ? "; right-click = MIDI" : "";
    let lastTap = -Infinity, tapX = 0, tapY = 0, active = null;

    node.addEventListener("pointerdown", (e) => {
      if (e.button !== 0 || active !== null) return;
      e.preventDefault();
      node.focus({ preventScroll: true });
      try { node.setPointerCapture(e.pointerId); } catch { /* a scripted event has no real pointer */ }
      active = e.pointerId;
      endNudges();
      const gesture = client.hold(key);
      node.classList.add("held");
      const second = e.timeStamp - lastTap < 350 && Math.hypot(e.clientX - tapX, e.clientY - tapY) < 12;
      const { mode } = store;                      // the mix under the hand: the page may change to the other
      let lastY = e.clientY, n = s.norm(store.value(key)), still = e.pointerType !== "mouse", moved = false, v = store.value(key);
      const move = (ev) => {
        if (ev.pointerId !== active || store.mode !== mode || !client.isHolding(key, gesture)) return;
        if (still) { if (Math.abs(ev.clientY - e.clientY) < TOUCH_SLOP) return; still = false; lastY = ev.clientY; }
        if (ev.clientY === lastY) return;
        moved = true;
        n = clamp01(n + ((lastY - ev.clientY) / px) * (ev.shiftKey ? FINE : 1));
        lastY = ev.clientY;
        const next = s.denorm(n);
        if (next !== v) put(v = next, gesture);
      };
      const up = (ev) => {
        if (ev.pointerId !== active) return;
        active = null;
        node.classList.remove("held");
        node.removeEventListener("pointermove", move);
        for (const t of ["pointerup", "pointercancel", "lostpointercapture"]) node.removeEventListener(t, up);
        if (!moved && ev.type !== "pointercancel" && client.isHolding(key, gesture)) {
          if (second) { put(s.def, gesture); lastTap = -Infinity; } else { lastTap = e.timeStamp; tapX = e.clientX; tapY = e.clientY; }
        } else lastTap = -Infinity;
        client.release(key, gesture);
        this.changed([key]);
      };
      node.addEventListener("pointermove", move);
      for (const t of ["pointerup", "pointercancel", "lostpointercapture"]) node.addEventListener(t, up);
    });

    // Wheel bursts time out; a key gesture lasts until that physical key is released.
    const WHEEL_IDLE_MS = 350;
    let wheelTimer = 0, wheelGesture, wheelN = null, wheelAt = 0;
    let pressedKey, keyGesture;
    const endWheel = () => {
      if (!wheelGesture) return;
      clearTimeout(wheelTimer);
      client.release(key, wheelGesture);
      wheelGesture = undefined;
      wheelN = null;
      this.changed([key]);
    };
    const endKey = () => {
      if (!keyGesture) return;
      client.release(key, keyGesture);
      pressedKey = keyGesture = undefined;
      this.changed([key]);
    };
    const endNudges = view.endNudges = () => { endWheel(); endKey(); };
    node.addEventListener("wheel", (e) => {
      const d = e.shiftKey ? e.deltaY || e.deltaX : e.deltaY;                       // browsers turn Shift + wheel sideways
      if (e.ctrlKey || !d || (!e.shiftKey && Math.abs(e.deltaX) > Math.abs(e.deltaY))) return;
      e.preventDefault();
      if (active !== null || keyGesture) return;
      const notches = -d / (e.deltaMode === 1 ? 3 : e.deltaMode === 2 ? 1 : 100);
      // small steps of a touchpad add up in wheelN; the stored value is rounded
      if (e.timeStamp - wheelAt > WHEEL_IDLE_MS) endWheel();
      if (!wheelGesture) {
        wheelN = s.norm(store.value(key));
        wheelGesture = client.hold(key);
      }
      wheelAt = e.timeStamp;
      clearTimeout(wheelTimer);
      wheelTimer = setTimeout(endWheel, WHEEL_IDLE_MS);
      // A stale gesture still owns this burst until idle; never retarget its tail.
      if (!client.isHolding(key, wheelGesture)) return;
      wheelN = clamp01(wheelN + Math.max(-4, Math.min(4, notches)) * 0.02 * (e.shiftKey ? FINE : 1));
      put(s.denorm(wheelN), wheelGesture);
    }, { passive: false });

    node.addEventListener("keydown", (e) => {
      if (e.ctrlKey || e.altKey || e.metaKey) return;
      const n = s.norm(store.value(key));
      const steps = { ArrowUp: 1, ArrowRight: 1, ArrowDown: -1, ArrowLeft: -1, PageUp: 10, PageDown: -10 }[e.key];
      let to;
      if (steps) {
        // never get stuck where one step is less than the rounding
        const step = steps * (e.shiftKey && Math.abs(steps) === 1 ? 0.05 : 0.01), v = store.value(key);
        to = n + step;
        if (s.denorm(clamp01(to)) === v) to = s.norm(s.bump ? s.bump(v, Math.sign(step)) : v + Math.sign(step) * 0.05);
      } else if (e.key === "Home") to = 0;
      else if (e.key === "End") to = 1;
      else if (e.key === "Delete" || e.key === "Backspace") to = s.norm(s.def);
      else return;
      e.preventDefault();
      e.stopPropagation();
      if (active !== null) return;
      const physicalKey = e.code || e.key;
      if (!e.repeat) {
        endNudges();
        pressedKey = physicalKey;
        keyGesture = client.hold(key);
      }
      // Ignore auto-repeat from a key whose gesture was interrupted by another action.
      if (pressedKey === physicalKey && client.isHolding(key, keyGesture)) put(s.denorm(clamp01(to)), keyGesture);
    });
    node.addEventListener("keyup", (e) => { if ((e.code || e.key) === pressedKey) endKey(); });
    node.addEventListener("blur", endKey);

    let shown = "";
    view.value = (v) => {
      const t = s.text(v);
      if (t === shown) return;
      shown = t;
      node.setAttribute("aria-valuetext", t);
      node.setAttribute("aria-valuenow", Math.round(s.norm(v) * 100));
    };
    const help = `${label}: drag up / down (Shift = fine), wheel, arrow keys; double-click = ${s.word}${midi}`;
    setTitle(node, help);
    return help;
  }

  fader(key, label) {
    const s = spec("gain", this.store.taper), f = el("div", "fader"), thumb = el("div", "fthumb"), ticks = [];
    for (const db of [0, -48, 12, -12, -24, 6, -6]) {
      if (db > this.store.taper.max || db < this.store.taper.min) continue;
      const t = el("div", `ftick${db === 0 ? " zero" : ""}`, el("span", "", minus(db)));
      ticks.push([s.norm(db), t]);
      f.append(t);
    }
    f.append(thumb);
    let travel = 0;
    const view = {
      glide: true, norm: s.norm,
      show: (v, n) => { thumb.style.transform = `translateY(${(-n * travel).toFixed(1)}px)`; },
    };
    this.#gestures(f, key, s, view, DRAG_PX.fader, label);
    const ro = new ResizeObserver(() => {
      travel = Math.max(0, f.clientHeight - THUMB);
      const used = [];
      for (const [n, t] of ticks) {
        const y = n * travel, clash = used.some((u) => Math.abs(u - y) < 14);
        t.classList.toggle("hide", clash);
        t.style.transform = `translateY(${-y.toFixed(1)}px)`;
        if (!clash) used.push(y);
      }
      view.show(null, view.n ?? 0);
    });
    ro.observe(f);
    this.bind(key, f, view);
    return { node: f, view, stop: () => ro.disconnect() };
  }

  // p: "pan", "send", "gain", or a spec of its own (fx.js fxSpec)
  knob(key, label, p) {
    const A0 = -135, SWEEP = 270, R = 19, s = typeof p === "string" ? spec(p, this.store.taper) : p;
    const svg = svgEl("svg", { viewBox: "0 0 48 48", class: "knob" });
    const pt = (a, r) => [24 + r * Math.sin((a * Math.PI) / 180), 24 - r * Math.cos((a * Math.PI) / 180)];
    const arc = (a, b) => {
      const lo = Math.min(a, b), hi = Math.max(a, b);
      if (hi - lo < 0.5) return "";
      const [x0, y0] = pt(lo, R), [x1, y1] = pt(hi, R);
      return `M${x0.toFixed(2)} ${y0.toFixed(2)}A${R} ${R} 0 ${hi - lo > 180 ? 1 : 0} 1 ${x1.toFixed(2)} ${y1.toFixed(2)}`;
    };
    const title = svgEl("title", {}, svg);
    svgEl("path", { class: "ktrack", d: arc(A0, A0 + SWEEP) }, svg);
    const val = svgEl("path", { class: "kval" }, svg);
    svgEl("circle", { class: "kbody", cx: 24, cy: 24, r: 13 }, svg);
    const ptr = svgEl("line", { class: "kptr", x1: 24, y1: 20, x2: 24, y2: 12 }, svg);
    const view = {
      glide: true, norm: s.norm,
      show: (v, n) => {
        const a = A0 + SWEEP * n;
        val.setAttribute("d", arc(A0 + SWEEP * s.origin, a));
        ptr.setAttribute("transform", `rotate(${a.toFixed(1)} 24 24)`);
      },
    };
    title.textContent = this.#gestures(svg, key, s, view, DRAG_PX.knob, label);
    this.bind(key, svg, view);
    return { node: svg, view };
  }

  // A number that can be typed.
  box(key, label, p) {
    const s = typeof p === "string" ? spec(p, this.store.taper) : p, input = el("input"), wrap = el("div", "vbox", input);
    input.type = "text";
    input.autocomplete = "off";
    input.spellcheck = false;
    input.setAttribute("aria-label", `${label}, value`);
    let gesture;
    const view = { plain: true, lock: (off) => { input.disabled = off; }, show: (v) => { if (!gesture) { const t = s.text(v); if (input.value !== t) input.value = t; } } };
    // the press itself must not place the caret: what is typed replaces the old value
    input.addEventListener("mousedown", (e) => { if (document.activeElement !== input && e.button === 0) { e.preventDefault(); input.focus(); input.select(); } });
    for (const type of ["focus", "input"])
      input.addEventListener(type, () => { gesture ??= this.client.hold(key); });
    const finish = (apply) => {
      if (!gesture) return;
      const v = s.parse(input.value), old = this.store.value(key);
      if (apply && this.client.isHolding(key, gesture) && !Number.isNaN(v) && input.value !== s.text(old))
        this.set(key, v, null, gesture);
      this.client.release(key, gesture);
      gesture = undefined;
      view.show(this.store.value(key));
    };
    input.addEventListener("blur", () => finish(true));
    input.addEventListener("keydown", (e) => {
      if (e.key === "Enter") { finish(true); input.blur(); } else if (e.key === "Escape") { finish(false); input.blur(); }
      e.stopPropagation();
    });
    this.bind(key, wrap, view);
    return { node: wrap, view };
  }

  // A two-state button.  labels: [off, on] when the text changes with the state.
  toggle(key, cls, label, title, labels = null) {
    const b = el("button", cls, labels ? labels[0] : label);
    b.type = "button";
    b.title = title;
    const view = {
      lock: (off) => { b.disabled = off; },
      show: (v) => {
        b.classList.toggle("on", v !== 0);
        b.setAttribute("aria-pressed", v !== 0);
        if (labels) setText(b, labels[v ? 1 : 0]);
      },
    };
    b.addEventListener("click", () => { this.set(key, this.store.value(key) ? 0 : 1, null); });
    this.bind(key, b, view);
    if (b.dataset.map) b.dataset.tag = key;
    b.dataset.help = title;
    return { node: b, view };
  }
}
