// The wire format of docs/PROTOCOL.md: parameter addresses, JSON messages and
// the binary meter frame.  No DOM in here; tests/web/ runs it in Node.

export const PROTO = 1;

// ---------------------------------------------------------------------------
// Every point where PROTOCOL.md leaves room or lacks something, and the
// reading this page uses.  Change the reading here, nowhere else.
// ---------------------------------------------------------------------------
export const CHOICES = Object.freeze({
  // 4.2: "rev changes with every state", but `state.get` can repeat one.  A state is
  // always taken as it arrives (the socket keeps the order); rev is only compared for
  // equality, never for order, because a restarted daemon may count from 0 again.
  revMatches: (frameRev, stateRev) => (frameRev >>> 0) === (stateRev >>> 0),

  // 6: "a value above 0 would clip".  An integer converter never delivers more than full
  // scale, so a clipped INPUT reads exactly 0 and would never light the lamp.  Inputs
  // therefore count 0 as a clip; outputs (float) only what is above 0.
  inputClipped: (centiDb) => centiDb >= 0,
  outputClipped: (centiDb) => centiDb > 0,

  // 5.2 `track.move`: `index` is the track's position in the list after the move.
  moveIndex: (finalPosition) => finalPosition,

  // 4.3: the originator hears its own change back only if it was clamped.  The daemon
  // stores 32-bit floats, so "differs" may include rounding: a value this close to the
  // one on screen is the same value.
  sameValue: (a, b) => Math.abs(a - b) < 0.0051,

  // 4.2: `engine.inputs` is empty while the engine is stopped.  The input menu then offers
  // the devices of the settings with the channel counts of the `devices` message.
  inputsWhenStopped: "settings",

  // 4.3 gives no order between a change of ours and one made elsewhere at the same time
  // (param messages carry no counter).  After a control was let go that also received
  // foreign values, the page asks for `state.get` once, this long afterwards.
  resyncAfterConflictMs: 250,

  // 6: a frame of another rev is ignored; if that goes on this long, a `state` was missed.
  resyncAfterRevMismatchMs: 1000,

  // 5.5: the UI "offers learn for gain and send"; the server accepts more.
  learnable: Object.freeze(["gain", "send", "pan", "mute", "solo"]),
});

// ---- parameter addresses: "track:3:send:2", "bus:1:gain", "master:0:mute" ------------

export const PARAMS = Object.freeze({
  track: ["trim", "gain", "pan", "mute", "solo", "to_master", "source", "arm"],
  bus: ["gain", "pan", "mute", "solo"],
  master: ["gain", "mute"],
});

export function paramKey(m) {
  const strip = m.t === "master" ? "master:0" : `${m.t}:${m.id}`;
  return m.p === "send" || m.p === "send_pre" ? `${strip}:${m.p}:${m.bus}` : `${strip}:${m.p}`;
}

// ---- insert slots: "track:3:fx:0:glue:2" is parameter 2 of the glue in slot 0 (slots and
// parameters count from 0), "track:3:fx:0:glue:on" whether it works (1) or is bypassed (0).
// The type is part of the UI key; the wire also carries the exact occupant instance.

export const fxKey = (t, id, slot, type, param) => `${t === "master" ? "master:0" : `${t}:${id}`}:fx:${slot}:${type}:${param}`;
const FX_KEY = /^(track|bus|master):(\d+):fx:(\d+):([^:]+):(on|\d+)$/;
export const isFxKey = (key) => FX_KEY.test(key);

// key -> { strip, id, slot, type, param ("on" or an index) }, or null
export function fxTarget(key) {
  const m = FX_KEY.exec(key);
  return m && { strip: m[1], id: Number(m[2]), slot: Number(m[3]), type: m[4], param: m[5] === "on" ? "on" : Number(m[5]) };
}

// The command that sets a key of an insert slot: [op, members].
export function fxCommand(key, v, instance) {
  const x = fxTarget(key);
  if (!x) return null;
  const at = { strip: x.strip, id: x.id, slot: x.slot };
  if (instance !== undefined) at.instance = instance;
  return x.param === "on" ? ["insert_bypass", { ...at, bypass: !v }] : ["insert_param", { ...at, param: x.param, value: Number(v) }];
}

// What a take has a value of its own for; everything else is the live mixer's alone.
const TAKE_KEY = /:(gain|pan|mute|solo|send)(:|$)/;
export const isTakeKey = (key) => TAKE_KEY.test(key) && !isFxKey(key);

export function keyTarget(key) {
  const [t, id, p, bus] = key.split(":");
  const m = t === "master" ? { t, p } : { t, id: Number(id), p };
  if (bus !== undefined) m.bus = Number(bus);
  return m;
}

// `midi.learn` and `midi.unmap` list `id` as a member without a "?", while the master
// "needs no id" (conventions): nothing is sent for the master, as in section 4.5.
export const sameTarget = (a, b) => !!a && !!b && paramKey(a) === paramKey(b);

