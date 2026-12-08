// The page's end of the connection: commands with replies, parameter changes at a sensible
// rate, reconnecting and resynchronising.  No DOM; tests/web/ runs it against the mock.
//
// `connect()` returns something that behaves like a WebSocket (the real one, or the mock's).

import { CHOICES, PROTO, decode, decodeMeters, encode, errorText, fxCommand, fxTarget, keyTarget } from "./protocol.js";

const PARAM_INTERVAL = 30;                       // ms between repeated sends within a gesture (5.1)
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
    this.held = new Map();                       // wire key -> active gesture
    this.out = new Map();                        // key -> { v, dirty, gesture, inflight }
    this.pendingParams = new Set();              // dirty keys in enqueue order, all from the same gesture
    this.paramTimer = 0;
    this.paramSentAt = -Infinity;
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
    clearTimeout(this.paramTimer);
    this.paramTimer = 0;
    this.pendingParams.clear();
    this.out.clear();
    this.held.clear();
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
    if (m.op === "state" || m.op === "transport") this.#dropStale(m);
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
    // Send throttled edits before the next command, especially history steps,
    // slot changes and take selection. WebSocket preserves this ordering.
    if (op === "session.undo" || op === "session.redo") this.letGo();
    else this.flushParams();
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
  gestureSeq = 0;
  newGesture() { return { id: (++this.gestureSeq).toString(36), names: new Set() }; }
  #target(key, snapshot) {
    if (key[0] === "@") {
      const tr = snapshot?.op === "transport" ? snapshot : this.store.transport;
      if (!tr.take || tr.state === "recording") return null;
      return { take: tr.take, instance: tr.take_instance };
    }
    const t = fxTarget(key);
    if (!t) return {};
    const slot = this.store.insert(t.strip, t.id, t.slot, snapshot?.op === "state" ? snapshot : undefined);
    return slot?.type === t.type ? { instance: slot.instance } : null;
  }

  #matches(key, target, snapshot) {
    const now = this.#target(key, snapshot);
    return !!now && now.instance === target.instance && now.take === target.take;
  }

  #dropStale(snapshot) {
    for (const [key, held] of this.held)
      if (!this.#matches(key, held.target, snapshot)) this.held.delete(key);
    for (const [key, q] of this.out)
      if (!this.#matches(key, q.target, snapshot)) this.#discardParam(key);
  }

  #dequeueParam(key) {
    this.pendingParams.delete(key);
    if (!this.pendingParams.size) {
      clearTimeout(this.paramTimer);
      this.paramTimer = 0;
    }
  }

  #discardParam(key) {
    this.#dequeueParam(key);
    this.out.delete(key);
    this.store.conflicts.delete(key);
  }

  hold(name, gesture = this.newGesture()) {
    const key = this.store.wire(name), target = this.#target(key);
    gesture.names?.add(name);
    if (target) this.held.set(key, { gesture, target });
    return gesture;
  }
  isHolding(name, gesture) {
    const key = this.store.wire(name), held = this.held.get(key);
    return !!held && held.gesture === gesture && this.#matches(key, held.target);
  }
  release(name, gesture) {
    let key = this.store.wire(name);
    if (gesture && this.held.get(key)?.gesture !== gesture) {
      // The daemon may have switched automation while the control was held.
      key = key[0] === "@" ? name : `@${name}`;
      if (this.held.get(key)?.gesture !== gesture) return;
    }
    this.held.delete(key);
    const q = this.out.get(key);
    if (q?.dirty) this.#flush(key, q);
    this.#settle(key);
  }

  flushParams() {
    for (const key of this.pendingParams) this.#flush(key, this.out.get(key));
  }

  // Switching mixes, undoing or redoing ends active gestures. Ignore further
  // events from their old pointer or nudge handlers using isHolding().
  letGo() {
    const keys = [...this.held.keys()];
    this.held.clear();
    this.flushParams();
    for (const k of keys) this.#settle(k);
  }

  // The first edit to each key is sent immediately. Repeats share one throttle
  // for the current gesture, with all final values flushed before it ends.
  set(name, v, gesture = this.held.get(this.store.wire(name))?.gesture) {
    const key = this.store.wire(name);
    // A grouping-only gesture can make discrete writes without holding controls.
    // Once it holds a control, that control must still have its original binding.
    const holding = this.isHolding(name, gesture);
    if (gesture?.names?.has(name) && !holding) return;
    const target = holding ? this.held.get(key).target : this.#target(key);
    if (!target) return;
    if (!gesture || gesture !== this.lastGesture) this.flushParams();
    this.lastGesture = gesture;
    this.store.setLocal(key, v);
    let q = this.out.get(key);
    if (q && !this.#matches(key, q.target)) { this.#discardParam(key); q = undefined; }
    if (!q) this.out.set(key, q = { target, v, dirty: false, inflight: 0 });
    const first = !gesture || q.gesture !== gesture;
    q.v = v;
    q.gesture = gesture;
    q.dirty = true;
    this.pendingParams.add(key);
    if (first) this.#flush(key, q);
    else if (!this.paramTimer) this.#scheduleParams();
  }

  #scheduleParams() {
    const wait = this.paramSentAt + PARAM_INTERVAL - performance.now();
    if (wait <= 0) this.flushParams();
    else this.paramTimer = setTimeout(() => { this.paramTimer = 0; this.#scheduleParams(); }, wait);
  }

  #flush(key, q) {
    this.#dequeueParam(key);
    q.dirty = false;
    if (!this.#matches(key, q.target)) { this.#settle(key); return; }
    this.paramSentAt = performance.now();
    const seq = ++this.seq, take = key[0] === "@", fx = take ? null : fxCommand(key, q.v, q.target.instance);
    const [op, data] = fx ?? [take ? "take.param" : "param", { ...keyTarget(take ? key.slice(1) : key), v: q.v }];
    if (take) data.take_instance = q.target.instance;
    if (q.gesture) data.gesture = q.gesture.id ?? q.gesture;
    if (!this.#raw(encode(op, data, seq))) return;
    q.inflight++;
    const done = () => { q.inflight--; if (this.out.get(key) === q) this.#settle(key); };
    this.waiting.set(seq, {
      op: "param", key, resolve: done,
      reject: (err) => {
        if (err.code === "stale_target") {
          if (this.out.get(key) === q) {
            this.held.delete(key);
            this.#discardParam(key);
            this.resync();
          }
          done();
          return;
        }
        if (this.out.get(key) === q) this.store.conflicts.add(key);
        done();
        this.on.error?.(err, "param");
      },
    });
  }

  #settle(key) {
    if (this.held.has(key) || this.#unsettled(key)) return;
    if (!this.store.conflicts.delete(key)) return;
    setTimeout(() => this.resync(), CHOICES.resyncAfterConflictMs);
  }
}
