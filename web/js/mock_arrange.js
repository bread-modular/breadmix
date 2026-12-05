// TEST AID, not part of the product: the arrangement routes of PROTOCOL.md 9 for the pretend
// daemon in mock.js.  Invented waveforms and automation, as a function of take, track and time.

import { laneKey } from "./tiles.js";
import { clamp } from "./levels.js";
import { isGroup } from "./group_model.js";

export function mockLayout(mock) {
  const rate = mock.state.engine.sample_rate, takes = [];
  let pos = 0;
  const tracks = (length) => mock.state.tracks.map((t) => ({ id: t.id, name: t.name, channels: t.channels, peaks: length ? "ready" : "building", frames: length }));
  const cuts = (t, id) => {
    const out = [];
    for (const c of (t.edits?.cuts ?? []).slice(0, t.edits?.applied).filter((x) => x.tracks.includes(id)).sort((a, b) => a.from - b.from)) {
      const last = out.at(-1);
      if (last && c.from <= last[1]) last[1] = Math.max(last[1], c.to); else out.push([c.from, c.to]);
    }
    return out;
  };
  const add = (t, live) => {
    const buses = mock.state.buses, lanes = [];
    mock.state.tracks.slice(0, 4).forEach((x) => lanes.push({ t: "track", id: x.id, p: "gain", n: 5000 }));
    if (mock.state.tracks[0] && buses[0]) lanes.push({ t: "track", id: mock.state.tracks[0].id, p: "send", bus: buses[0].id, n: 40 });
    if (mock.state.tracks[3]) lanes.push({ t: "track", id: mock.state.tracks[3].id, p: "mute", n: 12 });
    const group = buses.find(isGroup);                // a group's fader rode too: its own lane, not its tracks'
    if (group) lanes.push({ t: "bus", id: group.id, p: "gain", n: 600 });
    lanes.push({ t: "master", p: "gain", n: 900 });
    takes.push({ take: t.take, pos, length: t.length, sample_rate: t.sample_rate, start_ms: t.start_ms, recording: live, live, recovered: t.recovered, auto: "ready", undo: t.edits?.applied ?? 0, redo: (t.edits?.cuts.length ?? 0) - (t.edits?.applied ?? 0), tracks: tracks(t.length).map((x) => ({ ...x, cuts: cuts(t, x.id), ...(live && { peaks: "building" }) })), lanes });
    pos += Math.round((t.length * rate) / t.sample_rate);
  };
  for (const t of mock.takes) add(t, false);
  if (mock.tr.state === "recording") add({ take: mock.tr.recording_take, length: Math.floor(mock.tr.frame), sample_rate: rate, start_ms: Date.now(), recovered: false }, true);
  return { rev: mock.arrangeRev ?? 1, sample_rate: rate, takes };
}

// loudness 0..1 of a track at a second of a take: songs with pauses, beats in them
function loud(take, track, s) {
  const part = Math.floor(s / 190), in_ = s - part * 190, quiet = in_ > 170 || (part * 7 + track) % 9 === 0;
  return quiet ? 0.015 : (0.35 + 0.3 * Math.sin(s / 23 + track * 2 + take)) * (0.55 + 0.45 * Math.abs(Math.sin(s * (1.1 + track * 0.13)))) * Math.min(1, in_ / 3 + 0.1);
}
const value = (p, s, i) => (p === "mute" || p === "solo" ? Math.floor(s / 37) % 2 : p === "pan" ? Math.sin(s / 40) : -14 + 12 * Math.sin(s * (0.08 + 0.03 * i) + i) + (p === "send" ? -10 : 0));

export function mockFetch(mock, path) {
  const u = new URL(path, "http://mock"), q = u.searchParams, num = (k) => Number(q.get(k));
  const answer = (body, json) => ({ ok: true, status: 200, json: async () => json, arrayBuffer: async () => body });
  const layout = mockLayout(mock), take = layout.takes.find((t) => t.take === num("take")), size = 2 ** num("k"), n = num("n"), first = num("first");
  if (u.pathname === "/api/arrange") return answer(null, layout);
  if (!take) return { ok: false, status: 404 };
  const items = (q.get("tracks") || q.get("lanes")).split(","), rate = take.sample_rate;
  if (u.pathname === "/api/arrange/peaks") {
    const tr = items.map((id) => take.tracks.find((t) => t.id === Number(id))), bytes = 24 + tr.reduce((s, t) => s + 24 + n * 4 * (t?.channels ?? 0), 0);
    const dv = new DataView(new ArrayBuffer(bytes));
    dv.setUint32(0, 0x424d5052, false);
    dv.setUint16(4, 1, true);
    dv.setUint16(6, items.length, true);
    let at = 24;
    tr.forEach((t, i) => {
      dv.setUint32(at, Number(items[i]), true);
      dv.setUint8(at + 4, t?.channels ?? 0);
      dv.setUint8(at + 5, t ? (take.live ? 1 : 2) : 0);
      dv.setUint32(at + 8, t ? n : 0, true);
      dv.setUint32(at + 16, take.length % 4294967296, true);
      dv.setUint32(at + 20, Math.floor(take.length / 4294967296), true);
      at += 24;
      for (let c = 0; t && c < n; c++) for (let ch = 0; ch < t.channels; ch++, at += 4) {
        const f = (first + c) * size;
        if (f >= take.length) { dv.setInt16(at, 32767, true); dv.setInt16(at + 2, -32768, true); continue; }
        let a = loud(take.take, t.id + ch, (f + size / 2) / rate);
        if (size < 64) { const v = a * Math.sin((f * (200 + 60 * t.id) * 6.283) / rate) * 32000; dv.setInt16(at, v, true); dv.setInt16(at + 2, v, true); continue; }
        a *= 0.8 + 0.2 * Math.abs(Math.sin(f * 12.9898 + t.id));
        dv.setInt16(at, -a * 30000, true);
        dv.setInt16(at + 2, a * 31000, true);
      }
    });
    return answer(dv.buffer);
  }
  // automation: always as columns
  const known = new Map(take.lanes.map((l) => [laneKey(l), l])), parts = items.map((key) => known.get(key));
  const dv = new DataView(new ArrayBuffer(32 + parts.reduce((s, l) => s + 16 + (l ? n * 12 : 0), 0)));
  dv.setUint32(0, 0x424d4152, false);
  dv.setUint16(4, 1, true);
  dv.setUint16(6, items.length, true);
  dv.setUint8(13, take.live ? 1 : 2);
  let at = 32;
  parts.forEach((l, i) => {
    dv.setUint8(at, l ? 2 : 0);
    dv.setUint32(at + 4, l ? n : 0, true);
    dv.setFloat32(at + 8, l ? value(l.p, (first * size) / rate, i) : NaN, true);
    at += 16;
    for (let c = 0; l && c < n; c++, at += 12) {
      const a = value(l.p, ((first + c) * size) / rate, i), b = value(l.p, ((first + c + 1) * size) / rate, i), wide = size / rate > 8 && l.p === "gain" ? 1 : 0;
      dv.setFloat32(at, clamp(Math.min(a, b) - 6 * wide, -60, 12), true);
      dv.setFloat32(at + 4, clamp(Math.max(a, b) + 6 * wide, -60, 12), true);
      dv.setFloat32(at + 8, b, true);
    }
  });
  return answer(dv.buffer);
}
