// The effects of the insert slots: what `hello.fx` says about them, the values of their
// parameters as text and as control travel, and the arithmetic of the editor's graphs.  No DOM
// in here; tests/web/ runs it in Node.
//
// hello.fx = [{ type, label, params: [{ id, label, unit, kind, options, min, max, def, step }] }]
//   kind: lin | log | bool | enum (anything else is read as lin); options: comma-separated text
// A slot of a strip in `state`: null, or { type, bypass, params: [numbers in descriptor order] }.

import { clamp, clamp01, minus } from "./levels.js";

export const FX_KINDS = Object.freeze(["lin", "log", "bool", "enum"]);

const num = (x, d) => (x === null || x === "" || x === undefined || !Number.isFinite(Number(x)) ? d : Number(x));

function splitOptions(o) {
  if (Array.isArray(o)) return o.map((s) => String(s).trim());
  if (typeof o !== "string" || !o.trim()) return [];
  return o.split(o.includes(",") || !o.includes("|") ? "," : "|").map((s) => s.trim());
}

function readParam(p, index) {
  const options = splitOptions(p?.options);
  let kind = FX_KINDS.includes(p?.kind) ? p.kind : "lin";
  let min = num(p?.min, 0), max = num(p?.max, kind === "enum" ? Math.max(0, options.length - 1) : 1);
  if (max < min) [min, max] = [max, min];
  if (kind === "log" && !(min > 0)) kind = "lin";
  const id = String(p?.id ?? "") || `p${index}`;
  return {
    index, id, label: String(p?.label || id), unit: String(p?.unit ?? ""), kind, options,
    min, max, def: clamp(num(p?.def, min), min, max), step: Math.max(0, num(p?.step, 0)),
  };
}

// hello.fx -> Map(type -> { type, label, params }), in the daemon's order; nonsense is left out.
export function parseFx(list) {
  const map = new Map();
  if (!Array.isArray(list)) return map;
  for (const d of list) {
    if (!d || typeof d.type !== "string" || !d.type || d.type.includes(":") || map.has(d.type)) continue;
    map.set(d.type, { type: d.type, label: String(d.label || d.type), sidechain: d.sidechain === true, params: (Array.isArray(d.params) ? d.params : []).map(readParam) });
  }
  return map;
}

// ---- values

const decimalsOf = (step) => Math.min(6, String(Number(step.toPrecision(6))).split(".")[1]?.length ?? 0);

// A value as the parameter can hold it: in range, on its step, whole for a choice.
export function snap(p, v) {
  v = Number(v);
  if (!Number.isFinite(v)) v = p.def;
  v = clamp(v, p.min, p.max);
  if (p.kind === "bool" || p.kind === "enum") return clamp(Math.round(v), Math.ceil(p.min), Math.floor(p.max));
  if (p.kind === "lin" && p.step > 0) v = clamp(Number((Math.round(v / p.step) * p.step).toFixed(decimalsOf(p.step))), p.min, p.max);
  return Number(v.toPrecision(6));
}

// The travel of a control, 0..1: logarithmic for a log parameter, linear for the rest.
export function norm(p, v) {
  if (!(p.max > p.min)) return 0;
  if (p.kind === "log") return clamp01(Math.log(clamp(v, p.min, p.max) / p.min) / Math.log(p.max / p.min));
  return clamp01((v - p.min) / (p.max - p.min));
}

export function denorm(p, n) {
  n = clamp01(n);
  if (p.kind === "log") return clamp(Number((p.min * Math.pow(p.max / p.min, n)).toPrecision(3)), p.min, p.max);
  return snap(p, p.min + (p.max - p.min) * n);
}

// The next value up (dir 1) or down (-1) for a key press where 1 % of the travel is too little.
export function bump(p, v, dir) {
  if (p.kind === "bool" || p.kind === "enum") return snap(p, Math.round(v) + dir);
  if (p.kind === "log") return clamp(Number((v * Math.pow(p.max / p.min, dir * 0.01)).toPrecision(4)), p.min, p.max);
  return snap(p, v + dir * (p.step || (p.max - p.min) / 100));
}

