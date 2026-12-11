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
const site = await serve(join(here, "../../web")), f = await Firefox.start();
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
  for (const end = Date.now() + ms; ; await sleep(10)) {
    const got = await f.eval(code);
    if (JSON.stringify(got) === JSON.stringify(want) || Date.now() > end) return is(got, want, what);
  }
}
const flushed = () => f.until("breadmix.client.waiting.size === 0 && [...breadmix.client.out.values()].every(p => !p.dirty)", "the client to flush");
// Read the drawn bars, not meter inputs or cached drawing coordinates.
const meterImage = (selector) => f.eval(`document.querySelector(${JSON.stringify(selector)}).toDataURL()`);
async function load(query, w, h) {
  await f.viewport(w, h);
  await f.open(`${site.url}/?mock=1&${query}`);
  await f.until("window.breadmix?.client.link === 'synced' && breadmix.store.status !== null && document.querySelectorAll('.strip').length > 0", "the page to connect");
}
// track n (from 0) as the mock daemon has it / a selector for one of its controls
// Drag far enough to cross the destination strip's centre, at the current strip width.
async function dragHeader(from, to) {
  const dx = await f.eval(`(() => {
    const mid = s => { const r = document.querySelector(s).getBoundingClientRect(); return r.x + r.width / 2; };
    return mid(${JSON.stringify(to)}) - mid(${JSON.stringify(from)});
  })()`);
  await f.drag(`${from} .shead`, Math.round(dx) + Math.sign(dx) * 8, 0, { steps: 45, ms: 2 });
}
const daemon = (expr) => f.eval(`breadmix.mock.state.${expr}`);
const id = (n) => daemon(`tracks[${n}].id`);
const ctl = async (n, p) => `[data-map="track:${await id(n)}:${p}"]`;

