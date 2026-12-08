// The insert slots' logic: run with  node --test tests/web/fx.test.js
// hello.fx descriptors, values and their text, the graphs' arithmetic, the store's keys for the slots,
// and the client's insert_set / insert_bypass / insert_param against the mock daemon.
import test from "node:test";
import assert from "node:assert/strict";
import { axes, dragGain, responseModel, smoothSpectrum, animateGainAxis } from "../../web/js/contour-plot.js";
import * as FX from "../../web/js/fx.js";
import * as Master from "../../web/js/effects/master-model.js";
import * as P from "../../web/js/protocol.js";
import { Store } from "../../web/js/store.js";
import { Client } from "../../web/js/client.js";
import { FX as MOCK_FX, MockServer } from "../../web/js/mock.js";

// The built-in modules import the browser UI helpers (which register listeners
// at load time). These tests use only their pure formatter and decoder hooks.
globalThis.document = { addEventListener() {} };
const { builtInFxUi } = await import("../../web/js/fx-ui-registry.js");
delete globalThis.document;

const near = (a, b, eps = 1e-9) => assert.ok(Math.abs(a - b) <= eps, `${a} != ${b}`);
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
async function until(f, ms = 3000) {
  const end = Date.now() + ms;
  while (!f()) { if (Date.now() > end) throw new Error(`timeout: ${f}`); await sleep(5); }
}
function join(server) {
  const store = new Store(), log = { errors: [], msgs: [] };
  const client = new Client({ store, connect: () => server.socket(), on: { error: (e) => log.errors.push(e), message: (r, m) => log.msgs.push(m) } });
  client.start();
  return { store, client, log };
}

// ---- descriptors

test("hello.fx: options split at commas, kinds, ranges, nonsense left out", () => {
  const fx = FX.parseFx([
    { type: "glue", label: "Glue compressor", params: [
      { id: "ratio", label: "Ratio", unit: "", kind: "enum", options: "2, 4,10", min: 0, max: 2, def: 0, step: 1 },
      { id: "thr", label: "Threshold", unit: "dB", kind: "lin", options: "", min: -40, max: 0, def: -10, step: 0.1 },
      { id: "sc", label: "SC", unit: "Hz", kind: "log", options: "", min: 0, max: 500, def: 20, step: 0 },  // log from 0: read as lin
      { id: "odd", label: "", unit: "", kind: "float", options: "", min: 5, max: 1, def: 9, step: 0 },        // an unknown kind is lin
    ] },
    { type: "glue", label: "twice", params: [] }, { type: "", params: [] }, { type: "a:b", params: [] }, null, "x",
    { type: "bare" },
  ]);
  assert.deepEqual([...fx.keys()], ["glue", "bare"]);
  const [ratio, thr, sc, odd] = fx.get("glue").params;
  assert.deepEqual(ratio.options, ["2", "4", "10"]);
  assert.equal(ratio.index, 0);
  assert.equal(thr.index, 1);
  assert.equal(sc.kind, "lin");
  assert.deepEqual([odd.kind, odd.min, odd.max, odd.def, odd.label], ["lin", 1, 5, 5, "odd"]);
  assert.deepEqual(fx.get("bare"), { type: "bare", label: "bare", sidechain: false, params: [] });
  assert.equal(FX.parseFx(undefined).size, 0);
  // the mock offers the effects of the contract, every option list as text
  assert.deepEqual(MOCK_FX.map((d) => d.type), ["filter", "glue", "limiter", "compressor", "multiband", "delayverb", "resonator", "contour"]);
  for (const d of MOCK_FX) for (const p of d.params) assert.equal(typeof p.options, "string");
});

test("hello.fx: which effects take an external side-chain (true only, as breadmixd sends it)", () => {
  const fx = FX.parseFx([{ type: "comp", sidechain: true, params: [] }, { type: "lim", sidechain: false, params: [] },
    { type: "odd", sidechain: "yes", params: [] }, { type: "old", params: [] }]);
  assert.deepEqual([...fx.values()].map((d) => [d.type, d.sidechain]), [["comp", true], ["lim", false], ["odd", false], ["old", false]]);
  // the mock: the Compressor and the Glue compressor, as bm_fx_sidechain
  assert.deepEqual(MOCK_FX.filter((d) => d.sidechain).map((d) => d.type), ["glue", "compressor", "multiband"]);
});

