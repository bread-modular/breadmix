// What the page knows about the daemon: the last message of every kind, and the value of
// every parameter.  Pure bookkeeping, no DOM, no socket; tests/web/ runs it in Node.
//
// Parameter values live in one flat map (key -> number).  A key can be BUSY (a finger is on
// the control, or a change of ours has not been acknowledged yet): then a value coming
// from the daemon is remembered as a conflict instead of being applied, so that a control
// is never pulled out of the user's hand.
//
// The selected take has a mix of its own (modes.js).  In the mode "take" value() answers from
// it, and from the live values where the take has none.  Its keys have an "@" in front wherever
// the two must not be taken for one another: busy, conflicts, on the wire (wire()).
// With AUTOMATION off, and for an automation lane that is muted, the take's mix is not heard:
// the control is the live one there, in the mode "take" too (fromTake()).

import { CHOICES, isFxKey, isTakeKey, paramKey, slotType, slotsOf, stateValues } from "./protocol.js";
import { DEFAULT_LIMITS, Taper } from "./levels.js";
import { parseFx } from "./fx.js";

export class Store {
  constructor() {
    this.limits = DEFAULT_LIMITS;
    this.taper = new Taper(this.limits);
    this.hello = null;
    this.fx = new Map();               // type -> the effect's descriptor (fx.js), from hello.fx
    this.state = null;
    this.history = { canUndo: false, canRedo: false };
    this.values = new Map();
    this.mode = "live";                // or "take", whose values the controls show: set by modes.js
    this.takeValues = new Map();       // key -> number, of the selected take
    this.edited = new Set();           // those that were changed after the recording
    this.transport = { state: "stopped", frame: 0, take: 0, length: 0, recording_take: 0, sample_rate: 48000, automation: true, loop: false, loop_start: 0, loop_end: 0 };
    this.muted = new Set();            // keys of the automation lanes that are muted
    this.midi = { learn: null, mappings: [] };
    this.mapByKey = new Map();
    this.devices = { audio: [], midi: [] };
    this.status = null;
    this.takes = [];
    this.sessions = null;
    this.isBusy = () => false;         // set by the client
    this.conflicts = new Set();        // keys that got a foreign value while busy
  }

  get rev() { return this.state ? this.state.rev : -1; }
  takeName(number) { return this.takes.find((t) => t.take === number)?.name || `Take ${number}`; }
  // Whether the control of a key is the take's: else it is the live mixer's.
  fromTake(key) { return this.mode === "take" && isTakeKey(key) && this.transport.automation && !this.muted.has(key); }
  // "off", "on", or "some": on with lanes muted.
  get automation() { return !this.transport.automation ? "off" : this.muted.size ? "some" : "on"; }
  value(key) { return (this.fromTake(key) ? this.takeValues.get(key) : undefined) ?? this.values.get(key); }
  isEdited(key) { return this.fromTake(key) && this.edited.has(key); }
  // In the mode "take" only what a take has can be changed, and the inserts: they are the
  // mixer's own, heard live and in every take alike.
  canSet(key) { return this.mode === "live" || isTakeKey(key) || isFxKey(key); }
  wire(key) { return this.fromTake(key) ? `@${key}` : key; }

  // A change made on this page (a key of wire()).
  setLocal(key, v) {
    if (key[0] !== "@") { if (this.values.has(key)) this.values.set(key, v); return; }
    if (!this.values.has(key.slice(1))) return;
    this.takeValues.set(key.slice(1), v);
    this.edited.add(key.slice(1));
  }

