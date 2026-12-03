#!/usr/bin/env node
// hwrun.mjs - drives a running breadmixd through its WebSocket for the
// hardware runs of docs/notes/hardware.md: mutes everything, adds tracks on
// the open inputs, records a take for a while and writes every `status`
// message with the time it arrived to a log.
//
//   build/breadmixd --backend alsa --device alsa:PCH:0 --tracks 0 --port 8791 \
//       --sessions build/hw/sessions --verbose &
//   node tools/hw/hwrun.mjs --port 8791 --session "$PWD/build/hw/sessions/run1" \
//       --tracks 2 --seconds 1800 --log build/hw/run1.jsonl
//
// Options:
//   --port N          the daemon's port (default 8791)
//   --session DIR     absolute directory of a new session (needed to record)
//   --tracks N        mono tracks to add, one per open input, wrapping around
//   --seconds S       how long to record (or, with --no-record, to watch)
//   --no-record       only watch the engine's status
//   --engine JSON     an engine.set message's members, sent before anything else
//   --log FILE        status messages as JSON lines: {"t":ms since start,"wall":ms epoch,...}
//   --monitor DB      un-mute the master at this gain (default: muted at -60).
//                     Tracks stay muted and off the master in every case.
//
// Needs Node 22 or later (the built-in WebSocket).  Exit status 0 when the
// run went through; the summary is one JSON object on the last line.
import fs from "node:fs";

const args = process.argv.slice(2);
const opt = { port: 8791, tracks: 0, seconds: 10, record: true };
for (let i = 0; i < args.length; i++) {
  const a = args[i], v = args[i + 1];
  if (a === "--no-record") opt.record = false;
  else if (a === "--port") { opt.port = Number(v); i++; }
  else if (a === "--session") { opt.session = v; i++; }
  else if (a === "--tracks") { opt.tracks = Number(v); i++; }
  else if (a === "--seconds") { opt.seconds = Number(v); i++; }
  else if (a === "--engine") { opt.engine = JSON.parse(v); i++; }
  else if (a === "--log") { opt.log = v; i++; }
  else if (a === "--monitor") { opt.monitor = Number(v); i++; }
  else { console.error(`unknown option ${a}`); process.exit(2); }
}

const log = opt.log ? fs.createWriteStream(opt.log) : null;
const t0 = performance.now();
const ws = new WebSocket(`ws://127.0.0.1:${opt.port}/ws`);
ws.binaryType = "arraybuffer";

let seq = 0;
const waiting = new Map();           // seq -> {resolve, reject}
const listeners = new Set();         // fn(msg)
let state = null, lastStatus = null, firstStatus = null, lastTransport = null;
const notices = [];
const summary = { status_messages: 0, xruns_max: 0, load_peak_max: 0, load_max: 0, drift: {}, rec: {} };

function send(msg) {
  return new Promise((resolve, reject) => {
    msg.seq = ++seq;
    waiting.set(msg.seq, { resolve, reject, msg });
    ws.send(JSON.stringify(msg));
  });
}
function waitFor(pred, ms, what) {
  return new Promise((resolve, reject) => {
    const timer = setTimeout(() => { listeners.delete(fn); reject(new Error(`timeout waiting for ${what}`)); }, ms);
    const fn = (m) => { if (pred(m)) { clearTimeout(timer); listeners.delete(fn); resolve(m); } };
    listeners.add(fn);
  });
}
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

ws.onmessage = (ev) => {
  if (typeof ev.data !== "string") return;          // meter frames
  const m = JSON.parse(ev.data);
  const t = performance.now() - t0;
  if (m.op === "ack" || m.op === "error") {
    const w = waiting.get(m.seq);
    if (w) {
      waiting.delete(m.seq);
      if (m.op === "ack") w.resolve(m);
      else w.reject(new Error(`${w.msg.op}: ${m.code}: ${m.msg}`));
    } else if (m.op === "error") console.error("error:", JSON.stringify(m));
  } else if (m.op === "state") state = m;
  else if (m.op === "transport") lastTransport = m;
  else if (m.op === "notice") { notices.push(m); console.error(`notice [${m.level}] ${m.msg}`); }
  else if (m.op === "status") {
    m.t = t; m.wall = Date.now();
    if (!firstStatus) firstStatus = m;
    lastStatus = m;
    summary.status_messages++;
    summary.xruns_max = Math.max(summary.xruns_max, m.engine.xruns);
    summary.load_max = Math.max(summary.load_max, m.engine.load);
    summary.load_peak_max = Math.max(summary.load_peak_max, m.engine.load_peak);
    m.devices.forEach((d, i) => {
      const s = (summary.drift[d.id] ??= { min: Infinity, max: -Infinity, resyncs: 0, absent: 0, buf_min: Infinity, buf_max: 0 });
      if (i > 0 && d.present) { s.min = Math.min(s.min, d.drift_ppm); s.max = Math.max(s.max, d.drift_ppm); }
      s.resyncs = d.resyncs; if (!d.present) s.absent++;
      s.buf_min = Math.min(s.buf_min, d.buffer); s.buf_max = Math.max(s.buf_max, d.buffer);
    });
    if (log) log.write(JSON.stringify(m) + "\n");
  }
  for (const fn of [...listeners]) fn(m);
};
ws.onerror = (e) => { console.error("websocket error", e.message ?? ""); process.exit(1); };

