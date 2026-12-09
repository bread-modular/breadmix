// Pure logic of the web page: run with  node --test tests/web/logic.test.js
import test from "node:test";
import assert from "node:assert/strict";
import * as L from "../../web/js/levels.js";
import * as P from "../../web/js/protocol.js";
import { Store } from "../../web/js/store.js";
import { Client } from "../../web/js/client.js";
import { fxSpec } from "../../web/js/fx.js";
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

test("store: the take's mix beside the live one", () => {
  const s = new Store(), gain = "track:3:gain", mute = "track:3:mute", P3 = { t: "track", id: 3 };
  s.apply(STATE(17));
  assert.ok(P.isTakeKey(gain) && P.isTakeKey("track:3:send:1") && !P.isTakeKey("track:3:send_pre:1") && !P.isTakeKey("track:3:arm"));
  const mix = { op: "take_mix", take: 1, values: [{ ...P3, p: "gain", v: -12, edited: false }, { ...P3, p: "mute", v: 1, edited: true }] };
  assert.deepEqual(s.apply(mix).keys, []);                                        // LIVE shows nothing of it
  assert.equal(s.value(gain), -3.5);
  assert.equal(s.isEdited(mute), false);
  assert.equal(s.wire(gain), gain);

  s.mode = "take";
  assert.equal(s.value(gain), -12);
  assert.equal(s.value(mute), 1);
  assert.equal(s.value("track:3:pan"), 0);                                        // the take has none: the live one
  assert.deepEqual([s.isEdited(gain), s.isEdited(mute)], [false, true]);
  assert.deepEqual([s.canSet(gain), s.canSet("track:3:arm"), s.wire(gain), s.wire("track:3:arm")], [true, false, `@${gain}`, "track:3:arm"]);
  assert.deepEqual(s.apply({ op: "take_param", ...P3, p: "gain", v: -20, edited: false }).keys, [gain]);
  assert.equal(s.value(gain), -20);
  s.apply({ op: "param", ...P3, p: "gain", v: 6, src: "midi" });                    // a controller moves the live one
  assert.equal(s.value(gain), -20);
  s.setLocal(s.wire(gain), -1);
  assert.deepEqual([s.value(gain), s.isEdited(gain)], [-1, true]);
  s.isBusy = (k) => k === `@${gain}`;
  s.apply(mix);
  s.apply({ op: "take_param", ...P3, p: "gain", v: -30, edited: false });
  assert.equal(s.value(gain), -1);                                                // not out of the hand
  assert.ok(s.conflicts.has(`@${gain}`));
  s.apply(STATE(18, 6));
  assert.ok(s.conflicts.has(`@${gain}`));
  s.isBusy = () => false;
  s.apply({ op: "take_param", ...P3, p: "mute", v: null, edited: false });
  assert.deepEqual([s.value(mute), s.isEdited(mute)], [0, false]);
  s.mode = "live";
  assert.equal(s.value(gain), 6);
});