test("values: travel, steps, choices, logarithmic ranges", () => {
  const [lin, log, en, bool] = FX.parseFx([{ type: "t", params: [
    { id: "a", kind: "lin", min: -60, max: 0, def: -24, step: 0.5, unit: "dB" },
    { id: "f", kind: "log", min: 10, max: 20000, def: 1000, step: 0, unit: "Hz" },
    { id: "s", kind: "enum", options: "12 dB/oct,24 dB/oct,48 dB/oct", min: 0, max: 2, def: 1, step: 1 },
    { id: "o", kind: "bool", min: 0, max: 1, def: 1, step: 1 },
  ] }]).get("t").params;
  near(FX.norm(lin, -30), 0.5);
  assert.equal(FX.denorm(lin, 0.5), -30);
  assert.equal(FX.denorm(lin, 0.508), -29.5);                                     // on the step of 0.5
  assert.equal(FX.snap(lin, 3), 0);
  assert.equal(FX.snap(lin, NaN), -24);
  near(FX.norm(log, Math.sqrt(10 * 20000)), 0.5);
  assert.equal(FX.denorm(log, 1), 20000);
  assert.equal(FX.denorm(log, 0.5), 447);                                         // three digits
  assert.equal(FX.denorm(en, 0.7), 1);
  assert.equal(FX.snap(en, 7), 2);
  assert.equal(FX.snap(bool, 0.6), 1);
  // a key press always moves, also where 1 % of the travel is less than a step
  assert.equal(FX.bump(en, 1, 1), 2);
  assert.equal(FX.bump(en, 2, 1), 2);
  assert.equal(FX.bump(lin, -24, -1), -24.5);
  assert.ok(FX.bump(log, 1000, 1) > 1000);
  const spec = FX.fxSpec(lin);
  assert.equal(spec.word, "−24.0 dB");
  assert.equal(spec.parse("-6,5 dB"), -6.5);
  assert.ok(Number.isNaN(spec.parse("loud")));
  assert.equal(FX.fxSpec(FX.parseFx([{ type: "u", params: [{ id: "g", kind: "lin", min: -12, max: 12 }] }]).get("u").params[0]).origin, 0.5, "a bipolar knob's arc starts at 0");
});

test("rack knobs preserve startup separately from their firmware travel", () => {
  const fx = FX.parseFx(MOCK_FX), d = fx.get("delayverb"), r = fx.get("resonator");
  const delay = builtInFxUi.control(d.params[0], d.type), feedback = builtInFxUi.control(r.params[1], r.type);
  assert.equal(delay.def, 0);
  assert.equal(delay.text(0), "Startup");
  assert.equal(delay.denorm(0), 10 / 44.1);
  assert.equal(delay.parse("Startup"), 0);
  assert.equal(builtInFxUi.control(r.params[0], r.type).denorm(0), 1);
  assert.equal(feedback.denorm(0), 50);
  assert.ok(Math.abs(feedback.denorm(63 / 127) - (50 + 50 * 63 / 127)) < 1e-12);
  assert.equal(feedback.parse("0"), 0);
  const decay = builtInFxUi.control(d.params[2], d.type);
  assert.equal(decay.def, 3);
  assert.ok(Math.abs(decay.denorm(100 / 127) - 8.18973446) < 2e-6);
});

