// Bus widths and direct outs (PROTOCOL.md 5.2): what the store reads of them, and the mock daemon's
// bus.set / group_set, its meters and its engine.
//   node --test tests/web/buses.test.js
import test from "node:test";
import assert from "node:assert/strict";
import * as G from "../../web/js/group_model.js";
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

test("mock: a bus is stereo on the master; bus.set changes its width and where it plays", async () => {
  const server = new MockServer({ tracks: 2 }), a = join(server);
  try {
    await until(() => a.client.link === "synced");
    const [b1, b2] = a.store.state.buses.map((b) => b.id);
    assert.deepEqual(a.store.state.buses.map((b) => [b.channels, b.output]), [[2, { device: "", channel: 0 }], [2, { device: "", channel: 0 }]]);
    // where a direct out can play: the card the engine plays on
    assert.deepEqual(a.store.state.engine.outs, [{ device: CARD, name: "Scarlett 18i20 USB", channels: 20 }]);
    assert.deepEqual(a.store.outputs(), [{ device: CARD, name: "Scarlett 18i20 USB", channels: 20, open: true }]);

    await a.client.call("bus.set", { id: b1, channels: 1 });
    await until(() => a.store.bus(b1).channels === 1);
    assert.equal(a.store.bus(b1).name, "Bus 1", "the name stays");
    await a.client.call("bus.set", { id: b1, output: { device: CARD, channel: 2 } });
    await until(() => a.store.bus(b1).output.device === CARD);
    assert.deepEqual(a.store.bus(b1).output, { device: CARD, channel: 2 });
    assert.equal(a.store.bus(b1).channels, 1, "the width stays");
    await a.client.call("bus.set", { id: b2, name: "Cue", channels: 2, output: { device: CARD, channel: 4 } });
    await until(() => a.store.bus(b2).name === "Cue");
    assert.deepEqual(a.store.bus(b2).output, { device: CARD, channel: 4 });
    // the master again: an empty device, or null; the channel goes with it
    await a.client.call("bus.set", { id: b2, output: null });
    await until(() => a.store.bus(b2).output.device === "");
    await a.client.call("bus.set", { id: b1, output: { device: "", channel: 7 } });
    await until(() => a.store.bus(b1).output.device === "");
    assert.deepEqual(a.store.bus(b1).output, { device: "", channel: 0 });
    // a card that is not open is kept
    await a.client.call("bus.set", { id: b2, output: { device: "alsa:Gone:0", channel: 0 } });
    await until(() => a.store.bus(b2).output.device === "alsa:Gone:0");

    // a group is a bus
    const { id: g } = await a.client.call("group_create", {});
    await until(() => a.store.bus(g));
    assert.deepEqual([a.store.bus(g).channels, a.store.bus(g).output], [2, { device: "", channel: 0 }]);
    await a.client.call("group_set", { id: g, channels: 1, output: { device: CARD, channel: 9 } });
    await until(() => a.store.bus(g).channels === 1);
    assert.deepEqual(a.store.bus(g).output, { device: CARD, channel: 9 });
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
    await until(() => a.store.bus(b1.id).output.device === CARD);
    n = a.log.frames.length + 2;
    await until(() => a.log.frames.length > n + 20);
    assert.ok(peak(n, bus) > SILENT, "the bus still has its level");
    assert.equal(peak(n, master), SILENT, "but the master has nothing of it");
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
    assert.deepEqual(a.store.outputs(), [{ device: CARD, name: "Scarlett 18i20 USB", channels: 20, open: false }]);
    await a.client.call("engine.start", {});
    await until(() => a.store.state.engine.running);
    assert.equal(a.store.outputs()[0].open, true);
  } finally { a.client.stop?.(); server.destroy(); }
});

test("a daemon from before widths: every bus reads as stereo on the master", () => {
  const store = new Store();
  store.state = { engine: { running: true, inputs: [], master: { device: "" }, extra: [] }, tracks: [], buses: [{ id: 1, name: "Bus 1" }], master: {} };
  assert.deepEqual(store.outputs(), []);
});
