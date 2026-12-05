// The arrangement view: the selected take (or the one being recorded) on a timeline, one lane per
// strip, automation under it.  What is selected in it can be deleted (selection.js).  The strips'
// switches are the mixer's own controls (controls.js), so both views always show the same; the
// pictures come from tiles.js and are painted by raster.js.

import { Meter, StripMeters, METER_NO_DATA_MS } from "./meters.js";
import { clamp, fmtTime } from "./levels.js";
import { spec } from "./controls.js";
import { drag } from "./drag.js";
import { keyTarget, paramKey } from "./protocol.js";
import { isGroup, layout, meterOffsets, sendBuses } from "./group_model.js";
import { PEAK_STATE, TileStore } from "./tiles.js";
import { AUTO_MIN_K, MAX_K, TILE, Window, autoColumns, clipsOf, levelFor, loopDragged, loopHit, sampleLine, snapTo, ticks, waveColumns } from "./timeline.js";
import { Raster, mix, pixel } from "./raster.js";
import { Selection } from "./selection.js";
import { AudioExport } from "./export_audio.js";
import { $, btn, el, menu, setText, setTitle, toast } from "./ui.js";

const LANE = { def: 66, min: 28, max: 260, plain: 32 };   // height of a strip's own lane
const AUTO_H = 42;                                   // of an automation lane
const TITLE_H = 13;                                  // of a clip's title
const LOW = 50;                                      // below this a header has one row
const LIVE_DRAW_MS = 100;
const LOOP_H = 10;                                   // the loop brace's strip at the top of the ruler
const LOOP_MIN_MS = 10;                              // the shortest loop the daemon takes (BM_LOOP_MIN_MS)
const DRAG_PX = 3;
const PARAM_LABEL = { gain: "Level", pan: "Pan", mute: "Mute", solo: "Solo", send: "Send" };

// ---- Mixer / Arrangement

