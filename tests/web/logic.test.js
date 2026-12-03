// Pure logic of the web page: run with  node --test tests/web/logic.test.js
import test from "node:test";
import assert from "node:assert/strict";
import * as L from "../../web/js/levels.js";
import * as P from "../../web/js/protocol.js";
import { Store } from "../../web/js/store.js";
import { Client } from "../../web/js/client.js";
import { MockServer } from "../../web/js/mock.js";

const near = (a, b, eps = 1e-9) => assert.ok(Math.abs(a - b) <= eps, `${a} != ${b}`);
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
async function until(f, ms = 3000) {
  const end = Date.now() + ms;
  while (!f()) { if (Date.now() > end) throw new Error(`timeout: ${f}`); await sleep(5); }
}

// ---- levels

test("the taper is the one of bm_fader_pos_to_db", () => {
  const t = new L.Taper();
  near(t.toDb(0), -60);
  near(t.toDb(1), 12);
  for (const x of [0.01, 0.25, 0.5, 0.75, 0.99]) near(t.toDb(x), -60 + 72 * Math.sqrt(x));   // bm_types.h
  near(t.toPos(0), (60 / 72) ** 2);
  for (const db of [-60, -48.3, -12, 0, 6.5, 12]) near(t.toDb(t.toPos(db)), db, 1e-9);
  near(t.toDb(-1), -60);
  near(t.toPos(99), 1);
});

test("a taper other than 2 follows the formula of `hello`", () => {
  const t = new L.Taper({ gain_min_db: -80, gain_max_db: 10, fader_taper: 3 });
  near(t.toDb(0.125), -80 + 90 * 0.5);
  near(t.toPos(-35), 0.125);
});

test("level text", () => {
  assert.equal(L.fmtDb(-60), "−∞");
  assert.equal(L.fmtDb(-60, -60, "off"), "off");
  assert.equal(L.fmtDb(-6.04), "−6.0");
  assert.equal(L.fmtDb(-0.04), "0.0");
  assert.equal(L.fmtPeak(-Infinity), "−∞");
  assert.equal(L.parseDb("−6,5 dB"), -6.5);
  assert.equal(L.parseDb("off"), -60);
  assert.equal(L.parseDb("-inf"), -60);
  assert.equal(L.parseDb("+40"), 12);
  assert.ok(Number.isNaN(L.parseDb("loud")));
  assert.ok(Number.isNaN(L.parseDb("")));
  assert.equal(L.fmtPan(-0.3), "L 30");
  assert.equal(L.fmtPan(0.001), "C");
  assert.equal(L.parsePan("l 30"), -0.3);
  assert.equal(L.parsePan("R12"), 0.12);
  assert.equal(L.parsePan("-50"), -0.5);
  assert.equal(L.parsePan("c"), 0);
});

test("time stays readable over many hours", () => {
  assert.equal(L.fmtTime(0, 48000), "0:00:00.0");
  assert.equal(L.fmtTime(48000 * 59.99, 48000), "0:00:59.9");
  assert.equal(L.fmtTime(48000 * (27 * 3600 + 3 * 60 + 4) + 24000, 48000), "27:03:04.5");
  assert.equal(L.fmtTime(96000 * 3600 * 240, 96000, false), "240:00:00");
  assert.equal(L.parseTime("1:02:03.5"), 3723.5);
  assert.equal(L.parseTime("90"), 90);
  assert.ok(Number.isNaN(L.parseTime("1:x")));
  assert.equal(L.fmtLeft(93206.7), "25 h 53 m");
  assert.equal(L.fmtLeft(null), "–");
});

// ---- wire format

// The example at the end of PROTOCOL.md section 6, byte for byte.
const EXAMPLE = `01 01 00 00  11 00 00 00  01 00 02 00  00 00 00 00
                 00 5c 26 05  00 00 00 00  00 00 00 00  00 00 00 00
                 a6 fd 00 80  4c fb 4c fb  30 f8 30 f8  00 80 00 80  4c fb 4c fb`;
const bytes = (hex) => Uint8Array.from(hex.trim().split(/\s+/), (x) => parseInt(x, 16)).buffer;

test("meter frame: the protocol's example", () => {
  const b = bytes(EXAMPLE);
  assert.equal(b.byteLength, 52);
  assert.equal(b.byteLength, P.meterFrameLength(1, 2));
  const f = P.decodeMeters(b);
  assert.deepEqual({ ...f, levels: [...f.levels] }, {
    version: 1, state: "stopped", rev: 17, nTracks: 1, nBuses: 2, engineFrame: 86400000, frame: 0,
    levels: [-602, -32768, -1204, -1204, -2000, -2000, -32768, -32768, -1204, -1204],
  });
  assert.deepEqual(new Uint8Array(P.encodeMeters({ ...f })), new Uint8Array(b));
});

