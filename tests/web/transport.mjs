// The transport of the top bar against a real daemon (dummy backend, real time), in headless
// Firefox: play, stop, seek and type a position in a session of two takes; the take's automation
// is heard and the mixer's fader stays the user's; Record, where the daemon can.
//
// The two takes are written here (take.json, 24-bit WAVE files, automation.bmal as
// docs/SESSION_FORMAT.md has them), so the test does not depend on the capture side.
//
//   node tests/web/transport.mjs [directory for the screenshots]
//
// BREADMIXD=... picks the daemon (default build/breadmixd), FIREFOX=... the browser.
// Exit status 0 only if every check passed and the console stayed free of errors and warnings.
import { spawn } from "node:child_process";
import { mkdir, mkdtemp, readFile, rm, writeFile } from "node:fs/promises";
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

// ---- the daemon

const root = await mkdtemp(join(tmpdir(), "breadmix-web-transport-"));
const port = await new Promise((r) => { const s = createServer(); s.listen(0, "127.0.0.1", () => { const p = s.address().port; s.close(() => r(p)); }); });
const daemon = spawn(process.env.BREADMIXD || join(top, "build/breadmixd"),
  ["--backend", "dummy", "--mode", "realtime", "--tracks", "4", "--signal", "sine", "--port", String(port), "--web", join(top, "web"), "--sessions", root, "--quiet"],
  { stdio: ["ignore", "inherit", "inherit"] });
let daemonExit = null;
daemon.on("exit", (code, sig) => { daemonExit = sig || code; });
const url = `http://127.0.0.1:${port}`;
for (let i = 0; ; i++) {
  if (daemonExit !== null) { console.log(`the daemon exited (${daemonExit})`); await rm(root, { recursive: true, force: true }); process.exit(1); }
  try { if ((await fetch(url)).ok) break; } catch { /* not yet */ }
  if (i > 100) { console.log("the daemon does not answer"); daemon.kill("SIGKILL"); await rm(root, { recursive: true, force: true }); process.exit(1); }
  await sleep(50);
}

// ---- an automation log as SESSION_FORMAT.md 6 has it: track `id` at 0 dB, then its fader
// moves from 0 dB at 0.5 s to -30 dB at 2.5 s, a step every 10 ms.

const ramp = (sec) => Math.fround(-30 * Math.min(1, Math.max(0, (sec - 0.5) / 2)));
function automationLog(id) {
  const steps = 200, b = Buffer.alloc(64 + 24 * (1 + steps));
  b.write("BMAL", 0, "latin1");
  b.writeUInt32LE(1, 4); b.writeUInt32LE(64, 8); b.writeUInt32LE(24, 12); b.writeUInt32LE(RATE, 16); b.writeUInt32LE(60 * RATE, 20);
  const put = (i, frame, value, key) => {
    const o = 64 + 24 * i;
    b.writeBigUInt64LE(BigInt(frame), o); b.writeUInt32LE(id, o + 8);
    b[o + 12] = 0; b[o + 13] = 0; b[o + 14] = 0x80 | (key ? 1 : 0);
    b.writeFloatLE(value, o + 16);
  };
  put(0, 0, 0, true);
  for (let i = 1; i <= steps; i++) { const frame = 0.5 * RATE + i * 480; put(i, frame, ramp(frame / RATE), false); }
  return b;
}

