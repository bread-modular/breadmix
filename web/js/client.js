// The page's end of the connection: commands with replies, parameter changes at a sensible
// rate, reconnecting and resynchronising.  No DOM; tests/web/ runs it against the mock.
//
// `connect()` returns something that behaves like a WebSocket (the real one, or the mock's).

import { CHOICES, PROTO, decode, decodeMeters, encode, errorText, fxCommand, fxTarget, keyTarget } from "./protocol.js";

const PARAM_INTERVAL = 30;                       // ms between two values of one control (5.1)
const RETRY_MIN = 400, RETRY_MAX = 5000;
const PING_EVERY = 3000, QUIET_WARN = 4000, QUIET_DEAD = 30000;

export class CommandError extends Error {
  constructor(code, msg) { super(msg); this.code = code; }
}

export class Client {
  // on: { message(result, msg), meters(frame), link(status), error(CommandError, op) }
  constructor({ connect, store, on = {} }) {
    this.connect = connect;
    this.store = store;
    this.on = on;
    this.link = "connecting";                    // connecting | synced | quiet | lost | incompatible
    this.seq = 0;
    this.waiting = new Map();                    // seq -> { op, resolve, reject, key }
    this.held = new Map();                       // key -> number of holders
    this.out = new Map();                        // key -> { v, dirty, last, timer, inflight }
    this.retry = RETRY_MIN;
    this.rtt = null;
    this.revMismatchSince = 0;
    this.lastStateGet = -Infinity;
    store.isBusy = (key) => this.held.has(key) || this.#unsettled(key);
  }

  // ---- connection