async function main() {
  await waitFor((m) => m.op === "status", 5000, "the first status");
  // Safety first: nothing reaches the outputs unless --monitor says so.
  await send({ op: "param", t: "master", p: "mute", v: 1 });
  await send({ op: "param", t: "master", p: "gain", v: -60 });

  if (opt.engine) {
    await send({ op: "engine.set", ...opt.engine });
    await sleep(300);
  }
  if (opt.session) await send({ op: "session.new", dir: opt.session });
  const fresh = waitFor((m) => m.op === "state", 5000, "state");
  await send({ op: "state.get" });
  await fresh;
  await send({ op: "param", t: "master", p: "mute", v: 1 });
  await send({ op: "param", t: "master", p: "gain", v: -60 });

  const inputs = [];
  for (const d of state.engine.inputs) for (let c = 0; c < d.channels; c++) inputs.push({ device: d.device, channel: c });
  console.error(`engine: ${JSON.stringify(state.engine)}`);
  const ids = [];
  for (let i = 0; i < opt.tracks; i++) {
    const input = inputs.length ? inputs[i % inputs.length] : { device: "", channel: 0 };
    const a = await send({ op: "track.add", name: `in${i + 1}`, channels: 1, input });
    ids.push(a.id);
    await send({ op: "param", t: "track", id: a.id, p: "mute", v: 1 });
    await send({ op: "param", t: "track", id: a.id, p: "to_master", v: 0 });
    await send({ op: "param", t: "track", id: a.id, p: "gain", v: -60 });
    if (opt.record) await send({ op: "param", t: "track", id: a.id, p: "arm", v: 1 });
  }
  if (opt.monitor !== undefined) {
    await send({ op: "param", t: "master", p: "gain", v: opt.monitor });
    await send({ op: "param", t: "master", p: "mute", v: 0 });
  }

  const tRec0 = performance.now();
  let wallStart = Date.now();
  let tRecAck = 0;
  if (opt.record && opt.tracks) {
    await send({ op: "transport.record" });
    wallStart = Date.now();
    tRecAck = performance.now();
    console.error(`recording take ${lastTransport?.recording_take ?? "?"} for ${opt.seconds} s`);
  }
  const s0 = lastStatus;
  const until = tRec0 + opt.seconds * 1000;
  while (performance.now() < until) {
    await sleep(Math.min(1000, Math.max(1, until - performance.now())));
    if (lastStatus && lastStatus.rec && lastStatus.rec.error) break;
  }
  const s1 = lastStatus;
  if (opt.record && opt.tracks) {
    const takesMsg = waitFor((m) => m.op === "takes", 60000, "takes after stop");
    await send({ op: "transport.stop" });
    // between the two acknowledgements: the take's length by this machine's clock,
    // to within the time the daemon takes to pass a command on (some milliseconds)
    summary.record_span_s = (performance.now() - tRecAck) / 1000;
    const tk = await takesMsg;
    summary.takes = tk.takes;
    summary.record_seconds_wall = (Date.now() - wallStart) / 1000;
  }
  await sleep(1200);          // one more status, with the final recorder numbers
  summary.rec = lastStatus.rec;
  summary.engine = lastStatus.engine;
  summary.devices = lastStatus.devices;
  summary.queues = lastStatus.queues;
  // the card's clock against this machine's: engine frames over the time the
  // status messages arrived (their arrival jitters by a millisecond or so)
  if (s0 && s1 && s1.t > s0.t) {
    const rate = (s1.engine.frames - s0.engine.frames) / ((s1.t - s0.t) / 1000);
    summary.engine_rate_hz = rate;
    summary.engine_rate_ppm = (rate / s1.engine.sample_rate - 1) * 1e6;
    summary.span_s = (s1.t - s0.t) / 1000;
  }
  summary.notices = notices;
  summary.track_ids = ids;
  console.log(JSON.stringify(summary));
  if (log) await new Promise((r) => log.end(r));
  ws.close();
}

ws.onopen = () => main().catch((e) => { console.error(String(e)); process.exit(1); });
