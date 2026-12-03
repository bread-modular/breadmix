// The arithmetic of the arrangement view and its tile cache, in Node:
//   node --test tests/web/timeline.test.js
import test from "node:test";
import assert from "node:assert/strict";
import { TILE, Window, autoColumns, fmtRuler, levelFor, clipAt, clipsOf, loopDragged, loopHit, sampleLine, snapTo, ticks, waveColumns } from "../../web/js/timeline.js";
import { TileStore, laneKey, parseAuto, parsePeaks } from "../../web/js/tiles.js";

test("the window: zoom keeps the frame under the pointer, limits hold", () => {
  const w = new Window(), total = 8 * 3600 * 48000;
  w.w = 1600;
  w.fit(total);
  assert.ok(w.x(total) <= 1600.001 && w.t0 === 0);
  for (const x of [0, 333, 1200]) {
    for (let i = 0; i < 200; i++) {
      const before = w.frame(x);
      w.zoom(x, 0.9, total);
      assert.ok(Math.abs(w.frame(x) - before) <= w.fpp * 0.01 + 1e-3, `${w.frame(x)} ${before}`);
    }
    assert.ok(w.span / 48000 < 0.001, "down to less than a millisecond");
    for (let i = 0; i < 400; i++) w.zoom(x, 1.2, total);
    assert.ok(w.t0 === 0 && w.span >= total);
  }
  w.t0 = 1e15;
  w.limit(total);
  assert.ok(w.t0 + w.span <= total * 1.081 + 1);
});

test("the ruler: labels far enough apart, at round times, at every zoom", () => {
  const w = new Window();
  w.w = 1600;
  for (let fpp = 0.02; fpp < 2e6; fpp *= 1.37) {
    w.fpp = fpp;
    w.t0 = 48000 * 3723.4;
    const t = ticks(w, 48000), labels = t.filter((x) => x.label);
    assert.ok(labels.length >= 1 || w.span / 48000 > 1e6, `fpp ${fpp}`);
    for (let i = 1; i < labels.length; i++) assert.ok(labels[i].x - labels[i - 1].x >= 95.9, `fpp ${fpp}`);
    assert.equal(new Set(labels.map((l) => l.label)).size, labels.length, `distinct labels, fpp ${fpp}`);
    assert.ok(t.length < 400);
  }
  assert.equal(fmtRuler(3723.25, 0.05), "1:02:03.25");
  assert.equal(fmtRuler(3723.25, 60), "1:02:03");
  assert.equal(fmtRuler(59.9996, 0.0005), "0:00:59.9996");
});

test("levels", () => {
  assert.equal(levelFor(1), 0);
  assert.equal(levelFor(0.1), 0);
  assert.equal(levelFor(255), 7);
  assert.equal(levelFor(256), 8);
  assert.equal(levelFor(1e12), 30);
});

// a signal, and tiles made from it the way the daemon makes them
const signal = Float64Array.from({ length: 300000 }, (_, i) => Math.round(Math.sin(i / 700) * 20000 + Math.sin(i * 1.7) * 3000 + (i % 40011 === 0 ? 9000 : 0)));
function tilesOf(levels, ch = 1) {
  const cache = new Map();
  return (k, i) => {
    if (!levels.includes(k) || i < 0) return undefined;
    const key = `${k}:${i}`;
    if (!cache.has(key)) {
      const d = new Int16Array(TILE * ch * 2), size = 2 ** k;
      for (let c = 0; c < TILE; c++) for (let q = 0; q < ch; q++) {
        let lo = 32767, hi = -32768;
        const a = (i * TILE + c) * size;
        for (let f = a; f < Math.min(signal.length, a + size); f++) { const v = q ? -signal[f] : signal[f]; if (v < lo) lo = v; if (v > hi) hi = v; }
        d[(c * ch + q) * 2] = lo;
        d[(c * ch + q) * 2 + 1] = hi;
      }
      cache.set(key, { ch, d });
    }
    return cache.get(key);
  };
}

