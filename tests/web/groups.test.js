// Group tracks: the model of web/js/group_model.js and the mock daemon's groups.
//   node --test tests/web/groups.test.js
import test from "node:test";
import assert from "node:assert/strict";
import * as G from "../../web/js/group_model.js";
import * as P from "../../web/js/protocol.js";
import { Store } from "../../web/js/store.js";
import { Client } from "../../web/js/client.js";
import { MockServer } from "../../web/js/mock.js";

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
async function until(f, ms = 3000) {
  const end = Date.now() + ms;
  while (!f()) { if (Date.now() > end) throw new Error(`timeout: ${f}`); await sleep(5); }
}

// tracks 1..6; 2 and 4 in group 9 ("Drums"), 6 in group 11, which is listed after the bus 10
const STATE = {
  tracks: [{ id: 1, group_id: 0 }, { id: 2, group_id: 9 }, { id: 3 }, { id: 4, group_id: 9 }, { id: 5, group_id: null }, { id: 6, group_id: 11 }],
  buses: [{ id: 8, name: "Bus 1" }, { id: 9, name: "Drums", role: "group" }, { id: 10, name: "Bus 2", role: "return" }, { id: 11, name: "Vox", role: "group" }, { id: 12, name: "Empty", role: "group" }],
  master: { gain: 0, mute: false },
};
const shape = (items) => items.map((x) => (x.track ? x.track.id : [x.group.id, x.members.map((t) => t.id)]));

test("the contract (PROTOCOL.md 5.2.1): a group is a bus with the role group, a track names it in group_id", () => {
  assert.deepEqual(STATE.buses.map(G.isGroup), [false, true, false, true, true], "role return, or none (before groups): a bus");
  assert.deepEqual(STATE.tracks.map(G.groupOf), [0, 9, 0, 9, 0, 11], "0, null or missing: the master");
  assert.equal(G.groupOf({ group_id: -1 }), 0);
  assert.equal(G.groupOf({ group_id: "x" }), 0);
  assert.equal(G.groupOf({ group: 9 }), 0, "only group_id names the group");
  assert.deepEqual(G.sendBuses(STATE).map((b) => b.id), [8, 10], "nothing sends to a group");
  assert.equal(G.groupOfTrack(STATE, STATE.tracks[1]).name, "Drums");
  assert.equal(G.groupOfTrack(STATE, { id: 99, group_id: 8 }), null, "a bus is not a group");
  assert.equal(G.groupOfTrack(STATE, { id: 99, group_id: 77 }), null, "nor a group that is gone");
  assert.deepEqual(G.membersOf(STATE, 9).map((t) => t.id), [2, 4]);
  assert.deepEqual(G.membersOf(STATE, 8), []);
  assert.equal(G.nextGroupName(STATE), "Group 4");
});

test("the commands", () => {
  assert.deepEqual(G.GROUP_OPS.create([2, 3], "Drums"), ["group_create", { name: "Drums", tracks: [2, 3] }]);
  assert.deepEqual(G.GROUP_OPS.create([2], ""), ["group_create", { tracks: [2] }], "no name: the daemon's Group <n>");
  assert.deepEqual(G.GROUP_OPS.assign(9, [3, 5]), ["group_assign", { group_id: 9, tracks: [3, 5] }]);
  assert.deepEqual(G.GROUP_OPS.assign(0, [3]), ["group_assign", { group_id: 0, tracks: [3] }], "0: the master");
  assert.deepEqual(G.GROUP_OPS.rename(9, "Kit"), ["group_set", { id: 9, name: "Kit" }]);
  assert.deepEqual(G.GROUP_OPS.ungroup(9), ["group_remove", { id: 9 }]);
  // at most two commands: those that come in, those that go back to the master
  assert.deepEqual(G.membershipChanges(STATE, 9, [3, 4]), [[9, [3]], [0, [2]]]);
  assert.deepEqual(G.membershipChanges(STATE, 9, [6, 1]), [[9, [1, 6]], [0, [2, 4]]], "a track leaves the group it was in; display order");
  assert.deepEqual(G.membershipChanges(STATE, 9, []), [[0, [2, 4]]]);
  assert.deepEqual(G.membershipChanges(STATE, 9, [2, 4]), []);
});

test("layout A: a group stands where its first track is, all its tracks after it; empty groups last", () => {
  assert.deepEqual(shape(G.layout(STATE)), [1, [9, [2, 4]], 3, 5, [11, [6]], [12, []]]);
  assert.deepEqual(shape(G.layout({ tracks: [{ id: 1 }, { id: 2 }], buses: [{ id: 3 }] })), [1, 2], "no groups: the tracks as they are");
  assert.deepEqual(shape(G.layout({ tracks: [{ id: 1, group_id: 3 }], buses: [{ id: 3, role: "return" }] })), [1], "a bus is no group");
});