test("text: units, choices, kHz, ratios, typed values", () => {
  const ps = FX.parseFx([MOCK_FX.find((d) => d.type === "glue"), MOCK_FX.find((d) => d.type === "filter"), MOCK_FX.find((d) => d.type === "compressor")]);
  const glue = ps.get("glue"), filter = ps.get("filter"), par = ps.get("compressor");
  const g = (id) => FX.find(glue, id), f = (id) => FX.find(filter, id), p = (id) => FX.find(par, id);
  assert.equal(FX.fmtValue(g("thr"), -10), "−10.0 dB");
  assert.equal(FX.fmtValue(g("ratio"), 1), "4");
  assert.equal(FX.ratioText(g("ratio"), 1), "4:1");
  assert.equal(FX.fmtValue(g("att"), 0), "0.01 ms", "the unit of the label \"Attack (ms)\"");
  assert.equal(FX.fmtValue(g("rel"), 6), "auto");
  assert.equal(FX.fmtValue(g("rel"), 5), "1.2 s");
  assert.equal(FX.fmtValue(g("wet"), 100), "100 %");
  assert.equal(FX.fmtValue(g("clip"), 0), "off");
  assert.equal(FX.fmtValue(f("lc_f"), 30), "30 Hz");
  assert.equal(FX.fmtValue(f("hc_f"), 16000), "16 kHz");
  assert.equal(FX.fmtValue(f("hc_f"), 1234), "1.23 kHz");
  assert.equal(FX.fmtValue(f("lc_q"), 0.7071), "Q 0.71");
  assert.equal(FX.fmtValue(f("lc_slope"), 2), "48 dB/oct");
  assert.equal(FX.fmtValue(p("ratio"), 10), "10.0:1");
  assert.equal(FX.ratioText(p("ratio"), 4), "4.00:1");
  assert.equal(FX.fmtValue(g("thr"), undefined), "–");
  assert.equal(FX.parseValue(f("hc_f"), "2 kHz"), 2000);
  assert.equal(FX.parseValue(f("hc_f"), "1.5k"), 1500);
  assert.equal(FX.parseValue(f("lc_q"), "Q 2"), 2);
  assert.equal(FX.parseValue(g("ratio"), "10"), 2, "a choice by its text");
  assert.equal(FX.parseValue(f("lc_slope"), "24 dB/oct"), 1);
  assert.equal(FX.parseValue(g("clip"), "on"), 1);
  assert.equal(FX.parseValue(g("thr"), "off"), -40);
  assert.equal(FX.parseValue(g("thr"), "−3"), -3);
  assert.equal(FX.shortLabel("Range (max reduction)"), "Range");
  assert.equal(Master.secondsOf(g("att"), 5), 0.01);
  assert.equal(Master.secondsOf(g("rel"), 0), 0.1);
  assert.equal(Master.secondsOf(p("release"), 150), 0.15);
  assert.equal(builtInFxUi.summary(par, [-18, 4, 6, 10, 100, 0, 100]), "−18.0 dB · 4.00:1 · mix 100 %");
  assert.equal(builtInFxUi.summary(par, [-18, 4, 6, 10, 100, 0, 30]), "−18.0 dB · 4.00:1 · mix 30 %");
  assert.equal(builtInFxUi.summary(glue, [-10, 1, 5, 6, 0, 40, 100, 20, 0]), "−10.0 dB · 4:1 · mix 100 %");
  assert.equal(builtInFxUi.summary(filter, [1, 30, 0.7071, 1, 0, 16000, 0.7071, 0]), "low cut 30 Hz · high cut off");
});

test("roles: the parameters a graph needs, by their ids", () => {
  const fx = FX.parseFx(MOCK_FX);
  const mb = fx.get("multiband"), r = Master.roles(mb, Master.ROLES.multiband);
  assert.deepEqual([r.f1.id, r.f2.id, r.out.id, r.amount.id, r.sc], ["f1", "f2", "out", "amount", null]);
  assert.deepEqual(Master.BANDS.map((b) => Master.findBand(mb, b, ...Master.ROLES.band.gain).id), ["lo_gain", "mid_gain", "hi_gain"]);
  const other = FX.parseFx([{ type: "x", params: [{ id: "LowCut-Freq" }, { id: "Threshold" }, { id: "b2_ratio" }] }]).get("x");
  assert.equal(FX.find(other, ...Master.ROLES.filter.lc_f).id, "LowCut-Freq", "case and separators aside");
  assert.equal(FX.find(other, ...Master.ROLES.comp.thr).id, "Threshold");
  assert.equal(Master.findBand(other, Master.BANDS[1], "ratio").id, "b2_ratio");
  // the compressor: every role its graphs need, fully wet as it comes, not the glue compressor
  const comp = fx.get("compressor"), c = Master.roles(comp, Master.ROLES.comp);
  assert.deepEqual([comp.label, fx.get("glue").label], ["Compressor", "Glue compressor"]);
  assert.deepEqual(["thr", "ratio", "knee", "att", "rel", "makeup", "mix"].map((k) => c[k].index), [0, 1, 2, 3, 4, 5, 6]);
  assert.equal(c.mix.def, 100, "fully wet");
  // the multiband's split points by the names src/fx/multiband.c gives them
  const split = Master.roles(FX.parseFx([{ type: "m", params: [{ id: "split_lo" }, { id: "split_hi" }] }]).get("m"), Master.ROLES.multiband);
  assert.deepEqual([split.f1.id, split.f2.id], ["split_lo", "split_hi"]);
});

