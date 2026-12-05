// What is selected in the arrangement view, as in Ableton Live: a stretch of time on one or more
// tracks.  Click a clip for the clip, a track's header for all of the track, drag for a range.
// Delete removes it from the take (the daemon writes it down, the files stay: PROTOCOL.md 5.4).

import { clamp } from "./levels.js";
import { clipAt, snapTo } from "./timeline.js";
import { $, el, menu, toast } from "./ui.js";

const DRAG_PX = 4;                                  // less is a click
const SNAP_PX = 6;

export class Selection {
  constructor(view) {
    this.view = view;
    this.app = view.app;
    this.box = $("arrSel");
    this.from = this.to = 0;                          // frames on the view's timeline
    this.tracks = new Set();                          // track ids
    this.drag = null;
    $("arrDel").onclick = () => this.remove();
    $("arrUndo").onclick = () => this.step("take.undo");
    $("arrRedo").onclick = () => this.step("take.redo");
    this.#heads();
  }

  // ---- what it holds

  get empty() { return !this.ids().length; }
  // the selected tracks that the shown take has and the session still has, top to bottom
  ids() {
    if (!(this.to > this.from)) return [];
    return this.#trackRows().filter((r) => this.tracks.has(r.head.id)).map((r) => r.head.id);
  }
  #trackRows() { const t = this.view.take; return t ? this.view.rows.filter((r) => r.head.kind === "track" && t.tracks.some((x) => x.id === r.head.id)) : []; }