// A take directory: every track a 440 Hz sine at -12 dBFS, 24 bits, mono, in a file with the
// 128 byte header of SESSION_FORMAT.md 5 (RIFF, a JUNK chunk where ds64 would go, fmt, bmix, data).
function wav(frames, id, uuid, startMs) {
  const H = 128, b = Buffer.alloc(H + frames * 3 + (frames & 1));
  b.write("RIFF", 0, "latin1"); b.writeUInt32LE(H - 8 + frames * 3 + (frames & 1), 4); b.write("WAVEJUNK", 8, "latin1"); b.writeUInt32LE(28, 16);
  b.write("fmt ", 48, "latin1"); b.writeUInt32LE(16, 52); b.writeUInt16LE(1, 56); b.writeUInt16LE(1, 58); b.writeUInt32LE(RATE, 60);
  b.writeUInt32LE(RATE * 3, 64); b.writeUInt16LE(3, 68); b.writeUInt16LE(24, 70);
  b.write("bmix", 72, "latin1"); b.writeUInt32LE(40, 76); b.writeUInt32LE(1, 80); b.writeUInt32LE(id, 84); Buffer.from(uuid, "hex").copy(b, 88); b.writeBigInt64LE(BigInt(startMs), 104);
  b.write("data", 120, "latin1"); b.writeUInt32LE(frames * 3, 124);
  for (let i = 0; i < frames; i++) b.writeIntLE(Math.round(0.25 * 8388607 * Math.sin((2 * Math.PI * 440 * i) / RATE)), H + i * 3, 3);
  return b;
}
async function makeTake(session, take, ids, frames) {
  const dir = join(session, "takes", String(take).padStart(4, "0")), file = (i) => `track-${String(i).padStart(4, "0")}.wav`;
  await mkdir(dir, { recursive: true });
  const uuid = String(take).padStart(32, "0"), startMs = 1796256000000 + take * 60000;
  for (const i of ids) await writeFile(join(dir, file(i)), wav(frames, i, uuid, startMs));
  await writeFile(join(dir, "take.json"), JSON.stringify({
    format: 1, app: "tests/web/transport.mjs", take, uuid, start_ms: startMs,
    sample_rate: RATE, bit_depth: 24, tracks: ids.map((i) => ({ id: i, name: `Track ${i}`, channels: 1, file: file(i) })),
  }) + "\n");
  return dir;
}

// ---- the page

const f = await Firefox.start({ bin: process.env.FIREFOX || "firefox" });
let passed = 0, failed = 0;
async function step(name, fn) {
  try { await fn(); passed++; console.log(`ok    ${name}`); }
  catch (e) { failed++; console.log(`FAIL  ${name}\n      ${e.message.split("\n").join("\n      ")}`); await f.shot(join(shots, `transport-fail-${failed}.png`)).catch(() => {}); }
}
const ok = (v, what) => { if (!v) throw new Error(what); };
const near = (a, b, tol, what) => { if (!(Math.abs(a - b) <= tol)) throw new Error(`${what}: got ${a}, wanted ${b} ± ${tol}`); };
const tp = () => f.eval("breadmix.store.transport");
const call = (op, members = {}) => f.eval(`breadmix.client.call(${JSON.stringify(op)}, ${JSON.stringify(members)}).then(() => "ok", (e) => String(e.message))`);
const clock = () => f.eval(`document.getElementById("time").textContent`);
const state = (s, ms = 5000) => f.until(`breadmix.store.transport.state === "${s}"`, `the transport to be ${s}`, ms);
let id = 0;
const gain = () => f.eval(`breadmix.store.values.get("track:${id}:gain")`);
const frame = () => f.eval("breadmix.transport.frame");
// What track 1's fader does to the sound, dB, with the take frame it was measured at: the level after
// the fader against the level before it, 3 dB of which are the pan law.
const heard = () => f.eval(`new Promise((done) => {
  const m = breadmix.mixer, fr = m.frame;
  m.frame = function (x) { m.frame = fr; fr.call(m, x); done([(Math.max(x.levels[2], x.levels[3]) - x.levels[0]) / 100 + 3.01, x.frame]); };
})`);