test("graphs: Butterworth cuts, crossovers, compressor curves, envelopes", () => {
  for (const s of [6, 12, 18, 24, 48]) near(Master.cutDb("lc", 100, s, Math.SQRT1_2, 100), -3.0103, 0.001);
  near(Master.cutDb("hc", 1000, 24, Math.SQRT1_2, 1000), -3.0103, 0.001);
  near(Master.cutDb("lc", 100, 12, Math.SQRT1_2, 50), -12.3, 0.05);                  // an octave below: 12 dB less, bilinear
  near(Master.cutDb("lc", 100, 12, Math.SQRT1_2, 10000), 0, 0.01);
  near(Master.cutDb("lc", 100, 12, 2, 100), 20 * Math.log10(2), 0.01);               // resonance: Q 2 is +6 dB at the cut
  near(Master.cutDb("hc", 1000, 48, Math.SQRT1_2, 2000), -48, 1);
  near(Master.lr4("lc", 500, 500), -6.02, 0.01);                                     // the two halves of a crossover meet at −6 dB
  assert.equal(Master.slopeOf(null), 12);
  assert.equal(Master.compGr(-20, -10, 4), 0);
  near(Master.compGr(-2, -10, 4), 6);
  near(Master.compGr(-2, -10, 4, 0, 3), 3);                                         // no more than the range
  near(Master.compGr(-10, -10, 2, 6), 0.375, 1e-9);                                  // in the knee: half way between 0 and the slope
  near(Master.blendDb(-6, 0, 0, 0.5), -6);
  near(Master.blendDb(0, 6, 0, 1), -6);
  const env = Master.envelope(0.001, 0.1);
  assert.equal(env[0][1], 0);
  near(Math.max(...env.map((x) => x[1])), 10, 0.01);
  assert.ok(env.at(-1)[1] < 0.01);
  near(env.at(-1)[0], 1.6, 1e-9);
});

// ---- keys, state, the wire

test("keys: an insert's values are keys of the store, never a take's", () => {
  const key = P.fxKey("track", 3, 1, "glue", 2);
  assert.equal(key, "track:3:fx:1:glue:2");
  assert.equal(P.fxKey("master", undefined, 0, "limiter", "on"), "master:0:fx:0:limiter:on");
  assert.deepEqual(P.fxTarget(key), { strip: "track", id: 3, slot: 1, type: "glue", param: 2 });
  assert.equal(P.fxTarget("track:3:gain"), null);
  assert.ok(!P.isTakeKey("track:3:fx:0:gain:0"), "an effect called gain is not the fader");
  assert.ok(P.isTakeKey("track:3:gain"));
  assert.deepEqual(P.fxCommand("bus:5:fx:3:glue:on", 0), ["insert_bypass", { strip: "bus", id: 5, slot: 3, bypass: true }]);
  assert.deepEqual(P.fxCommand("master:0:fx:0:glue:4", 2.5), ["insert_param", { strip: "master", id: 0, slot: 0, param: 4, value: 2.5 }]);
  const v = P.stateValues({
    tracks: [{ id: 3, gain: 0, pan: 0, mute: false, solo: false, to_master: true, source: "live", arm: false, sends: [], inserts: [null, { type: "glue", bypass: true, params: [-10, 1] }, { type: "" }, { bypass: false }] }],
    buses: [{ id: 5, gain: 0, pan: 0, mute: false, solo: false }],                // a daemon without inserts
    master: { gain: 0, mute: false, inserts: [{ type: "limiter", bypass: false, params: [0, -1] }] },
  });
  assert.equal(v.get("track:3:fx:1:glue:on"), 0);
  assert.equal(v.get("track:3:fx:1:glue:0"), -10);
  assert.equal(v.get("master:0:fx:0:limiter:on"), 1);
  assert.equal(v.get("master:0:fx:0:limiter:1"), -1);
  assert.equal([...v.keys()].filter(P.isFxKey).length, 6);
  const s = new Store();
  s.apply({ op: "state", rev: 1, session: {}, engine: {}, tracks: [{ id: 3, sends: [], inserts: [null, { type: "glue", bypass: false, params: [-10] }] }], buses: [], master: { gain: 0, mute: false } });
  assert.equal(s.insert("track", 3, 1).type, "glue");
  assert.equal(s.insert("track", 3, 0), null);
  assert.equal(s.insert("track", 9, 1), null);
  assert.equal(s.insert("master", 0, 0), null);
  s.mode = "take";
  assert.ok(s.canSet("track:3:fx:1:glue:0"), "the inserts are the mixer's, also in a take");
  assert.ok(!s.canSet("track:3:arm"));
});

