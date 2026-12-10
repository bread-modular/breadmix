// Group tracks: what the daemon says about them, and the order in which both views show them.
// No DOM in here; tests/web/ runs it in Node.
//
// The contract is PROTOCOL.md 5.2.1.  A group is a bus whose role is "group": it has a bus's fader,
// balance, mute, solo and inserts, feeds the master, and no track sends to it.  Instead every
// track whose `group_id` names it plays its main output (post-fader, switched by to_master) into
// it in place of the master; its sends stay as they are.  Flat: a group is never in a group.
// Groups and buses share the bus limit, the meter frame's bus records and the strip ids; a
// group's id is never used again.
//
// A mix bus (role "mix") is fed the same way and shown as a bus: nothing sends to it, and a track
// whose `group_id` names it plays into it in place of the master.  A track is in a group or goes to
// a mix bus, never both; `group_assign` routes it to either.
//
// Every reading of the daemon's group contract is in this section and nowhere else:
//   state.buses[i].role       "group" for a group; "mix" a mix bus; "return" (or none, before
//                             groups) a send bus
//   state.tracks[i].group_id  the id of the group or mix bus its main output feeds; 0 (ids start
//                             at 1), null or missing: the master
//   commands                  GROUP_OPS below
export const isGroup = (bus) => bus?.role === "group";
export const isMix = (bus) => bus?.role === "mix";
export function groupOf(track) {
  const g = Number(track?.group_id ?? 0);
  return Number.isInteger(g) && g > 0 ? g : 0;
}

// The commands, as [op, members].  Tracks that go into a group leave the one they were in; a
// group removed takes its strip with it (values, inserts, MIDI mappings), its tracks go back to the
// master and nothing recorded is touched.  group_set and group_remove refuse a bus that is no group.
export const GROUP_OPS = Object.freeze({
  create: (tracks, name) => ["group_create", name ? { name, tracks } : { tracks }],
  assign: (group, tracks) => ["group_assign", { group_id: group, tracks }],   // group 0: the master
  rename: (group, name) => ["group_set", { id: group, name }],
  ungroup: (group) => ["group_remove", { id: group }],
});

// ---- lookups

// The buses that tracks send to (lettered A, B, C… on the tracks), in display order.
export const sendBuses = (state) => state.buses.filter((b) => !isGroup(b) && !isMix(b));
export const groupBuses = (state) => state.buses.filter(isGroup);
// The buses a track's main output can be sent to instead of the master.
export const mixBuses = (state) => state.buses.filter(isMix);
// Where a track's main output goes: its group or mix bus, as a bus of the state, or null = the
// master (also for an id that names neither).
export function outputOfTrack(state, track) {
  const g = groupOf(track);
  return g ? state.buses.find((b) => b.id === g && (isGroup(b) || isMix(b))) ?? null : null;
}
// The group a track is in, as a bus of the state, or null (also for an id that names no group).
export function groupOfTrack(state, track) {
  const g = groupOf(track);
  return g ? state.buses.find((b) => b.id === g && isGroup(b)) ?? null : null;
}
// A group's tracks, in display order.
export const membersOf = (state, group) => state.tracks.filter((t) => groupOf(t) === group && isGroup(state.buses.find((b) => b.id === group)));

// The name the daemon gives a group made without one ("Group <n>", n counting the groups).
export const nextGroupName = (state) => `Group ${groupBuses(state).length + 1}`;

// ---- the order of the views
//
// Layout A: a group's strip stands where its first track is, and all its tracks follow it, in
// their own order.  Other tracks stay where they are.  A group without tracks comes after the last
// track.  [{ track } | { group, members: [track] }]
export function layout(state) {
  const blocks = new Map(groupBuses(state).map((b) => [b.id, { group: b, members: [] }]));
  for (const t of state.tracks) blocks.get(groupOf(t))?.members.push(t);
  const items = [], placed = new Set();
  for (const t of state.tracks) {
    const b = blocks.get(groupOf(t));
    if (!b) items.push({ track: t });
    else if (!placed.has(b)) { placed.add(b); items.push(b); }
  }
  for (const b of blocks.values()) if (!placed.has(b)) items.push(b);
  return items;
}

// `track.move` takes the track's position in the list after the move.  This is that position for
// putting track `id` just before (after = false) or just after track `ref`.
export function placeIndex(state, id, ref, after) {
  const rest = state.tracks.filter((t) => t.id !== id), at = rest.findIndex((t) => t.id === ref);
  return at < 0 ? -1 : at + (after ? 1 : 0);
}

// What stands beside each other as the views show them: the tracks of one group among themselves,
// the other tracks and whole groups (with tracks) at the top.  [{ group?: id, tracks: [id] }]
export function siblings(state, id) {
  const items = layout(state), g = groupOf(state.tracks.find((t) => t.id === id) ?? {});
  const inside = items.find((x) => x.group && x.group.id === g);
  if (inside) return inside.members.map((t) => ({ tracks: [t.id] }));
  return items.filter((x) => x.track || x.members.length).map((x) => (x.track ? { tracks: [x.track.id] } : { group: x.group.id, tracks: x.members.map((t) => t.id) }));
}

// The `track.move` index that puts track `id` at place `to` among its siblings (counted without
// it), or -1 when nothing would change.  A track never leaves its group by moving, nor goes into one.
export function dropIndex(state, id, to) {
  const all = siblings(state, id), from = all.findIndex((u) => !u.group && u.tracks[0] === id), others = all.filter((_, i) => i !== from);
  if (from < 0 || to === from || to < 0 || to > others.length) return -1;
  const index = to < others.length ? placeIndex(state, id, others[to].tracks[0], false) : placeIndex(state, id, others.at(-1).tracks.at(-1), true);
  return index === state.tracks.findIndex((t) => t.id === id) ? -1 : index;
}

// One step left (-1) or right (+1) among the siblings: the `track.move` index, or -1 at the end.
export function stepIndex(state, id, dir) {
  const all = siblings(state, id), from = all.findIndex((u) => !u.group && u.tracks[0] === id);
  return from < 0 ? -1 : dropIndex(state, id, from + dir);
}

// Where each strip's levels are in a meter frame (PROTOCOL.md 6): 4 per track, 2 per bus (groups
// are buses), 2 for the master, in the order of the state.  "track:3" / "bus:5" / "master:0" -> index
export function meterOffsets(state) {
  const at = new Map(), nT = state.tracks.length;
  state.tracks.forEach((t, i) => at.set(`track:${t.id}`, 4 * i));
  state.buses.forEach((b, j) => at.set(`bus:${b.id}`, 4 * nT + 2 * j));
  at.set("master:0", 4 * nT + 2 * state.buses.length);
  return at;
}

// The group_assign commands that make `wanted` (track ids) the tracks of `group`, in display
// order: the ones to come in, then the ones to go back to the master.  [[group, [track]]]
export function membershipChanges(state, group, wanted) {
  const want = new Set(wanted), join = [], leave = [];
  for (const t of state.tracks) {
    const now = groupOf(t) === group;
    if (want.has(t.id) && !now) join.push(t.id);
    else if (!want.has(t.id) && now) leave.push(t.id);
  }
  return [[group, join], [0, leave]].filter(([, ids]) => ids.length);
}