test("store: AUTOMATION off and muted lanes make a control the live one", () => {
  const s = new Store(), gain = "track:3:gain", mute = "track:3:mute", P3 = { t: "track", id: 3 };
  s.apply(STATE(17));
  s.apply({ op: "take_mix", take: 1, values: [{ ...P3, p: "gain", v: -12, edited: true }, { ...P3, p: "mute", v: 1, edited: false }] });
  const tr = (automation, muted_lanes = []) => s.apply({ op: "transport", state: "stopped", frame: 0, take: 1, length: 9, recording_take: 0, sample_rate: 48000, automation, muted_lanes });
  assert.deepEqual(tr(true).keys, []);
  assert.equal(s.automation, "on");
  s.mode = "take";
  assert.deepEqual([s.value(gain), s.isEdited(gain), s.wire(gain)], [-12, true, `@${gain}`]);
  const r = tr(true, [{ ...P3, p: "gain" }]);
  assert.deepEqual(r.keys, [gain]);                                               // only what changed hands
  assert.equal(s.automation, "some");
  assert.deepEqual([s.value(gain), s.isEdited(gain), s.wire(gain), s.canSet(gain)], [-3.5, false, gain, true]);
  assert.deepEqual([s.value(mute), s.wire(mute)], [1, `@${mute}`]);
  assert.ok(tr(false, [{ ...P3, p: "gain" }]).keys.includes(mute));               // every take key
  assert.equal(s.automation, "off");
  assert.deepEqual([s.value(mute), s.wire(mute), s.canSet("track:3:arm")], [0, mute, false]);
  tr(true);
  assert.deepEqual([s.automation, s.value(gain), s.value(mute)], ["on", -12, 1]);
  assert.deepEqual(tr(true, undefined).keys, []);                                 // a daemon without the member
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

test("client: in the mode take the same control edits the take and leaves the live mix", async () => {
  const server = new MockServer({ tracks: 4 }), a = join(server), b = join(server);
  try {
    await until(() => a.client.link === "synced" && b.client.link === "synced");
    await a.client.call("take.select", { take: 2 });
    await until(() => b.store.takeValues.size > 0);
    const key = `track:${server.state.tracks[1].id}:gain`, live = server.state.tracks[1].gain;
    a.store.mode = b.store.mode = "take";
    a.client.hold(key);
    a.client.set(key, -22);
    a.client.release(key);
    await until(() => b.store.value(key) === -22 && b.store.isEdited(key));
    assert.equal(server.state.tracks[1].gain, live);
    server.change(P.keyTarget(key), -33, "midi");                                 // live moves, the take does not
    await until(() => b.store.values.get(key) === -33);
    assert.equal(b.store.value(key), -22);
    // a hand that is on the control when the page changes to the other mix does not stay there
    a.client.hold(key);
    a.client.letGo();
    a.store.mode = "live";
    a.client.release(key);
    assert.equal(a.client.held.size, 0);
    assert.equal(a.store.value(key), -33);
    await a.client.call("take.reset");
    await until(() => !b.store.isEdited(key) && b.store.value(key) !== -22);
    await assert.rejects(a.client.call("take.param", { t: "track", id: server.state.tracks[1].id, p: "arm", v: 1 }), (e) => e.code === "invalid");
  } finally { a.client.stop(); b.client.stop(); server.destroy(); }
});

test("client: an open take gesture cannot follow a second page from take 1 to 2 and back", async () => {
  const server = new MockServer(), a = join(server), b = join(server);
  try {
    await until(() => a.client.link === "synced" && b.client.link === "synced");
    await b.client.call("take.select", { take: 1 });
    await until(() => a.store.transport.take === 1 && a.store.takeValues.size);
    a.store.mode = b.store.mode = "take";
    const key = "master:0:gain", old = a.store.transport.take_instance;
    const g = a.client.hold(key);
    a.client.set(key, -20, g);
    await until(() => b.store.value(key) === -20);
    await b.client.call("take.select", { take: 2 });
    await until(() => a.store.transport.take === 2);
    assert.equal(a.client.isHolding(key, g), false);
    await assert.rejects(a.client.call("take.param", { t: "master", p: "gain", v: -40, take_instance: old }), { code: "stale_target" });
    await b.client.call("take.select", { take: 1 });
    await until(() => a.store.transport.take === 1);
    a.client.set(key, -50, g);
    a.client.release(key, g);
    await assert.rejects(a.client.call("take.param", { t: "master", p: "gain", v: -40, take_instance: old }), { code: "stale_target" });
    assert.equal(a.store.value(key), -20);
    assert.equal(server.edits.get(1).get(key), -20);
    assert.equal(server.edits.get(2)?.has(key) ?? false, false);
  } finally { a.client.stop(); b.client.stop(); server.destroy(); }
});

for (const target of ["take", "slot"]) {
  test(`controls: a wheel burst cannot follow a second page's ${target} change`, async () => {
    class KnobNode extends EventTarget {
      dataset = {};
      classList = { toggle() {} };
      setAttribute() {}
      append() {}
    }
    globalThis.document = { addEventListener() {}, createElementNS: () => new KnobNode() };
    const server = new MockServer(), a = join(server), b = join(server);
    let controls, knob;
    try {
      const { Controls } = await import("../../web/js/controls.js");
      controls = new Controls(a.client, a.store);
      await until(() => a.client.link === "synced" && b.client.link === "synced");
      const take = target === "take", slot = { strip: "track", id: server.state.tracks[0].id, slot: 0 };
      const key = take ? "master:0:gain" : P.fxKey(slot.strip, slot.id, slot.slot, "glue", 0);
      const instance = (store = a.store) => {
        if (take) return store.transport.take_instance;
        const effect = store.insert(slot.strip, slot.id, slot.slot);
        return effect?.type === "glue" ? effect.instance : undefined;
      };
      const insert = (type) => b.client.call("insert_set", { ...slot, type });
      if (take) {
        await b.client.call("take.select", { take: 1 });
        await until(() => [a, b].every(({ store }) => store.transport.take === 1 && store.takeValues.has(key)));
        a.store.mode = b.store.mode = "take";
      } else {
        await insert("glue");
        await until(() => instance() !== undefined && instance(b.store) === instance());
      }
      const old = instance(), op = take ? "take.param" : "insert_param";
      const writes = () => server.received.filter((m) => m.op === op);
      knob = controls.knob(key, key, take ? "gain" : fxSpec(a.store.fx.get("glue").params[0]));
      const wheel = (timeStamp) => {
        const event = Object.assign(new Event("wheel", { cancelable: true }), { deltaY: -100, deltaX: 0, deltaMode: 0 });
        Object.defineProperty(event, "timeStamp", { value: timeStamp });
        knob.node.dispatchEvent(event);
        assert.ok(event.defaultPrevented);
      };
      const before = b.store.value(key);
      wheel(100);
      await until(() => b.store.value(key) !== before);
      const [first] = writes();
      const identityField = take ? "take_instance" : "instance";
      assert.equal(first[identityField], old);

      if (take) {
        await b.client.call("take.select", { take: 2 });
        await until(() => [a, b].every(({ store }) => store.transport.take === 2 && !store.isEdited(key)));
      } else {
        await insert("");
        await insert("glue"); // same key and type, but a different effect instance
        await until(() => instance() !== undefined && instance() !== old && instance(b.store) === instance());
      }
      const replacement = a.store.value(key);
      for (const time of [300, 500, 849]) wheel(time);
      assert.equal(a.store.value(key), replacement, "the tail of the burst must not edit the replacement");
      assert.equal(a.client.gestureSeq.toString(36), first.gesture, "no token is minted within the burst");

      wheel(1200); // 351 ms after the last ignored event
      await until(() => b.store.value(key) !== replacement);
      const sent = writes();
      assert.equal(sent.length, 2);
      assert.notEqual(sent[1].gesture, first.gesture);
      assert.equal(sent[1][identityField], instance());
    } finally {
      if (knob) controls.unbind(knob.view);
      a.client.stop(); b.client.stop(); server.destroy();
      delete globalThis.document;
    }
  });
}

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

test("store: history availability from snapshots, compact updates and reconnect", () => {
  const store = new Store();
  const state = { op: "state", rev: 1, tracks: [], buses: [], master: {}, session: { open: false, undo: true, redo: false } };
  store.apply(state);
  assert.deepEqual(store.history, { canUndo: true, canRedo: false });
  store.apply({ op: "session_history", undo: false, redo: true });
  assert.deepEqual(store.history, { canUndo: false, canRedo: true });
  store.apply({ ...state, canUndo: false, canRedo: false });
  assert.deepEqual(store.history, { canUndo: false, canRedo: false });
  store.apply({ op: "history", canUndo: true, canRedo: true });
  store.reset();
  assert.deepEqual(store.history, { canUndo: false, canRedo: false });
});

test("global history: multi-field throttled edits flush before a group command and before undo", async () => {
  const server = new MockServer({ session: false, tracks: 2 }), a = join(server), b = join(server);
  try {
    await until(() => a.client.link === "synced" && b.client.link === "synced");
    const [t] = server.state.tracks, gain = `track:${t.id}:gain`, pan = `track:${t.id}:pan`;
    const first = [t.gain, t.pan], gesture = a.client.hold(gain);
    a.client.hold(pan, gesture);
    a.client.set(gain, -10); a.client.set(pan, .1);
    a.client.set(gain, -11); a.client.set(pan, .2);
    const { id } = await a.client.call("group_create", { tracks: [t.id] });
    await until(() => b.store.history.canUndo && b.store.track(t.id).group_id === id);
    const changes = server.received.filter(m => m.op === "param" || m.op === "group_create");
    assert.deepEqual(changes.map(m => m.op), ["param", "param", "param", "param", "group_create"]);
    assert.ok(changes.slice(0, 4).every(m => typeof m.gesture === "string" && m.gesture === gesture.id));
    await b.client.call("session.undo");
    await until(() => b.store.track(t.id).group_id === 0);
    assert.deepEqual([b.store.value(gain), b.store.value(pan)], [-11, .2]);
    a.client.release(gain, gesture); a.client.release(pan, gesture);
    await b.client.call("session.undo");
    await until(() => !b.store.history.canUndo);
    assert.deepEqual([b.store.value(gain), b.store.value(pan)], first);
    await b.client.call("session.redo");
    await until(() => a.store.value(gain) === -11);

    const nudge = a.client.hold(gain);
    a.client.set(gain, -20); a.client.set(gain, -21);
    await a.client.call("session.undo");
    await until(() => a.store.value(gain) === -11 && a.store.history.canRedo);
    assert.ok(!a.client.isHolding(gain, nudge));
    await a.client.call("session.redo");
    await until(() => a.store.value(gain) === -21);
    assert.equal(b.store.track(t.id).group_id, 0, "new edit forked away from the undone group creation");
  } finally { a.client.stop(); b.client.stop(); server.destroy(); }
});

test("global history: equal gesture strings from different clients do not merge", async () => {
  const server = new MockServer({ session: false }), a = join(server), b = join(server);
  try {
    await until(() => a.client.link === "synced" && b.client.link === "synced");
    const target = { t: "master", p: "gain", gesture: "1" }, key = "master:0:gain";
    await a.client.call("param", { ...target, v: -10 });
    await b.client.call("param", { ...target, v: -15 });
    await b.client.call("session.undo");
    await until(() => b.store.value(key) === -10);
    assert.equal(b.store.history.canUndo, true);
    await a.client.call("session.undo");
    await until(() => b.store.value(key) === 0 && !b.store.history.canUndo);
    await a.client.call("param", { ...target, v: 0 });
    await assert.rejects(a.client.call("param", { ...target, gesture: 1, v: -1 }), e => e.code === "bad_request");
    assert.deepEqual(a.store.history, { canUndo: false, canRedo: true }, "no-op and failed edit kept redo");
  } finally { a.client.stop(); b.client.stop(); server.destroy(); }
});

test("global history: take cuts and mixes share chronology without changing navigation or resurrecting takes", async () => {
  const server = new MockServer({ tracks: 2 }), a = join(server);
  try {
    await until(() => a.client.link === "synced");
    const id = server.state.tracks[0].id, gain = `track:${id}:gain`, target = { t: "track", id, p: "gain" };
    await a.client.call("take.select", { take: 1 });
    a.store.mode = "take";
    const gesture = a.client.hold(gain);
    a.client.set(gain, -15); a.client.set(gain, -18);
    a.client.release(gain, gesture);
    await a.client.call("take.cut", { take: 1, from: 100, to: 200, tracks: [id] });
    await a.client.call("take.reset", target);
    await a.client.call("take.select", { take: 2 });
    await a.client.call("session.undo"); // reset, for take 1, not the selected take
    assert.equal(a.store.transport.take, 2);
    assert.equal(server.edits.get(1).get(gain), -18);
    await a.client.call("session.undo"); // cut
    const arrange = await (await server.fetch("/api/arrange")).json();
    assert.deepEqual(arrange.takes[0].tracks[0].cuts, []);
    await a.client.call("session.undo"); // mix gesture
    assert.equal(server.edits.get(1).has(gain), false);
    await a.client.call("session.redo");
    await a.client.call("session.redo");
    await a.client.call("session.redo");
    assert.equal(server.edits.get(1).has(gain), false);
    assert.deepEqual((await (await server.fetch("/api/arrange")).json()).takes[0].tracks[0].cuts, [[100, 200]]);
    await a.client.call("take.delete", { take: 1 });
    await until(() => !a.store.history.canUndo && !a.store.history.canRedo);
    assert.equal(a.store.transport.take, 2);
    assert.ok(!server.takes.some(t => t.take === 1));
  } finally { a.client.stop(); server.destroy(); }
});

test("global history: the mock retains exactly 500 accepted edits", async () => {
  const server = new MockServer({ tracks: 0, session: false }), a = join(server);
  try {
    await until(() => a.client.link === "synced");
    const target = { t: "master", p: "gain" }, key = "master:0:gain";
    await a.client.call("param", { ...target, v: -3 });
    await Promise.all(Array.from({ length: 500 }, (_, i) => a.client.call("param", { ...target, v: i % 2 ? -5 : -4 })));
    await Promise.all(Array.from({ length: 500 }, () => a.client.call("session.undo")));
    await until(() => !a.store.history.canUndo && a.store.value(key) === -3);
    await assert.rejects(a.client.call("session.undo"), e => e.code === "not_found");
    assert.equal(a.store.history.canRedo, true);
  } finally { a.client.stop(); server.destroy(); }
});

test("store output helpers: device list, channel changes and switching cards", () => {
  const s = new Store();
  s.apply({
    op: "devices",
    audio: [
      { id: "dev:a", name: "Card A", in: 18, out: 20, default: true, busy: false },
      { id: "dev:b", name: "Card B", in: 8, out: 8, default: false, busy: false },
      { id: "dev:mic", name: "USB Mic", in: 2, out: 0, default: false, busy: false },
      { id: "dev:spk", name: "Speakers", in: 0, out: 2, default: false, busy: false },
      { id: "dev:busy", name: "HDMI", in: 0, out: 2, default: false, busy: true },
    ],
    midi: [],
  });
  s.apply({
    op: "state", rev: 1,
    session: { open: false, name: "", dir: "", root: "/" },
    engine: {
      running: true, backend: "mock", sample_rate: 48000, bit_depth: 24, block_frames: 256,
      master: { device: "", in_channels: 0 },
      extra: [],
      out: [0, 1],
      inputs: [],
      outputs: 0,
    },
    tracks: [], buses: [], master: { gain: 0, mute: false, inserts: [] },
  });

  // When no card is selected, masterDevice() is "" and all output-capable cards are listed as closed.
  assert.equal(s.masterDevice(), "");
  assert.deepEqual(s.masterOutputs().map((o) => [o.device, o.channels, o.open, o.busy, o.missing]), [
    ["dev:a", 20, false, false, false],
    ["dev:b", 8, false, false, false],
    ["dev:spk", 2, false, false, false],
    ["dev:busy", 2, false, true, false],
  ], "capture-only mic excluded; all output-capable cards listed when none selected");
  assert.deepEqual(s.outputSettings("dev:a", 0, 1), {
    master: { device: "dev:a", in_channels: 0 },
    extra: [],
    out: [0, 1],
  }, "selecting an initial output card sets master without pushing empty extra");

  s.apply({
    op: "state", rev: 2,
    session: { open: true, name: "Show", dir: "/Show", root: "/" },
    engine: {
      running: true, backend: "mock", sample_rate: 48000, bit_depth: 24, block_frames: 256,
      master: { device: "dev:a", in_channels: 0 },
      extra: [{ device: "dev:b", in_channels: 4 }],
      out: [0, 1],
      inputs: [{ device: "dev:a", name: "Card A", channels: 18, latency: 256 }, { device: "dev:b", name: "Card B", channels: 4, latency: 612 }],
      outputs: 20,
    },
    tracks: [], buses: [], master: { gain: 0, mute: false, inserts: [] },
  });

  assert.equal(s.masterDevice(), "dev:a");
  assert.deepEqual(s.masterOutputs().map((o) => [o.device, o.channels, o.open, o.busy, o.missing]), [
    ["dev:a", 20, true, false, false],
    ["dev:b", 8, true, false, false],
    ["dev:spk", 2, false, false, false],
    ["dev:busy", 2, false, true, false],
  ], "capture-only mic excluded; all output-capable cards listed");

  assert.equal(s.outputSettings("dev:a", 0, 1), null, "no-op returns null");
  assert.deepEqual(s.outputSettings("dev:a", 2, 3), { out: [2, 3] }, "same card only sends out");
  assert.deepEqual(s.outputSettings("dev:b", 4, 5), {
    master: { device: "dev:b", in_channels: 4 },
    extra: [{ device: "dev:a", in_channels: 0 }],
    out: [4, 5],
  }, "promoting an extra card keeps its in_channels and keeps old master as input");
  assert.deepEqual(s.outputSettings("dev:spk", 0, 1), {
    master: { device: "dev:spk", in_channels: 0 },
    extra: [{ device: "dev:b", in_channels: 4 }, { device: "dev:a", in_channels: 0 }],
    out: [0, 1],
  }, "switching to an unused output-only card keeps existing inputs");

  // Switching away from an output-only master does not add it to extra.
  s.state.engine.master = { device: "dev:spk", in_channels: 0 };
  s.state.engine.extra = [{ device: "dev:b", in_channels: 4 }];
  assert.deepEqual(s.outputSettings("dev:a", 0, 1), {
    master: { device: "dev:a", in_channels: 0 },
    extra: [{ device: "dev:b", in_channels: 4 }],
    out: [0, 1],
  });

  // Switching away from a virtual CoreAudio default pair does not push the pair into extra.
  s.devices.audio.unshift({ id: "coreaudio-pair:abc", name: "Default input + output", in: 1, out: 2, default: true, busy: false });
  s.state.engine.master = { device: "coreaudio-pair:abc", in_channels: 0 };
  s.state.engine.extra = [];
  assert.equal(s.masterDevice(), "coreaudio-pair:abc");
  assert.deepEqual(s.outputSettings("dev:b", 0, 1), {
    master: { device: "dev:b", in_channels: 0 },
    extra: [],
    out: [0, 1],
  });

  // A disconnected master card still appears as missing.
  s.state.engine.running = false;
  s.state.engine.outputs = 0;
  s.state.engine.master = { device: "dev:gone", in_channels: 0 };
  assert.deepEqual(s.masterOutputs().find((o) => o.device === "dev:gone"), {
    device: "dev:gone", name: "dev:gone", channels: 0, busy: false, open: false, missing: true,
  });
});

test("audio engine: no cards selected without a project, running by default, cards become available on select and session open", async () => {
  const server = new MockServer({ tracks: 0, session: false }), a = join(server);
  try {
    await until(() => a.client.link === "synced");
    assert.equal(a.store.state.session.open, false);
    assert.equal(a.store.state.engine.running, true);
    assert.equal(a.store.state.engine.master.device, "");
    assert.deepEqual(a.store.state.engine.extra, []);
    assert.deepEqual(a.store.inputs(), []);
    assert.deepEqual(a.store.outputs(), []);

    await assert.rejects(a.client.call("engine.set", { extra: [{ device: "mock:UMC1820:0", in_channels: 0 }] }), { code: "invalid" });

    await a.client.call("engine.set", { master: { device: "mock:Scarlett18i20:0", in_channels: 0 }, extra: [] });
    await until(() => a.store.state.engine.master.device === "mock:Scarlett18i20:0");
    assert.equal(a.store.state.engine.running, true);
    assert.deepEqual(a.store.inputs().map((i) => i.device), ["mock:Scarlett18i20:0"]);
    assert.deepEqual(a.store.outputs().map((o) => o.device), ["mock:Scarlett18i20:0"]);

    await a.client.call("session.new", { name: "Fresh" });
    await until(() => a.store.state.session.open);
    await a.client.call("session.close");
    await until(() => !a.store.state.session.open);
    assert.equal(a.store.state.engine.running, true);
    assert.equal(a.store.state.engine.master.device, "");
    assert.deepEqual(a.store.inputs(), []);
    assert.deepEqual(a.store.outputs(), []);

    await a.client.call("engine.stop");
    await until(() => !a.store.state.engine.running);
    assert.deepEqual(a.store.inputs(), []);
    assert.deepEqual(a.store.outputs(), []);
    await a.client.call("session.open", { dir: "/home/user/BreadMix/Friday rehearsal" });
    await until(() => a.store.state.session.open && a.store.state.engine.running);
    assert.equal(a.store.state.engine.master.device, "mock:Scarlett18i20:0");
    assert.deepEqual(a.store.outputs().map((o) => o.device), ["mock:Scarlett18i20:0"]);
  } finally { a.client.stop(); server.destroy(); }
});