test("client: insert_set, insert_bypass and insert_param; another page in step; a held knob is not fought", async () => {
  const server = new MockServer({ tracks: 2 }), a = join(server), b = join(server);
  try {
    await until(() => a.client.link === "synced" && b.client.link === "synced");
    assert.deepEqual([...a.store.fx.keys()], ["filter", "glue", "limiter", "compressor", "multiband", "delayverb", "resonator", "contour"]);
    const id = server.state.tracks[1].id;
    await a.client.call("insert_set", { strip: "track", id, slot: 2, type: "glue" });
    await until(() => b.store.insert("track", id, 2)?.type === "glue");
    const key = P.fxKey("track", id, 2, "glue", 0);
    assert.equal(b.store.value(key), -10);

    // a drag: at most a value every 30 ms, the last one arrives everywhere
    server.received.length = 0;
    a.client.hold(key);
    const t0 = performance.now();
    for (let i = 0; i < 40; i++) { a.client.set(key, -30 + i / 2); await sleep(4); }
    a.client.release(key);
    const took = performance.now() - t0;
    await until(() => server.state.tracks[1].inserts[2].params[0] === -10.5 && b.store.value(key) === -10.5);
    const sent = server.received.filter((m) => m.op === "insert_param");
    assert.ok(sent.length >= 3 && sent.length <= took / 30 + 2, `${sent.length} messages in ${took} ms`);
    assert.deepEqual(Object.keys(sent[0]).sort(), ["gesture", "id", "instance", "op", "param", "seq", "slot", "strip", "value"]);
    assert.equal(typeof sent[0].gesture, "string");
    assert.ok(sent.every(m => m.gesture === sent[0].gesture && m.instance === b.store.insert("track", id, 2).instance));

    // bypass by the key's value: 1 = on
    a.client.set(P.fxKey("track", id, 2, "glue", "on"), 0);
    await until(() => b.store.insert("track", id, 2)?.bypass === true);
    assert.deepEqual(server.received.filter((m) => m.op === "insert_bypass").map(({ seq, ...m }) => m), [{ op: "insert_bypass", strip: "track", id, slot: 2, instance: b.store.insert("track", id, 2).instance, bypass: true }]);

    // a held knob keeps its value against another page, and shows that page's after it is let go
    a.client.hold(key);
    a.client.set(key, -20);
    await until(() => server.state.tracks[1].inserts[2].params[0] === -20);
    await b.client.call("insert_param", { strip: "track", id, slot: 2, param: 0, value: -33 });
    await sleep(40);
    assert.equal(a.store.value(key), -20);
    a.client.release(key);
    await until(() => a.store.value(key) === -33);

    // values are clamped by the daemon; the master is id 0
    await a.client.call("insert_set", { strip: "master", id: 0, slot: 3, type: "limiter" });
    await a.client.call("insert_param", { strip: "master", id: 0, slot: 3, param: 1, value: 40 });
    await until(() => b.store.value(P.fxKey("master", 0, 3, "limiter", 1)) === 0);

    // a value meant for an effect that another page replaced is not sent to the new one
    a.client.hold(key);
    await b.client.call("insert_set", { strip: "track", id, slot: 2, type: "filter" });
    await until(() => a.store.insert("track", id, 2)?.type === "filter");
    server.received.length = 0;
    a.client.set(key, -5);
    a.client.release(key);
    await sleep(80);
    assert.equal(server.received.filter((m) => m.op === "insert_param").length, 0);
    assert.equal(server.state.tracks[1].inserts[2].params[1], 30);

    // refusals carry the protocol's codes
    await assert.rejects(a.client.call("insert_set", { strip: "track", id: 999, slot: 0, type: "glue" }), (e) => e.code === "not_found");
    await assert.rejects(a.client.call("insert_set", { strip: "track", id, slot: 32, type: "glue" }), (e) => e.code === "invalid");
    await assert.rejects(a.client.call("insert_set", { strip: "track", id, slot: 0, type: "reverb" }), (e) => e.code === "invalid");
    await assert.rejects(a.client.call("insert_bypass", { strip: "track", id, slot: 0, bypass: true }), (e) => e.code === "invalid");
    await assert.rejects(a.client.call("insert_param", { strip: "track", id, slot: 2, param: 99, value: 1 }), (e) => e.code === "invalid");
    await assert.rejects(a.client.call("insert_bypass", { strip: "track", id, slot: 2, bypass: 1 }), (e) => e.code === "bad_request");

    // removed
    await a.client.call("insert_set", { strip: "track", id, slot: 2, type: "" });
    await until(() => b.store.insert("track", id, 2) === null && ![...b.store.values.keys()].some((k) => k.startsWith(`track:${id}:fx:2:`)));
  } finally { a.client.stop(); b.client.stop(); server.destroy(); }
});