  // One value of the take's mix; null: the take has none (any more).
  #takeValue(key, v, edited) {
    if (v === null) this.takeValues.delete(key); else this.takeValues.set(key, Number(v));
    if (edited) this.edited.add(key); else this.edited.delete(key);
  }

  // A new connection: nothing from the old one is in flight any more.
  reset() {
    this.conflicts.clear();
    this.history = { canUndo: false, canRedo: false };
  }

  #history(m) {
    const canUndo = m.canUndo ?? m.history?.canUndo ?? m.session?.canUndo ?? m.session?.undo ?? m.undo;
    const canRedo = m.canRedo ?? m.history?.canRedo ?? m.session?.canRedo ?? m.session?.redo ?? m.redo;
    this.history = {
      canUndo: canUndo === undefined ? this.history.canUndo : canUndo === true,
      canRedo: canRedo === undefined ? this.history.canRedo : canRedo === true,
    };
  }

  // Applies one message of the daemon.  Returns what changed:
  //   { kind: op, keys: [...] changed parameters, lost: true if a message seems to be missing }
  apply(m) {
    const r = { kind: m.op, keys: [], lost: false };
    switch (m.op) {
      case "hello":
        this.hello = m;
        this.limits = { ...DEFAULT_LIMITS, ...m.limits };
        this.taper = new Taper(this.limits);
        this.fx = parseFx(m.fx);
        break;
      case "state": {
        const next = stateValues(m);
        for (const [key, v] of next) {
          const old = this.values.get(key);
          if (old === v) continue;
          if (old !== undefined && this.isBusy(key)) {
            if (!CHOICES.sameValue(old, v)) this.conflicts.add(key);
            next.set(key, old);
          } else r.keys.push(key);
        }
        for (const key of this.conflicts) if (key[0] !== "@" && !next.has(key)) this.conflicts.delete(key);
        this.values = next;
        this.state = m;
        this.#history(m);
        break;
      }
      case "session_history": case "history":
        this.#history(m);
        break;
      case "param": {
        const key = paramKey(m), old = this.values.get(key), v = Number(m.v);
        if (old === undefined) { r.lost = true; break; }          // a strip this page has never heard of
        if (CHOICES.sameValue(old, v)) break;
        if (this.isBusy(key)) { this.conflicts.add(key); break; }
        this.values.set(key, v);
        r.keys.push(key);
        r.src = m.src;
        break;
      }
      case "take_mix": {
        const before = new Map([...this.takeValues.keys(), ...this.edited].map((k) => [k, [this.takeValues.get(k), this.edited.has(k)]]));
        this.takeValues = new Map();
        this.edited = new Set();
        for (const x of m.values) this.#takeValue(paramKey(x), x.v, x.edited);
        for (const [k, [v, edited]] of before) {
          if (!this.isBusy(`@${k}`) || v === undefined) continue;
          if (this.takeValues.get(k) !== v) this.conflicts.add(`@${k}`);
          this.#takeValue(k, v, edited);
        }
        if (this.mode === "take") r.keys.push(...new Set([...before.keys(), ...this.takeValues.keys()]));
        break;
      }
      case "take_param": {
        const key = paramKey(m);
        if (this.isBusy(`@${key}`)) { this.conflicts.add(`@${key}`); break; }
        this.#takeValue(key, m.v, m.edited);
        if (this.mode === "take") r.keys.push(key);
        break;
      }
      case "transport": {
        const muted = new Set((m.muted_lanes ?? []).map(paramKey)), automation = this.transport.automation;
        const keys = [...this.muted, ...muted].filter((k) => this.muted.has(k) !== muted.has(k));
        this.transport = { ...m, muted_lanes: m.muted_lanes ?? [] };
        this.muted = muted;
        // whose values the controls show may have changed
        if (this.mode === "take") r.keys.push(...(automation !== this.transport.automation ? [...this.values.keys()].filter(isTakeKey) : keys));
        break;
      }
      case "midi":
        this.midi = m;
        this.mapByKey = new Map(m.mappings.map((x) => [paramKey(x), x]));
        break;
      case "devices": this.devices = m; break;
      case "status": this.status = m; break;
      case "takes": this.takes = m.takes; break;
      case "sessions": this.sessions = m; break;
      default: break;                  // unknown messages are ignored (room to grow)
    }
    return r;
  }

  // ---- lookups used by several views

  track(id) { return this.state?.tracks.find((t) => t.id === id); }
  bus(id) { return this.state?.buses.find((b) => b.id === id); }
  strip(t, id, state = this.state) {
    return t === "master" ? state?.master : (t === "track" ? state?.tracks : state?.buses)?.find((s) => s.id === id);
  }
  // An insert slot: { type, bypass, params } or null for an empty one (or no such strip).
  insert(t, id, slot, state) { const x = slotsOf(this.strip(t, id, state))[slot]; return slotType(x) ? x : null; }
  slotInstance(t, id, slot) { const x = this.insert(t, id, slot); return x ? x.instance : 0; }

  stripName(m) {
    if (m.t === "master") return "Master";
    return (m.t === "track" ? this.track(m.id) : this.bus(m.id))?.name ?? `${m.t} ${m.id}`;
  }

  targetName(m) {
    const p = { gain: "level", pan: "pan", mute: "mute", solo: "solo", to_master: "to master" }[m.p];
    const bus = m.bus === undefined ? "" : this.bus(m.bus)?.name ?? `bus ${m.bus}`;
    return `${this.stripName(m)} · ${p ?? (m.p === "send_pre" ? `pre/post ${bus}` : `send ${bus}`)}`;
  }

  // The inputs a track can take: [{ device, name, channels, open }]
  inputs() {
    const e = this.state?.engine;
    if (!e) return [];
    if (e.inputs.length || e.running) return e.inputs.map((i) => ({ ...i, open: true }));
    const list = [], known = this.devices.audio;
    for (const d of [e.master, ...e.extra]) {
      if (!d.device) continue;
      const dev = known.find((k) => k.id === d.device);
      if (dev && !list.some((x) => x.device === dev.id)) list.push({ device: dev.id, name: dev.name, channels: d.in_channels || dev.in, open: false });
    }
    return list;
  }

  // Configured device id of the current master output card ("" when none is selected).
  masterDevice() {
    return this.state?.engine?.master?.device ?? "";
  }

  // Where a bus's direct out can play: [{ device, name, channels, open }], the cards the engine plays
  // on (the clock master).  With the engine stopped: the card of the settings, if it is known.
  outputs() {
    const e = this.state?.engine;
    if (!e) return [];
    const outs = e.outs ?? [];
    if (outs.length || e.running) return outs.map((o) => ({ ...o, open: true }));
    if (!e.master.device) return [];
    const dev = this.devices.audio.find((k) => k.id === e.master.device);
    return dev?.out ? [{ device: dev.id, name: dev.name, channels: dev.out, open: false }] : [];
  }

  // Audio cards that can play the master output: [{ device, name, channels, busy, open, missing }]
  masterOutputs() {
    const e = this.state?.engine;
    if (!e) return [];
    const cur = this.masterDevice(), list = [];
    for (const d of this.devices.audio) {
      if (!(d.out > 0)) continue;
      const open = e.running && (d.id === cur || e.inputs.some((i) => i.device === d.id));
      const channels = d.id === cur && e.running && e.outputs > 0 ? e.outputs : d.out;
      list.push({ device: d.id, name: d.name, channels, busy: !!d.busy, open, missing: false });
    }
    if (cur && !list.some((x) => x.device === cur)) {
      const known = this.devices.audio.find((d) => d.id === cur);
      const name = e.outs?.find((o) => o.device === cur)?.name ?? e.inputs.find((i) => i.device === cur)?.name ?? known?.name ?? cur;
      const channels = e.running ? (e.outputs || 0) : 0;
      list.push({ device: cur, name, channels, busy: !!known?.busy, open: e.running, missing: !e.running || !channels });
    }
    return list;
  }

  // `engine.set` payload for choosing a master output card and left/right channels, or null if unchanged.
  outputSettings(device, left, right) {
    const e = this.state?.engine;
    if (!e) return null;
    const cur = this.masterDevice(), out = [left, right];
    if (!device || device === cur) {
      return e.out[0] === left && e.out[1] === right ? null : { out };
    }
    const was = e.extra.find((x) => x.device === device);
    const extra = e.extra.filter((x) => x.device !== device).map((x) => ({ device: x.device, in_channels: x.in_channels ?? 0 }));
    const master = { device, in_channels: was?.in_channels ?? 0 };
    const oldDev = this.devices.audio.find((x) => x.id === cur);
    const maxExtra = (this.limits.devices ?? 8) - 1;
    if (cur && !cur.startsWith("coreaudio-pair:") && oldDev?.in && !extra.some((x) => x.device === cur) && extra.length < maxExtra) {
      extra.push({ device: cur, in_channels: e.master.in_channels ?? 0 });
    }
    return { master, extra, out };
  }
}
