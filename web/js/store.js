// What the page knows about the daemon: the last message of every kind, and the value of
// every parameter.  Pure bookkeeping, no DOM, no socket; tests/web/ runs it in Node.
//
// Parameter values live in one flat map (key -> number).  A key can be BUSY (a finger is on
// the control, or a change of ours has not been acknowledged yet): then a value coming
// from the daemon is remembered as a conflict instead of being applied, so that a control
// is never pulled out of the user's hand.

import { CHOICES, paramKey, stateValues } from "./protocol.js";
import { DEFAULT_LIMITS, Taper } from "./levels.js";

export class Store {
  constructor() {
    this.limits = DEFAULT_LIMITS;
    this.taper = new Taper(this.limits);
    this.hello = null;
    this.state = null;
    this.values = new Map();
    this.transport = { state: "stopped", frame: 0, take: 0, length: 0, recording_take: 0, sample_rate: 48000, automation: true };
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
  value(key) { return this.values.get(key); }

  // A change made on this page.
  setLocal(key, v) { if (this.values.has(key)) this.values.set(key, v); }

  // A new connection: nothing from the old one is in flight any more.
  reset() { this.conflicts.clear(); }

  // Applies one message of the daemon.  Returns what changed:
  //   { kind: op, keys: [...] changed parameters, lost: true if a message seems to be missing }
  apply(m) {
    const r = { kind: m.op, keys: [], lost: false };
    switch (m.op) {
      case "hello":
        this.hello = m;
        this.limits = { ...DEFAULT_LIMITS, ...m.limits };
        this.taper = new Taper(this.limits);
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
        for (const key of this.conflicts) if (!next.has(key)) this.conflicts.delete(key);
        this.values = next;
        this.state = m;
        break;
      }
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
      case "transport": this.transport = m; break;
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
      const dev = d.device === "" ? known.find((k) => k.default) : known.find((k) => k.id === d.device);
      if (dev && !list.some((x) => x.device === dev.id)) list.push({ device: dev.id, name: dev.name, channels: d.in_channels || dev.in, open: false });
    }
    return list;
  }
}