  start() {
    this.stopped = false;
    this.#open();
    this.pinger = setInterval(() => this.#watch(), PING_EVERY);
  }

  stop() {
    this.stopped = true;
    clearInterval(this.pinger);
    clearTimeout(this.reopener);
    this.sock?.close();
  }

  #setLink(s) { if (s !== this.link) { this.link = s; this.on.link?.(s); } }

  #open() {
    let sock;
    try { sock = this.connect(); } catch { return this.#lost(null); }
    this.sock = sock;
    sock.binaryType = "arraybuffer";
    sock.onopen = () => { this.lastHeard = performance.now(); };
    sock.onmessage = (e) => { if (sock === this.sock) this.#receive(e.data); };
    sock.onclose = () => { if (sock === this.sock) this.#lost(sock); };
    sock.onerror = () => {};                     // a close follows
  }

  #lost() {
    this.sock = null;
    for (const q of this.out.values()) clearTimeout(q.timer);
    this.out.clear();
    this.store.reset();
    const waiting = [...this.waiting.values()];
    this.waiting.clear();
    if (this.link !== "incompatible") this.#setLink("lost");
    for (const w of waiting) if (!w.key) w.reject(new CommandError("lost", "the connection was lost before the daemon answered"));
    if (this.stopped) return;
    this.reopener = setTimeout(() => this.#open(), this.retry);
    this.retry = Math.min(this.retry * 1.6, RETRY_MAX);
  }

  // The daemon's own pings are invisible to a page, so it asks by itself.  A daemon that is
  // busy (repairing a long take) is only marked as quiet; after 30 s the page starts over.
  #watch() {
    if (!this.sock || this.sock.readyState !== 1) return;
    const quiet = performance.now() - this.lastHeard;
    if (quiet > QUIET_DEAD) { const s = this.sock; this.#lost(); s.close(); return; }
    if (quiet > QUIET_WARN && this.link === "synced") this.#setLink("quiet");
    this.#raw(encode("ping", { t: performance.now() }));
  }

  #raw(text) {
    if (!this.sock || this.sock.readyState !== 1) return false;
    this.sock.send(text);
    return true;
  }

  // ---- receiving

  #receive(data) {
    this.lastHeard = performance.now();
    if (this.link === "quiet") this.#setLink("synced");
    if (typeof data !== "string") return this.#meters(data);
    const m = decode(data);
    if (!m) return;
    if (m.op === "ack" || m.op === "error") return this.#reply(m);
    if (m.op === "pong") { if (typeof m.t === "number") this.rtt = performance.now() - m.t; return; }
    if (m.op === "hello") {
      if (m.proto !== PROTO) { this.#setLink("incompatible"); this.store.hello = m; return; }
      if (this.link === "incompatible") this.#setLink("connecting");
    }
    if (this.link === "incompatible") return;
    const r = this.store.apply(m);
    if (m.op === "state" && this.link !== "synced") { this.retry = RETRY_MIN; this.revMismatchSince = 0; this.#setLink("synced"); }
    this.on.message?.(r, m);
    if (r.lost) this.resync();
  }

  #meters(data) {
    if (this.link !== "synced") return;
    const f = decodeMeters(data);
    if (!f) return;
    const s = this.store.state, fits = CHOICES.revMatches(f.rev, s.rev) && f.nTracks === s.tracks.length && f.nBuses === s.buses.length;
    if (!fits) {
      const now = performance.now();
      if (!this.revMismatchSince) this.revMismatchSince = now;
      else if (now - this.revMismatchSince > CHOICES.resyncAfterRevMismatchMs) { this.revMismatchSince = now; this.resync(); }
      return;
    }
    this.revMismatchSince = 0;
    this.on.meters?.(f);
  }

  #reply(m) {
    const w = m.seq == null ? null : this.waiting.get(m.seq);
    if (w) this.waiting.delete(m.seq);
    if (m.op === "ack") { w?.resolve(m); return; }
    const err = new CommandError(m.code, errorText(m));
    if (w) w.reject(err); else this.on.error?.(err, "");
  }

  // Asks for everything again, at most once a second.
  resync() {
    const now = performance.now(), wait = this.lastStateGet + 1000 - now;
    if (this.resyncTimer) return;
    this.resyncTimer = setTimeout(() => {
      this.resyncTimer = 0;
      this.lastStateGet = performance.now();
      this.#raw(encode("state.get", {}));
    }, Math.max(0, wait));
  }

  // ---- commands

  // Sends a command; resolves with the ack, rejects with a CommandError.
  call(op, members = {}) {
    return new Promise((resolve, reject) => {
      const seq = ++this.seq;
      if (this.link === "incompatible" || !this.#raw(encode(op, members, seq))) { reject(new CommandError("lost", "not connected to the daemon")); return; }
      this.waiting.set(seq, { op, resolve, reject });
    });
  }

  // No need to wait for the ack: meter frames echo the request sequence themselves.
  watchInsert(target) {
    const seq = (++this.seq - 1) % 0xffffffff + 1;
    return this.#raw(encode("insert.watch", target, seq)) ? seq : 0;
  }

  // ---- parameters

  // Keys in here are those of store.wire(): "@..." is a value of the take's mix.
  #unsettled(key) { const q = this.out.get(key); return !!q && (q.dirty || q.inflight > 0); }

  // A control is being touched / was let go.  In between, the daemon's values are not shown.
  gesture = 0;
  gestures = new Map();
  hold(name) {
    const key = this.store.wire(name), n = this.held.get(key) || 0;
    if (!n) {
      this.gesture = (this.gesture % 0xffffffff) + 1;
      this.gestures.set(key, this.gesture);
    }
    this.held.set(key, n + 1);
  }
  release(name) {
    const key = this.store.wire(name);
    const n = (this.held.get(key) || 0) - 1;
    if (n > 0) this.held.set(key, n); else this.#releaseWire(key);
    this.#settle(key);
  }

  #releaseWire(key) {
    this.held.delete(key);
    this.gestures.delete(key);
    const q = this.out.get(key);
    if (q?.dirty) {
      clearTimeout(q.timer);
      q.timer = 0;
      this.#flush(key, q);
    }
  }

  // The page changes between the live mix and the take's: a hand that is on a control then has
  // let go of it (what it had set is still sent).
  letGo() { const keys = [...this.held.keys()]; for (const k of keys) { this.#releaseWire(k); this.#settle(k); } }

  // Sets a parameter: at once on the page, at most every 30 ms on the wire, the last value always.
  set(name, v) {
    const key = this.store.wire(name);
    this.store.setLocal(key, v);
    let q = this.out.get(key);
    if (!q) this.out.set(key, q = { v, dirty: false, last: -Infinity, timer: 0, inflight: 0 });
    q.v = v;
    q.gesture = this.gestures.get(key);
    q.dirty = true;
    if (q.timer) return;
    const wait = q.last + PARAM_INTERVAL - performance.now();
    if (wait <= 0) this.#flush(key, q);
    else q.timer = setTimeout(() => { q.timer = 0; if (q.dirty) this.#flush(key, q); }, wait);
  }

  #flush(key, q) {
    q.dirty = false;
    q.last = performance.now();
    const seq = ++this.seq, take = key[0] === "@", fx = take ? null : fxCommand(key, q.v);
    let op = take ? "take.param" : "param", data;
    if (fx) {
      // an insert's parameter: only while the slot still holds the effect it was meant for
      const t = fxTarget(key);
      if (this.store.insert(t.strip, t.id, t.slot)?.type !== t.type) { this.#settle(key); return; }
      [op, data] = fx;
    } else {
      data = { ...keyTarget(take ? key.slice(1) : key), v: q.v };
      if (!take && q.gesture) data.gesture = q.gesture;
    }
    if (!this.#raw(encode(op, data, seq))) return;
    q.inflight++;
    const done = () => { q.inflight--; if (this.out.get(key) === q) this.#settle(key); };
    this.waiting.set(seq, {
      op: "param", key, resolve: done,
      reject: (err) => { this.store.conflicts.add(key); done(); this.on.error?.(err, "param"); },
    });
  }

  #settle(key) {
    if (this.held.has(key) || this.#unsettled(key)) return;
    if (!this.store.conflicts.delete(key)) return;
    setTimeout(() => this.resync(), CHOICES.resyncAfterConflictMs);
  }
}