console.log(`${f.info.browserName} ${f.info.browserVersion}, screenshots in ${shots}`);
try {
  await load("tracks=8", 1920, 1080);
  await f.eval("localStorage.clear()");
  await load("tracks=8", 1920, 1080);
  await f.eval("new Promise((r) => requestAnimationFrame(() => requestAnimationFrame(r)))");

  await step("layout: the page fills the window, strips in order, master at the right edge", async () => {
    const r = await f.eval(`({ bar: document.getElementById("bar").getBoundingClientRect(), strips: [...document.querySelectorAll(".strip .sname")].map((n) => n.textContent), m: document.querySelector(".strip.master").getBoundingClientRect(), side: document.getElementById("side").getBoundingClientRect(), scroll: [document.documentElement.scrollHeight, document.documentElement.scrollWidth] })`);
    is([r.bar.x, r.bar.y], [0, 0], "bar");
    is(r.strips, ["Kick", "Snare top", "Snare btm", "Hat", "Tom 1", "Tom 2", "Overheads", "Room", "Bus 1", "Bus 2", "Master"], "strips");
    ok(r.m.right <= r.side.left && r.side.left - r.m.right < 20, "master beside the panel");
    is(r.scroll, [1080, 1920], "page size");
    is(await f.eval(`[".strip.track", ".strip.bus", ".strip.master", ".track .fader", ".track .fthumb"].map(s => document.querySelector(s).offsetWidth)`), [92, 100, 100, 48, 24], "compact strip and fader widths");
    is(await f.eval(`[...document.querySelector(".track .fadrow").children].map(n => n.className)`), ["vmeter", "fader", "vmeter"], "input and output flank the fader");
    const fad = await f.eval(`[...document.querySelectorAll(".fader")].map((n) => Math.round(n.getBoundingClientRect().top))`);
    is([...new Set(fad)].length, 1, `faders line up ${fad}`);
  });
  await step("meters move and the clock of the page is driven by frames", async () => {
    const pos = "#tracks .track .fadrow .vmeter:last-child";
    ok(await f.eval(`(() => { const n = document.querySelector("${pos}"); return n.height > 100 && Math.abs(n.getBoundingClientRect().height - n.height) < 1; })()`), "meter fills the fader row");
    const a = await meterImage(pos);
    await f.until(`document.querySelector("${pos}").toDataURL() !== ${JSON.stringify(a)}`, "the bars did not move", 1000);
  });
  await f.shot(join(shots, "desktop-08-tracks.png"));

  await step("fader: drag, Shift = fine, double-click = 0 dB", async () => {
    const sel = await ctl(1, "gain"), before = await daemon("tracks[1].gain"), n0 = ((before + 60) / 72) ** 2;
    await f.eval("breadmix.mock.received.length = 0");
    await f.drag(sel, 0, -30, { steps: 15 });
    await flushed();
    const after = await daemon("tracks[1].gain"), want = -60 + 72 * Math.sqrt(n0 + 30 / 150);
    ok(Math.abs(after - want) < 0.05, `${before} -> ${after}, wanted ${want}`);
    const sent = await f.eval(`breadmix.mock.received.filter((m) => m.op === "param").map((m) => m.v)`);
    ok(sent.length >= 2 && sent.length <= 15 && sent.at(-1) === after, `sent ${sent}`);
    await f.drag(sel, 0, 30, { steps: 10, shift: true });
    await flushed();
    const fine = await daemon("tracks[1].gain"), wantFine = -60 + 72 * Math.sqrt(n0 + 30 / 150 - (0.2 * 30) / 150);
    ok(Math.abs(fine - wantFine) < 0.05, `fine: ${fine}, wanted ${wantFine}`);
    await sleep(400);
    await f.click(sel, { count: 2 });
    await flushed();
    is(await daemon("tracks[1].gain"), 0, "double-click");
  });
  await step("fader: wheel, keyboard, typed value", async () => {
    const sel = await ctl(1, "gain");
    await f.wheel(sel, 100);
    await flushed();
    const w = await daemon("tracks[1].gain");
    ok(w < 0 && w > -3, `wheel: ${w}`);
    await f.eval(`document.querySelector('${sel}').focus()`);
    await f.key("ArrowUp"); await flushed();
    ok(await daemon("tracks[1].gain") > w, "ArrowUp");
    await f.key("Home"); await flushed();
    is(await daemon("tracks[1].gain"), -60, "Home");
    await f.key("ArrowUp"); await flushed();
    ok(await daemon("tracks[1].gain") > -60, "leaves the bottom");
    const box = `#tracks .strip:nth-of-type(2) .fadfoot input`;
    await f.click(box); await f.type("-7.5"); await f.key("Enter"); await flushed();
    is(await daemon("tracks[1].gain"), -7.5, "typed");
    await f.click(box); await f.type("off"); await f.key("Enter"); await flushed();
    is([await daemon("tracks[1].gain"), await f.eval(`document.querySelector("${box}").value`)], [-60, "−∞"], "off");
  });
  await step("touch: a small move does nothing, a longer one sets the value", async () => {
    const sel = await ctl(2, "gain"), v = await daemon("tracks[2].gain");
    await f.drag(sel, 0, -6, { type: "touch", steps: 3 }); await flushed();
    is(await daemon("tracks[2].gain"), v, "under the slop");
    await f.drag(sel, 0, -40, { type: "touch", steps: 10 }); await flushed();
    ok(await daemon("tracks[2].gain") > v + 2, "dragged");
  });
  await step("switches, pan and sends", async () => {
    for (const p of ["mute", "solo"]) { await f.click(await ctl(0, p)); await flushed(); is(await daemon(`tracks[0].${p}`), true, p); }
    is(await f.eval(`document.querySelectorAll("#tracks .strip.silent").length`), 7, "dimmed by solo; the soloed strip is heard though muted");
    await f.click(await ctl(0, "solo")); await flushed();
    is(await f.eval(`document.querySelectorAll("#tracks .strip.silent").length`), 1, "unsoloed: muted again");
    await f.click(await ctl(0, "solo")); await flushed();
    await f.click("#soloOff"); await f.click(await ctl(0, "mute")); await flushed();
    is(await f.eval(`document.querySelectorAll("#tracks .strip.silent").length`), 0, "nothing dimmed");
    await f.click("#tracks .strip .mb.arm"); await flushed();
    is(await daemon("tracks[0].arm"), false, "arm");
    await f.click("#tracks .strip .mb.arm");
    ok(await f.eval(`![...document.querySelectorAll("#tracks .strip button, #arrHeads button")].some((b) => b.textContent === "IN" || b.textContent === "TAKE")`), "a track has a source switch");
    await f.click("#tracks .strip .mb.mst"); await flushed();
    is(await daemon("tracks[0].to_master"), false, "to master");
    await f.click("#tracks .strip .mb.mst");
    await f.drag(await ctl(0, "pan"), 0, -45); await flushed();
    is(await daemon("tracks[0].pan"), 0.5, "pan");
    const bus = await daemon("buses[0].id");
    await f.drag(await ctl(0, `send:${bus}`), 0, -90); await flushed();
    ok(Math.abs(await daemon("tracks[0].sends[0].level") - (-60 + 72 * Math.SQRT1_2)) < 0.1, "send");
    is(await f.eval(`[...document.querySelectorAll("#tracks .strip:first-of-type .sletter")].map((b) => b.textContent).join("")`), "AB", "lettered sends");
    ok(await f.eval(`!document.querySelector("#tracks .addsend")`), "no + send on a track");
    await f.click("#tracks .strip .sletter"); await flushed();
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
    await dragHeader("#tracks .strip:nth-of-type(9)", "#tracks .strip:nth-of-type(6)");
    await f.until(`breadmix.mock.state.tracks.findIndex((t) => t.name === "Cowbell") === 5`);
    await shows(`[...document.querySelectorAll("#tracks .sname")].map((n) => n.textContent).indexOf("Cowbell")`, 5, "on screen");
    ok(await f.eval(`!document.querySelector(".popover")`), "the drag must not open the menu");
    await f.click("#tracks .strip:nth-of-type(6) .shead");
    await f.click(".popover .mitem.danger");
    await f.click("dialog .btn.active");
    await f.until(`document.querySelectorAll("#tracks .strip").length === 8`);
  });
  await step("master: output card and left/right channels from the mixer strip", async () => {
    await shows(`document.querySelector("#master .outrow").textContent`, "1+2 Scarlett 18i20 USB", "initial master output");
    await f.click("#master .outrow");
    await f.until(`document.querySelectorAll(".popover select").length === 3`, "output card, left and right selects");
    is(await f.eval(`[...document.querySelectorAll(".popover select")[0].options].map((o) => o.value)`), ["mock:Scarlett18i20:0", "mock:UMC1820:0"], "every open output card is offered");
    await f.eval(`(() => { const s = document.querySelectorAll(".popover select"); s[1].value = "2"; s[2].value = "3"; })()`);
    await f.shot(join(shots, "output-menu.png"));
    await f.click(".popover .btn.primary");
    await f.until(`JSON.stringify(breadmix.mock.state.master.outputs) === '[{"device":"mock:Scarlett18i20:0","left":2,"right":3}]'`, "left and right channels updated");
    await shows(`document.querySelector("#master .outrow").textContent`, "3+4 Scarlett 18i20 USB", "subtitle after channel change");
    // switch to another open audio card live with arbitrary left and right channels (clock master stays unchanged)
    await f.click("#master .outrow");
    await f.eval(`(() => { const s = document.querySelectorAll(".popover select"); s[0].value = "mock:UMC1820:0"; s[0].dispatchEvent(new Event("change")); s[1].value = "5"; s[2].value = "4"; })()`);
    await f.click(".popover .btn.primary");
    await f.until(`breadmix.mock.state.master.outputs[0].device === "mock:UMC1820:0" && breadmix.mock.state.master.outputs[0].left === 5 && breadmix.mock.state.master.outputs[0].right === 4`, "switched output card and channels");
    is(await daemon("engine.clock_master"), "mock:Scarlett18i20:0", "clock master unchanged by live output change");
    await shows(`document.querySelector("#master .outrow").textContent`, "6+5 UMC1820", "subtitle after card switch");
    // restore default card and 1+2 for the rest of the suite
    await f.click("#master .outrow");
    await f.eval(`(() => { const s = document.querySelectorAll(".popover select"); s[0].value = "mock:Scarlett18i20:0"; s[0].dispatchEvent(new Event("change")); s[1].value = "0"; s[2].value = "1"; })()`);
    await f.click(".popover .btn.primary");
    await f.until(`breadmix.mock.state.master.outputs[0].device === "mock:Scarlett18i20:0" && breadmix.mock.state.master.outputs[0].left === 0 && breadmix.mock.state.master.outputs[0].right === 1`, "restored default output");
    await shows(`document.querySelector("#master .outrow").textContent`, "1+2 Scarlett 18i20 USB", "restored subtitle");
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
  await step("buses: mono or stereo from the menu; one meter bar or two", async () => {
    const bus = await daemon("buses[0].id"), strip = `#strip-bus-${bus}`;
    const view = `(() => { const s = document.querySelector("${strip}"), c = s.querySelector(".fadrow canvas.vmeter");
      return [[...s.querySelectorAll(".outrow")].map((n) => n.textContent), s.querySelector(".outputs .owidth").textContent, s.querySelector(".pansec .cap").textContent, c.dataset.bars, c.width]; })()`;
    const set = () => f.eval(`breadmix.mock.received.filter((m) => m?.op === "bus.set").map(({ op, seq, ...m }) => m)`);
    await shows(view, [["Master"], "", "Balance", "2", 18], "a bus is stereo on the master: one output line, two bars, a balance");
    is(await f.eval(`[...document.querySelectorAll(".strip.master .fadrow canvas.vmeter")].map((c) => c.dataset.bars)`), ["2"], "the master has two bars");
    await f.click(`${strip} .shead`);
    is(await f.eval(`[...document.querySelectorAll(".popover .mitem")].map((n) => n.textContent)`), ["Rename…", "Make mono", "Make mix bus", "Remove bus…"], "the bus's menu");
    await f.click(".popover .mitem:nth-of-type(2)");
    await f.until(`breadmix.mock.state.buses[0].channels === 1`, "the daemon has it");
    is((await set()).at(-1), { id: bus, channels: 1 }, "one bus.set with the width alone");
    await shows(view, [["Master"], "mono", "Pan", "1", 8], "mono: it says so, one bar, a pan");
    await f.click(`${strip} .shead`);
    is(await f.eval(`document.querySelector(".popover .mitem:nth-of-type(2)").textContent`), "Make stereo", "and back");
    await f.click(".popover .mitem:nth-of-type(2)");
    await shows(view, [["Master"], "", "Balance", "2", 18], "stereo again");
  });
  await step("outputs: one line each as the master's, left and right of any channel, several of them", async () => {
    const bus = await daemon("buses[0].id"), strip = `#strip-bus-${bus}`, card = "mock:Scarlett18i20:0";
    const rows = (s = strip) => f.eval(`[...document.querySelectorAll("${s} .outrow")].map((n) => [n.textContent, n.classList.contains("missing")])`);
    const set = () => f.eval(`breadmix.mock.received.filter((m) => m?.op === "bus.set").map(({ op, seq, ...m }) => m)`);
    const choose = (label, value) => f.eval(`(() => { const s = document.querySelector('.popover select[aria-label="${label}"]'); s.value = ${JSON.stringify(String(value))}; s.dispatchEvent(new Event("change")); return [...s.options].map((o) => o.text); })()`);
    const fields = () => f.eval(`[...document.querySelectorAll(".popover .fld")].filter((n) => !n.hidden).map((n) => n.firstChild.textContent)`);
    const master = { device: "", left: 0, right: 0 };
    is(await f.eval(`[...document.querySelectorAll("${strip} .sec")].map((n) => n.className.replace("sec ", ""))`), ["pansec", "inserts", "outputs", "fad"], "the outputs come after the inserts");
    is(await f.eval(`document.querySelector("${strip} .outputs .cap").textContent`), "Outputs");

    // the line that is there: the same form as the master's, with the master as one of the cards
    await f.click(`${strip} .outrow`);
    await f.until(`!!document.querySelector(".popover.form")`, "the form");
    is(await fields(), ["Card"], "the master has no channels");
    is(await choose("Output card", card), ["Master", "Scarlett 18i20 USB", "UMC1820"], "the master, or any open output card");
    is(await fields(), ["Card", "Left", "Right"], "a card: left and right, as the master has them");
    is(await f.eval(`[...document.querySelector('.popover select[aria-label="Left output"]').options].map((o) => o.text).slice(0, 2).concat(document.querySelector('.popover select[aria-label="Right output"]').options.length)`), ["Output 1", "Output 2", 20], "every output for either side");
    is(await f.eval(`["Left output", "Right output"].map((l) => document.querySelector('.popover select[aria-label="' + l + '"]').value)`), ["0", "1"], "the first free pair to begin with");
    await choose("Left output", 7);
    await choose("Right output", 2);
    await f.shot(join(shots, "bus-output-form.png"));
    await f.click(".popover .btn.primary");
    await f.until(`breadmix.mock.state.buses[0].outputs[0].device === "${card}"`, "the daemon has it");
    is((await set()).at(-1), { id: bus, outputs: [{ device: card, left: 7, right: 2 }] }, "one bus.set with the list");
    await shows(`[...document.querySelectorAll("${strip} .outrow")].map((n) => [n.textContent, n.classList.contains("missing")])`, [["8+3 Scarlett 18i20 USB", false]], "the line reads as the master's does");
    ok((await f.eval(`document.querySelector("${strip} .outrow").title`)).includes("Output L 8, R 3 of Scarlett 18i20 USB, not through the master"), "its title says where");

    // "+": another one; the master is offered while the bus is not in it
    await f.click(`${strip} .outadd`);
    is(await f.eval(`[document.querySelector(".popover .mhead").textContent, document.querySelector(".popover .btn.primary").textContent, [...document.querySelectorAll(".popover .dbtns .btn")].map((b) => b.textContent)]`), ["Bus 1: add an output", "Add", ["Cancel", "Add"]], "the form of a new one");
    is(await choose("Output card", ""), ["Master", "Scarlett 18i20 USB", "UMC1820"]);
    await f.click(".popover .btn.primary");
    await f.until(`breadmix.mock.state.buses[0].outputs.length === 2`);
    await shows(`[...document.querySelectorAll("${strip} .outrow")].map((n) => [n.textContent, n.classList.contains("missing")])`, [["8+3 Scarlett 18i20 USB", false], ["Master", false]], "two lines");
    await f.click(`${strip} .outadd`);
    is(await f.eval(`[...document.querySelector('.popover select[aria-label="Output card"]').options].map((o) => o.text)`), ["Scarlett 18i20 USB", "UMC1820"], "the master only once");
    is(await f.eval(`["Left output", "Right output"].map((l) => document.querySelector('.popover select[aria-label="' + l + '"]').value)`), ["0", "1"], "a pair no other line has");
    await f.click(".popover .btn.primary");
    await f.until(`breadmix.mock.state.buses[0].outputs.length === 3 && document.querySelectorAll("${strip} .outrow").length === 3`);
    await f.click(`${strip} .outadd`);
    is(await f.eval(`["Left output", "Right output"].map((l) => document.querySelector('.popover select[aria-label="' + l + '"]').value)`), ["4", "5"], "the next free pair");
    await f.click(".popover .btn.primary");
    await f.until(`breadmix.mock.state.buses[0].outputs.length === 4`);
    await shows(`document.querySelector("${strip} .outadd").hidden`, true, "four is all a bus can have");
    is((await set()).at(-1).outputs, [{ device: card, left: 7, right: 2 }, master, { device: card, left: 0, right: 1 }, { device: card, left: 4, right: 5 }], "the whole list every time");
    const fad = await f.eval(`[...document.querySelectorAll(".fader")].map((n) => Math.round(n.getBoundingClientRect().top))`);
    is([...new Set(fad)].length, 1, `the faders still line up ${fad}`);
    await sleep(300);
    await f.shot(join(shots, "bus-outputs.png"));

    // Remove: any line, the last one too
    await f.click(`${strip} .outrow:nth-child(3)`);
    is(await f.eval(`[...document.querySelectorAll(".popover .dbtns .btn")].map((b) => b.textContent)`), ["Remove", "Cancel", "Set"], "a line can be removed");
    await f.click(".popover .dbtns .btn:first-child");
    await f.until(`breadmix.mock.state.buses[0].outputs.length === 3`);
    await shows(`[...document.querySelectorAll("${strip} .outrow")].map((n) => [n.textContent, n.classList.contains("missing")])`, [["8+3 Scarlett 18i20 USB", false], ["Master", false], ["5+6 Scarlett 18i20 USB", false]], "the others stay as they are");
    is(await f.eval(`document.querySelector("${strip} .outadd").hidden`), false);

    // a mono bus plays one channel on each
    await f.eval(`breadmix.client.call("bus.set", { id: ${bus}, channels: 1 })`);
    await shows(`[...document.querySelectorAll("${strip} .outrow")].map((n) => n.textContent)`, ["8 Scarlett 18i20 USB", "Master", "5 Scarlett 18i20 USB"], "mono: one channel each");
    await f.click(`${strip} .outrow:first-child`);
    is(await fields(), ["Card", "Channel"], "one channel to choose");
    await choose("Channel", 9);
    await f.click(".popover .btn.primary");
    await f.until(`breadmix.mock.state.buses[0].outputs[0].left === 9`);
    is(await daemon("buses[0].outputs[0]"), { device: card, left: 9, right: 9 });
    await f.eval(`breadmix.client.call("bus.set", { id: ${bus}, channels: 2 })`);
    await shows(`document.querySelector("${strip} .outputs .owidth").textContent`, "", "stereo again");

    // a card the engine does not play on, a channel it does not have: kept, marked, still listed
    await f.eval(`breadmix.client.call("bus.set", { id: ${bus}, outputs: [{ device: "alsa:Gone:0", left: 0, right: 1 }, { device: "${card}", left: 30, right: 31 }] })`);
    await shows(`[...document.querySelectorAll("${strip} .outrow")].map((n) => [n.textContent, n.classList.contains("missing")])`, [["1+2 alsa:Gone:0", true], ["31+32 Scarlett 18i20 USB", true]], "outputs that are not there");
    await f.click(`${strip} .outrow:first-child`);
    is(await f.eval(`[...document.querySelector('.popover select[aria-label="Output card"]').options].map((o) => o.text)`), ["Master", "Scarlett 18i20 USB", "UMC1820", "alsa:Gone:0 (not available)"], "the card is still listed");
    await f.key("Escape");
    await f.click(`${strip} .outrow:nth-child(2)`);
    is(await f.eval(`[...document.querySelector('.popover select[aria-label="Left output"]').options].at(-1).text`), "Output 31 (not available)", "and so is the channel");
    await f.click(".popover .dbtns .btn:first-child");
    await f.until(`breadmix.mock.state.buses[0].outputs.length === 1 && document.querySelectorAll("${strip} .outrow").length === 1`);
    await f.click(`${strip} .outrow`);
    await f.click(".popover .dbtns .btn:first-child");
    await f.until(`breadmix.mock.state.buses[0].outputs.length === 0`);
    await shows(`[document.querySelectorAll("${strip} .outrow").length, document.querySelector("${strip} .outnone").hidden, document.querySelector("${strip} .outnone").textContent]`, [0, false, "no output"], "no output: it says so");
    await f.click(`${strip} .outadd`);
    is(await f.eval(`document.querySelector('.popover select[aria-label="Output card"]').value`), "", "the master is what an empty bus is offered first");
    await f.click(".popover .btn.primary");
    await shows(`[...document.querySelectorAll("${strip} .outrow")].map((n) => n.textContent)`, ["Master"], "back on the master");
    is((await set()).at(-1), { id: bus, outputs: [master] }, "the master is the empty device");
    is(await f.eval(`!!document.querySelector(".popover")`), false, "the form is closed");

    // the master: all outputs live in master.outputs, across any open card, without a restart
    const sent = () => f.eval(`breadmix.mock.received.filter((m) => m?.op === "master.set").map(({ op, seq, ...m }) => m)`);
    is(await rows("#master"), [["1+2 Scarlett 18i20 USB", false]], "the master has the same section");
    await f.click("#master .outadd");
    is(await f.eval(`[...document.querySelector('.popover select[aria-label="Output card"]').options].map((o) => o.text)`), ["Scarlett 18i20 USB", "UMC1820"], "every open output card; no master in the master");
    is(await f.eval(`["Left output", "Right output"].map((l) => document.querySelector('.popover select[aria-label="' + l + '"]').value)`), ["2", "3"]);
    await choose("Output card", "mock:UMC1820:0");
    await choose("Left output", 9);
    await choose("Right output", 8);
    await f.click(".popover .btn.primary");
    await f.until(`breadmix.mock.state.master.outputs.length === 2`);
    is((await sent()).at(-1), { outputs: [{ device: card, left: 0, right: 1 }, { device: "mock:UMC1820:0", left: 9, right: 8 }] }, "master.set with both outputs");
    await shows(`[...document.querySelectorAll("#master .outrow")].map((n) => n.textContent)`, ["1+2 Scarlett 18i20 USB", "10+9 UMC1820"], "its second line on another card");
    is(await daemon("engine.running"), true, "the engine was not restarted");
    await f.click("#master .outadd");
    await f.click(".popover .btn.primary");
    await f.until(`document.querySelectorAll("#master .outrow").length === 3`);
    await f.click("#master .outadd");
    await f.click(".popover .btn.primary");
    await f.until(`breadmix.mock.state.master.outputs.length === 4`);
    await shows(`document.querySelector("#master .outadd").hidden`, true, "four lines total");
    await sleep(300);
    await f.shot(join(shots, "master-outputs.png"));
    // any line on the master can be edited or removed
    await f.click("#master .outrow:first-child");
    is(await f.eval(`[document.querySelector(".popover .mhead").textContent, [...document.querySelectorAll(".popover .dbtns .btn")].map((b) => b.textContent)]`), ["Master: output", ["Remove", "Cancel", "Set"]], "every output line is editable and removable");
    await f.key("Escape");
    for (let n = 3; n >= 1; n--) {
      await f.click("#master .outrow:nth-child(2)");
      await f.click(".popover .dbtns .btn:first-child");
      await f.until(`breadmix.mock.state.master.outputs.length === ${n} && document.querySelectorAll("#master .outrow").length === ${n}`);
    }
    is(await rows("#master"), [["1+2 Scarlett 18i20 USB", false]], "as it was");
  });
  await step("buses: a send bus or a mix bus; a track's output is the master or a mix bus", async () => {
    const [b1, b2] = await daemon("buses.map((b) => b.id)"), t0 = await id(0), strip = `#strip-bus-${b2}`, track = `#strip-track-${t0}`;
    const role = (s = strip) => f.eval(`[...document.querySelectorAll("${s} .srole button")].map((b) => [b.textContent, b.classList.contains("sel"), b.getAttribute("aria-pressed")])`);
    const letters = () => f.eval(`[...document.querySelectorAll("${track} .send .sletter")].map((n) => n.textContent)`);
    const set = () => f.eval(`breadmix.mock.received.filter((m) => m?.op === "bus.set" || m?.op === "group_assign").map(({ seq, ...m }) => m)`);
    is(await role(`#strip-bus-${b1}`), [["Send A", true, "true"], ["Mix", false, "false"]], "a bus is a send bus to begin with");
    is(await role(), [["Send B", true, "true"], ["Mix", false, "false"]]);
    is(await letters(), ["A", "B"]);
    is(await f.eval(`document.querySelector("${track} .sroute").hidden`), true, "no mix bus: a track has no output line");
    await f.eval(`breadmix.client.call("param", { t: "track", id: ${t0}, p: "send", bus: ${b2}, v: -6 })`);

    // Mix: its send knob goes from every track, and the tracks get an output line
    await f.click(`${strip} .srole button:last-child`);
    await f.until(`breadmix.mock.state.buses[1].role === "mix"`, "the daemon has it");
    is((await set()).at(-1), { op: "bus.set", id: b2, role: "mix" });
    await shows(`[...document.querySelectorAll("${strip} .srole button")].map((b) => [b.textContent, b.classList.contains("sel")])`, [["Send", false], ["Mix", true]], "a mix bus");
    await shows(`[...document.querySelectorAll("${track} .send .sletter")].map((n) => n.textContent)`, ["A"], "send B is gone from the tracks");
    is(await f.eval(`[...document.querySelectorAll("#tracks .strip.track .sroute")].map((n) => [n.hidden, n.textContent])`), Array(8).fill([false, "→ Master"]), "every track: the master by default");
    is(await f.eval(`document.querySelector("${track} .mb.mst").textContent`), "MST");
    const fad = await f.eval(`[...document.querySelectorAll(".fader")].map((n) => Math.round(n.getBoundingClientRect().top))`);
    is([...new Set(fad)].length, 1, `the faders still line up ${fad}`);

    // the track's output line: the master or the mix bus
    await f.click(`${track} .sroute`);
    is(await f.eval(`[document.querySelector(".popover .mhead").textContent, [...document.querySelectorAll(".popover .mitem")].map((n) => n.textContent)]`), ["Kick: output", ["✓ Master", "Bus 2"]], "the choice");
    await f.click(".popover .mitem:nth-of-type(2)");
    await f.until(`breadmix.mock.state.tracks[0].group_id === ${b2}`, "the track plays into the bus");
    is((await set()).at(-1), { op: "group_assign", group_id: b2, tracks: [t0] });
    await shows(`[document.querySelector("${track} .sroute").textContent, document.querySelector("${track} .mb.mst").textContent, document.querySelector("${track}").classList.contains("member")]`, ["→ Bus 2", "BUS", false], "its line and its switch say so; it is in no group");
    ok((await f.eval(`document.querySelector("${track} .mb.mst").title`)).includes("feeds the mix bus Bus 2 instead of the master"), "the switch's help");
    is(await f.eval(`[...document.querySelectorAll("#tracks .strip .sname")].map((n) => n.textContent).slice(0, 2)`), ["Kick", "Snare top"], "the track stays where it is");
    await sleep(300);
    await f.shot(join(shots, "bus-mix.png"));
    // the track's menu has it too
    await f.click(`${track} .shead`);
    ok((await f.eval(`[...document.querySelectorAll(".popover .mitem")].map((n) => n.textContent)`)).includes("Output…"), "Output… in the track's menu");
    await f.eval(`[...document.querySelectorAll(".popover .mitem")].find((n) => n.textContent === "Output…").click()`);
    is(await f.eval(`[...document.querySelectorAll(".popover .mitem")].map((n) => n.textContent)`), ["Master", "✓ Bus 2"]);
    await f.key("Escape");

    // Send again: the track is back on the master, the knob is back and off
    await f.click(`${strip} .shead`);
    is(await f.eval(`[...document.querySelectorAll(".popover .mitem")].map((n) => n.textContent)`), ["Rename…", "Make mono", "Make send bus", "Remove bus…"], "the menu says the same");
    await f.key("Escape");
    await f.click(`${strip} .srole button:first-child`);
    await f.until(`breadmix.mock.state.buses[1].role === "return"`);
    is((await set()).at(-1), { op: "bus.set", id: b2, role: "return" });
    await shows(`[...document.querySelectorAll("${track} .send .sletter")].map((n) => n.textContent)`, ["A", "B"], "send B again");
    is(await daemon("tracks[0].group_id"), 0, "the track is on the master");
    is(await daemon(`tracks[0].sends.find((d) => d.bus === ${b2}).level`), -60, "its send starts off");
    await shows(`[document.querySelector("${track} .sroute").hidden, document.querySelector("${track} .mb.mst").textContent]`, [true, "MST"], "and the line is gone with the last mix bus");
    is(await role(), [["Send B", true, "true"], ["Mix", false, "false"]]);
    const n = (await set()).length;
    await f.click(`${strip} .srole button:first-child`);
    await sleep(50);
    is((await set()).length, n, "what it is already sends nothing");
  });

  // ---- insert slots and their editor at the bottom of the mixer (inserts.js); the mock offers the 32bit Master's effects
  const slot = (strip, i) => `${strip} .fxslot[data-slot='${i - 1}']`, kickSlot = (i) => slot("#tracks .strip:first-of-type", i);
  const sent = (op) => f.eval(`breadmix.mock.received.filter((m) => m?.op === "${op}").map(({ op, seq, ...m }) => m)`);
  const page = (text) => f.eval(`(() => {
    const s = document.querySelector("#fxEditor .fxpagesel");
    const i = [...s.options].findIndex((o) => o.text === ${JSON.stringify(text)});
    if (i < 0) throw new Error("missing FX page: " + ${JSON.stringify(text)});
    s.selectedIndex = i;
    s.dispatchEvent(new Event("change"));
  })()`);
  const knob = (param) => `#fxEditor .kn[data-param="${param}"]`;
  const button = (text) => f.eval(`(() => { const b = [...document.querySelectorAll("#fxEditor .fxacts button")].find((x) => x.textContent === ${JSON.stringify(text)}); b.click(); return !!b; })()`);
  const rect = (sel) => f.eval(`(() => { const r = document.querySelector(${JSON.stringify(sel)}).getBoundingClientRect(); return { top: r.top, bottom: r.bottom, left: r.left, right: r.right, height: r.height, width: r.width }; })()`);
  await step("inserts: an empty slot opens the editor under the mixer with the effects to choose; a click puts one in", async () => {
    const kick = await id(0);
    is(await f.eval(`[...document.querySelectorAll("${kickSlot(1)} .fxname, ${kickSlot(2)} .fxname")].map((n) => n.textContent)`), ["Filter", "+"], "the slots");
    await f.click(`${kickSlot(2)} .fxopen`);
    await f.until(`!document.getElementById("fxEditor").hidden && document.querySelectorAll("#fxEditor .fxpick").length === 8`, "the list of effects");
    is(await f.eval(`[...document.querySelectorAll("#fxEditor .fxpick b")].map((n) => n.textContent)`), ["Filter", "Glue compressor", "Limiter", "Compressor", "Multiband", "DelayVerb", "Resonator", "Contour EQ"], "the effects of hello.fx");
    is(await f.eval(`[document.querySelector("${kickSlot(2)}").classList.contains("sel"), breadmix.fx.sel]`), [true, { t: "track", id: kick, slot: 1 }], "the slot is the selected one");
    const ed = await rect("#fxEditor"), mixer = await rect("#mixer"), side = await rect("#side");
    ok(mixer.bottom <= ed.top + 1 && ed.bottom <= 1080 && ed.left >= 0 && ed.right <= side.left, `the editor under the mixer: ${JSON.stringify(ed)}`);
    ok(ed.height >= 240 && ed.height <= 401, `editor height ${ed.height}`);
    ok(await f.eval(`[...document.querySelectorAll(".fader")].every((n) => n.offsetHeight >= 120)`), "the faders keep their room");
    await f.shot(join(shots, "insert-choose.png"));
    await f.eval("breadmix.mock.received.length = 0");
    await f.click(`#fxEditor .fxpick[data-type="compressor"]`);
    await f.until(`breadmix.mock.state.tracks[0].inserts[1]?.type === "compressor"`, "the daemon has it");
    is(await sent("insert_set"), [{ strip: "track", id: kick, slot: 1, type: "compressor", instance: 0 }], "insert_set");
    await f.until(`document.querySelector("${kickSlot(2)} .fxname").textContent === "Compressor" && document.querySelectorAll("#fxEditor .kn").length === 7 && document.querySelectorAll("#fxEditor .chart").length === 3`, "the compressor's view");
    await f.until(`document.querySelectorAll("#fxEditor .chart path.cv").length >= 2 && document.querySelector("${kickSlot(2)} .pwr").classList.contains("on")`, "curves drawn, the slot on");
    is(await f.eval(`(() => {
      const editor = document.getElementById("fxEditor"), title = editor.querySelector(".fxhead > .fxpower + .fxtitle");
      return [title.textContent, !title.hidden, editor.getAttribute("aria-labelledby") === title.id,
        editor.querySelector(".fxhead").textContent.trim(), !editor.querySelector(".fxnav, .dpath, .dhint, .dbody .fxtitle")];
    })()`), ["Compressor", true, true, "BypassCompressorReplace…Remove", true], "only the effect name, immediately after Bypass");
  });
  await step("inserts: knobs drag, type, step and reset; at most a value every 30 ms, the last one arrives; the curve follows", async () => {
    const thr = `${knob("threshold")} svg.knob`, curve = `document.querySelector("#fxEditor .chart.sq path.cv").getAttribute("d")`, before = await f.eval(curve);
    await f.eval("breadmix.mock.received.length = 0");
    await f.drag(thr, 0, -40, { steps: 20 });
    await flushed();
    const v = await daemon("tracks[0].inserts[1].params[0]");
    ok(Math.abs(v - (-18 + (60 * 40) / 180)) < 0.6, `threshold ${v}`);
    const list = await sent("insert_param");
    ok(list.length >= 2 && list.length <= 20 && list.every((m) => m.strip === "track" && m.slot === 1 && m.param === 0) && list.at(-1).value === v, `sent ${JSON.stringify(list)}`);
    await shows(`document.querySelector('${knob("threshold")} .kvalue').textContent`, `${String(v.toFixed(1)).replace("-", "−")} dB`, "the value under the knob");
    ok(before !== await f.eval(curve), "the curve was not drawn again");
    await f.eval(`document.querySelector('${thr}').focus()`);
    await f.key("ArrowUp"); await flushed();
    ok(await daemon("tracks[0].inserts[1].params[0]") > v, "ArrowUp");
    await f.key("Home"); await flushed();
    is(await daemon("tracks[0].inserts[1].params[0]"), -60, "Home");
    await f.click(`${knob("threshold")} .kvalue`);
    await f.type("-12.5"); await f.key("Enter"); await flushed();
    is(await daemon("tracks[0].inserts[1].params[0]"), -12.5, "typed");
    await f.click(`${knob("ratio")} .kvalue`);
    await f.type("100"); await f.key("Enter"); await flushed();
    is(await daemon("tracks[0].inserts[1].params[1]"), 20, "a typed value is kept in range");
    await f.click(thr, { count: 2 }); await flushed();
    is(await daemon("tracks[0].inserts[1].params[0]"), -18, "double-click: the default");
    await f.click(`${knob("ratio")} .klabel`); await flushed();
    is(await daemon("tracks[0].inserts[1].params[1]"), 4, "a click on the name: the default");
  });
  await step("inserts: bypass from the strip and from the editor; another page's change shows at once; a held knob stays", async () => {
    const kick = await id(0);
    await f.eval("breadmix.mock.received.length = 0");
    await f.click(`${kickSlot(2)} .pwr`);
    await f.until(`breadmix.mock.state.tracks[0].inserts[1].bypass === true`, "bypassed");
    await shows(`[document.querySelector("#fxEditor .fxpow").textContent, document.querySelector("${kickSlot(2)}").classList.contains("byp"), document.getElementById("fxEditor").classList.contains("byp")]`, ["Bypass", true, true], "shown as bypassed");
    is(await sent("insert_bypass"), [{ strip: "track", id: kick, slot: 1, instance: await daemon("tracks[0].inserts[1].instance"), bypass: true }], "insert_bypass");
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
    await f.until(`document.querySelectorAll("#fxEditor .fxpick").length === 8 && document.querySelector('#fxEditor .fxpick[data-type="compressor"]').disabled`, "the list, the effect there now not to choose");
    ok(await button("Cancel"), "Cancel");
    await f.until(`document.querySelectorAll("#fxEditor .kn").length === 7`, "back to the controls");
    await button("Replace…");
    await f.click(`#fxEditor .fxpick[data-type="limiter"]`);
    await f.until(`breadmix.mock.state.tracks[0].inserts[1].type === "limiter" && document.querySelector("#fxEditor .fxtitle").textContent === "Limiter" && !!document.querySelector('${knob("ceil")}')`, "replaced");
    is(await daemon("tracks[0].inserts[1].params"), [0, -1, 100, 1, 1.5], "with its defaults");
    await f.until(`document.querySelector('${knob("rel")}').classList.contains("off")`, "the release dimmed: it does nothing with auto release on");
    await button("Remove");
    await f.until(`!!document.querySelector("dialog[open]")`, "asked first");
    await f.click("dialog .btn.active");
    await f.until(`breadmix.mock.state.tracks[0].inserts[1] === null && document.querySelector("${kickSlot(2)}").classList.contains("free") && document.querySelectorAll("#fxEditor .fxpick").length === 8 && !document.getElementById("fxEditor").hidden`, "removed, the list again");
  });
  await step("inserts: channel rows, the graphs' points and splits, a bus and the master", async () => {
    await f.click(`${kickSlot(1)} .fxopen`);
    await f.until(`document.querySelector("#fxEditor .fxtitle").textContent === "Filter" && !!document.querySelector("#fxEditor .chart circle.dot")`, "the filter of slot 1");
    await f.eval("breadmix.mock.received.length = 0");
    const dot = await f.eval(`(() => { const r = document.querySelector("#fxEditor .chart circle.dot").getBoundingClientRect(); return [Math.round(r.x + r.width / 2), Math.round(r.y + r.height / 2)]; })()`);
    await f.drag(dot, 120, 0, { steps: 12 });
    await flushed();
    const lc = await daemon("tracks[0].inserts[0].params[1]");
    ok(lc > 50, `the low cut moved to ${lc} Hz`);
    const list = await sent("insert_param");
    ok(list.length >= 2 && list.every((m) => m.param === 1 || m.param === 2) && list.filter((m) => m.param === 1).at(-1).value === lc, `sent ${JSON.stringify(list)}`);
    await shows(`document.querySelector('${knob("lc_f")} .kvalue').textContent`, `${+lc.toFixed(lc >= 100 ? 0 : 1)} Hz`, "the knob follows the point");
    await f.shot(join(shots, "insert-filter.png"));
    await f.click(`${slot("#buses .strip:first-of-type", 1)} .fxopen`);
    await f.until(`breadmix.fx.sel.t === "bus" && breadmix.fx.sel.slot === 0 && document.querySelectorAll("#fxEditor .fxpick").length === 8`, "the bus's empty slot");
    await f.click(`#fxEditor .fxpick[data-type="multiband"]`);
    await f.until(`breadmix.mock.state.buses[0].inserts[0]?.type === "multiband" && !!document.querySelector("#fxEditor .chart rect.grip") && document.querySelectorAll('#fxEditor .bandrow').length === 3`, "the bands");
    await f.eval("new Promise(requestAnimationFrame)");
    const grip = await f.eval(`(() => { const r = document.querySelector("#fxEditor .chart rect.grip").getBoundingClientRect(); return [Math.round(r.x + r.width / 2), Math.round(r.y + r.height / 2) + 30]; })()`);
    await f.drag(grip, 40, 0, { steps: 10 });
    await flushed();
    ok(await daemon("buses[0].inserts[0].params[0]") > 150, `split ${await daemon("buses[0].inserts[0].params[0]")}`);
    await f.shot(join(shots, "insert-multiband.png"));
    await f.click(`${slot("#master", 1)} .fxopen`);
    await f.until(`document.querySelector("#fxEditor .fxtitle").textContent === "Glue compressor"`, "the master's glue");
    await f.click('#fxEditor [data-param="ratio"] button:nth-child(2)');
    await f.until("breadmix.mock.state.master.inserts[0].params[1] === 1", "ratio 4:1");
    is(await sent("insert_set").then((l) => l.at(-1)), { strip: "bus", id: await daemon("buses[0].id"), slot: 0, type: "multiband", instance: 0 }, "the empty bus slot by its id");
    is(await sent("insert_param").then((l) => l.at(-1)), { strip: "master", id: 0, slot: 0, instance: await daemon("master.inserts[0].instance"), param: 1, value: 1 }, "the master is id 0");
    await f.shot(join(shots, "insert-glue.png"));
  });
  await step("inserts: a compressor on master, bus or ungrouped track: switch, source and removed track", async () => {
    const room = await id(7), scOf = `breadmix.mock.state.master.inserts[0].sidechain`;
    const scView = `[document.querySelector("#fxEditor .tg.sc").textContent, document.querySelector("#fxEditor .tg.sc").getAttribute("aria-pressed"), document.querySelector("#fxEditor .scsrc").value]`;
    await f.until(`document.querySelector("#fxEditor .fxtitle").textContent === "Glue compressor" && !!document.querySelector("#fxEditor .sccard")`, "the master's glue has a side-chain");
    is(await f.eval(scView), ["Off", "false", "0"], "off, no track");
    is(await f.eval(`[...document.querySelector("#fxEditor .scsrc").options].map((o) => o.text).slice(0, 3)`), ["Choose a track…", "Kick", "Snare top"], "the tracks to choose from");
    await f.eval("breadmix.mock.received.length = 0");
    await f.eval(`(() => { const s = document.querySelector("#fxEditor .scsrc"); s.value = "${room}"; s.dispatchEvent(new Event("change")); })()`);
    await f.until(`${scOf}?.on === true && ${scOf}.track === ${room}`, "keyed by Room");
    is(await sent("insert_sidechain"), [{ strip: "master", id: 0, slot: 0, on: true, track: room, instance: await daemon("master.inserts[0].instance") }], "insert_sidechain");
    await shows(`[...${scView}, document.querySelector("${slot("#master", 1)}").classList.contains("keyed")]`, ["On", "true", String(room), true], "shown, the slot marked");
    await f.shot(join(shots, "insert-sidechain.png"));
    await f.click("#fxEditor .tg.sc");
    await f.until(`${scOf}?.on === false`, "the switch off");
    is(await daemon("master.inserts[0].sidechain.track"), room, "the track kept for next time");
    await shows(scView, ["Off", "false", String(room)], "off, its track still shown");
    await f.click("#fxEditor .tg.sc");
    await f.until(`${scOf}?.on === true`, "on again");
    // another page removes the track: the slot keeps it and says so; the switch still works
    await f.eval(`breadmix.mock.ops["track.remove"]({ id: ${room} })`);
    await shows(`[document.querySelector("#fxEditor .scsrc").selectedOptions[0].text, document.querySelector("#fxEditor .key-face").title]`,
      ["Removed track", "Source removed: the detector hears silence when enabled."], "the removed track");
    await f.click("#fxEditor .tg.sc");
    await f.until(`${scOf}?.on === false && ${scOf}.track === ${room}`, "off, with the removed track's id");
    await f.eval(`breadmix.mock.ops["track.add"]({ name: "Room" })`);       // eight tracks again for the steps after
    // Both bus and ungrouped track compressors can be keyed.
    await f.eval(`breadmix.mock.ops.insert_set({ strip: "bus", id: ${await daemon("buses[1].id")}, slot: 2, type: "compressor" })`);
    const busFx = `${slot("#buses .strip:nth-of-type(2)", 3)} .fxopen`;
    await f.until(`!!document.querySelector("${busFx}")`, "the bus insert row arrived");
    await f.click(busFx);
    await f.until(`document.querySelector("${busFx}").closest(".fxslot").classList.contains("sel") && !!document.querySelector("#fxEditor .sccard")`, "the bus's compressor has a side-chain");
    await f.eval(`breadmix.mock.ops.insert_set({ strip: "track", id: ${await id(2)}, slot: 3, type: "compressor" })`);
    const trackFx = `${slot("#tracks .strip:nth-of-type(3)", 4)} .fxopen`;
    await f.until(`!!document.querySelector("${trackFx}")`, "the track insert row arrived");
    await f.click(trackFx);
    await f.until(`document.querySelector("${trackFx}").closest(".fxslot").classList.contains("sel") && document.querySelectorAll("#fxEditor .kn").length === 7`, "the track's compressor");
    const kick = await id(0), track = await id(2), trackSc = `breadmix.mock.state.tracks[2].inserts[3].sidechain`;
    await f.eval("breadmix.mock.received.length = 0");
    await f.eval(`(() => { const s = document.querySelector("#fxEditor .scsrc"); s.value = "${kick}"; s.dispatchEvent(new Event("change")); })()`);
    await f.until(`${trackSc}?.on === true && ${trackSc}.track === ${kick} && document.querySelector("#fxEditor .tg.sc").textContent === "On"`);
    is(await sent("insert_sidechain"), [{ strip: "track", id: track, slot: 3, on: true, track: kick, instance: await daemon("tracks[2].inserts[3].instance") }], "ungrouped Compressor source");
    await f.click("#fxEditor .tg.sc");
    await f.until(`${trackSc}?.on === false && ${trackSc}.track === ${kick}`);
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
    await f.until(`breadmix.mock.state.tracks[1].inserts[0]?.type === "limiter" && !!document.querySelector('${knob("ceil")}') && document.getElementById("fxEditor").contains(document.activeElement)`, "chosen with the keyboard");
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
    await f.until(`document.querySelectorAll("#tracks .strip").length === 9 && !!document.querySelector("#tracks .strip:nth-of-type(9) .fxslot[data-slot='3'] .pwr")`, "the new strip's glue");
    await f.eval(`document.querySelector("#tracks .strip:nth-of-type(9)").scrollIntoView()`);
    await f.click(`${slot("#tracks .strip:nth-of-type(9)", 4)} .fxopen`);
    await f.until(`breadmix.fx.sel.id === ${tmp} && breadmix.fx.sel.slot === 3`);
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
    await f.eval("breadmix.mock.learnDelay = 30");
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
    await f.until(`/^0:00:01\\.\\d$/.test(document.getElementById("time").textContent)`, "clock");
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
    const a = await f.eval(thumb);
    await f.until(`document.querySelector('${sel} .fthumb').style.transform !== ${JSON.stringify(a)}`, "the take's fader does not move", 1500);
    await f.click(mute);
    await f.until(`breadmix.mock.edits.get(2).get("${m}") === 1 && ${on}`, "the take's mute");
    is([await daemon("tracks[1].mute"), await daemon("tracks[1].gain")], [liveMute, live], "the live strip");
    await f.drag(sel, 0, -30, { steps: 10 });
    await flushed();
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
    await f.until("breadmix.arrange.rows.length > 0 && breadmix.arrange.store.layout.takes.length > 2 && breadmix.arrange.win.w > 0 && !breadmix.arrange.store.busy && !breadmix.arrange.dirty", "the arrangement");
    await f.eval("new Promise((r) => requestAnimationFrame(() => requestAnimationFrame(r)))");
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
    is(await f.eval(`[...document.querySelectorAll("#cardList .devcard")].map((c) => [c.querySelector(".devname").textContent, c.querySelector(".devstat").textContent, c.querySelector(".devacts button").textContent])`), [
      ["Scarlett 18i20 USB", "Active", "Clock master"],
      ["UMC1820", "Active", "Set clock master"],
    ], "added interfaces with status and clock master");
    is(await f.eval(`[...document.querySelector("#cardAdd select").options].map((o) => o.value)`), ["mock:PCH:0"], "unadded interface offered in Add dropdown");
    await f.click("#cardList .devcard:nth-child(2) .devacts button:first-child");
    await f.eval(`(() => { const s = document.querySelectorAll("#aFormat select"); s[0].value = "96000"; s[0].dispatchEvent(new Event("change")); s[2].value = "128"; s[2].dispatchEvent(new Event("change")); })()`);
    ok(await f.eval(`!document.getElementById("aDirty").hidden`), "marked as not applied");
    await f.eval(`document.getElementById("aApply").click()`);
    await f.until("breadmix.mock.state.engine.sample_rate === 96000");
    is(await daemon("engine.clock_master"), "mock:UMC1820:0", "clock master");
    is(await daemon("engine.devices.map((x) => x.device)"), ["mock:Scarlett18i20:0", "mock:UMC1820:0"], "both interfaces remain active");
    await f.until(`document.getElementById("aDirty").hidden`);
    // removing both active cards and adding only the busy card causes Apply to fail and keep the draft
    await f.eval(`document.querySelector("#cardAdd button").click()`);
    await f.eval(`document.querySelector("#cardList .devcard:nth-child(1) .devrem").click()`);
    await f.eval(`document.querySelector("#cardList .devcard:nth-child(1) .devrem").click()`);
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
    is(await f.eval(`[breadmix.store.state.engine.running, breadmix.store.state.engine.clock_master, breadmix.store.state.engine.devices.length, breadmix.store.state.engine.inputs.length]`), [true, "", 0, 0], "closing a session clears audio cards while keeping engine running");
    await f.click('.tab[data-tab="audio"]');
    is(await f.eval(`document.querySelectorAll("#cardList .devcard").length`), 0, "no audio card selected when no session is open");
    await f.click('.tab[data-tab="session"]');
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

  // ---- group tracks (layout A): web/js/groups.js, group_model.js; the mock speaks breadmixd's contract (PROTOCOL.md 5.2.1)
  await load("tracks=8", 1600, 900);
  await f.eval("new Promise(requestAnimationFrame)");
  const names = `[...document.querySelectorAll("#tracks .strip:not([hidden]) .sname")].map((n) => n.textContent)`;
  const item = (text) => f.eval(`(() => { const b = [...document.querySelectorAll(".popover .mitem")].find((x) => x.textContent === ${JSON.stringify(text)}); if (!b) return [...document.querySelectorAll(".popover .mitem")].map((x) => x.textContent).join(" | "); if (b.disabled) return "disabled"; b.click(); return true; })()`);
  const items = () => f.eval(`[...document.querySelectorAll(".popover .mitem")].map((b) => (b.disabled ? "(" + b.textContent + ")" : b.textContent))`);
  const group = () => f.eval(`breadmix.mock.state.buses.find((b) => b.role === "group")?.id ?? 0`);
  const inGroup = (g) => f.eval(`breadmix.mock.state.tracks.filter((t) => t.group_id === ${g}).map((t) => t.name)`);
  await step("groups: + Group makes one in a dialog: a name, check boxes for the tracks; at least one", async () => {
    await f.click("#addGroup");
    await f.until(`document.querySelector("dialog .gpick") && document.activeElement === document.querySelector("dialog input")`, "the dialog, its name field focused");
    is(await f.eval(`[document.querySelector("dialog .dtitle").textContent, document.querySelector("dialog .gpick legend").textContent, document.querySelectorAll("dialog .gpick input[type=checkbox]:checked").length, document.querySelector("dialog input").placeholder]`), ["New group", "Tracks", 0, "Group 1"], "the dialog");
    await f.key("Enter");
    await f.until(`document.querySelector("dialog .derr").textContent === "Tick the tracks the group is for."`, "no track, no group");
    await f.type("Drums");
    await f.key("\uE004");                                                         // Tab: the tracks' boxes come next
    is(await f.eval(`[document.activeElement.type, document.activeElement.closest("label").textContent]`), ["checkbox", "Kick"], "Tab goes to the first track");
    for (let i = 1; i <= 3; i++) await f.click(`dialog .gpick label:nth-of-type(${i}) input`);
    await f.shot(join(shots, "group-new.png"));
    await f.eval(`document.querySelector("dialog input").focus()`);
    await f.key("Enter");
    await f.until(`!document.querySelector("dialog") && breadmix.mock.state.buses.some((b) => b.role === "group")`, "the group is made");
    const g = await group();
    is(await f.eval(`breadmix.mock.received.filter((x) => x?.op?.startsWith("group")).map(({ op, name, tracks }) => [op, name, tracks.length])`), [["group_create", "Drums", 3]], "one command");
    is(await inGroup(g), ["Kick", "Snare top", "Snare btm"], "its tracks");
    await shows(names, ["Drums", "Kick", "Snare top", "Snare btm", "Hat", "Tom 1", "Tom 2", "Overheads", "Room"], "the group's strip before its tracks");
    is(await f.eval(`[...document.querySelectorAll("#tracks .strip.member")].map((s) => [s.querySelector(".sname").textContent, s.getAttribute("aria-label"), s.querySelector(".mb.mst").textContent])`),
      [["Kick", "Kick, in group Drums", "GRP"], ["Snare top", "Snare top, in group Drums", "GRP"], ["Snare btm", "Snare btm, in group Drums", "GRP"]], "its tracks are marked; their main output goes to the group");
    is(await f.eval(`document.querySelector("#tracks .strip:nth-of-type(5) .mb.mst").textContent`), "MST", "the others go to the master");
    is(await f.eval(`[...document.querySelectorAll("#buses .strip .sname")].map((n) => n.textContent)`), ["Bus 1", "Bus 2"], "a group is not among the buses");
    is(await f.eval(`[...document.querySelectorAll("#tracks .strip.member:first-of-type .sletter, #tracks .strip.track .sletter")].slice(0, 2).map((b) => b.textContent).join("")`), "AB", "no send to a group");
    const fad = await f.eval(`[...document.querySelectorAll(".strip:not([hidden]) .fader")].map((n) => Math.round(n.getBoundingClientRect().top))`);
    is([...new Set(fad)].length, 1, `faders line up ${fad}`);
    await f.shot(join(shots, "group-mixer.png"));
  });
  await step("groups: the group's strip is a bus: level, balance, mute, solo, inserts, meter", async () => {
    const g = await group(), sel = (p) => `#tracks .strip.group [data-map="bus:${g}:${p}"]`;
    is(await f.eval(`[...document.querySelectorAll("#tracks .strip.group .pansec .cap, #tracks .strip.group .fad .cap > span:first-child")].map((n) => n.textContent)`), ["Balance", "Level"], "a bus's sections");
    ok(await f.eval(`!!document.querySelector("#tracks .strip.group .inserts") && !document.querySelector("#tracks .strip.group .sendsec, #tracks .strip.group .mb.arm, #tracks .strip.group .sinput")`), "inserts; no sends, arm or input");
    is(await f.eval(`[[...document.querySelectorAll("#tracks .strip.group .outrow")].map((n) => n.textContent), !!document.querySelector("#tracks .strip.group .srole"), document.querySelector("#tracks .strip.group .fadrow canvas.vmeter").dataset.bars]`), [["Master"], false, "2"], "its outputs, as a bus's: the master, two bars; a group is neither send nor mix");
    await f.drag(sel("gain"), 0, -30, { steps: 10 }); await flushed();
    ok(await daemon(`buses.find((b) => b.id === ${g}).gain`) > 0, "level");
    await f.click(`#tracks .strip.group .fadfoot input`); await f.type("-4"); await f.key("Enter"); await flushed();
    is(await daemon(`buses.find((b) => b.id === ${g}).gain`), -4, "typed level");
    await f.drag(sel("pan"), 0, -45); await flushed();
    is(await daemon(`buses.find((b) => b.id === ${g}).pan`), 0.5, "balance");
    await f.click(sel("mute")); await flushed();
    is([await daemon(`buses.find((b) => b.id === ${g}).mute`), await f.eval(`document.querySelector("#tracks .strip.group").classList.contains("silent")`)], [true, true], "mute, and dimmed");
    await f.click(sel("mute")); await f.click(sel("solo")); await flushed();
    is([await daemon(`buses.find((b) => b.id === ${g}).solo`), await f.eval(`[...document.querySelectorAll("#buses .strip.silent")].length`), await f.eval(`!document.getElementById("soloOff").hidden`)], [true, 2, true], "solo: the buses are dimmed beside it");
    await f.click("#soloOff"); await flushed();
    is(await daemon(`buses.find((b) => b.id === ${g}).solo`), false, "SOLO clears it");
    const bars = "#tracks .strip.group .vmeter", a = await meterImage(bars);
    await f.until(`document.querySelector("${bars}").toDataURL() !== ${JSON.stringify(a)}`, "its meter moves with its tracks", 1000);
  });
  await step("groups: a compressor on the group keyed by its kick (external side-chain)", async () => {
    const g = await group(), kick = await f.eval(`breadmix.mock.state.tracks.find((t) => t.name === "Kick").id`);
    const gslot = (i) => slot("#tracks .strip.group", i), scOf = `breadmix.mock.state.buses.find((b) => b.id === ${g}).inserts[0]`;
    await f.eval(`breadmix.mock.ops.insert_set({ strip: "bus", id: ${g}, slot: 0, type: "compressor" })`);
    await f.until(`document.querySelector(${JSON.stringify(`${gslot(1)} .fxname`)})?.textContent === 'Compressor'`, "the occupied group slot to render");
    await f.click(`${gslot(1)} .fxopen`);
    await f.until(`breadmix.fx.sel?.t === "bus" && breadmix.fx.sel.id === ${g} && breadmix.fx.sel.slot === 0 && !!document.querySelector("#fxEditor .sccard")`, "the group's compressor has a side-chain");
    await f.eval("breadmix.mock.received.length = 0");
    await f.eval(`(() => { const s = document.querySelector("#fxEditor .scsrc"); s.value = "${kick}"; s.dispatchEvent(new Event("change")); })()`);
    await f.until(`${scOf}.sidechain?.on === true && ${scOf}.sidechain.track === ${kick}`, "keyed by the kick");
    is(await sent("insert_sidechain"), [{ strip: "bus", id: g, slot: 0, on: true, track: kick, instance: await f.eval(`${scOf}.instance`) }], "the group by its id, the kick by its id");
    await shows(`[document.querySelector("#fxEditor .tg.sc").textContent, document.querySelector("#fxEditor .key-face span").textContent, document.querySelector("${gslot(1)}").classList.contains("keyed")]`,
      ["On", "Kick", true], "shown, the group's slot marked");
    is(await inGroup(g), ["Kick", "Snare top", "Snare btm"], "the kick stays where it is heard: in the group");
    await f.shot(join(shots, "group-sidechain.png"));
    await f.key("Escape");
    await f.until(`document.getElementById("fxEditor").hidden && [...breadmix.mock.clients].every((c) => !c.insertWatch)`, "closed");
    await f.eval(`breadmix.mock.ops.insert_set({ strip: "bus", id: ${g}, slot: 0, type: "" })`);
  });
  await step("groups: the button hides and shows the tracks, after a reload too; nothing is sent", async () => {
    const g = await group(), disc = "#tracks .strip.group .gdisc";
    await f.eval("breadmix.mock.received.length = 0");
    is(await f.eval(`[document.querySelector("${disc}").textContent, document.querySelector("${disc}").getAttribute("aria-expanded"), document.querySelector("${disc}").getAttribute("aria-label"), document.querySelector("${disc}").getAttribute("aria-controls").split(" ").every((id) => document.getElementById(id)?.classList.contains("member"))]`),
      ["3", "true", "Hide the 3 tracks of Drums", true], "the button says what it does and which strips it hides");
    await f.click(disc);
    await shows(names, ["Drums", "Hat", "Tom 1", "Tom 2", "Overheads", "Room"], "hidden");
    is(await f.eval(`[document.querySelector("${disc}").getAttribute("aria-expanded"), document.querySelector("${disc}").getAttribute("aria-label")]`), ["false", "Show the 3 tracks of Drums"], "the button");
    await f.shot(join(shots, "group-hidden.png"));
    is(await f.eval(`breadmix.mock.received.filter((m) => m && m.op !== "ping" && m.op !== "takes.get").length`), 0, "nothing was sent");
    is(await inGroup(g), ["Kick", "Snare top", "Snare btm"], "the group is as it was");
    await load("tracks=8", 1600, 900);
    await f.eval(`breadmix.mock.ops.group_create({ tracks: breadmix.mock.state.tracks.slice(0, 3).map((t) => t.id), name: "Drums" })`);
    await shows(names, ["Drums", "Hat", "Tom 1", "Tom 2", "Overheads", "Room"], "still hidden after a reload");
    // a real button, in the Tab order (the driver's Enter does not press buttons: a click does it here)
    is(await f.eval(`(() => { const b = document.querySelector("${disc}"); b.focus(); return [b.tagName, b.type, b.tabIndex, document.activeElement === b]; })()`), ["BUTTON", "button", 0, true], "a button");
    await f.click(disc);
    await shows(names, ["Drums", "Kick", "Snare top", "Snare btm", "Hat", "Tom 1", "Tom 2", "Overheads", "Room"], "shown again");
  });
  await step("groups: into and out of a group from a track's menu; a track moves among its neighbours", async () => {
    const g = await group(), head = (name) => f.eval(`(() => { const s = [...document.querySelectorAll("#tracks .strip")].find((x) => x.querySelector(".sname").textContent === ${JSON.stringify(name)}); s.querySelector(".shead").click(); return true; })()`);
    await head("Hat");
    is(await items(), ["Rename…", "Input…", "Input trim…", "Move left", "Move right", "New group with this track…", "Into group Drums", "Remove track…"], "a track's menu");
    is(await item("Into group Drums"), true);
    await f.until(`breadmix.mock.state.tracks[3].group_id === ${g}`);
    await shows(names, ["Drums", "Kick", "Snare top", "Snare btm", "Hat", "Tom 1", "Tom 2", "Overheads", "Room"], "Hat joins at its place");
    await head("Kick");
    is(await items(), ["Rename…", "Input…", "Input trim…", "(Move left)", "Move right", "New group with this track…", "Out of group Drums", "Remove track…"], "the first of its group cannot leave it by moving");
    is(await item("Move right"), true);
    await shows(names, ["Drums", "Snare top", "Kick", "Snare btm", "Hat", "Tom 1", "Tom 2", "Overheads", "Room"], "moved inside the group");
    await head("Tom 1");
    is(await item("Move left"), true);
    await shows(names, ["Tom 1", "Drums", "Snare top", "Kick", "Snare btm", "Hat", "Tom 2", "Overheads", "Room"], "past the whole group");
    // the mouse: Tom 1 dragged right past the group lands after it; a member dragged stays in its group
    await dragHeader("#tracks .strip:not(.member):not(.group)", "#tracks .strip.member.glast");
    await shows(names, ["Drums", "Snare top", "Kick", "Snare btm", "Hat", "Tom 1", "Tom 2", "Overheads", "Room"], "dragged past the group");
    await dragHeader("#tracks .strip.member.gfirst", "#tracks .strip.member.glast");
    await shows(names, ["Drums", "Kick", "Snare btm", "Hat", "Snare top", "Tom 1", "Tom 2", "Overheads", "Room"], "dragged to the end of its group, not out of it");
    await head("Snare top");
    is(await item("Out of group Drums"), true);
    await f.until(`breadmix.mock.state.tracks.find((t) => t.name === "Snare top").group_id === 0`);
    await shows(`document.querySelectorAll("#tracks .strip.member").length`, 3, "three left");
    is(await inGroup(g), ["Kick", "Snare btm", "Hat"], "its tracks");
  });
  await step("groups: rename, choose the tracks in the dialog; the group's menu", async () => {
    const g = await group();
    await f.click("#tracks .strip.group .shead");
    is(await items(), ["Hide its tracks", "Tracks…", "Make mono", "Rename…", "Ungroup…"], "a group's menu");
    is(await item("Tracks…"), true);
    await f.until(`document.querySelectorAll("dialog .gpick input:checked").length === 3`, "its tracks are ticked");
    is(await f.eval(`document.querySelector("dialog .dtitle").textContent`), "Tracks of Drums");
    await f.eval(`(() => { for (const b of document.querySelectorAll("dialog .gpick input")) if (["Hat", "Tom 2"].includes(b.parentElement.querySelector(".gname").textContent)) b.click(); return 1; })()`);
    await f.eval("breadmix.mock.received.length = 0");
    await f.click("dialog .btn.primary");
    await f.until(`!document.querySelector("dialog")`, "set");
    is(await inGroup(g), ["Kick", "Snare btm", "Tom 2"], "Hat out, Tom 2 in");
    const id = (name) => f.eval(`breadmix.mock.state.tracks.find((t) => t.name === ${JSON.stringify(name)}).id`);
    is(await f.eval(`breadmix.mock.received.filter((x) => x?.op?.startsWith("group")).map(({ op, group_id, tracks }) => [op, group_id, tracks])`),
      [["group_assign", g, [await id("Tom 2")]], ["group_assign", 0, [await id("Hat")]]], "one group_assign in, one back to the master");
    await f.click("#tracks .strip.group .shead");
    is(await item("Rename…"), true);
    await f.until(`document.querySelector("#tracks .strip.group input.rename")`, "renamed on the strip");
    await f.eval(`document.querySelector("#tracks .strip.group input.rename").select()`);
    await f.type("Kit"); await f.key("Enter");
    await f.until(`breadmix.mock.state.buses.find((b) => b.id === ${g}).name === "Kit" && document.querySelector("#tracks .strip.group .sname").textContent === "Kit"`);
    await shows(`document.querySelector("#tracks .strip.group .ssub").textContent`, "3 tracks", "the count");
  });
  await step("groups: the arrangement: the group's header with lanes of its own, its tracks under it with their clips", async () => {
    const g = await group();
    await f.eval("breadmix.modes.openTake(2)");
    await f.until("breadmix.store.transport.take === 2");
    await f.click("#viewArrange");
    await f.until("breadmix.arrange.rows.length > 0 && breadmix.arrange.take", "the arrangement");
    const heads = `breadmix.arrange.order.map((h) => (h.group ? "G " : h.root.classList.contains("member") ? "  " : "") + h.name.textContent)`;
    await shows(heads, ["G Kit", "  Kick", "  Snare btm", "  Tom 2", "Hat", "Snare top", "Tom 1", "Overheads", "Room", "Bus 1", "Bus 2", "Master"], "in the mixer's order");
    is(await f.eval(`breadmix.arrange.order.map((h) => h.name.textContent)`), await f.eval(names.replace("#tracks .strip", ".strip")), "the strips of the mixer");
    const gh = ".ahead.group";
    ok(await f.eval(`!!document.querySelector("${gh} .afold") && !!document.querySelector("${gh} .gdisc") && document.querySelector("${gh} .afold") !== document.querySelector("${gh} .gdisc")`), "two buttons: the lanes and the tracks");
    await f.click(`${gh} .afold`);
    await f.until(`!!document.querySelector('.alane[data-lane="bus:${g}:gain"]')`, "the group's own level lane");
    is(await f.eval(`[...document.querySelectorAll("${gh} .alane .alabel")].map((n) => n.textContent)`), ["Level"], "its lanes are a bus's");
    is(await f.eval(`document.querySelectorAll(".ahead.member:not([hidden])").length`), 3, "the lanes fold, the tracks stay");
    await f.until("!breadmix.arrange.store.busy && !breadmix.arrange.dirty", "arranged");
    // what is painted: the tracks' clips; nothing in the group's lane (no clip made up of its tracks)
    const clipCols = (name) => f.eval(`(() => { const a = breadmix.arrange, r = a.rows.find((x) => x.head.name.textContent === ${JSON.stringify(name)}), d = a.dpr, w = a.canvas.width, y = Math.round((r.y - a.y + r.h / 2) * d);
      const px = a.ctx.getImageData(0, y, w, 1).data, clip = [0x23, 0x23, 0x21]; let n = 0, other = 0;
      for (let x = 0; x < w; x++) { const [R, G, B] = px.slice(4 * x, 4 * x + 3); if (Math.abs(R - clip[0]) + Math.abs(G - clip[1]) + Math.abs(B - clip[2]) < 4) n++; else if (R > 60) other++; }
      return { clip: n, wave: other, w }; })()`);
    const own = await clipCols("Kit"), kick = await clipCols("Kick");
    is([own.clip, own.wave], [0, 0], "the group's own lane holds no clip and no waveform");
    ok(kick.clip + kick.wave > kick.w * 0.5, `the tracks have their clips: ${JSON.stringify(kick)}`);
    await f.shot(join(shots, "group-arrange.png"));
    // the two folds are apart: the lanes' arrow (automation, of the group and of each track) and the tracks' button
    const kid = await f.eval(`breadmix.store.state.tracks.find((t) => t.name === "Kick").id`), kh = `#ahead-track-${kid}`;
    const folds = `[document.querySelector("${gh} .afold").getAttribute("aria-expanded"), document.querySelector("${gh} .gdisc").getAttribute("aria-expanded"), document.querySelector("${kh} .afold").getAttribute("aria-expanded")]`;
    if (await f.eval(`document.querySelector("${kh} .afold").getAttribute("aria-expanded")`) !== "true") await f.click(`${kh} .afold`);
    await f.until(`!!document.querySelector('.alane[data-lane="track:${kid}:gain"]')`, "a track's own lanes");
    is(await f.eval(folds), ["true", "true", "true"], "lanes of the group and of Kick open; the tracks shown");
    await f.click(`${gh} .gdisc`);
    await shows(heads, ["G Kit", "Hat", "Snare top", "Tom 1", "Overheads", "Room", "Bus 1", "Bus 2", "Master"], "hidden here");
    ok(await f.eval(`breadmix.arrange.rows.every((r) => !r.head.root.hidden) && !!document.querySelector('.alane[data-lane="bus:${g}:gain"]')`), "no row for a hidden track; the group's lanes stay");
    is(await f.eval(folds), ["true", "false", "true"], "hiding the tracks leaves every lanes' fold as it was");
    await f.click("#viewMixer");
    await shows(names, ["Kit", "Hat", "Snare top", "Tom 1", "Overheads", "Room"], "and in the mixer");
    await f.click("#tracks .strip.group .gdisc");
    await f.click("#viewArrange");
    await shows(`breadmix.arrange.order.length`, 12, "shown again");
    await f.until(`!!document.querySelector('${kh} .alane[data-lane="track:${kid}:gain"]')`, "Kick comes back with its lanes open");
    await f.click(`${gh} .afold`);
    await f.until(`!document.querySelector('.alane[data-lane="bus:${g}:gain"]')`, "the group's lanes fold");
    is(await f.eval(folds), ["false", "true", "true"], "folding the group's lanes leaves its tracks and their lanes");
    is(await f.eval(`document.querySelectorAll(".ahead.member:not([hidden])").length`), 3, "its tracks stay");
  });
  await step("groups: the arrangement's headers: S clear of the meter; no FX button or editor in Arrange", async () => {
    const g = await group(), gh = ".ahead.group", ed = `document.getElementById("fxEditor")`;
    // one row or two: every button inside its header and clear of its meter
    const clash = `[...document.querySelectorAll(".ahead:not([hidden])")].flatMap((h) => { const m = h.querySelector(".ameter").getBoundingClientRect(), a = h.querySelector(".amain").getBoundingClientRect();
      return [...h.querySelectorAll(".abtns .mb")].filter((b) => { const r = b.getBoundingClientRect(); return r.width < 20 || r.right > m.left || r.right > a.right; }).map((b) => h.id + " " + b.textContent); })`;
    ok(await f.eval(`document.querySelector("${gh}").classList.contains("low") && document.querySelector(".ahead.master").classList.contains("low")`), "the headers of the group and the master have one row");
    is(await f.eval(clash), [], "buttons under a meter or cut off");
    is(await f.eval(`document.querySelectorAll(".ahead .fxb").length`), 0, "no FX buttons in the arrangement");
    await f.click(`${gh} [data-map="bus:${g}:solo"]`);                                  // where it shows: not under the meter
    await f.until(`!!breadmix.store.value("bus:${g}:solo")`, "the group soloed from its header");
    await f.click(`${gh} [data-map="bus:${g}:solo"]`);
    await f.until(`!breadmix.store.value("bus:${g}:solo")`, "and not");
    await f.eval(`breadmix.fx.open({ t: "bus", id: ${g}, slot: 1 })`);
    ok(await f.eval(`${ed}.hidden && !breadmix.fx.isOpen`), "cannot open FX in the arrangement");
  });
  await step("groups: the arrangement's selection and headers offer grouping", async () => {
    const tid = await f.eval(`breadmix.store.state.tracks.find((t) => t.name === "Tom 1").id`), oid = await f.eval(`breadmix.store.state.tracks.find((t) => t.name === "Overheads").id`);
    await f.eval(`breadmix.arrange.sel.set(0, breadmix.arrange.length / 2, [${tid}, ${oid}])`);
    const at = await f.eval(`(() => { const a = breadmix.arrange, r = a.rows.find((x) => x.head.id === ${tid} && x.head.kind === "track"), v = document.getElementById("arrView").getBoundingClientRect(); return [Math.round(v.x + a.win.x(a.length / 4)), Math.round(v.y + r.y - a.y + r.h / 2)]; })()`);
    await f.click(at, { button: 2 });
    await f.until(`[...document.querySelectorAll(".popover .mitem")].some((b) => b.textContent === "Group these tracks…")`, "the selection's menu");
    is(await item("Group these tracks…"), true);
    await f.until(`document.querySelectorAll("dialog .gpick input:checked").length === 2`, "the selected tracks are ticked");
    await f.eval(`document.querySelector("dialog input").focus()`);
    await f.type("Toms"); await f.key("Enter");
    await f.until(`!document.querySelector("dialog") && breadmix.store.state.buses.filter((b) => b.role === "group").length === 2`, "a second group");
    await shows(`breadmix.arrange.order.filter((h) => h.group).map((h) => h.name.textContent)`, ["Kit", "Toms"], "two groups");
    const head = (name) => f.eval(`(() => { const r = [...document.querySelectorAll(".ahead .aname")].find((x) => x.textContent === ${JSON.stringify(name)}).getBoundingClientRect(); return [Math.round(r.x + r.width / 2), Math.round(r.y + r.height / 2)]; })()`);
    await f.click(await head("Toms"), { button: 2 });
    await f.until(`[...document.querySelectorAll(".popover .mitem")].some((b) => b.textContent === "Ungroup…")`, "the group header's menu");
    await f.key("Escape");
    await f.click(await head("Hat"), { button: 2 });
    await f.until(`[...document.querySelectorAll(".popover .mitem")].some((b) => b.textContent === "Into group Toms")`, "a track header's menu");
    await f.key("Escape");
    await f.click("#viewMixer");
    await f.click("#modeLive");
    await f.until("breadmix.store.transport.take === 0");
  });
  await step("groups: ungroup sends the tracks back to the master; no track goes; undo brings the group back", async () => {
    const before = await f.eval(`breadmix.mock.state.tracks.map((t) => t.name)`), g = await group();
    await f.click("#tracks .strip.group .shead");
    is(await item("Ungroup…"), true);
    await f.until(`document.querySelector("dialog .dtext")?.textContent.includes("go back to the master")`, "the question");
    is(await f.eval(`document.querySelector("dialog .dtitle").textContent`), `Ungroup "Kit"?`);
    await f.click("dialog .btn.active");
    await f.until(`!breadmix.mock.state.buses.some((b) => b.id === ${g})`, "ungrouped");
    is(await f.eval(`breadmix.mock.state.tracks.map((t) => t.name)`), before, "the tracks, as they were");
    is(await inGroup(g), [], "on the master");
    await shows(`document.querySelectorAll("#tracks .strip.group").length`, 1, "the other group stays");
    await f.click('.tab[data-tab="session"]');
    await f.click("#sUndo");
    await f.until(`breadmix.mock.state.buses.some((b) => b.id === ${g})`, "undone");
    is(await inGroup(g), ["Kick", "Snare btm", "Tom 2"], "with its tracks");
  });

  // ---- many strips, other sizes
  await load("tracks=32", 1920, 1080);
  await f.eval("new Promise((r) => requestAnimationFrame(() => requestAnimationFrame(r)))");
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
    // A remembered Arrange view must not turn this into a hidden-mixer benchmark.
    await f.click("#viewMixer");
    ok(await f.eval(`document.querySelector("#tracks .vmeter").getBoundingClientRect().height > 100`), "visible track meters");
    await f.click("#play");
    await f.until("breadmix.store.transport.state === 'playing'");
    const r = await f.eval(`(async () => {
      let dom = 0; const mo = new MutationObserver((l) => { for (const m of l) dom += [...m.addedNodes, ...m.removedNodes].filter((n) => n.nodeType === 1).length; });
      mo.observe(document.getElementById("mixer"), { childList: true, subtree: true });
      const gaps = []; let work = 0, last = performance.now(), ticks = 0;
      const raf = breadmix.mixer.tick.bind(breadmix.mixer), fr = breadmix.mixer.frame.bind(breadmix.mixer);
      breadmix.mixer.tick = (n, d) => { const t = performance.now(); raf(n, d); work += performance.now() - t; ticks++; };
      breadmix.mixer.frame = (x) => { const t = performance.now(); fr(x); work += performance.now() - t; };
      const end = last + 1000;
      while (last < end) { await new Promise(requestAnimationFrame); const n = performance.now(); gaps.push(n - last); last = n; }
      mo.disconnect(); const span = gaps.reduce((s, x) => s + x, 0); gaps.sort((a, b) => a - b);
      return { fps: 1000 * gaps.length / span, p50: gaps[gaps.length >> 1], p99: gaps[Math.floor(gaps.length * 0.99)], max: gaps.at(-1), workPerFrame: work / ticks, dom };
    })()`);
    console.log(`      ${r.fps.toFixed(1)} fps, gap median ${r.p50.toFixed(1)} / 99 % ${r.p99.toFixed(1)} / max ${r.max.toFixed(1)} ms, meters ${r.workPerFrame.toFixed(2)} ms per frame`);
    is(r.dom, 0, "DOM nodes touched");
    ok(r.fps > 50, `${r.fps} fps`);
    await f.click("#stop");
  });
  for (const [name, w, h] of [["laptop", 1366, 700], ["tablet-landscape", 1024, 768], ["tablet-portrait", 768, 1024]]) {
    for (const n of [8, 32]) {
      await load(`tracks=${n}`, w, h);
      await f.eval("new Promise((r) => requestAnimationFrame(() => requestAnimationFrame(r)))");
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
    await load("tracks=8", 1366, 768);
    await f.eval("new Promise(requestAnimationFrame)");
    is(await f.eval(`[...document.querySelectorAll("#master .fxslot")].map((n) => n.classList.contains("free") ? "-" : "x").join("")`), "xx-", "folded: the marks and one add control");
    await f.click(`${slot("#master", 1)} .fxopen`);
    await f.until(`!document.getElementById("fxEditor").hidden && document.querySelector("#fxEditor .fxtitle").textContent === "Glue compressor"`, "the master's glue");
    await f.eval("new Promise(requestAnimationFrame)");
    const ed = await rect("#fxEditor"), fad = `document.querySelector("#tracks .strip .fader").offsetHeight`, f0 = await f.eval(fad);
    ok(ed.bottom <= 768 && ed.top >= 350 && f0 >= 40, `editor ${ed.top}..${ed.bottom}, fader ${f0}`);
    is(await f.eval("document.documentElement.scrollWidth"), 1366, "page width");
    await f.shot(join(shots, "insert-laptop.png"));
    await f.drag("#fxEditor .fxgrip", 0, 30, { steps: 8 });
    await sleep(150);
    const ed2 = await rect("#fxEditor");
    ok(Math.abs(ed2.height - (ed.height - 30)) <= 2 && (await rect("#mixer")).bottom > ed.top + 20, `dragged: ${ed.height} -> ${ed2.height}`);
    await f.click("#fxEditor .fxgrip", { count: 2 });
    await sleep(150);
    is((await rect("#fxEditor")).height, ed.height, "double-click: the default height");
  });
  const fxExpand = "#fxEditor .fxexpand";
  const fxLayout = `document.getElementById("fxEditor").dataset.layout`;
  const active = (selector) => `document.activeElement.matches(${JSON.stringify(selector)})`;
  await step("insert editor expand and restore: workspace only, keyboard, focus and compact scroll", async () => {
    await load("tracks=16", 1366, 700);
    if (!(await f.eval(`document.body.classList.contains("side-open")`))) await f.click("#menu");
    const statusTab = '.tab[data-tab="status"]';
    await f.click(statusTab);
    const launch = `${kickSlot(1)} .fxopen`;
    // A zero-detail activation exercises the keyboard/assistive launch path.
    await f.eval(`(document.querySelector("${launch}").focus(), document.activeElement.click())`);
    await f.until(`document.querySelector('#fxEditor .fxtitle')?.textContent === 'Filter' && document.activeElement.closest('#fxEditor')`, "keyboard launch");
    await f.eval(`document.querySelector('#fxEditor .fxgrip').focus()`);
    await f.key("ArrowUp");
    const compact = await rect("#fxEditor"), mixer = await rect("#mixer");
    const side = await rect("#side"), bar = await rect("#bar"), seek = await rect("#seek");
    const pref = await f.eval(`localStorage.getItem('bm-fx-h')`);
    const scroll = `[document.getElementById('mixer').scrollLeft, document.getElementById('mixer').scrollTop]`;
    await f.eval(`document.getElementById('mixer').scrollTo(110, 45)`);
    const position = await f.eval(scroll);
    ok(position[0] > 0, "the mixer really scrolled");
    await f.eval(`document.querySelector('${fxExpand}').focus()`);
    is(await f.eval(`document.activeElement.getAttribute('aria-label')`), "Expand insert editor", "expansion button name");
    await f.eval(`document.activeElement.click()`);
    const wide = await rect("#fxEditor");
    is([wide.top, wide.bottom, wide.left, wide.right], [mixer.top, compact.bottom, compact.left, compact.right], "fills the mixer workspace inside its usual gutter");
    is(await rect("#side"), side, "settings geometry");
    is(await rect("#bar"), bar, "transport geometry");
    is(await rect("#seek"), seek, "seek geometry");
    is(await f.eval(`[document.activeElement.getAttribute('aria-label'), document.activeElement.getAttribute('aria-expanded'), document.activeElement.getAttribute('aria-controls'), document.querySelector('#fxEditor .fxgrip').hidden]`), ["Restore insert editor", "true", "fxEditor", true], "restore control and focus");
    await f.eval(`document.querySelector("${launch}").focus()`);
    ok(await f.eval(active(fxExpand)), "covered strip cannot receive focus");
    await f.click(statusTab);
    is(await f.eval(`document.querySelector('.tab[aria-selected=true]').dataset.tab`), "status", "settings still reachable");
    await f.key("\uE004");
    ok(await f.eval(`document.activeElement.closest('#side') && !document.getElementById('mixer').hidden`), "Tab navigates settings without switching views");
    await f.click(fxExpand);
    is(await rect("#fxEditor"), compact, "button restores the exact compact geometry");
    ok(await f.eval(active(fxExpand)), "focus stays on the toggle");
    is(await f.eval(scroll), position, "mixer scroll survived expansion");
    is(await f.eval(`localStorage.getItem('bm-fx-h')`), pref, "layout toggle did not change saved height");
    await f.click(fxExpand);
    await f.until(`${fxLayout} === 'expanded'`, "expanded again");
    await f.key("Escape");
    is(await f.eval(fxLayout), "compact", "Escape first restores");
    await f.key("Escape");
    ok(await f.eval(`document.getElementById('fxEditor').hidden && ${active(launch)}`), "second Escape closes and returns focus to the launcher");
    await f.eval(`localStorage.removeItem('bm-fx-h')`);
  });
  await step("expanded insert editor: effect and strip removal, responsive resize and drawer", async () => {
    await load("tracks=8", 1366, 768);
    await f.click(`${kickSlot(1)} .fxopen`);
    const compact = await rect("#fxEditor"), kick = await id(0);
    await f.click(fxExpand);
    await f.viewport(740, 640);
    await f.until(`${fxLayout} === 'overlay' && ${active('#fxEditor .dback')}`, "phone overlay keeps editor focus");
    is((await rect("#fxEditor")).top, (await rect("#seek")).bottom, "seek remains visible on a phone");
    await f.click("#menu", { type: "touch" });
    await f.until(`document.getElementById('side').getBoundingClientRect().right === innerWidth`, "drawer above the editor");
    await f.click('.tab[data-tab="midi"]', { type: "touch" });
    await f.click("#scrim", { type: "touch" });
    ok(await f.eval(`!document.body.classList.contains('side-open') && !document.getElementById('fxEditor').hidden`), "drawer closes without closing FX");
    await f.viewport(1366, 768);
    await f.until(`${fxLayout} === 'expanded'`, "desktop expansion resumes on resize");
    is(await f.eval(`document.querySelector('.tab[aria-selected=true]').dataset.tab`), "midi", "drawer tab stays selected");
    await f.click(fxExpand);
    is(await rect("#fxEditor"), compact, "original compact size after the resize round trip");
    await f.click(`#master .fxslot[data-slot="1"] .fxopen`);
    await f.until(`breadmix.fx.sel.t === 'master' && breadmix.fx.sel.slot === 1`, "another slot in the same shell");
    is(await f.eval(fxLayout), "compact", "switching slots after restore stays compact");
    await f.eval("new Promise((r) => requestAnimationFrame(r))");
    await f.click(`${kickSlot(1)} .fxopen`);
    await f.until(`breadmix.fx.sel.t === 'track' && breadmix.fx.sel.id === ${kick} && breadmix.fx.sel.slot === 0`, "back to Kick's first slot");
    await f.click(fxExpand);
    await f.eval(`breadmix.mock.ops.insert_set({ strip: 'track', id: ${kick}, slot: 0, type: '' })`);
    await f.until(`${fxLayout} === 'expanded' && document.querySelectorAll('#fxEditor .fxpick').length === 8 && document.getElementById("fxEditor").contains(document.activeElement)`, "removing the effect leaves its expanded chooser");
    await f.eval(`breadmix.mock.ops['track.remove']({ id: ${kick} })`);
    await f.until(`document.getElementById('fxEditor').hidden && ${fxLayout} === 'compact' && ${active('#viewMixer')}`, "removing the selected strip closes FX and returns focus to the view switch");
    is(await f.eval(`getComputedStyle(document.getElementById('mixer')).visibility`), "visible", "mixer uncovered after removal");
  });
  await step("Arrange has no FX button and cannot access the insert editor", async () => {
    await load("tracks=3", 1600, 900);
    await f.until(`!document.getElementById('modeTake').disabled`, "TAKE button enabled");
    await f.click("#modeTake");
    await f.until(`!document.getElementById('viewArrange').disabled`, "a take for Arrange");
    // Open FX in Mixer (compact and expanded), then switch to Arrange: FX must close.
    await f.click(`${slot("#master", 1)} .fxopen`);
    await f.until(`!document.getElementById('fxEditor').hidden && breadmix.fx.sel?.t === 'master'`, "FX open in Mixer");
    await f.click("#viewArrange");
    await f.until(`document.getElementById('fxEditor').hidden && !breadmix.fx.isOpen && !document.body.classList.contains('fxed-open')`, "switching to Arrange closes compact FX");
    is(await f.eval(`document.querySelectorAll('#arrange .fxb').length`), 0, "no FX buttons in Arrange");
    await f.eval(`breadmix.fx.open({ t: 'master', id: 0, slot: 0 })`);
    ok(await f.eval(`document.getElementById('fxEditor').hidden && !breadmix.fx.isOpen`), "cannot open FX in Arrange");
    await f.click("#viewMixer");
    await f.click(`${slot("#master", 1)} .fxopen`);
    await f.click(fxExpand);
    await f.until(`${fxLayout} === 'expanded'`, "expanded in Mixer");
    await f.click("#viewArrange");
    await f.until(`document.getElementById('fxEditor').hidden && !breadmix.fx.isOpen && ${fxLayout} === 'compact'`, "switching to Arrange closes expanded FX");
    await f.click("#viewMixer");
  });
  await step("scaling the bottom FX bar stops at the channel strip minimum and never cuts across strips", async () => {
    await load("tracks=8", 1440, 900);
    await f.until(`!document.getElementById('modeTake').disabled`, "TAKE button enabled");
    const check = async (label) => {
      await f.eval("new Promise((r) => requestAnimationFrame(() => requestAnimationFrame(r)))");
      const r = await f.eval(`(() => {
        const strips = [...document.querySelectorAll('#mixer .strip:not([hidden])')];
        const bad = strips.filter((s) => {
          const sr = s.getBoundingClientRect();
          const fad = s.querySelector('.sec.fad').getBoundingClientRect();
          const foot = s.querySelector('.fadfoot').getBoundingClientRect();
          return fad.bottom > sr.bottom + 0.5 || foot.bottom > sr.bottom + 0.5;
        }).map((s) => ({
          id: s.id,
          strip: Math.round(s.getBoundingClientRect().bottom),
          fad: Math.round(s.querySelector('.sec.fad').getBoundingClientRect().bottom),
          foot: Math.round(s.querySelector('.fadfoot').getBoundingClientRect().bottom),
        }));
        const heights = strips.map((s) => Math.round(s.getBoundingClientRect().height));
        const boxes = ['tracks', 'buses', 'master'].map((id) => Math.round(document.getElementById(id).getBoundingClientRect().height));
        const m = document.getElementById('mixer'), ed = document.getElementById('fxEditor');
        return { bad, minH: Math.min(...heights), maxH: Math.max(...heights), boxes,
          mixerH: m.clientHeight, mixerScrollH: m.scrollHeight, minMixer: breadmix.mixer.minHeight,
          edH: Math.round(ed.getBoundingClientRect().height) };
      })()`);
      is(r.bad, [], `${label}: every strip border wraps its fader and value box`);
      ok(r.maxH - r.minH <= 1, `${label}: all strips keep equal height (${r.minH}..${r.maxH})`);
      ok(r.boxes.every((h) => h >= r.maxH - 1), `${label}: strip containers match strip height (${JSON.stringify(r.boxes)} vs ${r.maxH})`);
      return r;
    };
    for (const mode of ["live", "take"]) {
      if (mode === "take") {
        await f.click("#modeTake");
        await f.until(`document.body.classList.contains('takemode')`, "TAKE mode");
      }
      await f.click(`${kickSlot(1)} .fxopen`);
      await f.until(`!document.getElementById('fxEditor').hidden`, `${mode}: FX open`);
      const normal = await check(`${mode} default FX height`);
      await f.drag("#fxEditor .fxgrip", 0, -400, { steps: 10 });
      const capped = await check(`${mode} max FX bar`);
      ok(capped.edH > normal.edH, `${mode}: FX bar grew up to its limit (${normal.edH} -> ${capped.edH})`);
      ok(capped.mixerH >= capped.minMixer - 1 && capped.mixerScrollH <= capped.mixerH + 1, `${mode}: scaling blocked before squeezing strips (mixer ${capped.mixerH}, scroll ${capped.mixerScrollH}, min ${capped.minMixer})`);
      await f.eval(`document.querySelector('#fxEditor .fxgrip').focus()`);
      await f.key("PageUp");
      const afterKey = await check(`${mode} PageUp at cap`);
      ok(Math.abs(afterKey.edH - capped.edH) <= 1, `${mode}: keyboard resize stays blocked at cap (${capped.edH} vs ${afterKey.edH})`);
      await f.eval(`document.querySelector('#fxEditor .fxgrip').dispatchEvent(new MouseEvent('dblclick', { bubbles: true }))`);
      const reset = await check(`${mode} reset FX height`);
      ok(reset.maxH >= capped.maxH && Math.abs(reset.maxH - normal.maxH) <= 2, `${mode}: strips recover height when FX bar shrinks (${capped.maxH} -> ${reset.maxH}, was ${normal.maxH})`);
      await f.click("#fxEditor .fxclose");
      await f.until(`document.getElementById('fxEditor').hidden`, `${mode}: FX closed`);
    }
    // Even in a short viewport, the editor stays clamped at its minimum height and strips never lose their borders.
    await f.click("#modeLive");
    await f.until(`!document.body.classList.contains('takemode')`, "back to LIVE");
    await f.viewport(1366, 640);
    await f.click(`${kickSlot(1)} .fxopen`);
    await f.until(`!document.getElementById('fxEditor').hidden`, "short window: FX open");
    const shortBefore = await check("short window FX");
    await f.drag("#fxEditor .fxgrip", 0, -200, { steps: 8 });
    const shortAfter = await check("short window FX drag up");
    ok(shortAfter.edH <= 236 && Math.abs(shortAfter.edH - shortBefore.edH) <= 1, `short window: FX bar stays blocked at minimum height (${shortBefore.edH} -> ${shortAfter.edH})`);
    await f.eval(`document.querySelector('#fxEditor .fxgrip').dispatchEvent(new MouseEvent('dblclick', { bubbles: true }))`);
    await f.click("#fxEditor .fxclose");
    await f.until(`document.getElementById('fxEditor').hidden`, "short window: FX closed");
  });
  await step("inserts on a phone: expanded rows, touch knobs, back to the mixer to add", async () => {
    await load("tracks=8", 360, 640);
    await f.eval("new Promise(requestAnimationFrame)");
    await f.click(`${kickSlot(1)} .fxopen`, { type: "touch" });
    await f.until(`!document.getElementById("fxEditor").hidden && !!document.querySelector('${knob("lc_q")}')`, "the filter");
    await f.eval("new Promise(requestAnimationFrame)");
    const ed = await rect("#fxEditor"), seek = await rect("#seek");
    ok(Math.abs(ed.top - seek.bottom) <= 1 && ed.bottom === 640 && ed.left === 0 && ed.right === 360, `over the mixer: ${JSON.stringify(ed)}`);
    ok(await f.eval(`document.querySelector("#fxEditor .dback").offsetWidth > 0 && document.querySelector("#fxEditor .fxclose").offsetWidth === 0 && !!document.querySelector("#fxEditor .master-view")`), "a way back, the narrow layout");
    is(await f.eval("document.documentElement.scrollWidth"), 360, "page width");
    await f.shot(join(shots, "insert-phone.png"));
    const k = `${knob("lc_q")} svg.knob`, q0 = await daemon("tracks[0].inserts[0].params[2]");
    await f.drag(k, 0, -6, { type: "touch", steps: 3 }); await flushed();
    is(await daemon("tracks[0].inserts[0].params[2]"), q0, "under the slop");
    await f.drag(k, 0, -40, { type: "touch", steps: 10 }); await flushed();
    ok(await daemon("tracks[0].inserts[0].params[2]") > q0 * 1.3, "dragged");
    // The fifth insert: return to the channel and use its Add button.
    for (const i of [1, 2, 3])
      await f.eval(`breadmix.mock.ops.insert_set({ strip: "track", id: ${await id(0)}, slot: ${i}, type: "filter" })`);
    await f.until(`document.querySelectorAll("#tracks .strip:first-of-type .fxused .fxslot").length === 4`, "four occupied slots");
    await f.click("#fxEditor .dback", { type: "touch" });
    await f.click(`${kickSlot(5)} .fxopen`, { type: "touch" });
    await f.until(`document.querySelectorAll("#fxEditor .fxpick").length === 8`, "the empty fifth slot");
    await f.click(`#fxEditor .fxpick[data-type="multiband"]`, { type: "touch" });
    await f.until(`document.querySelectorAll('#fxEditor .btab').length === 3`, "the bands");
    const hi = `${knob("hi_gain")} svg.knob`;
    await f.click("#fxEditor .btab:last-child");
    await f.drag(hi, 0, -40, { type: "touch", steps: 10 }); await flushed();
    ok(await daemon("tracks[0].inserts[4].params[24]") > 1, "the high band's gain");
    await f.shot(join(shots, "insert-phone-bands.png"));
    await f.click("#fxEditor .dback", { type: "touch" });
    await f.click(`${kickSlot(6)} .fxopen`, { type: "touch" });
    await f.until(`breadmix.fx.sel.slot === 5 && document.querySelectorAll("#fxEditor .fxpick").length === 8`, "sixth slot");
    await f.click(`#fxEditor .fxpick[data-type="limiter"]`, { type: "touch" });
    await f.until(`breadmix.mock.state.tracks[0].inserts[5]?.type === "limiter"`, "sixth effect installed");
    await f.eval(`breadmix.mock.ops.insert_set({ strip: "track", id: ${await id(0)}, slot: 2, type: "" })`);
    await f.until(`!document.querySelector("${kickSlot(3)}") && document.querySelector("${kickSlot(6)}").classList.contains("sel")`, "the hole is hidden without renumbering slot six");
    await f.click("#fxEditor .dback", { type: "touch" });
    await f.until(`document.getElementById("fxEditor").hidden`, "back to the mixer");
  });
  await step("phone: select expanded track, group and master inserts without editing their chains", async () => {
    await load("tracks=3", 320, 568);
    const track = await id(0), group = await f.eval(`breadmix.mock.ops.group_create({name:"Kit",tracks:[${track}]}).id`);
    for (const [t, stripId, strip] of [["track", track, `#strip-track-${track}`], ["bus", group, `#strip-group-${group}`], ["master", 0, "#master"]]) {
      await f.eval(`["filter","limiter","compressor","glue","multiband","resonator"].forEach((type,slot) => breadmix.mock.ops.insert_set({strip:"${t}",id:${stripId},slot,type}))`);
      const rows = `${strip} .fxused`, first = `${slot(strip, 1)} .fxopen`, last = `${slot(strip, 6)} .fxopen`;
      await f.until(`document.querySelector("${last} .fxname")?.textContent === "Resonator"`);
      await f.eval(`breadmix.mock.received.length = 0`);
      const chain = `JSON.stringify(Array.from({length:6}, (_,i) => breadmix.store.insert("${t}",${stripId},i)))`, before = await f.eval(chain);
      ok(await f.eval(`(() => {
        const list = document.querySelector("${rows}"), first = document.querySelector("${first}");
        return list.scrollHeight > list.clientHeight && first.querySelector(".fxname").offsetHeight > 0 &&
          first.previousElementSibling.offsetHeight > 0 && document.querySelector("${strip} .inserts .cap").tagName === "DIV";
      })()`), "visible names and power dots, no fold button, and a scrollable long chain");
      await f.click(first, { type: "touch" });
      await f.until(`breadmix.fx.type === "filter" && document.querySelector("${slot(strip, 1)}").classList.contains("sel")`);
      await f.click("#fxEditor .dback", { type: "touch" });
      await f.click(last, { type: "touch" });
      await f.until(`breadmix.fx.type === "resonator" && document.querySelector("#fxEditor .fxhead > .fxpower + .fxtitle")?.textContent === "Resonator"`);
      await f.click("#fxEditor .dback", { type: "touch" });
      await f.eval(`(document.querySelector("${first}").focus(), document.activeElement.click())`);
      await f.until(`breadmix.fx.type === "filter" && document.getElementById("fxEditor").contains(document.activeElement)`);
      await f.click("#fxEditor .dback", { type: "touch" });
      is(await f.eval(chain), before, "switching preserved the entire chain");
      is(await f.eval(`breadmix.mock.received.filter(m => /^insert_(?!watch)/.test(m.op))`), [], "selection sent no insert edits");
    }
    const first = '#master .fxslot[data-slot="0"] .fxopen';
    await f.drag(first, 0, 35);
    await f.until(`breadmix.mock.state.master.inserts[1].type === "filter"`);
    is(await daemon("master.inserts[0].type"), "limiter", "drag reordered occupied slots");
  });
  await step("inserts in a short window: the editor covers the mixer under the bar, its controls in reach", async () => {
    await load("tracks=8", 1280, 520);
    await f.eval("new Promise(requestAnimationFrame)");
    await f.click(`${slot("#master", 2)} .fxopen`);
    await f.until(`document.querySelector("#fxEditor .fxtitle")?.textContent === "Limiter"`, "the master's limiter");
    await f.eval("new Promise(requestAnimationFrame)");
    const ed = await rect("#fxEditor"), seek = await rect("#seek");
    ok(Math.abs(ed.top - seek.bottom) <= 1 && ed.bottom === 520, `over the mixer: ${JSON.stringify(ed)}`);
    const k = await rect(`${knob("ceil")} svg.knob`);
    ok(k.top >= ed.top && k.bottom <= 520, `the ceiling knob in sight: ${JSON.stringify(k)}`);
    await f.shot(join(shots, "insert-short.png"));
    await f.key("Escape");
    await f.until(`document.getElementById("fxEditor").hidden`);
  });
  await step("global history outside a session, with native text shortcuts left alone", async () => {
    await load("session=0&tracks=3", 360, 640);
    const [bar, history] = await Promise.all([rect("#bar"), rect("#historyBox")]);
    ok(history.right <= bar.right && history.bottom <= bar.bottom, "both controls are in reach on a phone");
    const gain = "breadmix.store.value('master:0:gain')";
    await f.eval(`breadmix.client.set('master:0:gain', -12)`);
    await f.until(`!document.querySelector('#bar #sUndo').disabled`);
    const untouched = await f.eval(`(() => {
      const input = document.createElement('input'), text = document.createElement('div');
      text.contentEditable = 'true'; document.body.append(input, text);
      const unaffected = [input, text].every(el => el.dispatchEvent(new KeyboardEvent('keydown', {
        key: 'z', metaKey: true, bubbles: true, cancelable: true
      })));
      input.remove(); text.remove(); return unaffected;
    })()`);
    ok(untouched, "text controls keep browser undo");
    is(await f.eval(gain), -12);
    await f.eval(`document.body.dispatchEvent(new KeyboardEvent('keydown', {
      key: 'z', metaKey: true, bubbles: true, cancelable: true
    }))`);
    await f.until(`${gain} === 0 && !document.querySelector('#bar #sRedo').disabled`);
    await f.eval(`document.body.dispatchEvent(new KeyboardEvent('keydown', {
      key: 'y', ctrlKey: true, bubbles: true, cancelable: true
    }))`);
    await f.until(`${gain} === -12`);
  });
  await step("Contour EQ: graph drag, band bypass and independent audition modes", async () => {
    await load("tracks=3", 1366,768);
    await f.eval(`breadmix.fx.open({t:"master",id:0,slot:2})`);
    await f.click('.fxpick[data-type="contour"]');
    await f.until(`document.querySelector('.eq-empty') && !document.querySelector('.eq-empty').hidden`);
    const values = "breadmix.mock.state.master.inserts[2].params";
    await f.drag('.eq-well canvas',50,-24);
    await f.until(`${values}[0] === 1 && ${values}[2] > 650 && ${values}[3] > 0`, "graph sets frequency and gain");
    await flushed();
    const band = await f.eval(`${values}.slice(0,6)`);
    const center = await f.point('.eq-well canvas'), node = [center[0]+50,center[1]-24];
    ok(await f.eval(`!document.querySelector('.eq-undo, .eq-redo')`), "no EQ-only history controls");
    await f.until(`!document.querySelector('#sUndo').disabled`, "Undo enabled");
    await f.click('#sUndo'); await f.until(`${values}[0] === 0 && !document.querySelector('#sRedo').disabled`, "creating and dragging was one gesture");
    await f.click('#sRedo'); await f.until(`JSON.stringify(${values}.slice(0,6)) === '${JSON.stringify(band)}' && JSON.stringify(breadmix.store.state.master.inserts[2]?.params.slice(0,6)) === '${JSON.stringify(band)}'`);
    await f.click(node,{count:2}); await f.until(`${values}[1] === 0`, "double-click bypasses rather than deleting");
    await f.click(node,{type:"touch"}); await f.until(`${values}[1] === 1`, "touch toggles back");
    await f.key("Delete"); await f.until(`${values}[0] === 0`, "Delete removes the focused point");
    const graphFocusStyle = `(() => {
      const c = document.querySelector('.eq-well canvas'); c.focus();
      const s = getComputedStyle(c); return [s.outlineStyle,s.boxShadow];
    })()`;
    ok(await f.eval(`document.activeElement.matches('.eq-add')`), "after Delete, focus moves to + Band");
    is(await f.eval(graphFocusStyle), ["none","none"], "a focused graph never gets a border or ring");
    const shortcut = shift => f.eval(`document.activeElement.dispatchEvent(new KeyboardEvent("keydown",{key:"z",ctrlKey:true,shiftKey:${shift},bubbles:true,cancelable:true}))`);
    await f.until(`!document.querySelector('#sUndo').disabled`, "Undo enabled after Delete");
    await shortcut(false); await f.until(`${values}[0] === 1 && !document.querySelector('#sRedo').disabled`, "Ctrl-Z restores it");
    await shortcut(true); await f.until(`${values}[0] === 0 && !document.querySelector('#sUndo').disabled`, "Ctrl-Shift-Z redoes deletion");
    await shortcut(false); await f.until(`${values}[0] === 1 && breadmix.store.state.master.inserts[2]?.params[0] === 1`);
    await f.drag(node,-30,14); await f.until(`${values}[2] < ${band[2]} && ${values}[3] < ${band[3]} && !document.querySelector('#sUndo').disabled`);
    await flushed();
    await f.click('#sUndo'); await f.until(`JSON.stringify(${values}.slice(0,6)) === '${JSON.stringify(band)}'`,"undo both axes at once");
    await f.click('.eq-add'); await f.until(`${values}[6] === 1`);
    await f.click('.eq-tab');
    const buttons = '.eq-band:not([hidden]) .eq-actions button';
    await f.click(`${buttons}:nth-child(2)`); await f.until(`${values}[30] === 1`);
    await f.click(`${buttons}:nth-child(3)`); await f.until(`${values}[30] === 6`);
    await f.until(`(() => {
      const c = document.querySelector('.eq-well canvas'), ctx = c.getContext('2d');
      const x = hz => Math.round((29+(c.clientWidth-58)*Math.log(hz/20)/Math.log(1000))*devicePixelRatio);
      const rgba = hz => ctx.getImageData(x(hz),Math.round(20*devicePixelRatio),1,1).data;
      const inside = rgba(${values}[2]), outside = rgba(180);
      return inside[0] > outside[0]+60 && outside[3] > inside[3]+40;
    })()`, "the canvas highlights the focused frequencies and dims outside them");
    await f.shot(join(shots,"contour-focus.png"));
    await f.click(`${buttons}:first-child`); await f.until(`${values}[30] === 0 && ${values}[1] === 0 && ${values}[0] === 1 && ${values}[6] === 1`);
    await f.click(`${buttons}:first-child`);
    await f.eval(`breadmix.mock.insertMeter({type:"contour",active:true,frame:1024,rate:48000,stream:1,input_db:-9,output_db:-12,pre_db:Array(384).fill(-36),post_db:Array(384).fill(-48)})`);
    await f.until(`document.querySelector('.eq-status').textContent.includes('Live spectrum')`);
    for (const m of ["pre","post","both"]) {
      await f.eval(`(()=>{const s=document.querySelector('.eq-display'); s.value='${m}'; s.dispatchEvent(new Event('change'));})()`);
      is(await f.eval(`[document.querySelector('.eq-pre').hidden,document.querySelector('.eq-post').hidden]`),
        [m === "post",m === "pre"],`legend follows ${m} display`);
    }
    const before = await f.eval(`JSON.stringify(${values})`);
    await f.click('.eq-tab'); await f.until(`!document.querySelector('.eq-tab.on')`, "combined curve alone");
    await f.click('.eq-tab'); await f.until(`!!document.querySelector('.eq-tab.on')`, "overlay just that band");
    is(await f.eval(`JSON.stringify(${values})`),before,"toggling the overlay never edits audio");
    await f.shot(join(shots,"contour-eq.png"));
  });
  await step("Contour Escape clears selection, restores compact mode and closes without deleting", async () => {
    const editor = "document.querySelector('#fxEditor')", tab = '.eq-tab:not([hidden])';
    const open = () => f.eval(`breadmix.fx.open({t:"master",id:0,slot:2})`);
    const band = "breadmix.mock.state.master.inserts[2]";
    const before = await f.eval(`JSON.stringify(${band})`);
    // Select via the graph as well as the inspector tabs.
    const node = await f.eval(`(async () => {
      const {axes} = await import('./js/contour-plot.js'), p = ${band}.params;
      const r = document.querySelector('.eq-well canvas').getBoundingClientRect();
      const a = axes(r.width,r.height,48000,12);
      return [Math.round(r.left+a.x(p[2])),Math.round(r.top+a.handleY(p[3]))];
    })()`);
    await f.click(node);
    await f.until(`document.activeElement.matches('.eq-well canvas') && document.querySelector('.eq-tab.on')`, "the selected graph point");
    await f.key("Escape");
    ok(await f.eval(`!${editor}.hidden && !document.querySelector('.eq-tab.on')`), "compact Escape only deselects the point");
    await f.key("Escape");
    ok(await f.eval(`${editor}.hidden`), "second Escape closes the compact editor");

    await open(); await f.click('#fxEditor .fxexpand'); await f.click(tab);
    await f.eval(`document.querySelector('.eq-span').focus()`);
    await f.key("Escape");
    ok(await f.eval(`${editor}.dataset.layout === 'expanded' && document.querySelector('.eq-tab.on')`), "Escape in a native select does not dismiss the editor or band");
    await f.eval(`document.querySelector('.eq-band:not([hidden]) .eq-delete').focus()`);
    await f.key("Escape");
    ok(await f.eval(`${editor}.dataset.layout === 'expanded' && !document.querySelector('.eq-tab.on') && document.activeElement.matches('.eq-tab')`), "expanded Escape deselects and leaves focus on the band tab");
    await f.eval(`document.activeElement.dispatchEvent(new KeyboardEvent('keydown', {key:'Escape', repeat:true, bubbles:true,cancelable:true}))`);
    ok(await f.eval(`${editor}.dataset.layout === 'expanded'`), "held Escape does not skip layers");
    await f.key("Escape");
    ok(await f.eval(`!${editor}.hidden && ${editor}.dataset.layout === 'compact'`), "second Escape restores compact mode");
    await f.key("Escape");
    ok(await f.eval(`${editor}.hidden`), "third Escape closes the editor");
    is(await f.eval(`JSON.stringify(${band})`), before, "Escape leaves the insert and all its bands in place");
  });
  await step("Contour Auto gain axis eases the plotted band and tick labels", async () => {
    await f.eval(`breadmix.fx.open({t:"master",id:0,slot:2})`);
    await f.until(`document.querySelector('.eq-well canvas')?.clientHeight > 80`);
    const state = await f.eval(`(() => {
      const canvas = document.querySelector('.eq-well canvas'), ctx = canvas.getContext('2d');
      const {arc, fillText, clearRect} = ctx;
      const frames = []; window.eqAxisFrames = frames;
      ctx.clearRect = function (...args) { frames.push({}); return clearRect.apply(this,args); };
      ctx.arc = function (x,y,r,...args) {
        if (r === 9) frames.at(-1).y ??= y;
        return arc.call(this,x,y,r,...args);
      };
      ctx.fillText = function (text,x,...args) {
        if (x === 24 && Number(text) === 0) frames.at(-1).zero = this.globalAlpha;
        if (x === 24 && text === '+36') frames.at(-1).topTick = this.globalAlpha;
        return fillText.call(this,text,x,...args);
      };
      const ed = breadmix.fx; ed.set(ed.desc.params.find(p => p.id === 'b1_gain'),25);
      const plotHeight = canvas.clientHeight-35;
      return {top:14, end:14+(1-25/36)*plotHeight/2};
    })()`);
    await f.until(`window.eqAxisFrames.some(f => f.topTick === 1 && Math.abs(f.y-${state.end}) < .01)`, "Auto settles on ±36 dB even without telemetry");
    const frames = await f.eval(`window.eqAxisFrames`);
    ok(frames.some(f => Math.abs(f.y-state.top) < .01), "the handle starts on the previous scale");
    ok(frames.some(f => f.y > state.top && f.y < state.end && f.topTick > 0 && f.topTick < 1), "the handle moves and the new tick fades in on intermediate frames");
    ok(frames.every(f => f.zero === 1), "the 0 dB tick stays visible throughout");
  });
  await step("FX pages: all shipped controls and actual SVGs fit on Mac, phone portrait and landscape", async () => {
    const types = ["filter", "glue", "limiter", "compressor", "multiband", "delayverb", "resonator"];
    await load("tracks=3&buses=1", 1366, 768);
    for (const [w, h] of [[1366, 768], [1366, 640], [320, 568], [568, 320], [844, 390]]) {
      await f.viewport(w, h);
      await f.eval(`(() => {
        document.documentElement.style.setProperty("--fx-h", ${h === 640 ? '"235px"' : '""'});
        breadmix.fx.close();
        breadmix.mock.ops.insert_set({ strip: "master", id: 0, slot: 2, type: "" });
      })()`);
      await f.eval("new Promise((r) => requestAnimationFrame(() => requestAnimationFrame(r)))");
      const arrow = await f.eval(`(() => {
        const n = document.querySelector("#addGroup"), b = n.getBoundingClientRect();
        return [!!document.querySelector("#mixer > .flow"), document.elementFromPoint(b.x+b.width/2,b.y+20)?.closest("button")?.id];
      })()`);
      if (w >= 844) is(arrow, [false, "addGroup"], "no decorative arrow over + Group");
      else is(arrow[0], false, "no decorative arrow");
      await f.eval(`breadmix.fx.open({t:"master",id:0,slot:2})`);
      await f.until(`document.querySelectorAll("#fxEditor .fxpick").length === 8`, "all eight choices");
      const clipped = await f.eval(`(() => {
        const body = document.querySelector("#fxEditor .dbody").getBoundingClientRect();
        return [...document.querySelectorAll("#fxEditor .fxpick")].filter(n => {
          const r = n.getBoundingClientRect();
          return r.bottom > body.bottom + 1 || r.right > body.right + 1 ||
            !n.contains(document.elementFromPoint(r.x + r.width/2, r.y + r.height/2));
        }).map(n => n.dataset.type);
      })()`);
      is(clipped, [], `${w}×${h}: every effect fits and can be picked`);
      for (const type of types) {
        await f.eval(`breadmix.mock.ops.insert_set({ strip: "master", id: 0, slot: 2, type: "${type}" })`);
        await f.eval(`breadmix.fx.open({t:"master",id:0,slot:2})`);
        await f.until(`breadmix.fx.type === "${type}" && document.querySelector(".dbody").dataset.type === "${type}"`, type);
        const pages = await f.eval(`document.querySelector(".fxpagesel") ? [...document.querySelector(".fxpagesel").options].map(o=>o.text) : document.querySelector(".btabs") ? [0,1,2] : [null]`);
        const actual = new Set();
        for (const p of pages) {
          if (typeof p === "number") await f.click(`#fxEditor .btab:nth-child(${p+1})`);
          if (typeof p === "string") await page(p);
          await f.eval(`new Promise((r) => requestAnimationFrame(r))`);
          const result = await f.eval(`(() => {
            const ed = document.querySelector("#fxEditor"), rect = ed.getBoundingClientRect();
            const shown = (n) => !!n.getClientRects().length;
            const bounds = (n) => { const r=n.getBoundingClientRect(); return r.width > 0 && r.height > 0 && r.left >= rect.left-1 && r.top >= rect.top-1 && r.right <= rect.right+1 && r.bottom <= rect.bottom+1; };
            const items = [...ed.querySelectorAll("button, select, [role=slider], .chart, .card, .legend, .ctitle, .readout")].filter((n)=>shown(n) && n.getBoundingClientRect().height);
            const bypass=ed.querySelector(".fxpow"), b=bypass.getBoundingClientRect();
            return { overflow: [ed, ...ed.querySelectorAll(".dbody, .fxstage, .fxwork, .fxpage:not([hidden])")].filter(shown).filter((n)=>n.scrollWidth>n.clientWidth+1||n.scrollHeight>n.clientHeight+1).map(n=>n.className),
              outside: items.filter(n=>!bounds(n)).map(n=>n.className.baseVal??n.className),
              bypass: [bypass.textContent, bypass.getAttribute("aria-pressed"), b.x-rect.x<16, document.elementFromPoint(b.x+b.width/2,b.y+b.height/2)===bypass],
              params: [...ed.querySelectorAll("[data-param]")].filter(shown).map(n=>n.dataset.param),
              plots: [...ed.querySelectorAll(".chart svg")].filter(shown).map(svg=>[svg.getAttribute("aria-label"), !!svg.querySelector("path[d],line[x1]"), svg.getBoundingClientRect().height]) };
          })()`);
          is(result.overflow, [], `${w}×${h} ${type} ${p} no scroll extent`);
          is(result.outside, [], `${w}×${h} ${type} ${p} controls and plots in bounds`);
          is(result.bypass, ["Bypass", "false", true, true], "obvious, left-aligned and hit-testable Bypass");
          ok(result.plots.every(([, drawn, height]) => drawn && height >= 54), `${w}×${h} ${type} ${p}: ${JSON.stringify(result.plots)}`);
          for (const id of result.params) actual.add(id);
        }
        is([...actual].sort(), await f.eval(`breadmix.store.fx.get("${type}").params.map(p=>p.id).sort()`), `${w}×${h} ${type}: every descriptor parameter reachable`);
        await f.click("#fxEditor .fxpow", { type: w < 900 ? "touch" : "mouse" });
        await f.until(`document.querySelector("#fxEditor .fxpow")?.getAttribute("aria-pressed") === "true" && breadmix.mock.state.master.inserts[2].bypass`, "Bypass toggles");
      }
    }
  });
  await step("Master panels: captions, selected bands and meters fit their own cards", async () => {
    // Run inside the real editor: a button can fit while the text it paints does not.
    function geometry(type) {
      const panel = document.querySelector(`.master-view[data-type="${type}"]`);
      const rect = n => n.getBoundingClientRect();
      const text = n => { const r = document.createRange(); r.selectNodeContents(n); return r.getBoundingClientRect(); };
      const check = (v, msg) => { if (!v) throw Error(`${innerWidth}×${innerHeight} ${type}: ${msg}`); };
      const inside = (r, box, msg, inset = 0) => check(r.width > 0 && r.height > 0 && r.left >= box.left + inset - 0.5 &&
        r.right <= box.right - inset + 0.5 && r.top >= box.top + inset - 0.5 && r.bottom <= box.bottom - inset + 0.5, msg);
      const center = r => r.x + r.width / 2;
      if (type !== "multiband") {
        const filter = type === "filter", cards = panel.querySelectorAll(filter ? ".fixed > .card" : ".character");
        check(cards.length === (filter ? 2 : 1), "missing cards");
        for (const card of cards) {
          inside(rect(card), rect(panel), "card outside panel");
          const labels = [...card.querySelectorAll(".knobs .klabel")];
          check(labels.map(n => n.textContent).join("|") === (filter ? "Frequency|Resonance" : "Range|Dry / wet|SC high pass|Soft clip"), "missing caption");
          let previous;
          for (const label of labels) {
            const caption = text(label), control = rect(label.nextElementSibling), value = label.parentNode.querySelector(".kvalue");
            inside(caption, rect(card), label.textContent);
            check(Math.abs(center(caption) - center(control)) < 1 && caption.bottom <= control.top + 1, `misaligned ${label.textContent}`);
            if (previous) check(caption.left >= previous.right + 3 && Math.abs(previous.top - caption.top) < 1, `crowded ${label.textContent}`);
            if (value) {
              const v = text(value); inside(v, rect(card), value.textContent);
              check(Math.abs(center(v) - center(control)) < 1 && v.top >= control.bottom - 1, `misaligned ${value.textContent}`);
            }
            previous = caption;
          }
          if (filter) {
            const toggle = rect(card.querySelector(".tg")), slope = rect(card.querySelector(".seg")), knobs = rect(card.querySelector(".knobs"));
            check(slope.top >= toggle.bottom + 2 && (knobs.top >= slope.bottom + 2 || knobs.left >= slope.right + 2), "cut controls not grouped");
            for (const n of card.querySelectorAll(".tg,.ctl button")) inside(text(n), rect(card), n.textContent);
          }
        }
        return;
      }
      const rows = [...panel.querySelectorAll(".bandrow, .btab")];
      check(rows.length === 3, "missing band");
      rows.forEach((row, i) => {
        inside(rect(row), rect(panel), "band outside panel");
        const bar = row.querySelector(".band-gr"), label = bar.previousElementSibling;
        check(label.textContent.endsWith(`${12+i}.5 dB`), `wrong meter ${label.textContent}`);
        inside(text(label), rect(row), label.textContent, 2);
        inside(rect(bar), rect(row), "GR track", 2);
        inside(rect(bar.firstElementChild), rect(bar), "GR fill");
        check(text(label).bottom < rect(bar).top, "GR label overlaps bar");
      });
      const section = panel.querySelector(".sccard"), key = section.querySelector(".key-face");
      check(panel.querySelectorAll(".sccard").length === 1 && !section.closest(".fixed, .bandrow, .btab"), "sidechain is shared, not a band setting");
      inside(rect(section), rect(panel), "sidechain section");
      inside(rect(key), rect(section), "source selector", 1);
      for (const n of section.querySelectorAll("button, select")) {
        const r = rect(n);
        check(document.elementFromPoint(r.x + r.width/2, r.y + r.height/2) === n, "sidechain control not hit-testable");
      }
      const stable = [section, ...rows, ...panel.querySelectorAll(".fixed > .card:not([hidden])")];
      return stable.map(n => { const {x,y,width,height} = rect(n); return [x,y,width,height]; });
    }
    const longName = "Parallel drum overheads - far room microphones";
    await load("tracks=2", 1366, 768);
    await f.eval(`breadmix.mock.ops["track.set"]({id:breadmix.mock.state.tracks[1].id,name:${JSON.stringify(longName)}})`);
    const t0 = await id(0);
    for (const [w,h] of [[1366,768], [1024,700], [844,390], [780,700], [390,844], [568,320], [320,568]]) {
      await f.viewport(w, h);
      await f.eval(`(breadmix.fx.close(), breadmix.mock.ops.insert_set({strip:"track",id:${t0},slot:2,type:""}), breadmix.mock.ops.insert_set({strip:"master",id:0,slot:2,type:""}))`);
      await f.eval("new Promise((r) => requestAnimationFrame(() => requestAnimationFrame(r)))");
      for (const type of ["filter", "glue", "multiband"]) {
        const t = type === "multiband" ? "track" : "master", target = t === "track" ? t0 : 0;
        const strip = t === "track" ? "tracks[0]" : "master";
        await f.eval(`breadmix.mock.ops.insert_set({strip:"${t}",id:${target},slot:2,type:"${type}"})`);
        await f.until(`breadmix.store.state.${strip}.inserts[2]?.type === "${type}"`);
        await f.eval(`breadmix.fx.open({t:"${t}",id:${target},slot:2})`);
        await f.until(`!!document.querySelector('.master-view[data-type="${type}"] .chart path[d]')`);
        if (type !== "multiband") { await f.eval(`(${geometry})("${type}")`); continue; }
        await f.eval(`(() => { const k = document.querySelector('.scsrc'); k.selectedIndex = 2; k.dispatchEvent(new Event('change')); })()`);
        await f.until(`breadmix.store.state.${strip}.inserts[2].sidechain?.on && document.querySelector('.key-face span').textContent === ${JSON.stringify(longName)}`);
        let baseline;
        for (let i = 0; i < 3; i++) {
          const tab = await f.eval(`!!document.querySelector('.btabs')`), row = `${tab ? '.btab' : '.bandrow'}:nth-child(${i+1})`;
          await f.click(tab ? row : `${row} .grcell`);
          await f.until(`!!document.querySelector('${row}.sel')`);
          await f.eval(`breadmix.mock.insertMeter({active:true,type:"multiband",frame:${i+1},rate:48000,stream:1,input_db:-3,output_db:-15,detector_db:-3,gr_db:12.5,gr_lo:12.5,gr_mid:13.5,gr_hi:14.5})`);
          await f.until(`document.querySelector('.band-gr').previousElementSibling.textContent.includes('12.5 dB')`);
          const positions = await f.eval(`(${geometry})("multiband")`);
          if (baseline) is(positions, baseline, `${w}×${h} band ${i} shifted`);
          baseline = positions;
        }
      }
    }
  });
  await step("FX telemetry: native-contract fixtures drive the SVGs, previews react, stale or misrouted data is cleared", async () => {
    await load("tracks=3", 1366, 768);
    const open = (slot) => f.eval(`breadmix.fx.open({t:"master",id:0,slot:${slot}})`);
    const pathOf = (s) => `document.querySelector(${JSON.stringify("#fxEditor " + s)})?.getAttribute("d") ?? null`;
    const meter = (type, gr, frame, extra = {}) => `breadmix.mock.insertMeter(${JSON.stringify({ active:true, type, frame, rate:48000, stream:12, input_db:-6, output_db:-12, detector_db:-9, gr_db:gr, ...extra })})`;
    const readout = `document.querySelector("#fxEditor .fxhistory .readout")?.textContent`;
    const waitWatch = (slot) => f.until(`breadmix.mock.received.some(m=>m.op==="insert.watch"&&m.strip==="master"&&m.slot===${slot})`, "selected-slot subscription");
    await open(1); await waitWatch(1);
    await f.until(`${readout} === "GR —"`, "no GR before data");
    const preview = pathOf(".env .cv");
    const autoShape = await f.eval(preview);
    ok(autoShape && await f.eval(pathOf(".env path[fill-opacity]")), "filled two-stage release preview");
    const ceiling = `document.querySelector("#fxEditor .fxhistory .ceil").getAttribute("y1")`;
    const y = await f.eval(ceiling);
    await f.eval('breadmix.mock.ops.insert_param({strip:"master",id:0,slot:1,param:1,value:-8})');
    await f.until(`${ceiling} !== ${JSON.stringify(y)}`, "ceiling line reacts");
    await f.click('#fxEditor button[data-param="auto"]');
    await f.until(`(${preview}) !== ${JSON.stringify(autoShape)} && !(${pathOf(".env .cv2")})`, "release preview changes for manual");
    const inject = async (...calls) => f.eval(`(() => { ${calls.join("; ")} })()`);
    await inject(meter("limiter", 8, 48000), meter("limiter", 3, 49600), meter("limiter", 0, 51200));
    await f.until(`(${pathOf(".fxhistory .hgr")}) && ${readout} === "GR 0.0 dB"`, "actual reduction and recovery");
    ok(await f.eval(`(${pathOf(".fxhistory .hin")}) && (${pathOf(".fxhistory .hout")})`), "actual input and output paths");
    await f.until(`!(${pathOf(".fxhistory .hgr")}) && ${readout} === "GR —"`, "cleared after 250 ms without data");
    await f.eval('breadmix.mock.ops.insert_set({strip:"master",id:0,slot:5,type:"compressor"})');
    const oldSeq = await f.eval(`breadmix.mock.received.filter(m=>m.op==="insert.watch").at(-1).seq`);
    await open(5); await waitWatch(5);
    await f.until(`!!(${preview})`, "compressor timing path");
    const timing = await f.eval(preview);
    await f.eval('breadmix.mock.ops.insert_param({strip:"master",id:0,slot:5,param:3,value:150})');
    await f.until(`(${preview}) !== ${JSON.stringify(timing)}`, "compressor attack reshapes timing preview");
    const dot = `document.querySelector("#fxEditor circle.working-point")`;
    await inject(meter("compressor", 99, 52800, { seq: oldSeq }), meter("compressor", 99, 52800, { slot: 1 }));
    ok(await f.eval(`!${dot} && ${readout} === "GR —"`), "wrong selection not rendered");
    await inject(meter("compressor", 6.25, 48000), meter("compressor", 4.25, 49600, { input_db:-3, output_db:-13, detector_db:-2 }));
    await f.until(`${dot} && ${readout} === "GR 4.3 dB" && (${pathOf(".fxhistory .hgr")})`, "live point and native GR, not peak difference");
    const cx = await f.eval(`${dot}.getAttribute("cx")`);
    await inject(meter("compressor", 3, 96000, { stream: 13, input_db:-22, output_db:-24 }));
    await f.until(`${dot}?.getAttribute("cx") !== ${JSON.stringify(cx)} && ${readout} === "GR 3.0 dB" && !(${pathOf(".fxhistory .hgr")})`, "stream resets history");
    await inject(meter("compressor", 0, 97600, { active:false }));
    await f.until(`!${dot} && ${readout} === "GR —"`, "inactive clears");
    await inject(meter("compressor", 5, 99200));
    await f.until(`!!${dot}`, "point returns");
    await f.click("#fxEditor .fxpow");
    await f.until(`!${dot} && ${readout} === "Bypassed" && breadmix.mock.received.at(-1)?.op === "insert.watch" && breadmix.mock.received.at(-1)?.strip === null`, "bypass clears and unsubscribes");
    await f.click("#fxEditor .fxpow");
    await f.until(`breadmix.mock.received.at(-1)?.slot === 5 && breadmix.mock.received.at(-1)?.op === "insert.watch"`, "enable subscribes again");
    await inject(meter("compressor", 7, 100800));
    await f.until(`!!${dot}`, "point before disconnect");
    await f.eval("(breadmix.mock.down = true, breadmix.mock.drop())");
    await f.until(`!${dot} && document.querySelector("#fxEditor").inert`, "connection loss clears");
    const droppedSeq = await f.eval(`breadmix.mock.received.filter(m=>m.op==="insert.watch").at(-1).seq`);
    await f.eval("breadmix.mock.down = false");
    await f.until(`breadmix.mock.received.some(m=>m.op==="insert.watch"&&m.slot===5&&m.seq>${droppedSeq})`, "reconnect renews the watch");
  });
  await step("empty session: no tracks, stopped engine", async () => {
    await load("tracks=0&session=0&engine=0", 1366, 768);
    await f.eval("new Promise(requestAnimationFrame)");
    await f.shot(join(shots, "empty.png"));
    ok(await f.eval(`!document.getElementById("empty").hidden`), "the hint");
  });
  await step("the console is free of errors and warnings", async () => is(f.console.filter((m) => m.level !== "info" && m.level !== "debug"), [], "console"));
} finally { await f.stop(); site.close(); }
console.log(`${passed} passed, ${failed} failed`);
process.exit(failed ? 1 : 0);
