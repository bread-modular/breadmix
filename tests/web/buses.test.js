// Bus widths, outputs and roles (PROTOCOL.md 5.2): what the page reads of them (outputs.js,
// group_model.js), and the mock daemon's bus.set / group_set / master.set, its meters and its engine.
//   node --test tests/web/buses.test.js
import test from "node:test";
import assert from "node:assert/strict";
import * as G from "../../web/js/group_model.js";
import * as O from "../../web/js/outputs.js";
import { SILENT } from "../../web/js/protocol.js";
import { Store } from "../../web/js/store.js";
import { Client } from "../../web/js/client.js";
import { MockServer } from "../../web/js/mock.js";

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
async function until(f, ms = 3000) {
  const end = Date.now() + ms;
  while (!f()) { if (Date.now() > end) throw new Error(`timeout: ${f}`); await sleep(5); }
}
function join(server) {
  const store = new Store(), log = { frames: [] };
  const client = new Client({ store, connect: () => server.socket(), on: { meters: (f) => log.frames.push(f) } });
  client.start();
  return { store, client, log };
}
const CARD = "mock:Scarlett18i20:0";
const CARD2 = "mock:UMC1820:0";
const MASTER = { device: "", left: 0, right: 0 };
const out = (left, right = left + 1, device = CARD) => ({ device, left, right });

test("mock: a bus is stereo on the master; bus.set changes its width and where it plays", async () => {
  const server = new MockServer({ tracks: 2 }), a = join(server);
  try {
    await until(() => a.client.link === "synced");
    const [b1, b2] = a.store.state.buses.map((b) => b.id);
    assert.deepEqual(a.store.state.buses.map((b) => [b.channels, b.outputs]), [[2, [MASTER]], [2, [MASTER]]]);
    // where a direct out can play: every open output-capable card
    assert.deepEqual(a.store.state.engine.outs.map((o) => ({ device: o.device, name: o.name, channels: o.channels })), [
      { device: CARD, name: "Scarlett 18i20 USB", channels: 20 },
      { device: CARD2, name: "UMC1820", channels: 20 },
    ]);
    assert.deepEqual(a.store.outputs(), [
      { device: CARD, name: "Scarlett 18i20 USB", channels: 20, latency: 256, open: true },
      { device: CARD2, name: "UMC1820", channels: 20, latency: 612, open: true },
    ]);

    await a.client.call("bus.set", { id: b1, channels: 1 });
    await until(() => a.store.bus(b1).channels === 1);
    assert.equal(a.store.bus(b1).name, "Bus 1", "the name stays");
    // one "output" with a "channel", as before a bus could have several: that output and the next
    await a.client.call("bus.set", { id: b1, output: { device: CARD, channel: 2 } });
    await until(() => a.store.bus(b1).outputs[0].device === CARD);
    assert.deepEqual(a.store.bus(b1).outputs, [out(2, 3)]);
    assert.equal(a.store.bus(b1).channels, 1, "the width stays");
    await a.client.call("bus.set", { id: b2, name: "Cue", channels: 2, output: { device: CARD, channel: 4 } });
    await until(() => a.store.bus(b2).name === "Cue");
    assert.deepEqual(a.store.bus(b2).outputs, [out(4, 5)]);
    // the master again: an empty device, or null; the channels go with it
    await a.client.call("bus.set", { id: b2, output: null });
    await until(() => a.store.bus(b2).outputs[0].device === "");
    await a.client.call("bus.set", { id: b1, output: { device: "", channel: 7 } });
    await until(() => a.store.bus(b1).outputs[0].device === "");
    assert.deepEqual(a.store.bus(b1).outputs, [MASTER]);
    // a card that is not open is kept
    await a.client.call("bus.set", { id: b2, output: { device: "alsa:Gone:0", channel: 0 } });
    await until(() => a.store.bus(b2).outputs[0].device === "alsa:Gone:0");

    // a group is a bus
    const { id: g } = await a.client.call("group_create", {});
    await until(() => a.store.bus(g));
    assert.deepEqual([a.store.bus(g).channels, a.store.bus(g).outputs], [2, [MASTER]]);
    await a.client.call("group_set", { id: g, channels: 1, output: { device: CARD, channel: 9 } });
    await until(() => a.store.bus(g).channels === 1);
    assert.deepEqual(a.store.bus(g).outputs, [out(9, 10)]);
    assert.ok(G.isGroup(a.store.bus(g)));
    await a.client.call("bus.set", { id: g, channels: 2 });
    await until(() => a.store.bus(g).channels === 2);

    // the daemon's errors; nothing changes
    const before = JSON.stringify(server.state.buses);
    for (const [members, code] of [
      [{}, "bad_request"], [{ name: "" }, "invalid"], [{ channels: 3 }, "invalid"], [{ channels: 0 }, "invalid"], [{ channels: "mono" }, "bad_request"],
      [{ output: "master" }, "bad_request"], [{ output: { channel: 2 } }, "bad_request"], [{ output: { device: CARD } }, "bad_request"],
      [{ output: { device: CARD, channel: -1 } }, "invalid"],
    ]) await assert.rejects(a.client.call("bus.set", { id: b1, ...members }), (e) => e.code === code, JSON.stringify(members));
    await assert.rejects(a.client.call("bus.set", { id: 999, channels: 1 }), (e) => e.code === "not_found");
    await assert.rejects(a.client.call("group_set", { id: b1, channels: 1 }), (e) => e.code === "invalid", "a bus is no group");
    await assert.rejects(a.client.call("group_set", { id: g }), (e) => e.code === "bad_request");
    assert.equal(JSON.stringify(server.state.buses), before);
  } finally { a.client.stop?.(); server.destroy(); }
});

