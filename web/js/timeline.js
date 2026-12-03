// The arithmetic of the arrangement view: the visible stretch of the timeline, the ruler, and
// what a pixel column of a waveform or an automation curve looks like.  No DOM in here;
// tests/web/ runs it in Node.
//
// Positions are session frames (the unit of PROTOCOL.md 9.1), as doubles.  Pixels are CSS
// pixels for layout and device pixels for what is drawn into a buffer.

import { clamp } from "./levels.js";

export const TILE = 1024;                          // columns per tile of peaks or automation
export const MIN_FPP = 0.02;                       // frames per CSS pixel: 32 frames on 1600 pixels
export const MAX_K = 30;
const SMALLEST = 60 * 48000;                       // an empty timeline shows a minute
export const AUTO_MIN_K = 6;                       // automation tiles: never finer than 64 frames a column

// ---- the window on the timeline

export class Window {
  constructor() { this.t0 = 0; this.fpp = 1000; this.w = 1000; }
  get span() { return this.w * this.fpp; }
  x(frame) { return (frame - this.t0) / this.fpp; }
  frame(x) { return this.t0 + x * this.fpp; }

  // total: the length of the timeline; a little air stays to the right of it (the same at
  // every zoom, so zooming in never moves what is under the pointer)
  #air(total) { return Math.max(total, SMALLEST) * 1.08; }
  limit(total) {
    this.fpp = clamp(this.fpp, MIN_FPP, Math.max(this.#air(total) / this.w, MIN_FPP));
    this.t0 = clamp(this.t0, 0, Math.max(0, this.#air(total) - this.span));
  }
  // keeps the frame under x where it is
  zoom(x, factor, total) {
    const at = this.frame(x);
    this.fpp = clamp(this.fpp * factor, MIN_FPP, Math.max(this.#air(total) / this.w, MIN_FPP));
    this.t0 = at - x * this.fpp;
    this.limit(total);
  }
  fit(total) { this.t0 = 0; this.fpp = (total > 0 ? Math.max(total * 1.005, 4800) : SMALLEST) / Math.max(1, this.w); this.limit(total); }
}

// Columns of 2^k frames: the coarsest that are not wider than a device pixel (0..30).
export const levelFor = (framesPerDevicePixel) => clamp(Math.floor(Math.log2(Math.max(framesPerDevicePixel, 1e-9))), 0, MAX_K);

// ---- the ruler

const STEPS = [1e-4, 2e-4, 5e-4, 1e-3, 2e-3, 5e-3, 0.01, 0.02, 0.05, 0.1, 0.2, 0.5, 1, 2, 5, 10, 15, 30, 60, 120, 300, 600, 900, 1800, 3600, 7200, 14400, 21600, 43200, 86400, 172800, 604800];

// "1:02:03", with as many decimals as the step needs
export function fmtRuler(seconds, step) {
  const digits = step >= 1 ? 0 : step >= 0.1 ? 1 : step >= 0.01 ? 2 : step >= 0.001 ? 3 : 4;
  const scale = 10 ** digits, total = Math.round(seconds * scale), s = Math.floor(total / scale), frac = total - s * scale;
  const h = Math.floor(s / 3600), m = Math.floor(s / 60) % 60, hms = `${h}:${String(m).padStart(2, "0")}:${String(s % 60).padStart(2, "0")}`;
  return digits ? `${hms}.${String(frac).padStart(digits, "0")}` : hms;
}

// [{ x, label | null }]: labelled lines at least `gap` pixels apart, short ones between them
export function ticks(win, rate, gap = 96) {
  const spp = win.fpp / rate, step = STEPS.find((s) => s / spp >= gap) ?? STEPS[STEPS.length - 1];
  const parts = [5, 4, 3, 2].find((n) => step / n / spp >= 9 && Math.abs(STEPS.find((s) => s >= step / n * 0.999) - step / n) < step * 1e-6) ?? 1;
  const small = step / parts, out = [];
  const from = Math.ceil(win.t0 / rate / small - 1e-6);
  for (let i = from; ; i++) {
    const s = i * small, x = (s * rate - win.t0) / win.fpp;
    if (x > win.w + 60) break;
    out.push({ x, label: i % parts === 0 ? fmtRuler(s, step) : null });
    if (out.length > 4000) break;
  }
  return out;
}

// ---- pixel columns of a waveform
//
// tiles: what `get(level, index)` returns, or undefined:  { n, ch, d: Int16Array }  with
// d[(column * ch + channel) * 2 + (0 = min | 1 = max)]; a column without audio has min > max.
//
// Fills lo[], hi[] (per pixel, from pixel 0) for one channel.  `from` and `perPixel` are take
// frames at pixel 0 and per pixel.  Where the tiles of level k are not there yet a coarser one
// stands in: the levels k + ups[...] are tried in turn.  Returns false when nothing at all was
// known.
const UPS = [1, 2, 3, 4, 5, 6, 7, 8];
export function waveColumns(get, k, channel, from, perPixel, count, lo, hi, ups = UPS) {
  const cols = 2 ** k;
  let any = false;
  for (let x = 0; x < count; x++) {
    const a = (from + x * perPixel) / cols, b = (from + (x + 1) * perPixel) / cols;
    let mn = 32767, mx = -32768, c = Math.floor(a), end = Math.max(c, Math.ceil(b) - 1), level = k, scale = 1;
    let t = c < 0 ? undefined : get(k, Math.floor(c / TILE));
    for (let u = 0; !t && c >= 0 && u < ups.length; u++) {
      level = k + ups[u];
      scale = 2 ** ups[u];
      const w = Math.floor(c / scale);
      t = get(level, Math.floor(w / TILE));
      if (t) { c = w; end = Math.floor(end / scale); }
    }
    if (!t) { lo[x] = 32767; hi[x] = -32768; continue; }
    let ti = Math.floor(c / TILE);
    for (; c <= end; c++) {
      if (Math.floor(c / TILE) !== ti) { ti = Math.floor(c / TILE); t = get(level, ti); if (!t) break; }
      const i = ((c & 1023) * t.ch + Math.min(channel, t.ch - 1)) * 2;
      if (i + 1 >= t.d.length) continue;
      if (t.d[i] <= t.d[i + 1]) { if (t.d[i] < mn) mn = t.d[i]; if (t.d[i + 1] > mx) mx = t.d[i + 1]; }
    }
    lo[x] = mn;
    hi[x] = mx;
    if (mn <= mx) any = true;
  }
  return any;
}

// Where a pixel is narrower than a frame the waveform is a line from sample to sample:
// values -32768..32767 at the left edge of every pixel, or NaN.
export function sampleLine(get, channel, from, perPixel, count, out) {
  const at = (f) => {
    if (f < 0) return NaN;
    const t = get(0, Math.floor(f / TILE));
    if (!t) return NaN;
    const i = ((f & 1023) * t.ch + Math.min(channel, t.ch - 1)) * 2;
    return i + 1 < t.d.length && t.d[i] <= t.d[i + 1] ? (t.d[i] + t.d[i + 1]) / 2 : NaN;
  };
  for (let x = 0; x < count; x++) {
    const f = from + x * perPixel, n = Math.floor(f), v = at(n), next = at(n + 1);
    out[x] = Number.isNaN(next) ? v : v + (next - v) * (f - n);
  }
}

// ---- pixel columns of an automation curve
//
// A tile is what the daemon sends for 1024 columns (tiles.js):
//   { mode: 0 } no such parameter;  { mode: 1, start, ev: Float64Array frame,value,... };
//   { mode: 2, d: Float32Array min,max,last per column }.
// lo[], hi[]: the lowest and highest value inside each pixel, NaN where it is not known.
export function autoColumns(get, k, from, perPixel, count, lo, hi, ups = UPS) {
  const size = 2 ** k, tileFrames = TILE * size;
  let t, ti = -2, level = k, at = 0, ev = null, value = NaN;
  for (let x = 0; x < count; x++) {
    const a = from + x * perPixel, b = a + perPixel;
    if (a < 0) { lo[x] = hi[x] = NaN; continue; }
    const i = Math.floor(a / tileFrames);
    if (i !== ti) {
      ti = i;
      level = k;
      t = get(k, i);
      for (let u = 0; !t && u < ups.length; u++) { level = k + ups[u]; t = get(level, Math.floor(i / 2 ** ups[u])); }
      ev = t && t.mode === 1 ? t.ev : null;
      at = 0;
      value = t ? t.start : NaN;
    }
    if (!t || t.mode === 0) { lo[x] = hi[x] = NaN; continue; }
    if (ev) {
      while (at < ev.length && ev[at] <= a) { value = ev[at + 1]; at += 2; }
      let mn = value, mx = value;
      for (let e = at; e < ev.length && ev[e] < b; e += 2) { const v = ev[e + 1]; if (!(v >= mn)) mn = v; if (!(v <= mx)) mx = v; }
      lo[x] = mn;
      hi[x] = mx;
      continue;
    }
    const cs = 2 ** level, first = Math.floor(a / cs), last = Math.max(first, Math.ceil(b / cs) - 1);
    let mn = Infinity, mx = -Infinity;
    for (let c = first; c <= last; c++) {
      const o = (c - Math.floor(c / TILE) * TILE) * 3;
      if (Math.floor(c / TILE) !== Math.floor(first / TILE)) break;            // the next tile does its own part
      const lov = t.d[o], hiv = t.d[o + 1];
      if (lov < mn) mn = lov;
      if (hiv > mx) mx = hiv;
    }
    lo[x] = mn <= mx ? mn : NaN;
    hi[x] = mn <= mx ? mx : NaN;
  }
}

// ---- clips: what is left of a track when its cuts are taken out (PROTOCOL.md 9.1)

// cuts: [[from, to], ...] ascending and apart.  Returns the same of what is between them.
export function clipsOf(length, cuts = []) {
  const out = [];
  let at = 0;
  for (const [from, to] of cuts) {
    if (from >= length) break;
    if (from > at) out.push([at, from]);
    at = Math.max(at, to);
  }
  if (at < length) out.push([at, length]);
  return out;
}
export const clipAt = (clips, frame) => clips.find(([from, to]) => frame >= from && frame < to) ?? null;

// The nearest of `edges` that is not further from `frame` than `within`, or the frame itself.
export function snapTo(frame, edges, within) {
  let best = frame, d = within;
  for (const e of edges) if (Math.abs(e - frame) <= d) { d = Math.abs(e - frame); best = e; }
  return best;
}

// ---- the loop brace (on the ruler, as in Ableton Live's arrangement)

// What a press at x (CSS pixels) on the brace's strip takes hold of: "start" or "end" (an edge),
// "move" (the brace), or null (outside it: a new brace is drawn there).  loop: [from, to] in
// timeline frames, or null.  An edge is caught within `edge` pixels, but never more than a third of
// a short brace, so that a short one can still be moved.
export function loopHit(win, loop, x, edge = 5) {
  if (!loop || !(loop[1] > loop[0])) return null;
  const a = win.x(loop[0]), b = win.x(loop[1]), near = Math.min(edge, (b - a) / 3);
  if (x >= a - edge && x <= a + near) return "start";
  if (x >= b - near && x <= b + edge) return "end";
  return x > a && x < b ? "move" : null;
}

// The brace while it is dragged: [from, to], from < to, inside 0 .. total and at least `min`
// frames long when the total allows it.  kind: what loopHit said ("new" for null); was: the brace
// when the drag began; from: the frame it began on; at: the frame it is on now.
export function loopDragged(kind, was, from, at, total, min) {
  const fit = (a, b) => [clamp(a, 0, total), clamp(b, 0, total)];
  min = Math.min(min, total);
  switch (kind) {
    case "start": return fit(Math.min(at, was[1] - min), was[1]);
    case "end": return fit(was[0], Math.max(at, was[0] + min));
    case "move": {
      const len = was[1] - was[0], a = clamp(was[0] + at - from, 0, Math.max(0, total - len));
      return [a, Math.min(a + len, total)];
    }
    default: {
      let [a, b] = at < from ? [at, from] : [from, at];
      if (b - a < min) { if (at < from) a = b - min; else b = a + min; }
      if (a < 0) { b -= a; a = 0; }
      if (b > total) { a -= b - total; b = total; }
      return fit(a, b);
    }
  }
}