// All parameter values of a `state`, flat: key -> number.
export function stateValues(state) {
  const v = new Map();
  const put = (t, s, p, x) => v.set(paramKey({ t, id: s.id, p }), Number(x));
  for (const s of state.tracks) {
    for (const p of PARAMS.track) if (p in s) put("track", s, p, p === "source" ? (s.source === "take" ? 1 : 0) : s[p]);
    for (const d of s.sends || []) {
      v.set(paramKey({ t: "track", id: s.id, p: "send", bus: d.bus }), Number(d.level));
      v.set(paramKey({ t: "track", id: s.id, p: "send_pre", bus: d.bus }), Number(d.pre));
    }
  }
  for (const s of state.buses) for (const p of PARAMS.bus) put("bus", s, p, s[p]);
  for (const p of PARAMS.master) put("master", state.master, p, state.master[p]);
  for (const s of state.tracks) insertValues(v, "track", s);
  for (const s of state.buses) insertValues(v, "bus", s);
  insertValues(v, "master", state.master);
  return v;
}

// The slots of a strip in `state`: [null or { type, bypass, params }], missing ones empty.
export const slotsOf = (s) => (Array.isArray(s?.inserts) ? s.inserts : []);
export const slotType = (x) => (x && typeof x === "object" && typeof x.type === "string" && x.type && !x.type.includes(":") ? x.type : "");

function insertValues(v, t, s) {
  slotsOf(s).forEach((x, slot) => {
    const type = slotType(x);
    if (!type) return;
    v.set(fxKey(t, s.id, slot, type, "on"), x.bypass ? 0 : 1);
    (Array.isArray(x.params) ? x.params : []).forEach((p, i) => v.set(fxKey(t, s.id, slot, type, i), Number(p)));
  });
}

// ---- JSON messages ---------------------------------------------------------------------

export const encode = (op, members, seq) => JSON.stringify(seq === undefined ? { op, ...members } : { op, seq, ...members });

// The message object, or null for anything that is not one.
export function decode(text) {
  let m;
  try { m = JSON.parse(text); } catch { return null; }
  return m && typeof m === "object" && !Array.isArray(m) && typeof m.op === "string" ? m : null;
}

// Error codes the page words differently from the daemon's own text.  A code it does not
// know is treated like `internal` (section 3): the daemon's text is shown as it is.
const ERROR_HINT = {
  busy: "the device is in use by another program",
  no_space: "the disk is full",
  access: "no permission",
  not_implemented: "this daemon cannot do that yet",
};
export const errorText = (e) => e.msg || ERROR_HINT[e.code] || e.code || "unknown error";

// ---- meter frames (section 6) ------------------------------------------------------------

export const SILENT = -32768;
export const TRANSPORT_STATES = ["stopped", "recording", "playing"];
export const meterFrameLength = (nTracks, nBuses) => 36 + 8 * nTracks + 4 * nBuses;

const u64 = (dv, at) => dv.getUint32(at, true) + dv.getUint32(at + 4, true) * 4294967296;   // exact to 2^53 frames

// ArrayBuffer -> { version, state, rev, nTracks, nBuses, engineFrame, frame, levels }, or null
// for a frame the page must ignore.  levels: Int16Array, 4 per track, 2 per bus, 2 for the master.
export function decodeMeters(buffer) {
  if (buffer.byteLength < 36) return null;
  const dv = new DataView(buffer);
  if (dv.getUint8(0) !== 1) return null;
  const nTracks = dv.getUint16(8, true), nBuses = dv.getUint16(10, true);
  if (buffer.byteLength !== meterFrameLength(nTracks, nBuses)) return null;
  const levels = new Int16Array(4 * nTracks + 2 * nBuses + 2);
  for (let i = 0, at = 32; i < levels.length; i++, at += 2) levels[i] = dv.getInt16(at, true);
  return {
    version: dv.getUint8(1), state: TRANSPORT_STATES[dv.getUint16(2, true) & 3] || "stopped", rev: dv.getUint32(4, true),
    nTracks, nBuses, engineFrame: u64(dv, 16), frame: u64(dv, 24), levels,
  };
}

// The inverse; used by the mock server and the tests.
export function encodeMeters({ version = 1, state = "stopped", rev, nTracks, nBuses, engineFrame = 0, frame = 0, levels }) {
  const buffer = new ArrayBuffer(meterFrameLength(nTracks, nBuses)), dv = new DataView(buffer);
  dv.setUint8(0, 1);
  dv.setUint8(1, version);
  dv.setUint16(2, TRANSPORT_STATES.indexOf(state), true);
  dv.setUint32(4, rev, true);
  dv.setUint16(8, nTracks, true);
  dv.setUint16(10, nBuses, true);
  dv.setUint32(16, engineFrame % 4294967296, true);
  dv.setUint32(20, Math.floor(engineFrame / 4294967296), true);
  dv.setUint32(24, frame % 4294967296, true);
  dv.setUint32(28, Math.floor(frame / 4294967296), true);
  for (let i = 0; i < levels.length; i++) dv.setInt16(32 + 2 * i, levels[i], true);
  return buffer;
}

// Linear peak -> the wire's level.
export function peakToLevel(peak) {
  if (!(peak > 1e-6)) return SILENT;
  return Math.max(-12000, Math.min(2400, Math.round(2000 * Math.log10(peak))));
}