test("mock: a mono bus has one level; a bus on a direct out is not in the master", async () => {
  const server = new MockServer({ tracks: 1 }), a = join(server);
  try {
    await until(() => a.client.link === "synced");
    const [t] = server.state.tracks, [b1, ...others] = server.state.buses;
    // all of the track goes to bus 1 and nowhere else
    await a.client.call("param", { t: "track", id: t.id, p: "to_master", v: 0 });
    await a.client.call("param", { t: "track", id: t.id, p: "send", bus: b1.id, v: 0 });
    for (const b of others) await a.client.call("param", { t: "track", id: t.id, p: "send", bus: b.id, v: -60 });
    const at = G.meterOffsets(a.store.state), bus = at.get(`bus:${b1.id}`), master = at.get("master:0");
    const peak = (from, i) => Math.max(...a.log.frames.slice(from).map((f) => f.levels[i]));
    let n = a.log.frames.length;
    await until(() => a.log.frames.length > n + 20);
    assert.ok(peak(n, bus) > SILENT && peak(n, bus + 1) > SILENT, "stereo: two levels");
    assert.ok(peak(n, master) > SILENT, "and it is in the master");

    await a.client.call("bus.set", { id: b1.id, channels: 1 });
    await until(() => a.store.bus(b1.id).channels === 1);
    n = a.log.frames.length + 2;
    await until(() => a.log.frames.length > n + 20);
    assert.ok(peak(n, bus) > SILENT, "mono: its one level");
    assert.equal(peak(n, bus + 1), SILENT, "and nothing on the right");

    await a.client.call("bus.set", { id: b1.id, output: { device: CARD, channel: 2 } });
    await until(() => a.store.bus(b1.id).outputs[0].device === CARD);
    n = a.log.frames.length + 2;
    await until(() => a.log.frames.length > n + 20);
    assert.ok(peak(n, bus) > SILENT, "the bus still has its level");
    assert.equal(peak(n, master), SILENT, "but the master has nothing of it");

    // the master among its outputs again, beside the direct out: in the master again
    await a.client.call("bus.set", { id: b1.id, outputs: [out(2, 3), MASTER] });
    await until(() => a.store.bus(b1.id).outputs.length === 2);
    n = a.log.frames.length + 2;
    await until(() => a.log.frames.length > n + 20);
    assert.ok(peak(n, master) > SILENT, "one of its outputs is the master");
    // no output at all: it plays nowhere
    await a.client.call("bus.set", { id: b1.id, outputs: [] });
    await until(() => a.store.bus(b1.id).outputs.length === 0);
    n = a.log.frames.length + 2;
    await until(() => a.log.frames.length > n + 20);
    assert.ok(peak(n, bus) > SILENT, "its meter is its own");
    assert.equal(peak(n, master), SILENT);
  } finally { a.client.stop?.(); server.destroy(); }
});