test("moving: among the group's tracks, or past whole groups; never into or out of one", () => {
  // the result is the index of track.move; apply it and look at the layout
  const moved = (id, index) => {
    const tracks = STATE.tracks.filter((t) => t.id !== id);
    tracks.splice(index, 0, STATE.tracks.find((t) => t.id === id));
    return shape(G.layout({ ...STATE, tracks }));
  };
  assert.deepEqual(G.siblings(STATE, 4), [{ tracks: [2] }, { tracks: [4] }]);
  assert.deepEqual(G.siblings(STATE, 3).map((u) => u.group ?? u.tracks[0]), [1, 9, 3, 5, 11], "the empty group is no place to go");
  assert.deepEqual(moved(3, G.stepIndex(STATE, 3, -1)), [1, 3, [9, [2, 4]], 5, [11, [6]], [12, []]]);
  assert.deepEqual(moved(1, G.stepIndex(STATE, 1, 1)), [[9, [2, 4]], 1, 3, 5, [11, [6]], [12, []]]);
  assert.deepEqual(moved(5, G.stepIndex(STATE, 5, 1)), [1, [9, [2, 4]], 3, [11, [6]], 5, [12, []]]);
  assert.deepEqual(moved(4, G.stepIndex(STATE, 4, -1)), [1, [9, [4, 2]], 3, 5, [11, [6]], [12, []]]);
  assert.equal(G.stepIndex(STATE, 2, -1), -1, "the first of its group");
  assert.equal(G.stepIndex(STATE, 4, 1), -1, "the last of its group");
  assert.equal(G.stepIndex(STATE, 6, 1), -1, "alone in its group");
  assert.equal(G.stepIndex(STATE, 1, -1), -1, "the first");
  assert.equal(G.stepIndex(STATE, 99, 1), -1);
  // a drop at a place among the siblings (counted without the track)
  assert.deepEqual(moved(1, G.dropIndex(STATE, 1, 3)), [[9, [2, 4]], 3, 5, 1, [11, [6]], [12, []]]);
  assert.deepEqual(moved(5, G.dropIndex(STATE, 5, 0)), [5, 1, [9, [2, 4]], 3, [11, [6]], [12, []]]);
  assert.deepEqual(moved(5, G.dropIndex(STATE, 5, 4)), [1, [9, [2, 4]], 3, [11, [6]], 5, [12, []]]);
  assert.equal(G.dropIndex(STATE, 5, 3), -1, "where it is");
  assert.equal(G.dropIndex(STATE, 5, 9), -1);
  // without groups it is the plain index of track.move, as before
  const flat = { tracks: [{ id: 1 }, { id: 2 }, { id: 3 }], buses: [] };
  assert.deepEqual([G.dropIndex(flat, 1, 2), G.dropIndex(flat, 3, 0), G.stepIndex(flat, 2, -1), G.stepIndex(flat, 2, 1)], [2, 0, 0, 2]);
});

test("meter frames: groups are buses, in the order of the state", () => {
  const at = G.meterOffsets(STATE);
  assert.deepEqual([at.get("track:1"), at.get("track:6"), at.get("bus:8"), at.get("bus:9"), at.get("bus:12"), at.get("master:0")], [0, 20, 24, 26, 32, 34]);
  assert.equal(P.meterFrameLength(6, 5), 36 + 8 * 6 + 4 * 5);
});

// ---- the mock daemon speaks the same contract

function join(server) {
  const store = new Store(), log = { frames: [] };
  const client = new Client({ store, connect: () => server.socket(), on: { meters: (f) => log.frames.push(f) } });
  client.start();
  return { store, client, log };
}

