// Level meters: small canvases redrawn from the page's one animation loop.  A meter frame
// only stores numbers; nothing in the DOM is touched until the next animation frame, and
// then only where a pixel changes.

import { fmtPeak, meterFraction } from "./levels.js";
import { CHOICES, SILENT } from "./protocol.js";

const HOLD_MS = 1500, CLIP_MS = 2000, FALL_DB_PER_S = 32, NO_DATA_MS = 400;
const FLOOR = -200;
const CLIP_PX = 4;

const COLORS = { level: "#b9b8ae", warning: "#fab219", critical: "#d03b3b", hold: "#f0efec" };

// One bar: the level shown, the held peak, the clip lamp.
class Bar {
  constructor(isInput) { this.clips = isInput ? CHOICES.inputClipped : CHOICES.outputClipped; this.reset(); }
  reset() { this.level = FLOOR; this.peak = FLOOR; this.hold = FLOOR; this.holdAt = 0; this.clipAt = -Infinity; this.sig = -1; }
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

// A canvas with one or more bars side by side.
export class Meter {
  constructor(nBars, { width = 8, gap = 2, input = false } = {}) {
    this.bars = Array.from({ length: nBars }, () => new Bar(input));
    this.width = width;
    this.gap = gap;
    this.node = document.createElement("canvas");
    this.node.className = "vmeter";
    this.node.style.width = `${nBars * width + (nBars - 1) * gap}px`;
    this.node.setAttribute("aria-hidden", "true");
    this.ctx = this.node.getContext("2d");
    this.h = 0;
  }
  resize(cssHeight) {
    const dpr = window.devicePixelRatio || 1;
    this.dpr = dpr;
    this.h = Math.round(cssHeight * dpr);
    this.node.width = Math.round((this.bars.length * this.width + (this.bars.length - 1) * this.gap) * dpr);
    this.node.height = Math.max(1, this.h);
    for (const b of this.bars) b.sig = -1;
    this.ctx.fillStyle = "#2e2e2b";
  }
  draw(now) {
    if (this.h < 2) return;
    const { ctx, h, dpr } = this;
    for (let i = 0; i < this.bars.length; i++) {
      const b = this.bars[i], y = Math.round(meterFraction(b.level) * h), hy = Math.round(meterFraction(b.hold) * h), clip = b.clipped(now) ? 1 : 0;
      const tone = b.level > -1 ? 2 : b.level > -6 ? 1 : 0, sig = ((y * 16384 + hy) * 4 + tone) * 2 + clip;
      if (sig === b.sig) continue;
      b.sig = sig;
      const x = Math.round(i * (this.width + this.gap) * dpr), w = Math.round(this.width * dpr);
      ctx.fillStyle = "#2e2e2b";
      ctx.fillRect(x, 0, w, h);
      if (y > 0) { ctx.fillStyle = tone === 2 ? COLORS.critical : tone === 1 ? COLORS.warning : COLORS.level; ctx.fillRect(x, h - y, w, y); }
      if (hy > 1) { ctx.fillStyle = COLORS.hold; ctx.globalAlpha = 0.8; ctx.fillRect(x, Math.max(0, h - hy), w, Math.max(1, Math.round(2 * dpr))); ctx.globalAlpha = 1; }
      if (clip) { ctx.fillStyle = COLORS.critical; ctx.fillRect(x, 0, w, Math.round(CLIP_PX * dpr)); }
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
