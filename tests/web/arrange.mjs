// The arrangement view in a real headless Firefox, on a real daemon (dummy sound card, real
// recorder, real server): build/tests/test_arrange_rig --serve.
//
//   node tests/web/arrange.mjs [directory for the screenshots]
//
// ARR_SESSION=<session directory>  measures frame times on that session instead of recording
//                                  a small one (make test-long does this with its 8 h take)
// ARR_RIG=<path>                   another build of the rig
// Exit status 0 only if every check passed and the console stayed free of errors and warnings.
import { spawn } from "node:child_process";
import { mkdir, mkdtemp, readFile, readdir, rm } from "node:fs/promises";
import { tmpdir } from "node:os";
import { dirname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";
import { Firefox } from "./bidi.mjs";

const here = dirname(fileURLToPath(import.meta.url)), top = join(here, "../.."), long = process.env.ARR_SESSION;
const shots = resolve(process.argv[2] || "/tmp/breadmix-shots");
await mkdir(shots, { recursive: true });
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const sessions = await mkdtemp(join(tmpdir(), "breadmix-arr-"));
let rig;
const start = (port, session) => new Promise((ok, no) => {
  rig = spawn(process.env.ARR_RIG || join(top, "build/tests/test_arrange_rig"), ["--serve", port, sessions, join(top, "web"), "16", ...(session ? [session] : [])], { stdio: ["ignore", "pipe", "inherit"] });
  let out = "";
  rig.stdout.on("data", (d) => { out += d; const m = /ready (\d+)/.exec(out); if (m) ok(m[1]); });
  rig.on("exit", (c) => no(new Error(`the rig ended (${c})`)));
});
const port = await start("0", long);
const f = await Firefox.start();
let passed = 0, failed = 0;
async function step(name, fn) {
  try { const note = await fn(); passed++; console.log(`ok    ${name}${note ? `: ${note}` : ""}`); }
  catch (e) { failed++; console.log(`FAIL  ${name}\n      ${e.message.split("\n").join("\n      ")}`); await f.shot(join(shots, `arrange-fail-${failed}.png`)).catch(() => {}); }
}
const is = (a, b, what = "") => { if (JSON.stringify(a) !== JSON.stringify(b)) throw new Error(`${what}: got ${JSON.stringify(a)}, wanted ${JSON.stringify(b)}`); };
const ok = (v, what) => { if (!v) throw new Error(what); };
const near = (a, b, tol, what) => ok(Math.abs(a - b) <= tol, `${what}: got ${a}, wanted ${b} +- ${tol}`);
const shot = (n) => f.shot(join(shots, `arrange-${n}.png`));
const arr = (expr) => f.eval(`(() => { const a = breadmix.arrange, w = a.win, s = a.store, t = breadmix.store.transport; return ${expr}; })()`);
const open = async (w = 1600, h = 900) => {
  await f.viewport(w, h);
  await f.open(`http://127.0.0.1:${port}/?test=1`);
  await f.until("window.breadmix?.client.link === 'synced' && breadmix.store.state !== null", "the page to connect");
};
const settled = (ms = 8000) => f.until("!breadmix.arrange.store.busy && !breadmix.arrange.dirty && !breadmix.arrange.store.loading", "the tiles to come", ms);
// a wheel turn with keys held; dx / dy in pixels
async function wheel([x, y], dx, dy, key, wait = 60) {
  const K = { ctrl: "", shift: "", alt: "" }[key];
  const scroll = { type: "wheel", id: "w", actions: [{ type: "pause" }, { type: "scroll", x: Math.round(x), y: Math.round(y), deltaX: dx, deltaY: dy }, { type: "pause" }] };
  const keys = K && { type: "key", id: "k", actions: [{ type: "keyDown", value: K }, { type: "pause" }, { type: "keyUp", value: K }] };
  await f.cmd("input.performActions", { context: f.ctx, actions: keys ? [keys, scroll] : [scroll] });
  if (wait > 0) await sleep(wait);
}
const view = () => f.eval(`(() => { const r = document.getElementById("arrView").getBoundingClientRect(); return [r.x, r.y, r.width, r.height]; })()`);
// what is painted in row n (a track's own lane, or its automation lane l): per pixel column
// [top, bottom] of the pixels of `color` relative to the lane, or null
const painted = (n, lane, color) => f.eval(`(() => {
  const a = breadmix.arrange, r = a.raster, row = a.rows[${n}], l = ${lane === null ? "null" : `row.lanes[${lane}]`};
  const y0 = Math.round((l ? l.y : row.y) - a.y), h = l ? 42 : row.h, want = a.c.${color}, out = [];
  for (let x = 0; x < r.w; x++) {
    let t = -1, b = -1;
    for (let y = Math.max(0, y0 + (l ? 0 : 15)); y < Math.min(r.h, y0 + h - 1); y++) if (r.px[y * r.w + x] === want) { if (t < 0) t = y - y0; b = y - y0; }
    out.push(t < 0 ? null : [t, b]);
  }
  return out;
})()`);

// Pans and zooms for a while and looks at the time between frames and the time to draw one.
async function measure(name, body, frames = 240) {
  const r = await f.eval(`new Promise((done) => {
    const a = breadmix.arrange, w = a.win, gaps = [], draws = [], total = a.total(), start = performance.now();
    let last = 0, i = 0;
    const draw = a.draw.bind(a);
    a.draw = (now) => { const t = performance.now(); draw(now); draws.push(performance.now() - t); };
    const go = (now) => {
      if (last) gaps.push(now - last);
      last = now;
      if (++i > ${frames}) { delete a.draw; const q = (v, p) => v.slice().sort((x, y) => x - y)[Math.floor(v.length * p)] ?? 0; done({ fps: 1000 * gaps.length / gaps.reduce((s, x) => s + x, 0), gap95: q(gaps, 0.95), gapMax: Math.max(...gaps), draw50: q(draws, 0.5), draw95: q(draws, 0.95), drawMax: Math.max(...draws), rows: a.rows.length, lanes: a.rows.reduce((n, r) => n + r.lanes.length, 0), seen: a.rows.filter((r) => r.y < a.y + a.raster.h).length, cacheMB: a.store.bytes / 1e6, requests: a.store.requests }); return; }
      ${body}
      a.moved();
      requestAnimationFrame(go);
    };
    requestAnimationFrame(go);
  })`);
  const n = (x, d = 1) => x.toFixed(d);
  console.log(`      ${name}: ${n(r.fps)} fps, frame gap p95 ${n(r.gap95)} ms, max ${n(r.gapMax)} ms; drawing: median ${n(r.draw50)} ms, p95 ${n(r.draw95)} ms, max ${n(r.drawMax)} ms; ${r.rows} strips, ${r.lanes} automation lanes; tile cache ${n(r.cacheMB)} MB, ${r.requests} requests so far`);
  return r;
}
const SCROLL = "w.t0 += w.span * 0.004 * (i % 120 < 60 ? 1 : -1); w.limit(total);";
const ZOOM = "w.zoom(w.w * 0.4, i % 120 < 60 ? 0.93 : 1 / 0.93, total);";

console.log(`${f.info.browserName} ${f.info.browserVersion}, daemon on port ${port}, screenshots in ${shots}`);
try {
  if (long) {
    await open();
    await f.eval("localStorage.clear()");
    await open();
    await step("the long session: time to the first whole picture", async () => {
      const t0 = Date.now();
      await f.click("#modeTake");
      await f.until("!document.getElementById('viewArrange').disabled", "the take");
      await f.click("#viewArrange");
      await settled(600000);
      const ms = Date.now() - t0;
      await shot("long-full");
      const seen = await arr("s.layout.takes.map((t) => [t.take, t.length / t.rate, t.tracks.length, t.auto, t.lanes.length])");
      return `${ms} ms (layout ${JSON.stringify(seen)})`;
    });
    await step("the long session: every lane unfolded, scrolling, zooming", async () => {
      await f.eval("breadmix.arrange.allLanes(true)");
      await f.until("breadmix.arrange.store.layout.takes.every((t) => t.auto === 'ready')", "the automation's index", 60000);
      await settled(60000);
      await shot("long-lanes");
      const a = await measure("scroll, whole session in sight", SCROLL);
      await f.eval("breadmix.arrange.win.zoom(500, 0.002, breadmix.arrange.total())");
      await settled(60000);
      const b = await measure("scroll, a minute or so in sight", SCROLL);
      await f.eval("breadmix.arrange.fit()");
      await settled(60000);
      const c = await measure("zoom in and out", ZOOM);
      await f.eval("(breadmix.arrange.win.zoom(500, 1e-6, breadmix.arrange.total()), breadmix.arrange.moved(), 1)");
      await settled(60000);
      await shot("long-deep");
      const d = await measure("scroll, milliseconds in sight", SCROLL);
      // a large window, lanes as low as they go: nearly everything is in sight at once
      await f.viewport(2560, 1440);
      await f.eval("(breadmix.arrange.setLaneDefault(28), breadmix.arrange.fit(), 1)");
      await settled(60000);
      await shot("long-large");
      const e = await measure("2560 x 1440, lowest lanes: scroll", SCROLL), g = await measure("2560 x 1440, lowest lanes: zoom", ZOOM);
      for (const r of [a, b, c, d, e, g]) ok(r.fps > 40, `${r.fps} frames a second`);
      const status = await readFile(`/proc/${rig.pid}/status`, "utf8").catch(() => "");
      const mb = (k) => Math.round(Number(new RegExp(`${k}:\\s+(\\d+)`).exec(status)?.[1] ?? 0) / 1024);
      return `the whole daemon's memory: ${mb("VmRSS")} MB, at most ${mb("VmHWM")} MB`;
    });
  } else {
    await open();
    await f.eval("localStorage.clear()");
    await open();
    await f.eval("breadmix.run('session.new', { name: 'arr' }, 'x')");
    // LIVE has no arrangement: a short take for what comes before the real ones, deleted again
    await f.click("#rec");
    await f.until("breadmix.store.transport.state === 'recording'", "the recording");
    await sleep(500);
    await f.click("#stop");
    await f.until("breadmix.store.transport.state === 'stopped' && breadmix.store.transport.take === 1", "a take");
    await step("switching: a button, Tab and V; Tab in a field stays Tab", async () => {
      ok(await f.eval("!document.getElementById('mixer').hidden && document.getElementById('arrange').hidden"), "starts in the mixer");
      await f.click("#viewArrange");
      ok(await f.eval("document.getElementById('mixer').hidden && !document.getElementById('arrange').hidden"), "the button");
      await f.eval("document.activeElement.blur()");
      await f.key("v"); ok(await f.eval("!document.getElementById('mixer').hidden"), "V back");
      await f.key("v"); ok(await f.eval("document.getElementById('mixer').hidden"), "V forth");
      await f.key("\uE004"); ok(await f.eval("!document.getElementById('mixer').hidden && document.getElementById('arrange').hidden"), "Tab back");
      ok(await f.eval("document.activeElement === document.body"), "Tab does not move the focus");
      await f.key("\uE004"); ok(await f.eval("document.getElementById('mixer').hidden && !document.getElementById('arrange').hidden"), "Tab forth");
      await f.eval("document.querySelector('#tracks .strip .mb.solo').focus()");
      await f.key("\uE004"); ok(await f.eval("!document.getElementById('mixer').hidden"), "Tab on a button of the mixer");
      await f.key("\uE004"); ok(await f.eval("document.getElementById('mixer').hidden"), "and back");
      await f.eval("document.activeElement.blur()");
      is(await f.eval(`(() => { const i = document.createElement("input"), j = document.createElement("input"); document.body.append(i, j); i.focus(); return true; })()`), true);
      await f.key("v"); ok(await f.eval("document.getElementById('mixer').hidden"), "no switching while typing");
      await f.key("\uE004"); ok(await f.eval("document.getElementById('mixer').hidden && document.activeElement === document.body.lastElementChild"), "Tab in a field goes to the next control");
      await f.eval("(document.body.lastElementChild.remove(), document.body.lastElementChild.remove(), 1)");
    });
    await step("lanes: the strips of the mixer, in its order", async () => {
      const a = await arr("a.order.map((h) => h.name.textContent)"), m = await f.eval(`[...document.querySelectorAll(".strip .sname")].map((n) => n.textContent)`);
      is(a, m, "strips");
      is(a.length, 19, "16 tracks, 2 buses, the master");
      const lined = await f.eval(`(() => { const a = breadmix.arrange, top = document.getElementById("arrScroll").getBoundingClientRect().top; return a.rows.every((r) => Math.abs(r.head.root.getBoundingClientRect().top - top + a.y - r.y) < 0.6); })()`);
      ok(lined, "headers beside their lanes");
      is(await f.eval("[document.documentElement.scrollHeight, document.documentElement.scrollWidth]"), [900, 1600], "the page does not scroll");
    });
    await step("the same controls in both views", async () => {
      const id = await arr("a.order[0].id");
      for (const p of ["mute", "solo"]) {
        const before = await f.eval(`breadmix.store.value("track:${id}:${p}")`);
        await f.eval(`document.querySelector("#arrange .ahead .mb.${p === "mute" ? "off" : p}").click()`);
        await sleep(80);
        is(await f.eval(`document.querySelector("#tracks .strip .mb.${p === "mute" ? "off" : p}").classList.contains("on")`), !before, `${p} shown in the mixer`);
        await f.eval(`document.querySelector("#tracks .strip .mb.${p === "mute" ? "off" : p}").click()`);
        await sleep(80);
        is(await f.eval(`document.querySelector("#arrange .ahead .mb.${p === "mute" ? "off" : p}").classList.contains("on")`), !!before, `${p} back, shown here`);
      }
      is(await f.eval(`document.querySelectorAll("#arrange .ahead .seg, #tracks .strip .seg").length`), 0, "no source switch");
      await f.eval("breadmix.run('take.delete', { take: 1 }, 'x')");
      await f.until("breadmix.store.transport.take === 0 && document.getElementById('viewArrange').disabled && document.getElementById('arrange').hidden", "LIVE, when the last take is gone");
      await f.eval("document.activeElement?.blur()");
      await f.key("\uE004"); ok(await f.eval("document.getElementById('arrange').hidden && document.activeElement === document.body"), "Tab does nothing in LIVE");
    });
    const endGain = -30; // distinct from both the ride and the initial 0 dB
    await step("recording: clips and automation grow while it runs", async () => {
      await f.eval("breadmix.arrange.allLanes(true)");
      await f.eval("breadmix.arrange.setFollow(true)");
      await f.click("#rec");
      await f.until("breadmix.store.transport.state === 'recording'", "the recording to start");
      await f.key("\uE004"); ok(await f.eval("document.getElementById('mixer').hidden && !document.getElementById('arrange').hidden"), "Tab while recording: the arrangement");
      await f.key("\uE004"); ok(await f.eval("!document.getElementById('mixer').hidden && document.getElementById('arrange').hidden"), "Tab while recording: the mixer");
      await f.click("#viewArrange");
      ok(await f.eval("document.getElementById('arrExport').disabled"), "cannot export while recording");
      // a fader ride, as if by hand: 0 .. -20 dB and back
      await f.eval(`(() => { let i = 0; const id = breadmix.arrange.order[0].id; window.ride = setInterval(() => { i++; breadmix.client.set("track:" + id + ":gain", -10 + 10 * Math.sin(i / 12)); }, 25); return 1; })()`);
      const count = async () => { const w = await painted(0, null, "wave"), e = await painted(0, 0, "env"); return [w.filter(Boolean).length, e.filter(Boolean).length]; };
      await f.until("breadmix.arrange.store.layout.takes.some((t) => t.live)", "the live take in the layout");
      await sleep(1200);
      const a = await count();
      await shot("recording-early");
      await sleep(2000);
      const b = await count();
      // shown for the first time when it has some seconds already
      ok(await arr("(a.placed = null, a.transport(), w.span) > 50"), "a page for a take that has just begun");
      ok(a[0] > 0 && b[0] > a[0] + 20, `waveform columns ${a[0]} -> ${b[0]}`);
      ok(a[1] > 0 && b[1] > a[1] + 20, `automation columns ${a[1]} -> ${b[1]}`);
      const late = await arr("({ shown: s.take(t.recording_take).tracks[0].frames, at: breadmix.transport.frame })");
      await shot("recording");
      await measure("while recording", "", 45);
      await f.eval(`(clearInterval(window.ride), breadmix.client.set("track:" + breadmix.arrange.order[0].id + ":gain", ${endGain}))`);
      await sleep(400);
      await f.click("#stop");
      await f.until("breadmix.store.transport.state === 'stopped'", "the stop");
      await f.until("breadmix.arrange.store.layout.takes.length === 1 && breadmix.arrange.store.layout.takes[0].tracks.every((t) => t.peaks === 'ready')", "the finished caches", 10000);
      return `waveform ${a[0]} -> ${b[0]} columns, automation ${a[1]} -> ${b[1]}, take at ${(late.at / 48000).toFixed(1)} s`;
    });
    await step("the waveform is the recorded signal", async () => {
      await f.click("#arrFit");
      await settled();
      const w = await painted(1, null, "wave"), inside = w.slice(20, (await arr("w.x(a.length)")) | 0).slice(0, -5);
      ok(inside.every(Boolean), "a column in every pixel of the clip");
      // the dummy card's sine peaks at half of full scale: half of the lane's half
      const rowH = await arr("a.rows[1].h"), y0 = 1 + 13, y1 = rowH - 2, mid = (y0 + y1) / 2, half = (y1 - y0) / 2;
      near(inside[50][0], mid - half / 2, 2.5, "top of the band");
      near(inside[50][1], mid + half / 2, 2.5, "bottom of the band");
      const right = await painted(1, null, "wave");
      ok(right.slice(Math.ceil(await arr("w.x(a.length)")) + 2).every((x) => x === null), "nothing after the end");
      await shot("fit");
    });
    await step("a stereo track shows both channels", async () => {
      const w = await painted(2, null, "wave"), h = await arr("a.rows[2].h"), col = w[200];
      ok(col && col[0] < h * 0.45 && col[1] > h * 0.65, `${col} of ${h}`);
    });
    await step("the envelope is what the fader did", async () => {
      // the last value is held to the end of the take: its height is the fader's own taper
      // After stop the control can show the take at the playhead, not the end of the ride.
      const e = await painted(0, 0, "env"), x = (await arr("w.x(a.length)")) | 0, col = e[x - 3];
      ok(col, "drawn to the end");
      const want = 1 + (1 - ((endGain + 60) / 72) ** 2) * (42 - 2 - 2);
      near(col[0], want, 2, `the height of ${endGain} dB`);
      ok(new Set(e.filter(Boolean).map((q) => q[0])).size > 6, "a ride, not a line");
    });
    await step("zoom at the pointer, down to milliseconds, and back", async () => {
      const [x, y, w] = await view(), px = x + w * 0.37;
      const under = () => arr(`w.frame(${w * 0.37})`);
      const start = await under();
      for (let i = 0; i < 34; i++) await wheel([px, y + 80], 0, -240, "ctrl", 0);
      await sleep(60);
      const span = await arr("w.span / s.layout.rate");
      ok(span < 0.01, `${span} s in sight`);
      near(await under(), start, 800, "the frame under the pointer");
      await settled();
      const wave = await painted(1, null, "wave");
      ok(wave.filter(Boolean).length > wave.length * 0.9, "a line from sample to sample");
      ok(wave.every((c) => !c || c[1] - c[0] < 30), "and not a band");
      await shot("milliseconds");
      for (let i = 0; i < 40; i++) await wheel([px, y + 80], 0, 240, "ctrl", 0);
      await sleep(60);
      ok(await arr("w.t0 === 0 && w.span >= a.length"), "all the way out");
      return `${(span * 1000).toFixed(2)} ms across the screen`;
    });
    await step("scrolling, lane height, dragging, the map", async () => {
      const [x, y] = await view();
      await f.eval("(breadmix.arrange.win.zoom(0, 0.2, breadmix.arrange.total()), breadmix.arrange.moved(), 1)");
      await wheel([x + 300, y + 100], 0, 300, "shift");
      const t1 = await arr("w.t0");
      ok(t1 > 0, "Shift + wheel goes along the timeline");
      await wheel([x + 300, y + 100], 0, 200);
      ok(await arr("a.y") > 100, "the wheel goes down");
      const heads = await f.eval(`(() => { const a = breadmix.arrange, top = document.getElementById("arrScroll").getBoundingClientRect().top; return a.rows.map((r) => Math.abs(r.head.root.getBoundingClientRect().top - top + a.y - r.y)).reduce((m, v) => Math.max(m, v), 0); })()`);
      ok(heads < 0.6, `headers stay beside their lanes: ${heads}`);
      await f.cmd("input.performActions", { context: f.ctx, actions: [{ type: "pointer", id: "mouse", parameters: { pointerType: "mouse" }, actions: [{ type: "pointerMove", x: Math.round(x + 600), y: Math.round(y + 200) }, { type: "pointerDown", button: 1 }, { type: "pointerMove", x: Math.round(x + 450), y: Math.round(y + 200), duration: 80 }, { type: "pointerUp", button: 1 }] }] });
      ok(await arr("w.t0") > t1, "dragging with the middle button");
      const h = await arr("a.rows[0].h");
      await f.eval("breadmix.arrange.scrollY(-1e6)");
      const g = await f.eval(`(() => { const r = document.querySelector("#arrange .agrip").getBoundingClientRect(); return [Math.round(r.x + 60), Math.round(r.y + 3)]; })()`);
      await f.drag(g, 0, 40);
      near(await arr("a.rows[0].h"), h + 40, 1.5, "the grip");
      await wheel([x + 300, y + 100], 0, -120, "alt");
      ok(await arr("a.rows[0].h === a.rows[5].h"), "Alt + wheel: all lanes");
      const r = await f.eval(`(() => { const b = document.getElementById("arrOver").getBoundingClientRect(); return [b.x, b.y + b.height / 2, b.width]; })()`);
      await f.click([Math.round(r[0] + r[2] * 0.1), Math.round(r[1])]);
      ok(await arr("w.t0") < t1, "the map at the bottom");
    });
    await step("the ruler moves the transport; playing moves the playhead", async () => {
      await f.eval("breadmix.arrange.fit()");
      await f.eval("breadmix.arrange.setFollow(true)");
      await settled();
      const want = await arr("Math.round(a.length * 0.5)"), rx = await arr("w.x(a.length * 0.5)"), [x] = await view();
      const ry = await f.eval(`document.getElementById("arrRuler").getBoundingClientRect().y`);
      await f.click([Math.round(x + rx), Math.round(ry + 12)]);
      await f.until(`Math.abs(breadmix.store.transport.frame - ${want}) < ${await arr("w.fpp * 1.5")}`, "the seek");
      await sleep(100);
      const at = await f.eval(`document.getElementById("arrLine").getBoundingClientRect().x`);
      near(at, x + rx, 1.6, "the playhead");
      // zoomed in, the picture follows
      await f.eval("(breadmix.arrange.win.zoom(breadmix.arrange.win.x(breadmix.arrange.playhead().frame), 0.1, breadmix.arrange.total()), breadmix.arrange.moved(), 1)");
      const t0 = await arr("w.t0");
      await f.click("#play");
      await sleep(1600);
      const moved = await arr("({ x: w.x(a.playhead().frame), t0: w.t0, w: w.w })");
      ok(moved.x > 0 && moved.x < moved.w, `the playhead stays in sight (${moved.x} of ${moved.w})`);
      ok(moved.t0 > t0, "the page was turned");
      await f.click("#stop");
      await f.until("breadmix.store.transport.state === 'stopped'", "the stop");
    });
    // where a track's lane is: [x of a take frame, y of the middle of the clip] on the screen
    const spot = async (row, frame) => { const [x, y] = await view(), [px, py] = await arr(`[w.x(${frame}), a.rows[${row}].y - a.y + a.rows[${row}].h / 2 + 6]`); return [Math.round(x + px), Math.round(y + py)]; };
    const cuts = (row) => arr(`a.take.tracks.find((t) => t.id === a.rows[${row}].head.id).cuts`);
    const sel = () => arr("({ from: Math.round(a.sel.from), to: Math.round(a.sel.to), rows: a.sel.ids().map((id) => a.rows.findIndex((r) => r.head.kind === 'track' && r.head.id === id)) })");
    const mod = async (key, ...then) => f.cmd("input.performActions", { context: f.ctx, actions: [{ type: "key", id: "k", actions: [...key.map((k) => ({ type: "keyDown", value: k })), ...then.flatMap((k) => [{ type: "keyDown", value: k }, { type: "keyUp", value: k }]), ...key.map((k) => ({ type: "keyUp", value: k }))] }] });
    const CTRL = "\uE009", SHIFT = "\uE008";
    await step("Export Audio follows the arrangement selection and reports export results", async () => {
      const close = async () => {
        await f.key("Escape");
        await f.until("!document.getElementById('exportAudio') && document.activeElement.id === 'arrExport'", "the modal to close and return focus");
      };
      const openExport = () => f.click("#arrExport");
      const choices = () => f.eval(`['exportFormat', 'exportRange', 'exportOutput'].map((id) => {
        const s = document.getElementById(id); return [s.value, [...s.options].map((o) => [o.textContent, o.disabled])];
      })`);
      await arr("(a.allLanes(false), a.scrollY(-1e6), a.fit(), a.sel.clear(), 1)");
      await settled();
      await f.until("!document.getElementById('arrExport').disabled", "a finished take to export");
      try {
        await f.eval(`(() => {
          const app = breadmix, get = app.fetch, call = app.client.call;
          window.restoreExport = () => { app.fetch = get; app.client.call = call; };
          window.exportBackend = { renderer: { available: false }, formats: { mp3: { available: true, encoder: 'test encoder' } }, exports: [] };
          app.fetch = (path, init) => path === '/api/exports' ? Promise.resolve(Response.json(window.exportBackend)) : (get ?? fetch)(path, init);
          app.client.call = (op, members) => {
            if (op !== 'export.start') return call.call(app.client, op, members);
            const id = window.exportCalls = (window.exportCalls ?? 0) + 1;
            window.exportOptions = members;
            window.exportBackend.exports = [{ id, state: 'queued' }];
            return Promise.resolve({ id });
          };
          window.exportTick = (data) => {
            window.exportBackend.exports = [{ id: window.exportCalls, ...data }];
            app.client.sock.onmessage({ data: JSON.stringify({ op: 'exports', exports: window.exportBackend.exports }) });
          };
        })()`);
        await f.eval("document.getElementById('take').focus()");
        await f.key("\uE004");
        is(await f.eval("document.activeElement.id"), "arrExport", "Tab from the take picker");
        // Headless Firefox under WebDriver BiDi fires keydown/keypress on a focused button but no
        // click (no button on the page activates that way there), so the button is clicked.
        await openExport();
        is(await f.eval(`(() => {
          const d = document.getElementById('exportAudio');
          return [d.open, document.getElementById(d.getAttribute('aria-labelledby')).textContent, document.activeElement.id];
        })()`), [true, "Export Audio", "exportFormat"], "named modal and first field focused");
        await f.until("document.querySelector('#exportAudio').textContent.includes('Audio rendering is not available')", "renderer unavailable");
        is(await choices(), [
          ["wav", [["WAV", false], ["MP3", false]]],
          ["entire", [["Entire take", false], ["Selected time range", true]]],
          ["master", [["Master only", false], ["All stems", false], ["Selected track only", true]]],
        ], "defaults without a selection");
        ok(await f.eval("document.querySelector('#exportAudio button[type=submit]').disabled"), "no export without a renderer");
        await f.key("\uE004");
        is(await f.eval("document.activeElement.id"), "exportRange", "Tab stays in the dialog");
        await close();

        const len = await arr("a.length"), p = await spot(1, len * 0.2), q = await spot(1, len * 0.55);
        await f.drag(p, q[0] - p[0], 0);
        is((await sel()).rows, [1], "one actual lane selected");
        const expected = await arr(`({ take: a.take.take, format: 'mp3', what: 'track', track: a.rows[1].head.id,
          from: Math.floor(a.sel.from / a.take.scale), to: Math.ceil(a.sel.to / a.take.scale) })`);
        await f.eval(`window.exportBackend.renderer = { available: true }`);
        await openExport();
        await f.until("!document.querySelector('#exportAudio button[type=submit]').disabled && document.getElementById('exportFormatHint').textContent.includes('test encoder')", "renderer and encoder available");
        const one = await choices();
        is(one[1][0], "selection", "partial selection becomes the default range");
        is(one[2][1][2], ["Selected track only", false], "one selected track is available");
        ok(await f.eval("document.getElementById('exportTrackHint').textContent.includes(breadmix.arrange.rows[1].head.model.name)"), "the track is named");
        await f.eval("(document.getElementById('exportFormat').value = 'mp3', document.getElementById('exportOutput').value = 'track')");
        const submit = "#exportAudio button[type=submit]";
        await f.click(submit);
        is(await f.eval("window.exportOptions"), expected, "actual take frames and selected track sent to the adapter");
        await f.until("document.querySelector('#exportAudio').textContent.includes('Export queued')", "queued status from the GET snapshot");
        await f.eval("window.exportTick({ state: 'running', progress: 0.42 })");
        ok(await f.eval(`document.querySelector('${submit}').disabled && document.querySelector('#exportAudio').textContent.includes('42%')`), "progress from the WebSocket tick");
        await close();
        await openExport();
        ok(await f.eval("document.querySelector('#exportAudio').textContent.includes('Exporting audio')"), "the same export is still running");
        await f.eval("window.exportTick({ state: 'failed', error: 'not enough disk space' })");
        await f.until("document.querySelector('#exportAudio [role=alert]').textContent.includes('not enough disk space')", "the error in the dialog");
        await f.click(submit);
        is(await f.eval("window.exportCalls"), 2, "retry after an error");
        await f.eval("window.exportTick({ state: 'done', files: [{ name: 'track.mp3', url: '/example/track.mp3' }] })");
        await f.until("document.querySelector('#exportAudio a[download]')", "the file link");
        is(await f.eval(`(() => { const a = document.querySelector('#exportAudio a'); return [a.textContent, a.download, new URL(a.href).pathname]; })()`),
          ["Download track.mp3", "track.mp3", "/example/track.mp3"], "download without leaving the page");
        await close();

        const r = await spot(2, len * 0.55);
        await f.drag(p, r[0] - p[0], r[1] - p[1]);
        is((await sel()).rows, [1, 2], "two lanes selected");
        await openExport();
        const multi = await choices();
        is(multi[1][0], "selection", "multi-track selection still has a time range");
        is(multi[2][1].slice(1), [["All stems", false], ["Selected track only", true]], "no arbitrary track picked");
        await arr("(a.sel.clear(), 1)");
        ok(await f.eval(`document.querySelector('${submit}').disabled && document.querySelector('#exportAudio').textContent.includes('selection changed')`), "a vanished range cannot be exported");
        await close();

        await openExport();
        await f.until(`!document.querySelector('${submit}').disabled`, "export available");
        await f.eval("document.getElementById('exportOutput').value = 'stems'");
        await f.click(submit);
        is(await f.eval("window.exportOptions"), { take: expected.take, format: "wav", what: "stems" }, "entire take omits bounds and track");
        await f.eval("window.exportTick({ state: 'done', files: [{ url: 'https://elsewhere.invalid/result.wav' }] })");
        await f.until("document.querySelector('#exportAudio [role=alert]').textContent.includes('invalid download link')", "external download refused");
        ok(await f.eval("!document.querySelector('#exportAudio a[download]')"), "no external link");
        await close();
      } finally {
        await arr("(window.restoreExport?.(), a.exportAudio.dialog.close(), a.sel.clear(), 1)");
      }
    });
    await step("a range is dragged over tracks and deleted; undo and redo", async () => {
      await f.eval("(breadmix.arrange.allLanes(false), breadmix.arrange.scrollY(-1e6), breadmix.arrange.fit(), 1)");
      await settled();
      const len = await arr("a.length"), a = Math.round(len * 0.3), b = Math.round(len * 0.6), p = await spot(1, a), q = await spot(3, b);
      await f.drag(p, q[0] - p[0], q[1] - p[1]);
      const s = await sel(), fpp = await arr("w.fpp");
      is(s.rows, [1, 2, 3], "tracks");
      near(s.from, a, fpp * 1.5, "from"); near(s.to, b, fpp * 1.5, "to");
      is(await f.eval("document.querySelectorAll('#arrSel i').length"), 3, "shown");
      await sleep(80);
      const box = await f.eval("(() => { const r = document.querySelector('#arrSel i').getBoundingClientRect(); return [r.left, r.right]; })()");
      near(box[0], p[0], 2, "the box's left edge"); near(box[1], q[0], 2, "its right edge");
      await shot("selected");
      await f.key("Delete");
      await f.until("breadmix.arrange.take.undo === 1", "the deletion");
      await settled();
      const w = await painted(1, null, "wave"), xa = await arr(`w.x(${a})`), xb = await arr(`w.x(${b})`);
      ok(w.slice(Math.ceil(xa) + 2, Math.floor(xb) - 2).every((c) => c === null), "the gap is empty");
      ok(w[Math.floor(xa) - 4] && w[Math.ceil(xb) + 4], "what is beside it is still there");
      ok((await painted(0, null, "wave"))[Math.round((xa + xb) / 2)], "the track above is whole");
      is((await cuts(1)).length, 1); is((await cuts(4)).length, 0);
      await f.eval("(breadmix.arrange.sel.clear(), 1)");
      await sleep(60);
      await shot("deleted");
      // Use the mixer's normal client path and value: here the fader belongs
      // to the selected take, not to the live mix.
      const masterGain = 'breadmix.store.value("master:0:gain")';
      const gain = await f.eval(masterGain), edited = gain === -7 ? -8 : -7;
      await f.eval(`(breadmix.client.set("master:0:gain", ${edited}), breadmix.client.flushParams(), true)`);
      await f.until(`${masterGain} === ${edited} && !document.getElementById('sUndo').disabled`);
      await mod([CTRL], "z");
      await f.until(`${masterGain} === ${gain} && !document.getElementById('sUndo').disabled`, "Arrange undid the newer mixer edit first");
      is((await cuts(1)).length, 1, "the earlier cut is still applied");
      await mod([CTRL], "z");
      await f.until("breadmix.arrange.take.tracks.every(t => !t.cuts.length) && !document.getElementById('sRedo').disabled", "Ctrl + Z");
      is(await cuts(1), []);
      await mod([CTRL, SHIFT], "Z");
      await f.until("breadmix.arrange.take.undo === 1", "Ctrl + Shift + Z");
      ok(await f.eval("!document.getElementById('sRedo').disabled && !document.getElementById('sUndo').disabled"), "the newer mixer edit is still available to redo");
    });
    await step("a click takes the clip, Shift extends, a header takes the track, Esc lets go", async () => {
      const len = await arr("a.length"), [[from, to]] = await cuts(1);
      await f.click(await spot(1, len * 0.1));
      is(await sel(), { from: 0, to: from, rows: [1] }, "the clip before the gap");
      await f.click(await spot(1, len * 0.8));
      is(await sel(), { from: to, to: len, rows: [1] }, "the one behind it");
      const p3 = await spot(3, len * 0.1);
      await f.cmd("input.performActions", { context: f.ctx, actions: [
        { type: "key", id: "k", actions: [{ type: "keyDown", value: SHIFT }, { type: "pause" }, { type: "pause" }, { type: "pause" }, { type: "keyUp", value: SHIFT }] },
        { type: "pointer", id: "mouse", parameters: { pointerType: "mouse" }, actions: [{ type: "pause" }, { type: "pointerMove", x: p3[0], y: p3[1] }, { type: "pointerDown", button: 0 }, { type: "pointerUp", button: 0 }, { type: "pause" }] }] });
      is(await sel(), { from: 0, to: len, rows: [1, 2, 3] }, "Shift + click: up to there");
      await f.click(await spot(1, len * 0.45));
      is((await sel()).rows, [], "a click into the gap");
      const head = (n) => f.eval(`(() => { const r = breadmix.arrange.rows[${n}].head.name.getBoundingClientRect(); return [Math.round(r.x + 8), Math.round(r.y + r.height / 2)]; })()`);
      await f.click(await head(4));
      is(await sel(), { from: 0, to: len, rows: [4] }, "the header");
      ok(await arr("a.rows[4].head.root.classList.contains('sel')"), "the header shows it");
      await f.key("Delete");
      await f.until("breadmix.arrange.take.undo === 2", "the whole track");
      is(await cuts(4), [[0, len]]);
      await settled();
      ok((await painted(4, null, "wave")).every((c) => c === null), "no clip any more");
      await f.click(await head(2));
      await mod([CTRL], "a");
      is((await sel()).rows.length, 16, "Ctrl + A");
      await f.key("Escape");
      is((await sel()).rows, [], "Esc");
      await f.click(await spot(3, len * 0.1), { button: 2 });
      await f.until("document.querySelector('.popover.menu')", "the right button's menu");
      is((await sel()).rows, [3], "it selects what is under it");
      await f.eval("[...document.querySelectorAll('.popover .mitem')].find((b) => b.textContent === 'Delete').click()");
      await f.until("breadmix.arrange.take.undo === 3", "Delete in the menu");
      for (let i = 2; i >= 0; i--) {
        await f.until("!document.getElementById('sUndo').disabled", "global Undo ready");
        await f.click("#sUndo");
        await f.until(`breadmix.arrange.take.undo === ${i}`, "UNDO");
      }
    });
    await step("the loop brace: drawn, switched, changed, Ctrl + L; a play goes round it", async () => {
      await f.eval("(breadmix.arrange.sel.clear(), breadmix.arrange.fit(), 1)");
      await settled();
      const len = await arr("a.length"), fpp = await arr("w.fpp"), [x] = await view();
      const ry = Math.round(await f.eval(`document.getElementById("arrRuler").getBoundingClientRect().y`) + 4);
      const at = async (fr) => Math.round(x + await arr(`w.x(${fr})`));
      const loop = () => arr("[t.loop, t.loop_start, t.loop_end]");
      is(await loop(), [false, 0, 0], "none to begin with");
      // drawn in the strip at the top of the ruler: on at once
      const a = await at(len * 0.3), b = await at(len * 0.5);
      await f.drag([a, ry], b - a, 0);
      await f.until("breadmix.store.transport.loop === true", "the loop");
      near(await arr("t.loop_start"), len * 0.3, fpp * 1.5, "its start");
      near(await arr("t.loop_end"), len * 0.5, fpp * 1.5, "its end");
      ok(await arr("document.getElementById('arrLoop').classList.contains('on')"), "the LOOP button shows it");
      await settled();
      ok(await arr(`(() => { const X = Math.round(w.x(${len * 0.4}) * a.dpr), r = a.raster; let n = 0; for (let y = 0; y < r.h; y++) if (r.px[y * r.w + X] === a.c.loopBg) n++; return n > 10; })()`), "the lanes are lighter under it");
      await shot("loop");
      // a play from before it reaches its end and comes round to its start, again and again
      await f.eval("window.loopMax = 0, window.loopRounds = 0, window.loopLast = 0, 1");
      await f.eval(`breadmix.client.call("transport.play", { from: ${Math.round(len * 0.2)} })`);
      await f.until(`(() => { const p = breadmix.transport.frame; if (breadmix.store.transport.state === "playing" && p > 0) { if (p < window.loopLast - ${len * 0.1}) window.loopRounds++; window.loopMax = Math.max(window.loopMax, p); window.loopLast = p; } return window.loopRounds >= 2; })()`, "two rounds", 20000);
      ok(await f.eval("window.loopMax") < len * 0.5, "never past its end");
      ok(await f.eval("window.loopLast") >= len * 0.3 - fpp, "after a round it is in the loop");
      // a click on the brace switches it off: the play goes on past its end
      await f.click([Math.round((a + b) / 2), ry]);
      await f.until("breadmix.store.transport.loop === false", "the switch off");
      ok(!(await arr("document.getElementById('arrLoop').classList.contains('on')")), "the LOOP button");
      await f.until(`breadmix.transport.frame > ${len * 0.55}`, "the play past the brace", 10000);
      await f.click("#stop");
      await f.until("breadmix.store.transport.state === 'stopped'", "the stop");
      // L switches it on again; its end is dragged further, then the whole brace moved
      await f.key("l");
      await f.until("breadmix.store.transport.loop === true", "L");
      await f.drag([b, ry], (await at(len * 0.7)) - b, 0);
      await f.until(`Math.abs(breadmix.store.transport.loop_end - ${len * 0.7}) < ${fpp * 1.5}`, "the end dragged");
      near(await arr("t.loop_start"), len * 0.3, fpp * 1.5, "the start stays");
      const m = await at(len * 0.5), long = await arr("t.loop_end - t.loop_start");
      await f.drag([m, ry], (await at(len * 0.6)) - m, 0);
      await f.until(`Math.abs(breadmix.store.transport.loop_start - ${len * 0.4}) < ${fpp * 1.5}`, "the brace moved");
      near(await arr("t.loop_end - t.loop_start"), long, 1, "as long as before");
      ok(await arr("t.loop"), "still on");
      // Ctrl + L: what is selected becomes the loop
      const p = await spot(1, len * 0.1), q = await spot(2, len * 0.25);
      await f.drag(p, q[0] - p[0], q[1] - p[1]);
      await mod([CTRL], "l");
      await f.until(`Math.abs(breadmix.store.transport.loop_end - ${len * 0.25}) < ${fpp * 1.5}`, "Ctrl + L");
      near(await arr("t.loop_start"), len * 0.1, fpp * 1.5, "the selection's start");
      await f.eval("(breadmix.arrange.sel.clear(), 1)");
      await f.eval(`breadmix.client.call("transport.set", { loop: false })`);
      await f.until("breadmix.store.transport.loop === false", "off for what follows");
    });
    await step("the view shows the selected take and nothing else; the mixer has no takes", async () => {
      await f.click("#rec");
      await f.until("breadmix.store.transport.state === 'recording'", "the recording");
      await f.until("breadmix.arrange.take?.take === 2 && breadmix.arrange.take.live", "the take that is recorded is shown");
      await f.click(await spot(1, 10));
      ok(await f.eval("document.getElementById('arrDel').disabled"), "nothing can be deleted while recording");
      await sleep(700);
      await f.click("#stop");
      await f.until("breadmix.arrange.store.layout.takes.length === 2 && breadmix.arrange.store.layout.takes[1].tracks.every((t) => t.peaks === 'ready')", "the second take", 10000);
      const [a, b] = await arr("s.layout.takes");
      is(b.pos, a.length, "the daemon's timeline: end to end");
      is(await arr("[a.take.take, a.take.pos]"), [2, 0], "take 2 is shown, from 0");
      await f.eval("(breadmix.arrange.fit(), 1)");
      await settled();
      await shot("take-2");
      const end = Math.ceil(await arr("w.x(a.length)"));
      near(await arr("a.length"), b.length, 0, "as long as take 2");
      ok((await painted(1, null, "wave")).slice(end + 2).every((c) => c === null), "nothing behind it");
      await f.eval(`(() => { const s = document.getElementById("take"); s.value = "1"; s.dispatchEvent(new Event("change")); })()`);
      await f.until("breadmix.store.transport.take === 1 && breadmix.arrange.take?.take === 1", "take 1");
      near(await arr("a.length"), a.length, 0, "as long as take 1");
      ok(await arr("w.t0 === 0 && w.span >= a.length && w.span < a.length * 1.1"), "all of it in sight");
      await f.click("#viewMixer");
      ok(await f.eval("document.getElementById('take').offsetParent === null"), "no choice of take in the mixer");
      is(await f.eval("document.querySelectorAll('#tracks .strip').length"), 16, "the mixer is the same");
      await f.click("#viewArrange");
    });
    await step("a take is deleted, after a question", async () => {
      await f.click("#rec");
      await f.until("breadmix.store.transport.state === 'recording'", "the recording");
      await sleep(700);
      await f.click("#stop");
      await f.until("breadmix.store.transport.state === 'stopped' && breadmix.store.transport.take === 3 && breadmix.store.takes.length === 3", "take 3");
      await f.until("breadmix.arrange.take?.tracks.every((t) => t.peaks === 'ready')", "its waveforms", 10000);
      await f.click("#takeDel");
      await f.until("document.querySelector('dialog[open]')", "the question");
      await shot("delete-take");
      await f.eval("[...document.querySelectorAll('dialog .btn')].find((b) => b.textContent === 'Cancel').click()");
      await sleep(100);
      is(await f.eval("breadmix.store.takes.length"), 3, "Cancel");
      await f.click("#takeDel");
      await f.until("document.querySelector('dialog[open]')", "the question");
      await f.eval("[...document.querySelectorAll('dialog .btn')].find((b) => b.textContent === 'Delete take').click()");
      await f.until("breadmix.store.takes.length === 2 && breadmix.store.transport.take === 2 && breadmix.arrange.take?.take === 2", "the one before it");
      is((await readdir(join(sessions, "arr/takes"))).sort(), ["0001", "0002"], "its files");
      for (let i = 0; i < 100 && (await readdir(join(sessions, "arr/cache/peaks"))).length > 2; i++) await sleep(50);
      is((await readdir(join(sessions, "arr/cache/peaks"))).sort(), ["0001", "0002"], "its waveforms");
      await f.eval("breadmix.run('take.select', { take: 1 })");
      await f.until("breadmix.arrange.take?.take === 1", "take 1");
      await f.eval("(breadmix.arrange.allLanes(true), 1)");
    });
    await step("a controller's badge is on its lane", async () => {
      const id = await arr("a.order[0].id");
      await f.eval(`(() => { breadmix.store.apply({ op: "midi", learn: null, mappings: [{ port: "", channel: 0, cc: 21, t: "track", id: ${id}, p: "gain" }] }); breadmix.controls.tagAll(); return 1; })()`);
      is(await f.eval(`document.querySelector('#arrange .alane[data-lane="track:${id}:gain"] .alabel').dataset.maps`), "CC21", "badge");
      is(await f.eval(`document.querySelector('#tracks [data-tag="track:${id}:gain"]').dataset.maps`), "CC21", "the mixer has the same");
    });
    await step("a reload brings back the view, the zoom and the place", async () => {
      await f.eval("(breadmix.arrange.win.zoom(400, 0.3, breadmix.arrange.total()), breadmix.arrange.scrollY(150), breadmix.arrange.moved(), 1)");
      await settled();
      const before = await arr("[w.t0, w.fpp, a.y, a.saved.open.length]");
      await sleep(400);
      await open();
      await f.until("!document.getElementById('arrange').hidden && breadmix.arrange.placed", "the arrangement again");
      await settled();
      const after = await arr("[w.t0, w.fpp, a.y, a.saved.open.length]");
      near(after[0], before[0], before[1] * 1.5, "scroll"); near(after[1], before[1], before[1] * 0.001, "zoom"); near(after[2], before[2], 1, "lanes' scroll"); is(after[3], before[3], "unfolded lanes");
      await f.click("#viewMixer");
      await f.until("document.querySelectorAll('#tracks .strip').length === 16 && document.querySelector('.strip .fader').clientHeight > 40", "the mixer, laid out");
    });
    await step("groups on the daemon (PROTOCOL.md 5.2.1): made, shown, folded, left, ungrouped, undone", async () => {
      const take = await f.eval("breadmix.store.transport.take"), st = (e) => f.eval(`(() => { const s = breadmix.store.state; return ${e}; })()`);
      const pick = async (text) => {
        await f.until(`[...document.querySelectorAll(".popover .mitem")].some((b) => b.textContent === ${JSON.stringify(text)} && !b.disabled)`, `"${text}" in the menu`);
        await f.eval(`([...document.querySelectorAll(".popover .mitem")].find((b) => b.textContent === ${JSON.stringify(text)}).click(), 1)`);
      };
      // what the page asks of the daemon (the changes only), and the meter frames it gets
      await f.eval(`(() => { const s = breadmix.client.sock, send = s.send.bind(s); window.sent = [];
        s.send = (t) => { try { const m = JSON.parse(t); if (/^(group|bus\\.|track\\.|(take\\.)?param$|session\\.)/.test(m.op)) window.sent.push(m); } catch { /* not JSON */ } return send(t); };
        const fr = breadmix.mixer.frame.bind(breadmix.mixer); breadmix.mixer.frame = (x) => { window.lastFrame = x; fr(x); }; return 1; })()`);
      const sent = () => f.eval("window.sent.splice(0).map(({ seq, ...m }) => m)");
      const ids = await st("s.tracks.slice(0, 3).map((t) => t.id)"), names = await st("s.tracks.slice(0, 3).map((t) => t.name)"), n = await st("s.tracks.length");
      const strips = `[...document.querySelectorAll("#tracks .strip:not([hidden]) .sname")].map((x) => x.textContent)`;
      const level = `(() => { const x = window.lastFrame, s = breadmix.store.state, b = s.buses.findIndex((b) => b.role === "group"); return x && x.nBuses === s.buses.length && b >= 0 ? x.levels[4 * s.tracks.length + 2 * b] : null; })()`;

      // made in the dialog: one group_create; the daemon's state has it
      await f.click("#addGroup");
      await f.until(`document.activeElement === document.querySelector("dialog input")`, "the dialog");
      await f.type("Drums");
      for (let i = 1; i <= 3; i++) await f.click(`dialog .gpick label:nth-of-type(${i}) input`);
      await f.eval(`(document.querySelector("dialog input").focus(), 1)`);
      await f.key("Enter");
      await f.until(`!document.querySelector("dialog") && breadmix.store.state.buses.some((b) => b.role === "group")`, "the group, from the daemon");
      const g = await st(`s.buses.find((b) => b.role === "group").id`);
      await f.eval(`(document.querySelector("#tracks .strip.group").scrollIntoView({ inline: "start", behavior: "instant" }), 1)`);
      await sleep(100);
      is(await sent(), [{ op: "group_create", name: "Drums", tracks: ids }], "one group_create");
      is(await st(`[s.buses.map((b) => b.role), s.tracks.map((t) => t.group_id), s.tracks.every((t) => t.sends.length === 2 && !t.sends.some((d) => d.bus === ${g}))]`),
        [["return", "return", "group"], [g, g, g, ...Array(n - 3).fill(0)], true], "role and group_id; no track sends to a group");

      // the mixer: layout A; a bus's fader and mute; its meter carries its tracks
      is((await f.eval(strips)).slice(0, 4), ["Drums", ...names], "the group's strip before its tracks");
      is(await f.eval(`[...document.querySelectorAll("#tracks .strip.member .mb.mst")].map((b) => b.textContent)`), ["GRP", "GRP", "GRP"], "their main output goes to the group");
      await f.click("#tracks .strip.group .fadfoot input"); await f.type("-4"); await f.key("Enter");
      await f.until(`breadmix.store.state.buses.find((b) => b.id === ${g}).gain === -4 || breadmix.store.value("bus:${g}:gain") === -4`, "the group's level");
      await f.click(`#tracks .strip.group [data-map="bus:${g}:mute"]`);
      await f.until(`breadmix.store.value("bus:${g}:mute") === 1 || breadmix.store.value("bus:${g}:mute") === true`, "muted");
      await f.click(`#tracks .strip.group [data-map="bus:${g}:mute"]`);
      await f.until(`!breadmix.store.value("bus:${g}:mute")`, "and back");
      await f.until(`window.sent.filter((m) => m.t === "bus" && m.id === ${g} && m.p === "mute").length >= 2`, "both sent (a page sends a control's value at most every 30 ms)");
      const params = (await sent()).filter((m) => m.op.endsWith("param")).map((m) => [m.op, m.t, m.id, m.p]);   // the take's mix: take.param
      ok(params.some(([, t, id, p]) => t === "bus" && id === g && p === "gain") && params.some(([, t, id, p]) => t === "bus" && id === g && p === "mute"), `a bus's params: ${JSON.stringify(params)}`);
      await f.click("#modeLive");
      await f.until("breadmix.store.transport.take === 0", "LIVE: the dummy card's inputs are heard");
      await f.until(`${level} > ${-32768}`, "the group's meter, where the frame has it", 5000);
      // its inserts are a bus's ("strip":"bus"); the bottom editor opens for them
      const type = await f.eval("[...breadmix.store.fx.keys()][0]");
      await f.eval(`breadmix.run("insert_set", { strip: "bus", id: ${g}, slot: 0, type: ${JSON.stringify(type)} }, "Insert")`);
      await f.until(`breadmix.store.insert("bus", ${g}, 0)?.type === ${JSON.stringify(type)} && !document.querySelector("#tracks .strip.group .fxslot").classList.contains("free")`, "an effect in the group's first slot");
      await f.eval(`(document.querySelector("#tracks .strip.group .fxslot .fxopen").click(), 1)`);
      await f.until(`!document.getElementById("fxEditor").hidden`, "the editor below");
      await f.eval("(breadmix.fx.close(), 1)");
      await f.eval(`breadmix.run("insert_set", { strip: "bus", id: ${g}, slot: 0, type: "" }, "Insert")`);
      await f.until(`!breadmix.store.insert("bus", ${g}, 0)`, "the slot empty again");
      await sent();

      // its tracks hidden and shown: nothing sent, nothing heard differently
      await f.click("#tracks .strip.group .gdisc");
      await f.until(`document.querySelectorAll("#tracks .strip.member:not([hidden])").length === 0`, "hidden");
      await sleep(300);
      is(await sent(), [], "nothing sent");
      ok(await f.eval(`${level} > ${-32768}`), "the group still carries its tracks");
      await f.click("#tracks .strip.group .gdisc");
      is((await f.eval(strips)).slice(0, 4), ["Drums", ...names], "shown again");

      // the arrangement: the group's header, its own lanes, no clips; its tracks set in, with their waveforms
      await f.eval(`breadmix.modes.openTake(${take})`);
      await f.until(`breadmix.store.transport.take === ${take}`, "the take again");
      await f.click("#viewArrange");
      await f.eval("(breadmix.arrange.scrollY(-1e6), breadmix.arrange.fit(), 1)");
      await settled();
      await sleep(300);
      is(await arr(`a.order.slice(0, 4).map((h) => (h.group ? "G " : h.root.classList.contains("member") ? "  " : "") + h.name.textContent)`), ["G Drums", ...names.map((x) => `  ${x}`)], "the group's header, its tracks set in");
      const row = await arr("a.rows.findIndex((r) => r.head.group)");
      ok((await painted(row, null, "wave")).every((x) => x === null), "the group's own lane: no clip made of its tracks");
      ok((await painted(row + 1, null, "wave")).filter(Boolean).length > 50, "its first track: its own waveform");
      const gh = ".ahead.group", folds = `[document.querySelector("${gh} .afold").getAttribute("aria-expanded"), document.querySelector("${gh} .gdisc").getAttribute("aria-expanded")]`;
      if ((await f.eval(folds))[0] !== "true") await f.click(`${gh} .afold`);
      await f.until(`!!document.querySelector('${gh} .alane[data-lane="bus:${g}:gain"]')`, "the group's own level lane");
      await f.click(`${gh} .gdisc`);
      await f.until(`document.querySelectorAll(".ahead.member:not([hidden])").length === 0`, "its tracks hidden here");
      is(await f.eval(folds), ["true", "false"], "its lanes stay open");
      await f.click(`${gh} .afold`);
      await f.click(`${gh} .gdisc`);
      await f.until(`document.querySelectorAll(".ahead.member:not([hidden])").length === 3`, "and shown");
      is(await f.eval(folds), ["false", "true"], "the two folds apart");
      await shot("groups");
      is(await sent(), [], "folding sends nothing");
      // its header's S, clear of the meter; FX: the group's inserts in the editor under the arrangement
      ok(await f.eval(`(() => { const h = document.querySelector("${gh}"), m = h.querySelector(".ameter").getBoundingClientRect(), b = [...h.querySelectorAll(".abtns .mb")].map((x) => x.getBoundingClientRect()); return h.classList.contains("low") && b.length === 3 && b.every((r) => r.width >= 20 && r.right <= m.left); })()`), "one row: M, S and FX clear of the meter");
      await f.click(`${gh} [data-map="bus:${g}:solo"]`);
      await f.until(`!!breadmix.store.value("bus:${g}:solo")`, "soloed from its header");
      await f.click(`${gh} [data-map="bus:${g}:solo"]`);
      await f.until(`!breadmix.store.value("bus:${g}:solo")`, "and not");
      await f.eval(`breadmix.run("insert_set", { strip: "bus", id: ${g}, slot: 0, type: ${JSON.stringify(type)} }, "Insert")`);
      await f.until(`document.querySelector("${gh} .fxb").classList.contains("used")`, "FX lit: the group has an effect");
      await f.click(`${gh} .fxb`);
      await f.until(`!document.getElementById("fxEditor").hidden && document.getElementById("fxEditor").getBoundingClientRect().top >= document.getElementById("arrange").getBoundingClientRect().bottom`, "the editor under the arrangement");
      is(await f.eval(`[document.getElementById("mixer").hidden, breadmix.fx.sel, document.querySelector("#fxEditor .fxtitle").textContent]`),
        [true, { t: "bus", id: g, slot: 0 }, await f.eval(`breadmix.store.fx.get(${JSON.stringify(type)}).label`)], "the group's effect, the mixer not shown");
      await shot("groups-fx");
      await f.click("#fxEditor .fxclose");
      await f.until(`document.getElementById("fxEditor").hidden`, "closed");
      await f.eval(`breadmix.run("insert_set", { strip: "bus", id: ${g}, slot: 0, type: "" }, "Insert")`);
      await f.until(`!breadmix.store.insert("bus", ${g}, 0)`, "the slot empty again");
      await sent();

      // one track out of it, from its menu: group_assign to 0
      await f.click("#viewMixer");
      await f.eval(`(document.querySelectorAll("#tracks .strip.member")[2].querySelector(".shead").click(), 1)`);
      await pick("Out of group Drums");
      await f.until(`breadmix.store.state.tracks.find((t) => t.id === ${ids[2]}).group_id === 0`, "back on the master");
      is(await sent(), [{ op: "group_assign", group_id: 0, tracks: [ids[2]] }], "one group_assign");
      is(await f.eval(`document.querySelectorAll("#tracks .strip.member").length`), 2, "two left");

      // ungrouped, after a question: group_remove; every track back on the master, none gone; undo, redo
      await f.eval(`(document.querySelector("#tracks .strip.group .shead").click(), 1)`);
      await pick("Ungroup…");
      await f.until(`document.querySelector("dialog .dtext")?.textContent.includes("go back to the master")`, "the question");
      await f.click("dialog .btn.active");
      await f.until(`!breadmix.store.state.buses.some((b) => b.id === ${g})`, "ungrouped");
      is(await sent(), [{ op: "group_remove", id: g }], "one group_remove");
      is(await st(`[s.tracks.length, s.tracks.every((t) => t.group_id === 0), s.buses.map((b) => b.role), document.querySelectorAll("#tracks .strip.group, #tracks .strip.member").length]`), [n, true, ["return", "return"], 0], "every track on the master, none gone");
      await f.eval("breadmix.run('session.undo', {}, 'Undo')");
      await f.until(`breadmix.store.state.buses.some((b) => b.id === ${g} && b.role === "group")`, "undone: the group is back");
      is(await st(`s.tracks.filter((t) => t.group_id === ${g}).map((t) => t.id)`), ids.slice(0, 2), "with its tracks");
      await f.eval("breadmix.run('session.redo', {}, 'Redo')");
      await f.until(`!breadmix.store.state.buses.some((b) => b.id === ${g}) && document.querySelectorAll('#tracks .strip').length === 16`, "redone");
      await sent();
    });
    await step("frame times on the small session (the long one: make test-long)", async () => {
      await f.click("#viewArrange");
      await settled();
      const a = await measure("scroll", SCROLL, 60), b = await measure("zoom", ZOOM, 60);
      ok(a.fps > 40 && b.fps > 40, "frames a second");
    });
    await step("kill -9 while recording: the repaired take has its waveform again", async () => {
      await f.click("#rec");
      await f.until("breadmix.store.transport.state === 'recording'", "the recording");
      await sleep(1600);
      const dead = new Promise((r) => rig.once("exit", r));
      rig.kill("SIGKILL");
      await dead;
      const cache = (await readdir(join(sessions, "arr/cache/peaks"))).sort();
      is(cache, ["0001", "0002", "0003"], "the cache the killed daemon left");
      await start(port, join(sessions, "arr"));
      await f.until("breadmix.client.link === 'synced'", "the page to reconnect", 15000);
      await f.until("(() => { const t = breadmix.arrange.store.take(3); return !!t && t.recovered && t.length > 48000 && t.tracks.every((x) => x.peaks === 'ready' && x.frames === t.length); })()", "the repaired take", 15000);
      const sec = await arr("s.take(3).length / 48000");
      is(await f.eval("[breadmix.store.transport.take, document.getElementById('arrange').hidden]"), [0, true], "a session opens in LIVE");
      await f.eval("breadmix.modes.openTake(3).then(() => breadmix.views.show('arrange'))");
      await f.eval("(breadmix.arrange.scrollY(-1e6), breadmix.arrange.fit(), 1)");
      await f.until("breadmix.arrange.store.layout.takes.every((t) => t.auto === 'ready')", "the automation", 5000);
      await settled();
      const x = Math.round(await arr("w.x(a.length / 2)")), w = await painted(1, null, "wave");
      ok(w[x], "its waveform is drawn");
      await shot("after-crash");
      return `${sec.toFixed(2)} s kept`;
    });
    await step("a narrow window", async () => {
      await open(900, 700);
      await f.until("!breadmix.arrange.store.busy && breadmix.arrange.raster", "the picture");
      await sleep(400);
      ok(await f.eval("document.documentElement.scrollWidth <= 900"), "no sideways scrolling");
      await shot("narrow");
    });
  }
  await step("no errors or warnings in the console", async () => { is(f.console.filter((m) => m.level !== "info" && m.level !== "debug"), [], "console"); });
} finally {
  await f.stop();
  rig.kill("SIGTERM");
  await Promise.race([new Promise((r) => rig.once("exit", r)), sleep(5000)]);
  if (rig.exitCode === null) rig.kill("SIGKILL");
  await rm(sessions, { recursive: true, force: true });
}
console.log(`${passed} passed, ${failed} failed`);
process.exit(failed ? 1 : 0);
