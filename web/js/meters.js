// Level meters, redrawn from the page's one animation loop.  A meter frame
// only stores numbers; nothing in the DOM is touched until the next animation frame, and
// then only where a pixel changes.

import { fmtPeak, meterFraction } from "./levels.js";
import { CHOICES, SILENT } from "./protocol.js";
import { el } from "./ui.js";

const HOLD_MS = 1500, CLIP_MS = 2000, FALL_DB_PER_S = 32, NO_DATA_MS = 400;
const FLOOR = -200;
let palette;
function meterColors() {
  const css = getComputedStyle(document.documentElement);
  return Object.fromEntries(["track", "level", "warning", "critical", "text-primary"].map(k => [k, css.getPropertyValue(`--${k}`).trim()]));
}

// One bar: the level shown, the held peak, the clip lamp.
class Bar {
  constructor(isInput) { this.clips = isInput ? CHOICES.inputClipped : CHOICES.outputClipped; this.reset(); }
  reset() { this.level = FLOOR; this.peak = FLOOR; this.hold = FLOOR; this.holdAt = 0; this.clipAt = -Infinity; }
  push(raw, now) {
    const db = raw === SILENT ? FLOOR : raw / 100;
    this.peak = db;
    if (db > this.level) this.level = db;
    if (db >= this.hold) { this.hold = db; this.holdAt = now; }
    if (raw !== SILENT && this.clips(raw)) this.clipAt = now;
  }
  step(now, dt, live) {
    const floor = live ? this.peak : FLOOR;
    if (this.level > floor) this.level = this.level - (FALL_DB_PER_S * dt) / 1000 > floor && this.level > -90 ? this.level - (FALL_DB_PER_S * dt) / 1000 : floor;
    if (now - this.holdAt > HOLD_MS) this.hold = this.level;
  }
  clipped(now) { return now - this.clipAt < CLIP_MS; }
}

// One narrow bitmap per meter: moving dozens of full-height DOM layers costs
// more to composite than painting the changed bars, especially on compact strips.
export class Meter {
  constructor(nBars, { width = 8, gap = 2, input = false } = {}) {
    this.bars = Array.from({ length: nBars }, () => new Bar(input));
    this.width = width;
    this.stride = width + gap;
    this.node = el("canvas", "vmeter");
    this.node.width = nBars * this.stride - gap;
    this.node.style.width = `${this.node.width}px`;
    this.ctx = this.node.getContext("2d");
    palette ??= meterColors();
  }
  resize(h) {
    if (h === this.h) return;
    this.node.height = this.h = h;
    this.painted = [];
    if (h < 2) return;
    const c = this.ctx;
    c.beginPath();
    this.bars.forEach((_, i) => c.roundRect(i * this.stride, 0, this.width, h, 2));
    c.clip();
  }
  draw(now) {
    const { ctx: c, h, width } = this;
    if (!h || h < 2) return;
    for (const [i, b] of this.bars.entries()) {
      const x = i * this.stride, y = Math.round(meterFraction(b.level) * h), hy = Math.round(meterFraction(b.hold) * h);
      const tone = b.level > -1 ? palette.critical : b.level > -6 ? palette.warning : palette.level, clip = b.clipped(now);
      const p = this.painted[i] ??= {};
      if (y === p.y && hy === p.hy && tone === p.tone && clip === p.clip) continue;
      p.y = y; p.hy = hy; p.tone = tone; p.clip = clip;
      c.fillStyle = palette.track; c.fillRect(x, 0, width, h);
      c.fillStyle = tone; c.fillRect(x, h - y, width, y);
      if (hy > 1) {
        c.fillStyle = palette["text-primary"]; c.globalAlpha = 0.8;
        c.fillRect(x, h - hy, width, 2); c.globalAlpha = 1;
      }
      if (clip) { c.fillStyle = palette.critical; c.fillRect(x, 0, width, 4); }
    }
  }
}

// The meters of one strip with the read-out in its caption.
//   out: Meter with one bar (the louder side) or two; in: Meter or null
export class StripMeters {
  constructor({ out, input = null, peak, clip }) {
    this.out = out;
    this.input = input;
    this.peakNode = peak;
    this.clipNode = clip;
    this.visible = true;
    this.textAt = 0;
    this.clipShown = false;
    this.clipWhere = "";
  }
  // levels: the frame's Int16Array; at: index of this strip's record; a track record has the inputs first
  push(levels, at, now) {
    let o = at;
    if (this.input) {
      this.input.bars[0].push(levels[at], now);
      this.input.bars[1]?.push(levels[at + 1], now);
      o = at + 2;
    }
    const l = levels[o], r = levels[o + 1], b = this.out.bars;
    if (b.length === 1) b[0].push(Math.max(l, r), now);
    else { b[0].push(l, now); b[1].push(r, now); }
  }
  resize() {
    const h = this.out.node.parentElement.clientHeight;
    this.out.resize(h);
    this.input?.resize(h);
  }
  tick(now, dt, live) {
    let hold = FLOOR, clip = false, inClip = false;
    for (const b of this.out.bars) { b.step(now, dt, live); if (b.hold > hold) hold = b.hold; if (b.clipped(now)) clip = true; }
    if (this.input) for (const b of this.input.bars) { b.step(now, dt, live); if (b.clipped(now)) inClip = true; }
    if (!this.visible) return;
    this.out.draw(now);
    this.input?.draw(now);
    if (now - this.textAt > 100) {
      this.textAt = now;
      const t = fmtPeak(hold);
      if (t !== this.text) { this.text = t; this.peakNode.textContent = t; }
      const where = inClip ? (clip ? "input and output" : "input") : clip ? "output" : "";
      if (where !== this.clipWhere) {
        this.clipWhere = where;
        this.clipNode.hidden = !where;
        this.peakNode.hidden = !!where;
        this.clipNode.title = where ? `Over full scale at the ${where}` : "";
        this.clipNode.textContent = inClip ? "▲ IN" : "▲ CLIP";
      }
    }
  }
}

export const METER_NO_DATA_MS = NO_DATA_MS;
