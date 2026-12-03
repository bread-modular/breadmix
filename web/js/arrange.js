// The arrangement view: the recorded takes on a timeline, one lane per strip, automation under
// it.  Read-only.  The strips' switches are the mixer's own controls (controls.js), so both
// views always show the same; the pictures come from tiles.js and are painted by raster.js.

import { Meter, StripMeters, METER_NO_DATA_MS } from "./meters.js";
import { clamp, fmtTime } from "./levels.js";
import { spec } from "./controls.js";
import { paramKey } from "./protocol.js";
import { PEAK_STATE, TileStore } from "./tiles.js";
import { AUTO_MIN_K, MAX_K, TILE, Window, autoColumns, levelFor, sampleLine, takeAt, ticks, waveColumns } from "./timeline.js";
import { Raster, mix, pixel } from "./raster.js";
import { $, btn, el, menu, setText, setTitle, toast } from "./ui.js";

const LANE = { def: 66, min: 28, max: 260, plain: 32 };   // height of a strip's own lane
const AUTO_H = 42;                                   // of an automation lane
const TITLE_H = 13;                                  // of a clip's title
const LOW = 50;                                      // below this a header has one row
const LIVE_DRAW_MS = 100;
const PARAM_LABEL = { gain: "Level", pan: "Pan", mute: "Mute", solo: "Solo", send: "Send" };

// ---- Mixer / Arrangement

export class Views {
  constructor(app) {
    this.app = app;
    this.current = "mixer";
    $("viewMixer").onclick = () => this.show("mixer");
    $("viewArrange").onclick = () => this.show("arrange");
    this.show(localStorage.getItem("bm-view") === "arrange" ? "arrange" : "mixer", false);
  }
  toggle() { this.show(this.current === "mixer" ? "arrange" : "mixer"); }
  show(which, remember = true) {
    this.current = which;
    const arr = which === "arrange";
    document.body.classList.toggle("view-arrange", arr);
    $("mixer").hidden = arr;
    $("arrange").hidden = !arr;
    for (const [id, on] of [["viewMixer", !arr], ["viewArrange", arr]]) { $(id).classList.toggle("sel", on); $(id).setAttribute("aria-pressed", on); }
    if (remember) localStorage.setItem("bm-view", which);
    if (arr) this.app.arrange.shown(); else this.app.mixer.layout();
  }
}

// ---- one strip's header, in the fixed column

class Head {
  constructor(view, kind, id, model) {
    this.view = view;
    this.app = view.app;
    this.kind = kind;
    this.id = id;
    this.key = `${kind}:${id}`;
    this.parts = [];
    this.lanes = new Map();                          // param key -> { node, h }
    this.root = el("div", `ahead ${kind}`);
    this.name = el("span", "aname");
    this.fold = btn("afold", "", () => view.toggleLanes(this.key), "Show or hide the automation lanes");
    const top = el("div", "arow", this.fold, this.name), row = el("div", "arow abtns");
    const { controls } = this.app, put = (c) => { this.parts.push(c); row.append(c.node); };
    put(controls.toggle(this.k("mute"), "mb off", "M", "Mute"));
    if (kind !== "master") put(controls.toggle(this.k("solo"), "mb solo", "S", "Solo"));
    if (kind === "track") {
      put(controls.toggle(this.k("arm"), "mb arm", "R", "Record arm: the next take records this track"));
      const seg = controls.seg(this.k("source"), ["IN", "TAKE"], ["Hear the live input", "Hear the recorded take"]);
      this.parts.push(seg);
      row.append(seg.node);
    }
    this.main = el("div", "amain", top, row);
    this.meterBox = el("div", "ameter");
    this.grip = el("div", "agrip");
    this.grip.title = "Drag: lane height; double-click: default";
    this.#gripDrag();
    this.box = el("div", "alanes");
    this.root.append(this.main, this.meterBox, this.grip, this.box);
    this.setModel(model);
  }
  k(p, bus) { return paramKey({ t: this.kind, id: this.id, p, bus }); }

  setModel(m) {
    this.model = m;
    const ch = m.channels || 2;
    setText(this.name, m.name);
    setTitle(this.name, m.name);
    if (ch !== this.channels) {
      this.channels = ch;
      const input = this.kind === "track" ? new Meter(ch, { width: 3, gap: 1, input: true }) : null;
      const out = new Meter(ch, { width: 4, gap: 1 });
      if (input) input.node.title = "Input level: what is recorded";
      out.node.title = "Output level, after the fader";
      this.meters = new StripMeters({ out, input, peak: el("span"), clip: el("b") });
      this.meterBox.replaceChildren(...(input ? [input.node] : []), out.node);
      if (this.meterBox.isConnected) this.meters.resize();
    }
  }