export class Views {
  constructor(app) {
    this.app = app;
    this.current = "mixer";
    this.live = false;
    $("viewMixer").onclick = () => this.show("mixer");
    $("viewArrange").onclick = () => this.show("arrange");
    this.show(localStorage.getItem("bm-view") === "arrange" ? "arrange" : "mixer", false);
  }
  toggle() { this.show(this.current === "mixer" ? "arrange" : "mixer"); }
  // LIVE has the mixer only.  Back in a take the view is the one from before; a recording that
  // starts from LIVE stays where it is.
  mode(live, recording) {
    if (live === this.live) return;
    this.live = live;
    $("viewArrange").disabled = live;
    setTitle($("viewArrange"), live ? "LIVE is the mixer only: choose a take to see its arrangement" : "Arrangement view: one take on a timeline (Tab)");
    if (live) this.show("mixer", false);
    else if (!recording && localStorage.getItem("bm-view") === "arrange") this.show("arrange", false);
  }
  show(which, remember = true) {
    if (which === "arrange" && this.live) return;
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
  // group: a group's header (group_model.js): a bus's lanes, and the button that shows its tracks
  constructor(view, kind, id, model, group = false) {
    this.view = view;
    this.app = view.app;
    this.kind = kind;
    this.id = id;
    this.group = group;
    this.key = `${kind}:${id}`;
    this.parts = [];
    this.lanes = new Map();                          // param key -> { node, h }
    this.root = el("div", `ahead ${kind}${group ? " group" : ""}`);
    this.root.id = `ahead-${group ? "group" : kind}-${id}`;
    this.name = el("span", "aname");
    this.fold = btn("afold", "", () => view.toggleLanes(this.key), group ? "Show or hide the group's own automation lanes" : "Show or hide the automation lanes");
    const top = el("div", "arow", this.fold, this.name), row = el("div", "arow abtns");
    if (group) { this.disc = this.app.groups.disclosure(); top.append(this.disc.node); }
    const { controls } = this.app, put = (c) => { this.parts.push(c); row.append(c.node); };
    put(controls.toggle(this.k("mute"), "mb off", "M", "Mute"));
    if (kind !== "master") put(controls.toggle(this.k("solo"), "mb solo", "S", "Solo"));
    if (kind === "track") {
      put(controls.toggle(this.k("arm"), "mb arm", "R", "Record arm: the next take records this track"));
    } else {
      // a bus's, a group's, the master's inserts: the editor under the view (inserts.js), without the mixer
      this.fx = btn("mb fxb", "FX", (e) => view.openFx(this, e.detail === 0));
      this.fx.setAttribute("aria-controls", "fxEditor");
      row.append(this.fx);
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

  // A track's header in a group or not; hidden while its group hides its tracks.
  inGroup(g, open = true) {
    this.root.classList.toggle("member", !!g);
    this.root.hidden = !!g && !open;
    this.root.setAttribute("aria-label", g ? `${this.model.name}, in group ${g.name}` : this.model.name);
  }
  // A group's header: the button that shows its tracks.
  showMembers(members, heads) {
    this.disc.show(this.model, members, heads.map((h) => h.root.id));
    this.root.setAttribute("aria-label", `Group ${this.model.name}`);
  }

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

  // FX: the strip's effects in its title, lit if it has one; pressed while the editor shows the strip.
  fxShow(open) {
    if (!this.fx) return;
    const { store } = this.app, names = [];
    for (let i = 0; i < store.limits.inserts; i++) {
      const x = store.insert(this.kind, this.id, i);
      if (x) names.push(`${store.fx.get(x.type)?.label ?? x.type}${x.bypass ? " (bypassed)" : ""}`);
    }
    this.fx.classList.toggle("used", names.length > 0);
    this.fx.setAttribute("aria-expanded", open);
    this.fx.setAttribute("aria-label", `Inserts of ${this.model.name}`);
    setTitle(this.fx, `${this.model.name}: ${names.length ? names.join(", ") : "no insert effects"}. ${open ? "Click to close the insert editor" : "Click to edit the inserts below"}`);
  }

  #gripDrag() {
    let y0 = 0, h0 = 0;
    drag(this.grip, {
      start: (e) => { y0 = e.clientY; h0 = this.view.laneHeight(this.key); },
      move: (e) => this.view.setHeight(this.key, h0 + e.clientY - y0),
      end: () => this.view.save(),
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
        const key = l.key, mute = btn("lmute", "M", () => this.app.run("lane.mute", { ...keyTarget(key), v: !this.app.store.muted.has(key) }, "Mute the lane"));
        const label = el("span", "alabel", l.label), value = el("span", "aval"), node = el("div", "alane", mute, label, value);
        label.dataset.tag = l.key;
        node.dataset.lane = l.key;
        node.style.height = `${AUTO_H}px`;
        const s = l.p === "mute" || l.p === "solo" ? null : spec(l.p, this.app.store.taper);
        const view = { plain: true, show: (v) => setText(value, s ? s.text(v) : v ? "on" : "off") };
        this.app.controls.bind(l.key, value, view);
        this.lanes.set(l.key, x = { node, label, view, mute });
      }
      setText(x.label, l.label);
    }
    this.laneMutes();
    const nodes = lanes.map((l) => this.lanes.get(l.key).node);
    if (nodes.some((n, i) => this.box.children[i] !== n)) this.box.append(...nodes);
  }
  // The lanes' M: whether the take's automation of the parameter is heard.
  laneMutes() {
    const { store } = this.app, t = store.transport, rec = t.state === "recording";
    for (const [key, x] of this.lanes) {
      const muted = store.muted.has(key);
      x.mute.classList.toggle("on", muted);
      x.mute.setAttribute("aria-pressed", muted);
      x.mute.disabled = rec || !t.automation;
      x.node.classList.toggle("muted", muted || !t.automation);
      setTitle(x.mute, rec ? "Not while recording" : !t.automation ? "AUTOMATION is off: no lane is heard"
        : muted ? "Muted: the take's moves of this parameter are not heard; its control is the live one. Click to hear them again"
        : "Mute the lane: the take plays without these moves, and the control is the live one");
    }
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
        const dir = this.dir, r = await (app.fetch ?? fetch)(path, { signal });
        if (!r.ok) throw new Error(`${path.split("?")[0]}: ${r.status}`);
        if (path.includes("?")) return r.arrayBuffer();
        const layout = await r.json();
        this.layoutDir = dir;
        return layout;
      },
      changed: () => { this.dirty = true; },
      log: (text) => app.panel?.log(text, "warning"),
    });
    this.lut = null;
    this.autoH = AUTO_H;
    this.#dom();
    this.sel = new Selection(this);
    this.exportAudio = new AudioExport(this);
    this.#tools();
    this.#wheel();
    this.#pointer();
    this.#ruler();
    this.#overview();
    addEventListener("pagehide", () => this.save());
  }

  // ---- what survives a reload

  #load() {
    const d = { dir: null, take: 0, t0: 0, fpp: 0, y: 0, follow: true, lane: LANE.def, heights: {}, open: [], show: {} };
    try { return { ...d, ...JSON.parse(localStorage.getItem("bm-arrange") || "{}") }; } catch { return d; }
  }
  save() {
    if (!this.placed) return;
    const s = this.saved;
    if (this.number) Object.assign(s, { dir: this.dir, take: this.number, t0: this.win.t0, fpp: this.win.fpp, y: this.y, w: this.win.w });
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
      envOff: c("--text-muted"), underOff: mix(bg, c("--text-muted"), 0.08), bandOff: mix(bg, c("--text-muted"), 0.35),
      text: css.getPropertyValue("--text-secondary"), muted: css.getPropertyValue("--text-muted"), font: getComputedStyle(document.body).fontFamily,
      surface: css.getPropertyValue("--surface-1"), lineCss: css.getPropertyValue("--line"), primary: css.getPropertyValue("--text-primary"),
      loopBg: mix(bg, accent, 0.07), autoLoop: mix(mix(bg, 0xff000000, 0.25), accent, 0.07), loopEdge: mix(bg, accent, 0.6), accentCss: css.getPropertyValue("--accent"),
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
    this.fxFocus = false;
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
  // AUTOMATION or a lane's mute changed.
  lanes() { for (const h of this.heads.values()) h.laneMutes(); this.dirty = true; }

  // The transport: another take may be selected now, or one is being recorded.
  transport() {
    this.dirty = true;
    if (this.loopDrag?.sent) this.loopDrag = null;      // the daemon has the brace now
    this.#loopButton();
    if (!this.visible) return;
    this.#place();
    if (this.number !== this.rowsOf) this.#rows(); else this.sel.changed();
  }

  // ---- the take that is shown

  get dir() { return this.app.store.state?.session.dir ?? ""; }
  get number() { const t = this.app.store.transport; return t.state === "recording" ? t.recording_take : t.take; }
  // As the layout has it, but at the beginning of the timeline; null while the layout does not know it.
  get take() {
    const at = this.number ? this.store.take(this.number) : null;
    if (at !== this.takeOf) { this.takeOf = at; this.taken = at && { ...at, pos: 0 }; }
    return this.taken ?? null;
  }
  // Its length on the timeline
  get length() { const t = this.take; return t ? t.length * t.scale : 0; }
  // What is left of a track, in take frames: [[from, to], ...].  One that grows has no cuts yet.
  clips(track) { const t = this.take; return track.clips ??= t.live ? [[0, Infinity]] : clipsOf(t.length, track.cuts); }

  // The stored zoom belongs to one take of one session; another one starts with all of it in sight.
  #place() {
    const { transport: t } = this.app.store, { dir, number: n, take } = this, key = `${dir}#${n}`, s = this.saved;
    this.#none();
    if (this.placed === key) return;
    // the layout may not know the take yet, or still be that of the session before
    const known = !n || t.state === "recording" || (!!take && (take.length === t.length || Math.abs(this.length - t.length) < 2));
    this.sel.clear();
    if (known && n && s.dir === dir && s.take === n && s.fpp > 0 && !this.restored) {
      this.win.t0 = s.t0;
      this.win.fpp = s.fpp * (s.w > 0 ? s.w / this.win.w : 1);
      this.win.limit(this.total());
      this.restoreY = this.y = s.y;
    } else {
      // a take that has just begun gets the room of an empty one, not a page per blink
      const total = this.total();
      this.win.fit(t.state === "recording" && total < 60 * this.app.transport.rate ? 0 : total);
    }
    if (known) { this.placed = key; this.restored ||= n > 0; }
    this.dirty = true;
  }

  // Why there is nothing to see
  #none() {
    const { state, takes } = this.app.store, text = this.number ? "" : !state?.session.open ? "Open a session to see its takes." : takes.length ? "Choose a take." : "No takes yet. Arm tracks (R) and press REC.";
    setText($("arrNone"), text);
    $("arrNone").hidden = !text;
  }

  total() { return Math.max(this.length, this.playhead()?.end ?? 0); }

  // Where the transport is in the take: { frame, end } in timeline frames, or null.
  playhead() {
    if (!this.number) return null;
    const frame = this.app.transport.frame * (this.take?.scale ?? 1);
    return { frame, end: this.app.store.transport.state === "recording" ? Math.max(this.length, frame) : this.length };
  }

  // ---- the loop (PROTOCOL.md 5.4, transport.set): a brace on the ruler, in take frames at the daemon

  // The brace in timeline frames, [from, to], as it is being dragged or as the daemon has it; null
  // when there is none (or it lies beyond the take).
  loop() {
    if (this.loopDrag?.range) return this.loopDrag.range;
    const t = this.app.store.transport, k = this.take?.scale ?? 1;
    if (!this.take || !(t.loop_end > t.loop_start)) return null;
    const from = t.loop_start * k, to = Math.min(t.loop_end * k, this.length);
    return to > from ? [from, to] : null;
  }
  get loopOn() { return !!this.app.store.transport.loop && !!this.loop(); }
  // Whether the brace may be changed: a finished take is shown and nothing is recorded.
  get loopFree() { const t = this.take; return !!t && !t.live && !t.unfinished && this.app.store.transport.state !== "recording"; }
  #loopMin() { return (LOOP_MIN_MS / 1000) * this.store.layout.rate * 1.01; }

  // Sends a brace (timeline frames); on: the switch, or undefined to leave it.
  async setLoop(range, on) {
    const t = this.take;
    if (!t || !this.loopFree) return false;
    const m = { loop_start: Math.round(range[0] / t.scale), loop_end: Math.round(Math.min(range[1], this.length) / t.scale) };
    if (on !== undefined) m.loop = on;
    this.loopDrag = { range, sent: true };
    this.dirty = true;
    const ok = await this.app.run("transport.set", m, "Loop");
    if (!ok && this.loopDrag?.sent) { this.loopDrag = null; this.dirty = true; }
    return !!ok;
  }
  // The switch.  With no brace yet: the selection, or what is in sight, or the whole take.
  toggleLoop() {
    if (!this.loopFree) return;
    if (this.loop()) { this.app.run("transport.set", { loop: !this.app.store.transport.loop }, "Loop"); return; }
    this.setLoop(this.#loopDefault(), true);
  }
  // Ctrl + L: the selection becomes the loop, switched on (without one: the switch).
  loopSelection() {
    const { sel } = this;
    if (sel.to - sel.from >= this.#loopMin() && sel.ids().length) this.setLoop([sel.from, sel.to], true);
    else this.toggleLoop();
  }
  #loopDefault() {
    const { sel, win } = this, len = this.length;
    if (sel.ids().length && sel.to - sel.from >= this.#loopMin()) return [sel.from, sel.to];
    const a = clamp(win.t0, 0, len), b = clamp(win.t0 + win.span, 0, len);
    return this.visible && b - a >= this.#loopMin() && b - a < len * 0.98 ? [a, b] : [0, len];
  }
  #loopButton() {
    const b = $("arrLoop");
    if (!b) return;
    b.classList.toggle("on", this.loopOn);
    b.setAttribute("aria-pressed", this.loopOn);
    b.disabled = !this.loopFree;
  }

  // ---- strips

  update(state) {
    if (!this.visible) return;
    const wanted = new Map();
    const make = (kind, m, key = `${kind}:${m.id ?? 0}`) => {
      let h = this.heads.get(key);
      if (!h) { h = new Head(this, kind, m.id ?? 0, m, key.startsWith("group:")); this.heads.set(key, h); } else h.setModel(m);
      wanted.set(key, h);
      return h;
    };
    const tracks = new Map(state.tracks.map((t) => [t.id, make("track", t)]));
    const buses = state.buses.map((b) => make("bus", b, isGroup(b) ? `group:${b.id}` : undefined)), master = make("master", { name: "Master", ...state.master });
    for (const [k, h] of this.heads) if (!wanted.has(k)) { h.destroy(); this.heads.delete(k); }
    // as the mixer has them (layout A): a group's header, its tracks under it unless it hides them, the other tracks
    // where they are.  The group's lane is its own automation's: it has no clips, its tracks have theirs.
    const all = [], order = [], at = meterOffsets(state);
    for (const it of layout(state)) {
      if (it.track) { const h = tracks.get(it.track.id); h.inGroup(null); all.push(h); order.push(h); continue; }
      const g = this.heads.get(`group:${it.group.id}`), open = this.app.groups?.isOpen(it.group.id) ?? true, members = it.members.map((t) => tracks.get(t.id));
      for (const h of members) h.inGroup(it.group, open);
      g.showMembers(it.members, members);
      all.push(g, ...members);
      order.push(g, ...(open ? members : []));
    }
    for (const h of [...buses.filter((h) => !h.group), master]) { all.push(h); order.push(h); }
    for (const h of all) h.at = at.get(`${h.kind}:${h.id}`);
    if (all.some((h, i) => this.headBox.children[i] !== h.root)) all.forEach((h) => this.headBox.append(h.root));
    this.order = order;
    this.#rows();
    this.app.controls.tagAll();
    this.inserts();
  }

  // ---- the insert editor (inserts.js) under the view, for a header's FX

  #fxShown() { const { fx } = this.app; return fx?.isOpen && fx.sel ? `${fx.sel.t}:${fx.sel.id}` : ""; }
  // The strip's first slot with an effect, or its first; FX again closes the editor.
  openFx(head, focus) {
    const { fx, store } = this.app;
    if (this.#fxShown() === head.key) { fx.close(); return; }
    const used = Array.from({ length: store.limits.inserts }, (_, i) => i).find((i) => store.insert(head.kind, head.id, i));
    fx.open({ t: head.kind, id: head.id, slot: used ?? 0 }, { focus });
    this.#fxMark();
  }
  // After a state: a change of the inserts alone comes here only (main.js).
  inserts() { this.fxOn = this.#fxShown(); for (const h of this.heads.values()) h.fxShow(this.fxOn === h.key); }
  // Every frame: the editor opens and closes, and shows another strip, from either view.  Closed from inside
  // it, the focus comes back to FX (inserts.js gives it to the slot in the mixer, hidden here).
  #fxMark() {
    const on = this.#fxShown(), before = this.fxOn;
    if (on) this.fxFocus = this.app.fx.root.contains(document.activeElement);
    if (on === before) return;
    this.fxOn = on;
    for (const h of this.heads.values()) if (h.fx) h.fxShow(on === h.key);
    const a = document.activeElement;
    if (!on && this.fxFocus && (!a || a === document.body || !a.getClientRects().length)) {
      [...this.heads.values()].find((h) => h.fx && h.key === before)?.fx.focus({ preventScroll: true });
    }
    this.fxFocus = false;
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
    if (head.kind === "track") for (const b of sendBuses(s)) out.push({ p: "send", bus: b.id, label: `Send ${b.name}` });
    if (head.kind !== "master") out.push({ p: "pan" });
    out.push({ p: "mute" });
    if (head.kind !== "master") out.push({ p: "solo" });
    return out.map((x) => ({ ...x, key: head.k(x.p, x.bus), label: x.label ?? PARAM_LABEL[x.p] }));
  }
  // Changes anywhere in the take make a parameter "automated"
  moves(key) { return this.take?.autoKeys.get(key) ?? 0; }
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
  allLanes(on) { this.saved.open = on ? [...this.heads.values()].map((h) => h.key) : []; this.#rows(); this.#saveSoon(); }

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
    this.rowsOf = this.number;
    $("arrAuto").classList.toggle("on", this.heads.size > 0 && this.saved.open.length >= this.heads.size);
    this.scroll.scrollTop = this.restoreY ?? this.y;
    if (this.restoreY !== undefined) { this.y = this.scroll.scrollTop; this.restoreY = undefined; }
    this.app.controls.tagAll();
    this.sel.changed();
  }

  laneMenu(at, head) {
    const t = this.take, has = head.kind === "track" && t?.tracks.some((x) => x.id === head.id), { groups } = this.app;
    menu(at, [
      head.model.name,
      has && [`Delete from take ${t.take}`, () => { this.sel.track(head.id); this.sel.remove(); }, { danger: true, disabled: this.app.store.transport.state === "recording" }],
      ...(head.group ? groups.groupItems(head.id) : head.kind === "track" ? groups.trackItems(head.id) : []),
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
    $("arrLoop").onclick = () => this.toggleLoop();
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

  // The mouse selects.  The middle button and one finger move the picture, two fingers zoom, a
  // tap is a click.
  #pointer() {
    const p = new Map();
    let dist = 0, tap = null;
    const v = this.viewBox, at = (e) => { const r = v.getBoundingClientRect(); return [e.clientX - r.left, e.clientY - r.top]; };
    v.addEventListener("pointerdown", (e) => {
      if (e.button > 1) return;
      e.preventDefault();
      document.activeElement?.blur?.();                // the keys are the view's now, not the last button's
      try { v.setPointerCapture(e.pointerId); } catch { /* scripted */ }
      if (e.pointerType !== "touch" && e.button === 0) { this.sel.down(...at(e), e); return; }
      p.set(e.pointerId, { x: e.clientX, y: e.clientY });
      tap = p.size === 1 && e.pointerType === "touch" ? { x: e.clientX, y: e.clientY } : null;
      if (p.size === 2) { const [a, b] = [...p.values()]; dist = Math.abs(a.x - b.x); }
      v.classList.add("grab");
    });
    v.addEventListener("pointermove", (e) => {
      if (this.sel.drag) { this.sel.move(...at(e)); return; }
      const q = p.get(e.pointerId);
      if (!q) return;
      const dx = e.clientX - q.x, dy = e.clientY - q.y;
      if (tap && Math.hypot(e.clientX - tap.x, e.clientY - tap.y) > 8) tap = null;
      if (p.size === 1) {
        if (dx) this.scrollX(-dx);
        if (dy) this.scrollY(-dy);
      } else {
        const others = [...p.entries()].find(([id]) => id !== e.pointerId)[1];
        const now = Math.abs(e.clientX - others.x);
        if (now > 10 && dist > 10) { this.zoomAt(at({ clientX: (e.clientX + others.x) / 2, clientY: 0 })[0], dist / now); dist = now; }
      }
      q.x = e.clientX;
      q.y = e.clientY;
    });
    const up = (e) => {
      if (e.type === "pointerup") { this.sel.up(); if (tap && p.has(e.pointerId)) this.sel.click(...at(e)); } else this.sel.cancel();
      tap = null;
      p.delete(e.pointerId);
      if (!p.size) v.classList.remove("grab");
    };
    for (const t of ["pointerup", "pointercancel", "lostpointercapture"]) v.addEventListener(t, up);
    v.addEventListener("contextmenu", (e) => { e.preventDefault(); if (e.pointerType !== "touch") this.sel.context(...at(e), { x: e.clientX, y: e.clientY }); });
  }

  // The ruler: a press asks the transport to move there (PROTOCOL.md 5.4, 9.6).  Its top strip holds the
  // loop brace, as in Ableton Live: drag in it to draw a loop, drag the brace to move it, its ends to
  // change it; a click on the brace switches the loop on and off.
  #ruler() {
    const r = this.ruler, xOf = (e) => e.clientX - r.getBoundingClientRect().left;
    const frame = (e) => clamp(this.win.frame(xOf(e)), 0, Math.max(0, this.total() - 1));
    const inStrip = (e) => e.clientY - r.getBoundingClientRect().top < LOOP_H && this.loopFree;
    let to = 0, g = null;
    const move = (e) => {
      if (g) { this.#loopMove(g, xOf(e)); return; }
      to = frame(e);
      this.#showMark(to);
    };
    drag(r, {
      start: (e) => {
        r.focus?.({ preventScroll: true });
        const x = xOf(e), kind = inStrip(e) ? loopHit(this.win, this.loop(), x) ?? "new" : null;
        g = kind && { kind, x, at: kind === "new" ? this.#loopSnap(this.win.frame(x)) : this.win.frame(x), was: this.loop(), moved: false };
        if (!g) move(e);
      },
      move,
      end: (done) => {
        const d = g;
        g = null;
        if (d) { this.#loopEnd(d, done); return; }
        this.#showMark(null);
        if (done) this.goTo(to);
      },
    });
    r.addEventListener("pointermove", (e) => {
      if (g) return;
      const hit = inStrip(e) ? loopHit(this.win, this.loop(), xOf(e)) : null;
      r.style.cursor = !inStrip(e) ? "" : hit === "start" || hit === "end" ? "ew-resize" : hit === "move" ? "grab" : "crosshair";
    });
  }
  // A frame snapped to what a brace likes to meet: the take's ends, the playhead, the selection.
  #loopSnap(frame) {
    const len = this.length, edges = [0, len], p = this.playhead(), { sel } = this;
    if (p) edges.push(p.frame);
    if (sel.ids().length) edges.push(sel.from, sel.to);
    return clamp(snapTo(frame, edges, 6 * this.win.fpp), 0, len);
  }
  #loopMove(g, x) {
    if (!g.moved && Math.abs(x - g.x) < DRAG_PX) return;
    g.moved = true;
    let at = this.#loopSnap(this.win.frame(x));
    if (g.kind === "move") {
      // the brace snaps by whichever of its ends is nearer to something
      const d = this.win.frame(x) - g.at, a = this.#loopSnap(g.was[0] + d) - g.was[0], b = this.#loopSnap(g.was[1] + d) - g.was[1];
      at = g.at + (Math.abs(a - d) <= Math.abs(b - d) ? a : b);
    }
    this.loopDrag = { range: loopDragged(g.kind, g.was, g.at, at, this.length, this.#loopMin()) };
    this.dirty = true;
  }
  #loopEnd(g, done) {
    const d = this.loopDrag;
    if (!d?.sent) this.loopDrag = null;
    this.dirty = true;
    if (!done) return;
    if (!g.moved) {
      // a click: on the brace the switch; beside it, as on the rest of the ruler, a seek
      if (g.kind === "move") this.toggleLoop();
      else if (g.kind === "new") this.goTo(this.win.frame(g.x));
      return;
    }
    if (d?.range && d.range[1] - d.range[0] >= this.#loopMin() * 0.99) this.setLoop(d.range, g.kind === "new" ? true : undefined);
  }
  #showMark(f) { this.mark.hidden = f === null; if (f !== null) this.mark.style.transform = `translateX(${this.win.x(f).toFixed(1)}px)`; }

  async goTo(frame) {
    const t = this.take;
    if (this.app.store.transport.state === "recording") { toast("The position cannot be changed while recording", "warning"); return; }
    if (!t) return;
    if (t.unfinished) { toast(`Take ${t.take} is not finished`, "warning"); return; }
    await this.app.run("transport.seek", { frame: Math.round(clamp(frame / t.scale, 0, t.length)) }, "Seek");
  }

  // ---- the whole take in one line: scroll bar and map

  #overview() {
    const box = this.over = $("arrOver");
    this.overWin = $("arrOverWin");
    let grab = 0;
    const frame = (e) => { const r = box.getBoundingClientRect(); return ((e.clientX - r.left) / r.width) * this.total(); };
    const move = (e) => { this.win.t0 = frame(e) - grab; this.win.limit(this.total()); this.moved(); };
    drag(box, {
      start: (e) => {
        const f = frame(e), inside = f >= this.win.t0 && f <= this.win.t0 + this.win.span;
        grab = inside ? f - this.win.t0 : this.win.span / 2;
        this.unfollow();
        move(e);
      },
      move,
    });
  }
  #drawOverview() {
    const total = Math.max(1, this.total()), t = this.take, sig = t ? `${t.take}:${t.live ? "l" : Math.round(this.length)}:${total}` : "";
    if (sig !== this.overSig) {
      this.overSig = sig;
      this.over.querySelectorAll("i.ot").forEach((n) => n.remove());
      if (t) {
        const n = el("i", `ot${t.live ? " live" : ""}`);
        n.style.left = "0";
        n.style.width = `${((100 * (t.live ? total : this.length)) / total).toFixed(3)}%`;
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
      case "l": case "L": this.toggleLoop(); break;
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
    for (const h of this.order) if (h.at !== undefined) h.meters.push(f.levels, h.at, now);
  }

  // ---- every animation frame

  tick(now, dt) {
    if (!this.visible || !this.raster) return;
    const live = now - this.lastFrame < METER_NO_DATA_MS;
    for (const h of this.heads.values()) h.meters.tick(now, dt, live);
    this.#fxMark();
    const t = this.app.store.transport, moving = t.state !== "stopped", total = this.total();
    if (moving && this.saved.follow) this.followNow(false);
    const p = this.playhead(), x = p ? this.win.x(p.frame) : -1;
    const tx = x >= -1 && x <= this.win.w + 1 ? `translateX(${x.toFixed(1)}px)` : "none";
    if (tx !== this.lineAt) { this.lineAt = tx; this.line.hidden = tx === "none"; if (tx !== "none") this.line.style.transform = tx; }
    // recording: the clips grow, and the newest tiles are asked for again
    if (t.state === "recording" && now - this.lastDraw > LIVE_DRAW_MS) this.dirty = true;
    this.sel.tick();
    if (this.take && !this.take.live && this.take.tracks.some((s) => s.peaks === "building") && now - this.lastDraw > 1000) this.dirty = true;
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

    // the lanes' ground (lighter under the loop), then the time grid, then what is recorded
    const inSight = (y, h) => y + h > this.y && y < this.y + H / dpr;
    const loop = this.loop(), on = this.loopOn || !!this.loopDrag;
    const lx0 = loop && on ? clamp(Math.round(win.x(loop[0]) * dpr), 0, W) : 0, lx1 = loop && on ? clamp(Math.round(win.x(loop[1]) * dpr), 0, W) : 0;
    if (lx1 > lx0) r.rect(lx0, 0, lx1, H, c.loopBg);
    for (const row of this.rows) {
      for (const l of row.lanes) {
        if (!inSight(l.y, AUTO_H)) continue;
        r.rect(0, S(l.y - this.y), W, S(l.y - this.y + AUTO_H), c.auto);
        if (lx1 > lx0) r.rect(lx0, S(l.y - this.y), lx1, S(l.y - this.y + AUTO_H), c.autoLoop);
      }
    }
    const grid = ticks(win, rate);
    for (const g of grid) r.vline(Math.round(g.x * dpr), 0, H, g.label ? c.major : c.grid);

    const take = this.take, s = take && this.#onScreen(take, per, W);
    const solo = this.#soloed();
    for (const row of this.rows) {
      if (inSight(row.y, row.h)) {
        const y0 = S(row.y - this.y), y1 = S(row.y - this.y + row.h);
        const track = row.head.kind === "track" && take?.tracks.find((x) => x.id === row.head.id);
        if (track) for (const [from, to] of this.clips(track)) {
          const c1 = this.#onScreen(take, per, W, from, to);
          if (c1) this.#clip(c1, track, row, y0 + dpr, y1 - dpr - 1, texts, solo);
        }
        r.rect(0, y1 - 1, W, y1, c.row);
      }
      for (const l of row.lanes) {
        if (!inSight(l.y, AUTO_H)) continue;
        const y0 = S(l.y - this.y), y1 = S(l.y - this.y + AUTO_H);
        if (l.p === "gain" || l.p === "send" || l.p === "pan") { const zy = y0 + 1 + (1 - this.#norm(l.p, 0)) * (y1 - y0 - 2 * dpr - 2); r.rect(0, zy, W, zy + 1, c.zero); }
        if (s) this.#lane(s, l, y0, y1, texts);
        r.rect(0, y1 - 1, W, y1, c.row);
      }
    }
    if (loop && on) for (const f of loop) { const x = Math.round(win.x(f) * dpr); if (x >= 0 && x < W) r.vline(Math.min(x, W - 1), 0, H, c.loopEdge); }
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
    this.#loopButton();
    this.sel.draw();
    store.endFrame();
    setText($("arrSpan"), this.#spanText());
    const ms = performance.now() - begin;
    this.stats.draws++;
    this.stats.ms += ms;
    this.stats.worst = Math.max(this.stats.worst, ms);
  }

  #spanText() {
    const n = this.sel.ids().length, s = (n ? this.sel.to - this.sel.from : this.win.span) / this.store.layout.rate;
    const what = n ? `selected on ${n} track${n === 1 ? "" : "s"}` : "in view";
    return s >= 60 ? `${fmtTime(s * 1000, 1000, false)} ${what}` : s >= 1 ? `${s.toFixed(2)} s ${what}` : `${(s * 1000).toFixed(2)} ms ${what}`;
  }

  #soloed() { const { store } = this.app; return [...this.heads.values()].some((h) => h.kind === "track" && store.value(h.k("solo"))); }

  // The part of the take (of its frames lo .. hi) that is in sight, in device pixels, or null.
  #onScreen(t, per, W, lo = 0, hi = Infinity) {
    const end = Math.min(hi * t.scale, t.live ? this.total() : this.length);
    const x0 = Math.round((lo * t.scale - this.win.t0) / per), x1 = Math.round((end - this.win.t0) / per);
    if (x1 < 0 || x0 > W) return null;
    const a = Math.max(0, x0), b = Math.min(W, Math.max(x1, x0 + 1));
    // take frames at pixel a, and per pixel
    return { t, x0, x1, a, count: b - a, from: (this.win.t0 + a * per) / t.scale, per: per / t.scale };
  }

  // The level at which a whole take is a tile or two: kept loaded, so that there is always
  // something to show while the right tiles are on their way; and the levels that may stand in.
  #standIns(s, kk) {
    const all = clamp(Math.ceil(Math.log2(Math.max(1, s.t.length / TILE))), 0, MAX_K);
    return { all: all > kk ? all : -1, ups: [1, 2, 3, 4, all - kk].filter((u, i, a) => u > 0 && a.indexOf(u) === i) };
  }

  #clip(s, track, row, y0, y1, texts, solo) {
    const { t } = s, { raster: r, c, store, dpr } = this;
    if (s.count <= 0) return;
    const title = y1 - y0 > 34 * dpr ? Math.round(TITLE_H * dpr) : 0;
    r.rect(s.a, y0, s.a + s.count, y1, c.clip);
    if (title) r.rect(s.a, y0, s.a + s.count, y0 + title, t.live ? c.live : c.title);
    const muted = !this.app.store.value(row.head.k("solo")) && (!!this.app.store.value(row.head.k("mute")) || solo);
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
    const tr = this.app.store.transport, off = !t.live && (!tr.automation || this.app.store.muted.has(l.key));       // not heard
    r.envelope(s.a, y0, y1, this.lo, this.hi, s.count, off ? c.envOff : c.env, off ? c.underOff : c.under, Math.max(1, Math.round(1.5 * dpr)), off ? c.bandOff : c.band);
  }

  #drawRuler(grid) {
    const g = this.rctx, { c, dpr } = this, W = this.ruler.width, H = this.ruler.height, top = Math.round(LOOP_H * dpr);
    g.fillStyle = c.surface;
    g.fillRect(0, 0, W, H);
    g.fillStyle = c.lineCss;
    g.fillRect(0, H - 1, W, 1);
    g.font = `${Math.round(10 * dpr)}px ${c.font}`;
    g.textBaseline = "top";
    for (const t of grid) {
      const x = Math.round(t.x * dpr);
      g.fillStyle = t.label ? c.muted : c.lineCss;
      g.fillRect(x, t.label ? top + (H - top) * 0.4 : top + (H - top) * 0.7, 1, H);
      if (t.label) { g.fillStyle = c.text; g.fillText(t.label, x + 4 * dpr, top + 2 * dpr); }
    }
    // the loop brace: bright when the loop is on, grey when it is off
    const loop = this.loop();
    if (!loop) return;
    const a = Math.round(this.win.x(loop[0]) * dpr), b = Math.round(this.win.x(loop[1]) * dpr), on = this.loopOn || !!this.loopDrag;
    if (b < 0 || a > W) return;
    g.fillStyle = on ? c.accentCss : c.muted;
    g.globalAlpha = on ? 1 : 0.55;
    g.fillRect(a, Math.round(1 * dpr), Math.max(1, b - a), top - Math.round(2 * dpr));
    g.globalAlpha = 1;
    g.fillStyle = c.surface;
    for (const x of [a + Math.round(2 * dpr), b - Math.round(3 * dpr)]) if (b - a > 10 * dpr) g.fillRect(x, Math.round(3 * dpr), Math.max(1, Math.round(dpr)), top - Math.round(6 * dpr));
  }
}