test("mock: with the engine stopped the outputs are those of the settings' card", async () => {
  const server = new MockServer({ tracks: 1 }), a = join(server);
  try {
    await until(() => a.client.link === "synced");
    await a.client.call("devices.get", {});
    await until(() => a.store.devices.audio.length > 0);
    await a.client.call("engine.stop", {});
    await until(() => !a.store.state.engine.running);
    assert.deepEqual(a.store.state.engine.outs, []);
    assert.deepEqual(a.store.outputs(), [
      { device: CARD, name: "Scarlett 18i20 USB", channels: 20, open: false },
      { device: CARD2, name: "UMC1820", channels: 20, open: false },
    ]);
    await a.client.call("engine.start", {});
    await until(() => a.store.state.engine.running);
    assert.equal(a.store.outputs()[0].open, true);
    assert.equal(a.store.outputs()[1].open, true);
  } finally { a.client.stop?.(); server.destroy(); }
});

test("a daemon from before widths: every bus reads as stereo on the master", () => {
  const store = new Store();
  store.state = { engine: { running: true, inputs: [], master: { device: "" }, extra: [] }, tracks: [], buses: [{ id: 1, name: "Bus 1" }], master: {} };
  assert.deepEqual(store.outputs(), []);
});

// ---- several outputs, any two channels