  #gripDrag() {
    this.grip.addEventListener("pointerdown", (e) => {
      if (e.button !== 0) return;
      e.preventDefault();
      const y0 = e.clientY, h0 = this.view.laneHeight(this.key);
      try { this.grip.setPointerCapture(e.pointerId); } catch { /* scripted */ }
      const move = (ev) => this.view.setHeight(this.key, h0 + ev.clientY - y0);
      const up = () => { for (const t of ["pointermove", "pointerup", "pointercancel"]) this.grip.removeEventListener(t, t === "pointermove" ? move : up); this.view.save(); };
      this.grip.addEventListener("pointermove", move);
      this.grip.addEventListener("pointerup", up);
      this.grip.addEventListener("pointercancel", up);
    });
    this.grip.addEventListener("dblclick", () => { this.view.setHeight(this.key, null); this.view.save(); });
  }

  // lanes: [{ key, label, p }] in order
  setLanes(lanes, open, h) {
    this.main.style.height = `${h}px`;
    this.meterBox.style.height = `${h - 8}px`;
    this.grip.style.top = `${h - 4}px`;
    this.root.classList.toggle("low", h < LOW);
    if (h !== this.h) { this.h = h; this.meters.resize(); }
    this.fold.classList.toggle("open", open);
    this.fold.setAttribute("aria-expanded", open);
    const wanted = new Set(lanes.map((l) => l.key));
    for (const [key, l] of this.lanes) if (!wanted.has(key)) { this.app.controls.unbind(l.view); l.node.remove(); this.lanes.delete(key); }
    for (const l of lanes) {
      let x = this.lanes.get(l.key);
      if (!x) {
        const label = el("span", "alabel", l.label), value = el("span", "aval"), node = el("div", "alane", label, value);
        label.dataset.tag = l.key;
        node.dataset.lane = l.key;
        node.style.height = `${AUTO_H}px`;
        const s = l.p === "mute" || l.p === "solo" ? null : spec(l.p, this.app.store.taper);
        const view = { plain: true, show: (v) => setText(value, s ? s.text(v) : v ? "on" : "off") };
        this.app.controls.bind(l.key, null, view);
        this.lanes.set(l.key, x = { node, label, view });
      }
      setText(x.label, l.label);
    }
    const nodes = lanes.map((l) => this.lanes.get(l.key).node);
    if (nodes.some((n, i) => this.box.children[i] !== n)) this.box.append(...nodes);
  }
  destroy() {
    for (const c of this.parts) this.app.controls.unbind(c.view);
    for (const l of this.lanes.values()) this.app.controls.unbind(l.view);
    this.root.remove();
  }
}

// ---- the view

export class Arrange {
  constructor(app) {
    this.app = app;
    this.win = new Window();
    this.heads = new Map();                          // "track:3" -> Head
    this.rows = [];                                  // { head, y, h, lanes: [{ key, p, label, y }] }
    this.height = 0;
    this.y = 0;
    this.visible = false;
    this.dirty = true;
    this.lastDraw = 0;
    this.lastFrame = 0;
    this.stats = { draws: 0, ms: 0, worst: 0 };
    this.saved = this.#load();
    this.store = new TileStore({
      get: async (path, signal) => {
        const r = await (app.fetch ?? fetch)(path, { signal });
        if (!r.ok) throw new Error(`${path.split("?")[0]}: ${r.status}`);
        return path.includes("?") ? r.arrayBuffer() : r.json();
      },
      changed: () => { this.dirty = true; },
      log: (text) => app.panel?.log(text, "warning"),
    });
    this.lut = null;
    this.#dom();
    this.#tools();
    this.#wheel();
    this.#pointer();
    this.#ruler();
    this.#overview();
    addEventListener("pagehide", () => this.save());
  }

  // ---- what survives a reload