// The option a choice stands at, or null.
export const optionOf = (p, v) => p.options[Math.round(v) - Math.ceil(p.min)] ?? null;

function plain(p, v) {
  if (p.kind === "log") {
    if (v >= 1000) return `${+(v / 1000).toFixed(v >= 10000 ? 1 : 2)}k`;
    return v.toFixed(v >= 100 ? 0 : v >= 10 ? 1 : 2);
  }
  const d = p.step > 0 ? decimalsOf(p.step) : p.max - p.min >= 100 ? 0 : p.max - p.min >= 10 ? 1 : 2;
  const t = v.toFixed(d);
  return /^-0\.?0*$/.test(t) ? t.slice(1) : t;
}

// "−10.0 dB", "4:1", "1.2 kHz", "Q 0.71", "on", "48 dB/oct"
export function fmtValue(p, v) {
  if (v === undefined || v === null || !Number.isFinite(Number(v))) return "–";
  v = Number(v);
  if (p.kind === "enum") {
    const o = optionOf(p, v);
    if (o === null) return String(Math.round(v));
    if (/^a(uto)?$/i.test(o)) return "auto";
    // a number among the choices takes the unit of the label: "Attack (ms)" .3 -> "0.3 ms"
    const u = p.unit || unitOf(p.label);
    return u && /^[-+]?(\d+\.?\d*|\.\d+)$/.test(o) ? `${minus(o.replace(/^([-+]?)\./, "$10."))}${u.startsWith(":") ? "" : " "}${u}` : o;
  }
  if (p.kind === "bool") return v >= 0.5 ? "on" : "off";
  const u = p.unit;
  if (/^hz$/i.test(u)) return fText(v);
  const t = minus(plain(p, v));
  if (!u) return t;
  if (u === "Q") return `Q ${t}`;
  return u.startsWith(":") ? `${t}${u}` : `${t} ${u}`;
}

const unitOf = (label) => /\(([^()]{1,6})\)\s*$/.exec(label)?.[1] ?? "";
// A label without what is in brackets at its end: "Range (max reduction)" -> "Range".
export const shortLabel = (label) => label.replace(/\s*\([^()]*\)\s*$/, "") || label;

// What was typed -> a value of the parameter, or NaN.  "off", "1.2k", "−3", "12,5", "2 kHz",
// an option's text or number.
export function parseValue(p, text) {
  let s = String(text).trim().replace(/[−–]/g, "-").replace(",", ".");
  if (p.kind === "enum") {
    const i = p.options.findIndex((o) => o.toLowerCase() === s.toLowerCase());
    if (i >= 0) return i + Math.ceil(p.min);
    if (/^\d+$/.test(s)) { const j = p.options.findIndex((o) => parseFloat(o) === Number(s)); if (j >= 0) return j + Math.ceil(p.min); }
  }
  if (p.kind === "bool") {
    if (/^(on|yes|true|1)$/i.test(s)) return 1;
    if (/^(off|no|false|0)$/i.test(s)) return 0;
    return NaN;
  }
  if (/^(off|-?inf(inity)?|-?∞)$/i.test(s)) return p.min;
  s = s.replace(/^q\s*/i, "");
  const m = /^([+-]?(?:\d+\.?\d*|\.\d+))\s*(k)?\s*([a-z%:/ .0-9]*)$/i.exec(s);
  if (!m) return NaN;
  return parseFloat(m[1]) * (m[2] || /^khz$/i.test(m[3].trim()) ? 1000 : 1);
}

