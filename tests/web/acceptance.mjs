// The acceptance list, point by point, as a user goes through it: the real daemon (dummy sound
// cards and a dummy MIDI controller, the real server, the real disk) and the real page in
// headless Firefox, driven with mouse and keys.  What the page shows is checked against what
// the daemon does, seen from outside it: a second connection that reads the meter frames, and
// the files in the session directory, read here with nothing but docs/SESSION_FORMAT.md.
//
//   1  tracks, sends (two, and a third added), buses, a master; mute and solo; inputs heard live
//   2  faders and sends bound to MIDI controllers by learn
//   3  a take: audio pre-fader, the armed tracks only, no master file, 48 kHz / 24 bit, and the
//      automation with it
//   4  a second sound card as input
//   5  playback with the automation heard and the controls left alone; no overdubbing
//   6  the mixer view and the arrangement view
//   then: autosave, quit, start again, open, play again; a second client that pulls at the transport.
//
//   make && node tests/web/acceptance.mjs [directory for the screenshots]
//
// BREADMIXD=... picks the daemon (default build/breadmixd), FIREFOX=... the browser.
// Exit status 0 only if every step passed and the console stayed free of errors and warnings.
import { spawn } from "node:child_process";
import { appendFile, mkdir, mkdtemp, open, readFile, readdir, rm, stat, writeFile } from "node:fs/promises";
import { createServer } from "node:net";
import { tmpdir } from "node:os";
import { dirname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";
import { Firefox } from "./bidi.mjs";

const here = dirname(fileURLToPath(import.meta.url)), top = resolve(here, "../..");
const shots = resolve(process.argv[2] || "/tmp/breadmix-shots");
const RATE = 48000;
await mkdir(shots, { recursive: true });
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

// ---- the daemon: two dummy cards of four inputs each (a sine of 110 + 55 c Hz on input c,
// counted through both cards), no tracks, and a file that is its MIDI cable

const root = await mkdtemp(join(tmpdir(), "breadmix-acceptance-"));
const cable = join(root, "midi-cable");
await writeFile(cable, "");
const freePort = () => new Promise((r) => { const s = createServer(); s.listen(0, "127.0.0.1", () => { const p = s.address().port; s.close(() => r(p)); }); });
let daemon = null, daemonExit = null, port = 0, url = "";
async function startDaemon() {
  port = await freePort();
  url = `http://127.0.0.1:${port}`;
  daemonExit = null;
  daemon = spawn(process.env.BREADMIXD || join(top, "build/breadmixd"),
    ["--backend", "dummy", "--mode", "realtime", "--tracks", "0", "--inputs", "4", "--cards", "2", "--signal", "sine", "--port", String(port),
      "--web", join(top, "web"), "--sessions", join(root, "sessions"), "--midi-file", cable, "--quiet"], { stdio: ["ignore", "inherit", "inherit"] });
  daemon.on("exit", (code, sig) => { daemonExit = sig || code; });
  for (let i = 0; ; i++) {
    if (daemonExit !== null) throw new Error(`the daemon exited (${daemonExit})`);
    try { if ((await fetch(url)).ok) break; } catch { /* not yet */ }
    if (i > 100) throw new Error("the daemon does not answer");
    await sleep(50);
  }
}
async function stopDaemon() {
  if (!daemon || daemonExit !== null) return daemonExit;
  daemon.kill("SIGTERM");
  for (let i = 0; i < 200 && daemonExit === null; i++) await sleep(50);
  if (daemonExit === null) { daemon.kill("SIGKILL"); await sleep(200); return "did not exit"; }
  return daemonExit;
}
const cc = (n, v) => appendFile(cable, Buffer.from([0xb0, n, v]));
const ccToDb = (v) => Math.fround(-60 + 72 * Math.sqrt(v / 127));      // PROTOCOL.md 4.1, fader_taper 2

// ---- a second client: the meter frames and the messages, as PROTOCOL.md has them

class Watcher {
  constructor() { this.frames = []; this.msgs = []; this.seq = 0; this.waiting = new Map(); }
  async open() {
    this.ws = new WebSocket(`ws://127.0.0.1:${port}/ws`);
    this.ws.binaryType = "arraybuffer";
    await new Promise((r, j) => { this.ws.onopen = r; this.ws.onerror = () => j(new Error("no second connection")); });
    this.ws.onmessage = (e) => {
      if (typeof e.data === "string") {
        const m = JSON.parse(e.data);
        if (m.op === "state") this.state = m;
        if (m.op === "transport") this.transport = m;
        if ((m.op === "ack" || m.op === "error") && this.waiting.has(m.seq)) { this.waiting.get(m.seq)(m); this.waiting.delete(m.seq); }
        this.msgs.push(m);
        return;
      }
      const d = new DataView(e.data);
      if (d.getUint8(0) !== 1) return;
      const nt = d.getUint16(8, true), nb = d.getUint16(10, true), lv = (o) => { const v = d.getInt16(o, true); return v === -32768 ? -Infinity : v / 100; };
      const f = { state: d.getUint16(2, true) & 3, rev: d.getUint32(4, true), frame: Number(d.getBigUint64(24, true)), tracks: [], buses: [] };
      for (let i = 0; i < nt; i++) f.tracks.push({ in: lv(32 + 8 * i), out: Math.max(lv(36 + 8 * i), lv(38 + 8 * i)) });
      for (let i = 0; i < nb; i++) f.buses.push(Math.max(lv(32 + 8 * nt + 4 * i), lv(34 + 8 * nt + 4 * i)));
      f.master = Math.max(lv(32 + 8 * nt + 4 * nb), lv(34 + 8 * nt + 4 * nb));
      this.frames.push(f);
      if (this.frames.length > 4000) this.frames.splice(0, 1000);
    };
    await this.until(() => this.state && this.transport, "the second client's greeting");
  }
  call(op, members = {}) {
    return new Promise((r) => { const seq = ++this.seq; this.waiting.set(seq, r); this.ws.send(JSON.stringify({ op, seq, ...members })); });
  }
  async until(fn, what, ms = 5000) { for (const end = Date.now() + ms; !fn();) { if (Date.now() > end) throw new Error(`timeout waiting for ${what}`); await sleep(20); } }
  // the levels over the next `ms`: the highest of every strip (a sine's peak moves from frame to frame)
  async levels(ms = 400) {
    await sleep(120);                                                   // the mixer's ramps
    const from = this.frames.length;
    await sleep(ms);
    const fs = this.frames.slice(from), top = (g) => fs.reduce((m, f) => Math.max(m, g(f)), -Infinity);
    if (!fs.length) throw new Error("no meter frames");
    return { n: fs.length, master: top((f) => f.master), tracks: fs[0].tracks.map((_, i) => ({ in: top((f) => f.tracks[i]?.in ?? -Infinity), out: top((f) => f.tracks[i]?.out ?? -Infinity) })), buses: fs[0].buses.map((_, i) => top((f) => f.buses[i] ?? -Infinity)) };
  }
  close() { this.ws?.close(); }
}

// ---- files, read as docs/SESSION_FORMAT.md describes them

async function readTrack(path) {
  const b = await readFile(path), h = { riff: b.toString("latin1", 0, 4), wave: b.toString("latin1", 8, 12), fmt: b.readUInt16LE(56), channels: b.readUInt16LE(58), rate: b.readUInt32LE(60), bits: b.readUInt16LE(70), id: b.readUInt32LE(84), data: b.readUInt32LE(124) };
  const ba = h.channels * 3, frames = h.data / ba, ch = [];
  for (let c = 0; c < h.channels; c++) {
    // frequency from the zero crossings, level from the peak, over the first second
    let cross = 0, peak = 0, last = 0;
    const n = Math.min(frames, RATE);
    for (let i = 0; i < n; i++) {
      const v = b.readIntLE(128 + i * ba + c * 3, 3) / 8388608;
      if (i && last < 0 && v >= 0) cross++;
      last = v;
      peak = Math.max(peak, Math.abs(v));
    }
    ch.push({ hz: cross * RATE / n, peak });
  }
  return { ...h, frames, ch };
}
async function readLog(path) {
  const b = await readFile(path), out = { magic: b.toString("latin1", 0, 4), rate: b.readUInt32LE(16), records: [] };
  for (let o = 64; o + 24 <= b.length; o += 24)
    out.records.push({ frame: Number(b.readBigUInt64LE(o)), id: b.readUInt32LE(o + 8), kind: b[o + 12], param: b[o + 13], key: (b[o + 14] & 1) === 1, valid: (b[o + 14] & 0x80) !== 0, value: b.readFloatLE(o + 16), bus: b.readUInt32LE(o + 20) });
  return out;
}

// ---- the page

const f = await Firefox.start();
let passed = 0, failed = 0;
async function step(name, fn) {
  try { const note = await fn(); passed++; console.log(`ok    ${name}${note ? `: ${note}` : ""}`); }
  catch (e) { failed++; console.log(`FAIL  ${name}\n      ${e.message.split("\n").join("\n      ")}`); await f.shot(join(shots, `acceptance-fail-${failed}.png`)).catch(() => {}); }
}
const ok = (v, what) => { if (!v) throw new Error(what); };
const near = (a, b, tol, what) => { if (!(Math.abs(a - b) <= tol)) throw new Error(`${what}: got ${a}, wanted ${b} ± ${tol}`); };
const S = (code) => f.eval(code);
const tp = () => S("breadmix.store.transport");
const state = (s, ms = 6000) => f.until(`breadmix.store.transport.state === "${s}"`, `the transport to be ${s}`, ms);
const value = (key) => S(`breadmix.store.values.get(${JSON.stringify(key)})`);
const toasts = () => S(`[...document.querySelectorAll(".toast")].map((n) => n.textContent).join(" | ")`);
// the middle of an element that a piece of page code finds
const at = async (code, what = code) => { const p = await S(`(() => { const n = ${code}; if (!n) return null; n.scrollIntoView({ block: "nearest", inline: "nearest" }); const r = n.getBoundingClientRect(); return [Math.round(r.x + r.width / 2), Math.round(r.y + r.height / 2)]; })()`); if (!p) throw new Error(`not on the page: ${what}`); return p; };
const clickOn = async (code, what) => f.click(await at(code, what));
const strip = (id) => `breadmix.mixer.strips.get("track:${id}").root`;
const control = (key) => `document.querySelector('#mixer [data-map="${key}"]')`;
const button = (text, scope = "document") => `[...${scope}.querySelectorAll("button")].find((b) => b.textContent.trim() === ${JSON.stringify(text)} && !b.disabled)`;
const openPage = async () => {
  await f.viewport(1700, 1000);
  await f.open(`${url}/?test=1`);
  await f.until("window.breadmix?.client.link === 'synced' && breadmix.store.state !== null", "the page to connect", 10000);
};
const tab = async (name) => { await S(`document.querySelector('.tab[data-tab="${name}"]').click()`); await f.until(`!document.getElementById("tab-${name}").hidden && document.body.classList.contains("side-open")`, `the ${name} tab`); };

let ids = [], buses = [], w = null, sessionDir = "", takeFrames = 0;
const meterAtFrame = [];                                 // while recording: [take frame, master level]
console.log(`${f.info.browserName} ${f.info.browserVersion} against breadmixd, screenshots in ${shots}`);
try {
  await startDaemon();
  await openPage();
  w = new Watcher();
  await w.open();

  await step("global toolbar and history broadcasts work without a session", async () => {
    const key = "master:0:gain", original = await value(key);
    const gain = original === -12 ? -6 : -12;
    const undo = "document.querySelector('#bar #sUndo').disabled";
    const redo = "document.querySelector('#bar #sRedo').disabled";
    const liveGain = `breadmix.store.values.get(${JSON.stringify(key)})`;
    const broadcast = (from, canUndo, canRedo) => w.until(() => w.msgs.slice(from).some(m =>
      m.op === "session_history" && m.undo === canUndo && m.redo === canRedo), "native history availability broadcast");
    ok(w.state.session.open === false && await S(`${undo} && ${redo}`), "fresh daemon has no open session or available history");
    ok(w.state.engine.running === true && w.state.engine.clock_master === "" && w.state.engine.devices.length === 0 && w.state.engine.inputs.length === 0,
      `fresh daemon starts running with no audio cards selected: ${JSON.stringify(w.state.engine)}`);
    let from = w.msgs.length;
    const reply = await w.call("param", { t: "master", p: "gain", v: gain });
    ok(reply.op === "ack", JSON.stringify(reply));
    await broadcast(from, true, false);
    await f.until(`!${undo} && ${redo} && ${liveGain} === ${gain}`, "toolbar Undo enabled by a native edit");
    from = w.msgs.length;
    await f.click("#bar #sUndo");
    await broadcast(from, false, true);
    await f.until(`${undo} && !${redo} && ${liveGain} === ${original}`, "toolbar Undo restores the master gain");
    from = w.msgs.length;
    await f.click("#bar #sRedo");
    await broadcast(from, true, false);
    await f.until(`!${undo} && ${redo} && ${liveGain} === ${gain}`, "toolbar Redo reapplies the master gain");
    await f.click("#bar #sUndo");
    await f.until(`${liveGain} === ${original}`, "restore master gain for the rest of the suite");
  });

  const historyClick = async (action) => {
    const selector = `#bar #s${action}`;
    await f.until(`!document.querySelector('${selector}').disabled`, `${action} enabled`);
    await f.click(selector);
  };

  await step("keyboard taps undo separately and a held key repeats as one native edit", async () => {
    // Fader changes can be compact `param` broadcasts rather than full snapshots.
    const gain = () => {
      const last = w.msgs.findLast(m => m.op === "state" || (m.op === "param" && m.t === "master" && m.p === "gain"));
      return last.op === "state" ? last.master.gain : last.v;
    };
    const initial = gain();
    const slider = '#master .fader';
    const focus = () => S(`document.querySelector('${slider}').focus()`);
    await focus();
    await f.key("ArrowDown", "ArrowDown");
    await w.until(() => gain() < initial, "the taps to lower the native gain");
    const settled = `breadmix.client.waiting.size === 0 && [...breadmix.client.out.values()].every(p => !p.dirty)`;
    await f.until(settled, "both taps to settle");
    const tapped = await value("master:0:gain");
    await w.until(() => gain() === tapped, "the native gain after both taps");
    await historyClick("Undo");
    await w.until(() => gain() > tapped && gain() < initial, "one Undo to restore the first tap's value");
    await historyClick("Undo");
    await w.until(() => gain() === initial, "a second Undo to restore the gain before both taps");
    await historyClick("Redo");
    await w.until(() => gain() < initial && gain() > tapped, "one Redo to reapply the first tap");
    await historyClick("Redo");
    await w.until(() => gain() === tapped, "a second Redo to reapply the second tap");
    await f.until(`breadmix.store.value("master:0:gain") === ${tapped}`, "the browser to receive the second Redo");

    await focus();
    const arrow = "\uE015";
    const key = (type) => ({ type, value: arrow });
    const keys = actions => f.cmd("input.performActions", { context: f.ctx, actions: [{ type: "key", id: "k", actions }] });
    await keys([key("keyDown")]);
    await w.until(() => gain() < tapped, "the held key's first change");
    const first = gain();
    // BiDi repeats a still-down key with repeat=true, without an intervening keyup.
    await keys([{ type: "pause", duration: 425 }, key("keyDown"), key("keyDown"), key("keyUp")]);
    await w.until(() => gain() < first, "the held key to repeat after the wheel timeout");
    await f.until(settled, "the held key's repeats to settle");
    const repeated = await value("master:0:gain");
    await w.until(() => gain() === repeated, "the native gain after the repeats");
    await historyClick("Undo");
    await w.until(() => gain() === tapped, "one Undo to restore the gain before the entire hold");
    await historyClick("Redo");
    await w.until(() => gain() === repeated, "one Redo to restore all repeats");
    // Leave the master at unity for the later audio comparisons.
    for (let i = 0; i < 3; i++) await historyClick("Undo");
    await w.until(() => gain() === initial, "restore master gain for the rest of the suite");
  });

  await step("Contour creation and diagonal drag each undo and redo as one native edit", async () => {
    const { axes } = await import("../../web/js/contour-plot.js");
    const where = "#fxEditor .eq-well canvas";
    const band = () => w.state.master.inserts[2]?.params.slice(0, 6);
    const sameBand = (want) => JSON.stringify(band()) === JSON.stringify(want);
    const enabled = selector => f.until(`!document.querySelector('${selector}').disabled`, `${selector} enabled`);
    const undo = "#bar #sUndo", redo = "#bar #sRedo";
    await S(`breadmix.fx.open({t:"master",id:0,slot:2})`);
    await f.click('.fxpick[data-type="contour"]');
    await f.until(`document.querySelector('${where}')`, "the Contour graph");
    await w.until(() => band()?.[0] === 0, "the native empty band");
    const empty = band();
    await S(`(() => { const n = document.querySelector('.eq-span'); n.value = '12'; n.dispatchEvent(new Event('change')); })()`);
    const [left, top, width, height, rate] = await S(`(() => {
      const { left, top, width, height } = document.querySelector('${where}').getBoundingClientRect();
      return [left, top, width, height, breadmix.store.state.engine.sample_rate];
    })()`);
    const a = axes(width, height, rate, 12);
    const handle = (freq, gain) => [Math.round(left + a.x(freq)), Math.round(top + a.y(gain))];
    await f.click(handle(1400, 4));
    await w.until(() => band()?.[0] === 1 && band()[2] !== empty[2] && band()[3] !== empty[3], "native type, frequency and gain from one graph click");
    const created = band();
    await enabled(undo); await f.click(undo);
    await w.until(() => sameBand(empty), "one Undo to restore every original band field");
    await enabled(redo); await f.click(redo);
    await w.until(() => sameBand(created), "one Redo to restore every created band field");

    await f.drag(handle(created[2], created[3]), 49, 26);
    await w.until(() => band()?.[2] > created[2] && band()?.[3] < created[3], "a native change on both drag axes");
    // Allow the throttle's final drag values to reach the daemon before sampling the redo target.
    await f.until(`breadmix.client.waiting.size === 0 && [...breadmix.client.out.values()].every(p => !p.dirty)`, "the final drag values to settle");
    const serverBand = `breadmix.store.state.master.inserts[2].params.slice(0,6)`;
    const dragged = await S(serverBand);
    ok(dragged[2] > created[2] && dragged[3] < created[3], "the final native drag changes both frequency and gain");
    await enabled(undo); await f.click(undo);
    await w.until(() => sameBand(created), "one Undo to restore both drag axes");
    await enabled(redo); await f.click(redo);
    await w.until(() => sameBand(dragged), "one Redo to restore both drag axes");
    await f.click("#fxEditor .fxclose");
  });

  const openGraphFx = async (slot, type, handle) => {
    await S(`breadmix.fx.open({t:"master",id:0,slot:${slot}})`);
    await f.click(`#fxEditor .fxpick[data-type="${type}"]`);
    await f.until(`document.querySelector('${handle}')`, `the ${type} graph handle`);
    await w.until(() => w.state.master.inserts[slot]?.type === type, `the native ${type} insert`);
  };
  const checkGraphDrag = async (slot, start, dx, dy, changed, what) => {
    const params = () => w.state.master.inserts[slot].params;
    const same = (want) => JSON.stringify(params()) === JSON.stringify(want);
    const before = params();
    await f.drag(start, dx, dy, { steps: 12 });
    await f.until(`breadmix.client.held.size === 0 && breadmix.client.waiting.size === 0 && [...breadmix.client.out.values()].every(p => !p.dirty)`, "the released drag to settle");
    const after = await S(`breadmix.store.state.master.inserts[${slot}].params`);
    ok(changed(before, after), `the final native drag changes ${what}`);
    await w.until(() => same(after), `the final ${what} from the daemon`);
    await historyClick("Undo");
    await w.until(() => same(before), `one Undo to restore the slot before the ${what} drag`);
    await historyClick("Redo");
    await w.until(() => same(after), `one Redo to restore the slot after the ${what} drag`);
  };

  await step("Filter diagonal graph drag undoes and redoes frequency and Q together", async () => {
    const dot = "#fxEditor .chart circle.dot";
    await openGraphFx(3, "filter", dot);
    const [freq, q] = await S(`["lc_freq", "lc_q"].map(id => breadmix.store.fx.get("filter").params.find(p => p.id === id).index)`);
    await checkGraphDrag(3, dot, 84, -24, (before, after) => after[freq] > before[freq] && after[q] > before[q], "frequency and Q");
    await f.click("#fxEditor .fxclose");
    const removed = await w.call("insert_set", { strip: "master", id: 0, slot: 3, type: "" });
    ok(removed.op === "ack", "remove the test Filter");
    await f.until(`!breadmix.store.insert("master", 0, 3)`, "the browser to clear the removed Filter");
  });

  await step("a Filter graph drag cannot edit a replacement at the same slot", async () => {
    const dot = "#fxEditor .chart circle.dot", at = { strip: "master", id: 0, slot: 3 };
    await openGraphFx(3, "filter", dot);
    const original = w.state.master.inserts[3];
    const freq = await S('breadmix.store.fx.get("filter").params.find(p => p.id === "lc_freq").index');
    await S(`(() => {
      const editor = breadmix.fx, begin = editor.beginGesture;
      editor.beginGesture = function (...params) {
        editor.beginGesture = begin;
        const gesture = begin.apply(this, params);
        window.finishOldFilterMove = () => gesture.set(params[0], params[0].max);
        return gesture;
      };
      return true;
    })()`);
    try {
      await f.drag(dot, 60, -15, { steps: 3, release: false });
      await w.until(() => w.state.master.inserts[3].params[freq] > original.params[freq], "the drag to edit the original Filter");
      for (const type of ["", "filter"]) ok((await w.call("insert_set", { ...at, type })).op === "ack", `set ${type}`);
      await f.until(`breadmix.store.insert("master", 0, 3)?.type === "filter" &&
        breadmix.store.insert("master", 0, 3).instance !== ${original.instance}`, "the new Filter instance");
      await w.until(() => w.state.master.inserts[3]?.type === "filter" && w.state.master.inserts[3].instance !== original.instance,
        "the replacement on the second client");
      await S('(window.finishOldFilterMove(), breadmix.client.flushParams(), true)');
      await S('breadmix.client.call("state.get")');
      const replacement = await S('breadmix.store.state.master.inserts[3]');
      near(replacement.params[freq], original.params[freq], 0.01, "the replacement kept its default frequency");
    } finally {
      await f.release();
      await S('delete window.finishOldFilterMove');
      await f.click("#fxEditor .fxclose");
      await w.call("insert_set", { ...at, type: "" });
    }
  });

  await step("Multiband crossover and band-gain drags each undo and redo as one native edit", async () => {
    const grip = "#fxEditor .chart rect.grip";
    await openGraphFx(4, "multiband", grip);
    const [split, gain] = await S(`["split_lo", "mid_gain"].map(id => breadmix.store.fx.get("multiband").params.find(p => p.id === id).index)`);
    await checkGraphDrag(4, grip, 54, 0, (before, after) => after[split] > before[split], "crossover frequency");
    const lo = await f.point(grip), hi = await f.point(`${grip} ~ rect.grip`);
    const middle = [Math.round((lo[0] + hi[0]) / 2), lo[1] + 65];
    await checkGraphDrag(4, middle, 0, -34, (before, after) => after[gain] > before[gain], "mid-band gain");
    await f.click("#fxEditor .fxclose");
    const removed = await w.call("insert_set", { strip: "master", id: 0, slot: 4, type: "" });
    ok(removed.op === "ack", "remove the test Multiband");
  });

  // ---------------------------------------------------------------- 1: a session, tracks, buses

  await step("a new session, made in the side panel, then the first sound card is selected", async () => {
    ok(await S(`document.getElementById("rec").disabled === false`), "REC is not offered");
    await tab("audio");
    await f.until(`document.querySelectorAll("#cardAdd select option").length === 2`, "two cards offered to add");
    ok(await S(`document.querySelectorAll("#cardList .devcard").length === 0`), "no audio cards selected without a project");
    await tab("session");
    await f.click("#sNew");
    await f.until(`!!document.querySelector("dialog[open] input") && document.querySelector("dialog[open] input").selectionEnd > 0`, "the dialog");
    await S(`(() => { const i = document.querySelector("dialog[open] input"); i.value = ""; i.focus(); })()`);
    await f.type("Acceptance");
    await clickOn(button("Create", `document.querySelector("dialog[open]")`), "Create");
    await f.until("breadmix.store.state.session.open", "the session to be open");
    sessionDir = await S("breadmix.store.state.session.dir");
    ok(sessionDir === join(root, "sessions", "Acceptance"), sessionDir);
    ok((await S(`document.getElementById("sessionName").textContent`)) === "Acceptance", "the name in the panel");
    ok(JSON.parse(await readFile(join(sessionDir, "session.json"), "utf8")).format === 1, "session.json");
    await tab("audio");
    await S(`(() => { const s = document.querySelector("#cardAdd select"); s.value = "dummy:0"; s.dispatchEvent(new Event("change")); })()`);
    await f.click("#cardAdd button");
    await f.until(`!document.getElementById("aDirty").hidden && !document.getElementById("aApply").disabled`, "the settings to be changed");
    await f.click("#aApply");
    await f.until(`breadmix.store.state.engine.clock_master === "dummy:0" && breadmix.store.state.engine.running && breadmix.store.state.engine.inputs.length === 1`, "the first card open", 8000);
    await tab("session");
  });

  await step("four tracks added with the + button; each gets an input in its menu, one of them stereo", async () => {
    ok((await S(`document.getElementById("empty").hidden`)) === false, "the hint of an empty mixer");
    for (let i = 0; i < 4; i++) { await f.click("#addTrack"); await f.until(`breadmix.store.state.tracks.length === ${i + 1}`, `track ${i + 1}`); }
    ids = await S("breadmix.store.state.tracks.map((t) => t.id)");
    ok(await S(`breadmix.store.state.tracks.every((t) => t.input.device === "" && t.arm && t.source === "live")`), "a new track: no input, armed, on its input");
    // tracks 1, 2: inputs 1 and 2 of the first card; track 3: inputs 3 + 4, stereo
    const choose = async (i, channel, stereo) => {
      await clickOn(`${strip(ids[i])}.querySelector(".sinput")`, "the input button");
      await f.until(`!!document.querySelector(".popover select[aria-label='Channel']")`, "the input menu");
      if (stereo) await clickOn(button("Stereo", `document.querySelector(".popover")`), "Stereo");
      await S(`(() => { const s = document.querySelector(".popover select[aria-label='Channel']"); s.value = "${channel}"; s.dispatchEvent(new Event("change")); })()`);
      await clickOn(button("Set", `document.querySelector(".popover")`), "Set");
      await f.until(`breadmix.store.state.tracks[${i}].input.device === "dummy:0" && breadmix.store.state.tracks[${i}].input.channel === ${channel}`, `the input of track ${i + 1}`);
    };
    await choose(0, 0, false);
    await choose(1, 1, false);
    await choose(2, 2, true);
    ok((await S("breadmix.store.state.tracks[2].channels")) === 2, "track 3 is not stereo");
    ok(/3\+4/.test(await S(`${strip(ids[2])}.querySelector(".ssub").textContent`)), "the strip does not say 3+4");
  });

  await step("two sends on every track; a third is added with its bus; one master", async () => {
    ok((await S("breadmix.store.state.buses.length")) === 2, "two buses by default");
    ok((await S(`${strip(ids[0])}.querySelectorAll(".send").length`)) === 2, "two sends on a track");
    await clickOn(`document.getElementById("addBus")`, "+ Bus");
    await f.until("breadmix.store.state.buses.length === 3", "the third bus");
    buses = await S("breadmix.store.state.buses.map((b) => b.id)");
    for (const id of ids) ok((await S(`${strip(id)}.querySelectorAll(".send").length`)) === 3, `three sends on track ${id}`);
    ok((await S(`document.querySelectorAll("#buses .strip.bus").length`)) === 3 && (await S(`document.querySelectorAll("#master .strip.master").length`)) === 1, "three bus strips and one master");
    await f.shot(join(shots, "acceptance-mixer.png"));
  });

  await step("track menu: input trim reaches the native mixer without a permanent strip control", async () => {
    const baseline = (await w.levels()).tracks[0].out;
    await clickOn(`${strip(ids[0])}.querySelector(".shead")`, "track menu");
    await clickOn(button("Input trim…"), "input trim");
    for (const db of [-6.5, 0]) {
      if (db === 0) await f.click(".popover .vbox input");
      await f.type(String(db)); await f.key("Enter");
      await f.until(`breadmix.store.value("track:${ids[0]}:trim") === ${db}`, "trim value");
      near((await w.levels()).tracks[0].out, baseline + db, 0.4, "post-trim output");
    }
    await f.key("Escape");
  });

  await step("live: the inputs are heard through the mixer; mute and solo do what they say", async () => {
    let l = await w.levels();
    near(l.tracks[0].in, -6.02, 0.3, "input level of track 1 (a sine of amplitude 0.5)");
    ok(l.tracks[3].in === -Infinity, "track 4 has no input and shows a level");
    ok(l.master > -12, `nothing at the master: ${l.master} dB`);
    ok(l.buses.every((b) => b === -Infinity), "a bus carries signal with every send off");
    const all = l.master;
    // mute track 1 with the M button
    await f.click(control(`track:${ids[0]}:mute`).replace(/^document.querySelector\('(.*)'\)$/, "$1"));
    await f.until(`breadmix.store.values.get("track:${ids[0]}:mute") === 1`, "the mute");
    l = await w.levels();
    ok(l.tracks[0].out === -Infinity && l.tracks[0].in > -7, "a muted track has an output level, or lost its input level");
    ok(l.master < all + 0.01, "the master did not get quieter");
    // solo track 2: only it is heard
    await f.click(`#mixer [data-map="track:${ids[1]}:solo"]`);
    await f.until(`breadmix.store.values.get("track:${ids[1]}:solo") === 1 && !document.getElementById("soloOff").hidden`, "the solo and its lamp");
    l = await w.levels();
    near(l.master, l.tracks[1].out, 0.2, "the master with track 2 soloed is track 2");
    ok(await S(`${strip(ids[2])}.classList.contains("silent")`), "a track silenced by a solo is not dimmed");
    await f.click("#soloOff");
    await f.click(`#mixer [data-map="track:${ids[0]}:mute"]`);
    await f.until(`breadmix.store.values.get("track:${ids[1]}:solo") === 0 && breadmix.store.values.get("track:${ids[0]}:mute") === 0`, "solo and mute off again");
    // master mute
    await f.click(`#mixer [data-map="master:0:mute"]`);
    await f.until(`breadmix.store.values.get("master:0:mute") === 1`, "the master's mute");
    l = await w.levels();
    ok(l.master === -Infinity, "a muted master has a level");
    await f.click(`#mixer [data-map="master:0:mute"]`);
    // a send: its knob set to 0 dB, and the bus has the track
    await S(`breadmix.controls.set("track:${ids[1]}:send:${buses[0]}", 0, null)`);
    await f.until(`breadmix.store.values.get("track:${ids[1]}:send:${buses[0]}") === 0`, "the send at 0 dB");
    l = await w.levels();
    near(l.buses[0], l.tracks[1].out, 0.3, "bus 1 carries track 2");
    ok(l.buses[1] === -Infinity && l.buses[2] === -Infinity, "the other buses carry something");
    return `master ${all.toFixed(1)} dB with three tracks`;
  });

  // ---------------------------------------------------------------- 4: a second sound card

  await step("a second sound card is made an input in the side panel; track 4 takes its first input", async () => {
    await tab("audio");
    await f.until(`document.querySelectorAll("#cardAdd select option").length === 1 && document.querySelector("#cardAdd select").value === "dummy:1"`, "second card offered to add");
    await f.click("#cardAdd button");
    await f.until(`!document.getElementById("aDirty").hidden && !document.getElementById("aApply").disabled`, "the settings to be changed");
    await f.click("#aApply");
    await f.until(`breadmix.store.state.engine.devices.length === 2 && breadmix.store.state.engine.running && breadmix.store.state.engine.inputs.length === 2`, "the engine with two cards", 8000);
    await clickOn(`${strip(ids[3])}.querySelector(".sinput")`, "the input button");
    await f.until(`!!document.querySelector(".popover select[aria-label='Input card']")`, "the input menu");
    await S(`(() => { const s = document.querySelector(".popover select[aria-label='Input card']"); s.value = "dummy:1"; s.dispatchEvent(new Event("change")); })()`);
    await S(`(() => { const s = document.querySelector(".popover select[aria-label='Channel']"); s.value = "0"; s.dispatchEvent(new Event("change")); })()`);
    await clickOn(button("Set", `document.querySelector(".popover")`), "Set");
    await f.until(`breadmix.store.state.tracks[3].input.device === "dummy:1"`, "the input of track 4");
    const l = await w.levels();
    near(l.tracks[3].in, -6.02, 0.3, "input level of track 4, from the second card");
    await f.until(`breadmix.store.status.devices.length === 2`, "two devices in the status: the daemon sends its status once a second");
    await tab("session");
  });

  // ---------------------------------------------------------------- 2: MIDI learn

  await step("learn: LEARN, a click on a fader, a move of the controller; the same for a send and a bus", async () => {
    const learn = async (key, n) => {
      await f.click(`#mixer [data-map="${key}"]`);
      await f.until(`breadmix.store.midi.learn !== null && document.querySelector('#mixer [data-map="${key}"]').classList.contains("learning")`, `learn armed for ${key}`);
      await cc(n, 50);
      await f.until(`breadmix.store.midi.learn === null && breadmix.store.midi.mappings.some((m) => m.cc === ${n})`, `the mapping of CC ${n}`);
      ok((await S(`document.querySelector('#mixer [data-tag="${key}"]').dataset.maps`)) === `CC${n}`, "the control's badge");
    };
    const before = await value(`track:${ids[0]}:gain`);
    await tab("midi");
    await f.click("#learnMode");
    await f.until(`document.body.classList.contains("learnmode") && !document.getElementById("learnBar").hidden`, "learn mode");
    await learn(`track:${ids[0]}:gain`, 1);
    await learn(`track:${ids[1]}:send:${buses[2]}`, 2);
    await learn(`bus:${buses[0]}:gain`, 3);
    await learn("master:0:gain", 4);
    ok((await value(`track:${ids[0]}:gain`)) === before, "the move that was learned moved the fader");
    // a toast must not lie over the bar's buttons
    ok(await S(`(() => { const r = document.getElementById("learnBarDone").getBoundingClientRect(); return document.elementFromPoint(r.x + r.width / 2, r.y + r.height / 2)?.id === "learnBarDone"; })()`), `something covers the Done button: ${await toasts()}`);
    await f.click("#learnBarDone");
    await f.until(`!document.body.classList.contains("learnmode")`, "learn mode off");
    // from the next move on the control follows, through the fader's taper
    await cc(1, 100);
    await f.until(`Math.abs(breadmix.store.values.get("track:${ids[0]}:gain") - (${ccToDb(100)})) < 0.01`, "the fader to follow the controller");
    await cc(2, 90);
    await f.until(`Math.abs(breadmix.store.values.get("track:${ids[1]}:send:${buses[2]}") - (${ccToDb(90)})) < 0.01`, "the send to follow");
    await tab("midi");
    ok((await S(`document.querySelectorAll("#mapList .prow").length`)) === 4, "four mappings in the MIDI tab");
    ok(await S(`document.getElementById("portList").textContent.includes("Dummy MIDI 0")`), "the port in the MIDI tab");
    await tab("session");
    await cc(1, 108); await cc(4, 105);                      // near 0 dB before the take
    await sleep(100);
  });

  // ---------------------------------------------------------------- 3: a take

  await step("track 3 is disarmed with its R button; REC records the others while the controller and the mouse move", async () => {
    await clickOn(`${strip(ids[2])}.querySelector(".mb.arm")`, "R");
    await f.until(`breadmix.store.values.get("track:${ids[2]}:arm") === 0`, "track 3 disarmed");
    // muted: it is not in the take, so the play could not sound like the recording with it
    await f.click(`#mixer [data-map="track:${ids[2]}:mute"]`);
    const frames0 = w.frames.length;
    await f.click("#rec");
    await state("recording");
    ok((await S(`document.getElementById("recTag").textContent`)) === "RECORDING TAKE 1", "the tag in the bar");
    ok(await S(`document.getElementById("play").disabled`), "Play is offered while recording");
    ok((await w.call("transport.play")).op === "error", "a play was accepted during a recording");
    ok((await w.call("track.add", { channels: 1 })).code === "state", "a track was added during a recording");
    // the controller: the fader of track 1 down and up, the send, the bus, 25 times a second
    for (let i = 0; i < 100; i++) {
      await cc(1, 108 - Math.round(60 * Math.sin((Math.PI * i) / 100)));
      if (i % 2 === 0) await cc(2, 40 + (i % 60));
      if (i % 5 === 0) await cc(3, 100 - (i % 50));
      await sleep(40);
    }
    // the mouse: the fader of track 2 dragged down, a mute, the pan knob
    await f.drag(`#mixer [data-map="track:${ids[1]}:gain"]`, 0, 70, { steps: 12 });
    await f.click(`#mixer [data-map="track:${ids[3]}:mute"]`);
    await sleep(500);
    await f.click(`#mixer [data-map="track:${ids[3]}:mute"]`);
    await sleep(700);
    ok(await S(`document.title.startsWith("● REC")`), "the window title");
    // the arrangement view while it is recorded: the take grows
    await f.click("#viewArrange");
    await f.until(`!document.getElementById("arrange").hidden && breadmix.arrange.store.layout?.takes.length === 1`, "the arrangement view", 8000);
    const live = await (await fetch(`${url}/api/arrange`)).json();
    ok(live.takes[0].live && live.takes[0].recording, "the take is not live in the layout");
    await f.until(`breadmix.arrange.store.layout.takes[0].tracks.some((t) => t.frames > ${RATE})`, "a waveform that grows", 8000);
    await f.shot(join(shots, "acceptance-recording.png"));
    await f.click("#viewMixer");
    await f.click("#stop");
    await state("stopped");
    await f.until("breadmix.store.takes.length === 1 && breadmix.store.transport.take === 1 && breadmix.store.transport.length > 0", "the take in the list");
    takeFrames = (await tp()).length;
    for (const fr of w.frames.slice(frames0)) if (fr.state === 1) meterAtFrame.push([fr.frame, fr.master]);
    ok(meterAtFrame.length > 100, "meter frames of the recording");
    return `${(takeFrames / RATE).toFixed(1)} s`;
  });

  await step("on the disk: a file per armed track and no other, 48 kHz / 24 bit, the inputs dry; the second card's input is in track 4's", async () => {
    const dir = join(sessionDir, "takes", "0001"), names = (await readdir(dir)).sort();
    const want = ["automation.bmal", "automation.mid", "take.json", ...[ids[0], ids[1], ids[3]].map((i) => `track-${String(i).padStart(4, "0")}.wav`)].sort();
    ok(JSON.stringify(names) === JSON.stringify(want), `the take holds ${names}`);
    const meta = JSON.parse(await readFile(join(dir, "take.json"), "utf8"));
    ok(meta.sample_rate === 48000 && meta.bit_depth === 24 && meta.tracks.length === 3, JSON.stringify(meta));
    const hz = [110, 165, null, 110 + 55 * 4];               // input 1, input 2, -, the fifth input of both cards together
    for (const i of [0, 1, 3]) {
      const t = await readTrack(join(dir, `track-${String(ids[i]).padStart(4, "0")}.wav`));
      ok(t.riff === "RIFF" && t.wave === "WAVE" && t.fmt === 1 && t.rate === 48000 && t.bits === 24 && t.channels === 1 && t.id === ids[i], JSON.stringify(t));
      ok(t.frames === takeFrames, `track ${i + 1} has ${t.frames} frames, the take ${takeFrames}`);
      near(t.ch[0].hz, hz[i], 1.5, `the tone in track ${i + 1}`);
      // pre-fader: the full input level although the fader moved, and track 4 was muted for a while
      near(t.ch[0].peak, 0.5, 0.005, `the level in track ${i + 1}'s file`);
    }
  });

  let log = null;
  await step("the automation is recorded with it: the controller's moves and the mouse's, in order, on the take's frames", async () => {
    log = await readLog(join(sessionDir, "takes", "0001", "automation.bmal"));
    ok(log.magic === "BMAL" && log.rate === 48000, "the log's header");
    ok(log.records.every((r) => r.valid) && log.records.every((r, i) => i === 0 || r.frame >= log.records[i - 1].frame), "records out of order");
    ok(log.records.every((r) => r.frame < takeFrames), "a record beyond the end of the take");
    const moves = log.records.filter((r) => !r.key), of = (kind, id, param, bus = 0) => moves.filter((r) => r.kind === kind && r.id === id && r.param === param && r.bus === bus);
    const fader1 = of(0, ids[0], 0), send = of(0, ids[1], 4, buses[2]), bus = of(1, buses[0], 0), fader2 = of(0, ids[1], 0), mute = of(0, ids[3], 2);
    ok(fader1.length >= 60 && fader1.length <= 100, `${fader1.length} moves of fader 1 (100 were sent, some to the same value)`);
    // every value is one the controller sent, through the taper
    const steps = Array.from({ length: 128 }, (_, v) => ccToDb(v)), sent = (r) => steps.some((v) => Math.abs(v - r.value) < 1e-4);
    const odd = [...fader1, ...send, ...bus].find((r) => !sent(r));
    ok(!odd, `a value no controller sent: ${JSON.stringify(odd)}`);
    near(Math.min(...fader1.map((r) => r.value)), ccToDb(48), 0.01, "the lowest point of the fader's move");
    ok(send.length >= 40 && bus.length >= 15, `send ${send.length}, bus ${bus.length}`);
    ok(fader2.length >= 3 && fader2[fader2.length - 1].value < fader2[0].value + 0.01, `the drag: ${fader2.map((r) => r.value.toFixed(1))}`);
    ok(mute.length === 2 && mute[0].value === 1 && mute[1].value === 0 && mute[1].frame - mute[0].frame > 0.3 * RATE, `the mute: ${JSON.stringify(mute)}`);
    // the key frame: every automatable parameter of every strip at frame 0
    const keys = log.records.filter((r) => r.key && r.frame === 0);
    ok(keys.length === 4 * (4 + 3) + 3 * 4 + 2, `${keys.length} values in the key frame`);
    // the .mid remains available over HTTP
    const mid = await fetch(`${url}/api/takes/1/automation.mid`);
    ok(mid.ok && mid.headers.get("content-type") === "audio/midi", `automation.mid: ${mid.status}`);
    const bytes = Buffer.from(await mid.arrayBuffer());
    ok(bytes.toString("latin1", 0, 4) === "MThd" && bytes.readUInt16BE(8) === 1 && bytes.readUInt16BE(12) === 960, "not a format 1 MIDI file");
    return `${moves.length} moves, ${keys.length} values in the key frame, .mid ${bytes.length} bytes`;
  });

  await step("the session saved itself when the take began and ended: the mappings are in session.json", async () => {
    const s = JSON.parse(await readFile(join(sessionDir, "session.json"), "utf8"));
    ok(s.midi.mappings.length === 4 && s.buses.length === 3 && s.tracks.length === 4 && s.tracks[2].arm === false, JSON.stringify(s.midi));
    ok(s.settings.devices.length === 2 && s.settings.devices[1].device === "dummy:1", "the second card is not in the settings");
  });

  await step("double-click a take name to rename it without opening the arrangement; MIDI has no row button", async () => {
    await tab("session");
    const name = "#takeList .take .slotname", field = "#takeList .take-rename";
    ok(await S('!document.querySelector("#takeList .take a")'), "there is no take MIDI download link");
    await f.click(name, { count: 2 });
    await f.until(`document.activeElement === document.querySelector("${field}")`, "the inline name field");
    ok(await S('document.getElementById("arrange").hidden'), "renaming did not open the arrangement");
    await f.type("Discard this");
    await f.key("Escape");
    ok(await S(`document.querySelector("${name}").textContent === "Take 1"`), "Escape kept the original name");
    await f.click(name, { count: 2 });
    await f.type("  Verse / alt  ");
    await f.key("Enter");
    await f.until(`document.querySelector("${name}")?.textContent === "Verse / alt"`, "the renamed take");
    ok(await S('document.getElementById("take").selectedOptions[0].textContent.startsWith("Verse / alt ·")'), "the transport shows the same name");
    ok((await tp()).take === 1, "the selection did not change");
    ok((await w.call("take.rename", { take: 1, name: "   " })).code === "invalid", "empty name was accepted");
    ok((await w.call("take.rename", { take: 99, name: "Not a take" })).code === "not_found", "missing take was accepted");
  });

  // ---------------------------------------------------------------- 6: the arrangement view

  await step("the arrangement view: the take on the timeline, a waveform per recorded track, automation lanes", async () => {
    await f.key("v");
    await f.until(`!document.getElementById("arrange").hidden`, "V switches to the arrangement");
    await f.until(`breadmix.arrange.store.layout?.takes[0]?.tracks.every((t) => t.peaks === "ready") && breadmix.arrange.store.layout.takes[0].auto === "ready"`, "waveforms and automation", 15000);
    const lay = await (await fetch(`${url}/api/arrange`)).json(), t = lay.takes[0];
    ok(t.length === takeFrames && t.pos === 0 && !t.live && !t.recording && t.tracks.length === 3, JSON.stringify(t));
    const lane = (kind, id, p, bus) => t.lanes.find((l) => l.t === kind && (l.id ?? 0) === id && l.p === p && (l.bus ?? 0) === (bus ?? 0));
    ok(lane("track", ids[0], "gain").n >= 60 && lane("track", ids[1], "send", buses[2]).n >= 40 && lane("track", ids[3], "mute").n === 2 && lane("bus", buses[0], "gain").n >= 15, JSON.stringify(t.lanes.filter((l) => l.n)));
    await f.click("#arrAuto");
    await f.until("!breadmix.arrange.store.busy && !breadmix.arrange.dirty && !breadmix.arrange.store.loading", "the tiles", 10000);
    await sleep(300);
    // what is painted: many colours in the canvas (waveforms and lanes), not an empty lane
    const px = await S(`(() => { const c = document.getElementById("arrCanvas"), d = c.getContext("2d").getImageData(0, 0, c.width, c.height).data, seen = new Map(); for (let i = 0; i < d.length; i += 4) { const k = (d[i] << 16) | (d[i + 1] << 8) | d[i + 2]; seen.set(k, (seen.get(k) || 0) + 1); } const all = [...seen.values()].sort((a, b) => b - a); return { w: c.width, h: c.height, colours: all.length, notBackground: all.slice(1).reduce((s, x) => s + x, 0) }; })()`);
    ok(px.colours >= 4 && px.notBackground > 3000, `the canvas: ${JSON.stringify(px)}`);
    await f.shot(join(shots, "acceptance-arrange.png"));
    // the waveform is the audio: the first column of track 1's peaks is the sine's range
    const pk = Buffer.from(await (await fetch(`${url}/api/arrange/peaks?take=1&k=12&first=0&n=8&tracks=${ids[0]}`)).arrayBuffer());
    ok(pk.toString("latin1", 0, 4) === "BMPR" && pk.readUInt32LE(24) === ids[0] && pk[29] === 2, "the peaks answer");
    near(pk.readInt16LE(48) / 32768, -0.5, 0.01, "the lowest sample of the first column");
    near(pk.readInt16LE(50) / 32768, 0.5, 0.01, "the highest");
    return `${t.lanes.filter((l) => l.n).length} lanes that moved, ${px.colours} colours on the canvas`;
  });

  // ---------------------------------------------------------------- 5: playback

  await step("Play: the recorded tracks sound from the take with its moves, the mixer's faders stay", async () => {
    await f.key("v");
    await f.until(`!document.getElementById("mixer").hidden || document.getElementById("arrange").hidden`, "the mixer again");
    await f.until(`breadmix.store.transport.take === 1 && breadmix.store.state.tracks.every((t) => breadmix.store.values.get("track:" + t.id + ":source") === 1)`, "the new take, on every track");
    await f.click("#toStart");
    await f.until("breadmix.store.transport.frame === 0", "the start");
    const controls = () => S(`JSON.stringify([...breadmix.store.values].filter(([k]) => /:(gain|pan|mute|solo|send:\\d+)$/.test(k)))`), before = await controls();
    const from = w.frames.length;
    await f.click("#play");
    await state("playing");
    ok(await S(`document.body.classList.contains("playing") && document.getElementById("rec").disabled`), "REC is offered during a play");
    ok((await w.call("transport.record")).code === "state", "a recording was accepted during a play: overdubbing");
    // the controller moved track 1's fader in the take; the one in the mixer stays, like every control
    await f.until(`breadmix.transport.frame > ${Math.round(2.5 * RATE)}`, "the play to go on", 8000);
    await f.shot(join(shots, "acceptance-playing.png"));
    ok(await controls() === before, "a control moved while the take played");
    await state("stopped", 15000);
    ok(await controls() === before, "a control moved at the end of the take");
    // what was heard: the master's level along the take is the level while it was recorded
    const played = w.frames.slice(from).filter((x) => x.state === 2).map((x) => [x.frame, x.master]);
    let compared = 0, off = 0, worst = 0;
    for (const [frame, level] of played) {
      if (frame < 0.5 * RATE || frame > takeFrames - 0.5 * RATE) continue;
      const near2 = meterAtFrame.filter(([g]) => Math.abs(g - frame) <= 3200).map(([, v]) => v);
      if (!near2.length || level === -Infinity) continue;
      const d = Math.min(...near2.map((v) => Math.abs(v - level)));
      compared++;
      worst = Math.max(worst, d);
      if (d > 1.5) off++;
    }
    ok(compared > 80, `only ${compared} meter frames to compare`);
    ok(off <= compared * 0.03, `the master's level differs from the recording's in ${off} of ${compared} meter frames (worst ${worst.toFixed(2)} dB)`);
    return `${compared} meter frames of the play within 1.5 dB of the recording's (worst ${worst.toFixed(2)} dB)`;
  });

  await step("a seek while it plays; LIVE brings every input back", async () => {
    await f.click("#play");
    await state("playing");
    await sleep(500);
    ok(await S(`document.getElementById("modeLive").disabled`), "LIVE is offered while playing");
    // a click on the seek line while it plays
    const r = await S(`(() => { const r = document.getElementById("seek").getBoundingClientRect(); return [r.x, r.y, r.width, r.height]; })()`);
    await f.click([Math.round(r[0] + r[2] * 0.3), Math.round(r[1] + r[3] / 2)]);
    await f.until(`Math.abs(breadmix.transport.frame - ${0.3 * takeFrames}) < ${RATE}`, "the play to go on from the place that was clicked");
    ok((await tp()).state === "playing", "the seek stopped the play");
    await f.click("#stop");
    await state("stopped");
    await f.click("#modeLive");
    await f.until(`breadmix.store.transport.take === 0 && breadmix.store.state.tracks.every((t) => breadmix.store.values.get("track:" + t.id + ":source") === 0)`, "every track on its input");
  });

  await step("a second client pulls at the transport while the page does: both end with the same, and it is what was asked last", async () => {
    await f.click("#modeTake");
    await f.until("breadmix.store.transport.take === 1", "the take");
    for (let i = 0; i < 12; i++) {
      await Promise.all([f.click(i % 2 ? "#stop" : "#play"), w.call(i % 3 ? "transport.seek" : "transport.stop", i % 3 ? { frame: (i * 7919 * 48) % takeFrames } : {}), w.call(i % 2 ? "transport.play" : "transport.stop")]);
    }
    await w.call("transport.stop");
    await state("stopped");
    await w.until(() => w.transport.state === "stopped", "the second client to see the stop");
    await sleep(400);
    const a = await tp();
    ok(a.frame === w.transport.frame && a.take === w.transport.take && a.state === w.transport.state, `page ${JSON.stringify(a)}, second client ${JSON.stringify(w.transport)}`);
    ok((await w.call("transport.play")).op === "ack", "a play after all that");
    await state("playing");
    await w.call("transport.stop");
    await state("stopped");
    ok(daemonExit === null, `the daemon exited (${daemonExit})`);
  });

  // ---------------------------------------------------------------- autosave, quit, start again, open, play

  await step("session undo/redo and autosave; restart and reopen without a Save button", async () => {
    const before = await S('breadmix.store.values.get("master:0:gain")');
    const takes = await readdir(join(sessionDir, "takes", "0001"));
    const wav = join(sessionDir, "takes", "0001", takes.find((name) => name.endsWith(".wav")));
    const audio = await readFile(wav);
    await cc(4, 80);
    await f.until(`Math.abs(breadmix.store.values.get("master:0:gain") - (${ccToDb(80)})) < 0.01`, "the master to follow");
    await tab("session");
    ok(await S('!document.querySelector("#sSave")'), "no Save button");
    await f.until('!document.querySelector("#sUndo").disabled', "undo enabled");
    await f.click("#sUndo");
    await f.until(`Math.abs(breadmix.store.values.get("master:0:gain") - (${before})) < 0.01`, "undo to restore the master");
    await f.until('!document.querySelector("#sRedo").disabled', "redo enabled");
    await f.click("#sRedo");
    await f.until(`Math.abs(breadmix.store.values.get("master:0:gain") - (${ccToDb(80)})) < 0.01`, "redo to restore the master");
    ok((await readFile(wav)).equals(audio), "session history did not change the recorded audio");
    const savedGain = async () => JSON.parse(await readFile(join(sessionDir, "session.json"), "utf8")).master.gain;
    for (const end = Date.now() + 5000; Math.abs(await savedGain() - ccToDb(80)) >= .01;) {
      ok(Date.now() < end, "autosave updated session.json while the daemon is still running");
      await sleep(25);
    }
    w.close();
    const code = await stopDaemon();
    ok(code === 0, `the daemon ended with ${code}`);
    await startDaemon();
    await openPage();
    ok(await S("breadmix.store.state.tracks.length === 0 && !breadmix.store.state.session.open"), "a daemon that has just started has a session");
    ok(await S(`breadmix.store.state.engine.running && breadmix.store.state.engine.clock_master === "" && breadmix.store.state.engine.devices.length === 0 && breadmix.store.state.engine.inputs.length === 0`), "restarted daemon has no audio cards selected and engine running");
    await tab("session");
    await f.click("#sOpen");
    await f.until(`!!document.querySelector("dialog[open] .sesslist .slotrow")`, "the list of sessions");
    ok((await S(`document.querySelector("dialog[open] .sesslist .slotname").textContent`)) === "Acceptance", "the session in the list");
    await clickOn(`document.querySelector("dialog[open] .sesslist .slotrow")`, "the session");
    await f.until("breadmix.store.state.session.open && breadmix.store.state.tracks.length === 4", "the session to be open", 10000);
    await f.until("breadmix.store.takes.length === 1 && breadmix.store.transport.take === 0", "its take, not selected");
    ok(await S('document.querySelector("#takeList .slotname").textContent === "Verse / alt"'), "the saved take name survived reopening");
    const s = await S("breadmix.store.state"), m = await S("breadmix.store.midi.mappings");
    ok(s.buses.length === 3 && s.tracks[2].channels === 2 && s.tracks[2].arm === false && s.tracks[3].input.device === "dummy:1", "the tracks are not as they were");
    ok(s.engine.running && s.engine.devices.length === 2 && s.engine.inputs.length === 2, "the second card is not open");
    ok(m.length === 4, `${m.length} mappings`);
    near(s.master.gain, ccToDb(80), 0.01, "the master as it was saved");
    ok(s.tracks.every((t) => t.source === "live"), "a track came back on TAKE");
    w = new Watcher();
    await w.open();
    await cc(1, 127);                                                   // the controller is still bound
    await f.until(`breadmix.store.values.get("track:${ids[0]}:gain") === 12`, "the fader to follow the controller");
  });

  await step("the take plays again in the new daemon, with its automation; the arrangement view has it at once", async () => {
    await f.click("#modeTake");
    await f.until("breadmix.store.transport.take === 1", "the take");
    await f.click("#play");
    await state("playing");
    await f.until("breadmix.transport.frame > 24000", "the position to run", 8000);
    near(await value(`track:${ids[0]}:gain`), 12, 0.01, "the fader the controller set before the play");
    const l = await w.levels(300);
    ok(l.master > -30 && l.tracks[0].in > -7, `levels while it plays: ${JSON.stringify(l)}`);
    await f.click("#stop");
    await state("stopped");
    await f.click("#viewArrange");
    await f.until(`breadmix.arrange.store.layout?.takes[0]?.tracks.every((t) => t.peaks === "ready")`, "the waveforms", 10000);
    // a click on the ruler moves the transport there
    const r = await S(`(() => { const r = document.getElementById("arrRuler").getBoundingClientRect(); return [r.x, r.y, r.width, r.height]; })()`);
    await f.click([Math.round(r[0] + r[2] * 0.25), Math.round(r[1] + r[3] / 2)]);
    await f.until("breadmix.store.transport.frame > 0", "the position to follow a click on the ruler");
    await f.shot(join(shots, "acceptance-reopened.png"));
  });

  // Send the first move normally. Hold the release-flushed final move at the WebSocket
  // boundary, so another connection can replace its target before the daemon sees it.
  const delayRelease = (key, op, first, final) => S(`(() => {
    const c = breadmix.client, sock = c.sock, send = sock.send.bind(sock);
    const d = window.delayedEdit = {};
    const listener = ({ data }) => {
      if (typeof data !== "string") return;
      const m = JSON.parse(data);
      if (d.packet && m.seq === d.packet.seq) { d.reply = m; sock.removeEventListener("message", listener); }
    };
    sock.addEventListener("message", listener);
    sock.send = (text) => {
      const m = JSON.parse(text);
      if (m.op === ${JSON.stringify(op)} && (m.v ?? m.value) === ${final}) {
        d.packet = m; d.deliver = () => send(text);
      } else send(text);
    };
    try {
      const key = ${JSON.stringify(key)}, g = c.hold(key);
      c.set(key, ${first}, g);
      c.set(key, ${final}, g);
      c.release(key, g);
      return d.packet;
    } finally { sock.send = send; }
  })()`);
  const deliverStale = async () => {
    await S("(window.delayedEdit.deliver(), true)");
    await f.until("!!window.delayedEdit.reply", "the reply to the delayed last move");
    const reply = await S("window.delayedEdit.reply");
    ok(reply.code === "stale_target", JSON.stringify(reply));
  };

  await step("another client reselects the take; the browser's delayed final move is rejected", async () => {
    ok((await w.call("transport.record")).op === "ack", "record a second take");
    await w.until(() => w.transport.state === "recording" && w.transport.recording_take === 2, "take 2 to record");
    await sleep(150);
    ok((await w.call("transport.stop")).op === "ack", "finish take 2");
    await w.until(() => w.transport.state === "stopped" && w.transport.take === 2, "take 2 to finish");
    ok((await w.call("take.select", { take: 1 })).op === "ack", "start from the first take");
    await f.until('breadmix.store.mode === "take" && breadmix.store.transport.take === 1', "the browser to show take 1");
    const from = w.msgs.length;
    const packet = await delayRelease("master:0:gain", "take.param", -21, -32);
    ok(packet?.take_instance > 0, "the final move names its original take selection");
    await w.until(() => w.msgs.slice(from).some(m => m.op === "take_param" && m.t === "master" && m.v === -21), "the first move to reach the original take");
    ok((await w.call("take.select", { take: 2 })).op === "ack", "the other client selects a different take");
    await f.until("breadmix.store.transport.take === 2", "the browser to show take 2 without leaving TAKE mode");
    ok((await w.call("take.select", { take: 1 })).op === "ack", "the other client selects the same take again");
    await f.until(`breadmix.store.transport.take === 1 && breadmix.store.transport.take_instance !== ${packet.take_instance}`, "the new selection instance");
    await deliverStale();
    const readback = w.msgs.length;
    ok((await w.call("state.get")).op === "ack", "read back the mix after the rejected move");
    await w.until(() => w.msgs.slice(readback).some(m => m.op === "take_mix" && m.take === 1 &&
      m.values.some(v => v.t === "master" && v.p === "gain" && v.edited && v.v === -21)), "the reselected mix to retain only the accepted first move");
    near(await S('breadmix.store.value("master:0:gain")'), -21, 0.01, "the page discarded the old optimistic final move");
  });

  await step("another client replaces an insert with the same type; the delayed knob release is rejected", async () => {
    const at = { strip: "master", slot: 0 }, key = "master:0:fx:0:limiter:0";
    const set = async (type) => ok((await w.call("insert_set", { ...at, type })).op === "ack", `set insert ${type}`);
    await set("limiter");
    await f.until('breadmix.store.insert("master", 0, 0)?.type === "limiter"', "the original limiter");
    const packet = await delayRelease(key, "insert_param", 4, 10);
    ok(packet?.instance > 0, "the final move names its original slot occupant");
    await w.until(() => w.state.master.inserts[0]?.params[0] === 4, "the first move to reach the original limiter");
    await set("");
    await set("limiter");
    await f.until(`breadmix.store.insert("master", 0, 0)?.type === "limiter" && breadmix.store.insert("master", 0, 0).instance !== ${packet.instance}`, "a fresh limiter at the same address");
    await deliverStale();
    await w.call("state.get");
    await w.until(() => w.state.master.inserts[0]?.instance !== packet.instance, "the replacement on the second client");
    near(w.state.master.inserts[0].params[0], 0, 0.01, "the replacement kept its default gain");
    near(await S(`breadmix.store.value(${JSON.stringify(key)})`), 0, 0.01, "the page shows the replacement's value");
  });

  await step("reopening the same session does not revive old take or insert bindings", async () => {
    const old = await S('[breadmix.store.transport.take_instance, breadmix.store.state.master.inserts[0].instance]');
    ok(old.every(x => x > 0), "both original bindings were present");
    ok((await w.call("session.open", { dir: sessionDir })).op === "ack", "reopen the same session without dropping either socket");
    ok((await w.call("take.select", { take: 1 })).op === "ack", "select the same numbered take after reopening");
    await f.until(`breadmix.store.transport.take === 1 && breadmix.store.transport.take_instance !== ${old[0]} &&
      breadmix.store.state.master.inserts[0]?.type === "limiter" && breadmix.store.state.master.inserts[0].instance !== ${old[1]}`, "fresh bindings after reopen");
    const errors = await S(`Promise.all([
      breadmix.client.call("take.param", { t: "master", p: "gain", v: -40, take_instance: ${old[0]} }),
      breadmix.client.call("insert_bypass", { strip: "master", slot: 0, instance: ${old[1]}, bypass: true })
    ].map(p => p.then(() => "ack", e => e.code)))`);
    ok(errors.every(code => code === "stale_target"), `old bindings rejected: ${errors}`);
  });

  await step("the console is free of errors and warnings", async () => {
    const bad = f.console.filter((m) => m.level !== "info" && m.level !== "debug");
    ok(bad.length === 0, JSON.stringify(bad));
  });
  await step("the daemon is still there, and ends when it is told to", async () => {
    ok(daemonExit === null, `it exited (${daemonExit})`);
    w.close();
    ok((await stopDaemon()) === 0, "it did not end with 0");
  });
} catch (e) {
  failed++;
  console.log(`FAIL  ${e.message}\n      ${await toasts().catch(() => "")}`);
  await f.shot(join(shots, "acceptance-abort.png")).catch(() => {});
} finally {
  w?.close();
  await f.stop();
  await stopDaemon().catch(() => {});
  await rm(root, { recursive: true, force: true });
}
console.log(`${passed} passed, ${failed} failed`);
process.exit(failed ? 1 : 0);
