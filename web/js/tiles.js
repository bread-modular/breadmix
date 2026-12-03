// What the arrangement view knows of the recorded takes: the layout, and tiles of waveform and
// automation, fetched as they come into sight and kept in a bounded cache.
//
// No DOM; `get(path, signal)` fetches (the real one, the mock's, or a test's).  The daemon
// computes the peaks and sends them in binary (PROTOCOL.md 9); audio never comes here.

import { TILE } from "./timeline.js";

const CACHE_BYTES = 48 << 20;                      // of tiles kept
const MAX_ACTIVE = 4;                              // requests at a time (the browser allows 6)
const LIVE_MS = 250;                               // a tile a take grows into is asked for this often
const BUILD_MS = 1000;                             // ... and one whose cache is being built
const RETRY_MS = 1500;

export const PEAK_STATE = ["none", "building", "ready", "failed"];

// A peaks reply: [{ track, ch, state, known, d }]
export function parsePeaks(buf) {
  const dv = new DataView(buf);
  if (buf.byteLength < 24 || dv.getUint32(0, false) !== 0x424d5052 /* BMPR */) return null;
  const n = dv.getUint16(6, true), list = [];
  let at = 24;
  for (let i = 0; i < n; i++) {
    const track = dv.getUint32(at, true), ch = dv.getUint8(at + 4), state = dv.getUint8(at + 5), cols = dv.getUint32(at + 8, true);
    const known = dv.getUint32(at + 16, true) + dv.getUint32(at + 20, true) * 4294967296;
    at += 24;
    const values = cols * ch * 2;
    list.push({ track, ch, state, known, d: new Int16Array(buf.slice(at, at + values * 2)) });
    at += values * 2;
  }
  return list;
}

// An automation reply: { state, lanes: [{ mode, start, ev | d }] }
export function parseAuto(buf) {
  const dv = new DataView(buf);
  if (buf.byteLength < 32 || dv.getUint32(0, false) !== 0x424d4152 /* BMAR */) return null;
  const n = dv.getUint16(6, true), lanes = [], state = dv.getUint8(13);
  let at = 32;
  for (let i = 0; i < n; i++) {
    const mode = dv.getUint8(at), count = dv.getUint32(at + 4, true), start = dv.getFloat32(at + 8, true);
    at += 16;
    if (mode === 1) {
      const ev = new Float64Array(count * 2);
      for (let e = 0; e < count; e++, at += 16) { ev[2 * e] = dv.getUint32(at, true) + dv.getUint32(at + 4, true) * 4294967296; ev[2 * e + 1] = dv.getFloat32(at + 8, true); }
      lanes.push({ mode, start, ev });
    } else if (mode === 2) {
      lanes.push({ mode, start, d: new Float32Array(buf.slice(at, at + count * 12)) });
      at += count * 12;
    } else lanes.push({ mode: 0, start: NaN });
  }
  return { state, lanes };
}

export class TileStore {
  // get(path, signal) -> Promise<ArrayBuffer or object>; changed() is called when something arrived
  constructor({ get, changed = () => {}, now = () => performance.now(), log = () => {} }) {
    this.get = get;
    this.changed = changed;
    this.now = now;
    this.log = log;
    this.layout = { rev: 0, rate: 48000, takes: [], length: 0 };
    this.tiles = new Map();                        // key -> tile; the order is the order of last use
    this.bytes = 0;
    this.active = new Map();                       // group key -> { abort, items }
    this.wanted = new Map();                       // group key -> { path parts, items: Map(item -> due) }
    this.failedAt = -Infinity;
    this.fetched = 0;
    this.requests = 0;
  }

  // ---- the layout

