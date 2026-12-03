// Painting into a pixel buffer (a canvas's ImageData seen as 32-bit pixels).  Thousands of
// one-pixel columns a frame are a few milliseconds this way, with or without a GPU.  No DOM.

// "#rrggbb" -> a pixel (little-endian RGBA, which every browser's machine is)
export const pixel = (hex) => {
  const n = parseInt(hex.trim().slice(1), 16);
  return (0xff000000 | ((n & 255) << 16) | (n & 0xff00) | (n >> 16)) >>> 0;
};
// a at t = 0, b at t = 1
export const mix = (a, b, t) => {
  let out = 0xff000000;
  for (const s of [0, 8, 16]) out |= Math.round(((a >> s) & 255) * (1 - t) + ((b >> s) & 255) * t) << s;
  return out >>> 0;
};

export class Raster {
  constructor(data, w, h) { this.px = data; this.w = w; this.h = h; }

  rect(x0, y0, x1, y1, c) {
    x0 = Math.max(0, x0 | 0); x1 = Math.min(this.w, x1 | 0); y0 = Math.max(0, y0 | 0); y1 = Math.min(this.h, y1 | 0);
    if (x1 <= x0) return;
    for (let y = y0, o = y0 * this.w; y < y1; y++, o += this.w) this.px.fill(c, o + x0, o + x1);
  }
  vline(x, y0, y1, c) {
    if (x < 0 || x >= this.w) return;
    y0 = Math.max(0, y0 | 0); y1 = Math.min(this.h, y1 | 0);
    for (let o = y0 * this.w + (x | 0), e = y1 * this.w; o < e; o += this.w) this.px[o] = c;
  }
  // "not known": a sparse diagonal pattern
  hatch(x0, y0, x1, y1, c) {
    x0 = Math.max(0, x0 | 0); x1 = Math.min(this.w, x1 | 0); y0 = Math.max(0, y0 | 0); y1 = Math.min(this.h, y1 | 0);
    for (let y = y0; y < y1; y++) for (let x = x0 + ((((y - x0) % 8) + 8) % 8); x < x1; x += 8) this.px[y * this.w + x] = c;
  }

  // One channel: lo / hi (-32768..32767, lo > hi = nothing) of `count` pixels from x0.
  wave(x0, y0, y1, lo, hi, count, c) {
    const mid = (y0 + y1) / 2, scale = ((y1 - y0) / 2 - 0.5) / 32768, { px, w } = this;
    const top = Math.max(0, y0), end = Math.min(this.h, y1);
    for (let i = 0, x = x0; i < count; i++, x++) {
      if (x < 0 || x >= w || lo[i] > hi[i]) continue;
      let a = Math.floor(mid - hi[i] * scale), b = Math.ceil(mid - lo[i] * scale);
      if (b <= a) b = a + 1;
      if (a < top) a = top;
      if (b > end) b = end;
      for (let o = a * w + x, e = b * w; o < e; o += w) px[o] = c;
    }
  }
  // A line through one value per pixel (-32768..32767, NaN = nothing)
  line(x0, y0, y1, v, count, c, thick) {
    const mid = (y0 + y1) / 2, scale = ((y1 - y0) / 2 - 0.5) / 32768;
    for (let i = 0; i < count; i++) {
      if (Number.isNaN(v[i])) continue;
      const a = mid - v[i] * scale, b = i + 1 < count && !Number.isNaN(v[i + 1]) ? mid - v[i + 1] * scale : a;
      this.#run(x0 + i, Math.min(a, b) - thick / 2, Math.max(a, b) + thick / 2, y0, y1, c);
    }
  }
  #run(x, a, b, top, bottom, c) {
    if (x < 0 || x >= this.w) return;
    a = Math.max(Math.round(a), top, 0); b = Math.min(Math.max(Math.round(b), a + 1), bottom, this.h);
    for (let o = a * this.w + x, e = b * this.w; o < e; o += this.w) this.px[o] = c;
  }

  // An envelope.  lo / hi: positions 0 (bottom) .. 1 (top) per pixel, NaN = nothing.  The line
  // is continuous: a pixel also covers the way from where the one before it ended.  Where one
  // pixel after the other sweeps over the same range there is no line to see any more: that
  // range is a paler band between its edges.
  envelope(x0, y0, y1, lo, hi, count, c, under, thick, band = c) {
    const h = y1 - y0 - thick - 2;
    let pa = NaN, pb = NaN;
    for (let i = 0; i < count; i++) {
      if (Number.isNaN(lo[i])) { pa = NaN; continue; }
      const top = y0 + 1 + (1 - hi[i]) * h, bottom = y0 + 1 + (1 - lo[i]) * h;
      let a = top, b = bottom;
      if (!Number.isNaN(pa)) { if (pb < a) a = pb; if (pa > b) b = pa; }
      const inA = Math.max(top, pa) + thick, inB = Math.min(bottom, pb);      // in both pixels
      pa = top; pb = bottom;
      this.#run(x0 + i, b + thick, y1, y0, y1, under);
      this.#run(x0 + i, a, b + thick, y0, y1, c);
      if (inB - inA >= 2) this.#run(x0 + i, inA, inB, y0, y1, band);
    }
  }
}
