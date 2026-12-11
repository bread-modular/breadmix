// TEST AID, not part of the product: a pretend daemon that lives in the page.
//
// Open the page as  /?mock=1  (options: &tracks=8 &buses=2 &groups=0 &session=0 &engine=0).  It speaks
// docs/PROTOCOL.md through objects that behave like a WebSocket, so everything above the
// socket is the real page.  No sound card, no MIDI port and no file is touched.
//
// Nothing here may be imported by the rest of the page except through main.js's mock switch.

import { PROTO, PARAMS, encodeMeters, isTakeKey, keyTarget, paramKey, peakToLevel, stateValues } from "./protocol.js";
import { DEFAULT_LIMITS, Taper, clamp } from "./levels.js";
import { mockFetch } from "./mock_arrange.js";
import { groupOf, isGroup, isMix } from "./group_model.js";

const ROOT = "/home/user/BreadMix";
const DEFAULT_BUSES = 2;                    // BM_DEFAULT_BUSES: a closed session leaves these
const CARDS = [
  { id: "mock:Scarlett18i20:0", name: "Scarlett 18i20 USB", in: 18, out: 20, rates: [44100, 48000, 88200, 96000], default: true, busy: false },
  { id: "mock:UMC1820:0", name: "UMC1820", in: 18, out: 20, rates: [44100, 48000, 96000], default: false, busy: false },
  { id: "mock:PCH:0", name: "HDA Intel PCH: ALC287 Analog", in: 2, out: 2, rates: [44100, 48000, 96000, 192000], default: false, busy: true },
];
const PORTS = [{ id: "mock:nanoKONTROL2:0", name: "nanoKONTROL2" }, { id: "mock:LaunchControl:0", name: "Launch Control XL" }];
// The folders of the pretend disk, besides those of the sessions (and their parents).
const FOLDERS = ["/home/user/Music/Stems", "/home/user/Documents", "/home/user/.cache", "/mnt/takes", "/tmp"];
// The effects of the insert slots (hello.fx), modelled on the 32bit Master's.
const SLOPES = "12 dB/oct,24 dB/oct,48 dB/oct";
const P = (id, label, unit, kind, min, max, def, step = 0, options = "") => ({ id, label, unit, kind, options, min, max, def, step });
const band = (b, name, ratio, att, rel) => [
  P(`${b}_on`, `${name} band`, "", "bool", 0, 1, 1, 1), P(`${b}_thr`, "Threshold", "dB", "lin", -60, 0, -24, 0.5),
  P(`${b}_ratio`, "Ratio", ":1", "log", 1, 20, ratio), P(`${b}_att`, "Attack", "ms", "log", 0.1, 200, att),
  P(`${b}_rel`, "Release", "ms", "log", 5, 2000, rel), P(`${b}_gain`, "Gain", "dB", "lin", -24, 12, 0, 0.1),
];
export const FX = [
  { type: "filter", label: "Filter", params: [
    P("lc_on", "Low cut", "", "bool", 0, 1, 1, 1), P("lc_f", "Low cut frequency", "Hz", "log", 10, 20000, 30), P("lc_q", "Low cut resonance", "Q", "log", 0.5, 6, 0.7071),
    P("lc_slope", "Low cut slope", "", "enum", 0, 2, 1, 1, SLOPES),
    P("hc_on", "High cut", "", "bool", 0, 1, 0, 1), P("hc_f", "High cut frequency", "Hz", "log", 10, 20000, 16000), P("hc_q", "High cut resonance", "Q", "log", 0.5, 6, 0.7071),
    P("hc_slope", "High cut slope", "", "enum", 0, 2, 0, 1, SLOPES),
  ] },
  { type: "glue", label: "Glue compressor", sidechain: true, params: [
    P("thr", "Threshold", "dB", "lin", -40, 0, -10, 0.1), P("ratio", "Ratio", "", "enum", 0, 2, 0, 1, "2,4,10"),
    P("att", "Attack (ms)", "", "enum", 0, 6, 5, 1, ".01,.1,.3,1,3,10,30"), P("rel", "Release (s)", "", "enum", 0, 6, 6, 1, ".1,.2,.4,.6,.8,1.2,A"),
    P("makeup", "Make-up", "dB", "lin", 0, 20, 0, 0.1), P("range", "Range (max reduction)", "dB", "lin", 1, 40, 40, 0.5),
    P("wet", "Dry / wet", "%", "lin", 0, 100, 100, 1), P("sc_hp", "SC high pass (20 = off)", "Hz", "log", 20, 500, 20), P("clip", "Soft clip", "", "bool", 0, 1, 0, 1),
  ] },
  { type: "limiter", label: "Limiter", params: [
    P("gain", "Gain", "dB", "lin", 0, 24, 0, 0.1), P("ceil", "Ceiling", "dB", "lin", -24, 0, -1, 0.1), P("rel", "Release", "ms", "log", 1, 1000, 100),
    P("auto", "Auto release", "", "bool", 0, 1, 1, 1), P("la", "Look-ahead", "ms", "lin", 0, 5, 1.5, 0.1),
  ] },
  // as src/fx/compressor.c has it: a standard compressor, fully wet; less mix = parallel compression
  { type: "compressor", label: "Compressor", sidechain: true, params: [
    P("threshold", "Threshold", "dB", "lin", -60, 0, -18, 0.1), P("ratio", "Ratio", ":1", "log", 1, 20, 4), P("knee", "Knee", "dB", "lin", 0, 24, 6, 0.5),
    P("attack", "Attack", "ms", "log", 0.1, 200, 10), P("release", "Release", "ms", "log", 5, 2000, 100),
    P("makeup", "Make-up", "dB", "lin", 0, 36, 0, 0.1), P("mix", "Mix", "%", "lin", 0, 100, 100, 1),
  ] },
  { type: "multiband", label: "Multiband", sidechain: true, params: [
    P("f1", "Low / mid split", "Hz", "log", 40, 800, 120), P("f2", "Mid / high split", "Hz", "log", 1000, 10000, 2500),
    P("detector", "Detector", "", "enum", 0, 1, 0, 1, "Peak,RMS"), P("knee", "Soft knee", "", "bool", 0, 1, 1, 1),
    P("amount", "Amount", "%", "lin", 0, 100, 100, 1), P("out", "Output", "dB", "lin", -24, 12, 0, 0.1),
    P("solo", "Solo band", "", "enum", 0, 3, 0, 1, "Off,Low,Mid,High"),
    ...band("lo", "Low", 3, 1, 120), ...band("mid", "Mid", 1.5, 3, 100), ...band("hi", "High", 1, 5, 80),
    P("sc_gain", "Sidechain gain", "dB", "lin", -24, 24, 0, 0.5),
  ] },
  { type: "delayverb", label: "DelayVerb", params: [
    P("delay", "Delay", "ms", "lin", 0, 88199 / 44.1, 0), P("feedback", "Feedback", "%", "lin", 0, 100, 0),
    P("decay", "Hall decay", "s", "log", 0.3, 20, 3), P("mix", "Delay ↔ Reverb", "%", "lin", 0, 100, 0),
  ] },
  { type: "resonator", label: "Resonator", params: [
    P("delay", "Delay", "ms", "lin", 0, 2204 / 44.1, 0), P("feedback", "Feedback", "%", "lin", 0, 100, 0),
  ] },
  { type: "contour", label: "Contour EQ", params: [
    ...Array.from({ length: 5 }, (_, i) => {
      const p = (name, ...args) => P(`b${i+1}_${name}`, `Band ${i+1} ${name}`, ...args);
      return [p("type", "", "enum", 0, 7, 0, 1, "Empty,Bell,Low shelf,High shelf,High pass,Low pass,Band pass,Notch"),
        p("on", "", "bool", 0, 1, 1, 1), p("freq", "Hz", "log", 20, 20000, 1000), p("gain", "dB", "lin", -30, 30, 0, 0.1),
        p("q", "Q", "log", 0.25, 12, 1), p("curve", "", "enum", 0, 2, 0, 1, "Classic,Broad,Tight")];
    }).flat(), P("listen", "Listen", "", "enum", 0, 10, 0, 1, "Full EQ,Solo 1,Solo 2,Solo 3,Solo 4,Solo 5,Focus 1,Focus 2,Focus 3,Focus 4,Focus 5"),
  ] },
];
const fxNew = (type, instance) => { const d = FX.find((x) => x.type === type); return d && { type, instance, bypass: false, params: d.params.map((p) => p.def) }; };
const noInserts = () => Array.from({ length: 4 }, () => null);

const NAMES = ["Kick", "Snare top", "Snare btm", "Hat", "Tom 1", "Tom 2", "Overheads", "Room", "Bass DI", "Bass amp", "Gtr L", "Gtr R", "Keys", "Lead vox", "Vox 2", "Talkback"];

class Fail extends Error { constructor(code, msg) { super(msg); this.code = code; } }
const copy = (x) => JSON.parse(JSON.stringify(x));
// "/a/./b/../c/" -> "/a/c", by the text alone (as the daemon does)
const normalise = (p) => "/" + p.split("/").reduce((a, s) => (s === ".." ? a.slice(0, -1) : s && s !== "." ? [...a, s] : a), []).join("/");
const parentOf = (p) => (p === "/" ? null : p.slice(0, p.lastIndexOf("/")) || "/");

export class MockServer {
  insertInstance = 0;
  takeInstance = 0;
  editTake = 0;

