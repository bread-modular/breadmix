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
const f = await Firefox.start({ bin: process.env.FIREFOX || "firefox" });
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
async function wheel([x, y], dx, dy, key) {
  const K = { ctrl: "", shift: "", alt: "" }[key];
  const scroll = { type: "wheel", id: "w", actions: [{ type: "pause" }, { type: "scroll", x: Math.round(x), y: Math.round(y), deltaX: dx, deltaY: dy }, { type: "pause" }] };
  const keys = K && { type: "key", id: "k", actions: [{ type: "keyDown", value: K }, { type: "pause" }, { type: "keyUp", value: K }] };
  await f.cmd("input.performActions", { context: f.ctx, actions: keys ? [keys, scroll] : [scroll] });
  await sleep(60);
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
    await step("switching: a button and V; Tab stays Tab", async () => {
      ok(await f.eval("!document.getElementById('mixer').hidden && document.getElementById('arrange').hidden"), "starts in the mixer");
      await f.click("#viewArrange");
      ok(await f.eval("document.getElementById('mixer').hidden && !document.getElementById('arrange').hidden"), "the button");
      await f.eval("document.activeElement.blur()");
      await f.key("v"); ok(await f.eval("!document.getElementById('mixer').hidden"), "V back");
      await f.key("v"); ok(await f.eval("document.getElementById('mixer').hidden"), "V forth");
      await f.key(""); ok(await f.eval("document.activeElement !== document.body"), "Tab goes to the next control");
      await f.eval("document.activeElement.blur()");
      is(await f.eval(`(() => { const i = document.createElement("input"); document.body.append(i); i.focus(); return true; })()`), true);
      await f.key("v"); ok(await f.eval("document.getElementById('mixer').hidden"), "no switching while typing");
      await f.eval("document.activeElement.remove()");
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
      for (const p of ["mute", "solo", "arm"]) {
        const before = await f.eval(`breadmix.store.value("track:${id}:${p}")`);
        await f.eval(`document.querySelector("#arrange .ahead .mb.${p === "mute" ? "off" : p}").click()`);
        await sleep(80);
        is(await f.eval(`document.querySelector("#tracks .strip .mb.${p === "mute" ? "off" : p}").classList.contains("on")`), !before, `${p} shown in the mixer`);
        await f.eval(`document.querySelector("#tracks .strip .mb.${p === "mute" ? "off" : p}").click()`);
        await sleep(80);
        is(await f.eval(`document.querySelector("#arrange .ahead .mb.${p === "mute" ? "off" : p}").classList.contains("on")`), !!before, `${p} back, shown here`);
      }
      await f.click("#arrange .ahead .seg button:last-child");
      await sleep(80);
      is(await f.eval(`breadmix.store.value("track:${id}:source")`), 1, "source");
      await f.click("#arrange .ahead .seg button:first-child");
    });
    await step("recording: clips and automation grow while it runs", async () => {
      await f.eval("breadmix.arrange.allLanes(true)");
      await f.eval("breadmix.arrange.setFollow(true)");
      await f.click("#rec");
      await f.until("breadmix.store.transport.state === 'recording'", "the recording to start");
      // a fader ride, as if by hand: 0 .. -20 dB and back
      await f.eval(`(() => { let i = 0; const id = breadmix.arrange.order[0].id; window.ride = setInterval(() => { i++; breadmix.client.set("track:" + id + ":gain", -10 + 10 * Math.sin(i / 12)); }, 25); return 1; })()`);
      const count = async () => { const w = await painted(0, null, "wave"), e = await painted(0, 0, "env"); return [w.filter(Boolean).length, e.filter(Boolean).length]; };
      await f.until("breadmix.arrange.store.layout.takes.some((t) => t.live)", "the live take in the layout");
      await sleep(1500);
      const a = await count();
      await shot("recording-early");
      await sleep(2500);
      const b = await count();
      ok(a[0] > 0 && b[0] > a[0] + 20, `waveform columns ${a[0]} -> ${b[0]}`);
      ok(a[1] > 0 && b[1] > a[1] + 20, `automation columns ${a[1]} -> ${b[1]}`);
      const late = await arr("({ shown: s.take(t.recording_take).tracks[0].frames, at: breadmix.transport.frame })");
      await shot("recording");
      await measure("while recording", "", 120);
      await f.eval("clearInterval(window.ride)");
      await sleep(600);
      await f.click("#stop");
      await f.until("breadmix.store.transport.state === 'stopped'", "the stop");
      await f.until("breadmix.arrange.store.layout.takes.length === 1 && breadmix.arrange.store.layout.takes[0].tracks.every((t) => t.peaks === 'ready')", "the finished caches", 10000);
      return `waveform ${a[0]} -> ${b[0]} columns, automation ${a[1]} -> ${b[1]}, take at ${(late.at / 48000).toFixed(1)} s`;
    });
    await step("the waveform is the recorded signal", async () => {
      await f.click("#arrFit");
      await settled();
      const w = await painted(1, null, "wave"), inside = w.slice(20, (await arr("w.x(s.layout.length)")) | 0).slice(0, -5);
      ok(inside.every(Boolean), "a column in every pixel of the clip");
      // the dummy card's sine peaks at half of full scale: half of the lane's half
      const rowH = await arr("a.rows[1].h"), y0 = 1 + 13, y1 = rowH - 2, mid = (y0 + y1) / 2, half = (y1 - y0) / 2;
      near(inside[50][0], mid - half / 2, 2.5, "top of the band");
      near(inside[50][1], mid + half / 2, 2.5, "bottom of the band");
      const right = await painted(1, null, "wave");
      ok(right.slice(Math.ceil(await arr("w.x(s.layout.length)")) + 2).every((x) => x === null), "nothing after the end");
      await shot("fit");
    });
    await step("a stereo track shows both channels", async () => {
      const w = await painted(2, null, "wave"), h = await arr("a.rows[2].h"), col = w[200];
      ok(col && col[0] < h * 0.45 && col[1] > h * 0.65, `${col} of ${h}`);
    });
    await step("the envelope is what the fader did", async () => {
      // the last value is held to the end of the take: its height is the fader's own taper
      const id = await arr("a.order[0].id"), v = await f.eval(`breadmix.store.value("track:${id}:gain")`);
      const e = await painted(0, 0, "env"), x = (await arr("w.x(s.layout.length)")) | 0, col = e[x - 3];
      ok(col, "drawn to the end");
      const want = 1 + (1 - ((v + 60) / 72) ** 2) * (42 - 2 - 2);
      near(col[0], want, 2, `the height of ${v} dB`);
      ok(new Set(e.filter(Boolean).map((q) => q[0])).size > 6, "a ride, not a line");
    });
    await step("zoom at the pointer, down to milliseconds, and back", async () => {
      const [x, y, w] = await view(), px = x + w * 0.37;
      const under = () => arr(`w.frame(${w * 0.37})`);
      const start = await under();
      for (let i = 0; i < 34; i++) await wheel([px, y + 80], 0, -240, "ctrl");
      const span = await arr("w.span / s.layout.rate");
      ok(span < 0.01, `${span} s in sight`);
      near(await under(), start, 800, "the frame under the pointer");
      await settled();
      const wave = await painted(1, null, "wave");
      ok(wave.filter(Boolean).length > wave.length * 0.9, "a line from sample to sample");
      ok(wave.every((c) => !c || c[1] - c[0] < 30), "and not a band");
      await shot("milliseconds");
      for (let i = 0; i < 40; i++) await wheel([px, y + 80], 0, 240, "ctrl");
      ok(await arr("w.t0 === 0 && w.span >= s.layout.length"), "all the way out");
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
      await f.drag([x + 600, y + 200], -150, 0);
      ok(await arr("w.t0") > t1, "dragging");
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
      const want = await arr("Math.round(s.layout.length * 0.5)"), rx = await arr("w.x(s.layout.length * 0.5)"), [x] = await view();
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
    await step("a second take lies behind the first; the ruler selects it", async () => {
      await f.click("#rec");
      await f.until("breadmix.store.transport.state === 'recording'", "the recording");
      await sleep(1500);
      await f.click("#stop");
      await f.until("breadmix.arrange.store.layout.takes.length === 2 && breadmix.arrange.store.layout.takes[1].tracks.every((t) => t.peaks === 'ready')", "the second take", 10000);
      const [a, b] = await arr("s.layout.takes");
      is(b.pos, a.length, "end to end");
      await f.eval("breadmix.run('take.select', { take: 1 })");
      await f.until("breadmix.store.transport.take === 1", "take 1");
      await f.eval("breadmix.arrange.fit()");
      await settled();
      const px = await arr("w.x(s.layout.takes[1].pos + 24000)"), [x] = await view(), ry = await f.eval(`document.getElementById("arrRuler").getBoundingClientRect().y`);
      await f.click([Math.round(x + px), Math.round(ry + 12)]);
      await f.until("breadmix.store.transport.take === 2 && breadmix.store.transport.frame > 20000", "take 2 at half a second");
      await shot("two-takes");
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
    await step("frame times on the small session (the long one: make test-long)", async () => {
      await f.click("#viewArrange");
      await settled();
      const a = await measure("scroll", SCROLL), b = await measure("zoom", ZOOM);
      ok(a.fps > 40 && b.fps > 40, "frames a second");
    });
    await step("kill -9 while recording: the repaired take has its waveform again", async () => {
      await f.click("#rec");
      await f.until("breadmix.store.transport.state === 'recording'", "the recording");
      await sleep(3500);
      const dead = new Promise((r) => rig.once("exit", r));
      rig.kill("SIGKILL");
      await dead;
      const cache = (await readdir(join(sessions, "arr/cache/peaks"))).sort();
      is(cache, ["0001", "0002", "0003"], "the cache the killed daemon left");
      await start(port, join(sessions, "arr"));
      await f.until("breadmix.client.link === 'synced'", "the page to reconnect", 15000);
      await f.until("(() => { const t = breadmix.arrange.store.take(3); return !!t && t.recovered && t.length > 48000 && t.tracks.every((x) => x.peaks === 'ready' && x.frames === t.length); })()", "the repaired take", 15000);
      const sec = await arr("s.take(3).length / 48000");
      await f.eval("(breadmix.arrange.scrollY(-1e6), breadmix.arrange.fit(), 1)");
      await f.until("breadmix.arrange.store.layout.takes.every((t) => t.auto === 'ready')", "the automation", 5000);
      await settled();
      const x = Math.round(await arr("w.x(s.take(3).pos + s.take(3).length / 2)")), w = await painted(1, null, "wave");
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