test("outputs.js: the lists as the daemon says them and as the strips show them", () => {
  // a bus's list; one from before the lists; none
  assert.deepEqual(O.busOutputs({ outputs: [{ device: "" }, { device: CARD, left: 7, right: 2 }] }), [MASTER, out(7, 2)]);
  assert.deepEqual(O.busOutputs({ output: { device: CARD, channel: 4 } }), [out(4, 5)]);
  assert.deepEqual(O.busOutputs({}), [MASTER]);
  assert.deepEqual(O.busOutputs({ outputs: [] }), []);
  assert.equal(O.toMaster({ outputs: [out(0), MASTER] }), true);
  assert.equal(O.toMaster({ outputs: [out(0)] }), false);
  assert.equal(O.toMaster({ outputs: [] }), false);
  // the master's outputs: unified list directly on state.master.outputs
  const state = { master: { outputs: [out(2, 3), out(8, 9, CARD2)] } };
  assert.deepEqual(O.masterOutputs(state), [out(2, 3), out(8, 9, CARD2)]);
  assert.deepEqual(O.masterOutputs({ master: {} }), []);

  // one line each
  assert.equal(O.outputText(MASTER), "Master");
  assert.equal(O.outputText(out(2, 3), { name: "Scarlett" }), "3+4 Scarlett");
  assert.equal(O.outputText(out(7, 2), { name: "Scarlett" }), "8+3 Scarlett", "any two channels");
  assert.equal(O.outputText(out(4, 4), { name: "Scarlett", mono: true }), "5 Scarlett", "a mono bus plays one");
  assert.equal(O.outputText(out(0, 1)), `1+2 ${CARD}`, "a card without a name");

  // what cannot play now
  const card = { device: CARD, channels: 8 };
  assert.equal(O.outputMissing(MASTER, null), false);
  assert.equal(O.outputMissing(out(6, 7), card), false);
  assert.equal(O.outputMissing(out(7, 8), card), true, "its right side is off the card");
  assert.equal(O.outputMissing(out(7, 8), card, true), false, "a mono bus uses the left alone");
  assert.equal(O.outputMissing(out(0, 1), undefined), true, "no such card");

  // what "+" offers: the next free pair, or the next free channel of a mono bus
  assert.deepEqual(O.nextOutput([], card), out(0, 1));
  assert.deepEqual(O.nextOutput([out(0, 1), out(4, 2)], card), out(6, 7));
  assert.deepEqual(O.nextOutput([out(0, 1), out(0, 1, "other")], card), out(2, 3), "another card's do not count");
  assert.deepEqual(O.nextOutput([out(0, 0), out(1, 1)], card, true), out(2, 2));
  assert.deepEqual(O.nextOutput([out(0, 1), out(2, 3)], { device: CARD, channels: 4 }), out(0, 1), "all taken: the first");
  assert.deepEqual(O.nextOutput([], { device: CARD, channels: 1 }), out(0, 0));

  // the list with one row changed
  const list = [MASTER, out(2, 3)];
  assert.deepEqual(O.withOutput(list, 1, out(4, 5)), [MASTER, out(4, 5)]);
  assert.deepEqual(O.withOutput(list, -1, out(4, 5)), [MASTER, out(2, 3), out(4, 5)]);
  assert.deepEqual(O.withOutput(list, 0, null), [out(2, 3)]);
  assert.deepEqual(O.withOutput(list, 5, null), list);
  assert.deepEqual(list, [MASTER, out(2, 3)], "the list given stays");

  // the commands
  assert.deepEqual(O.OUTPUT_OPS.bus(3, [MASTER]), ["bus.set", { id: 3, outputs: [MASTER] }]);
  assert.deepEqual(O.OUTPUT_OPS.bus(3, [], true), ["group_set", { id: 3, outputs: [] }]);
  assert.deepEqual(O.OUTPUT_OPS.master(O.masterOutputs(state)), ["master.set", { outputs: [out(2, 3), out(8, 9, CARD2)] }]);
  assert.deepEqual(O.OUTPUT_OPS.width(3, 1), ["bus.set", { id: 3, channels: 1 }]);
  assert.deepEqual(O.OUTPUT_OPS.role(3, "mix"), ["bus.set", { id: 3, role: "mix" }]);
});

