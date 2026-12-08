// Master effect parameter roles and graph arithmetic. No DOM.
import { find, optionOf, ratioText } from "../fx.js";
import { clamp } from "../levels.js";

// A number a graph can use: a choice's option text read as a number ("4" of "4:1", "12 dB/oct").
export function numberOf(p, v) {
  if (p.kind !== "enum") return Number(v);
  return parseFloat(optionOf(p, v) ?? "");
}

// A time in seconds: by the unit, or by the label of a choice ("Attack (ms)").
export function secondsOf(p, v) {
  const x = numberOf(p, v), u = `${p.unit} ${p.kind === "enum" ? p.label : ""}`.toLowerCase();
  if (!Number.isFinite(x)) return NaN;
  return /\bms\b|\(ms\)/.test(u) ? x / 1000 : /\bs\b|\(s\)/.test(u) ? x : x / 1000;
}

// ---- finding a parameter by what it does: the descriptors are the daemon's, the graphs the page's

// Every name of a band's parameter: lo_thr, low_thr, b1_thr, band1_thr...
export const BANDS = Object.freeze([
  { name: "Low", prefixes: ["lo", "low", "b1", "band1", "l"] },
  { name: "Mid", prefixes: ["mid", "m", "b2", "band2"] },
  { name: "High", prefixes: ["hi", "high", "b3", "band3", "h"] },
]);
export function findBand(desc, band, ...names) {
  return find(desc, ...band.prefixes.flatMap((b) => names.map((n) => `${b}_${n}`)));
}

// The roles each kind of effect is drawn with.  Missing ones are left out of the graph; the
// parameters no role takes are shown as plain controls, so nothing is out of reach.
export const ROLES = Object.freeze({
  filter: {
    on: ["on", "enable"],
    lc_on: ["lc_on", "lowcut_on", "low_cut_on", "hp_on", "hpf_on"], lc_f: ["lc_f", "lc_freq", "lowcut", "lowcut_f", "lowcut_freq", "low_cut", "hp_f", "hp_freq", "hpf", "hp"],
    lc_q: ["lc_q", "lc_res", "lowcut_q", "hp_q"], lc_slope: ["lc_slope", "lowcut_slope", "hp_slope"],
    hc_on: ["hc_on", "highcut_on", "high_cut_on", "lp_on", "lpf_on"], hc_f: ["hc_f", "hc_freq", "highcut", "highcut_f", "highcut_freq", "high_cut", "lp_f", "lp_freq", "lpf", "lp"],
    hc_q: ["hc_q", "hc_res", "highcut_q", "lp_q"], hc_slope: ["hc_slope", "highcut_slope", "lp_slope"],
  },
  comp: {
    on: ["on", "enable"],
    thr: ["thr", "threshold"], ratio: ["ratio"], knee: ["knee"], att: ["att", "attack"], rel: ["rel", "release"],
    makeup: ["makeup", "make_up", "mu", "gain"], range: ["range", "max_gr"], mix: ["mix", "wet", "dry_wet", "drywet", "blend", "amount"],
    sc_hp: ["sc_hp", "schp", "sc_hpf", "sidechain_hp", "hpf"], clip: ["clip", "soft_clip", "softclip"], auto: ["auto", "auto_rel", "autorelease"],
  },
  limiter: {
    on: ["on", "enable"],
    gain: ["gain", "drive", "input", "in_gain"], ceil: ["ceil", "ceiling", "out", "output"], rel: ["rel", "release"],
    auto: ["auto", "auto_rel", "autorelease", "auto_release"], la: ["la", "lookahead", "look_ahead"],
  },
  multiband: {
    on: ["on", "enable"],
    f1: ["f1", "split_lo", "split1", "xover1", "x1", "lo_mid", "low_mid", "crossover1"], f2: ["f2", "split_hi", "split2", "xover2", "x2", "mid_hi", "mid_high", "crossover2"],
    out: ["out", "output", "makeup"], amount: ["amount", "depth"], sc: ["sc", "sidechain"], sc_gain: ["sc_gain"], mode: ["mode", "detector"], knee: ["knee"], solo: ["solo"],
  },
  band: { on: ["on"], thr: ["thr", "threshold"], ratio: ["ratio"], att: ["att", "attack"], rel: ["rel", "release"], gain: ["gain", "makeup"] },
});