test("meter frame: 64-bit positions, recording flag, frames to ignore", () => {
  const big = 48000 * 3600 * 300, levels = new Int16Array(2);
  const f = P.decodeMeters(P.encodeMeters({ state: "recording", rev: 4294967295, nTracks: 0, nBuses: 0, engineFrame: big + 7, frame: big, levels }));
  assert.equal(f.frame, big);
  assert.equal(f.engineFrame, big + 7);
  assert.equal(f.state, "recording");
  assert.ok(P.CHOICES.revMatches(f.rev, -1));                                     // u32 against a signed number
  const b = bytes(EXAMPLE);
  assert.equal(P.decodeMeters(b.slice(0, 48)), null);                             // wrong length
  assert.equal(P.decodeMeters(new ArrayBuffer(10)), null);
  const other = b.slice(0); new Uint8Array(other)[0] = 2;
  assert.equal(P.decodeMeters(other), null);                                      // unknown type
  const v2 = b.slice(0); new Uint8Array(v2)[1] = 2;
  assert.equal(P.decodeMeters(v2).version, 2);                                    // newer, same length: used
  const v2long = new Uint8Array(60); v2long.set(new Uint8Array(v2));
  assert.equal(P.decodeMeters(v2long.buffer), null);                              // newer, other length: ignored
});

test("levels and clip rules", () => {
  assert.equal(P.peakToLevel(1), 0);
  assert.equal(P.peakToLevel(0.5), -602);
  assert.equal(P.peakToLevel(0), P.SILENT);
  assert.ok(P.CHOICES.inputClipped(0) && !P.CHOICES.inputClipped(-1));
  assert.ok(P.CHOICES.outputClipped(1) && !P.CHOICES.outputClipped(0));
});

test("messages and parameter addresses", () => {
  assert.deepEqual(JSON.parse(P.encode("param", { t: "track", id: 3, p: "gain", v: -6.5 }, 41)), { op: "param", seq: 41, t: "track", id: 3, p: "gain", v: -6.5 });
  assert.ok(!P.encode("ping", { t: 1 }).includes("seq"));
  assert.equal(P.decode("nope"), null);
  assert.equal(P.decode("[1]"), null);
  assert.equal(P.decode('{"x":1}'), null);
  for (const m of [{ t: "track", id: 3, p: "send", bus: 2 }, { t: "bus", id: 1, p: "mute" }, { t: "master", p: "gain" }]) assert.deepEqual(P.keyTarget(P.paramKey(m)), m);
  assert.equal(P.paramKey({ t: "master", id: 0, p: "gain" }), P.paramKey({ t: "master", p: "gain" }));
  assert.equal(P.paramKey({ t: "track", id: 3, p: "gain", bus: 2 }), "track:3:gain");
});

// ---- state, revisions, values in the user's hand

const STATE = (rev, gain = -3.5) => ({
  op: "state", rev, session: { open: false }, engine: { running: false, inputs: [], master: { device: "" }, extra: [] },
  tracks: [{ id: 3, name: "Kick", channels: 1, input: { device: "", channel: 0 }, gain, pan: 0, mute: false, solo: false, arm: true, to_master: true, source: "live", sends: [{ bus: 1, level: -60, pre: false }] }],
  buses: [{ id: 1, name: "Bus 1", gain: 0, pan: 0, mute: false, solo: false }], master: { gain: 0, mute: false },
});

test("store: state, param, busy controls and conflicts", () => {
  const s = new Store();
  assert.ok(s.apply(STATE(17)).keys.includes("track:3:gain"));
  assert.equal(s.value("track:3:send:1"), -60);
  assert.equal(s.value("track:3:arm"), 1);
  assert.deepEqual(s.apply(STATE(18)).keys, []);                                  // nothing changed: nothing to redraw
  assert.deepEqual(s.apply({ op: "param", t: "track", id: 3, p: "gain", v: -6.5, src: "midi" }).keys, ["track:3:gain"]);
  assert.deepEqual(s.apply({ op: "param", t: "track", id: 3, p: "gain", v: -6.5000001, src: "ui" }).keys, []);
  assert.equal(s.apply({ op: "param", t: "track", id: 99, p: "gain", v: 0, src: "ui" }).lost, true);
  s.isBusy = (k) => k === "track:3:gain";
  assert.deepEqual(s.apply({ op: "param", t: "track", id: 3, p: "gain", v: -20, src: "auto" }).keys, []);
  assert.equal(s.value("track:3:gain"), -6.5);
  assert.ok(s.conflicts.has("track:3:gain"));
  s.apply(STATE(19, -40));
  assert.equal(s.value("track:3:gain"), -6.5);                                    // a state does not pull it away either
  s.isBusy = () => false;
  s.apply(STATE(2, -40));                                                         // a smaller rev (daemon restarted) is as good
  assert.equal(s.rev, 2);
  assert.equal(s.value("track:3:gain"), -40);
  s.apply({ op: "future.message", x: 1 });
});

// ---- the client against the mock daemon