test("mock: a bus and the master have lists of outputs across any open card", async () => {
  const server = new MockServer({ tracks: 1 }), a = join(server);
  try {
    await until(() => a.client.link === "synced");
    const [b1] = a.store.state.buses.map((b) => b.id);
    assert.equal(a.store.limits.outputs, 4);
    assert.deepEqual(a.store.state.master.outputs, [out(0, 1)]);
    await a.client.call("bus.set", { id: b1, outputs: [null, { device: CARD, left: 7, right: 2 }, { device: CARD2, channel: 4 }] });
    await until(() => a.store.bus(b1).outputs.length === 3);
    assert.deepEqual(a.store.bus(b1).outputs, [MASTER, out(7, 2), out(4, 5, CARD2)]);
    await a.client.call("bus.set", { id: b1, outputs: [] });
    await until(() => a.store.bus(b1).outputs.length === 0);
    // "outputs" counts when "output" is there too
    await a.client.call("bus.set", { id: b1, output: { device: CARD, channel: 0 }, outputs: [null] });
    await until(() => a.store.bus(b1).outputs.length === 1);
    assert.deepEqual(a.store.bus(b1).outputs, [MASTER]);

    await a.client.call("master.set", { outputs: [out(2, 3), out(5, 5, CARD2)] });
    await until(() => a.store.state.master.outputs.length === 2);
    assert.deepEqual(a.store.state.master.outputs, [out(2, 3), out(5, 5, CARD2)]);
    assert.deepEqual(O.masterOutputs(a.store.state).map((o) => O.outputText(o, { name: a.store.deviceName(o.device) })), ["3+4 Scarlett 18i20 USB", "6+6 UMC1820"]);
    assert.equal(a.store.state.engine.running, true, "no engine restart");
    assert.equal(a.store.state.engine.clock_master, CARD, "clock master unchanged when master plays to another card");
    await a.client.call("master.set", { outputs: [out(0, 1), out(2, 3), out(4, 5), out(6, 7, CARD2)] });
    await until(() => a.store.state.master.outputs.length === 4);
    await a.client.call("master.set", { outputs: [] });
    await until(() => a.store.state.master.outputs.length === 0);

    const before = JSON.stringify([server.state.buses, server.state.master]);
    for (const [members, code] of [
      [{ outputs: {} }, "bad_request"], [{ outputs: 7 }, "bad_request"], [{ outputs: [7] }, "bad_request"], [{ outputs: ["master"] }, "bad_request"],
      [{ outputs: [{ device: CARD }] }, "bad_request"], [{ outputs: [{ device: CARD, left: 1 }] }, "bad_request"], [{ outputs: [{ device: CARD, right: 1 }] }, "bad_request"],
      [{ outputs: [{ device: CARD, left: 1.5, right: 1 }] }, "bad_request"], [{ outputs: [{ device: CARD, left: 1, right: 70000 }] }, "invalid"],
      [{ outputs: [null, null] }, "invalid"], [{ outputs: [null, out(0), out(0), out(0), out(0)] }, "full"],
    ]) await assert.rejects(a.client.call("bus.set", { id: b1, ...members }), (e) => e.code === code, JSON.stringify(members));
    for (const [members, code] of [
      [{}, "bad_request"], [{ name: "x" }, "bad_request"], [{ outputs: [null] }, "invalid"], [{ outputs: [MASTER] }, "invalid"],
      [{ outputs: [{ device: CARD }] }, "bad_request"], [{ outputs: [out(0), out(0), out(0), out(0), out(0)] }, "full"],
    ]) await assert.rejects(a.client.call("master.set", members), (e) => e.code === code, JSON.stringify(members));
    assert.equal(JSON.stringify([server.state.buses, server.state.master]), before);
  } finally { a.client.stop?.(); server.destroy(); }
});

// ---- send bus or mix bus

test("group_model.js: send buses, mix buses and where a track's main output goes", () => {
  const state = {
    tracks: [{ id: 1, group_id: 0 }, { id: 2, group_id: 11 }, { id: 3, group_id: 12 }, { id: 4, group_id: 10 }, { id: 5, group_id: 99 }],
    buses: [{ id: 10, role: "return", name: "Verb" }, { id: 11, role: "mix", name: "Drums" }, { id: 12, role: "group", name: "Vox" }, { id: 13, name: "Old" }],
  };
  assert.deepEqual(G.sendBuses(state).map((b) => b.id), [10, 13], "the buses with send knobs: no mix bus, no group");
  assert.deepEqual(G.mixBuses(state).map((b) => b.id), [11]);
  assert.deepEqual(G.groupBuses(state).map((b) => b.id), [12]);
  assert.equal(G.isMix(state.buses[1]), true);
  assert.equal(G.isMix(state.buses[2]), false);
  assert.equal(G.isGroup(state.buses[1]), false, "a mix bus is no group: it stands among the buses");
  assert.deepEqual(state.tracks.map((t) => G.outputOfTrack(state, t)?.name ?? "Master"), ["Master", "Drums", "Vox", "Master", "Master"], "a send bus or no bus: the master");
  assert.equal(G.groupOfTrack(state, state.tracks[1]), null, "a track on a mix bus is in no group");
  // the views lay a mix bus's tracks out like any others
  assert.deepEqual(G.layout(state).map((x) => (x.track ? x.track.id : `g${x.group.id}:${x.members.map((t) => t.id)}`)), [1, 2, "g12:3", 4, 5]);
});

