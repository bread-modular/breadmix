// Level meters, redrawn from the page's one animation loop.  A meter frame
// only stores numbers; nothing in the DOM is touched until the next animation frame, and
// then only where a pixel changes.

import { fmtPeak, meterFraction } from "./levels.js";
import { CHOICES, SILENT } from "./protocol.js";
import { el } from "./ui.js";

const HOLD_MS = 1500, CLIP_MS = 2000, FALL_DB_PER_S = 32, NO_DATA_MS = 400;
const FLOOR = -200;
const TONES = ["var(--level)", "var(--warning)", "var(--critical)"];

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

// One or more bars side by side.  Each is a full-height element pushed down by a transform
// (nothing is laid out again); measured against canvases, this is the cheaper one of the two
// where the browser has no GPU: 60 frames a second with 32 tracks instead of about 55.
export class Meter {
  constructor(nBars, { width = 8, gap = 2, input = false } = {}) {
    this.bars = Array.from({ length: nBars }, () => new Bar(input));
    this.input = input;
    this.node = el("div", input ? "hmeter" : "vmeter");
    if (!input) this.node.style.width = `${nBars * width + (nBars - 1) * gap}px`;
    this.parts = this.bars.map((_, i) => {
      const bar = el("div", "mbar"), fill = el("i", "fill"), hold = el("i", "hold"), clip = el("i", "clip");
      if (input) {
        bar.style.position = "relative";
        bar.style.height = "3px";
      } else {
        bar.style.left = `${i * (width + gap)}px`;
        bar.style.width = `${width}px`;
      }
      clip.hidden = true;
      bar.append(fill, hold, clip);
      this.node.append(bar);
      return { fill, hold, clip, y: -1, hy: -1, tone: 0, clipped: false };
    });
    this.h = 0;
  }
  resize(height) { this.h = height; for (const p of this.parts) p.y = p.hy = -1; }
  draw(now) {
    const { h } = this;
    if (h < 2) return;
    for (let i = 0; i < this.bars.length; i++) {
      const b = this.bars[i], p = this.parts[i], y = Math.round(meterFraction(b.level) * h), hy = Math.round(meterFraction(b.hold) * h);
      const tone = b.level > -1 ? 2 : b.level > -6 ? 1 : 0, clipped = b.clipped(now);
      if (this.input) {
        if (y !== p.y) { p.y = y; p.fill.style.transform = `scaleX(${y / h})`; }
        if (tone !== p.tone) { p.tone = tone; p.fill.style.background = TONES[tone]; }
        continue;
      }
      if (y !== p.y) { p.y = y; p.fill.style.transform = `translateY(${h - y}px)`; }
      if (hy !== p.hy) { p.hy = hy; p.hold.style.transform = `translateY(${hy > 1 ? Math.max(0, h - hy) : h + 4}px)`; }
      if (tone !== p.tone) { p.tone = tone; p.fill.style.background = TONES[tone]; }
      if (clipped !== p.clipped) { p.clipped = clipped; p.clip.hidden = !clipped; }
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
    if (this.input) this.input.resize(this.input.node.clientWidth);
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
