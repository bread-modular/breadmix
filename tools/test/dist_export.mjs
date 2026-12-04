// tools/test/dist_export.mjs PORT SESSION_DIR OUT_MP3 - used by
// tools/test/dist_check.sh on the packaged daemon (dummy backend, two
// inputs): a new session, two tracks, a take of about a second, exported as
// MP3 (master, 320 kbit/s) and downloaded.  The file must be MPEG-1 layer III
// whose LAME tag (frames, encoder delay, padding) gives exactly the take's
// frames; with ffmpeg on the PATH the decoded length is compared as well.
// Node 22 or later (its WebSocket and fetch).
import { writeFileSync } from 'node:fs';
import { spawnSync } from 'node:child_process';

const [port, sessDir, outFile] = process.argv.slice(2);
const base = `http://127.0.0.1:${port}`;
const fail = (msg) => { console.error(`dist_export: FAILED: ${msg}`); process.exit(1); };
setTimeout(() => fail('took more than 60 s'), 60000).unref();

const ws = new WebSocket(`ws://127.0.0.1:${port}/ws`, { headers: { Origin: base } });
let seq = 0;
const waiting = new Map();
const listeners = new Set();
ws.onmessage = (ev) => {
  if (typeof ev.data !== 'string') return;
  const m = JSON.parse(ev.data);
  if ((m.op === 'ack' || m.op === 'error') && waiting.has(m.seq)) {
    waiting.get(m.seq)(m);
    waiting.delete(m.seq);
  }
  for (const l of [...listeners]) l(m);
};
const send = (o) => new Promise((resolve, reject) => {
  const s = ++seq;
  waiting.set(s, (m) => (m.op === 'ack' ? resolve(m) : reject(new Error(`${o.op}: ${JSON.stringify(m)}`))));
  ws.send(JSON.stringify({ ...o, seq: s }));
});
// the first message for which pick() gives something
const next = (pick) => new Promise((resolve) => {
  const l = (m) => { const r = pick(m); if (r) { listeners.delete(l); resolve(r); } };
  listeners.add(l);
});
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

try {
  await new Promise((resolve, reject) => { ws.onopen = resolve; ws.onerror = () => reject(new Error('no WebSocket')); });
  await send({ op: 'session.new', dir: sessDir });
  for (const ch of [0, 1]) {
    await send({ op: 'track.add', name: `in${ch + 1}`, channels: 1, input: { device: 'dummy:0', channel: ch } });
  }
  await send({ op: 'transport.record' });
  await sleep(1000);
  const takes = next((m) => m.op === 'takes' && m.takes.length && !m.takes.at(-1).recording && m.takes.at(-1));
  await send({ op: 'transport.stop' });
  const take = await takes;

  const list = await (await fetch(`${base}/api/exports`)).json();
  if (!list.formats?.mp3?.available || list.formats.mp3.encoder !== 'LAME 3.100') {
    fail(`formats.mp3 is ${JSON.stringify(list.formats?.mp3)}`);
  }
  const ack = await send({ op: 'export.start', take: take.take, what: 'master', format: 'mp3', kbps: 320 });
  const ex = await next((m) => m.op === 'exports' &&
    m.exports.find((e) => e.id === ack.id && ['done', 'failed', 'cancelled'].includes(e.state)));
  if (ex.state !== 'done') fail(`the export ended ${ex.state}: ${ex.code} ${ex.error}`);
  const file = ex.files[0];
  const r = await fetch(base + file.url);
  const mp3 = Buffer.from(await r.arrayBuffer());
  writeFileSync(outFile, mp3);
  if (r.status !== 200 || r.headers.get('content-type') !== 'audio/mpeg') {
    fail(`the download: ${r.status} ${r.headers.get('content-type')}`);
  }
  if (mp3.length !== file.bytes) fail(`downloaded ${mp3.length} bytes, the export says ${file.bytes}`);

  // The first frame: MPEG-1 layer III, the take's rate, carrying the Info tag.
  let at = 0;
  if (mp3.toString('latin1', 0, 3) === 'ID3') {
    at = 10 + ((mp3[6] << 21) | (mp3[7] << 14) | (mp3[8] << 7) | mp3[9]);
  }
  const h = mp3.readUInt32BE(at);
  if ((h >>> 21) !== 0x7ff || ((h >>> 19) & 3) !== 3 || ((h >>> 17) & 3) !== 1) {
    fail(`no MPEG-1 layer III frame header: ${h.toString(16)}`);
  }
  const rate = [44100, 48000, 32000][(h >>> 10) & 3];
  if (rate !== take.sample_rate) fail(`the MP3 is at ${rate} Hz, the take at ${take.sample_rate}`);
  const first = mp3.subarray(at, at + 200);
  let tag = first.indexOf('Info');
  if (tag < 0) tag = first.indexOf('Xing');
  if (tag < 0) fail('no Info tag in the first frame');
  tag += at;
  const flags = mp3.readUInt32BE(tag + 4);
  if (!(flags & 1)) fail('the Info tag has no frame count');
  const frames = mp3.readUInt32BE(tag + 8);
  // after the flags: frames, bytes, a 100-byte TOC, quality, each when flagged
  const lame = tag + 8 + (flags & 1 ? 4 : 0) + (flags & 2 ? 4 : 0) + (flags & 4 ? 100 : 0) + (flags & 8 ? 4 : 0);
  if (mp3.toString('latin1', lame, lame + 9) !== 'LAME3.100') {
    fail(`no LAME3.100 tag after the Info tag: '${mp3.toString('latin1', lame, lame + 9)}'`);
  }
  const d = mp3.subarray(lame + 21, lame + 24);
  const delay = (d[0] << 4) | (d[1] >> 4);
  const padding = ((d[1] & 15) << 8) | d[2];
  const length = frames * 1152 - delay - padding;
  if (length !== take.length) {
    fail(`the LAME tag gives ${length} frames (${frames} x 1152 - ${delay} - ${padding}), the take has ${take.length}`);
  }
  let decoded = 'not decoded: no ffmpeg';
  const ff = spawnSync('ffmpeg', ['-v', 'error', '-i', outFile, '-f', 's16le', '-ac', '2', '-'],
    { maxBuffer: 1 << 30 });
  if (!ff.error) {
    if (ff.status !== 0) fail(`ffmpeg cannot decode it: ${ff.stderr}`);
    const n = ff.stdout.length / 4;
    if (n !== take.length) fail(`ffmpeg decodes ${n} frames, the take has ${take.length}`);
    decoded = `ffmpeg decodes ${n} frames`;
  }
  console.log(`dist_export: take ${take.take} of ${take.length} frames at ${take.sample_rate} Hz -> ` +
    `${file.name}, ${mp3.length} bytes, LAME tag ${frames} x 1152 - ${delay} - ${padding} = ${length}; ${decoded}`);
  ws.close();
  process.exit(0);
} catch (e) {
  fail(e.message);
}