test("mock: a bus is a send bus or a mix bus", async () => {
  const server = new MockServer({ tracks: 2 }), a = join(server);
  try {
    await until(() => a.client.link === "synced");
    const [b1, b2] = a.store.state.buses.map((b) => b.id), [t1, t2] = a.store.state.tracks.map((t) => t.id);
    const sends = (t) => a.store.track(t).sends.map((d) => d.bus);
    assert.deepEqual(a.store.state.buses.map((b) => b.role), ["return", "return"]);
    await a.client.call("param", { t: "track", id: t1, p: "send", bus: b1, v: -6 });
    // a mapping of a send into it goes with the sends
    await a.client.call("midi.learn", { t: "track", id: t1, p: "send", bus: b1 });
    server.controller("", 0, 21, 64);
    assert.ok(server.mappings.some((m) => m.p === "send" && m.bus === b1), "the send is mapped");

    await a.client.call("bus.set", { id: b1, role: "mix" });
    await until(() => a.store.bus(b1).role === "mix");
    assert.deepEqual([sends(t1), sends(t2)], [[b2], [b2]], "nothing sends to a mix bus");
    assert.ok(!server.mappings.some((m) => m.bus === b1), "nor is a send to it mapped");
    await assert.rejects(a.client.call("param", { t: "track", id: t1, p: "send", bus: b1, v: -3 }), (e) => e.code === "invalid");
    assert.equal(a.store.track(t1).group_id, 0, "the master by default");
    // tracks are routed to it like to a group
    await a.client.call(...G.GROUP_OPS.assign(b1, [t1]));
    await until(() => a.store.track(t1).group_id === b1);
    assert.equal(G.outputOfTrack(a.store.state, a.store.track(t1)).id, b1);
    assert.equal(G.groupOfTrack(a.store.state, a.store.track(t1)), null);
    await assert.rejects(a.client.call(...G.GROUP_OPS.assign(b2, [t1])), (e) => e.code === "invalid", "a send bus takes no track");
    // ... and heard through it
    await a.client.call("param", { t: "track", id: t2, p: "mute", v: 1 });
    const at = G.meterOffsets(a.store.state), bus = at.get(`bus:${b1}`);
    let n = a.log.frames.length + 2;
    await until(() => a.log.frames.length > n + 20);
    assert.ok(Math.max(...a.log.frames.slice(n).map((f) => f.levels[bus])) > SILENT, "the track plays into the mix bus");

    // a send bus again ("send" says "return"): its tracks on the master, every send off
    await a.client.call("bus.set", { id: b1, role: "send" });
    await until(() => a.store.bus(b1).role === "return");
    assert.equal(a.store.track(t1).group_id, 0);
    assert.deepEqual([sends(t1), sends(t2)], [[b1, b2], [b1, b2]], "in the order of the buses");
    assert.equal(a.store.track(t1).sends[0].level, -60);
    await a.client.call("bus.set", { id: b1, role: "return" });                // as it is: nothing

    // a group has no role to change; other roles are none
    const { id: g } = await a.client.call("group_create", {});
    await until(() => a.store.bus(g));
    const before = JSON.stringify(server.state.buses);
    await assert.rejects(a.client.call("bus.set", { id: g, role: "mix" }), (e) => e.code === "invalid");
    await assert.rejects(a.client.call("group_set", { id: g, role: "return", name: "x" }), (e) => e.code === "invalid");
    await assert.rejects(a.client.call("bus.set", { id: b1, role: "group" }), (e) => e.code === "invalid");
    await assert.rejects(a.client.call("bus.set", { id: b1, role: 2 }), (e) => e.code === "bad_request");
    assert.equal(JSON.stringify(server.state.buses), before);
  } finally { a.client.stop?.(); server.destroy(); }
});