  constructor({ tracks = 8, buses = 2, groups = 0, session = true, engine = true } = {}) {
    this.clients = new Set();
    this.nextClient = 1;
    this.down = false;                      // true: connections are refused
    this.autoMidi = true;                   // answer "learn" with an invented controller
    this.learnDelay = 900;
    this.received = [];                     // every message the page sent (the newest 2000)
    this.taper = new Taper(DEFAULT_LIMITS);
    this.nextId = 1;
    this.ccNext = 0;
    this.engineFrame = 0;
    this.load = 0.07;
    this.xruns = 0;
    this.dropped = 0;
    this.freeBytes = 214748364800;
    this.learn = null;
    this.t0 = performance.now();
    this.last = this.t0;
    this.root = ROOT;                       // the sessions folder (session.root)
    this.folders = new Set(FOLDERS);
    this.state = {
      op: "state", rev: 1,
      session: session ? { open: true, name: "Friday rehearsal", dir: `${ROOT}/Friday rehearsal`, root: ROOT } : { open: false, name: "", dir: "", root: ROOT },
      engine: {
        running: false, backend: "mock", sample_rate: 48000, bit_depth: 24, block_frames: 256,
        clock_master: session ? CARDS[0].id : "", active_clock_master: "", reconnect_pending: false,
        devices: session ? [
          { device: CARDS[0].id, name: CARDS[0].name, in_channels: 0, out_channels: 0, status: "stopped", role: "none", open_in: 0, open_out: 0, latency_in: 0, latency_out: 0 },
          { device: CARDS[1].id, name: CARDS[1].name, in_channels: 0, out_channels: 0, status: "stopped", role: "none", open_in: 0, open_out: 0, latency_in: 0, latency_out: 0 },
        ] : [],
        inputs: [], outputs: 0, outs: [],
      },
      tracks: [], buses: [], master: { gain: 0, mute: false, outputs: session ? [{ device: CARDS[0].id, left: 0, right: 1 }] : [], inserts: noInserts() },
    };
    this.state.master.inserts[0] = fxNew("glue", ++this.insertInstance);
    this.state.master.inserts[1] = fxNew("limiter", ++this.insertInstance);
    for (let i = 0; i < buses; i++) this.#addBus();
    for (let i = 0; i < tracks; i++) {
      const stereo = i % 16 === 6;
      const t = this.#addTrack(`${NAMES[i % 16]}${i >= 16 ? " " + (1 + (i >> 4)) : ""}`, stereo ? 2 : 1, { device: CARDS[(i >> 4) % 2].id, channel: i % 16 });
      t.gain = [-3.5, -6, -8, -12, -5, -5, -9, -14][i % 8];
      t.pan = [0, 0, 0, 0.3, -0.4, 0.4, 0, 0][i % 8];
      if (t.sends[1]) t.sends[1].level = [-18, -12, -60, -60, -15, -15, -60, -9][i % 8];
      t.arm = i % 8 !== 7;
    }
    if (tracks) this.state.tracks[0].inserts[0] = fxNew("filter", ++this.insertInstance);
    this.mappings = tracks ? [{ port: PORTS[0].id, channel: 0, cc: 0, t: "track", id: this.state.tracks[0].id, p: "gain" },
      { port: "", channel: 0, cc: 7, t: "master", p: "gain" }] : [];
    if (this.mappings.length) this.ccNext = 1;
    // groups=n: the drums, then the next four tracks, and so on
    for (let i = 0; i < groups && this.state.buses.length < DEFAULT_LIMITS.buses; i++) {
      const g = this.#addGroup(i ? "" : "Drums");
      for (const t of this.state.tracks.slice(4 * i, 4 * i + 4)) t.group_id = g.id;
    }
    this.#historyFlags();
    this.takes = session ? [
      { take: 1, start_ms: Date.now() - 26 * 3600e3, length: 48000 * 754, sample_rate: 48000, tracks: 7, recording: false, recovered: false },
      { take: 2, start_ms: Date.now() - 25 * 3600e3, length: 48000 * (11 * 3600 + 1834), sample_rate: 48000, tracks: 8, recording: false, recovered: true },
      { take: 3, start_ms: Date.now() - 3 * 3600e3, length: 44100 * 61, sample_rate: 44100, tracks: 2, recording: false, recovered: false },
    ] : [];
    this.tr = { state: "stopped", frame: 0, take: 0, length: 0, recording_take: 0, automation: true, loop: false, loop_start: 0, loop_end: 0 };
    this.muted = new Map();                 // key -> target: automation lanes that are not heard
    this.looping = false;                   // the play that runs goes round the loop
    this.edits = new Map();                 // take -> Map(key -> value): changes to its mix
    this.sessions = [
      { name: "Friday rehearsal", dir: `${ROOT}/Friday rehearsal`, mtime_ms: Date.now() - 3 * 3600e3 },
      { name: "Album sketches", dir: `${ROOT}/Album sketches`, mtime_ms: Date.now() - 9 * 86400e3 },
      { name: "Live at the bakery", dir: `${ROOT}/Live at the bakery`, mtime_ms: Date.now() - 41 * 86400e3 },
    ];
    this.engineEnabled = engine;
    if (engine) this.#engineStart();
    this.meterTimer = setInterval(() => this.#tick(), 1000 / 30);
    this.statusTimer = setInterval(() => this.#broadcast(this.#status()), 1000);
  }

  destroy() { clearInterval(this.meterTimer); clearInterval(this.statusTimer); clearTimeout(this.learnTimer); this.drop(); }

  // ---- the socket side: what `new WebSocket(...)` would return

  socket() {
    const server = this, sock = {
      readyState: 0, binaryType: "blob", onopen: null, onmessage: null, onclose: null, onerror: null, id: 0,
      send(text) { if (this.readyState === 1) setTimeout(() => server.#receive(sock, text), 1); },
      close() { if (this.readyState < 2) { this.readyState = 3; server.clients.delete(sock); setTimeout(() => sock.onclose?.({ code: 1000 }), 0); } },
    };
    setTimeout(() => {
      if (this.down || this.clients.size >= 8) { sock.readyState = 3; sock.onerror?.({}); sock.onclose?.({ code: 1006 }); return; }
      sock.readyState = 1;
      sock.id = this.nextClient++;
      this.clients.add(sock);
      sock.onopen?.({});
      this.#send(sock, {
        op: "hello", proto: PROTO, version: "mock", client: sock.id, limits: { ...DEFAULT_LIMITS }, sessions_root: this.root, fx: copy(FX), insert_meter: 1,
      });
      this.#sendAll(sock);
    }, 20);
    return sock;
  }

  // What fetch() would give for the arrangement routes (PROTOCOL.md 9).
  fetch(path) { return new Promise((r) => setTimeout(() => r(mockFetch(this, path)), 3)); }

  // What was deleted inside a take (take.cut): { cuts: [{ from, to, tracks }], applied }
  #cuts(n) {
    if (this.tr.state === "recording") throw new Fail("state", "not while recording");
    const t = this.takes.find((x) => x.take === n);
    if (!t) throw new Fail("not_found", `there is no take ${n}`);
    return t.edits ??= { cuts: [], applied: 0 };
  }
  #edited() { this.arrangeRev = (this.arrangeRev ?? 0) + 1; this.#broadcast({ op: "arrange", rev: this.arrangeRev }); }

  // Test hook: every connection breaks.
  drop() { for (const c of [...this.clients]) c.close(); }

  #send(sock, m) { const text = JSON.stringify(m); setTimeout(() => { if (sock.readyState === 1) sock.onmessage?.({ data: text }); }, 1); }
  #broadcast(m, except) { for (const c of this.clients) if (c !== except) this.#send(c, m); }
  // Tests supply measured-data fixtures explicitly. The mock never invents insert GR from strip levels.
  insertMeter(sample) {
    for (const sock of this.clients) if (sock.insertWatch) this.#send(sock, { op: "insert.meter", ...sock.insertWatch, ...sample });
  }
  #sendAll(sock) {
    this.#send(sock, this.state);
    this.#send(sock, this.#transport());
    this.#send(sock, this.#takeMix());
    this.#send(sock, this.#midi());
    this.#send(sock, { op: "devices", audio: CARDS, midi: PORTS });
    this.#send(sock, this.#status());
  }