test("client: a page that reconnects finds the inserts as they are now", async () => {
  const server = new MockServer({ tracks: 1 }), a = join(server);
  try {
    await until(() => a.client.link === "synced");
    server.down = true;
    server.drop();
    await until(() => a.client.link === "lost");
    server.state.master.inserts[3] = { type: "compressor", bypass: true, params: [-30, 8, 6, 2, 150, 20, 40] };
    server.state.rev++;
    server.down = false;
    await until(() => a.client.link === "synced", 8000);
    assert.equal(a.store.insert("master", 0, 3).bypass, true);
    assert.equal(a.store.value("master:0:fx:3:compressor:on"), 0);
  } finally { a.client.stop(); server.destroy(); }
});

test("Contour spectrum smooths separate taps, preserves raw data and clears gaps", () => {
  const frame = (n,pre,post,stream=1) => ({frame:n,at:n,rate:48000,stream,pre:[pre],post:[post]});
  const start = frame(0,-60,-20), next = frame(50,-20,-60);
  const state = smoothSpectrum(smoothSpectrum(null,start,0),next,50);
  assert.ok(state.pre[0] > -60 && state.pre[0] < -20 && state.post[0] > -60 && state.post[0] < -20);
  assert.ok(state.pre[0]+60 > -20-state.post[0], "rise is faster than decay");
  assert.deepEqual(start.pre,[-60]); assert.deepEqual(next.post,[-60]);
  assert.deepEqual(smoothSpectrum(state,frame(51,-90,-80,2),51).pre,[-90]);
  assert.deepEqual(smoothSpectrum(state,frame(2000,-90,-80),2000).post,[-80]);
  assert.equal(smoothSpectrum(state,null),null);
});

test("Contour Focus keeps the Full EQ curve and marks the auditioned range", () => {
  const b = {freq:1000,gain:18,q:2,type:1,on:1,curve:0};
  const bands = [{...b,freq:400,gain:-20},b];
  const model = (bs,sel,listen,bypass=false) => responseModel(bs,sel,listen,48000,bypass,160);
  const full = model(bands,0,0), focus = model(bands,0,4);
  assert.deepEqual(focus.sum,full.sum);
  assert.equal(focus.span,full.span);
  assert.deepEqual(focus.highlight,model(bands,1,0).highlight);
  assert.equal(focus.accent,1, "the audible band stays highlighted when another band is selected");
  const {lowHz,highHz} = focus.focus;
  assert.ok(lowHz < b.freq && b.freq < highHz);
  const w = f => Math.tan(Math.PI*f/48000)/Math.tan(Math.PI*b.freq/48000);
  for (const f of [lowHz,highHz]) assert.ok(Math.abs(Math.abs(1-w(f)**2)/w(f)-1/3) < 1e-9);
  const narrower = model([bands[0],{...b,q:9}],1,4).focus;
  assert.ok(narrower.lowHz > lowHz && narrower.highHz < highHz);
  assert.equal(model([bands[0],{...b,freq:20}],1,4).focus.lowHz,20);
  assert.equal(model([bands[0],{...b,freq:20000}],1,4).focus.highHz,20000);
  assert.equal(model([bands[0],{...b,on:0}],1,4).focus,null);
  assert.equal(model(bands,1,4,true).focus,null);
});

