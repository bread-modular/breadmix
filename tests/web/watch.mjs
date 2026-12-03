// A browser that looks on while a long take is recorded: the page of a running daemon in
// headless Firefox, on the arrangement view with every automation lane unfolded, from before
// the take until its waveforms are complete.  Started by tests/test_integration_long.c (which
// records faster than real time); not a test by itself.
//
//   node tests/web/watch.mjs <url of the daemon> <file for the report>
//
// The report: a first line as soon as the page looks, then what was seen, then "done".  A line
// that begins with FAIL is a failure of the long test.
import { appendFile, writeFile } from "node:fs/promises";
import { Firefox } from "./bidi.mjs";

const [url, report] = process.argv.slice(2);
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const say = (text) => appendFile(report, `${text}\n`);
const q = (v, p) => v.slice().sort((a, b) => a - b)[Math.min(v.length - 1, Math.floor(v.length * p))] ?? 0;

const f = await Firefox.start({ bin: process.env.FIREFOX || "firefox" });
try {
  await f.viewport(1600, 900);
  await f.open(`${url}/?test=1`);
  await f.until("window.breadmix?.client.link === 'synced' && breadmix.store.state !== null", "the page to connect", 20000);
  await f.until("!document.getElementById('viewArrange').disabled", "a take, or a recording", 600000);       // LIVE has no arrangement
  await f.click("#viewArrange");
  await f.eval("(breadmix.arrange.allLanes(true), 1)");
  await writeFile(report, `     ${f.info.browserName} ${f.info.browserVersion}, 1600 x 900, arrangement view, every automation lane unfolded\n`);

  // Sixty animation frames: the time between them, and whether the page still hears the daemon.
  const look = () => f.eval(`new Promise((done) => {
    const gaps = []; let last = 0, n = 0;
    const go = (now) => { if (last) gaps.push(now - last); last = now; if (++n > 60) { const t = breadmix.arrange.store.layout?.takes?.[0]; done({ gaps, link: breadmix.client.link, state: breadmix.store.transport.state, frames: t?.tracks?.[0]?.frames ?? 0, peaks: t ? t.tracks.every((x) => x.peaks === "ready") : false, auto: t?.auto ?? "", lanes: t?.lanes?.length ?? 0, length: breadmix.store.transport.length }); } else requestAnimationFrame(go); };
    requestAnimationFrame(go);
  })`);
  const during = [], after = [];
  let seen = false, lost = 0, grew = 0, last = null;
  for (const end = Date.now() + 3600 * 1000; Date.now() < end;) {
    const s = await look();
    last = s;
    if (s.link !== "synced") lost++;
    if (s.state === "recording") { seen = true; during.push(...s.gaps); grew = Math.max(grew, s.frames); }
    else if (seen) { after.push(...s.gaps); if (s.peaks && s.auto === "ready") break; }
    await f.eval("(breadmix.arrange.fit?.(), 1)").catch(() => {});
    await sleep(seen ? 1500 : 200);
  }
  if (!seen) await say("FAIL  the page never saw the take being recorded");
  if (!last?.peaks || last?.auto !== "ready") await say(`FAIL  the take's waveforms and automation were not complete in the page: ${JSON.stringify({ ...last, gaps: undefined })}`);
  const fps = (g) => (g.length ? 1000 * g.length / g.reduce((a, b) => a + b, 0) : 0);
  await say(`     while it was recorded (faster than real time: the page is sent the whole mixer state many times a second in place of single moves): ${during.length} frames looked at, ${fps(during).toFixed(1)} a second, gap median ${q(during, 0.5).toFixed(1)} ms, 99 % under ${q(during, 0.99).toFixed(1)} ms, longest ${Math.max(0, ...during).toFixed(0)} ms; the waveform had grown to ${(grew / 48000 / 3600).toFixed(2)} h when last seen live; connection not in step ${lost} time(s)`);
  await say(`     after the stop, until every waveform was complete: ${after.length} frames, ${fps(after).toFixed(1)} a second, longest gap ${Math.max(0, ...after).toFixed(0)} ms`);
  // the finished take: the whole of it in sight, then scrolling
  await f.eval("(breadmix.arrange.fit(), 1)");
  await f.until("!breadmix.arrange.store.busy && !breadmix.arrange.dirty && !breadmix.arrange.store.loading", "the tiles", 120000);
  const r = await f.eval(`new Promise((done) => {
    const a = breadmix.arrange, w = a.win, gaps = [], total = a.total(); let last = 0, i = 0;
    const go = (now) => { if (last) gaps.push(now - last); last = now; if (++i > 240) { done({ gaps, rows: a.rows.length, lanes: a.rows.reduce((n, x) => n + x.lanes.length, 0), span: total }); return; }
      w.t0 += w.span * 0.004 * (i % 120 < 60 ? 1 : -1); w.limit(total); a.moved(); requestAnimationFrame(go); };
    requestAnimationFrame(go);
  })`);
  await say(`     the finished take (${(r.span / 48000 / 3600).toFixed(2)} h, ${r.rows} strips, ${r.lanes} automation lanes) scrolled: ${fps(r.gaps).toFixed(1)} frames a second, 95 % of the gaps under ${q(r.gaps, 0.95).toFixed(1)} ms, longest ${Math.max(...r.gaps).toFixed(0)} ms`);
  if (fps(r.gaps) < 30) await say(`FAIL  ${fps(r.gaps).toFixed(1)} frames a second on the finished take`);
  const bad = f.console.filter((m) => m.level !== "info" && m.level !== "debug");
  if (bad.length) await say(`FAIL  the console: ${JSON.stringify(bad).slice(0, 600)}`);
} catch (e) {
  await say(`FAIL  ${e.message.split("\n")[0]}`);
} finally {
  await say("done");
  await f.stop();
}
