// Levels, pan and time: the pure arithmetic and text of the page.
// No DOM in here; tests/web/ runs it in Node.

export const DEFAULT_LIMITS = Object.freeze({
  tracks: 64, buses: 8, inserts: 32, outputs: 4,
  gain_min_db: -60, gain_max_db: 12, fader_taper: 2,
  meter_hz: 30, meter_floor_db: -120,
});

export const clamp = (v, lo, hi) => (v < lo ? lo : v > hi ? hi : v);
export const clamp01 = (v) => clamp(v, 0, 1);

// PROTOCOL.md 4.1:  dB = min + (max - min) * x^(1 / taper)
export class Taper {
  constructor(limits = DEFAULT_LIMITS) {
    this.min = limits.gain_min_db;
    this.max = limits.gain_max_db;
    this.taper = limits.fader_taper;
  }
  toDb(pos) { return this.min + (this.max - this.min) * Math.pow(clamp01(pos), 1 / this.taper); }
  toPos(db) { return Math.pow((clamp(db, this.min, this.max) - this.min) / (this.max - this.min), this.taper); }
}

const MINUS = "−";
export const minus = (s) => String(s).replace(/-/g, MINUS);

// A fader or send level.  `off` is what the bottom of the range reads.
export function fmtDb(db, min = -60, off = MINUS + "∞") {
  if (db <= min) return off;
  const r = Math.round(db * 10) / 10;
  return minus((r === 0 ? 0 : r).toFixed(1));
}

// A meter reading.
export function fmtPeak(db) {
  if (!(db > -100)) return MINUS + "∞";
  const r = Math.round(db * 10) / 10;
  return minus((r === 0 ? 0 : r).toFixed(1));
}

// What was typed into a level box -> dB, or NaN.
export function parseDb(text, min = -60, max = 12) {
  const s = String(text).trim().toLowerCase().replace(/[−–]/g, "-").replace(",", ".").replace(/\s*db$/, "");
  if (/^(off|-?inf(inity)?|-?∞)$/.test(s)) return min;
  if (!/^[+-]?(\d+\.?\d*|\.\d+)$/.test(s)) return NaN;
  return clamp(parseFloat(s), min, max);
}

// Pan: "L 30", "C", "R 12".
export function fmtPan(v) {
  const p = Math.round(v * 100);
  return p === 0 ? "C" : p < 0 ? `L ${-p}` : `R ${p}`;
}

export function parsePan(text) {
  const s = String(text).trim().toLowerCase().replace(/[−–]/g, "-");
  if (s === "c" || s === "0" || s === "centre" || s === "center") return 0;
  const m = /^([lr]?)\s*([+-]?)(\d+(\.\d+)?)\s*([lr]?)$/.exec(s);
  if (!m) return NaN;
  const side = m[1] || m[5], n = parseFloat(m[3]) / 100;
  return clamp(side === "l" || (!side && m[2] === "-") ? -n : n, -1, 1);
}

// Frames -> "h:mm:ss.t".  Hours grow as needed; every other field has a fixed width.
export function fmtTime(frames, rate, tenths = true) {
  if (!(rate > 0) || !(frames >= 0)) return tenths ? "0:00:00.0" : "0:00:00";
  const t = Math.floor((frames * 10) / rate), s = Math.floor(t / 10);
  const h = Math.floor(s / 3600), m = Math.floor(s / 60) % 60;
  const hms = `${h}:${String(m).padStart(2, "0")}:${String(s % 60).padStart(2, "0")}`;
  return tenths ? `${hms}.${t % 10}` : hms;
}

// "90", "1:30", "2:05:07.5" -> seconds, or NaN.
export function parseTime(text) {
  const parts = String(text).trim().replace(",", ".").split(":");
  if (parts.length > 3 || parts.some((p, i) => !(i === parts.length - 1 ? /^\d+(\.\d*)?$/ : /^\d+$/).test(p))) return NaN;
  return parts.reduce((acc, p) => acc * 60 + parseFloat(p), 0);
}

// Seconds of disk left, for a status line: "25 h 53 m", "9 m 20 s".
export function fmtLeft(sec) {
  if (sec == null || !isFinite(sec)) return "–";
  const s = Math.max(0, Math.floor(sec)), h = Math.floor(s / 3600), m = Math.floor(s / 60) % 60;
  if (h >= 100) return `${h} h`;
  return h > 0 ? `${h} h ${String(m).padStart(2, "0")} m` : m > 0 ? `${m} m ${String(s % 60).padStart(2, "0")} s` : `${s} s`;
}

export function fmtBytes(b) {
  if (!(b >= 0)) return "–";
  const u = ["B", "KB", "MB", "GB", "TB"];
  let i = 0;
  while (b >= 1000 && i < u.length - 1) { b /= 1000; i++; }
  return `${b.toFixed(i === 0 || b >= 100 ? 0 : 1)} ${u[i]}`;
}

export const fmtRate = (hz) => `${+(hz / 1000).toFixed(3)} kHz`;

// UI_STYLE.md 4.2: the meter scale is linear in dB, -60 at the bottom, 0 at the top.
export const meterFraction = (db) => clamp01((db + 60) / 60);