  #load() {
    const d = { dir: null, t0: 0, fpp: 0, y: 0, follow: true, lane: LANE.def, heights: {}, open: [], show: {} };
    try { return { ...d, ...JSON.parse(localStorage.getItem("bm-arrange") || "{}") }; } catch { return d; }
  }
  save() {
    if (!this.placed) return;
    const s = this.saved;
    Object.assign(s, { dir: this.app.store.state?.session.dir ?? null, t0: this.win.t0, fpp: this.win.fpp, y: this.y, w: this.win.w });
    localStorage.setItem("bm-arrange", JSON.stringify(s));
  }
  #saveSoon() { clearTimeout(this.saver); this.saver = setTimeout(() => this.save(), 300); }

  // ---- the page

  #dom() {
    this.root = $("arrange");
    this.scroll = $("arrScroll");
    this.headBox = $("arrHeads");
    this.viewBox = $("arrView");
    this.canvas = $("arrCanvas");
    this.ctx = this.canvas.getContext("2d", { alpha: false });
    this.ruler = $("arrRuler");
    this.rctx = this.ruler.getContext("2d", { alpha: false });
    this.line = $("arrLine");
    this.mark = $("arrMark");
    const css = getComputedStyle(document.documentElement), c = (n) => pixel(css.getPropertyValue(n));
    const bg = c("--surface-0"), accent = c("--accent"), level = c("--level"), crit = c("--critical");
    this.c = {
      bg, row: c("--line"), grid: mix(bg, c("--line"), 0.45), major: mix(bg, c("--line"), 0.95), auto: mix(bg, 0xff000000, 0.25),
      clip: c("--surface-2"), title: c("--surface-3"), edge: c("--text-muted"), wave: level, mutedWave: mix(level, c("--surface-2"), 0.62),
      live: mix(c("--surface-3"), crit, 0.55), liveEdge: crit, hatch: c("--text-muted"), mid: mix(c("--surface-2"), level, 0.22),
      env: accent, under: mix(bg, accent, 0.13), band: mix(bg, accent, 0.48), zero: mix(bg, c("--text-muted"), 0.5),
      text: css.getPropertyValue("--text-secondary"), muted: css.getPropertyValue("--text-muted"), font: getComputedStyle(document.body).fontFamily,
      surface: css.getPropertyValue("--surface-1"), lineCss: css.getPropertyValue("--line"), primary: css.getPropertyValue("--text-primary"),
    };
    new ResizeObserver(() => this.resize()).observe(this.scroll);
    this.scroll.addEventListener("scroll", () => { if (this.scroll.scrollTop !== this.y) { this.y = this.scroll.scrollTop; this.dirty = true; this.#saveSoon(); } });
  }

  resize() {
    if (!this.visible) return;
    const dpr = Math.min(2, devicePixelRatio || 1), h = this.scroll.clientHeight, w = Math.max(50, this.viewBox.clientWidth);
    if (h < 10) return;
    this.dpr = dpr;
    this.viewBox.style.height = `${h}px`;
    for (const [cv, hh] of [[this.canvas, h], [this.ruler, this.ruler.parentElement.clientHeight]]) {
      const W = Math.round(w * dpr), H = Math.round(hh * dpr);
      if (cv.width !== W || cv.height !== H) { cv.width = W; cv.height = H; }
      cv.style.width = `${w}px`;
      cv.style.height = `${hh}px`;
    }
    this.image = this.ctx.createImageData(this.canvas.width, this.canvas.height);
    this.raster = new Raster(new Uint32Array(this.image.data.buffer), this.canvas.width, this.canvas.height);
    for (const b of ["lo", "hi", "lo2"]) this[b] = new Float64Array(this.canvas.width + 4);
    if (this.win.w !== w) { if (this.placed && this.win.w > 60) this.win.fpp *= this.win.w / w; this.win.w = w; }
    this.win.limit(this.total());
    for (const hd of this.heads.values()) hd.meters.resize();
    this.dirty = true;
  }

  // Called when the view is switched to.
  shown() {
    this.visible = !this.root.hidden;
    if (!this.visible) return;
    this.resize();
    this.refresh();
    if (this.app.store.state) this.update(this.app.store.state);
    this.dirty = true;
  }

  // The layout of the takes: on connect, on the daemon's `arrange` message, when shown.
  async refresh() {
    if (!this.visible || this.app.client?.link !== "synced") return;
    await this.store.refresh();
    this.#place();
    this.#rows();
  }
  message(m) { if (m.op === "arrange") this.refresh(); }

  // The stored zoom belongs to one session; another one starts with everything in sight.
  #place() {
    const dir = this.app.store.state?.session.dir ?? "";
    if (this.placed === dir) return;
    const s = this.saved;
    if (dir && s.dir === dir && s.fpp > 0) {
      this.win.t0 = s.t0;
      this.win.fpp = s.fpp * (s.w > 0 ? s.w / this.win.w : 1);
      this.win.limit(this.total());
      this.y = s.y;
    } else {
      this.win.fit(this.total());
      this.y = 0;
    }
    this.placed = dir;
    this.restoreY = this.y;
  }

  total() {
    const p = this.playhead();
    return Math.max(this.store.layout.length, p ? p.end : 0);
  }

  // Where the transport is: { frame, end, take } in timeline frames, or null.
  playhead() {
    const t = this.app.store.transport, n = t.state === "recording" ? t.recording_take : t.take;
    if (!n) return null;
    const at = this.store.take(n), rate = this.store.layout.rate;
    if (at) return { frame: at.pos + this.app.transport.frame * at.scale, end: at.pos + Math.max(at.length, t.state === "recording" ? this.app.transport.frame : 0) * at.scale, take: at };
    // the layout does not know a take that has just begun: it comes after the last one
    return t.state === "recording" ? { frame: this.store.layout.length + this.app.transport.frame, end: this.store.layout.length + this.app.transport.frame, take: null, rate } : null;
  }

  // ---- strips

  update(state) {
    if (!this.visible) return;
    const wanted = new Map();
    const make = (kind, m) => {
      const key = `${kind}:${m.id ?? 0}`;
      let h = this.heads.get(key);
      if (!h) { h = new Head(this, kind, m.id ?? 0, m); this.heads.set(key, h); } else h.setModel(m);
      wanted.set(key, h);
      return h;
    };
    const order = [...state.tracks.map((t) => make("track", t)), ...state.buses.map((b) => make("bus", b)), make("master", { name: "Master", ...state.master })];
    for (const [k, h] of this.heads) if (!wanted.has(k)) { h.destroy(); this.heads.delete(k); }
    if (order.some((h, i) => this.headBox.children[i] !== h.root)) order.forEach((h) => this.headBox.append(h.root));
    this.order = order;
    this.#rows();
    this.app.controls.tagAll();
  }

  // buses and the master have no clips: a low lane is enough until somebody wants more
  laneHeight(key) { return clamp(this.saved.heights[key] ?? (key.startsWith("track") ? this.saved.lane : Math.min(this.saved.lane, LANE.plain)), LANE.min, LANE.max); }
  setHeight(key, h) {
    if (h === null) delete this.saved.heights[key]; else this.saved.heights[key] = clamp(Math.round(h), LANE.min, LANE.max);
    this.#rows();
    this.#saveSoon();
  }
  setLaneDefault(h) {
    this.saved.lane = clamp(Math.round(h), LANE.min, LANE.max);
    this.saved.heights = {};
    this.#rows();
    this.#saveSoon();
  }

  // Every parameter of a strip the log can hold, in the mixer's order.
  params(head) {
    const s = this.app.store.state, out = [{ p: "gain" }];
    if (head.kind === "track") for (const b of s.buses) out.push({ p: "send", bus: b.id, label: `Send ${b.name}` });
    if (head.kind !== "master") out.push({ p: "pan" });
    out.push({ p: "mute" });
    if (head.kind !== "master") out.push({ p: "solo" });
    return out.map((x) => ({ ...x, key: head.k(x.p, x.bus), label: x.label ?? PARAM_LABEL[x.p] }));
  }
  // Changes anywhere on the timeline make a parameter "automated"
  moves(key) { let n = 0; for (const t of this.store.layout.takes) n += t.autoKeys.get(key) ?? 0; return n; }
  shownLanes(head) {
    return this.params(head).filter((l) => this.saved.show[l.key] ?? (l.p === "gain" || this.moves(l.key) > 0));
  }

  toggleLanes(key) {
    const set = new Set(this.saved.open);
    if (set.has(key)) set.delete(key); else set.add(key);
    this.saved.open = [...set];
    this.#rows();
    this.#saveSoon();
  }
  allLanes(on) { this.saved.open = on ? [...this.heads.keys()] : []; this.#rows(); this.#saveSoon(); }

  // The vertical layout: rows top to bottom.
  #rows() {
    if (!this.order || !this.visible) return;
    let y = 0;
    this.rows = this.order.map((head) => {
      const open = this.saved.open.includes(head.key), h = this.laneHeight(head.key), lanes = open ? this.shownLanes(head) : [];
      const row = { head, y, h, lanes: lanes.map((l, i) => ({ ...l, y: y + h + i * AUTO_H })) };
      head.setLanes(lanes, open, h);
      y += h + lanes.length * AUTO_H;
      return row;
    });
    this.height = y;
    $("arrAuto").classList.toggle("on", this.heads.size > 0 && this.saved.open.length >= this.heads.size);
    this.scroll.scrollTop = this.restoreY ?? this.y;
    if (this.restoreY !== undefined) { this.y = this.scroll.scrollTop; this.restoreY = undefined; }
    this.app.controls.tagAll();
    this.dirty = true;
  }

  laneMenu(at, head) {
    menu(at, [
      head.model.name,
      ...this.params(head).map((l) => {
        const on = this.shownLanes(head).some((x) => x.key === l.key), n = this.moves(l.key);
        return [`${on ? "● " : "○ "}${l.label}${n ? ` (${n} changes)` : ""}`, () => { this.saved.show[l.key] = !on; if (!this.saved.open.includes(head.key)) this.saved.open.push(head.key); this.#rows(); this.#saveSoon(); }];
      }),
    ]);
  }

  // ---- gestures

  moved() { this.dirty = true; this.#saveSoon(); }
  zoomAt(x, factor) { this.win.zoom(x, factor, this.total()); this.moved(); }
  scrollX(px) { this.win.t0 += px * this.win.fpp; this.win.limit(this.total()); this.unfollow(); this.moved(); }
  scrollY(px) { this.y = clamp(this.y + px, 0, Math.max(0, this.height - this.scroll.clientHeight)); this.scroll.scrollTop = this.y; this.moved(); }
  unfollow() { if (this.saved.follow && this.app.store.transport.state !== "stopped") this.setFollow(false); }
  setFollow(on) { this.saved.follow = on; $("arrFollow").classList.toggle("on", on); $("arrFollow").setAttribute("aria-pressed", on); this.#saveSoon(); if (on) this.followNow(true); }
  fit() { this.win.fit(this.total()); this.moved(); }

  // Turns the page when the playhead leaves it.
  followNow(force) {
    const p = this.playhead();
    if (!p) return;
    const x = this.win.x(p.frame);
    if (x < 0 || x > this.win.w * 0.95) { this.win.t0 = Math.max(0, p.frame - this.win.span * 0.1); this.win.limit(this.total()); this.dirty = true; } else if (force) this.dirty = true;
  }

  #tools() {
    $("arrFit").onclick = () => this.fit();
    $("arrIn").onclick = () => this.zoomAt(this.center(), 0.5);
    $("arrOut").onclick = () => this.zoomAt(this.center(), 2);
    $("arrFollow").onclick = () => this.setFollow(!this.saved.follow);
    $("arrAuto").onclick = () => this.allLanes(this.saved.open.length < this.heads.size);
    $("arrLess").onclick = () => this.setLaneDefault(this.saved.lane * 0.8);
    $("arrMore").onclick = () => this.setLaneDefault(this.saved.lane * 1.25);
    $("arrFollow").classList.toggle("on", this.saved.follow);
    $("arrFollow").setAttribute("aria-pressed", this.saved.follow);
    this.headBox.addEventListener("contextmenu", (e) => {
      const root = e.target.closest(".ahead");
      const head = [...this.heads.values()].find((h) => h.root === root);
      if (!head || e.target.closest("[data-map]")) return;
      e.preventDefault();
      this.laneMenu({ x: e.clientX, y: e.clientY }, head);
    });
  }
  center() { const p = this.playhead(), x = p ? this.win.x(p.frame) : -1; return x >= 0 && x <= this.win.w ? x : this.win.w / 2; }

  // wheel: lanes up / down; Shift or sideways: along the timeline; Ctrl (and pinch): zoom
  #wheel() {
    const act = (e, x) => {
      const px = e.deltaMode === 1 ? 33 : e.deltaMode === 2 ? 400 : 1, dx = e.deltaX * px, dy = e.deltaY * px;
      e.preventDefault();
      if (e.ctrlKey || e.metaKey) this.zoomAt(x, Math.exp(clamp(dy, -240, 240) * 0.004));
      else if (e.altKey) this.setLaneDefault(this.saved.lane * Math.exp(-clamp(dy, -240, 240) * 0.002));
      else if (e.shiftKey) this.scrollX(dx || dy);
      else if (Math.abs(dx) > Math.abs(dy)) this.scrollX(dx);
      else this.scrollY(dy);
    };
    const at = (e) => clamp(e.clientX - this.viewBox.getBoundingClientRect().left, 0, this.win.w);
    this.viewBox.addEventListener("wheel", (e) => act(e, at(e)), { passive: false });
    this.headBox.addEventListener("wheel", (e) => { if (!e.ctrlKey && !e.altKey && !e.target.closest("[data-map]")) { e.preventDefault(); this.scrollY(e.deltaY); } }, { passive: false });
    this.ruler.addEventListener("wheel", (e) => { if (!e.shiftKey && !e.ctrlKey && Math.abs(e.deltaX) < Math.abs(e.deltaY)) { e.preventDefault(); this.zoomAt(at(e), Math.exp(clamp(e.deltaY, -240, 240) * 0.004)); } else act(e, at(e)); }, { passive: false });
  }

  // Dragging the lanes moves the picture; two fingers zoom.
  #pointer() {
    const p = new Map();
    let dist = 0;
    const v = this.viewBox, at = (e) => e.clientX - v.getBoundingClientRect().left;
    v.addEventListener("pointerdown", (e) => {
      if (e.button > 1) return;
      e.preventDefault();
      try { v.setPointerCapture(e.pointerId); } catch { /* scripted */ }
      p.set(e.pointerId, { x: e.clientX, y: e.clientY });
      if (p.size === 2) { const [a, b] = [...p.values()]; dist = Math.abs(a.x - b.x); }
      v.classList.add("grab");
    });
    v.addEventListener("pointermove", (e) => {
      const q = p.get(e.pointerId);
      if (!q) return;
      const dx = e.clientX - q.x, dy = e.clientY - q.y;
      if (p.size === 1) {
        if (dx) this.scrollX(-dx);
        if (dy) this.scrollY(-dy);
      } else {
        const others = [...p.entries()].find(([id]) => id !== e.pointerId)[1];
        const now = Math.abs(e.clientX - others.x);
        if (now > 10 && dist > 10) { this.zoomAt(at({ clientX: (e.clientX + others.x) / 2 }), dist / now); dist = now; }
      }
      q.x = e.clientX;
      q.y = e.clientY;
    });
    const up = (e) => { p.delete(e.pointerId); if (!p.size) v.classList.remove("grab"); };
    for (const t of ["pointerup", "pointercancel", "lostpointercapture"]) v.addEventListener(t, up);
  }

  // The ruler: a press asks the transport to move there (PROTOCOL.md 5.4, 9.6)
  #ruler() {
    const r = this.ruler, frame = (e) => clamp(this.win.frame(e.clientX - r.getBoundingClientRect().left), 0, Math.max(0, this.total() - 1));
    let drag = null;
    r.addEventListener("pointerdown", (e) => {
      if (e.button !== 0) return;
      e.preventDefault();
      r.focus?.({ preventScroll: true });
      try { r.setPointerCapture(e.pointerId); } catch { /* scripted */ }
      drag = frame(e);
      this.#showMark(drag);
    });
    r.addEventListener("pointermove", (e) => { if (drag !== null) { drag = frame(e); this.#showMark(drag); } });
    r.addEventListener("pointerup", () => { const f = drag; drag = null; this.#showMark(null); if (f !== null) this.goTo(f); });
    r.addEventListener("pointercancel", () => { drag = null; this.#showMark(null); });
  }
  #showMark(f) { this.mark.hidden = f === null; if (f !== null) this.mark.style.transform = `translateX(${this.win.x(f).toFixed(1)}px)`; }

  // A position on the timeline is a take and a frame in it.  Another take than the selected one
  // is selected first, which needs a stopped transport.
  async goTo(frame) {
    const { store, run } = this.app, t = store.transport, take = takeAt(this.store.layout.takes, frame) ?? this.store.layout.takes.at(-1);
    if (!take || t.state === "recording") { if (t.state === "recording") toast("The position cannot be changed while recording", "warning"); return; }
    if (take.unfinished || take.live) { toast(`Take ${take.take} is not finished`, "warning"); return; }
    const local = Math.round(clamp((frame - take.pos) / take.scale, 0, take.length));
    if (take.take !== t.take) {
      if (t.state === "playing" && !(await run("transport.stop", {}, "Stop"))) return;
      for (let i = 0; i < 40 && store.transport.state !== "stopped"; i++) await new Promise((r) => setTimeout(r, 25));
      if (!(await run("take.select", { take: take.take }, "Take"))) return;
    }
    await run("transport.seek", { frame: local }, "Seek");
  }

  // ---- the whole session in one line: scroll bar and map

  #overview() {
    const box = this.over = $("arrOver");
    this.overWin = $("arrOverWin");
    let grab = null;
    const frame = (e) => { const r = box.getBoundingClientRect(); return ((e.clientX - r.left) / r.width) * this.total(); };
    box.addEventListener("pointerdown", (e) => {
      if (e.button !== 0) return;
      e.preventDefault();
      try { box.setPointerCapture(e.pointerId); } catch { /* scripted */ }
      const f = frame(e), inside = f >= this.win.t0 && f <= this.win.t0 + this.win.span;
      grab = inside ? f - this.win.t0 : this.win.span / 2;
      this.win.t0 = f - grab;
      this.win.limit(this.total());
      this.unfollow();
      this.moved();
    });
    box.addEventListener("pointermove", (e) => { if (grab === null) return; this.win.t0 = frame(e) - grab; this.win.limit(this.total()); this.moved(); });
    for (const t of ["pointerup", "pointercancel"]) box.addEventListener(t, () => { grab = null; });
  }
  #drawOverview() {
    const total = Math.max(1, this.total()), takes = this.store.layout.takes, sig = takes.map((t) => `${t.take}:${t.pos}:${t.live ? "l" : Math.round(t.length)}`).join() + total;
    if (sig !== this.overSig) {
      this.overSig = sig;
      const pct = (f) => `${(100 * f / total).toFixed(3)}%`;
      this.over.querySelectorAll("i.ot").forEach((n) => n.remove());
      for (const t of takes) {
        const n = el("i", `ot${t.live ? " live" : ""}`), end = t.live ? total : t.pos + t.length * t.scale;
        n.style.left = pct(t.pos);
        n.style.width = pct(Math.max(0, end - t.pos));
        n.title = `Take ${t.take}`;
        this.over.prepend(n);
      }
    }
    const left = this.win.t0 / total, w = this.win.span / total;
    this.overWin.style.left = `${(100 * clamp(left, 0, 1)).toFixed(3)}%`;
    this.overWin.style.width = `max(6px, ${(100 * clamp(w, 0, 1 - clamp(left, 0, 1))).toFixed(3)}%)`;
  }

  // ---- keys (main.js sends them here while the view is shown)

  key(e) {
    const step = e.shiftKey ? 0.5 : 0.1;
    switch (e.key) {
      case "+": case "=": this.zoomAt(this.center(), 0.5); break;
      case "-": case "_": this.zoomAt(this.center(), 2); break;
      case "0": this.fit(); break;
      case "f": case "F": this.setFollow(!this.saved.follow); break;
      case "a": case "A": $("arrAuto").click(); break;
      case "ArrowLeft": this.scrollX(-this.win.w * step); break;
      case "ArrowRight": this.scrollX(this.win.w * step); break;
      case "ArrowUp": this.scrollY(-80); break;
      case "ArrowDown": this.scrollY(80); break;
      case "Home": this.win.t0 = 0; this.moved(); break;
      case "End": this.win.t0 = this.total(); this.win.limit(this.total()); this.moved(); break;
      default: return false;
    }
    return true;
  }

  // ---- meters

  frame(f) {
    if (!this.visible || !this.order) return;
    const now = performance.now();
    this.lastFrame = now;
    let at = 0;
    for (const h of this.order) { h.meters.push(f.levels, at, now); at += h.kind === "track" ? 4 : 2; }
  }

  // ---- every animation frame

  tick(now, dt) {
    if (!this.visible || !this.raster) return;
    const live = now - this.lastFrame < METER_NO_DATA_MS;
    for (const h of this.heads.values()) h.meters.tick(now, dt, live);
    const t = this.app.store.transport, moving = t.state !== "stopped", total = this.total();
    if (moving && this.saved.follow) this.followNow(false);
    const p = this.playhead(), x = p ? this.win.x(p.frame) : -1;
    const tx = x >= -1 && x <= this.win.w + 1 ? `translateX(${x.toFixed(1)}px)` : "none";
    if (tx !== this.lineAt) { this.lineAt = tx; this.line.hidden = tx === "none"; if (tx !== "none") this.line.style.transform = tx; }
    // recording: the clips grow, and the newest tiles are asked for again
    if (t.state === "recording" && now - this.lastDraw > LIVE_DRAW_MS) this.dirty = true;
    if (this.store.layout.takes.some((k) => !k.live && k.tracks.some((s) => s.peaks === "building")) && now - this.lastDraw > 1000) this.dirty = true;
    if (total !== this.lastTotal) { this.lastTotal = total; this.dirty = true; }
    if (this.dirty) { this.dirty = false; this.draw(now); }
  }

  // A level (gain, send) -> 0..1, the fader's own taper; from a table, it is needed for every pixel
  #norm(p, v) {
    if (p === "mute" || p === "solo") return v >= 0.5 ? 1 : 0;
    if (p === "pan") return clamp((v + 1) / 2, 0, 1);
    const t = this.app.store.taper;
    if (this.lutOf !== t) {
      this.lutOf = t;
      this.lut = Float32Array.from({ length: 2049 }, (_, i) => t.toPos(t.min + ((t.max - t.min) * i) / 2048));
    }
    return this.lut[Math.round(clamp((v - t.min) / (t.max - t.min), 0, 1) * 2048)];
  }

  draw(now) {
    const begin = performance.now(), { raster: r, win, dpr, c, store } = this, W = r.w, H = r.h;
    this.lastDraw = now;
    win.limit(this.total());
    store.beginFrame();
    r.px.fill(c.bg);
    const { rate } = store.layout, per = win.fpp / dpr, S = (v) => Math.round(v * dpr);
    const texts = [];

    // the lanes' ground, then the time grid, then what is recorded
    const inSight = (y, h) => y + h > this.y && y < this.y + H / dpr;
    for (const row of this.rows) {
      for (const l of row.lanes) if (inSight(l.y, AUTO_H)) r.rect(0, S(l.y - this.y), W, S(l.y - this.y + AUTO_H), c.auto);
    }
    const grid = ticks(win, rate);
    for (const g of grid) r.vline(Math.round(g.x * dpr), 0, H, g.label ? c.major : c.grid);

    const takes = store.layout.takes.map((t) => this.#onScreen(t, per, W)).filter(Boolean);
    const k = levelFor(per);
    const solo = this.#soloed();
    for (const row of this.rows) {
      if (inSight(row.y, row.h)) {
        const y0 = S(row.y - this.y), y1 = S(row.y - this.y + row.h);
        if (row.head.kind === "track") for (const t of takes) this.#clip(t, row, y0 + dpr, y1 - dpr - 1, k, per, texts, solo);
        r.rect(0, y1 - 1, W, y1, c.row);
      }
      for (const l of row.lanes) {
        if (!inSight(l.y, AUTO_H)) continue;
        const y0 = S(l.y - this.y), y1 = S(l.y - this.y + AUTO_H);
        if (l.p === "gain" || l.p === "send" || l.p === "pan") { const zy = y0 + 1 + (1 - this.#norm(l.p, 0)) * (y1 - y0 - 2 * dpr - 2); r.rect(0, zy, W, zy + 1, c.zero); }
        for (const t of takes) this.#lane(t, l, y0, y1, texts);
        r.rect(0, y1 - 1, W, y1, c.row);
      }
    }
    // where takes meet
    for (const t of takes) if (t.x0 > 0 && t.x0 < W) r.vline(t.x0, 0, H, c.edge);
    this.ctx.putImageData(this.image, 0, 0);

    const g2 = this.ctx;
    g2.font = `${Math.round(10 * dpr)}px ${c.font}`;
    g2.textBaseline = "middle";
    for (const t of texts) {
      g2.save();
      g2.beginPath();
      g2.rect(t.x0, t.y - 8 * dpr, t.x1 - t.x0, 16 * dpr);
      g2.clip();
      g2.fillStyle = t.color;
      g2.fillText(t.text, Math.max(t.x0, 0) + 5 * dpr, t.y);
      g2.restore();
    }
    this.#drawRuler(grid);
    this.#drawOverview();
    store.endFrame();
    setText($("arrSpan"), this.#spanText());
    const ms = performance.now() - begin;
    this.stats.draws++;
    this.stats.ms += ms;
    this.stats.worst = Math.max(this.stats.worst, ms);
  }

  #spanText() {
    const s = this.win.span / this.store.layout.rate;
    return s >= 60 ? `${fmtTime(s * 1000, 1000, false)} in view` : s >= 1 ? `${s.toFixed(2)} s in view` : `${(s * 1000).toFixed(2)} ms in view`;
  }

  #soloed() { const v = this.app.store.values; return [...this.heads.values()].some((h) => h.kind === "track" && v.get(h.k("solo"))); }

  // The part of a take that is in sight, in device pixels, or null.
  #onScreen(t, per, W) {
    const end = t.live ? Math.max(t.pos + t.length * t.scale, t === this.playhead()?.take ? this.playhead().frame : 0) : t.pos + t.length * t.scale;
    const x0 = Math.round((t.pos - this.win.t0) / per), x1 = Math.round((end - this.win.t0) / per);
    if (x1 < 0 || x0 > W) return null;
    const a = Math.max(0, x0), b = Math.min(W, Math.max(x1, x0 + 1));
    // take frames at pixel a, and per pixel
    return { t, x0, x1, a, count: b - a, from: (this.win.t0 + a * per - t.pos) / t.scale, per: per / t.scale, end };
  }

  // The level at which a whole take is a tile or two: kept loaded, so that there is always
  // something to show while the right tiles are on their way; and the levels that may stand in.
  #standIns(s, kk) {
    const all = clamp(Math.ceil(Math.log2(Math.max(1, s.t.length / TILE))), 0, MAX_K);
    return { all: all > kk ? all : -1, ups: [1, 2, 3, 4, all - kk].filter((u, i, a) => u > 0 && a.indexOf(u) === i) };
  }

  #clip(s, row, y0, y1, k, per, texts, solo) {
    const { t } = s, { raster: r, c, store, dpr } = this, track = t.tracks.find((x) => x.id === row.head.id);
    if (!track || s.count <= 0) return;
    const title = y1 - y0 > 34 * dpr ? Math.round(TITLE_H * dpr) : 0;
    r.rect(s.a, y0, s.a + s.count, y1, c.clip);
    if (title) r.rect(s.a, y0, s.a + s.count, y0 + title, t.live ? c.live : c.title);
    const muted = this.app.store.value(row.head.k("mute")) || (solo && !this.app.store.value(row.head.k("solo")));
    const wy = y0 + title, color = muted ? c.mutedWave : c.wave, kk = levelFor(s.per), ch = track.channels;
    const tiles = new Map(), state = { v: PEAK_STATE.indexOf(track.peaks) };
    const { all, ups } = this.#standIns(s, kk);
    if (all >= 0) store.peaks(t, track.id, all, 0);
    const get = (lv, i) => {
      const key = lv * 1e9 + i;
      if (!tiles.has(key)) tiles.set(key, lv === kk ? store.peaks(t, track.id, lv, i) : store.peek(0, t, track.id, lv, i));
      const tile = tiles.get(key);
      if (tile) state.v = tile.state;
      return tile?.d.length ? tile : undefined;
    };
    let any = false;
    for (let q = 0; q < ch; q++) {
      const a = Math.round(wy + ((y1 - wy) * q) / ch), b = Math.round(wy + ((y1 - wy) * (q + 1)) / ch), mid = (a + b) >> 1;
      r.rect(s.a, mid, s.a + s.count, mid + 1, c.mid);
      if (s.per < 1) {
        sampleLine(get, q, s.from, s.per, s.count, this.lo);
        r.line(s.a, a, b, this.lo, s.count, color, Math.max(1, Math.round(1.3 * dpr)));
        any = any || !Number.isNaN(this.lo[0]) || !Number.isNaN(this.lo[s.count >> 1]);
      } else {
        any = waveColumns(get, kk, q, s.from, s.per, s.count, this.lo, this.hi, ups) || any;
        r.wave(s.a, a, b, this.lo, this.hi, s.count, color);
        // what is recorded but not in the cache yet (it is being built): the pattern
        if (!t.live && state.v !== 2) for (let i = 0; i < s.count; i += 8) if (this.lo[i] > this.hi[i]) r.hatch(s.a + i, a, Math.min(s.a + i + 8, s.a + s.count), b, c.hatch);
      }
    }
    const edge = t.live ? c.liveEdge : c.edge;
    r.vline(s.x0, y0, y1, edge);
    if (s.x1 - 1 < r.w) r.vline(s.x1 - 1, y0, y1, edge);
    if (title && s.x1 - s.x0 > 30 * dpr) {
      const when = t.start_ms ? new Date(t.start_ms).toLocaleTimeString([], { hour: "2-digit", minute: "2-digit" }) : "";
      const name = `Take ${t.take}${when ? ` · ${when}` : ""}${t.recovered ? " · repaired" : ""}`;
      texts.push({ x0: Math.max(s.x0, 0), x1: s.x1, y: y0 + title / 2 + 0.5, text: name, color: t.live ? "#fff" : c.text });
    }
    const why = state.v === 3 ? "No waveform: the peak cache could not be written" : track.peaks === "none" && !t.live ? "No waveform: the take is unfinished or its file cannot be read"
      : track.peaks === "building" && !t.live ? `Building the waveform… ${t.length ? Math.floor((100 * track.frames) / t.length) : 0} %` : "";
    if (why && s.x1 - s.x0 > 80 * dpr && !(any && track.peaks === "ready")) texts.push({ x0: Math.max(s.x0, 0), x1: s.x1, y: (wy + y1) / 2, text: why, color: c.muted });
  }

  #lane(s, l, y0, y1, texts) {
    const { t } = s, { raster: r, c, store, dpr } = this;
    const why = t.auto === "failed" ? "No automation: its log cannot be read" : t.auto === "building" && !t.live ? "Reading the automation…" : "";
    if (why && s.x1 - s.x0 > 80 * dpr) texts.push({ x0: Math.max(s.x0, 0), x1: s.x1, y: (y0 + y1) / 2, text: why, color: c.muted });
    if (s.count <= 0 || t.auto === "none" || !(t.autoKeys.has(l.key) || t.live)) return;
    const kk = Math.max(AUTO_MIN_K, levelFor(s.per)), tiles = new Map();
    const { all, ups } = this.#standIns(s, kk);
    if (all >= 0) store.auto(t, l.key, all, 0);
    const get = (lv, i) => {
      const key = lv * 1e9 + i;
      if (!tiles.has(key)) tiles.set(key, lv === kk ? store.auto(t, l.key, lv, i) : store.peek(1, t, l.key, lv, i));
      return tiles.get(key);
    };
    autoColumns(get, kk, s.from, s.per, s.count, this.lo, this.hi, ups);
    for (let i = 0; i < s.count; i++) if (!Number.isNaN(this.lo[i])) { this.lo[i] = this.#norm(l.p, this.lo[i]); this.hi[i] = this.#norm(l.p, this.hi[i]); }
    r.envelope(s.a, y0, y1, this.lo, this.hi, s.count, c.env, c.under, Math.max(1, Math.round(1.5 * dpr)), c.band);
  }

  #drawRuler(grid) {
    const g = this.rctx, { c, dpr } = this, W = this.ruler.width, H = this.ruler.height;
    g.fillStyle = c.surface;
    g.fillRect(0, 0, W, H);
    g.fillStyle = c.lineCss;
    g.fillRect(0, H - 1, W, 1);
    g.font = `${Math.round(10 * dpr)}px ${c.font}`;
    g.textBaseline = "top";
    for (const t of grid) {
      const x = Math.round(t.x * dpr);
      g.fillStyle = t.label ? c.muted : c.lineCss;
      g.fillRect(x, t.label ? H * 0.45 : H * 0.72, 1, H);
      if (t.label) { g.fillStyle = c.text; g.fillText(t.label, x + 4 * dpr, 4 * dpr); }
    }
  }
}