test("Contour shows one selected response, scales for stacked gain and ignores notch tails", () => {
  const b = {freq:1000,gain:30,q:4,type:1,on:1,curve:0};
  const model = (bs,sel=-1,listen=0,bypassed=false) => responseModel(bs,sel,listen,48000,bypassed,160);
  const m = model([b,b]);
  assert.equal(m.highlight,null); assert.ok(m.span >= 60 && Math.abs(Math.max(...m.sum)-60)<1e-6);
  const s = model([b,b],1); assert.deepEqual(s.sum,m.sum); assert.ok(Math.abs(Math.max(...s.highlight)-30)<1e-6);
  assert.ok(model([{...b,gain:-30},{...b,gain:-30}]).span >= 60);
  assert.ok(Math.abs(Math.max(...model([b,b],1,1).sum)-30)<1e-6);
  assert.ok(model([b],0,0,true).sum.every(v => v === 0));
  const notch = {...b,type:7};
  assert.equal(model([notch],0).span,12);
  for (const sign of [-1,1]) {
    const stack = Array.from({length:5}, () => ({...b,gain:sign*30}));
    const stacked = model(stack);
    near(Math.max(...stacked.sum.map(v => sign*v)),150,1e-6);
    assert.equal(stacked.span,192);
    assert.equal(model(stack.map((band,i) => ({...band,on:i===0}))).span,36);
  }
  const cuts = [{...b,gain:-24},{...b,gain:-24}];
  assert.equal(model([...cuts,notch],2).span,72);
});

test("Contour Auto fits the model in both drag directions without feeding back into gain", () => {
  const band = {freq:1000,gain:0,q:4,type:1,on:1,curve:0};
  const fit = gain => responseModel([{...band,gain}],0,0,48000,false,160).span;
  const base = fit(0);
  for (const sign of [-1,1]) {
    const path = [0,.55,.79,.89,1,.89,.79,.55,0].map(d => dragGain(base,0,sign*d));
    assert.deepEqual(path.map(fit),[12,12,18,24,36,24,18,12,12]);
    assert.equal(path[4],sign*30);
    assert.equal(path[2],path[6],"returning to the same pointer position restores the same gain");
    const start = sign*10;
    assert.equal(dragGain(base,start,0),start);
    near(dragGain(base,start,-sign*.1),sign*8.8);
    near(dragGain(base,start,sign/6),sign*30);
  }
});

test("Contour gain axis eases discrete spans, retargets without a jump, and respects reduced motion", () => {
  const start = animateGainAxis(null,12,0);
  const wide = animateGainAxis(start,36,10);
  assert.equal(wide.span,12);
  const middle = animateGainAxis(wide,36,120);
  assert.equal(middle.span,24);
  assert.deepEqual([...middle.ticks],[[12,.5],[36,.5]]);
  const retarget = animateGainAxis(middle,18,120);
  assert.equal(retarget.span,middle.span);
  assert.deepEqual([...retarget.ticks].filter(([,alpha]) => alpha),[...middle.ticks]);
  const end = animateGainAxis(retarget,18,340);
  assert.equal(end.span,18);
  assert.deepEqual([...end.ticks],[[18,1]]);
  assert.equal(end.from,null);
  assert.deepEqual(animateGainAxis(middle,18,121,true),end);
});

test("Contour fixed spans use linear gain drag and preserve the spectrum scale", () => {
  near(dragGain(12,10,.1,false),11.2);
  assert.equal(dragGain(12,26,0,false),26,"starting from a clipped handle preserves its gain");
  assert.equal(dragGain(12,0,3,false),30,"a captured drag can move past the plot edge");
  const narrow = axes(860,260,48000,12), wide = axes(860,260,48000,72);
  assert.equal(narrow.handleY(24),narrow.top);
  assert.equal(narrow.handleY(-24),narrow.bottom);
  assert.equal(wide.handleY(24),wide.y(24));
  near(wide.gain(wide.y(24)),24);
  for (const db of [0,-12,-48,-96]) assert.equal(narrow.level(db),wide.level(db));
});