test("mock: make a group, change its tracks, rename it, ungroup; sends and meters follow", async () => {
  const server = new MockServer({ tracks: 4 }), a = join(server);
  try {
    await until(() => a.client.link === "synced");
    const [t1, t2, t3] = server.state.tracks.map((t) => t.id);
    const { id } = await a.client.call("group_create", { tracks: [t1, t2] });
    await until(() => a.store.bus(id));
    assert.equal(a.store.bus(id).name, "Group 1");
    assert.ok(G.isGroup(a.store.bus(id)));
    assert.deepEqual(G.membersOf(a.store.state, id).map((t) => t.id), [t1, t2]);
    assert.ok(a.store.state.tracks.every((t) => !t.sends.some((d) => d.bus === id)), "no send to a group");
    assert.equal(a.store.value(`bus:${id}:gain`), 0, "a group has a bus's parameters");
    await assert.rejects(a.client.call("param", { t: "track", id: t1, p: "send", bus: id, v: -6 }), (e) => e.code === "invalid");
    assert.ok(a.store.state.buses.filter((b) => !G.isGroup(b)).every((b) => b.role === "return"), "the other buses say return");
    assert.ok(a.store.state.tracks.every((t) => t.group_id === (t.id === t1 || t.id === t2 ? id : 0)), "group_id: the group, or 0");
    // the daemon's errors (PROTOCOL.md 5.2.1); nothing changes
    const busId = a.store.state.buses[0].id;
    await assert.rejects(a.client.call("group_assign", { group_id: busId, tracks: [t3] }), (e) => e.code === "invalid", "a bus is not a group");
    await assert.rejects(a.client.call("group_set", { id: busId, name: "x" }), (e) => e.code === "invalid");
    await assert.rejects(a.client.call("group_remove", { id: busId }), (e) => e.code === "invalid");
    await assert.rejects(a.client.call("group_set", { id, name: "" }), (e) => e.code === "invalid", "an empty name");
    await assert.rejects(a.client.call("group_create", { tracks: [999] }), (e) => e.code === "not_found");
    await assert.rejects(a.client.call("group_assign", { group_id: 999, tracks: [t3] }), (e) => e.code === "not_found");
    await assert.rejects(a.client.call("group_assign", { group_id: id, tracks: [t3, 999] }), (e) => e.code === "not_found");
    await assert.rejects(a.client.call("group_assign", { group_id: id }), (e) => e.code === "bad_request", "tracks missing");
    await assert.rejects(a.client.call("group_assign", { tracks: [t3] }), (e) => e.code === "bad_request", "group_id missing");
    await assert.rejects(a.client.call("group_create", { tracks: [1.5] }), (e) => e.code === "bad_request");
    assert.equal(server.state.buses.length, 3, "nothing changed");
    assert.deepEqual(G.membersOf(server.state, id).map((t) => t.id), [t1, t2]);
    // a track already there: no state
    const rev = a.store.state.rev;
    await a.client.call(...G.GROUP_OPS.assign(id, [t1]));
    await sleep(30);
    assert.equal(a.store.state.rev, rev, "nothing moved, no state");

    // a new bus: every track sends to it, the group still gets none
    const bus = (await a.client.call("bus.add", {})).id;
    await until(() => a.store.bus(bus));
    assert.ok(a.store.state.tracks.every((t) => t.sends.some((d) => d.bus === bus) && !t.sends.some((d) => d.bus === id)));

    await a.client.call(...G.GROUP_OPS.assign(id, [t3]));
    await a.client.call("group_assign", { group_id: null, tracks: [t1] });
    await until(() => G.membersOf(a.store.state, id).map((t) => t.id).join() === [t2, t3].join());
    assert.equal(server.state.tracks.find((t) => t.id === t1).group_id, 0, "null: the master, as 0");
    await a.client.call(...G.GROUP_OPS.rename(id, "Drums"));
    await until(() => a.store.bus(id).name === "Drums");

    // the meter frame has the group's levels where the state has it; its tracks feed it
    a.log.frames.length = 0;
    await until(() => a.log.frames.length > 3);
    const f = a.log.frames.at(-1), at = G.meterOffsets(a.store.state);
    assert.equal(f.nBuses, a.store.state.buses.length);
    assert.ok(f.levels[at.get(`bus:${id}`)] > P.SILENT, "the group carries its tracks");

    await a.client.call(...G.GROUP_OPS.ungroup(id));
    await until(() => !a.store.bus(id));
    assert.ok(a.store.state.tracks.every((t) => G.groupOf(t) === 0), "its tracks are back on the master");
    assert.equal(a.store.state.tracks.length, 4, "no track went");
  } finally { a.client.stop(); server.destroy(); }
});

test("mock: groups=1 makes the drums of the first four tracks; groups count against the bus limit", async () => {
  const server = new MockServer({ tracks: 6, buses: 7, groups: 1 }), a = join(server);
  try {
    await until(() => a.client.link === "synced");
    const g = a.store.state.buses.find(G.isGroup);
    assert.equal(g.name, "Drums");
    assert.equal(G.membersOf(a.store.state, g.id).length, 4);
    assert.equal(a.store.state.buses.length, 8);
    await assert.rejects(a.client.call("group_create", { tracks: [] }), (e) => e.code === "full");
    await assert.rejects(a.client.call("bus.add", {}), (e) => e.code === "full");
  } finally { a.client.stop(); server.destroy(); }
});