console.log(`${f.info.browserName} ${f.info.browserVersion} against breadmixd on port ${port}, screenshots in ${shots}`);
try {
  await f.viewport(1600, 900);
  await f.open(`${url}/?test=1`);
  await f.until("window.breadmix?.client.link === 'synced' && breadmix.store.state !== null", "the page to connect", 10000).catch(async (e) => { console.log(await f.eval("[window.breadmix?.client.link, !!window.breadmix?.store.state, document.title]"), f.console); throw e; });

  await step("a session, four armed tracks", async () => {
    ok(await call("session.new", { name: "web transport" }) === "ok", "session.new");
    await f.until("breadmix.store.state?.tracks.length === 4 && document.querySelectorAll('.strip').length >= 5", "the strips");
    const ids = await f.eval("breadmix.store.state.tracks.map((t) => t.id)");
    id = ids[0];
    for (const i of ids) ok(await call("param", { t: "track", id: i, p: "arm", v: 1 }) === "ok", `arm ${i}`);
    ok(await f.eval(`document.getElementById("play").disabled`), "Play is offered with no take");
  });

  let length = 0, mix = 0;                                             // mix: where the user has track 1's fader
  await step("a session with two takes: the bar lists them, one is chosen", async () => {
    const session = join(root, "web transport"), ids = await f.eval("breadmix.store.state.tracks.map((t) => t.id)");
    ok(await call("session.close") === "ok", "session.close");
    const first = await makeTake(session, 1, ids, Math.round(3.6 * RATE));
    await makeTake(session, 2, ids, Math.round(1.2 * RATE));
    await writeFile(join(first, "automation.bmal"), automationLog(id));
    ok(await call("session.open", { dir: session }) === "ok", "session.open");
    await f.until("breadmix.store.takes.length === 2 && breadmix.store.state?.tracks.length === 4", "two takes in the list");
    const takes = await f.eval("breadmix.store.takes");
    ok(takes[0].length === Math.round(3.6 * RATE) && takes[1].pos === takes[0].length, JSON.stringify(takes));
    await f.eval(`(() => { const s = document.getElementById("take"); s.value = "1"; s.dispatchEvent(new Event("change")); })()`);
    await f.until("breadmix.store.transport.take === 1 && breadmix.store.transport.length > 0", "take 1 to be chosen");
    await f.until(`document.body.classList.contains("takemode")`, "the take's mix on the page");
    const t = await tp();
    length = t.length;
    ok(t.state === "stopped" && t.frame === 0 && t.take_start === 0 && length === takes[0].length, JSON.stringify(t));
    ok(!(await f.eval(`document.getElementById("play").disabled`)), "Play is not offered");
  });

  await step("Play: the clock and the line run, the take's fader is heard, the mixer's stays, the end stops it", async () => {
    await f.click("#modeLive");
    await f.until(`breadmix.store.transport.take === 0 && !document.body.classList.contains("takemode")`, "LIVE");
    await f.drag(`[data-map="track:${id}:gain"]`, 0, 40, { steps: 8 });
    await sleep(120);
    mix = await gain();
    ok(mix < -3 && mix > -30, `the drag left the fader at ${mix}`);
    ok(await f.eval(`document.getElementById("play").disabled`), "Play is offered in LIVE");
    await f.click("#modeTake");
    await f.until("breadmix.store.transport.take === 1", "the take from before");
    await f.click("#play");
    await state("playing");
    ok(await f.eval(`document.body.classList.contains("playing") && document.getElementById("rec").disabled`), "the bar does not show it");
    ok((await call("transport.record")) !== "ok", "a recording started during playback");
    ok(await f.eval(`document.getElementById("modeLive").disabled`) && (await call("take.select", { take: 0 })) !== "ok", "LIVE is offered while playing");
    await f.until(`breadmix.transport.frame > ${1.2 * RATE}`, "the position to run", 4000);
    const [db, at] = await heard();
    ok(db < -8, `the take's fader is heard at ${db} dB`);
    near(db, ramp(at / RATE), 1.5, `what is heard at frame ${at}`);
    near(await gain(), mix, 0.01, "the mixer's fader while the take plays");
    ok(await f.eval(`document.getElementById("seekFill").style.transform`) !== "scaleX(0.00000)", "the line");
    ok(await clock() !== "0:00:00.0", "the clock");
    await f.shot(join(shots, "transport-playing.png"));
    await state("stopped", 6000);
    near(await gain(), mix, 0.01, "the mixer's fader at the end of the take");
    await f.click("#modeLive");
    await f.until("breadmix.store.transport.take === 0", "LIVE");
    await sleep(200);
    near((await heard())[0], mix, 0.3, "what is heard in LIVE after the take");
    await f.click("#modeTake");
    await f.until("breadmix.store.transport.take === 1", "the take");
  });

  await step("a click on the line while stopped: the position moves and no fader does", async () => {
    const r = await f.eval(`(() => { const r = document.getElementById("seek").getBoundingClientRect(); return [r.x, r.y, r.width, r.height]; })()`);
    await f.click([Math.round(r[0] + r[2] * 0.4), Math.round(r[1] + r[3] / 2)]);
    await f.until(`breadmix.store.transport.frame > 0 && breadmix.store.transport.frame < ${length - 10}`, "the position to move");
    const t = await tp();
    ok(t.state === "stopped", t.state);
    near(t.frame, 0.4 * length, 0.01 * length, "frame");
    await sleep(150);
    near(await gain(), mix, 0.01, "the fader");
    ok((await clock()).startsWith("0:00:01"), `the clock shows ${await clock()}`);
  });

  await step("a typed position, Play from there, Stop keeps the place", async () => {
    await f.click("#time");
    await f.type("0:02");
    await f.key("Enter");
    await f.until(`breadmix.store.transport.frame === ${2 * RATE}`, "the position 0:02");
    await f.click("#play");
    await state("playing");
    await f.until(`breadmix.transport.frame > ${2.3 * RATE}`, "the position to run");
    await f.click("#stop");
    await state("stopped");
    await f.until(`breadmix.store.transport.frame !== ${2 * RATE}`, "the place where it stopped", 2000).catch(() => {});
    const t = await tp();
    ok(t.frame > 2.3 * RATE && t.frame < length, `stopped at ${t.frame}`);
    near(await gain(), mix, 0.01, "the fader where it stopped");
    await f.click("#toStart");
    await f.until("breadmix.store.transport.frame === 0", "the start");
    near(await gain(), mix, 0.01, "the fader at the start");
  });

  await step("a live fader moved from elsewhere during a play: LIVE has it at once, it is heard there after the stop", async () => {
    await f.click("#play");
    await state("playing");
    await f.until(`breadmix.transport.frame > ${0.7 * RATE}`, "the position to run", 4000);
    ok(await call("param", { t: "track", id, p: "gain", v: mix + 6 }) === "ok", "param");
    await f.eval("breadmix.client.call('state.get')");
    await sleep(120);
    const mine = await gain();
    ok(mine > mix + 3, `the move left it at ${mine}`);
    const [db, at] = await heard();
    near(db, ramp(at / RATE), 1.5, `what is heard at frame ${at}, after the move`);
    ok((await tp()).state === "playing", "no longer playing");
    near(await gain(), mine, 0.01, "the fader on the page");
    await f.click("#stop");
    await state("stopped");
    await sleep(200);
    near(await gain(), mine, 0.01, "the fader after Stop");
    await f.click("#modeLive");
    await f.until("breadmix.store.transport.take === 0", "LIVE");
    await sleep(200);
    near((await heard())[0], mine, 0.3, "what is heard after Stop");
  });

  await step("TAKE: the fader shows the take, an edit is heard in it and not live, and is kept", async () => {
    await f.click("#modeTake");
    await f.until("breadmix.store.transport.take === 1", "the take");
    const live = await gain(), shown = () => f.eval(`breadmix.store.value("track:${id}:gain")`), key = `track:${id}:gain`;
    ok(await call("transport.seek", { frame: 2 * RATE }) === "ok", "seek");
    await f.until(`document.body.classList.contains("takemode") && Math.abs(breadmix.store.value("${key}") - ${ramp(2)}) < 0.5`, "the take's fader at 2 s");
    await f.click("#toStart");
    await f.until(`breadmix.store.value("${key}") === 0`, "the take's fader at the start");
    await f.click("#play");
    await state("playing");
    await f.until(`breadmix.transport.frame > ${1.3 * RATE}`, "the position to run", 4000);
    const at = await frame();
    near(await shown(), ramp(at / RATE), 3, `the fader on the page at frame ${at}`);
    await f.drag(`[data-map="${key}"]`, 0, -25, { steps: 6 });
    await sleep(150);
    const mine = await shown();
    ok(await f.eval(`breadmix.store.edited.has("${key}")`), "not marked as changed");
    near((await heard())[0], mine, 0.4, "what is heard of the edit");
    near(await gain(), live, 0.01, "the live fader");
    await f.shot(join(shots, "transport-take-mode.png"));
    await state("stopped", 6000);
    await sleep(200);
    near(await shown(), mine, 0.01, "the edit after the take");
    await sleep(700);
    const file = JSON.parse(await readFile(join(root, "web transport", "takes", "0001", "mix.json"), "utf8"));
    ok(file.edits.length === 1 && file.edits[0].id === id && Math.abs(file.edits[0].v - mine) < 0.01, JSON.stringify(file));
    await f.click("#takeReset");
    await f.until(`breadmix.store.edited.size === 0 && breadmix.store.value("${key}") === 0`, "the recorded mix");
    await f.click("#modeLive");
    await f.until("breadmix.store.mode === 'live'", "LIVE");
    near(await shown(), live, 0.01, "the live fader on the page");
    await sleep(200);
    near((await heard())[0], live, 0.3, "what is heard in LIVE");
    await f.click("#modeTake");
    await f.until("breadmix.store.transport.take === 1", "the take");
  });

  await step("Space plays and stops; a seek beyond the end is the end", async () => {
    await f.click("#toStart");
    await f.until("breadmix.store.transport.frame === 0", "the start");
    await f.eval("document.activeElement?.blur()");
    await f.key("Space");
    await state("playing");
    await sleep(300);
    await f.key("Space");
    await state("stopped");
    ok(await call("transport.seek", { frame: length * 10 }) === "ok", "seek beyond the end");
    await f.until(`breadmix.store.transport.frame === ${length}`, "the end");
    ok(await call("transport.seek", { timeline: length + 100 }) === "ok", "seek on the timeline");
    await f.until("breadmix.store.transport.take === 2 && breadmix.store.transport.frame === 100", "take 2, frame 100");
    ok((await tp()).take_start === length, "take_start");
    await f.shot(join(shots, "transport-stopped.png"));
  });

  await step("Record and Stop in the bar, then Play what was recorded", async () => {
    await f.click("#rec");
    const began = await f.until(`breadmix.store.transport.state === "recording"`, "", 1500).then(() => true, () => false);
    if (!began) {
      const said = await f.eval(`[...document.querySelectorAll(".toast")].map((n) => n.textContent).join(" | ")`);
      ok(/not implemented/.test(said), `Record did not start: ${said}`);
      console.log("      (this daemon cannot record yet: its automation capture is a stub; Record and Stop were not driven)");
      return;
    }
    const a = await clock();
    ok(await f.eval(`document.getElementById("play").disabled`), "Play is offered while recording");
    ok((await call("transport.play")) !== "ok", "playback started during a recording");
    await sleep(1500);
    ok(a !== await clock(), `the clock stood still at ${a}`);
    await f.click("#stop");
    await state("stopped");
    await f.until("breadmix.store.takes.length === 3 && breadmix.store.transport.take === 3", "take 3");
    const t = await tp();
    ok(t.length > RATE && t.take_start === length + Math.round(1.2 * RATE), JSON.stringify(t));
    await f.click("#play");
    await state("playing");
    await f.until(`breadmix.transport.frame > ${0.3 * RATE}`, "the position to run");
    await state("stopped", 6000);
  });

  await step("the console is free of errors and warnings", async () => {
    const bad = f.console.filter((m) => m.level !== "info" && m.level !== "debug");
    ok(bad.length === 0, JSON.stringify(bad));
  });
  await step("the daemon is still there", async () => ok(daemonExit === null, `it exited (${daemonExit})`));
} finally {
  await f.stop();
  if (daemonExit === null) { daemon.kill("SIGTERM"); for (let i = 0; i < 60 && daemonExit === null; i++) await sleep(50); if (daemonExit === null) daemon.kill("SIGKILL"); }
  await rm(root, { recursive: true, force: true });
}
console.log(`${passed} passed, ${failed} failed`);
process.exit(failed ? 1 : 0);
