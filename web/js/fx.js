// The effects of the insert slots: what `hello.fx` says about them, the values of their
// parameters as text and as control travel. No DOM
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

// Adapt one descriptor parameter to the shared controls. A view can override
// presentation without changing the saved range or value of the parameter.
export function fxSpec(p, { min, continuous = false, format, parse, input } = {}) {
  const q = min === undefined ? p : { ...p, min };
  const text = (v) => format?.(v) ?? fmtValue(p, v);
  const travel = (n) => {
    if (!continuous) return denorm(q, n);
    n = clamp01(n);
    return q.kind === "log" ? q.min * Math.pow(q.max / q.min, n) : q.min + (q.max - q.min) * n;
  };
  return {
    def: p.def, origin: q.kind === "lin" && q.min < 0 && q.max > 0 ? norm(q, 0) : 0,
    norm: (v) => norm(q, v), denorm: travel, bump: (v, dir) => min !== undefined && v < min ? min : bump(q, v, dir),
    text, input: input ?? ((v) => p.kind === "log" ? String(+Number(v).toPrecision(4)) : fmtValue(p, v).replace(/\s*[^\d.:−-]*$/, "")),
    parse: (t) => {
      const special = parse?.(t);
      if (special !== undefined) return special;
      const v = parseValue(q, t);
      return Number.isNaN(v) ? v : snap(q, v);
    },
    word: text(p.def),
  };
}

const flat = (s) => String(s).toLowerCase().replace(/[^a-z0-9]/g, "");

// The first parameter whose id is one of the names (case and separators aside), or null.
export function find(desc, ...names) {
  const want = names.map(flat);
  for (const w of want) { const p = desc.params.find((x) => flat(x.id) === w); if (p) return p; }
  return null;
}

// "4:1" whether the ratio is a number with the unit ":1", a bare number or a choice "4".
export function ratioText(p, v) {
  const t = fmtValue(p, v);
  return t.includes(":") ? t : `${t}:1`;
}

export function fText(f) {
  return f >= 1000 ? `${+(f / 1000).toFixed(f >= 10000 ? 1 : 2)} kHz` : `${+f.toFixed(f >= 100 ? 0 : 1)} Hz`;
}