  set(from, to, ids) {
    this.from = clamp(Math.min(from, to), 0, this.view.length);
    this.to = clamp(Math.max(from, to), 0, this.view.length);
    this.tracks = new Set(ids);
    this.changed();
  }
  clear() { this.set(0, 0, []); }
  all() { this.set(0, this.view.length, this.#trackRows().map((r) => r.head.id)); }

  // all of a track; with Shift the tracks up to it, with Ctrl one more or one less
  track(id, e = {}) {
    if (!this.#trackRows().some((r) => r.head.id === id)) { this.clear(); return; }
    const had = this.ids();
    if ((e.ctrlKey || e.metaKey) && had.length) this.#toggle(id);
    else this.set(0, this.view.length, e.shiftKey && had.length ? this.#between([...had, id]) : [id]);
  }
  #toggle(id) { const s = new Set(this.ids()); if (s.has(id)) s.delete(id); else s.add(id); this.set(this.from, this.to, s); }
  // every track from the topmost to the lowest of these
  #between(ids) {
    const rows = this.#trackRows().map((r) => r.head.id), at = ids.map((id) => rows.indexOf(id)).filter((i) => i >= 0);
    return at.length ? rows.slice(Math.min(...at), Math.max(...at) + 1) : [];
  }

  // Buttons, headers, and the next frame of the picture.
  changed() {
    const t = this.view.take, ids = new Set(this.ids()), still = this.app.store.transport.state !== "recording" && !!t && !t.unfinished;
    $("arrDel").disabled = !ids.size || !still;
    $("arrUndo").disabled = !t?.undo || !still;
    $("arrRedo").disabled = !t?.redo || !still;
    for (const h of this.view.heads.values()) h.root.classList.toggle("sel", h.kind === "track" && ids.has(h.id));
    this.view.exportAudio?.changed();
    this.view.dirty = true;
  }

  // ---- what it does

  async remove() {
    const t = this.view.take, ids = this.ids();
    if (!t || !ids.length) return;
    if ($("arrDel").disabled) { toast("Nothing can be deleted while recording", "warning"); return; }
    const from = Math.floor(this.from / t.scale), to = Math.min(t.length, Math.ceil(this.to / t.scale));
    await this.app.run("take.cut", { take: t.take, from, to, tracks: ids }, "Delete");
  }
  async step(op) {
    const t = this.view.take, b = $(op === "take.undo" ? "arrUndo" : "arrRedo");
    if (t && !b.disabled) await this.app.run(op, { take: t.take }, op === "take.undo" ? "Undo" : "Redo");
  }

  // Keys with and without Ctrl (Cmd); true when it was one of these.
  key(e) {
    const k = e.key.toLowerCase();
    if (e.altKey) return false;
    if (e.ctrlKey || e.metaKey) {
      if (k === "z") this.step(e.shiftKey ? "take.redo" : "take.undo");
      else if (k === "y") this.step("take.redo");
      else if (k === "a") this.all();
      else if (k === "l") this.view.loopSelection();
      else return false;
      return true;
    }
    if (e.key === "Delete" || e.key === "Backspace") { this.remove(); return true; }
    if (e.key === "Escape" && !this.empty) { this.clear(); return true; }
    return false;
  }

  menu(at) {
    const t = this.view.take, ids = this.ids();
    if (!t) return;
    menu(at, [
      ids.length ? `${ids.length} track${ids.length === 1 ? "" : "s"}` : this.app.store.takeName(t.take),
      ["Delete", () => this.remove(), { danger: true, disabled: $("arrDel").disabled }],
      ["Undo", () => this.step("take.undo"), { disabled: $("arrUndo").disabled }],
      ["Redo", () => this.step("take.redo"), { disabled: $("arrRedo").disabled }],
      ["Select everything", () => this.all()],
      ["Loop this (Ctrl + L)", () => this.view.loopSelection(), { disabled: !this.view.loopFree || !ids.length }],
      // the tracks, not the stretch of time: a group is the mixer's
      ids.length && ["Group these tracks…", () => this.app.groups.create(ids), { disabled: this.app.store.transport.state === "recording" || this.app.groups.full }],
    ]);
  }

  // ---- the mouse on the lanes (x, y: pixels in the view)

  #row(y) { const at = y + this.view.y; return this.view.rows.find((r) => at >= r.y && at < r.y + r.h + r.lanes.length * this.view.autoH) ?? null; }
  #clip(row, x) {
    const t = this.view.take, track = row?.head.kind === "track" && t?.tracks.find((k) => k.id === row.head.id);
    const c = track ? clipAt(this.view.clips(track), this.view.win.frame(x) / t.scale) : null;
    return c && { from: c[0] * t.scale, to: Math.min(c[1] * t.scale, this.view.length) };
  }
  #snap(x) {
    const v = this.view, t = v.take, p = v.playhead(), edges = [0, v.length];
    if (p) edges.push(p.frame);
    for (const k of t?.tracks ?? []) for (const c of k.cuts ?? []) edges.push(c[0] * t.scale, c[1] * t.scale);
    return clamp(snapTo(v.win.frame(x), edges, SNAP_PX * v.win.fpp), 0, v.length);
  }

  down(x, y, e) {
    this.drag = { x, y, at: this.#snap(x), row: this.#row(y), moved: false, e };
  }
  move(x, y) {
    const d = this.drag;
    if (!d) return;
    d.lastX = x;
    d.lastY = y;
    if (!d.moved && Math.abs(x - d.x) < DRAG_PX) return;
    d.moved = true;
    this.#range(x, y);
  }
  #range(x, y) {
    const d = this.drag, rows = this.view.rows, i = rows.indexOf(d.row), bottom = rows.length - 1;
    const now = this.#row(y), j = now ? rows.indexOf(now) : y < 0 ? 0 : bottom;
    const [a, b] = i < 0 ? [1, 0] : [Math.min(i, j), Math.max(i, j)], ids = new Set(this.#trackRows().map((r) => r.head.id));
    this.set(d.at, this.#snap(x), rows.slice(a, b + 1).filter((r) => r.head.kind === "track" && ids.has(r.head.id)).map((r) => r.head.id));
  }
  up() {
    const d = this.drag;
    this.drag = null;
    if (d && !d.moved) this.click(d.x, d.y, d.e);
  }
  cancel() { this.drag = null; }
  click(x, y, e = {}) {
    const row = this.#row(y), c = this.#clip(row, x), had = this.ids();
    if (e.shiftKey && had.length && row) {
      const f = this.#snap(x), to = c ?? { from: f, to: f };
      this.set(Math.min(this.from, to.from), Math.max(this.to, to.to), this.#between([...had, row.head.id]));
    } else if ((e.ctrlKey || e.metaKey) && had.length && c) this.#toggle(row.head.id);
    else if (c) this.set(c.from, c.to, [row.head.id]);
    else this.clear();
  }
  // the right button: on something that is not selected it selects that first
  context(x, y, at) {
    const row = this.#row(y), f = this.view.win.frame(x);
    if (!(row && f >= this.from && f < this.to && this.ids().includes(row.head.id))) this.click(x, y);
    this.menu(at);
  }
  // a range that is dragged beyond the edge takes the picture along
  tick() {
    const d = this.drag, w = this.view.win.w;
    if (!d?.moved || (d.lastX >= 0 && d.lastX <= w)) return;
    this.view.scrollX(clamp(d.lastX < 0 ? d.lastX : d.lastX - w, -60, 60) / 3);
    this.#range(clamp(d.lastX, 0, w), d.lastY);
  }

  #heads() {
    this.view.headBox.addEventListener("click", (e) => {
      const root = e.target.closest(".ahead");
      if (!root || e.target.closest("button, select, .agrip, .alane")) return;
      const h = [...this.view.heads.values()].find((k) => k.root === root);
      if (h?.kind === "track") this.track(h.id, e); else this.clear();
    });
  }

  // ---- the picture: one pale box per track, over the canvas

  draw() {
    const v = this.view, ids = new Set(this.ids()), x0 = clamp(v.win.x(this.from), -4, v.win.w + 4), x1 = clamp(v.win.x(this.to), -4, v.win.w + 4);
    const rows = ids.size && x1 > x0 ? v.rows.filter((r) => ids.has(r.head.id) && r.head.kind === "track" && r.y + r.h > v.y && r.y < v.y + v.scroll.clientHeight) : [];
    while (this.box.children.length < rows.length) this.box.append(el("i"));
    while (this.box.children.length > rows.length) this.box.lastChild.remove();
    rows.forEach((r, i) => { this.box.children[i].style.cssText = `left:${x0.toFixed(1)}px;width:${Math.max(1, x1 - x0).toFixed(1)}px;top:${r.y - v.y}px;height:${r.h - 1}px`; });
  }
}
