// The page in a real headless Firefox, in mock mode, driven by real input events.
//
//   node tests/web/browser.mjs [directory for the screenshots]
//
// Exit status 0 only if every check passed and the console stayed free of errors and warnings.
import { mkdir } from "node:fs/promises";
import { dirname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";
import { Firefox, serve } from "./bidi.mjs";

const here = dirname(fileURLToPath(import.meta.url)), shots = resolve(process.argv[2] || "/tmp/breadmix-shots");
await mkdir(shots, { recursive: true });
const site = await serve(join(here, "../../web")), f = await Firefox.start({ bin: process.env.FIREFOX || "firefox" });
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
let passed = 0, failed = 0;

async function step(name, fn) {
  try { await fn(); passed++; console.log(`ok    ${name}`); }
  catch (e) { failed++; console.log(`FAIL  ${name}\n      ${e.message.split("\n").join("\n      ")}`); await f.shot(join(shots, `fail-${failed}.png`)).catch(() => {}); }
}
const is = (a, b, what = "") => { if (JSON.stringify(a) !== JSON.stringify(b)) throw new Error(`${what}: got ${JSON.stringify(a)}, wanted ${JSON.stringify(b)}`); };
const ok = (v, what) => { if (!v) throw new Error(what); };
// is(), for what the page shows only after the daemon's message and the next animation frame
async function shows(code, want, what, ms = 2000) {
  for (const end = Date.now() + ms; ; await sleep(20)) {
    const got = await f.eval(code);
    if (JSON.stringify(got) === JSON.stringify(want) || Date.now() > end) return is(got, want, what);
  }
}
async function load(query, w, h) {
  await f.viewport(w, h);
  await f.open(`${site.url}/?mock=1&${query}`);
  await f.until("window.breadmix?.client.link === 'synced' && breadmix.store.status !== null && document.querySelectorAll('.strip').length > 0", "the page to connect");
}
// track n (from 0) as the mock daemon has it / a selector for one of its controls
const daemon = (expr) => f.eval(`breadmix.mock.state.${expr}`);
const id = (n) => daemon(`tracks[${n}].id`);
const ctl = async (n, p) => `[data-map="track:${await id(n)}:${p}"]`;

console.log(`${f.info.browserName} ${f.info.browserVersion}, screenshots in ${shots}`);
try {
  await load("tracks=8", 1920, 1080);
  await f.eval("localStorage.clear()");
  await load("tracks=8", 1920, 1080);
  await sleep(800);

  await step("layout: the page fills the window, strips in order, master at the right edge", async () => {
    const r = await f.eval(`({ bar: document.getElementById("bar").getBoundingClientRect(), strips: [...document.querySelectorAll(".strip .sname")].map((n) => n.textContent), m: document.querySelector(".strip.master").getBoundingClientRect(), side: document.getElementById("side").getBoundingClientRect(), scroll: [document.documentElement.scrollHeight, document.documentElement.scrollWidth] })`);
    is([r.bar.x, r.bar.y], [0, 0], "bar");
    is(r.strips, ["Kick", "Snare top", "Snare btm", "Hat", "Tom 1", "Tom 2", "Overheads", "Room", "Bus 1", "Bus 2", "Master"], "strips");
    ok(r.m.right <= r.side.left && r.side.left - r.m.right < 20, "master beside the panel");
    is(r.scroll, [1080, 1920], "page size");
    const fad = await f.eval(`[...document.querySelectorAll(".fader")].map((n) => Math.round(n.getBoundingClientRect().top))`);
    is([...new Set(fad)].length, 1, `faders line up ${fad}`);
  });
  await step("meters move and the clock of the page is driven by frames", async () => {
    const pos = `[...document.querySelectorAll(".vmeter .fill")].map((n) => n.style.transform).join()`;
    const a = await f.eval(pos); await sleep(400); const b = await f.eval(pos);
    ok(a !== b, "the bars did not move");
  });
  await f.shot(join(shots, "desktop-08-tracks.png"));

  await step("fader: drag, Shift = fine, double-click = 0 dB", async () => {
    const sel = await ctl(1, "gain"), before = await daemon("tracks[1].gain"), n0 = ((before + 60) / 72) ** 2;
    await f.eval("breadmix.mock.received.length = 0");
    await f.drag(sel, 0, -30, { steps: 15 });
    await sleep(80);
    const after = await daemon("tracks[1].gain"), want = -60 + 72 * Math.sqrt(n0 + 30 / 150);
    ok(Math.abs(after - want) < 0.05, `${before} -> ${after}, wanted ${want}`);
    const sent = await f.eval(`breadmix.mock.received.filter((m) => m.op === "param").map((m) => m.v)`);
    ok(sent.length >= 2 && sent.length <= 15 && sent.at(-1) === after, `sent ${sent}`);
    await f.drag(sel, 0, 30, { steps: 10, shift: true });
    await sleep(80);
    const fine = await daemon("tracks[1].gain"), wantFine = -60 + 72 * Math.sqrt(n0 + 30 / 150 - (0.2 * 30) / 150);
    ok(Math.abs(fine - wantFine) < 0.05, `fine: ${fine}, wanted ${wantFine}`);
    await sleep(400);
    await f.click(sel, { count: 2 });
    await sleep(80);
    is(await daemon("tracks[1].gain"), 0, "double-click");
  });
  await step("fader: wheel, keyboard, typed value", async () => {
    const sel = await ctl(1, "gain");
    await f.wheel(sel, 100);
    await sleep(80);
    const w = await daemon("tracks[1].gain");
    ok(w < 0 && w > -3, `wheel: ${w}`);
    await f.eval(`document.querySelector('${sel}').focus()`);
    await f.key("ArrowUp"); await sleep(60);
    ok(await daemon("tracks[1].gain") > w, "ArrowUp");
    await f.key("Home"); await sleep(60);
    is(await daemon("tracks[1].gain"), -60, "Home");
    await f.key("ArrowUp"); await sleep(60);
    ok(await daemon("tracks[1].gain") > -60, "leaves the bottom");
    const box = `#tracks .strip:nth-of-type(2) .fadfoot input`;
    await f.click(box); await f.type("-7.5"); await f.key("Enter"); await sleep(80);
    is(await daemon("tracks[1].gain"), -7.5, "typed");
    await f.click(box); await f.type("off"); await f.key("Enter"); await sleep(80);
    is([await daemon("tracks[1].gain"), await f.eval(`document.querySelector("${box}").value`)], [-60, "−∞"], "off");
  });
  await step("touch: a small move does nothing, a longer one sets the value", async () => {
    const sel = await ctl(2, "gain"), v = await daemon("tracks[2].gain");
    await f.drag(sel, 0, -6, { type: "touch", steps: 3 }); await sleep(60);
    is(await daemon("tracks[2].gain"), v, "under the slop");
    await f.drag(sel, 0, -40, { type: "touch", steps: 10 }); await sleep(60);
    ok(await daemon("tracks[2].gain") > v + 2, "dragged");
  });
  await step("switches, pan and sends", async () => {
    for (const p of ["mute", "solo"]) { await f.click(await ctl(0, p)); await sleep(60); is(await daemon(`tracks[0].${p}`), true, p); }
    is(await f.eval(`document.querySelectorAll("#tracks .strip.silent").length`), 7, "dimmed by solo; the soloed strip is heard though muted");
    await f.click(await ctl(0, "solo")); await sleep(60);
    is(await f.eval(`document.querySelectorAll("#tracks .strip.silent").length`), 1, "unsoloed: muted again");
    await f.click(await ctl(0, "solo")); await sleep(60);
    await f.click("#soloOff"); await f.click(await ctl(0, "mute")); await sleep(60);
    is(await f.eval(`document.querySelectorAll("#tracks .strip.silent").length`), 0, "nothing dimmed");
    await f.click("#tracks .strip .mb.arm"); await sleep(60);
    is(await daemon("tracks[0].arm"), false, "arm");
    await f.click("#tracks .strip .mb.arm");
    ok(await f.eval(`![...document.querySelectorAll("#tracks .strip button, #arrHeads button")].some((b) => b.textContent === "IN" || b.textContent === "TAKE")`), "a track has a source switch");
    await f.click("#tracks .strip .mb.mst"); await sleep(60);
    is(await daemon("tracks[0].to_master"), false, "to master");
    await f.click("#tracks .strip .mb.mst");
    await f.drag(await ctl(0, "pan"), 0, -45); await sleep(60);
    is(await daemon("tracks[0].pan"), 0.5, "pan");
    const bus = await daemon("buses[0].id");
    await f.drag(await ctl(0, `send:${bus}`), 0, -90); await sleep(60);
    ok(Math.abs(await daemon("tracks[0].sends[0].level") - (-60 + 72 * Math.SQRT1_2)) < 0.1, "send");
    is(await f.eval(`[...document.querySelectorAll("#tracks .strip:first-of-type .sletter")].map((b) => b.textContent).join("")`), "AB", "lettered sends");
    ok(await f.eval(`!document.querySelector("#tracks .addsend")`), "no + send on a track");
    await f.click("#tracks .strip .sletter"); await sleep(60);
    is([await daemon("tracks[0].sends[0].pre"), await f.eval(`document.querySelector("#tracks .strip .sletter").classList.contains("on")`)], [true, true], "pre");
  });
  await step("a controller moves the fader smoothly; a held fader is left alone", async () => {
    const tid = await id(0), sel = await ctl(0, "gain");
    const trace = await f.eval(`(async () => { const t = document.querySelector('${sel} .fthumb'), y = () => +/-?[\\d.]+/.exec(t.style.transform.split("(")[1])[0], out = [y()]; breadmix.mock.change({ t: "track", id: ${tid}, p: "gain" }, 6); for (let i = 0; i < 30; i++) { await new Promise(requestAnimationFrame); out.push(y()); } return out; })()`);
    const steps = new Set(trace).size;
    ok(steps > 4, `only ${steps} positions: ${trace}`);
    ok(trace.every((v, i) => i === 0 || v <= trace[i - 1] + 0.01), `not monotonic: ${trace}`);
    await f.drag(sel, 0, 20, { release: false });
    await sleep(80);                                                                // the last value of the drag is on its way for up to 30 ms
    const held = await f.eval(`document.querySelector('${sel} .fthumb').style.transform`);
    await f.eval(`breadmix.mock.change({ t: "track", id: ${tid}, p: "gain" }, -50)`);
    await sleep(150);
    is(await f.eval(`document.querySelector('${sel} .fthumb').style.transform`), held, "thumb while held");
    await f.release();
    await f.until(`breadmix.store.value("track:${tid}:gain") === -50`, "the daemon's value after letting go");
  });

  await step("tracks: add, rename, input, reorder, remove", async () => {
    await f.click("#addTrack");
    await f.until(`document.querySelectorAll("#tracks .strip").length === 9`);
    await f.eval(`document.querySelector("#tracks .strip:nth-of-type(9)").scrollIntoView()`);
    await f.click("#tracks .strip:nth-of-type(9) .shead");
    await f.click(".popover .mitem:nth-of-type(1)");
    await f.type("Cowbell"); await f.key("Enter");
    await f.until(`breadmix.mock.state.tracks[8].name === "Cowbell"`);
    await f.click("#tracks .strip:nth-of-type(9) .sinput");
    await f.eval(`(() => { const s = document.querySelectorAll(".popover select"); s[0].value = "mock:UMC1820:0"; s[0].dispatchEvent(new Event("change")); })()`);
    await f.click(".popover .seg button:last-child");
    await f.eval(`document.querySelectorAll(".popover select")[1].value = "4"`);
    await f.shot(join(shots, "input-menu.png"));
    await f.click(".popover .btn.primary");
    await f.until(`breadmix.mock.state.tracks[8].channels === 2`);
    is(await daemon("tracks[8].input"), { device: "mock:UMC1820:0", channel: 4 }, "input");
    await shows(`document.querySelector("#tracks .strip:nth-of-type(9) .ssub").textContent`, "5+6 UMC1820", "subtitle");
    await f.drag("#tracks .strip:nth-of-type(9) .shead", -300, 0, { steps: 20 });
    await f.until(`breadmix.mock.state.tracks.findIndex((t) => t.name === "Cowbell") === 5`);
    is(await f.eval(`[...document.querySelectorAll("#tracks .sname")].map((n) => n.textContent).indexOf("Cowbell")`), 5, "on screen");
    ok(await f.eval(`!document.querySelector(".popover")`), "the drag must not open the menu");
    await f.click("#tracks .strip:nth-of-type(6) .shead");
    await f.click(".popover .mitem.danger");
    await f.click("dialog .btn.active");
    await f.until(`document.querySelectorAll("#tracks .strip").length === 8`);
  });
  await step("buses: adding one adds a send to every track", async () => {
    await f.click("#addBus");
    await f.until(`document.querySelectorAll("#buses .strip").length === 3 && document.querySelectorAll("#tracks .strip:first-of-type .send").length === 3`);
    is(await f.eval(`document.querySelector("#tracks .strip:first-of-type .send:nth-of-type(3) .sletter").textContent`), "C", "the new bus is send C");
    await f.click("#buses .strip:nth-of-type(3) .shead");
    await f.click(".popover .mitem.danger");
    await f.click("dialog .btn.active");
    await f.until(`document.querySelectorAll("#buses .strip").length === 2 && document.querySelectorAll("#tracks .strip:first-of-type .send").length === 2`);
  });

  // ---- insert slots and their editor at the bottom of the mixer (inserts.js); the mock offers the 32bit Master's effects
  const slot = (strip, i) => `${strip} .fxslot:nth-child(${i})`, kickSlot = (i) => slot("#tracks .strip:first-of-type", i);
  const sent = (op) => f.eval(`breadmix.mock.received.filter((m) => m?.op === "${op}").map(({ op, seq, ...m }) => m)`);
  const knob = (param) => `#fxEditor .kn[data-param="${param}"]`;
  const button = (text) => f.eval(`(() => { const b = [...document.querySelectorAll("#fxEditor .fxacts button")].find((x) => x.textContent === ${JSON.stringify(text)}); b.click(); return !!b; })()`);
  const rect = (sel) => f.eval(`(() => { const r = document.querySelector(${JSON.stringify(sel)}).getBoundingClientRect(); return { top: r.top, bottom: r.bottom, left: r.left, right: r.right, height: r.height, width: r.width }; })()`);
  await step("inserts: an empty slot opens the editor under the mixer with the effects to choose; a click puts one in", async () => {
    const kick = await id(0);
    is(await f.eval(`[...document.querySelectorAll("${kickSlot(1)} .fxname, ${kickSlot(2)} .fxname")].map((n) => n.textContent)`), ["Filter", "+"], "the slots");
    await f.click(`${kickSlot(2)} .fxopen`);
    await f.until(`!document.getElementById("fxEditor").hidden && document.querySelectorAll("#fxEditor .fxpick").length === 5`, "the list of effects");
    is(await f.eval(`[...document.querySelectorAll("#fxEditor .fxpick b")].map((n) => n.textContent)`), ["Filter", "Glue compressor", "Limiter", "Compressor", "Multiband"], "the effects of hello.fx");
    is(await f.eval(`[document.querySelector("${kickSlot(2)}").classList.contains("sel"), document.querySelector("#fxEditor .dpath").textContent, document.querySelector("#fxEditor .fxnav .sel").textContent]`), [true, "Kick · insert 2", "2"], "the slot is the selected one");
    const ed = await rect("#fxEditor"), mixer = await rect("#mixer"), side = await rect("#side");
    ok(mixer.bottom <= ed.top + 1 && ed.bottom <= 1080 && ed.left >= 0 && ed.right <= side.left, `the editor under the mixer: ${JSON.stringify(ed)}`);
    ok(ed.height >= 240 && ed.height <= 401, `editor height ${ed.height}`);
    ok(await f.eval(`[...document.querySelectorAll(".fader")].every((n) => n.offsetHeight >= 120)`), "the faders keep their room");
    await f.shot(join(shots, "insert-choose.png"));
    await f.eval("breadmix.mock.received.length = 0");
    await f.click(`#fxEditor .fxpick[data-type="compressor"]`);
    await f.until(`breadmix.mock.state.tracks[0].inserts[1]?.type === "compressor"`, "the daemon has it");
    is(await sent("insert_set"), [{ strip: "track", id: kick, slot: 1, type: "compressor" }], "insert_set");
    await f.until(`document.querySelector("${kickSlot(2)} .fxname").textContent === "Compressor" && document.querySelectorAll("#fxEditor .kn").length === 7 && document.querySelectorAll("#fxEditor .chart").length === 3`, "the compressor's view");
    await f.until(`document.querySelectorAll("#fxEditor .chart path.cv").length >= 2 && document.querySelector("${kickSlot(2)} .pwr").classList.contains("on")`, "curves drawn, the slot on");
    is(await f.eval(`document.querySelector("#fxEditor .dname").textContent`), "Compressor", "title");
  });
  await step("inserts: knobs drag, type, step and reset; at most a value every 30 ms, the last one arrives; the curve follows", async () => {
    const thr = `${knob("threshold")} svg.knob`, curve = `document.querySelector("#fxEditor .chart.sq path.cv").getAttribute("d")`, before = await f.eval(curve);
    await f.eval("breadmix.mock.received.length = 0");
    await f.drag(thr, 0, -40, { steps: 20 });
    await sleep(120);
    const v = await daemon("tracks[0].inserts[1].params[0]");
    ok(Math.abs(v - (-18 + (60 * 40) / 180)) < 0.6, `threshold ${v}`);
    const list = await sent("insert_param");
    ok(list.length >= 2 && list.length <= 20 && list.every((m) => m.strip === "track" && m.slot === 1 && m.param === 0) && list.at(-1).value === v, `sent ${JSON.stringify(list)}`);
    await shows(`document.querySelector('${knob("threshold")} .kvalue').textContent`, `${String(v.toFixed(1)).replace("-", "−")} dB`, "the value under the knob");
    ok(before !== await f.eval(curve), "the curve was not drawn again");
    await f.eval(`document.querySelector('${thr}').focus()`);
    await f.key("ArrowUp"); await sleep(80);
    ok(await daemon("tracks[0].inserts[1].params[0]") > v, "ArrowUp");
    await f.key("Home"); await sleep(80);
    is(await daemon("tracks[0].inserts[1].params[0]"), -60, "Home");
    await f.click(`${knob("threshold")} .kvalue`);
    await f.type("-12.5"); await f.key("Enter"); await sleep(80);
    is(await daemon("tracks[0].inserts[1].params[0]"), -12.5, "typed");
    await f.click(`${knob("ratio")} .kvalue`);
    await f.type("100"); await f.key("Enter"); await sleep(80);
    is(await daemon("tracks[0].inserts[1].params[1]"), 20, "a typed value is kept in range");
    await f.click(thr, { count: 2 }); await sleep(80);
    is(await daemon("tracks[0].inserts[1].params[0]"), -18, "double-click: the default");
    await f.click(`${knob("ratio")} .klabel`); await sleep(80);
    is(await daemon("tracks[0].inserts[1].params[1]"), 4, "a click on the name: the default");
  });
  await step("inserts: bypass from the strip and from the editor; another page's change shows at once; a held knob stays", async () => {
    const kick = await id(0);
    await f.eval("breadmix.mock.received.length = 0");
    await f.click(`${kickSlot(2)} .pwr`);
    await f.until(`breadmix.mock.state.tracks[0].inserts[1].bypass === true`, "bypassed");
    await shows(`[document.querySelector("#fxEditor .fxpow").textContent, document.querySelector("${kickSlot(2)}").classList.contains("byp"), document.getElementById("fxEditor").classList.contains("byp")]`, ["BYPASSED", true, true], "shown as bypassed");
    is(await sent("insert_bypass"), [{ strip: "track", id: kick, slot: 1, bypass: true }], "insert_bypass");
    await f.shot(join(shots, "insert-bypassed.png"));
    await f.click("#fxEditor .fxpow");
    await f.until(`breadmix.mock.state.tracks[0].inserts[1].bypass === false && document.querySelector("${kickSlot(2)} .pwr").classList.contains("on")`, "on again");
    await f.eval(`breadmix.mock.ops.insert_param({ strip: "track", id: ${kick}, slot: 1, param: 6, value: 80 })`);
    await shows(`document.querySelector('${knob("mix")} .kvalue').textContent`, "80 %", "another page's change");
    const now = `document.querySelector('${knob("threshold")} svg.knob').getAttribute("aria-valuetext")`;
    await f.drag(`${knob("threshold")} svg.knob`, 0, -12, { release: false });
    await sleep(100);
    const held = await f.eval(now);
    await f.eval(`breadmix.mock.ops.insert_param({ strip: "track", id: ${kick}, slot: 1, param: 0, value: -50 })`);
    await sleep(200);
    is(await f.eval(now), held, "the held knob");
    await f.release();
    await f.until(`breadmix.store.value("track:${kick}:fx:1:compressor:0") === -50 && ${now} === "−50.0 dB"`, "the other page's value after letting go");
  });
  await step("inserts: replace, remove; the editor stays on the slot", async () => {
    ok(await button("Replace…"), "Replace…");
    await f.until(`document.querySelectorAll("#fxEditor .fxpick").length === 5 && document.querySelector('#fxEditor .fxpick[data-type="compressor"]').disabled`, "the list, the effect there now not to choose");
    ok(await button("Cancel"), "Cancel");
    await f.until(`document.querySelectorAll("#fxEditor .kn").length === 7`, "back to the controls");
    await button("Replace…");
    await f.click(`#fxEditor .fxpick[data-type="limiter"]`);
    await f.until(`breadmix.mock.state.tracks[0].inserts[1].type === "limiter" && document.querySelector("#fxEditor .dname").textContent === "Limiter" && !!document.querySelector('${knob("ceil")}')`, "replaced");
    is(await daemon("tracks[0].inserts[1].params"), [0, -1, 100, 1, 1.5], "with its defaults");
    await f.until(`document.querySelector('${knob("rel")}').classList.contains("off")`, "the release dimmed: it does nothing with auto release on");
    await button("Remove");
    await f.until(`!!document.querySelector("dialog[open]")`, "asked first");
    await f.click("dialog .btn.active");
    await f.until(`breadmix.mock.state.tracks[0].inserts[1] === null && document.querySelector("${kickSlot(2)}").classList.contains("free") && document.querySelectorAll("#fxEditor .fxpick").length === 5 && !document.getElementById("fxEditor").hidden`, "removed, the list again");
  });
  await step("inserts: slot buttons, the graphs' points and splits, a bus and the master", async () => {
    await f.click("#fxEditor .fxnav button:nth-child(1)");
    await f.until(`document.querySelector("#fxEditor .dname").textContent === "Filter" && !!document.querySelector("#fxEditor .chart circle.dot")`, "the filter of slot 1");
    await f.eval("breadmix.mock.received.length = 0");
    const dot = await f.eval(`(() => { const r = document.querySelector("#fxEditor .chart circle.dot").getBoundingClientRect(); return [Math.round(r.x + r.width / 2), Math.round(r.y + r.height / 2)]; })()`);
    await f.drag(dot, 120, 0, { steps: 12 });
    await sleep(120);
    const lc = await daemon("tracks[0].inserts[0].params[1]");
    ok(lc > 50, `the low cut moved to ${lc} Hz`);
    const list = await sent("insert_param");
    ok(list.length >= 2 && list.every((m) => m.param === 1 || m.param === 2) && list.filter((m) => m.param === 1).at(-1).value === lc, `sent ${JSON.stringify(list)}`);
    await shows(`document.querySelector('${knob("lc_f")} .kvalue').textContent`, `${+lc.toFixed(lc >= 100 ? 0 : 1)} Hz`, "the knob follows the point");
    await f.shot(join(shots, "insert-filter.png"));
    await f.click(`${slot("#buses .strip:first-of-type", 1)} .fxopen`);
    await f.until(`document.querySelector("#fxEditor .dpath").textContent === "Bus 1 · insert 1" && document.querySelectorAll("#fxEditor .fxpick").length === 5`, "the bus's empty slot");
    await f.click(`#fxEditor .fxpick[data-type="multiband"]`);
    await f.until(`breadmix.mock.state.buses[0].inserts[0]?.type === "multiband" && !!document.querySelector("#fxEditor .chart rect.grip") && document.querySelectorAll("#fxEditor .bandrow").length === 3`, "the bands");
    await sleep(100);
    const grip = await f.eval(`(() => { const r = document.querySelector("#fxEditor .chart rect.grip").getBoundingClientRect(); return [Math.round(r.x + r.width / 2), Math.round(r.y + r.height / 2) + 30]; })()`);
    await f.drag(grip, 40, 0, { steps: 10 });
    await sleep(120);
    ok(await daemon("buses[0].inserts[0].params[0]") > 150, `split ${await daemon("buses[0].inserts[0].params[0]")}`);
    await f.shot(join(shots, "insert-multiband.png"));
    await f.click(`${slot("#master", 1)} .fxopen`);
    await f.until(`document.querySelector("#fxEditor .dname").textContent === "Glue compressor"`, "the master's glue");
    await f.eval(`[...document.querySelectorAll('#fxEditor .seg[data-param="ratio"] button')].find((b) => b.textContent === "4:1").click()`);
    await f.until("breadmix.mock.state.master.inserts[0].params[1] === 1", "ratio 4:1");
    is(await sent("insert_set").then((l) => l.at(-1)), { strip: "bus", id: await daemon("buses[0].id"), slot: 0, type: "multiband" }, "the bus by its id");
    is(await sent("insert_param").then((l) => l.at(-1)), { strip: "master", id: 0, slot: 0, param: 1, value: 1 }, "the master is id 0");
    await f.shot(join(shots, "insert-glue.png"));
  });
  // (the driver's Enter does not activate a button: activeElement.click() is the click a key makes, detail 0)
  await step("inserts: keys: Enter on a slot opens the editor, Tab moves inside it, Escape closes it and gives the focus back", async () => {
    await f.key("Escape");
    await f.until(`document.getElementById("fxEditor").hidden && !document.body.classList.contains("fxed-open")`, "closed");
    const open = `${slot("#tracks .strip:nth-of-type(2)", 1)} .fxopen`;
    await f.eval(`document.querySelector("${open}").focus()`);
    await f.eval("document.activeElement.click()");
    await f.until(`!document.getElementById("fxEditor").hidden && document.activeElement?.dataset.type === "filter"`, "the editor, focus on its first effect");
    await f.key("\uE014");                                                         // ArrowRight
    is(await f.eval("document.activeElement.dataset.type"), "glue", "arrow keys between the effects");
    await f.key("\uE004");                                                         // Tab
    is(await f.eval(`[document.activeElement.dataset.type, breadmix.views.current]`), ["limiter", "mixer"], "Tab, inside the editor");
    await f.eval("document.activeElement.click()");
    await f.until(`breadmix.mock.state.tracks[1].inserts[0]?.type === "limiter" && !!document.querySelector('${knob("ceil")}')`, "chosen with the keyboard");
    await f.key("Escape");
    await f.until(`document.getElementById("fxEditor").hidden && document.activeElement === document.querySelector("${open}")`, "closed, the focus on the slot");
  });
  await step("inserts: the learn bar and the toasts stay above the editor; it goes with its strip", async () => {
    await f.click(`${kickSlot(1)} .fxopen`);
    await f.until(`!document.getElementById("fxEditor").hidden`);
    await f.eval("breadmix.learn.setMode(true)");
    await f.eval(`breadmix.run("insert_set", { strip: "track", id: 999, slot: 0, type: "glue" }, "Insert")`);
    await f.until(`!!document.querySelector(".toast.error")`, "the error");
    const ed = await rect("#fxEditor"), bar = await rect("#learnBar"), t = await rect(".toast.error");
    ok(bar.bottom <= ed.top && t.bottom <= ed.top && t.bottom <= bar.top, `learn bar ${bar.bottom}, toast ${t.bottom}, editor ${ed.top}`);
    await f.eval("breadmix.learn.setMode(false)");
    const { id: tmp } = await f.eval(`breadmix.mock.ops["track.add"]({ name: "Temp" })`);
    await f.eval(`breadmix.mock.ops.insert_set({ strip: "track", id: ${tmp}, slot: 3, type: "glue" })`);
    await f.until(`document.querySelectorAll("#tracks .strip").length === 9 && !!document.querySelector("#tracks .strip:nth-of-type(9) .fxslot:nth-child(4) .pwr")`, "the new strip's glue");
    await f.eval(`document.querySelector("#tracks .strip:nth-of-type(9)").scrollIntoView()`);
    await f.click(`${slot("#tracks .strip:nth-of-type(9)", 4)} .fxopen`);
    await f.until(`document.querySelector("#fxEditor .dpath").textContent === "Temp · insert 4"`);
    await f.eval(`breadmix.mock.ops["track.remove"]({ id: ${tmp} })`);
    await f.until(`document.querySelectorAll("#tracks .strip").length === 8 && document.getElementById("fxEditor").hidden`, "closed with its strip");
    await f.eval(`document.getElementById("mixer").scrollLeft = 0`);
  });
  await step("inserts: a lost connection: the editor waits, then shows what changed meanwhile", async () => {
    await f.click(`${kickSlot(1)} .fxopen`);
    await f.until(`!!document.querySelector('${knob("lc_f")}')`);
    await f.eval("breadmix.mock.down = true, breadmix.mock.drop(), 1");
    await f.until(`document.getElementById("fxEditor").inert && !document.getElementById("banner").hidden`, "offline");
    await f.eval(`(() => { const m = breadmix.mock; m.state.tracks[0].inserts[0].params[1] = 80; m.state.tracks[0].inserts[2] = { type: "limiter", bypass: true, params: [0, -3, 100, 0, 1.5] }; m.state.rev++; m.down = false; })()`);
    await f.until(`!document.getElementById("fxEditor").inert`, "reconnected", 8000);
    await shows(`[document.getElementById("fxEditor").hidden, document.querySelector('${knob("lc_f")} .kvalue').textContent, document.querySelector("${kickSlot(3)}").classList.contains("byp"), document.querySelector("${kickSlot(3)} .fxname").textContent]`, [false, "80 Hz", true, "Limiter"], "resynchronised");
    await f.key("Escape");
    await f.until(`document.getElementById("fxEditor").hidden`);
  });

  await step("MIDI learn: click, wait, bind, badge, list, clear", async () => {
    await f.click('.tab[data-tab="midi"]');
    await f.click("#learnMode");
    const sel = await ctl(3, "pan"), tag = `[data-tag="track:${await id(3)}:pan"]`;
    await f.click(sel);
    await f.until(`document.querySelector('${sel}').classList.contains("learning")`);
    ok(await f.eval(`!document.getElementById("learnBadge").hidden && document.getElementById("learnBarText").textContent.includes("move a controller")`), "waiting is shown");
    await f.shot(join(shots, "midi-learn.png"));
    await f.until(`!!document.querySelector('${tag}').dataset.maps`, "the badge");
    is(await f.eval(`document.querySelector('${tag}').dataset.maps`), "CC1", "badge");
    for (const [n, p] of [[4, "mute"], [4, "solo"], [4, "gain"], [4, `send:${await daemon("buses[1].id")}`]]) {
      const s = await ctl(n, p);
      await f.click(s);
      await f.until(`!!document.querySelector('[data-tag="track:${await id(n)}:${p}"]').dataset.maps`, `badge on ${p}`);
    }
    is(await daemon("tracks[4].mute"), false, "the click on M in learn mode must not mute");
    is(await f.eval(`document.querySelectorAll("#mapList .prow").length`), 7, "mappings listed");
    await f.click("#learnMode");
    await sleep(100);
    await f.shot(join(shots, "midi-mapped.png"));
    await f.eval("breadmix.mock.autoMidi = false");
    await f.click(sel, { button: 2 });
    await f.click(".popover .mitem:nth-of-type(1)");                                // Learn MIDI from the menu
    await f.until(`document.querySelector('${sel}').classList.contains("learning")`);
    await f.key("Escape");
    await f.until(`breadmix.mock.learn === null && !document.querySelector(".learning")`, "Escape cancels");
    await f.click(sel, { button: 2 });
    await f.click(".popover .mitem:nth-of-type(2)");                                // Remove mapping
    await f.until(`!document.querySelector('${tag}').dataset.maps`, "badge gone");
    await f.eval(`breadmix.mock.controller("mock:nanoKONTROL2:0", 0, 0, 127)`);
    await f.until(`breadmix.store.value("track:${await id(0)}:gain") === 12`, "a mapped controller moves its fader");
  });

  await step("LIVE: the mixer only, no take selected", async () => {
    await f.click('.tab[data-tab="session"]');
    await shows(`[breadmix.store.transport.take, document.getElementById("viewArrange").disabled, document.getElementById("modeTake").textContent, document.querySelectorAll("#takeList .take.sel").length]`, [0, true, "TAKE", 0], "LIVE");
    await f.eval("document.activeElement?.blur()");
    await f.key("v");
    ok(await f.eval(`document.getElementById("arrange").hidden`), "V opened the arrangement in LIVE");
    await f.click("#modeTake");
    await f.until(`breadmix.store.transport.take === 3 && !document.getElementById("viewArrange").disabled && document.querySelectorAll("#takeList .take.sel").length === 1`, "the newest take");
    await f.click("#viewArrange");
    await f.click("#modeLive");
    await f.until(`breadmix.store.transport.take === 0 && document.getElementById("arrange").hidden && !document.querySelector("#takeList .take.sel")`, "LIVE again, without the arrangement");
    await f.click("#modeTake");
    await f.until(`!document.getElementById("arrange").hidden`, "the view from before");
    await f.click("#viewMixer");
    await f.click("#modeLive");
    await f.until("breadmix.store.transport.take === 0");
    await f.shot(join(shots, "live.png"));
  });

  await step("record: unmistakable, the clock runs, strips are locked, errors are shown", async () => {
    await f.click("#rec");
    await f.until(`document.body.classList.contains("recording")`);
    await sleep(1300);
    ok(/^0:00:01\.\d$/.test(await f.eval(`document.getElementById("time").textContent`)), "clock");
    ok((await f.eval("document.title")).startsWith("● REC 0:00:01"), "title");
    is(await f.eval(`document.getElementById("recTag").textContent`), "RECORDING TAKE 4", "tag");
    await shows(`[document.querySelector("#takeList .take.sel .slotname").textContent, document.getElementById("modeLive").disabled, document.getElementById("modeLive").title, document.getElementById("modeTake").classList.contains("sel"), document.getElementById("arrange").hidden]`,
      ["Take 4", true, "Can't go to LIVE while recording: stop first", true, true], "the new take is selected");
    await f.click("#addTrack");
    await f.until(`[...document.querySelectorAll(".toast.error")].some((t) => t.textContent.includes("not while recording"))`, "the error toast");
    await f.shot(join(shots, "recording.png"));
    await f.eval(`breadmix.mock.tr.frame = 48000 * (27 * 3600 + 59 * 60 + 58)`);
    await sleep(120);
    ok((await f.eval(`document.getElementById("time").textContent`)).startsWith("27:59:58"), "a long take");
    await f.shot(join(shots, "recording-28h.png"));
    await f.click("#stop");
    await f.until(`!document.body.classList.contains("recording") && breadmix.store.takes.length === 4`);
    is(await f.eval(`[document.getElementById("take").value, document.querySelector("#takeList .take.sel .slotname").textContent, breadmix.store.mode]`), ["4", "Take 4", "take"], "the new take is selected");
  });
  await step("play: take list, seek line, typed position, the faders stay, stop", async () => {
    await f.click('.tab[data-tab="session"]');
    await f.click("#takeList .take:nth-child(3) .slotrow");                        // newest first: take 2
    await f.until(`breadmix.store.transport.take === 2 && document.body.classList.contains("takemode") && !document.getElementById("arrange").hidden`, "take 2 and its mix, in the arrangement view");
    await f.click("#viewMixer");
    ok(await f.eval("document.getElementById('take').offsetParent === null"), "choosing a take is nothing for the mixer view");
    const len = await f.eval("breadmix.store.transport.length"), r = await f.eval(`document.getElementById("seek").getBoundingClientRect()`);
    await f.click([Math.round(r.x + r.width / 2), Math.round(r.y + r.height / 2)]);
    await f.until(`Math.abs(breadmix.mock.tr.frame / ${len} - 0.5) < 0.002`, "seek by click");
    await f.click("#time"); await f.type("1:02:03"); await f.key("Enter");
    await f.until("breadmix.mock.tr.frame === 48000 * 3723", "seek by typing");
    await f.click("#play");
    await f.until(`document.body.classList.contains("playing")`);
    await shows(`[document.getElementById("modeLive").disabled, document.getElementById("modeLive").title]`, [true, "Can't go to LIVE while playing: stop first"], "no LIVE while playing");
    await f.eval("document.activeElement?.blur()");
    await f.key("t");
    const a = await f.eval(`breadmix.store.values.get("track:${await id(0)}:gain")`);
    await sleep(700);
    ok(a === await f.eval(`breadmix.store.values.get("track:${await id(0)}:gain")`), "a fader of the live mixer moved with the take");
    ok(await f.eval(`breadmix.store.transport.take === 2 && document.body.classList.contains("takemode")`), "T went to LIVE while playing");
    ok((await f.eval(`document.getElementById("time").textContent`)).startsWith("1:02:0"), "clock");
    await f.shot(join(shots, "playing.png"));
    await f.click("#auto"); await f.until("breadmix.mock.tr.automation === false");
    await f.click("#stop"); await f.until("breadmix.store.transport.state === 'stopped'");
    await f.eval(`(() => { const t = document.getElementById("take"); t.value = "3"; t.dispatchEvent(new Event("change")); })()`);
    await f.until("breadmix.store.transport.take === 3");
    await f.click("#play");
    await f.until(`[...document.querySelectorAll(".toast.error")].some((t) => t.textContent.includes("44100"))`, "a take of another rate is refused");
    await f.click("#auto"); await f.until("breadmix.mock.tr.automation === true");
    await f.click("#modeLive");
  });
  await step("LIVE / TAKE: the take's mix moves and is edited, the live one stays; back to recorded", async () => {
    const g = `track:${await id(1)}:gain`, m = `track:${await id(1)}:mute`, sel = await ctl(1, "gain"), mute = await ctl(1, "mute");
    const on = `document.querySelector('${mute}').classList.contains("on")`, thumb = `document.querySelector('${sel} .fthumb').style.transform`, live = await daemon("tracks[1].gain"), liveMute = await daemon("tracks[1].mute");
    const text = (n) => f.eval(`document.getElementById("${n}").textContent`);
    await f.click("#takeList .take:nth-child(3) .slotrow");
    await f.until(`document.body.classList.contains("takemode") && breadmix.store.transport.take === 2`, "the take's mix");
    await f.click("#viewMixer");
    is([await text("modeTake"), await text("takeBarText"), await f.eval(`document.getElementById("takeReset").disabled`)], ["TAKE", "Take 2: the recorded mix", true], "the bar");
    await shows(`[...document.querySelectorAll("#tracks .mb.arm, #tracks .mb.mst, #tracks .sletter")].every((b) => b.disabled) && !document.querySelector('${mute}').disabled`, true, "what a take does not have is locked");
    await f.click("#play");
    await f.until(`document.body.classList.contains("playing")`);
    await sleep(200);
    const a = await f.eval(thumb);
    await sleep(700);
    ok(a !== await f.eval(thumb), "the take's fader does not move");
    await f.click(mute);
    await f.until(`breadmix.mock.edits.get(2).get("${m}") === 1 && ${on}`, "the take's mute");
    is([await daemon("tracks[1].mute"), await daemon("tracks[1].gain")], [liveMute, live], "the live strip");
    await f.drag(sel, 0, -30, { steps: 10 });
    await sleep(120);
    const mine = await f.eval(`breadmix.mock.edits.get(2).get("${g}")`), b = await f.eval(thumb);
    ok(typeof mine === "number", "the take's fader was not set");
    await sleep(500);
    await shows(`[${thumb}, breadmix.store.value("${g}")]`, [b, mine], "an edited fader stays where it was put");
    is(await text("takeBarText"), "Take 2: 2 changes to the recorded mix", "the bar");
    await shows(`document.querySelector('${sel}').classList.contains("edited") && document.querySelector('${mute}').classList.contains("edited")`, true, "the marks");
    await f.shot(join(shots, "take-mode.png"));
    await f.eval(`breadmix.mock.change({ t: "track", id: ${await id(1)}, p: "gain" }, -41)`);
    await sleep(100);
    is(await f.eval(`breadmix.store.value("${g}")`), mine, "a controller moved the take");
    await f.click("#stop"); await f.until("breadmix.store.transport.state === 'stopped'");
    await f.eval("document.activeElement?.blur()");
    await f.key("t");
    await f.until(`!document.body.classList.contains("takemode") && breadmix.store.value("${g}") === -41`, "LIVE");
    await shows(`[${on}, document.getElementById("takeBar").hidden, document.querySelectorAll(".edited").length]`, [liveMute, true, 0], "LIVE");
    await f.click("#modeTake");
    await f.until(on, "the take's mute again");
    await f.click(sel, { button: 2 });
    await f.eval(`[...document.querySelectorAll(".popover .mitem")].find((b) => b.textContent === "Back to the recorded value").click()`);
    await f.until(`!breadmix.mock.edits.get(2).has("${g}") && !document.querySelector('${sel}').classList.contains("edited")`, "one change taken back");
    await f.click("#takeReset");
    await f.until("breadmix.mock.edits.get(2).size === 0 && breadmix.store.edited.size === 0", "all taken back");
    // a recording is of the live mix
    await f.click("#rec");
    await f.until(`document.body.classList.contains("recording") && !document.body.classList.contains("takemode") && breadmix.store.mode === "live"`, "the live mix while recording");
    await f.click("#stop"); await f.until("breadmix.store.transport.state === 'stopped'");
    await f.click("#viewArrange");
    await f.until("breadmix.arrange.rows.length > 0 && breadmix.arrange.store.layout.takes.length > 2", "the arrangement");
    await sleep(300);
    const at = await f.eval(`(() => { const a = breadmix.arrange, r = document.getElementById("arrView").getBoundingClientRect(); return [Math.round(r.x + a.win.x(a.length / 2)), Math.round(r.y + 20)]; })()`);
    await f.click(at);
    await f.until(`document.body.classList.contains("takemode") && breadmix.arrange.sel.ids().length === 1`, "a click on a clip selects it");
    await f.click("#viewMixer");
    await f.click("#modeLive");
    await f.until("breadmix.store.transport.take === 0");
  });

  await step("AUTOMATION: a lane is muted and its control is the live one; the button takes the mutes back; off keeps controllers out of LIVE", async () => {
    const g = `track:${await id(0)}:gain`, lane = `.alane[data-lane="${g}"] .lmute`, auto = (c) => f.eval(`document.getElementById("auto").classList.contains("${c}")`);
    await f.eval(`breadmix.mock.change({ t: "track", id: ${await id(0)}, p: "gain" }, -10, "ui")`);
    await f.eval("breadmix.modes.openTake(2)");
    await f.until(`breadmix.store.transport.take === 2`, "a take");
    await f.click("#viewArrange");
    await f.until("breadmix.arrange.rows.length > 0", "the arrangement");
    if (!(await f.eval(`!!document.querySelector('${lane}')`))) await f.click("#arrAuto");
    await f.until(`!!document.querySelector('${lane}')`, "the lane's M");
    await f.click(lane);
    await f.until(`breadmix.mock.muted.has("${g}") && document.querySelector('${lane}').classList.contains("on")`, "the lane muted");
    ok(await auto("some") && !(await auto("on")), "AUTOMATION shows that lanes are muted");
    await shows(`[breadmix.store.value("${g}"), breadmix.store.wire("${g}")]`, [-10, g], "the muted lane's control is the live one");
    await f.until(`document.querySelector('.alane[data-lane="${g}"] .aval').textContent.startsWith("−10.0") || document.querySelector('.alane[data-lane="${g}"] .aval').textContent.startsWith("-10.0")`, "the lane shows the live value");
    await f.shot(join(shots, "lane-muted.png"));
    await f.click("#auto");
    await f.until(`breadmix.mock.muted.size === 0 && breadmix.mock.tr.automation && !document.querySelector('${lane}').classList.contains("on")`, "every lane heard again");
    ok(await auto("on") && !(await auto("some")), "AUTOMATION on");
    await f.click("#auto");
    await f.until(`!breadmix.mock.tr.automation && breadmix.store.wire("${g}") === "${g}"`, "off: the controls are the live ones");
    ok(await f.eval(`document.querySelector('${lane}').disabled`), "no lane to mute with AUTOMATION off");
    await f.click("#viewMixer");
    await f.click("#modeLive");
    await f.until("breadmix.store.transport.take === 0");
    await f.eval(`breadmix.mock.controller("mock:nanoKONTROL2:0", 0, 0, 127)`);
    await sleep(300);
    is(await f.eval(`breadmix.store.value("${g}")`), -10, "a controller moved the mixer in LIVE with AUTOMATION off");
    await f.click("#auto");
    await f.until("breadmix.mock.tr.automation");
    await f.eval(`breadmix.mock.controller("mock:nanoKONTROL2:0", 0, 0, 127)`);
    await f.until(`breadmix.store.value("${g}") === 12`, "a controller moves the mixer again");
  });

  await step("audio panel: cards, clock master, rate, block; a refused change keeps the draft", async () => {
    await f.click('.tab[data-tab="audio"]');
    await sleep(150);
    await f.shot(join(shots, "audio-panel.png"));
    is(await f.eval(`[...document.querySelectorAll(".devcard")].map((c) => c.querySelector(".seg .sel").textContent)`), ["Clock master", "Input", "Off"], "roles");
    await f.click(".devcard:nth-child(2) .seg button:nth-child(3)");
    await f.eval(`(() => { const s = document.querySelectorAll("#aFormat select"); s[0].value = "96000"; s[0].dispatchEvent(new Event("change")); s[2].value = "128"; s[2].dispatchEvent(new Event("change")); })()`);
    ok(await f.eval(`!document.getElementById("aDirty").hidden`), "marked as not applied");
    await f.eval(`document.getElementById("aApply").click()`);
    await f.until("breadmix.mock.state.engine.sample_rate === 96000");
    is(await daemon("engine.master.device"), "mock:UMC1820:0", "clock master");
    is(await daemon("engine.extra.map((x) => x.device)"), ["mock:Scarlett18i20:0"], "the old master goes on as an input");
    await f.until(`document.getElementById("aDirty").hidden`);
    await f.eval(`document.querySelector(".devcard:nth-child(3) .seg button:nth-child(2)").click()`);
    await f.eval(`document.getElementById("aApply").click()`);
    await f.until(`[...document.querySelectorAll(".toast.error")].some((t) => t.textContent.includes("in use by another program"))`, "busy device");
    ok(await f.eval(`!document.getElementById("aDirty").hidden`), "draft kept");
    await f.eval(`document.getElementById("aRevert").click()`);
    await f.click("#engToggle"); await f.until("!breadmix.store.state.engine.running");
    await f.until(`document.querySelector("#sEngine b").textContent === "Stopped"`);
    await f.click("#rec");
    await f.until(`[...document.querySelectorAll(".toast.error")].some((t) => t.textContent.includes("engine is not running"))`);
    await f.click("#engToggle"); await f.until("breadmix.store.state.engine.running");
  });
  await step("sessions: new (with an error first), undo, redo, open, close", async () => {
    await f.click('.tab[data-tab="session"]');
    await f.click("#sNew");
    await sleep(60);
    await f.type("Album sketches"); await f.key("Enter");
    await f.until(`document.querySelector("dialog .derr").textContent.includes("already holds")`, "exists");
    await f.shot(join(shots, "session-new.png"));
    await f.eval(`document.querySelector("dialog input").select()`);
    await f.type("Test session"); await f.key("Enter");
    await f.until(`breadmix.store.state.session.name === "Test session" && !document.querySelector("dialog")`);
    await f.until(`!document.querySelector("#sAutosave").hidden && document.querySelector("#sUndo").disabled`);
    const original = await f.eval('breadmix.store.values.get("master:0:gain")');
    const edited = original === -12 ? -6 : -12;
    await f.eval(`breadmix.client.call("param", { t: "master", p: "gain", v: ${edited} })`);
    await f.until(`!document.querySelector("#sUndo").disabled`);
    await f.click("#sUndo");
    await f.until(`breadmix.store.values.get("master:0:gain") === ${original} && !document.querySelector("#sRedo").disabled`);
    await f.click("#sRedo");
    await f.until(`breadmix.store.values.get("master:0:gain") === ${edited}`);
    await f.click("#sOpen");
    await f.until(`document.querySelectorAll(".sesslist .slotrow").length === 4`);
    await f.shot(join(shots, "session-open.png"));
    await f.click(".sesslist .slotrow:nth-child(4)");
    await f.until(`breadmix.store.state.session.name === "Live at the bakery"`);
    await f.until(`[...document.querySelectorAll(".toast.warning")].some((t) => t.textContent.includes("repaired"))`, "the notice");
    await f.click("#sClone");
    ok(await f.eval(`!document.querySelector('dialog input[type=checkbox]').checked`), "takes are optional");
    await f.click('dialog input[type=checkbox]');
    await f.eval(`(() => { const i = document.querySelector("dialog input"); i.focus(); i.select(); })()`);
    await f.type("Album sketches"); await f.key("Enter");
    await f.until(`document.querySelector("dialog .derr")?.textContent.includes("already")`, "clone collision");
    await f.eval(`document.querySelector("dialog input").select()`);
    await f.type("Bakery copy"); await f.key("Enter");
    await f.until(`[...document.querySelectorAll(".toast")].some((t) => t.textContent === "Session cloned: Bakery copy")`);
    await f.until(`breadmix.store.state.session.name === "Live at the bakery" && !document.querySelector("dialog")`);
    await f.click("#sOpen");
    await f.until(`[...document.querySelectorAll(".sesslist .slotname")].some((row) => row.textContent === "Bakery copy")`);
    await f.eval(`[...document.querySelectorAll(".sesslist .slotname")].find((row) => row.textContent === "Bakery copy").click()`);
    await f.until(`breadmix.store.state.session.name === "Bakery copy" && breadmix.store.takes.length === 1`);
    await f.click("#sClose");
    await f.until(`!breadmix.store.state.session.open && document.getElementById("sessionName").textContent === "No session open"`);
    await f.until(`document.querySelectorAll("#tracks .strip").length === 0 && document.querySelectorAll("#buses .strip").length === 2`, "the default mixer");
    is(await f.eval(`[breadmix.store.state.tracks.length, breadmix.store.state.buses.map((b) => b.name), breadmix.store.state.master.gain]`), [0, ["Bus 1", "Bus 2"], 0], "no tracks, the default buses");
  });
  await step("sessions folder: chosen on the daemon's disk, used by New and Open", async () => {
    const pick = "dialog:last-of-type", row = (path) => `${pick} .folders .slotrow[title="${path}"]`;
    const showing = (path) => f.until(`document.querySelector("${pick} .pathrow input")?.value === ${JSON.stringify(path)} && !document.querySelector("${pick} .folders.busy")`, `the picker at ${path}`);
    await shows(`document.getElementById("sRootDir").textContent`, "/home/user/BreadMix", "the folder in the panel");
    await f.click("#sRoot");
    await showing("/home/user/BreadMix");
    ok(await f.eval(`document.querySelector('${row("/home/user/BreadMix/Album sketches")}').classList.contains("session")`), "sessions are marked");
    await f.click(`${pick} .pathrow .btn`);                                         // Up
    await showing("/home/user");
    is(await f.eval(`[...document.querySelectorAll("${pick} .folders .slotname")].map((n) => n.textContent)`), ["BreadMix", "Documents", "Music"], "hidden folders left out, by name");
    await f.click(row("/home/user/Music"));
    await showing("/home/user/Music");
    await f.click(row("/home/user/Music/Stems"));
    await showing("/home/user/Music/Stems");
    await f.shot(join(shots, "session-folder.png"));
    await f.click(`${pick} .btn.primary`);
    await f.until(`breadmix.store.state.session.root === "/home/user/Music/Stems" && document.getElementById("sRootDir").textContent === "/home/user/Music/Stems" && !document.querySelector("dialog")`);

    // New, in a folder typed into the picker
    await f.click("#sNew");
    await f.click("dialog .pathrow .mini");
    await showing("/home/user/Music/Stems");
    await f.eval(`document.querySelector("${pick} .pathrow input").select()`);
    await f.type("/nowhere"); await f.key("Enter");
    await f.until(`document.querySelector("${pick} .derr").textContent === "there is no such folder"`, "a folder that is not there");
    await f.eval(`document.querySelector("${pick} .pathrow input").select()`);
    await f.type("/mnt/takes"); await f.key("Enter");
    await showing("/mnt/takes");
    await f.click(`${pick} .btn.primary`);
    await f.until(`document.querySelectorAll("dialog").length === 1 && document.querySelector("dialog .path").textContent === "/mnt/takes"`);
    await f.eval(`document.querySelector("dialog input").select()`);
    await f.type("Gig"); await f.key("Enter");
    await f.until(`breadmix.store.state.session.dir === "/mnt/takes/Gig" && !document.querySelector("dialog")`);

    // Open, from another folder: a click on a session opens it
    await f.click("#sOpen");
    await f.until(`document.querySelector("dialog .pempty")?.textContent === "No sessions here yet."`, "none in the new folder");
    await f.click("dialog .dbtns .btn");
    await showing("/home/user/Music/Stems");
    await f.eval(`document.querySelector("${pick} .pathrow input").select()`);
    await f.type("/home/user/BreadMix"); await f.key("Enter");
    await showing("/home/user/BreadMix");
    await f.click(row("/home/user/BreadMix/Album sketches"));
    await f.until(`breadmix.store.state.session.name === "Album sketches" && !document.querySelector("dialog")`);
    await f.eval(`breadmix.run("session.root", { dir: "/home/user/BreadMix" }, "x")`);
    await f.until(`document.getElementById("sRootDir").textContent === "/home/user/BreadMix"`);
    await f.click("#sClose");
    await f.until("!breadmix.store.state.session.open");
  });
  await step("status panel", async () => {
    await f.eval("breadmix.mock.xruns = 3, breadmix.mock.dropped = 512, breadmix.mock.freeBytes = 4e8, 1");
    await f.click("#sCpu");
    await f.until(`document.querySelector("#sXrun b").textContent === "3" && document.getElementById("sXrun").classList.contains("warn") && document.getElementById("sDrop").classList.contains("warn")`);
    await f.shot(join(shots, "status-panel.png"));
  });

  await step("connection lost: banner, controls off, automatic reconnect with a full resync", async () => {
    await f.eval("breadmix.mock.down = true, breadmix.mock.drop(), 1");
    await f.until(`!document.getElementById("banner").hidden && document.getElementById("mixer").inert`);
    await f.shot(join(shots, "offline.png"));
    await f.eval(`breadmix.mock.state.buses[0].name = "Changed meanwhile", breadmix.mock.state.buses[0].gain = -33, breadmix.mock.state.rev++, breadmix.mock.down = false, 1`);
    await f.until(`document.getElementById("banner").hidden && !document.getElementById("mixer").inert`, "reconnected", 8000);
    await shows(`[document.querySelector("#buses .sname").textContent, document.querySelector("#buses .fadfoot input").value]`, ["Changed meanwhile", "−33.0"], "resynchronised");
  });

  // ---- many strips, other sizes
  await load("tracks=32", 1920, 1080);
  await sleep(600);
  await f.shot(join(shots, "desktop-32-tracks.png"));
  await step("32 tracks: the mixer scrolls, buses and master stay", async () => {
    const at = `[document.querySelector(".strip.master").getBoundingClientRect().right, document.querySelector("#buses .strip").getBoundingClientRect().left]`, a = await f.eval(at);
    await f.eval(`document.getElementById("mixer").scrollLeft = 900`);
    await sleep(100);
    is(await f.eval(at), a, "pinned");
    ok(await f.eval(`document.getElementById("mixer").scrollLeft`) === 900, "scrolled");
  });
  await step("32 tracks with automation: frame rate, no DOM nodes added or removed by meter frames", async () => {
    await f.eval(`document.getElementById("mixer").scrollLeft = 0`);
    await f.eval("breadmix.modes.openTake(2)");
    await f.until("breadmix.store.transport.take === 2");
    await f.click("#play");
    await f.until("breadmix.store.transport.state === 'playing'");
    const r = await f.eval(`(async () => {
      let dom = 0; const mo = new MutationObserver((l) => { for (const m of l) dom += [...m.addedNodes, ...m.removedNodes].filter((n) => n.nodeType === 1).length; });
      mo.observe(document.getElementById("mixer"), { childList: true, subtree: true });
      const gaps = []; let work = 0, last = performance.now(), ticks = 0;
      const raf = breadmix.mixer.tick.bind(breadmix.mixer), fr = breadmix.mixer.frame.bind(breadmix.mixer);
      breadmix.mixer.tick = (n, d) => { const t = performance.now(); raf(n, d); work += performance.now() - t; ticks++; };
      breadmix.mixer.frame = (x) => { const t = performance.now(); fr(x); work += performance.now() - t; };
      const end = last + 3000;
      while (last < end) { await new Promise(requestAnimationFrame); const n = performance.now(); gaps.push(n - last); last = n; }
      mo.disconnect(); gaps.sort((a, b) => a - b);
      return { fps: gaps.length / 3, p50: gaps[gaps.length >> 1], p99: gaps[Math.floor(gaps.length * 0.99)], max: gaps.at(-1), workPerFrame: work / ticks, dom };
    })()`);
    console.log(`      ${r.fps.toFixed(1)} fps, gap median ${r.p50.toFixed(1)} / 99 % ${r.p99.toFixed(1)} / max ${r.max.toFixed(1)} ms, meters ${r.workPerFrame.toFixed(2)} ms per frame`);
    is(r.dom, 0, "DOM nodes touched");
    ok(r.fps > 50, `${r.fps} fps`);
    await f.click("#stop");
  });
  for (const [name, w, h] of [["laptop", 1366, 700], ["tablet-landscape", 1024, 768], ["tablet-portrait", 768, 1024]]) {
    for (const n of [8, 32]) {
      await load(`tracks=${n}`, w, h);
      await sleep(500);
      await f.shot(join(shots, `${name}-${String(n).padStart(2, "0")}-tracks.png`));
      await step(`${name} ${w}x${h}, ${n} tracks: nothing runs out of the page`, async () => {
        const r = await f.eval(`({ bar: [...document.querySelectorAll("#bar > *, #controlsBox > *")].filter((n) => n.offsetWidth).map((n) => [n.id, Math.round(n.getBoundingClientRect().left), Math.round(n.getBoundingClientRect().right)]), side: document.body.classList.contains("side-open") && !document.body.classList.contains("drawer") ? 252 : 0, master: document.querySelector(".strip.master").getBoundingClientRect().right, fad: document.querySelector("#tracks .fader").offsetHeight, doc: document.documentElement.scrollWidth })`);
        is(r.doc, w, "page width");
        ok(r.master <= w - r.side, `master ends at ${r.master}`);
        ok(r.fad >= 120, `fader only ${r.fad} px high`);
        for (const [a, left, right] of r.bar) ok(left >= 0 && right <= w - r.side + 1, `${a} ${left}..${right} outside the bar`);
        const ends = r.bar.filter(([a]) => a && a !== "controlsBox").sort((a, b) => a[1] - b[1]);
        for (let i = 1; i < ends.length; i++) ok(ends[i][1] >= ends[i - 1][2] - 1, `${ends[i - 1][0]} and ${ends[i][0]} overlap`);
      });
    }
  }
  await step("tablet: the panel is a drawer; recording at tablet size", async () => {
    await f.click("#menu", { type: "touch" });
    await sleep(350);
    await f.shot(join(shots, "tablet-drawer.png"));
    await f.click("#scrim", { type: "touch" });
    await sleep(250);
    await f.click("#rec", { type: "touch" });
    await f.until(`document.body.classList.contains("recording")`);
    await sleep(300);
    await f.shot(join(shots, "tablet-recording.png"));
    await f.click("#stop", { type: "touch" });
  });
  await step("long press on a touch screen opens the MIDI menu", async () => {
    const menu = `document.querySelector(".popover .mitem")?.textContent === "Learn MIDI"`;
    await f.drag(await ctl(0, "gain"), 0, 0, { type: "touch", steps: 0, release: false });
    await f.until(menu, "the menu while the finger is down", 2000);
    await f.release();
    await sleep(100);
    ok(await f.eval(menu), "the menu stays when the finger is lifted");
    await f.key("Escape");
  });
  await step("inserts on a laptop: the editor fits under the mixer; its top edge sets its height, a double-click the default", async () => {
    await load("tracks=8", 1366, 700);
    await sleep(300);
    is(await f.eval(`[...document.querySelectorAll("#master .fxslot")].map((n) => n.classList.contains("free") ? "-" : "x").join("")`), "xx--", "folded: the marks");
    await f.click(`${slot("#master", 1)} .fxopen`);
    await f.until(`!document.getElementById("fxEditor").hidden && document.querySelector("#fxEditor .dname").textContent === "Glue compressor"`, "the master's glue");
    await sleep(200);
    const ed = await rect("#fxEditor"), fad = `document.querySelector("#tracks .strip .fader").offsetHeight`, f0 = await f.eval(fad);
    ok(ed.bottom <= 700 && ed.top >= 350 && f0 >= 40, `editor ${ed.top}..${ed.bottom}, fader ${f0}`);
    is(await f.eval("document.documentElement.scrollWidth"), 1366, "page width");
    await f.shot(join(shots, "insert-laptop.png"));
    await f.drag("#fxEditor .fxgrip", 0, 80, { steps: 8 });
    await sleep(150);
    const ed2 = await rect("#fxEditor");
    ok(Math.abs(ed2.height - (ed.height - 80)) <= 2 && await f.eval(fad) > f0 + 60, `dragged: ${ed.height} -> ${ed2.height}`);
    await f.click("#fxEditor .fxgrip", { count: 2 });
    await sleep(150);
    is((await rect("#fxEditor")).height, ed.height, "double-click: the default height");
  });
  await step("inserts on a phone: a tap on a mark; the editor over the mixer, scrolled, touch knobs; back", async () => {
    await load("tracks=8", 360, 640);
    await sleep(300);
    await f.click(`${kickSlot(1)} .fxopen`, { type: "touch" });
    await f.until(`!document.getElementById("fxEditor").hidden && !!document.querySelector('${knob("lc_q")}')`, "the filter");
    await sleep(200);
    const ed = await rect("#fxEditor"), bar = await rect("#bar");
    ok(Math.abs(ed.top - bar.bottom) <= 1 && ed.bottom === 640 && ed.left === 0 && ed.right === 360, `over the mixer: ${JSON.stringify(ed)}`);
    ok(await f.eval(`document.querySelector("#fxEditor .dback").offsetWidth > 0 && document.querySelector("#fxEditor .fxclose").offsetWidth === 0 && document.getElementById("fxEditor").classList.contains("narrow")`), "a way back, the narrow layout");
    is(await f.eval("document.documentElement.scrollWidth"), 360, "page width");
    await f.shot(join(shots, "insert-phone.png"));
    const k = `${knob("lc_q")} svg.knob`, q0 = await daemon("tracks[0].inserts[0].params[2]");
    await f.drag(k, 0, -6, { type: "touch", steps: 3 }); await sleep(100);
    is(await daemon("tracks[0].inserts[0].params[2]"), q0, "under the slop");
    await f.drag(k, 0, -40, { type: "touch", steps: 10 }); await sleep(100);
    ok(await daemon("tracks[0].inserts[0].params[2]") > q0 * 1.3, "dragged");
    // a long effect: the editor scrolls to its controls
    await f.click("#fxEditor .fxnav button:nth-child(3)", { type: "touch" });
    await f.until(`document.querySelectorAll("#fxEditor .fxpick").length === 5`, "the empty slot 3");
    await f.click(`#fxEditor .fxpick[data-type="multiband"]`, { type: "touch" });
    await f.until(`document.querySelectorAll("#fxEditor .bandrow").length === 3`, "the bands");
    const hi = `${knob("hi_gain")} svg.knob`;
    ok(await f.eval(`(() => { const b = document.querySelector("#fxEditor .dbody"); return b.scrollHeight > b.clientHeight; })()`), "taller than the screen");
    await f.eval(`document.querySelector('${hi}').scrollIntoView({ block: "center" })`);
    await sleep(100);
    ok(await f.eval(`document.querySelector("#fxEditor .dbody").scrollTop > 0`), "scrolled");
    await f.drag(hi, 0, -40, { type: "touch", steps: 10 }); await sleep(100);
    ok(await daemon("tracks[0].inserts[2].params[21]") > 1, "the high band's gain");
    await f.shot(join(shots, "insert-phone-bands.png"));
    await f.click("#fxEditor .dback", { type: "touch" });
    await f.until(`document.getElementById("fxEditor").hidden`, "back to the mixer");
  });
  await step("inserts in a short window: the editor covers the mixer under the bar, its controls in reach", async () => {
    await load("tracks=8", 1280, 520);
    await sleep(300);
    await f.click(`${slot("#master", 2)} .fxopen`);
    await f.until(`document.querySelector("#fxEditor .dname")?.textContent === "Limiter"`, "the master's limiter");
    await sleep(200);
    const ed = await rect("#fxEditor"), bar = await rect("#bar");
    ok(Math.abs(ed.top - bar.bottom) <= 1 && ed.bottom === 520, `over the mixer: ${JSON.stringify(ed)}`);
    const k = await rect(`${knob("ceil")} svg.knob`);
    ok(k.top >= ed.top && k.bottom <= 520, `the ceiling knob in sight: ${JSON.stringify(k)}`);
    await f.shot(join(shots, "insert-short.png"));
    await f.key("Escape");
    await f.until(`document.getElementById("fxEditor").hidden`);
  });
  await step("empty session: no tracks, stopped engine", async () => {
    await load("tracks=0&session=0&engine=0", 1366, 768);
    await sleep(300);
    await f.shot(join(shots, "empty.png"));
    ok(await f.eval(`!document.getElementById("empty").hidden`), "the hint");
  });
  await step("the console is free of errors and warnings", async () => is(f.console.filter((m) => m.level !== "info" && m.level !== "debug"), [], "console"));
} finally { await f.stop(); site.close(); }
console.log(`${passed} passed, ${failed} failed`);
process.exit(failed ? 1 : 0);