function join(server, extra = {}) {
  const store = new Store(), log = { links: [], errors: [], frames: [], msgs: [] };
  const client = new Client({
    store, connect: () => server.socket(),
    on: { link: (l) => log.links.push(l), error: (e) => log.errors.push(e), meters: (f) => log.frames.push(f), message: (r, m) => log.msgs.push(m) }, ...extra,
  });
  client.start();
  return { store, client, log };
}

test("client: two pages stay in step, changes are rate-limited, the last value arrives", async () => {
  const server = new MockServer({ tracks: 4 }), a = join(server), b = join(server);
  try {
    await until(() => a.client.link === "synced" && b.client.link === "synced");
    const id = server.state.tracks[1].id, key = `track:${id}:gain`;
    a.client.hold(key);
    const t0 = performance.now();
    for (let i = 0; i < 60; i++) { a.client.set(key, -30 + i / 4); await sleep(4); }
    a.client.release(key);
    const took = performance.now() - t0;
    await until(() => server.state.tracks[1].gain === -15.25 && b.store.value(key) === -15.25);
    const sent = server.received.filter((m) => m.op === "param").length;
    assert.ok(sent <= took / 30 + 2, `${sent} messages in ${took} ms`);
    assert.ok(sent >= 4);
    assert.ok(!a.log.msgs.some((m) => m.op === "param"), "no echo to the page that made the change");

    // structure: ack carries the id, both see the new state, meters follow the new rev
    const r = await a.client.call("track.add", { name: "New", channels: 2 });
    await until(() => b.store.track(r.id)?.name === "New" && a.store.track(r.id));
    assert.equal(a.store.rev, b.store.rev);
    b.log.frames.length = 0;
    await until(() => b.log.frames.length > 0);
    assert.equal(b.log.frames[0].nTracks, 5);

    // a failed command rejects with the protocol's code
    await assert.rejects(b.client.call("track.remove", { id: 999 }), (e) => e.code === "not_found");
    await assert.rejects(b.client.call("no.such"), (e) => e.code === "unknown_op");
  } finally { a.client.stop(); b.client.stop(); server.destroy(); }
});

test("client: a held control is not fought, and is right again after it was let go", async () => {
  const server = new MockServer({ tracks: 2 }), a = join(server);
  try {
    await until(() => a.client.link === "synced");
    const id = server.state.tracks[0].id, key = `track:${id}:gain`, target = { t: "track", id, p: "gain" };
    a.client.hold(key);
    a.client.set(key, -10);
    await until(() => server.state.tracks[0].gain === -10);
    server.change(target, -25, "midi");
    await sleep(30);
    assert.equal(a.store.value(key), -10);
    a.client.release(key);
    await until(() => a.store.value(key) === -25);                                // through state.get
    assert.ok(server.received.some((m) => m.op === "state.get"));
  } finally { a.client.stop(); server.destroy(); }
});

test("client: reconnects and resynchronises everything", async () => {
  const server = new MockServer({ tracks: 3 }), a = join(server);
  try {
    await until(() => a.client.link === "synced");
    server.down = true;
    server.drop();
    await until(() => a.client.link === "lost");
    await assert.rejects(a.client.call("transport.record"), (e) => e.code === "lost");
    server.state.tracks[2].name = "Renamed meanwhile";
    server.state.rev = 1;
    server.change({ t: "master", p: "gain" }, -7, "midi");
    server.down = false;
    await until(() => a.client.link === "synced", 8000);
    assert.equal(a.store.state.tracks[2].name, "Renamed meanwhile");
    assert.equal(a.store.value("master:0:gain"), -7);
  } finally { a.client.stop(); server.destroy(); }
});

test("client: meter frames of another rev are ignored and end in a resync", async () => {
  const server = new MockServer({ tracks: 2 }), a = join(server);
  try {
    await until(() => a.client.link === "synced" && a.log.frames.length > 2);
    server.state.rev++;                                                           // a state message that never arrived
    await sleep(100);
    const n = a.log.frames.length;
    await sleep(100);
    assert.equal(a.log.frames.length, n);
    await until(() => a.log.frames.length > n, 4000);
    assert.equal(a.store.rev, server.state.rev);
  } finally { a.client.stop(); server.destroy(); }
});

test("client: another protocol number is refused", async () => {
  const server = new MockServer({ tracks: 1 });
  const a = join(server, {
    connect: () => {
      const s = server.socket(); let h = null;
      Object.defineProperty(s, "onmessage", { get: () => h && ((e) => h(typeof e.data === "string" ? { data: e.data.replace('"proto":1', '"proto":2') } : e)), set: (f) => { h = f; } });
      return s;
    },
  });
  try {
    await until(() => a.client.link === "incompatible");
    await sleep(50);
    assert.equal(a.store.state, null);
    await assert.rejects(a.client.call("transport.record"));
  } finally { a.client.stop(); server.destroy(); }
});