// What the shared controls (controls.js) need of a parameter.
export function fxSpec(p, type) {
  // These firmware controls start outside their knob travel. Keep the startup
  // value in the descriptor/session, but don't put it on the physical sweep.
  const min = type === "resonator" ? ({ delay: 1, feedback: 50 })[p.id] :
    type === "delayverb" && p.id === "delay" ? 10 / 44.1 : undefined;
  const rack = type === "delayverb" || type === "resonator";
  const q = min === undefined ? p : { ...p, min };
  const text = (v) => {
    if (min !== undefined && v === 0) return p.id === "delay" ? "Startup" : "0 % (start)";
    if (rack && p.id === "delay" && Number.isFinite(v)) return `${+v.toFixed(v < 10 ? 3 : 2)} ms`;
    return fmtValue(p, v);
  };
  const travel = (n) => {
    if (!rack) return denorm(q, n);
    n = clamp01(n);
    return q.kind === "log" ? q.min * Math.pow(q.max / q.min, n) : q.min + (q.max - q.min) * n;
  };
  return {
    def: p.def, origin: q.kind === "lin" && q.min < 0 && q.max > 0 ? norm(q, 0) : 0,
    norm: (v) => norm(q, v), denorm: travel, bump: (v, dir) => min !== undefined && v < min ? min : bump(q, v, dir),
    text, parse: (t) => {
      if (min !== undefined && /^\s*(start(?:up)?|0(?:[.,]0+)?\s*(?:ms|%)?)\s*$/i.test(t)) return 0;
      const v = parseValue(q, t);
      return Number.isNaN(v) ? v : snap(q, v);
    },
    word: text(p.def),
  };
}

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

const flat = (s) => String(s).toLowerCase().replace(/[^a-z0-9]/g, "");

// The first parameter whose id is one of the names (case and separators aside), or null.
export function find(desc, ...names) {
  const want = names.map(flat);
  for (const w of want) { const p = desc.params.find((x) => flat(x.id) === w); if (p) return p; }
  return null;
}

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

// What the slot does, in a few words: the tooltip of a slot in a strip.
export function summary(desc, values) {
  if (!desc) return "";
  const at = (p) => (p ? values[p.index] : undefined), t = (p) => (p ? fxSpec(p, desc.type).text(at(p)) : null);
  const on = (p) => !p || at(p) >= 0.5;
  switch (desc.type) {
    case "contour": {
      const count = desc.params.filter(p => p.id.endsWith("_type") && at(p) > 0).length;
      const listen = find(desc, "listen");
      return `${count} / 5 bands · ${t(listen)}`;
    }
    case "filter": {
      const r = roles(desc, ROLES.filter), cut = (n, f, o) => (f ? `${n} ${on(o) ? t(f) : "off"}` : null);
      return [cut("low cut", r.lc_f, r.lc_on), cut("high cut", r.hc_f, r.hc_on)].filter(Boolean).join(" · ");
    }
    case "limiter": { const r = roles(desc, ROLES.limiter); return [r.gain && `gain ${t(r.gain)}`, r.ceil && `ceiling ${t(r.ceil)}`].filter(Boolean).join(" · "); }
    case "multiband": { const r = roles(desc, ROLES.multiband); return [t(r.f1), t(r.f2)].filter(Boolean).join(" · "); }
    default: {
      const r = roles(desc, ROLES.comp);
      if (r.thr || r.ratio) return [t(r.thr), r.ratio && ratioText(r.ratio, at(r.ratio)), r.mix && `mix ${t(r.mix)}`].filter(Boolean).join(" · ");
      return desc.params.slice(0, 2).map((p) => `${p.label} ${t(p)}`).join(" · ");
    }
  }
}

// "4:1" whether the ratio is a number with the unit ":1", a bare number or a choice "4".
export function ratioText(p, v) {
  const t = fmtValue(p, v);
  return t.includes(":") ? t : `${t}:1`;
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

export function fText(f) {
  return f >= 1000 ? `${+(f / 1000).toFixed(f >= 10000 ? 1 : 2)} kHz` : `${+f.toFixed(f >= 100 ? 0 : 1)} Hz`;
}