  #receive(sock, text) {
    let m = null;
    try { m = JSON.parse(text); } catch { /* below */ }
    this.received.push(m);
    if (this.received.length > 2000) this.received.splice(0, 1000);
    const fail = (code, msg) => this.#send(sock, { op: "error", seq: m?.seq ?? null, code, msg });
    if (!m || typeof m.op !== "string") return fail("bad_request", "not a JSON object with an op");
    const f = this.ops[m.op];
    if (!f) return fail("unknown_op", `unknown op "${m.op}"`);
    try {
      const domain = /^(track\.|bus\.|group[_.]|midi\.unmap$|engine\.set$|param$|insert_)/.test(m.op) ? "mixer"
        : /^(take\.param|take\.reset)$/.test(m.op) && this.tr.take ? `mix:${this.tr.take}`
        : m.op === "take.cut" ? `cut:${m.take}` : null;
      if (domain && m.gesture !== undefined && (typeof m.gesture !== "string" || !m.gesture.length))
        throw new Fail("bad_request", '"gesture" must be a nonempty string');
      const before = domain && this.#historyView(domain);
      const extra = f.call(this, m, sock) || {};
      if (domain) this.#recordEdit(domain, before, m.gesture ? `${sock.id}:${m.gesture}` : null);
      if (m.seq !== undefined) this.#send(sock, { op: "ack", seq: m.seq, ...extra });
    } catch (e) {
      if (!(e instanceof Fail)) throw e;
      fail(e.code, e.message);
    }
  }

  #journal = [];
  #cursor = 0;

  #sessionSnapshot() {
    const { tracks, buses, master, engine } = this.state;
    // Sources, running state and opened streams are not edits.
    const { running, inputs, outputs, outs, active_clock_master, reconnect_pending, devices, ...rest } = engine;
    const settings = { ...rest, devices: (devices ?? []).map(({ device, name, in_channels, out_channels }) => ({ device, name, in_channels, out_channels })) };
    return copy({ tracks: tracks.map(({ source, ...t }) => t), buses, master, settings, mappings: this.mappings });
  }

  #historyView(domain) {
    if (domain === "mixer") return this.#sessionSnapshot();
    const [kind, id] = domain.split(":");
    if (kind === "mix") return [...(this.edits.get(Number(id)) ?? [])].sort(([a], [b]) => a.localeCompare(b));
    const edits = this.takes.find((t) => t.take === Number(id))?.edits;
    return copy(edits?.cuts.slice(0, edits.applied) ?? []);
  }

  #historyFlags() {
    const canUndo = this.#cursor > 0, canRedo = this.#cursor < this.#journal.length;
    if (this.state.canUndo === canUndo && this.state.canRedo === canRedo) return;
    Object.assign(this.state, { canUndo, canRedo });
    this.#broadcast({ op: "session_history", canUndo, canRedo });
  }

  #recordEdit(domain, before, gesture = null) {
    const after = this.#historyView(domain);
    const equal = (a, b) => JSON.stringify(a) === JSON.stringify(b);
    if (equal(before, after)) return;
    let entry = this.#journal[this.#cursor - 1];
    if (!gesture || entry?.gesture !== gesture || this.#cursor !== this.#journal.length) {
      entry = { gesture, changes: new Map() };
      this.#journal.splice(this.#cursor, Infinity, entry);
      if (this.#journal.length > 500) this.#journal.shift();
    }
    const initial = entry.changes.get(domain)?.before ?? before;
    if (equal(initial, after)) entry.changes.delete(domain);
    else entry.changes.set(domain, { before: initial, after });
    if (!entry.changes.size) this.#journal.pop();
    this.#cursor = this.#journal.length;
    this.#historyFlags();
  }

  #sessionStep(redo, take) {
    this.#stopped();
    const entry = this.#journal[redo ? this.#cursor : this.#cursor - 1];
    if (!entry || (take !== undefined && !entry.changes.has(`cut:${take}`)))
      throw new Fail("not_found", `nothing to ${redo ? "redo" : "undo"}`);
    let state = false, cuts = false, mix = false;
    // Restoring audio settings can fail; do it before any take mutations.
    const domains = [...entry.changes.keys()].sort((a, b) => Number(b === "mixer") - Number(a === "mixer"));
    for (const domain of domains) {
      const change = entry.changes.get(domain), next = copy(redo ? change.after : change.before);
      if (domain === "mixer") {
        const { settings, mappings, ...mixer } = next;
        const curDevs = (this.state.engine.devices ?? []).map(({ device, name, in_channels, out_channels }) => ({ device, name, in_channels, out_channels }));
        const curSet = { sample_rate: this.state.engine.sample_rate, bit_depth: this.state.engine.bit_depth, block_frames: this.state.engine.block_frames, clock_master: this.state.engine.clock_master, devices: curDevs };
        const restart = this.state.engine.running && JSON.stringify(settings) !== JSON.stringify(curSet);
        const old = this.state.engine;
        this.state.engine = {
          ...old,
          ...settings,
          devices: (settings.devices ?? []).map((d) => ({ ...d, status: "stopped", role: "none", open_in: 0, open_out: 0, latency_in: 0, latency_out: 0 })),
        };
        try { if (restart) this.#engineStart(); else if (old.running) this.state.engine.devices = old.devices; }
        catch (err) { this.state.engine = old; throw err; }
        this.#refreshInsertInstances(mixer, this.state);
        Object.assign(this.state, mixer);
        this.mappings = mappings;
        state = true;
      } else {
        const [kind, id] = domain.split(":"), n = Number(id);
        if (kind === "mix") {
          this.edits.set(n, new Map(next));
          mix ||= n === this.tr.take;
        } else {
          const t = this.takes.find(x => x.take === n);
          t.edits = { cuts: next, applied: next.length };
          cuts = true;
        }
      }
    }
    this.#cursor += redo ? 1 : -1;
    entry.gesture = null;
    this.#historyFlags();
    if (state) {
      this.#transport();        // recompute sources without changing the selected take
      this.#changed();
      this.#broadcast(this.#midi());
    }
    if (cuts) this.#edited();
    if (mix || (state && this.tr.take)) this.#broadcast(this.#takeMix());
  }

  cutRedoCount(take) {
    return this.#journal.slice(this.#cursor).filter(entry => entry.changes.has(`cut:${take}`)).length;
  }

  #forgetTakeHistory(take) {
    const keep = entry => !entry.changes.has(`mix:${take}`) && !entry.changes.has(`cut:${take}`);
    this.#cursor = this.#journal.slice(0, this.#cursor).filter(keep).length;
    this.#journal = this.#journal.filter(keep);
    this.#historyFlags();
  }

  #clearSessionHistory() { this.#journal = []; this.#cursor = 0; this.#historyFlags(); }

  // ---- messages

  // A play loops when it is (now) before the loop's end.
  #loopFrom() { this.looping = this.tr.loop && this.tr.frame < Math.min(this.tr.loop_end, this.tr.length); }

  #takeInstance() {
    const take = this.tr.state === "recording" ? 0 : this.tr.take;
    if (take !== this.editTake) { this.editTake = take; ++this.takeInstance; }
    return take ? this.takeInstance : 0;
  }

  #transport() {
    for (const t of this.state.tracks) t.source = this.tr.take && this.tr.state !== "recording" ? "take" : "live";
    return { op: "transport", ...this.tr, take_instance: this.#takeInstance(), frame: Math.floor(this.tr.frame), sample_rate: this.state.engine.sample_rate, muted_lanes: [...this.muted.values()] };
  }
  // The mix of the selected take: an invented recording (#recorded) and the edits.
  #takeMix() {
    const edits = this.#edits(), keys = new Set([...edits.keys(), ...(this.tr.take ? stateValues(this.state).keys() : [])].filter(isTakeKey));
    const values = [...keys].map((k) => this.#takeValue(k, edits)).filter((x) => x.v !== null);
    this.sentTake = new Map(values.map((x) => [paramKey(x), x.v]));
    return { op: "take_mix", take: this.tr.take, values };
  }
  #edits() { const n = this.tr.take; if (!this.edits.has(n)) this.edits.set(n, new Map()); return this.edits.get(n); }
  #takeValue(key, edits = this.#edits()) { const edited = edits.has(key); return { ...keyTarget(key), v: edited ? edits.get(key) : this.#recorded(key), edited }; }
  // The first four faders ride slowly, the fourth track's mute toggles; every other fader of a
  // strip stood at 0 dB.  Pans and sends were not recorded: they are the live mixer's.
  #recorded(key) {
    const m = keyTarget(key), i = m.t === "track" ? this.state.tracks.findIndex((t) => t.id === m.id) : -1, s = this.tr.frame / this.state.engine.sample_rate;
    if (!this.tr.take || (m.t === "track" && i < 0)) return null;
    if (m.p === "gain") return i >= 0 && i < 4 ? Math.round(100 * (-14 + 12 * Math.sin(s * (0.8 + 0.3 * i) + i))) / 100 : 0;
    if (m.p === "mute") return i === 3 ? Math.floor(s / 3) % 2 : 0;
    return m.p === "solo" ? 0 : null;
  }
  #replay() {
    for (const [key, old] of this.sentTake) {
      const x = this.#takeValue(key);
      if (x.edited || x.v === old) continue;
      this.sentTake.set(key, x.v);
      this.#broadcast({ op: "take_param", ...x });
    }
  }
  #midi() { return { op: "midi", learn: this.learn, mappings: this.mappings }; }
  #changed() { this.state.rev++; this.#broadcast(copy(this.state)); }
  // As breadmixd answers the insert ops: the ack first, then the state to every page, the sender too.
  #changedAfterAck() { setTimeout(() => this.#changed(), 0); }
  // Every folder of the pretend disk: those above, the sessions and the sessions folder, with their parents.
  #allFolders() {
    const all = new Set(["/"]);
    for (let f of [...this.folders, this.root, ...this.sessions.map((s) => s.dir)]) for (; f && !all.has(f); f = parentOf(f)) all.add(f);
    return all;
  }
  #isFolder(p) { return this.#allFolders().has(p); }
  #notice(level, msg) { this.#broadcast({ op: "notice", level, msg }); }

  #status() {
    const e = this.state.engine, armed = this.state.tracks.filter((t) => t.arm).reduce((n, t) => n + t.channels, 0);
    const rate = armed * e.sample_rate * (e.bit_depth / 8), rec = this.tr.state === "recording";
    return {
      op: "status",
      engine: { running: e.running, backend: e.backend, realtime: false, sample_rate: e.sample_rate, block_frames: e.block_frames, frames: Math.floor(this.engineFrame), xruns: this.xruns, load: e.running ? this.load : 0, load_peak: e.running ? this.load * 2.6 : 0 },
      devices: e.inputs.map((d, i) => ({ id: d.device, present: true, drift_ppm: i ? -14.2 : 0, resyncs: 0, buffer: i ? 310 : 0 })),
      rec: { active: rec, frames: rec ? Math.floor(this.tr.frame) : 0, bytes: rec ? Math.floor(this.tr.frame * armed * (e.bit_depth / 8)) : 0, dropped_blocks: this.dropped ? 1 : 0, dropped_frames: this.dropped, ring_fill: rec ? 0.02 : 0, ring_fill_peak: rec ? 0.11 : 0, error: null, armed_channels: armed },
      disk: { known: true, free_bytes: this.freeBytes, seconds_left: this.state.session.open && rate ? this.freeBytes / rate : null },
      play: { underruns: 0, ring_fill: this.tr.state === "playing" ? 0.5 : 0 },
      queues: { commands_dropped: 0, events_dropped: 0, automation_dropped: 0 },
    };
  }

  // ---- the clock, the meters, the replayed automation

  #tick() {
    const now = performance.now(), dt = (now - this.last) / 1000, e = this.state.engine, t = (now - this.t0) / 1000;
    const sig = `${this.state.session.dir} ${this.takes.length} ${this.tr.recording_take} ${this.state.tracks.length}`;
    if (sig !== this.arrangeSig) { this.arrangeSig = sig; this.arrangeRev = (this.arrangeRev ?? 0) + 1; this.#broadcast({ op: "arrange", rev: this.arrangeRev }); }
    this.last = now;
    if (!e.running) return;
    this.engineFrame += dt * e.sample_rate;
    this.load = 0.07 + 0.01 * Math.sin(t / 3);
    if (this.tr.state !== "stopped") this.tr.frame += dt * e.sample_rate;
    const end = Math.min(this.tr.loop_end, this.tr.length);
    if (this.tr.state === "playing" && this.looping && end > this.tr.loop_start && this.tr.frame >= end) this.tr.frame = this.tr.loop_start + ((this.tr.frame - end) % (end - this.tr.loop_start));
    if (this.tr.state === "playing") {
      if (this.tr.frame >= this.tr.length) { this.#stop(); return; }
      if (this.tr.automation) this.#replay();
    }
    if (this.tr.state === "recording") this.freeBytes -= dt * e.sample_rate * 3 * this.state.tracks.filter((x) => x.arm).length;
    const { tracks, buses, master } = this.state, gain = (db) => (db <= -60 ? 0 : Math.pow(10, db / 20));
    const levels = new Int16Array(4 * tracks.length + 2 * buses.length + 2), busSum = new Map(buses.map((b) => [b.id, 0]));
    const heard = tracks.map((x) => this.#heard(x)), solo = heard.some((x) => x.solo);
    let sum = 0, k = 0;
    heard.forEach((s, i) => {
      const beat = 0.5 + 0.5 * Math.abs(Math.sin(t * (1.1 + (i % 7) * 0.37) + i)) ** 6, hit = Math.random() < 0.004 ? 1.6 : 1;
      const dead = s.source === "live" ? !s.input.device : this.tr.state !== "playing";
      const amp = dead ? 0 : Math.min(1, beat * (0.25 + ((i * 7) % 10) / 14) * (0.8 + 0.2 * Math.random()) * hit);
      const on = !s.mute && (!solo || s.solo), out = on ? amp * gain(s.gain) : 0, th = ((s.pan + 1) * Math.PI) / 4;
      levels[k++] = peakToLevel(amp);
      levels[k++] = s.channels === 2 ? peakToLevel(amp * 0.85) : peakToLevel(0);
      levels[k++] = peakToLevel(out * Math.cos(th));
      levels[k++] = peakToLevel(out * Math.sin(th));
      // the main output: into its group, or the master
      const g = groupOf(s);
      const dest = buses.find((b) => b.id === g);
      if (s.to_master && busSum.has(g) && (isGroup(dest) || isMix(dest))) busSum.set(g, busSum.get(g) + out * out);
      else if (s.to_master) sum += out * out;
      for (const d of s.sends) if (busSum.has(d.bus)) busSum.set(d.bus, busSum.get(d.bus) + ((on ? amp : 0) * (d.pre ? 1 : gain(s.gain)) * gain(d.level)) ** 2);
    });
    buses.forEach((b) => {
      const out = b.mute || (buses.some((x) => x.solo) && !b.solo) ? 0 : Math.sqrt(busSum.get(b.id)) * gain(b.gain);
      if (b.outputs.some((o) => !o.device)) sum += out * out;   // without the master among its outputs it is not in it
      levels[k++] = peakToLevel(out * 0.7);
      levels[k++] = peakToLevel(b.channels === 1 ? 0 : out * 0.66);   // a mono bus has one level
    });
    const m = master.mute ? 0 : Math.sqrt(sum) * gain(master.gain) * 0.6;
    levels[k++] = peakToLevel(m);
    levels[k++] = peakToLevel(m * 0.93);
    const frame = encodeMeters({
      state: this.tr.state, rev: this.state.rev, nTracks: tracks.length, nBuses: buses.length,
      engineFrame: Math.floor(this.engineFrame), frame: this.tr.state === "stopped" ? 0 : Math.floor(this.tr.frame), levels,
    });
    for (const c of this.clients) if (c.readyState === 1) c.onmessage?.({ data: frame.slice(0) });
  }

  // The strip as it sounds.  While a take plays with its automation that is the take's mix.  The
  // strip itself stays the user's.
  #heard(x) {
    if (this.tr.state !== "playing" || !this.tr.automation) return x;
    const of = (p) => { const key = `track:${x.id}:${p}`; return this.muted.has(key) ? x[p] : this.#takeValue(key).v; };
    return { ...x, gain: of("gain"), pan: of("pan") ?? x.pan, mute: !!of("mute"), solo: !!of("solo") };
  }

  // Sets a value the way the daemon does; also the test hook for "a controller moved".
  change(target, v, src = "midi", from = null) {
    const strip = target.t === "master" ? this.state.master : this.state[target.t === "track" ? "tracks" : "buses"].find((x) => x.id === target.id);
    if (!strip) throw new Fail("not_found", `no ${target.t} with id ${target.id}`);
    const asked = Number(v), p = target.p;
    let put, now;
    if (p === "send" || p === "send_pre") {
      if (target.t !== "track") throw new Fail("invalid", `a ${target.t} has no ${p}`);
      const to = this.state.buses.find((b) => b.id === target.bus);
      if (isGroup(to) || isMix(to)) throw new Fail("invalid", `nothing sends to a ${isMix(to) ? "mix bus" : "group"}`);
      const d = strip.sends.find((x) => x.bus === target.bus);
      if (!d) throw new Fail("not_found", `no bus with id ${target.bus}`);
      now = p === "send" ? d.level : Number(d.pre);
      put = (x) => { if (p === "send") d.level = x; else d.pre = !!x; };
    } else {
      if (!PARAMS[target.t].includes(p)) throw new Fail("invalid", `a ${target.t} has no ${p}`);
      if (p === "source") throw new Fail("invalid", "the source follows the selected take (take.select)");
      now = Number(strip[p]);
      put = (x) => { strip[p] = p === "trim" || p === "gain" || p === "pan" ? x : !!x; };
    }
    const val = p === "trim" ? clamp(asked, -24, 24) : p === "gain" || p === "send" ? clamp(asked, -60, 12) : p === "pan" ? clamp(asked, -1, 1) : asked ? 1 : 0;
    if (val === now) return;
    const before = src === "midi" ? this.#sessionSnapshot() : null;
    put(val);
    if (before) this.#recordEdit("mixer", before);
    this.#broadcast({ op: "param", ...keyTarget(paramKey(target)), v: val, src }, val === asked ? from : null);
  }

  // Test hook: a controller message arrives.
  controller(port, channel, cc, value) {
    if (this.learn) {
      const before = this.#sessionSnapshot();
      const key = paramKey(this.learn);
      this.mappings = this.mappings.filter((x) => paramKey(x) !== key && !(x.cc === cc && x.channel === channel && (x.port === port || x.port === "")));
      this.mappings.push({ port, channel, cc, ...this.learn });
      if (before) this.#recordEdit("mixer", before);
      this.learn = null;
      this.#broadcast(this.#midi());
      return;
    }
    const m = this.mappings.find((x) => x.cc === cc && x.channel === channel && (x.port === port || x.port === ""));
    if (!m) return;
    if (!this.tr.automation && !this.tr.take && this.tr.state === "stopped") return;       // AUTOMATION off in LIVE: controllers do nothing
    const v = m.p === "gain" || m.p === "send" ? this.taper.toDb(value / 127) : m.p === "pan" ? clamp((value - 64) / 63, -1, 1) : value >= 64 ? 1 : 0;
    this.change(keyTarget(paramKey(m)), v, "midi");
  }

  // ---- model

  // A track sends to every send bus; its main output feeds its group or mix bus (`group_id`) or the master.
  #sendsOf() { return this.state.buses.filter((b) => !isGroup(b) && !isMix(b)).map((b) => ({ bus: b.id, level: -60, pre: false })); }
  #addTrack(name, channels, input) {
    const t = {
      id: this.nextId++, name: name || `Track ${this.state.tracks.length + 1}`, channels, input: input || { device: "", channel: 0 },
      trim: 0, gain: 0, pan: 0, mute: false, solo: false, arm: true, to_master: true, source: "live", group_id: 0, sends: this.#sendsOf(), inserts: noInserts(),
    };
    this.state.tracks.push(t);
    return t;
  }
  #addBus(name) {
    const b = { id: this.nextId++, name: name || `Bus ${this.state.buses.length + 1}`, role: "return", channels: 2, outputs: [{ device: "", left: 0, right: 0 }], gain: 0, pan: 0, mute: false, solo: false, inserts: noInserts() };
    this.state.buses.push(b);
    for (const t of this.state.tracks) t.sends.push({ bus: b.id, level: -60, pre: false });
    return b;
  }
  // A group (group_model.js, PROTOCOL.md 5.2.1) is a bus with the role "group" that nothing sends
  // to; it shares the buses' limit, ids and meter levels.  Its tracks name it in `group_id`.
  #addGroup(name) {
    const n = this.state.buses.filter(isGroup).length + 1, b = this.#addBus(name || `Group ${n}`);
    b.role = "group";
    for (const t of this.state.tracks) t.sends = t.sends.filter((d) => d.bus !== b.id);
    return b;
  }
  #groupFor(id) {
    const g = this.state.buses.find((b) => b.id === id);
    if (!g) throw new Fail("not_found", `no group with id ${id}`);
    if (!isGroup(g)) throw new Fail("invalid", `bus ${id} is not a group`);
    return g;
  }
  // One output of a bus or the master (PROTOCOL.md 5.2.2): null or device "" = the master, else a
  // direct out with "left" and "right", or "channel" (that output and the next).
  #outputRef(o) {
    if (o === null) return { device: "", left: 0, right: 0 };
    if (typeof o !== "object" || Array.isArray(o) || typeof o.device !== "string") throw new Fail("bad_request", "an output must be an object or null");
    const chan = (v, key) => {
      if (v === undefined) throw new Fail("bad_request", `"${key}" is missing`);
      if (!Number.isInteger(v)) throw new Fail(typeof v === "number" && Number.isFinite(v) && Math.floor(v) !== v ? "bad_request" : typeof v === "number" ? "invalid" : "bad_request", `"${key}" must be a whole number`);
      if (v < 0 || v >= 0xFFFF) throw new Fail("invalid", `"${key}" is out of range`);
      return v;
    };
    let left = 0, right = 0;
    if (o.left !== undefined || o.right !== undefined) { left = chan(o.left, "left"); right = chan(o.right, "right"); }
    else if (o.device || o.channel !== undefined) { left = chan(o.channel, "channel"); right = left + 1; }
    return o.device ? { device: o.device, left, right } : { device: "", left: 0, right: 0 };
  }
  // "outputs" (or the one "output"): undefined when the message has neither.
  #outputList(m, max, master) {
    if (m.outputs === undefined && m.output === undefined) return undefined;
    if (m.outputs !== undefined && !Array.isArray(m.outputs)) throw new Fail("bad_request", "\"outputs\" must be an array");
    const raw = m.outputs ?? [m.output];
    if (raw.length > max) throw new Fail("full", `no more than ${max} outputs`);
    const list = raw.map((o) => this.#outputRef(o)), masters = list.filter((o) => !o.device).length;
    if (master && masters) throw new Fail("invalid", "an output of the master needs a \"device\"");
    if (masters > 1) throw new Fail("invalid", "the master is among the outputs more than once");
    return list;
  }
  // bus.set and group_set (PROTOCOL.md 5.2): any of the name, the width, the role and where it plays, at least one.
  #busSet(b, m) {
    if (m.name === undefined && m.channels === undefined && m.output === undefined && m.outputs === undefined && m.role === undefined) throw new Fail("bad_request", "\"name\" is missing");
    if (m.name !== undefined && typeof m.name !== "string") throw new Fail("bad_request", "\"name\" must be a string");
    if (m.name === "") throw new Fail("invalid", "a name must not be empty");
    if (m.channels !== undefined && m.channels !== 1 && m.channels !== 2) throw new Fail(Number.isInteger(m.channels) ? "invalid" : "bad_request", "\"channels\" must be 1 or 2");
    let role;
    if (m.role !== undefined) {
      if (typeof m.role !== "string") throw new Fail("bad_request", "\"role\" must be a string");
      role = m.role === "send" ? "return" : m.role;
      if (role !== "return" && role !== "mix") throw new Fail("invalid", "\"role\" is \"return\" (a send bus) or \"mix\"");
    }
    const outputs = this.#outputList(m, DEFAULT_LIMITS.outputs, false);
    if (role && isGroup(b)) throw new Fail("invalid", "a group has no role to change");
    if (m.name !== undefined) b.name = m.name.slice(0, 47);
    if (m.channels !== undefined) b.channels = m.channels;
    if (outputs) b.outputs = outputs;
    if (role && role !== b.role) {
      b.role = role;
      // nothing sends to a mix bus (the mappings of those sends go too); a send bus starts with
      // every send off, and the tracks that went to it go to the master
      for (const t of this.state.tracks) {
        t.sends = t.sends.filter((d) => d.bus !== b.id);
        if (role === "return" && t.group_id === b.id) t.group_id = 0;
      }
      if (role === "return") {
        const order = this.#sendsOf().map((d) => d.bus);
        for (const t of this.state.tracks) { t.sends.push({ bus: b.id, level: -60, pre: false }); t.sends.sort((x, y) => order.indexOf(x.bus) - order.indexOf(y.bus)); }
      } else {
        const n = this.mappings.length;
        this.mappings = this.mappings.filter((x) => !((x.p === "send" || x.p === "send_pre") && x.bus === b.id));
        if (this.mappings.length !== n) this.#broadcast(this.#midi());
      }
    }
    this.#changed();
  }
  // "tracks" of the group ops: an array of the ids of tracks that are there (as breadmixd checks it)
  #trackList(m, optional) {
    if (m.tracks === undefined && optional) return [];
    if (!Array.isArray(m.tracks) || m.tracks.some((id) => !Number.isInteger(id))) throw new Fail("bad_request", "\"tracks\" must be an array of track ids");
    if (m.tracks.length > DEFAULT_LIMITS.tracks) throw new Fail("invalid", `"tracks" names more than ${DEFAULT_LIMITS.tracks} tracks`);
    for (const id of m.tracks) if (!this.state.tracks.some((t) => t.id === id)) throw new Fail("not_found", "one of the tracks is not there");
    return m.tracks;
  }
  #forget(t, id) {
    const n = this.mappings.length;
    this.mappings = this.mappings.filter((m) => !((m.t === t && m.id === id) || (t === "bus" && m.bus === id)));
    if (this.mappings.length !== n) this.#broadcast(this.#midi());
  }
  #find(list, id, what) {
    const i = this.state[list].findIndex((x) => x.id === id);
    if (i < 0) throw new Fail("not_found", `no ${what} with id ${id}`);
    return i;
  }
  #noRec() { if (this.tr.state === "recording") throw new Fail("state", "not while recording"); }
  #stopped() { if (this.tr.state !== "stopped") throw new Fail("state", "the transport is not stopped"); }

  #engineStart() {
    const e = this.state.engine;
    const cfg = e.devices ?? [];
    if (!cfg.length) {
      e.running = true;
      e.active_clock_master = "";
      e.reconnect_pending = false;
      e.inputs = [];
      e.outputs = 0;
      e.outs = [];
      this.engineFrame = 0;
      return;
    }
    const status = cfg.map((x) => {
      const d = CARDS.find((c) => c.id === x.device);
      if (!d) return "offline";
      if (d.busy) return "busy";
      if (!d.rates.includes(e.sample_rate)) return "rate_mismatch";
      return "active";
    });
    const prefIdx = Math.max(0, cfg.findIndex((x) => x.device === e.clock_master));
    let masterIdx = status[prefIdx] === "active" ? prefIdx : status.findIndex((s) => s === "active");
    if (masterIdx < 0) {
      if (status.includes("busy")) throw new Fail("busy", "audio interface is in use by another program");
      if (status.some((s) => s !== "offline")) throw new Fail("unsupported", `audio interface cannot run at ${e.sample_rate} Hz`);
      // all offline -> software clock
      e.running = true;
      e.active_clock_master = "";
      e.reconnect_pending = false;
      e.devices = cfg.map((x) => ({ ...x, status: "offline", role: "none", open_in: 0, open_out: 0, latency_in: 0, latency_out: 0 }));
      e.inputs = [];
      e.outputs = 0;
      e.outs = [];
      this.engineFrame = 0;
      return;
    }
    const promoted = masterIdx !== prefIdx;
    const order = [masterIdx, ...cfg.map((_, i) => i).filter((i) => i !== masterIdx && status[i] === "active")];
    const inputs = [], outs = [];
    let totalOut = 0;
    const nextDevs = cfg.map((x, i) => {
      const card = CARDS.find((c) => c.id === x.device);
      const st = status[i];
      if (st !== "active") {
        return { ...x, name: card?.name || x.name || x.device, status: st, role: "none", open_in: 0, open_out: 0, latency_in: 0, latency_out: 0 };
      }
      const pos = order.indexOf(i);
      const role = pos === 0 ? (promoted ? "fallback_master" : "master") : "extra";
      const open_in = x.in_channels || card.in;
      const open_out = x.out_channels || card.out;
      const lat = pos ? 612 : e.block_frames;
      return { ...x, name: card.name, status: "active", role, open_in, open_out, latency_in: open_in ? lat : 0, latency_out: open_out ? lat : 0 };
    });
    for (const idx of order) {
      const d = nextDevs[idx];
      if (d.open_in > 0) inputs.push({ device: d.device, name: d.name, channels: d.open_in, latency: d.latency_in });
      if (d.open_out > 0) {
        outs.push({ device: d.device, name: d.name, channels: d.open_out, latency: d.latency_out });
        totalOut += d.open_out;
      }
    }
    e.running = true;
    e.active_clock_master = nextDevs[masterIdx].device;
    e.reconnect_pending = false;
    e.devices = nextDevs;
    e.inputs = inputs;
    e.outputs = totalOut;
    e.outs = outs;
    this.engineFrame = 0;
  }
  #engineStop() {
    const e = this.state.engine;
    e.running = false;
    e.active_clock_master = "";
    e.reconnect_pending = false;
    e.devices = (e.devices ?? []).map((x) => ({ ...x, status: "stopped", role: "none", open_in: 0, open_out: 0, latency_in: 0, latency_out: 0 }));
    e.inputs = [];
    e.outputs = 0;
    e.outs = [];
  }

  #stop() {
    const was = this.tr.state;
    if (was === "stopped") return;
    this.tr.state = "stopped";
    if (was === "recording") {
      const e = this.state.engine, length = Math.floor(this.tr.frame), take = this.tr.recording_take;
      this.takes.push({ take, start_ms: Date.now() - (length / e.sample_rate) * 1000, length, sample_rate: e.sample_rate, tracks: this.state.tracks.filter((t) => t.arm).length, recording: false, recovered: false });
      Object.assign(this.tr, { take, length, frame: 0, recording_take: 0 });
    }
    this.#broadcast(this.#transport());
    this.#broadcast(this.#takeMix());
    if (was === "recording") this.#broadcast({ op: "takes", takes: this.takes });
  }

  #checkInstance(expected, current, name, min = 0) {
    if (expected === undefined) return;
    if (!Number.isInteger(expected)) throw new Fail("bad_request", `"${name}" must be a whole number`);
    if (expected < min || expected > 0xffffffff) throw new Fail("invalid", `"${name}" is out of range`);
    if (expected !== current) throw new Fail("stale_target", name === "take_instance" ? "the selected take changed" : "the insert slot changed");
  }

  #refreshInsertInstances(mixer, previous) {
    const stamp = (strip, old) => strip.inserts?.forEach((x, i) => {
      if (x && (!old?.inserts?.[i] || x.instance !== old.inserts[i].instance)) x.instance = ++this.insertInstance;
    });
    stamp(mixer.master, previous?.master);
    for (const kind of ["tracks", "buses"]) for (const strip of mixer[kind])
      stamp(strip, previous?.[kind].find((s) => s.id === strip.id));
  }

  // The slot a message of the insert ops names: [strip, slot index].
  #slot(m) {
    let s;
    if (m.strip === "master") { if (m.id !== undefined && m.id !== 0) throw new Fail("not_found", "the master's id is 0"); s = this.state.master; }
    else if (m.strip === "track" || m.strip === "bus") s = this.state[m.strip === "track" ? "tracks" : "buses"].find((x) => x.id === m.id);
    else throw new Fail("invalid", `"strip" is track, bus or master`);
    if (!s) throw new Fail("not_found", `no ${m.strip} with id ${m.id}`);
    if (!Number.isInteger(m.slot) || m.slot < 0 || m.slot >= DEFAULT_LIMITS.inserts) throw new Fail("invalid", `there is no insert slot ${m.slot}`);
    s.inserts ??= noInserts();
    this.#checkInstance(m.instance, s.inserts[m.slot]?.instance ?? 0, "instance");
    return [s, m.slot];
  }
  #effect(m) {
    const [s, i] = this.#slot(m), x = s.inserts[i];
    if (!x) throw new Fail("invalid", `insert slot ${i} is empty`);
    return x;
  }

  ops = {
    "insert.watch": (m, sock) => {
      const { seq, strip, id, slot } = m;
      if (strip !== null) this.#slot(m);
      sock.insertWatch = strip === null ? null : { seq, strip, id: id ?? 0, slot };
    },
    "ping": (m, c) => { this.#send(c, { op: "pong", t: m.t }); },
    "insert_move": (m) => {
      const [s, from] = this.#slot(m), to = m.to;
      this.#stopped();
      if (!Number.isInteger(to) || !s.inserts[from] || !s.inserts[to]) throw new Fail("invalid", "expected occupied slots");
      this.#checkInstance(m.to_instance, s.inserts[to].instance, "to_instance");
      if (to === from) return;
      const moved = s.inserts[from];
      for (let dst = from, i = from; i !== to;) {
        i += Math.sign(to - from);
        if (s.inserts[i]) { s.inserts[dst] = { ...s.inserts[i], instance: ++this.insertInstance }; dst = i; }
      }
      s.inserts[to] = { ...moved, instance: ++this.insertInstance };
      this.#changedAfterAck();
    },
    "insert_set": (m) => {
      const [s, i] = this.#slot(m);
      if (typeof m.type !== "string") throw new Fail("bad_request", `"type" must be a string`);
      if (m.type && !FX.some((x) => x.type === m.type)) throw new Fail("invalid", `there is no effect "${m.type}"`);
      if (m.type === (s.inserts[i]?.type ?? "")) return;
      if (m.type) {
        while (s.inserts.length <= i) s.inserts.push(null);
        s.inserts[i] = fxNew(m.type, ++this.insertInstance);
      } else if (s.inserts[i]) {
        s.inserts[i] = null;
        while (s.inserts.length > 4 && !s.inserts.at(-1)) s.inserts.pop();
      }
      this.#changedAfterAck();
    },
    "insert_bypass": (m) => {
      const x = this.#effect(m);
      if (typeof m.bypass !== "boolean") throw new Fail("bad_request", `"bypass" must be true or false`);
      x.bypass = m.bypass;
      this.#changedAfterAck();
    },
    // A compressor on a bus or the master keyed by a track (by id; 0 = none); "track" missing = the
    // one it has.  A track's id is kept when the track goes, as breadmixd keeps it.
    "insert_sidechain": (m) => {
      const x = this.#effect(m);
      if (!FX.find((d) => d.type === x.type)?.sidechain) throw new Fail("invalid", `"${x.type}" has no side-chain input`);
      if (typeof m.on !== "boolean") throw new Fail("bad_request", `"on" must be true or false`);
      const track = m.track === undefined ? x.sidechain?.track ?? 0 : m.track;
      if (!Number.isInteger(track) || track < 0) throw new Fail("invalid", `"track" is a track's id, or 0 for none`);
      if (track && !this.state.tracks.some((t) => t.id === track) && track !== x.sidechain?.track) throw new Fail("not_found", `there is no track ${track}`);
      if (m.on || track) x.sidechain = { on: m.on, track };
      else delete x.sidechain;
      this.#changedAfterAck();
    },
    "insert_param": (m) => {
      const x = this.#effect(m), p = Number.isInteger(m.param) ? FX.find((d) => d.type === x.type).params[m.param] : null;
      if (!p) throw new Fail("invalid", `${x.type} has no parameter ${m.param}`);
      if (typeof m.value !== "number" || !Number.isFinite(m.value)) throw new Fail("bad_request", `"value" must be a number`);
      const v = clamp(m.value, p.min, p.max);
      x.params[m.param] = p.kind === "bool" || p.kind === "enum" ? Math.round(v) : v;
      this.#changedAfterAck();
    },
    "state.get": (m, c) => { this.#send(c, this.state); this.#send(c, this.#transport()); this.#send(c, this.#takeMix()); this.#send(c, this.#midi()); this.#send(c, this.#status()); },
    "param": (m, c) => {
      if (typeof m.v !== "number" && typeof m.v !== "boolean") throw new Fail("bad_request", "v must be a number");
      this.change(m, m.v, "ui", c);
    },

    "track.add": (m) => {
      this.#noRec();
      if (this.state.tracks.length >= DEFAULT_LIMITS.tracks) throw new Fail("full", "there are 64 tracks already");
      const t = this.#addTrack(m.name, m.channels || 1, m.input);
      this.#changed();
      return { id: t.id };
    },
    "track.remove": (m) => { this.#noRec(); this.state.tracks.splice(this.#find("tracks", m.id, "track"), 1); this.#changed(); this.#forget("track", m.id); },
    "track.set": (m) => {
      this.#noRec();
      const t = this.state.tracks[this.#find("tracks", m.id, "track")];
      for (const k of ["name", "channels", "input"]) if (m[k] !== undefined) t[k] = m[k];
      this.#changed();
    },
    "track.move": (m) => {
      this.#noRec();
      const [t] = this.state.tracks.splice(this.#find("tracks", m.id, "track"), 1);
      this.state.tracks.splice(m.index, 0, t);
      this.#changed();
    },
    "bus.add": (m) => {
      this.#noRec();
      if (this.state.buses.length >= DEFAULT_LIMITS.buses) throw new Fail("full", "there are 8 buses already");
      const b = this.#addBus(m.name);
      this.#changed();
      return { id: b.id };
    },
    "bus.remove": (m) => {
      this.#noRec();
      this.state.buses.splice(this.#find("buses", m.id, "bus"), 1);
      for (const t of this.state.tracks) { t.sends = t.sends.filter((s) => s.bus !== m.id); if (t.group_id === m.id) t.group_id = 0; }
      this.#changed();
      this.#forget("bus", m.id);
    },
    "bus.set": (m) => { this.#noRec(); this.#busSet(this.state.buses[this.#find("buses", m.id, "bus")], m); },
    // the master's outputs (PROTOCOL.md 5.2.2)
    "master.set": (m) => {
      this.#noRec();
      const outputs = this.#outputList(m, DEFAULT_LIMITS.outputs, true);
      if (!outputs) throw new Fail("bad_request", "\"outputs\" is missing");
      this.state.master.outputs = outputs;
      this.#changed();
    },
    // PROTOCOL.md 5.2.1; bus.set and bus.remove work on a group as well
    "group_create": (m) => {
      this.#noRec();
      const ids = this.#trackList(m, true);
      if (m.name !== undefined && typeof m.name !== "string") throw new Fail("bad_request", "\"name\" must be a string");
      if (this.state.buses.length >= DEFAULT_LIMITS.buses) throw new Fail("full", `no more groups or buses (${DEFAULT_LIMITS.buses} in all)`);
      const g = this.#addGroup(m.name?.slice(0, 47));
      for (const t of this.state.tracks) if (ids.includes(t.id)) t.group_id = g.id;
      this.#changed();
      return { id: g.id };
    },
    "group_assign": (m) => {
      this.#noRec();
      if (m.group_id === undefined) throw new Fail("bad_request", "\"group_id\" is missing");
      if (m.group_id !== null && !(Number.isInteger(m.group_id) && m.group_id >= 0)) throw new Fail("bad_request", "\"group_id\" must be an id");
      const g = m.group_id ?? 0;
      if (g && !isMix(this.state.buses.find((b) => b.id === g))) this.#groupFor(g);   // a group, or a mix bus
      const ids = this.#trackList(m, false);
      let moved = 0;
      for (const t of this.state.tracks) if (ids.includes(t.id) && t.group_id !== g) { t.group_id = g; moved++; }
      if (moved) this.#changed();
    },
    "group_set": (m) => { this.#noRec(); this.#busSet(this.#groupFor(m.id), m); },
    "group_remove": (m) => { this.#groupFor(m.id); this.ops["bus.remove"].call(this, m); },
    // spelt like the other ops as well
    "group.create": (m) => this.ops.group_create(m),
    "group.assign": (m) => this.ops.group_assign(m),
    "group.set": (m) => this.ops.group_set(m),
    "group.remove": (m) => this.ops.group_remove(m),

    "devices.get": (m, c) => { this.#send(c, { op: "devices", audio: CARDS, midi: PORTS }); },
    "engine.set": (m) => {
      this.#stopped();
      const e = this.state.engine, old = copy(e), was = e.running, want = was || this.engineEnabled;
      const hadDevices = (e.devices ?? []).length > 0;
      if (m.sample_rate !== undefined) e.sample_rate = m.sample_rate;
      if (m.bit_depth !== undefined) e.bit_depth = m.bit_depth;
      if (m.block_frames !== undefined) e.block_frames = m.block_frames;
      if (m.devices !== undefined) {
        if (!Array.isArray(m.devices)) throw new Fail("bad_request", "\"devices\" must be an array");
        if (m.devices.length > (DEFAULT_LIMITS.devices ?? 8)) throw new Fail("invalid", "too many devices");
        const seen = new Set();
        e.devices = m.devices.map((d) => {
          if (!d || typeof d.device !== "string" || !d.device) throw new Fail("invalid", "an audio device needs an id");
          if (seen.has(d.device)) throw new Fail("invalid", `duplicate audio device "${d.device}"`);
          seen.add(d.device);
          const card = CARDS.find((c) => c.id === d.device);
          return {
            device: d.device,
            name: d.name || card?.name || d.device,
            in_channels: d.in_channels ?? 0,
            out_channels: d.out_channels ?? 0,
            status: "stopped", role: "none", open_in: 0, open_out: 0, latency_in: 0, latency_out: 0,
          };
        });
        if (m.clock_master === undefined) {
          if (!e.devices.length) e.clock_master = "";
          else if (!e.clock_master || !e.devices.some((x) => x.device === e.clock_master)) e.clock_master = e.devices[0].device;
        }
      } else if (m.master !== undefined || m.extra !== undefined) {
        const nextMaster = m.master !== undefined ? m.master : (e.devices[0] ?? { device: "", in_channels: 0 });
        const nextExtra = m.extra !== undefined ? m.extra : e.devices.slice(1);
        if (!nextMaster.device && nextExtra.length) throw new Fail("invalid", "choose a clock master before adding extra devices");
        const list = nextMaster.device ? [nextMaster, ...nextExtra] : [];
        e.devices = list.map((d) => {
          const card = CARDS.find((c) => c.id === d.device);
          return { device: d.device, name: d.name || card?.name || d.device, in_channels: d.in_channels ?? 0, out_channels: d.out_channels ?? 0, status: "stopped", role: "none", open_in: 0, open_out: 0, latency_in: 0, latency_out: 0 };
        });
        e.clock_master = nextMaster.device || "";
      }
      if (m.clock_master !== undefined) {
        if (typeof m.clock_master !== "string") throw new Fail("bad_request", "\"clock_master\" must be a string");
        if (m.clock_master && !e.devices.some((x) => x.device === m.clock_master))
          throw new Fail("invalid", "\"clock_master\" must be one of the added devices");
        e.clock_master = m.clock_master;
      }
      if (want) {
        if (was) this.#engineStop();
        try { this.#engineStart(); } catch (err) { this.state.engine = old; throw err; }
      }
      if (!hadDevices && e.devices.length > 0 && !this.state.master.outputs.length) {
        const firstOut = e.outs[0] || e.devices.map((d) => CARDS.find((c) => c.id === d.device)).find((c) => c?.out > 0);
        if (firstOut) {
          const id = firstOut.device ?? firstOut.id, n = firstOut.channels ?? firstOut.out;
          this.state.master.outputs = [{ device: id, left: 0, right: n > 1 ? 1 : 0 }];
        }
      }
      this.#changed();
    },
    "engine.start": () => { if (this.state.engine.running) throw new Fail("state", "the engine is running"); this.engineEnabled = true; this.#engineStart(); this.#changed(); },
    "engine.stop": () => { this.engineEnabled = false; this.#stop(); this.#engineStop(); this.#changed(); },

    "transport.record": () => {
      this.#stopped();
      if (!this.state.engine.running) throw new Fail("state", "the engine is not running");
      if (!this.state.session.open) throw new Fail("state", "no session is open");
      if (!this.state.tracks.some((t) => t.arm)) throw new Fail("invalid", "no track is armed");
      Object.assign(this.tr, { state: "recording", frame: 0, recording_take: Math.max(0, ...this.takes.map((t) => t.take)) + 1 });
      this.#broadcast(this.#transport());
    },
    "transport.play": (m) => {
      if (this.tr.state === "recording") throw new Fail("state", "recording");
      if (!this.state.engine.running) throw new Fail("state", "the engine is not running");
      const t = this.takes.find((x) => x.take === this.tr.take);
      if (!t) throw new Fail("not_found", "no take is selected");
      if (t.sample_rate !== this.state.engine.sample_rate) throw new Fail("unsupported", `take ${t.take} was recorded at ${t.sample_rate} Hz`);
      if (m.from !== undefined) this.tr.frame = m.from;
      this.tr.state = "playing";
      this.#loopFrom();
      this.#broadcast(this.#transport());
    },
    "transport.stop": () => { this.#stop(); },
    "transport.seek": (m) => {
      if (this.tr.state === "recording") throw new Fail("state", "not while recording");
      if (!this.tr.take) throw new Fail("not_found", "no take is selected");
      this.tr.frame = clamp(m.frame, 0, this.tr.length);
      this.#loopFrom();
      this.#broadcast(this.#transport());
      this.#broadcast(this.#takeMix());
    },
    "transport.set": (m) => {
      const loop = m.loop ?? this.tr.loop, a = m.loop_start ?? this.tr.loop_start, b = m.loop_end ?? this.tr.loop_end;
      if (m.automation === undefined && m.loop === undefined && m.loop_start === undefined && m.loop_end === undefined) throw new Fail("bad_request", "give \"automation\" or the loop");
      if ((loop || m.loop_start !== undefined || m.loop_end !== undefined) && !(b - a >= this.state.engine.sample_rate / 100)) throw new Fail("invalid", "a loop ends after it starts and lasts at least 10 ms");
      if (m.automation !== undefined) this.tr.automation = !!m.automation;
      Object.assign(this.tr, { loop, loop_start: a, loop_end: b });
      this.#loopFrom();
      this.#broadcast(this.#transport());
    },
    "lane.mute": (m) => {
      const key = paramKey(m), x = keyTarget(key);
      if (!isTakeKey(key)) throw new Fail("invalid", `"${m.p}" has no automation lane`);
      if (!stateValues(this.state).has(key)) throw new Fail("not_found", `no ${m.t} with id ${m.id}`);
      if (m.v ? this.muted.has(key) : !this.muted.has(key)) return;
      if (m.v) this.muted.set(key, x); else this.muted.delete(key);
      this.#broadcast(this.#transport());
    },
    "lanes.unmute": () => { if (!this.muted.size) return; this.muted.clear(); this.#broadcast(this.#transport()); },
    "take.select": (m) => {
      this.#stopped();
      const t = this.takes.find((x) => x.take === m.take);
      if (!t && m.take) throw new Fail("not_found", `no take ${m.take}`);
      Object.assign(this.tr, { take: t?.take ?? 0, length: t?.length ?? 0, frame: 0 });
      this.#broadcast(this.#transport());
      this.#broadcast(this.#takeMix());
    },
    "take.param": (m, c) => {
      this.#checkInstance(m.take_instance, this.#takeInstance(), "take_instance", 1);
      this.#noRec();
      const key = paramKey(m), p = m.p;
      if (!this.tr.take) throw new Fail("not_found", "no take is selected");
      if (!stateValues(this.state).has(key)) throw new Fail("not_found", "no such control");
      if (!isTakeKey(key)) throw new Fail("invalid", `a take has no "${p}"`);
      const v = p === "gain" || p === "send" ? clamp(Number(m.v), -60, 12) : p === "pan" ? clamp(Number(m.v), -1, 1) : m.v ? 1 : 0;
      this.#edits().set(key, v);
      this.#broadcast({ op: "take_param", ...this.#takeValue(key) }, v === Number(m.v) ? c : null);
    },
    "take.reset": (m) => {
      this.#noRec();
      if (!m.t) { this.#edits().clear(); this.#broadcast(this.#takeMix()); return; }
      if (!this.#edits().delete(paramKey(m))) throw new Fail("not_found", "it is not changed");
      this.#broadcast({ op: "take_param", ...this.#takeValue(paramKey(m)) });
    },
    "take.export_midi": () => {},
    "take.rename": (m) => {
      this.#stopped();
      const t = this.takes.find((x) => x.take === m.take);
      if (!t) throw new Fail("not_found", `there is no take ${m.take}`);
      if (t.recording) throw new Fail("state", "stop the transport before renaming a finished take");
      if (typeof m.name !== "string") throw new Fail("bad_request", "give a name string");
      if (!m.name.trim() || /[\x00-\x1f\x7f]/.test(m.name) || new TextEncoder().encode(m.name).length > 47)
        throw new Fail("invalid", "give a nonblank, single-line name of at most 47 bytes");
      t.name = m.name;
      this.#broadcast({ op: "takes", takes: this.takes });
    },
    "take.delete": (m) => {
      this.#stopped();
      const i = this.takes.findIndex((x) => x.take === m.take);
      if (i < 0) throw new Fail("not_found", `there is no take ${m.take}`);
      this.takes.splice(i, 1);
      const t = this.takes[Math.min(i, this.takes.length - 1)];
      if (this.tr.take === m.take) Object.assign(this.tr, { take: t?.take ?? 0, length: t?.length ?? 0, frame: 0 });
      this.edits.delete(m.take);
      this.#forgetTakeHistory(m.take);
      this.#broadcast({ op: "takes", takes: this.takes });
      this.#broadcast(this.#transport());
      this.#broadcast(this.#takeMix());
    },
    "take.cut": (m) => {
      const t = this.takes.find((x) => x.take === m.take);
      const e = this.#cuts(m.take);
      if (t.recording || !Number.isSafeInteger(m.from) || !Number.isSafeInteger(m.to) || m.from < 0 || m.to <= m.from || m.to > t.length)
        throw new Fail("invalid", "give a range within a finished take");
      const tracks = this.#trackList(m, false);
      if (!tracks.length) throw new Fail("invalid", "select one or more tracks");
      e.cuts = [...e.cuts.slice(0, e.applied), { from: m.from, to: m.to, tracks }];
      e.applied++;
      this.#edited();
    },
    "take.undo": (m) => this.#sessionStep(false, m.take),
    "take.redo": (m) => this.#sessionStep(true, m.take),
    "takes.get": (m, c) => { this.#send(c, { op: "takes", takes: this.takes }); },

    "midi.learn": (m) => {
      const target = keyTarget(paramKey(m));
      if (!stateValues(this.state).has(paramKey(m))) throw new Fail("not_found", "no such control");
      if (m.p === "source" || m.p === "arm") throw new Fail("invalid", `${m.p} cannot be learned`);
      this.learn = target;
      this.#broadcast(this.#midi());
      clearTimeout(this.learnTimer);
      if (this.autoMidi) this.learnTimer = setTimeout(() => this.controller(PORTS[0].id, 0, this.ccNext++ % 120, 64), this.learnDelay);
    },
    "midi.learn.cancel": () => { clearTimeout(this.learnTimer); this.learn = null; this.#broadcast(this.#midi()); },
    "midi.unmap": (m) => {
      const n = this.mappings.length;
      this.mappings = this.mappings.filter((x) => paramKey(x) !== paramKey(m));
      if (this.mappings.length === n) throw new Fail("not_found", "no controller is mapped to it");
      this.#broadcast(this.#midi());
    },

    "session.list": (m, c) => { this.#send(c, { op: "sessions", root: this.root, sessions: this.sessions.filter((s) => parentOf(s.dir) === this.root).map(({ name, dir, mtime_ms }) => ({ name, dir, mtime_ms })) }); },
    "session.root": (m) => {
      if (typeof m.dir !== "string") throw new Fail("bad_request", "\"dir\" is missing");
      if (!m.dir.startsWith("/")) throw new Fail("invalid", "\"dir\" must be an absolute path");
      const dir = normalise(m.dir);
      if (!this.#isFolder(dir)) throw new Fail("not_found", "there is no such folder");
      this.root = dir;
      this.state.session.root = dir;
      this.#changed();
    },
    "dir.list": (m, c) => {
      if (m.path !== undefined && typeof m.path !== "string") throw new Fail("bad_request", "\"path\" must be a string");
      if (m.path !== undefined && !m.path.startsWith("/")) throw new Fail("invalid", "\"path\" must be an absolute path");
      const path = m.path === undefined ? this.root : normalise(m.path);
      if (!this.#isFolder(path)) throw new Fail("not_found", "there is no such folder");
      const sessions = new Set(this.sessions.map((s) => s.dir)), names = new Set();
      for (const f of this.#allFolders()) if (parentOf(f) === path && f !== "/") names.add(f.slice(path.length + (path === "/" ? 0 : 1)));
      const dirs = [...names].filter((n) => !n.startsWith(".")).sort((a, b) => a.toLowerCase().localeCompare(b.toLowerCase()))
        .map((name) => ({ name, session: sessions.has(path === "/" ? `/${name}` : `${path}/${name}`) }));
      setTimeout(() => this.#send(c, { op: "dirs", path, parent: parentOf(path), home: "/home/user", root: this.root, dirs, more: false }), 0);
    },
    "session.new": (m) => {
      this.#stopped();
      if (!m.name && !m.dir) throw new Fail("bad_request", "name or dir is needed");
      if (m.name?.includes("/") || (m.dir && !m.dir.startsWith("/"))) throw new Fail("invalid", "a name cannot contain a slash");
      const dir = m.dir ? normalise(m.dir) : `${this.root}/${m.name}`, name = dir.split("/").pop();
      if (this.sessions.some((s) => s.dir === dir)) throw new Fail("exists", `${dir} already holds something`);
      this.sessions.unshift({ name, dir, mtime_ms: Date.now() });
      this.#clearSessionHistory();
      this.state.session = { open: true, name, dir, root: this.root };
      if (m.sample_rate) this.state.engine.sample_rate = m.sample_rate;
      if (m.bit_depth) this.state.engine.bit_depth = m.bit_depth;
      this.takes = [];
      Object.assign(this.tr, { take: 0, length: 0, frame: 0, loop: false, loop_start: 0, loop_end: 0 });
      this.edits.clear();
      this.muted.clear();
      this.#changed();
      this.#broadcast({ op: "takes", takes: this.takes });
      this.#broadcast(this.#transport());
      this.#broadcast(this.#takeMix());
    },
    "session.open": (m) => {
      this.#stopped();
      const s = this.sessions.find((x) => x.dir === m.dir);
      if (!s) throw new Fail("not_found", `${m.dir} is not a session`);
      this.#clearSessionHistory();
      if (this.state.engine.running) this.#engineStop();
      this.state.session = { open: true, name: s.name, dir: s.dir, root: this.root };
      if (s.snapshot) {
        Object.assign(this.state, copy(s.snapshot.mixer));
        this.nextId = s.snapshot.nextId;
        this.mappings = copy(s.snapshot.mappings);
        Object.assign(this.state.engine, copy(s.snapshot.settings));
      } else {
        Object.assign(this.state.engine, {
          clock_master: CARDS[0].id,
          devices: [
            { device: CARDS[0].id, name: CARDS[0].name, in_channels: 0, out_channels: 0, status: "stopped", role: "none", open_in: 0, open_out: 0, latency_in: 0, latency_out: 0 },
            { device: CARDS[1].id, name: CARDS[1].name, in_channels: 0, out_channels: 0, status: "stopped", role: "none", open_in: 0, open_out: 0, latency_in: 0, latency_out: 0 },
          ],
        });
        this.state.master.outputs = [{ device: CARDS[0].id, left: 0, right: 1 }];
      }
      this.engineEnabled = true;
      try { this.#engineStart(); } catch (err) { this.#notice("error", `Audio engine not started: ${err.message}`); }
      this.#refreshInsertInstances(this.state);
      this.takes = s.snapshot ? copy(s.snapshot.takes)
        : [{ take: 1, start_ms: s.mtime_ms, length: 48000 * 333, sample_rate: 48000, tracks: 4, recording: false, recovered: true }];
      Object.assign(this.tr, { take: 0, length: 0, frame: 0, loop: false, loop_start: 0, loop_end: 0 });
      this.edits.clear();
      this.muted.clear();
      this.#changed();
      this.#broadcast(this.#midi());
      this.#broadcast(this.#transport());
      this.#broadcast(this.#takeMix());
      this.#broadcast({ op: "takes", takes: this.takes });
      if (!s.snapshot) this.#notice("warning", "Take 1 was cut short by a crash and has been repaired");
    },
    "session.save": () => { if (!this.state.session.open) throw new Fail("state", "no session is open"); },
    "session.undo": () => this.#sessionStep(false),
    "session.redo": () => this.#sessionStep(true),
    "session.clone": (m) => {
      this.#stopped();
      if (!this.state.session.open) throw new Fail("state", "no session is open");
      if (typeof m.name !== "string" || ("include_takes" in m && typeof m.include_takes !== "boolean"))
        throw new Fail("bad_request", "a name and an optional true/false include_takes are needed");
      const name = m.name;
      if (!name.trim() || name === "." || name === ".." || name.includes("/") ||
          new TextEncoder().encode(name).length > 200 || [...name].some((c) => c.charCodeAt(0) < 32))
        throw new Fail("invalid", "this cannot be the name of a session");
      const dir = normalise(`${this.root}/${name}`);
      if (this.sessions.some((s) => s.dir === dir)) throw new Fail("exists", "there is something at that place already");
      const { settings, mappings, ...mixer } = this.#sessionSnapshot();
      const snapshot = { mixer, settings, mappings, nextId: this.nextId,
        takes: m.include_takes ? copy(this.takes) : [] };
      this.sessions.unshift({ name, dir, mtime_ms: Date.now(), snapshot });
      if (m.include_takes) setTimeout(() => this.#notice("info", `Session cloned: ${name}`), 0);
    },
    "session.close": () => {
      this.#stopped();
      this.#clearSessionHistory();
      const want = this.state.engine.running || this.engineEnabled;
      if (this.state.engine.running) this.#engineStop();
      this.state.session = { open: false, name: "", dir: "", root: this.root };
      this.state.engine.clock_master = "";
      this.state.engine.devices = [];
      if (want) this.#engineStart();
      // The session's strips and bindings go with it: the default mixer, as the daemon's.
      Object.assign(this.state, { tracks: [], buses: [], master: { gain: 0, mute: false, outputs: [], inserts: noInserts() } });
      this.nextId = 1;
      for (let i = 0; i < DEFAULT_BUSES; i++) this.#addBus();
      this.mappings = [];
      this.learn = null;
      this.takes = [];
      Object.assign(this.tr, { take: 0, length: 0, frame: 0, loop: false, loop_start: 0, loop_end: 0 });
      this.edits.clear();
      this.muted.clear();
      this.#changed();
      this.#broadcast(this.#midi());
      this.#broadcast({ op: "takes", takes: [] });
      this.#broadcast(this.#transport());
      this.#broadcast(this.#takeMix());
    },
  };
}