// role -> parameter (or null) of one table of ROLES
export function roles(desc, table) {
  const r = {};
  for (const k in table) r[k] = find(desc, ...table[k]);
  return r;
}

// ---- the graphs' arithmetic (as the 32bit Master page draws them)

// Gain in dB of a Butterworth low cut ("lc") or high cut ("hc") of `dbPerOct` (6, 12, 18...)
// at f, its last (sharpest) section's Q scaled by q / 0.707.  The filters are bilinear: the
// analog response at the pre-warped frequency is the exact one.
export function cutDb(type, f0, dbPerOct, q, f, fs = 48000) {
  const n = Math.max(1, Math.min(16, Math.round(dbPerOct / 6) || 2));
  const w = Math.tan((Math.PI * Math.min(f, 0.499 * fs)) / fs) / Math.tan((Math.PI * Math.min(f0, 0.45 * fs)) / fs);
  let db = 0;
  if (n % 2) db += 10 * Math.log10((type === "lc" ? w * w : 1) / (1 + w * w));
  const half = Math.floor(n / 2);
  for (let k = 1; k <= half; k++) {
    let qk = 1 / (2 * Math.cos(n % 2 ? (k * Math.PI) / n : ((2 * k - 1) * Math.PI) / (2 * n)));   // the poles' angles
    if (k === half) qk *= (q > 0 ? q : Math.SQRT1_2) * Math.SQRT2;
    const re = 1 - w * w, im = w / qk;
    db += 10 * Math.log10((type === "lc" ? w ** 4 : 1) / (re * re + im * im));
  }
  return db;
}

// The steepness of a cut from its slope parameter: an option "24 dB/oct", a number, or the
// 32bit Master's three choices.
export function slopeOf(p, v) {
  if (!p) return 12;
  const x = numberOf(p, v);
  if (Number.isFinite(x) && x >= 6) return x;
  return [12, 24, 48][clamp(Math.round(v) - Math.ceil(p.min), 0, 2)];
}

// Half of a Linkwitz-Riley 24 dB/oct crossover.
export const lr4 = (type, f0, f, fs) => 2 * cutDb(type, f0, 12, Math.SQRT1_2, f, fs);

// Static curve of a downward compressor: gain reduction (dB) at an input level (dB).
export function compGr(x, thr, ratio, knee = 0, range = Infinity) {
  const over = x - thr, slope = ratio > 0 ? 1 - 1 / ratio : 0;
  const gr = knee > 0 && over > -knee / 2 && over < knee / 2 ? (slope * (over + knee / 2) ** 2) / (2 * knee) : over <= 0 ? 0 : slope * over;
  return Math.max(0, Math.min(gr, range));
}

// The output level of a compressor whose result is mixed with the dry signal (mix 0..1).
export function blendDb(x, gr, makeup, mix) {
  const dry = Math.pow(10, x / 20), wet = Math.pow(10, (x - gr + makeup) / 20), out = (1 - mix) * dry + mix * wet;
  return out > 0 ? 20 * Math.log10(out) : -200;
}

// Gain reduction over time of a burst over the threshold, from attack and release time
// constants (s); slow: a second, slow stage ({ att, rel }) as an auto release has.
// -> [[t, reduction]] from 0 to `total` s, the burst from 0.05 s for `burst` s, `depth` dB deep.
export function envelope(att, rel, { total = 1.6, burst = 0.4, depth = 10, slow = null } = {}) {
  const dt = 0.002, pts = [], k = (tau) => (tau > 0 ? 1 - Math.exp(-dt / tau) : 1);
  let g = 0, s = 0;
  for (let i = 0, t = 0; t <= total + 1e-9; i++, t = i * dt) {
    const want = t >= 0.05 && t < 0.05 + burst ? depth : 0;
    g += k(want > g ? att : rel) * (want - g);
    if (slow) s += k(want > s ? slow.att : slow.rel) * (want - s);
    pts.push([t, slow ? Math.max(g, s) : g]);
  }
  return pts;
}

// Compressor and Glue share the same strip tooltip, not a heuristic for other effects.
export function compressorSummary(desc, at, text) {
  const r = roles(desc, ROLES.comp);
  if (r.thr || r.ratio) return [text(r.thr), r.ratio && ratioText(r.ratio, at(r.ratio)), r.mix && `mix ${text(r.mix)}`].filter(Boolean).join(" · ");
}