  // The answer of /api/arrange, with what the view needs worked out.
  setLayout(json) {
    const rate = json.sample_rate || 48000, takes = (json.takes || []).map((t) => ({
      take: t.take, pos: t.pos, length: t.length, rate: t.sample_rate || rate, scale: rate / (t.sample_rate || rate),
      start_ms: t.start_ms, live: !!t.live, recovered: !!t.recovered, unfinished: !!t.recording && !t.live,
      tracks: t.tracks || [], lanes: t.lanes || [], auto: t.auto, undo: t.undo || 0, redo: t.redo || 0,
      autoKeys: new Map((t.lanes || []).map((l) => [laneKey(l), l.n])),
    }));
    // tiles of takes that are gone or changed their end are not valid any more
    const alive = new Set(takes.map((t) => `${t.take}@${t.start_ms}`));
    for (const key of this.tiles.keys()) { const tile = this.tiles.get(key); if (tile.owner && !alive.has(tile.owner)) this.#drop(key); }
    this.layout = { rev: json.rev, rate, takes, length: takes.reduce((m, t) => Math.max(m, t.pos + t.length * t.scale), 0) };
    for (const tile of this.tiles.values()) if (!tile.final) tile.at = -Infinity;
    this.changed();
    return this.layout;
  }
  take(number) { return this.layout.takes.find((t) => t.take === number) ?? null; }

  async refresh() {
    if (this.loading) { this.again = true; return; }
    this.loading = true;
    try {
      const json = await this.get("/api/arrange");
      this.failedAt = -Infinity;                   // the daemon answers (again)
      this.setLayout(json);
    } catch (e) { this.log(`arrangement: ${e.message}`); setTimeout(() => this.refresh(), RETRY_MS); }
    this.loading = false;
    if (this.again) { this.again = false; this.refresh(); }
  }

  // ---- what a frame of the picture needs
  // beginFrame, then any number of peaks() / auto() lookups, then endFrame: what was looked for
  // and is missing or stale is asked for, what nobody looks for any more is not waited for.

  beginFrame() { this.wanted.clear(); }

  // The tile, or undefined when it is not (yet) there.
  peaks(take, track, k, i) { return this.#look(0, take, `${track}`, k, i); }
  auto(take, lane, k, i) { return this.#look(1, take, lane, k, i); }

  // Only if it is here already: for what stands in until the right tile has come.
  peek(kind, take, item, k, i) { return this.tiles.get(`${kind}:${take.take}:${k}:${i}:${item}`); }

  #look(kind, take, item, k, i) {
    const key = `${kind}:${take.take}:${k}:${i}:${item}`, tile = this.tiles.get(key);
    if (tile) {
      // most recently used goes to the end
      if (tile.used !== this.tick) { tile.used = this.tick; this.tiles.delete(key); this.tiles.set(key, tile); }
      if (tile.final) return tile;
    }
    const due = !tile || this.now() - tile.at >= (take.live ? LIVE_MS : tile.state === 1 || kind === 1 ? BUILD_MS : Infinity) || tile.rev !== this.layout.rev;
    if (due && this.now() - this.failedAt > RETRY_MS) {
      const g = `${kind}:${take.take}:${k}:${i}`;
      let w = this.wanted.get(g);
      if (!w) this.wanted.set(g, w = { kind, take, k, i, items: new Map() });
      w.items.set(item, key);
    }
    return tile;
  }

  endFrame() {
    this.tick = (this.tick || 0) + 1;
    for (const [g, a] of this.active) if (!this.wanted.has(g)) { a.abort.abort(); this.active.delete(g); }
    // the coarsest first: an overview is one small answer and fills the whole picture
    const todo = [...this.wanted.entries()].filter(([g]) => !this.active.has(g)).sort((a, b) => b[1].k - a[1].k);
    for (const [g, w] of todo) { if (this.active.size >= MAX_ACTIVE) break; this.#fetch(g, w); }
  }

  get busy() { return this.active.size > 0 || this.wanted.size > 0 || this.now() - this.failedAt <= RETRY_MS; }

  async #fetch(g, w) {
    const abort = new AbortController(), items = [...w.items.keys()].slice(0, 64);
    this.active.set(g, { abort, items });
    const list = encodeURIComponent(items.join(",")).replaceAll("%2C", ",").replaceAll("%3A", ":");
    const path = w.kind === 0
      ? `/api/arrange/peaks?take=${w.take.take}&k=${w.k}&first=${w.i * TILE}&n=${TILE}&tracks=${list}`
      : `/api/arrange/auto?take=${w.take.take}&k=${w.k}&first=${w.i * TILE}&n=${TILE}&lanes=${list}`;
    this.requests++;
    const rev = this.layout.rev, live = w.take.live, owner = `${w.take.take}@${w.take.start_ms}`;
    try {
      const buf = await this.get(path, abort.signal);
      const end = (w.i + 1) * TILE * 2 ** w.k;
      const list = w.kind === 0 ? parsePeaks(buf) : parseAuto(buf);
      if (!list) throw new Error("the daemon's answer has the wrong format");
      (w.kind === 0 ? list : list.lanes).forEach((t, n) => {
        const key = w.items.get(items[n]);
        if (!key) return;
        const tile = w.kind === 0
          ? { ...t, n: t.d.length / Math.max(1, 2 * t.ch), final: t.state === 2 || t.known >= end }
          : { ...t, state: list.state, final: list.state === 2 && !live };
        tile.at = this.now();
        tile.rev = rev;
        tile.owner = owner;
        tile.bytes = 200 + (t.d?.byteLength ?? 0) + (t.ev?.byteLength ?? 0);
        if (this.tiles.has(key)) this.#drop(key);
        this.tiles.set(key, tile);
        this.bytes += tile.bytes;
      });
      while (this.bytes > CACHE_BYTES && this.tiles.size > 64) this.#drop(this.tiles.keys().next().value);
      this.fetched += buf.byteLength;
    } catch (e) {
      if (abort.signal.aborted) { this.active.delete(g); return; }
      this.failedAt = this.now();
      this.log(`arrangement: ${e.message}`);
      setTimeout(() => this.changed(), RETRY_MS + 20);
    }
    if (this.active.get(g)?.abort === abort) this.active.delete(g);
    this.changed();
  }

  #drop(key) {
    const t = this.tiles.get(key);
    if (!t) return;
    this.bytes -= t.bytes;
    this.tiles.delete(key);
  }
}

export const laneKey = (l) => (l.t === "master" ? "master:0" : `${l.t}:${l.id}`) + (l.p === "send" ? `:send:${l.bus}` : `:${l.p}`);