test("waveform columns: never less than the peak in the pixel, from any level", () => {
  const n = 800, lo = new Float64Array(n), hi = new Float64Array(n);
  for (const [k, per] of [[4, 20], [6, 100], [8, 300]]) {
    for (const channel of [0, 1]) {
      const get = tilesOf([k], 2);
      const from = 12345.6;
      assert.ok(waveColumns(get, k, channel, from, per, n, lo, hi));
      for (let x = 0; x < n; x++) {
        const a = Math.ceil(from + x * per), b = Math.floor(from + (x + 1) * per);
        let mn = Infinity, mx = -Infinity;
        for (let f = a; f < b; f++) { const v = channel ? -signal[f] : signal[f]; if (v < mn) mn = v; if (v > mx) mx = v; }
        if (b > signal.length) break;
        assert.ok(lo[x] <= mn && hi[x] >= mx, `k ${k} x ${x}: ${lo[x]} ${mn} ${hi[x]} ${mx}`);
      }
    }
  }
  // the tile of this level is missing: a coarser one stands in, then its absence shows
  const coarse = tilesOf([10]);
  assert.ok(waveColumns(coarse, 6, 0, 0, 100, 200, lo, hi));
  assert.ok(lo[10] <= hi[10]);
  assert.ok(!waveColumns(() => undefined, 6, 0, 0, 100, 200, lo, hi));
  assert.ok(lo[5] > hi[5]);
  assert.ok(!waveColumns(tilesOf([6]), 6, 0, 10e6, 100, 50, lo, hi), "past the end: nothing");
  const at = signal.length - 100;
  waveColumns(tilesOf([6]), 6, 0, at, 10, 50, lo, hi);
  assert.ok(lo[0] <= hi[0] && lo[20] > hi[20], "the end of the audio shows");
});

test("the line between samples", () => {
  const out = new Float64Array(200), from = 5000.25;
  sampleLine(tilesOf([0]), 0, from, 0.1, 200, out);
  for (let x = 0; x < 200; x += 7) {
    const f = from + x * 0.1, n = Math.floor(f), want = signal[n] + (signal[n + 1] - signal[n]) * (f - n);
    assert.ok(Math.abs(out[x] - want) < 1.001, `${x}: ${out[x]} ${want}`);
  }
});

// ---- automation: events and columns draw the same curve

const events = [];
for (let i = 0, f = 0, v = 0; i < 400; i++) { f += 37 + ((i * 7919) % 900); v = Math.round(Math.sin(i / 9) * 100) / 10; events.push([f, v]); }
const valueAt = (f) => { let v = -5; for (const [g, x] of events) { if (g > f) break; v = x; } return v; };
const eventTiles = (k) => (kk, i) => {
  const size = 2 ** kk, a = i * TILE * size, b = a + TILE * size;
  if (kk !== k || i < 0) return undefined;
  const inside = events.filter(([f]) => f >= a && f < b);
  const ev = new Float64Array(inside.length * 2);
  inside.forEach(([f, v], n) => { ev[2 * n] = f; ev[2 * n + 1] = v; });
  return { mode: 1, start: valueAt(a - 0.5), ev };
};
const columnTiles = (k) => (kk, i) => {
  if (kk !== k || i < 0) return undefined;
  const size = 2 ** kk, d = new Float32Array(TILE * 3);
  for (let c = 0; c < TILE; c++) {
    const a = (i * TILE + c) * size;
    let mn = valueAt(a - 0.5), mx = mn, last = mn;
    for (const [f, v] of events) if (f >= a && f < a + size) { mn = Math.min(mn, v); mx = Math.max(mx, v); last = v; }
    d.set([mn, mx, last], c * 3);
  }
  return { mode: 2, start: valueAt(i * TILE * size - 0.5), d };
};

test("automation columns: every change is inside its pixel", () => {
  const n = 600, lo = new Float64Array(n), hi = new Float64Array(n);
  for (const [k, per, tiles] of [[6, 64, eventTiles(6)], [6, 200, eventTiles(6)], [8, 300, columnTiles(8)], [8, 256, columnTiles(8)]]) {
    const from = 3000;
    autoColumns(tiles, k, from, per, n, lo, hi);
    for (let x = 0; x < n; x++) {
      const a = from + x * per, b = a + per;
      const start = valueAt(a);
      let mn = start, mx = start;
      for (const [f, v] of events) if (f > a && f < b) { mn = Math.min(mn, v); mx = Math.max(mx, v); }
      if (!(lo[x] <= mn + 1e-4 && hi[x] >= mx - 1e-4)) assert.fail(`k ${k} per ${per} x ${x}: ${lo[x]}..${hi[x]}, want ${mn}..${mx}`);
    }
  }
  autoColumns(eventTiles(6), 6, -2000, 64, 100, lo, hi);
  assert.ok(Number.isNaN(lo[3]), "before the take: nothing");
  autoColumns(() => ({ mode: 0, start: NaN }), 6, 0, 64, 10, lo, hi);
  assert.ok(Number.isNaN(lo[3]), "not in the log: nothing");
  // a coarser tile stands in
  autoColumns(columnTiles(9), 6, 0, 64, 100, lo, hi);
  assert.ok(!Number.isNaN(lo[50]));
});

// ---- the cache

function reply(kind, { take = 1, items, k, first, n, state = 2, known = 1e12 }) {
  const parts = [], head = new DataView(new ArrayBuffer(24));
  head.setUint32(0, kind === 0 ? 0x424d5052 : 0x424d4152, false);
  head.setUint16(4, 1, true);
  head.setUint16(6, items.length, true);
  head.setUint32(8, take, true);
  parts.push(new Uint8Array(head.buffer));
  const body = new Uint8Array(items.length * (24 + n * 4)), dv = new DataView(body.buffer);
  items.forEach((id, i) => {
    const at = i * (24 + n * 4);
    dv.setUint32(at, Number(id), true);
    dv.setUint8(at + 4, 1);
    dv.setUint8(at + 5, state);
    dv.setUint32(at + 8, n, true);
    dv.setUint32(at + 16, known % 4294967296, true);
    dv.setUint32(at + 20, Math.floor(known / 4294967296), true);
    for (let c = 0; c < n; c++) { dv.setInt16(at + 24 + 4 * c, -100 * i, true); dv.setInt16(at + 26 + 4 * c, 100 * (c % 50), true); }
  });
  parts.push(body);
  const out = new Uint8Array(parts.reduce((s, p) => s + p.byteLength, 0));
  let at = 0;
  for (const p of parts) { out.set(p, at); at += p.byteLength; }
  return out.buffer;
}
const layout = (over = {}) => ({ rev: 1, sample_rate: 48000, takes: [{ take: 1, pos: 0, length: 4800000, sample_rate: 48000, start_ms: 5, recording: false, live: false, recovered: false, auto: "ready", tracks: [{ id: 3, channels: 1, peaks: "ready", frames: 4800000 }], lanes: [{ t: "track", id: 3, p: "send", bus: 2, n: 9 }], ...over }] });

test("tiles: asked for once, in batches, dropped when nobody looks, kept in bounds", async () => {
  let t = 0;
  const asked = [], aborted = [];
  const s = new TileStore({
    now: () => t,
    get: async (path, signal) => {
      if (path === "/api/arrange") return layout();
      const u = new URL(path, "http://x"), q = u.searchParams;
      asked.push(path);
      signal.addEventListener("abort", () => aborted.push(path));
      if (q.get("k") === "0") await new Promise((r) => setTimeout(r, 30));
      if (signal.aborted) throw new Error("aborted");
      return reply(0, { items: q.get("tracks").split(","), k: Number(q.get("k")), first: Number(q.get("first")), n: Number(q.get("n")), state: q.get("k") === "12" ? 1 : 2, known: q.get("k") === "12" ? 1000 : 1e12 });
    },
  });
  await s.refresh();
  assert.equal(s.layout.takes.length, 1);
  const take = s.take(1), look = (k, i, ...ids) => ids.map((x) => s.peaks(take, x, k, i));
  s.beginFrame();
  assert.deepEqual(look(10, 2, 3, 4, 5), [undefined, undefined, undefined]);
  look(10, 3, 3);
  s.endFrame();
  await new Promise((r) => setTimeout(r, 10));
  assert.equal(asked.length, 2, "one request per tile, for all its tracks");
  assert.match(asked[0], /tracks=3,4,5$/);
  s.beginFrame();
  assert.equal(look(10, 2, 3, 4, 5).filter(Boolean).length, 3);
  s.endFrame();
  assert.equal(asked.length, 2, "complete tiles are not asked for again");

  // a tile that is being written is, after a while
  s.beginFrame(); look(12, 0, 3); s.endFrame();
  await new Promise((r) => setTimeout(r, 10));
  s.beginFrame(); look(12, 0, 3); s.endFrame();
  assert.equal(asked.length, 3);
  t += 1200;
  s.beginFrame(); look(12, 0, 3); s.endFrame();
  await new Promise((r) => setTimeout(r, 10));
  assert.equal(asked.length, 4);

  // scrolled away before the answer: not waited for
  s.beginFrame(); look(0, 7, 3); s.endFrame();
  s.beginFrame(); look(0, 9, 3); s.endFrame();
  await new Promise((r) => setTimeout(r, 60));
  assert.ok(aborted.some((p) => /first=7168&/.test(p)));

  // memory stays bounded however far one scrolls
  for (let i = 0; i < 200; i++) {
    s.beginFrame();
    for (let id = 1; id < 60; id++) s.peaks(take, id, 4, i);
    s.endFrame();
    await new Promise((r) => setTimeout(r, 0));
  }
  await new Promise((r) => setTimeout(r, 30));
  assert.ok(s.bytes < 60e6, `${s.bytes}`);
  // a take whose start changed is another take: its tiles go
  const before = s.tiles.size;
  s.setLayout(layout({ start_ms: 99 }));
  assert.ok(s.tiles.size < before && s.tiles.size === 0, `${s.tiles.size}`);
});

test("an answer of the wrong kind is refused", async () => {
  let failures = 0;
  const s = new TileStore({ get: async () => new ArrayBuffer(50), log: () => failures++, now: () => 1e6 });
  s.setLayout(layout());
  s.beginFrame(); s.peaks(s.take(1), 3, 1, 0); s.endFrame();
  await new Promise((r) => setTimeout(r, 10));
  assert.equal(failures, 1);
  assert.equal(s.tiles.size, 0);
  assert.equal(parsePeaks(new ArrayBuffer(10)), null);
  assert.equal(parseAuto(new ArrayBuffer(40)), null);
});

test("names, clips and edges", () => {
  assert.equal(laneKey({ t: "track", id: 3, p: "send", bus: 2 }), "track:3:send:2");
  assert.equal(laneKey({ t: "master", p: "gain" }), "master:0:gain");
  assert.deepEqual(clipsOf(100), [[0, 100]]);
  assert.deepEqual(clipsOf(100, [[0, 10], [40, 60], [90, 100]]), [[10, 40], [60, 90]]);
  assert.deepEqual(clipsOf(100, [[30, 500]]), [[0, 30]]);
  assert.deepEqual(clipsOf(100, [[0, 100]]), []);
  assert.deepEqual(clipsOf(0), []);
  const clips = clipsOf(100, [[40, 60]]);
  assert.deepEqual(clipAt(clips, 39.9), [0, 40]);
  assert.equal(clipAt(clips, 40), null);
  assert.deepEqual(clipAt(clips, 60), [60, 100]);
  assert.equal(snapTo(43, [0, 40, 100], 5), 40);
  assert.equal(snapTo(46, [0, 40, 100], 5), 46);
  assert.equal(snapTo(50, [47, 52], 5), 52);
});

test("the loop brace: what a press takes hold of, and where a drag leaves it", () => {
  const w = new Window();
  w.w = 1000; w.fpp = 100; w.t0 = 0;                     // 100 frames a pixel
  const loop = [20000, 60000];                           // pixels 200 .. 600
  assert.equal(loopHit(w, null, 300), null);
  assert.equal(loopHit(w, [5, 5], 0), null);
  assert.equal(loopHit(w, loop, 196), "start");
  assert.equal(loopHit(w, loop, 204), "start");
  assert.equal(loopHit(w, loop, 206), "move");
  assert.equal(loopHit(w, loop, 400), "move");
  assert.equal(loopHit(w, loop, 597), "end");
  assert.equal(loopHit(w, loop, 605), "end");
  assert.equal(loopHit(w, loop, 606), null);
  assert.equal(loopHit(w, loop, 100), null);
  // a brace of 9 pixels: its edges take 3 each, its middle moves it
  assert.equal(loopHit(w, [20000, 20900], 204), "move");
  assert.equal(loopHit(w, [20000, 20900], 202), "start");
  assert.equal(loopHit(w, [20000, 20900], 207), "end");

  const total = 100000, min = 480;
  assert.deepEqual(loopDragged("new", null, 30000, 10000, total, min), [10000, 30000]);
  assert.deepEqual(loopDragged("new", null, 30000, 30100, total, min), [30000, 30480]);
  assert.deepEqual(loopDragged("new", null, 30000, 29900, total, min), [29520, 30000]);
  assert.deepEqual(loopDragged("new", null, 99900, 99950, total, min), [99520, 100000]);
  assert.deepEqual(loopDragged("new", null, -50, 200000, total, min), [0, 100000]);
  assert.deepEqual(loopDragged("start", loop, 20000, 5000, total, min), [5000, 60000]);
  assert.deepEqual(loopDragged("start", loop, 20000, 70000, total, min), [59520, 60000]);
  assert.deepEqual(loopDragged("end", loop, 60000, 90000, total, min), [20000, 90000]);
  assert.deepEqual(loopDragged("end", loop, 60000, 0, total, min), [20000, 20480]);
  assert.deepEqual(loopDragged("end", loop, 60000, 150000, total, min), [20000, 100000]);
  assert.deepEqual(loopDragged("move", loop, 30000, 35000, total, min), [25000, 65000]);
  assert.deepEqual(loopDragged("move", loop, 30000, 0, total, min), [0, 40000]);
  assert.deepEqual(loopDragged("move", loop, 30000, 99000, total, min), [60000, 100000]);
});
