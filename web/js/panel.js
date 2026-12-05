// The side panel: session and takes, audio devices and engine, MIDI, status and log.

import { fmtBytes, fmtLeft, fmtRate, fmtTime } from "./levels.js";
import { keyTarget, paramKey } from "./protocol.js";
import { pickFolder } from "./folders.js";
import { $, btn, dialog, el, fillSelect, icon, select, setText, setTitle, toast } from "./ui.js";

const RATES = [44100, 48000, 88200, 96000, 176400, 192000];
const BLOCKS = [32, 64, 128, 256, 512, 1024, 2048, 4096];
const when = (ms) => new Date(ms).toLocaleString([], { dateStyle: "medium", timeStyle: "short" });

export class Panel {
  constructor(app) {
    this.app = app;
    this.draft = null;                           // audio settings being edited, or null
    this.asked = false;
    for (const t of document.querySelectorAll(".tab")) t.onclick = () => this.show(t.dataset.tab);
    $("sessBtn").onclick = () => this.#showPath(!this.pathShown);
    $("scrim").onclick = () => this.open(false);
    $("menu").onclick = () => this.open(!this.isOpen);
    $("sNew").onclick = () => this.#newSession();
    $("sOpen").onclick = () => this.#openSession();
    $("sUndo").onclick = () => this.stepSession(false);
    $("sRedo").onclick = () => this.stepSession(true);
    $("sClone").onclick = () => this.#cloneSession();
    $("sClose").onclick = () => app.run("session.close", {}, "Close session");
    $("sRoot").onclick = () => this.#chooseRoot();
    $("engToggle").onclick = () => {
      const on = app.store.state?.engine.running;
      app.run(on ? "engine.stop" : "engine.start", {}, on ? "Stop engine" : "Start engine");
    };
    $("aApply").onclick = () => this.#apply();
    $("aRevert").onclick = () => { this.draft = null; this.audio(); };
    $("aScan").onclick = () => app.run("devices.get", {}, "Look for devices");
    $("learnCancel").onclick = () => app.learn.cancel();
    // on a small window the drawer would lie over the controls that are to be clicked
    $("learnMode").onclick = () => { app.learn.setMode(!app.learn.mode); if (app.learn.mode && document.body.classList.contains("drawer")) this.open(false); };
    this.#audioForm();
    document.addEventListener("bm-log", (e) => this.log(e.detail.text, e.detail.level));
    const wide = matchMedia("(min-width: 1101px)"), fit = () => {
      document.body.classList.toggle("drawer", !wide.matches);
      this.open(wide.matches && localStorage.getItem("bm-panel") !== "closed", false);
    };
    wide.addEventListener("change", fit);
    fit();
    this.show(localStorage.getItem("bm-tab") || "session", false);
  }

  get isOpen() { return document.body.classList.contains("side-open"); }
  open(on, remember = true) {
    document.body.classList.toggle("side-open", on);
    $("menu").setAttribute("aria-expanded", on);
    $("side").inert = !on;
    if (remember && !document.body.classList.contains("drawer")) localStorage.setItem("bm-panel", on ? "open" : "closed");
    if (on && this.tab === "audio") this.#scan();
  }

  show(tab, open = true) {
    if (!$(`tab-${tab}`)) tab = "session";
    this.tab = tab;
    localStorage.setItem("bm-tab", tab);
    for (const t of document.querySelectorAll(".tab")) { const on = t.dataset.tab === tab; t.classList.toggle("sel", on); t.setAttribute("aria-selected", on); }
    for (const b of document.querySelectorAll(".tabbody")) b.hidden = b.id !== `tab-${tab}`;
    if (open) this.open(true);
    if (tab === "audio" && this.isOpen) this.#scan();
  }

  // The daemon has no hot-plug notice for sound cards: ask when the list comes into view.
  #scan() { if (this.app.client?.link === "synced") this.app.client.call("devices.get").catch(() => {}); }

  // ---- session and takes

  session() {
    const { state, transport } = this.app.store, s = state.session, busy = transport.state !== "stopped";
    setText($("sessionName"), s.open ? s.name : "No session open");
    $("sessBtn").classList.toggle("none", !s.open);
    setText($("sDir"), s.open ? s.dir : `Sessions are kept in ${this.root || "–"}`);
    setText($("sRootDir"), this.root || "–");
    setTitle($("sDir"), s.open ? "The folder of this session" : "");
    setTitle($("sessBtn"), s.open ? `${s.name}: click to show or hide its folder` : "Click to show where sessions are kept");
    $("sNew").disabled = $("sOpen").disabled = busy;
    $("sUndo").disabled = !s.open || busy || transport.pending || !s.undo;
    $("sRedo").disabled = !s.open || busy || transport.pending || !s.redo;
    $("sAutosave").hidden = !s.open;
    $("sClose").disabled = !s.open || busy;
    $("sClone").disabled = !s.open || busy || transport.pending;
    $("sNew").classList.toggle("primary", !s.open);
    $("sHint").hidden = s.open;
  }

  stepSession(redo) {
    if ($(redo ? "sRedo" : "sUndo").disabled) return;
    return this.app.run(redo ? "session.redo" : "session.undo", {}, redo ? "Redo session change" : "Undo session change");
  }

  // The session's folder is shown on request: the name is what matters.
  #showPath(on) {
    this.pathShown = on;
    $("sDir").hidden = !on;
    $("sessBtn").setAttribute("aria-expanded", on);
  }

  takes() {
    const { takes, transport: t, state } = this.app.store, box = $("takeList"), stopped = t.state === "stopped";
    const dir = state?.session.dir, chosen = t.state === "recording" ? t.recording_take : t.take;
    const sig = JSON.stringify([takes, chosen, t.state, t.pending, dir]);
    if (sig === this.takesSig) return;
    this.takesSig = sig;
    // the one that is being recorded is not always in the list yet
    const list = t.state === "recording" ? [...takes.filter((k) => k.take !== chosen), { take: chosen, now: true, recording: true }] : takes;
    setText($("takeCount"), takes.length ? String(takes.length) : "");
    if (!list.length) { box.replaceChildren(el("div", "pempty", state?.session.open ? "No takes yet. Arm tracks (R) and press REC." : "Open a session to see its takes.")); return; }
    box.replaceChildren(...[...list].reverse().map((k) => {
      const title = k.name || `Take ${k.take}`, canRename = stopped && !t.pending && !k.recording;
      const name = el("span", `slotname${canRename ? " takename" : ""}`, title);
      const b = btn("slotrow", "", (e) => {
        if (canRename && e.target === name && e.detail) return; // keep both clicks for rename, even in the drawer
        this.#showTake(k.take);
      }, stopped ? "Show this take in the arrangement view, with its mix" : "Stop first, then choose another take");
      if (canRename) {
        name.title = `${title} · Double-click to rename`;
        name.ondblclick = () => this.#renameTake(b, k.take, title, dir);
        b.setAttribute("aria-keyshortcuts", "F2");
        b.onkeydown = (e) => { if (e.key === "F2") { e.preventDefault(); this.#renameTake(b, k.take, title, dir); } };
      }
      b.append(name);
      if (k.now) b.append(el("span", "slotsum warn", "recording"));
      else b.append(el("span", "num", k.length ? fmtTime(k.length, k.sample_rate, false) : "unreadable"),
        el("span", "slotsum", `${when(k.start_ms)} · ${k.tracks} track${k.tracks === 1 ? "" : "s"} · ${fmtRate(k.sample_rate)}`));
      if (k.recovered) b.append(el("span", "slotsum warn", "repaired after a crash: its end is missing"));
      if (k.recording && !k.now) b.append(el("span", "slotsum warn", "unfinished"));
      b.disabled = (!stopped && !(k.take === t.take && t.state === "playing")) || k.recording;
      const row = el("div", `take${k.take === chosen ? " sel" : ""}`, b);
      if (!k.recording) {
        const del = btn("mini", "", () => this.app.deleteTake(k.take), stopped ? `Delete take ${k.take}` : "Stop first, then delete takes");
        del.append(icon("close", 8));
        del.setAttribute("aria-label", `Delete take ${k.take}`);
        del.disabled = !stopped;
        row.append(del);
      }
      return row;
    }));
  }

  #renameTake(button, take, title, dir) {
    if (!button.isConnected) return;
    const input = el("input", "take-rename"), editor = el("div", "slotrow", input,
      ...[...button.children].slice(1).map((n) => n.cloneNode(true)));
    input.value = title;
    input.setAttribute("aria-label", "Take name");
    button.replaceWith(editor);
    const finish = (apply, refocus) => {
      if (!editor.isConnected) return; // the session or take list changed while editing
      editor.replaceWith(button);
      if (refocus) button.focus({ preventScroll: true });
      const name = input.value.trim(), { state, transport } = this.app.store;
      if (apply && name && name !== title && state?.session.dir === dir && transport.state === "stopped" && !transport.pending)
        this.app.run("take.rename", { take, name }, "Rename take");
    };
    input.onblur = () => finish(true, false);
    input.onkeydown = (e) => {
      if (e.isComposing || (e.key !== "Enter" && e.key !== "Escape")) return;
      e.preventDefault();
      e.stopPropagation();
      finish(e.key === "Enter", true);
    };
    input.focus({ preventScroll: true });
    input.select();
  }

  // A take is chosen to be looked at: its clips, and its mix (modes.js).
  async #showTake(take) {
    if (!await this.app.modes.openTake(take)) return;
    if (document.body.classList.contains("drawer")) this.open(false);
    this.app.views.show("arrange");
  }

  // The sessions folder: where new sessions go and Open looks (state.session.root, newer daemons).
  get root() { const { state, hello } = this.app.store; return state?.session.root ?? hello?.sessions_root ?? ""; }

  async #chooseRoot() {
    const dir = await pickFolder(this.app, {
      title: "Sessions folder", start: this.root || undefined, ok: "Use this folder",
      hint: "New sessions are made in this folder and Open lists the sessions in it. Folders of the computer the daemon runs on.",
    });
    if (dir && dir !== this.root && await this.app.run("session.root", { dir }, "Sessions folder")) toast(`Sessions are kept in ${dir}`);
  }

  #newSession() {
    const { state } = this.app.store, e = state.engine;
    dialog("New session", (body, close, form) => {
      const name = el("input"), err = el("div", "derr"), where = el("div", "path");
      let folder = this.root;
      name.value = new Date().toLocaleDateString("sv");
      name.autofocus = true;
      name.maxLength = 47;
      setText(where, folder);
      const change = btn("mini", "Change…", async () => {
        const d = await pickFolder(this.app, { title: "Make the session in", start: folder || undefined, ok: "Make it here" });
        if (d) { folder = d; setText(where, d); }
      }, "Another folder on the daemon's computer, for this session only");
      const rate = select(RATES.map((r) => [r, fmtRate(r)]), e.sample_rate, null), depth = select([[16, "16 bit"], [24, "24 bit"]], e.bit_depth, null);
      body.append(el("label", "fld wide", "Name", name), el("div", "fld wide", el("div", "pathrow", el("span", "", "In the folder"), change), where),
        el("div", "two", el("label", "fld wide", "Sample rate", rate), el("label", "fld wide", "Bit depth", depth)),
        el("div", "hint", "A folder of this name is made there. The new session starts with the mixer as it is now."), err);
      const go = async () => {
        const m = { sample_rate: Number(rate.value), bit_depth: Number(depth.value) }, n = name.value.trim();
        if (!n) { setText(err, "A name is needed."); return; }
        if (n.includes("/")) { setText(err, "A name cannot contain a slash."); return; }
        if (folder === this.root) m.name = n; else m.dir = folder === "/" ? `/${n}` : `${folder}/${n}`;
        try { await this.app.client.call("session.new", m); close(); } catch (x) { setText(err, x.message); }
      };
      form.addEventListener("submit", go);
      const ok = btn("btn primary", "Create");
      ok.type = "submit";
      form.append(el("div", "dbtns", btn("btn", "Cancel", () => close()), ok));
      setTimeout(() => name.select(), 0);
    });
  }

  #cloneSession() {
    const { app } = this, source = app.store.state.session;
    dialog("Clone session", (body, close, form) => {
      const name = el("input"), takes = el("input"), err = el("div", "derr");
      name.autofocus = true;
      name.required = true;
      name.maxLength = 47;
      name.value = `${source.name.slice(0, 42)} copy`;
      takes.type = "checkbox";
      err.setAttribute("role", "alert");
      body.append(el("label", "fld wide", "Name", name), el("label", "dcheck", takes, "Include recorded takes"),
        el("p", "dtext", "Copies the current mixer and settings into the sessions folder. The original stays open."), err);
      const ok = btn("btn primary", "Clone");
      ok.type = "submit";
      form.append(el("div", "dbtns", btn("btn", "Cancel", () => close()), ok));
      form.addEventListener("submit", async () => {
        if (ok.disabled) return;
        const n = name.value.trim(), withTakes = takes.checked;
        if (!n) { setText(err, "A name is needed."); return; }
        if (app.store.state.session.dir !== source.dir) { setText(err, "The open session changed. Reopen this dialog to clone it."); return; }
        setText(err, "");
        ok.disabled = true;
        try {
          await app.client.call("session.clone", { name: n, include_takes: withTakes });
          close();
          toast(withTakes ? `Cloning session: ${n}…` : `Session cloned: ${n}`);
        } catch (x) { setText(err, x.message); ok.disabled = false; }
      });
      name.select();
    });
  }

  #openSession() {
    const { app } = this;
    app.store.sessions = null;
    dialog("Open session", (body, close, form) => {
      const list = el("div", "sesslist", el("div", "pempty", "Looking…")), err = el("div", "derr"), root = el("div", "hint", "");
      const open = async (d) => {
        setText(err, "Opening (an interrupted take is repaired first)…");
        try { await app.client.call("session.open", { dir: d }); close(); } catch (x) { setText(err, x.message); }
      };
      this.onSessions = (m) => {
        setText(root, `Sessions in ${m.root}`);
        const cur = app.store.state.session.dir;
        list.replaceChildren(...(m.sessions.length ? m.sessions.map((s) => {
          const b = btn(`slotrow${s.dir === cur ? " sel" : ""}`, "", () => open(s.dir), s.dir);
          b.append(el("span", "slotname", s.name), el("span", "slotsum", when(s.mtime_ms)));
          return b;
        }) : [el("div", "pempty", "No sessions here yet.")]));
      };
      const browse = btn("btn", "Another folder…", async () => {
        const d = await pickFolder(app, { title: "Open a session", start: this.root || undefined, ok: "Open this folder", pick: true, hint: "A session is a folder with a session.json; those are marked." });
        if (d) open(d);
      }, "A session somewhere else on the daemon's computer");
      body.append(root, list, err);
      form.append(el("div", "dbtns", browse, el("span", "grow"), btn("btn", "Cancel", () => close())));
      app.client.call("session.list").catch((x) => setText(err, x.message));
    }).then(() => { this.onSessions = null; });
  }

  // ---- audio settings: a draft is edited and applied as a whole, because the engine restarts

  #audioForm() {
    const edit = (f) => () => { this.draft = this.draft || this.#settings(); f(this.draft); this.audio(); };
    this.rate = select([], undefined, () => edit((d) => { d.sample_rate = Number(this.rate.value); })(), "Sample rate");
    this.depth = select([[16, "16 bit"], [24, "24 bit"]], 24, () => edit((d) => { d.bit_depth = Number(this.depth.value); })(), "Bit depth");
    this.block = select([], undefined, () => edit((d) => { d.block_frames = Number(this.block.value); })(), "Block size");
    this.outL = select([], undefined, () => edit((d) => { d.out = [Number(this.outL.value), d.out[1]]; })(), "Master left output");
    this.outR = select([], undefined, () => edit((d) => { d.out = [d.out[0], Number(this.outR.value)]; })(), "Master right output");
    $("aFormat").append(el("label", "fld", "Sample rate", this.rate), el("label", "fld", "Recorded files", this.depth), el("label", "fld", "Block", this.block),
      el("label", "fld", "Master out L", this.outL), el("label", "fld", "Master out R", this.outR));
    this.edit = edit;
  }

  #settings() {
    const e = this.app.store.state.engine;
    return JSON.parse(JSON.stringify({ sample_rate: e.sample_rate, bit_depth: e.bit_depth, block_frames: e.block_frames, master: e.master, extra: e.extra, out: e.out }));
  }

  audio() {
    const { store } = this.app, e = store.state.engine, busy = store.transport.state !== "stopped", now = this.#settings();
    if (this.draft && JSON.stringify(this.draft) === JSON.stringify(now)) this.draft = null;
    const d = this.draft || now;
    // "" is the backend's default device: show which card that is
    const def = store.devices.audio.find((x) => x.default)?.id, real = (id) => (id === "" ? def ?? "" : id), master = real(d.master.device);

    setText($("aBackend"), e.backend || "–");
    $("engBadge").className = `badge ${e.running ? "on" : "warn"}`;
    setText($("engText"), e.running ? `Running ${fmtRate(e.sample_rate)} / ${e.block_frames}` : "Engine stopped");
    setText($("engToggle"), e.running ? "Stop" : "Start");
    $("engToggle").classList.toggle("primary", !e.running);
    $("engToggle").disabled = busy;
    $("aDirty").hidden = !this.draft;
    $("aApply").disabled = !this.draft || busy;
    $("aRevert").disabled = !this.draft;
    $("aApply").classList.toggle("primary", !!this.draft);
    setText($("aApply"), e.running ? "Apply (restarts)" : "Apply");
    setTitle($("aApply"), busy ? "Stop the transport first" : "");
    for (const n of [this.rate, this.depth, this.block, this.outL, this.outR]) n.disabled = busy;

    const dev = store.devices.audio.find((x) => x.id === master);
    const ok = (r) => !dev || !dev.rates.length || dev.rates.includes(r);
    fillSelect(this.rate, [...new Set([...RATES, d.sample_rate])].sort((a, b) => a - b).map((r) => [r, `${fmtRate(r)}${ok(r) ? "" : " (not on this card)"}`]), d.sample_rate);
    fillSelect(this.depth, [[16, "16 bit"], [24, "24 bit"]], d.bit_depth);
    fillSelect(this.block, [...new Set([...BLOCKS, d.block_frames])].sort((a, b) => a - b).map((b) => [b, `${b} · ${((b / d.sample_rate) * 1000).toFixed(1)} ms`]), d.block_frames);
    const outs = Math.max(dev?.out ?? e.outputs ?? 0, d.out[0] + 1, d.out[1] + 1), list = Array.from({ length: outs }, (_, i) => [i, `Output ${i + 1}`]);
    fillSelect(this.outL, list, d.out[0]);
    fillSelect(this.outR, list, d.out[1]);

    // the cards: one clock master, any number of further inputs
    const cards = store.devices.audio.map((x) => ({ ...x }));
    for (const s of [d.master, ...d.extra]) if (s.device && !cards.some((c) => c.id === s.device)) cards.push({ id: s.device, name: s.device, in: 0, out: 0, rates: [], missing: true });
    const sig = JSON.stringify([cards, d.master, d.extra, busy, e.inputs]);
    if (sig === this.cardsSig) return;
    this.cardsSig = sig;
    const box = $("cardList");
    if (!cards.length) { box.replaceChildren(el("div", "pempty", "No audio device found.")); return; }
    box.replaceChildren(...cards.map((c) => {
      const isMaster = c.id === master, extra = d.extra.find((x) => x.device === c.id), role = isMaster ? "master" : extra ? "input" : "off";
      const open = e.inputs.some((i) => i.device === c.id), card = el("div", `card devcard${role === "off" ? "" : " sel"}`);
      const head = el("div", "devname", c.name);
      head.title = c.id;
      const facts = c.missing ? "not connected" : `${c.in} in · ${c.out} out${c.default ? " · default" : ""}`;
      card.append(head, el("div", `slotsum${c.missing || (c.busy && !open) ? " warn" : ""}`, c.busy && !open ? `${facts} · in use by another program` : facts));
      const seg = el("div", "seg"), roleBtn = (r, text, title, off) => {
        const b = btn(role === r ? "sel" : "", text, this.edit((s) => this.#setRole(s, c.id, r, real)), title);
        b.disabled = busy || off;
        b.setAttribute("aria-pressed", role === r);
        seg.append(b);
      };
      roleBtn("off", "Off", isMaster ? "Choose another clock master first" : "Not used", isMaster);
      roleBtn("input", "Input", isMaster ? "Choose another clock master first" : "Use its inputs; its clock is matched to the master's", isMaster || (!c.in && !c.missing));
      roleBtn("master", "Clock master", "Its clock drives everything, and it plays the master output", !c.out && !c.missing);
      card.append(seg);
      if (role !== "off" && c.in > 0) {
        const cur = isMaster ? d.master.in_channels : extra.in_channels;
        const n = select([[0, `All ${c.in} inputs`], ...Array.from({ length: c.in }, (_, i) => [i + 1, `First ${i + 1}`])], cur, (v) => this.edit((s) => {
          (isMaster ? s.master : s.extra.find((x) => x.device === c.id)).in_channels = Number(v);
        })(), `Input channels of ${c.name}`);
        n.disabled = busy;
        card.append(n);
      }
      return card;
    }));
  }

  #setRole(s, id, role, real) {
    const old = { ...s.master, device: real(s.master.device) };
    if (role === "master") {
      if (old.device === id) return;
      const was = s.extra.find((x) => x.device === id);
      s.extra = s.extra.filter((x) => x.device !== id);
      s.master = { device: id, in_channels: was?.in_channels ?? 0 };
      if (old.device && this.app.store.devices.audio.find((x) => x.id === old.device)?.in) s.extra.push(old);       // the old master goes on as an input
      s.out = [0, 1];
    } else {
      s.extra = s.extra.filter((x) => x.device !== id);
      if (role === "input") s.extra.push({ device: id, in_channels: 0 });
    }
  }

  async #apply() {
    const now = this.#settings(), m = {};
    for (const k in this.draft) if (JSON.stringify(this.draft[k]) !== JSON.stringify(now[k])) m[k] = this.draft[k];
    $("aApply").disabled = true;
    if (await this.app.run("engine.set", m, "Audio settings")) { this.draft = null; toast("Audio settings applied"); }
    this.audio();
  }

  // ---- MIDI

  midi() {
    const { midi, devices, state } = this.app.store, { controls } = this.app;
    const l = midi.learn;
    $("learnBadge").hidden = !l;
    if (l) setText($("learnText"), `Move a controller… ${this.app.store.targetName(l)}`);
    setText($("mapCount"), midi.mappings.length ? String(midi.mappings.length) : "");
    $("portList").replaceChildren(...(devices.midi.length ? devices.midi.map((p) => {
      const b = el("div", "badge on", el("span", "dot"), el("span", "", p.name));
      b.title = p.id;
      return b;
    }) : [el("div", "pempty", "No MIDI input found. Plug one in: it appears here by itself.")]));
    if (!state) return;
    const rows = midi.mappings.map((m) => {
      const name = this.app.store.targetName(m), row = el("div", "prow"), target = keyTarget(paramKey(m));
      const jump = btn("pjump", name, () => this.app.reveal(paramKey(m)), "Show this control");
      row.append(el("div", "pn", jump, btn("mini", "Remove", () => this.app.run("midi.unmap", target, "Remove mapping"), `Remove the mapping of ${name}`)),
        el("div", "slotsum", `CC ${m.cc} · channel ${m.channel + 1} · ${controls.portName(m.port)}`));
      return row;
    });
    $("mapList").replaceChildren(...(rows.length ? rows : [el("div", "pempty", "Nothing mapped yet.")]));
  }

  // ---- status

  status() {
    const s = this.app.store.status;
    if (!s) return;
    const e = s.engine, r = s.rec, q = s.queues, rows = [];
    const put = (label, value, warn = false, title = "") => rows.push([label, value, warn, title]);
    put("Engine", e.running ? `running (${e.backend})` : "stopped", !e.running);
    if (e.running) {
      put("Format", `${fmtRate(e.sample_rate)} / ${e.block_frames}`);
      put("Running for", fmtTime(e.frames, e.sample_rate, false));
      put("Realtime", e.realtime ? "yes" : "no", !e.realtime, "Whether the audio thread got realtime priority; without it dropouts are more likely");
    }
    put("CPU load", `${(e.load * 100).toFixed(1)} %`, e.load > 0.7);
    put("CPU peak", `${(e.load_peak * 100).toFixed(1)} %`, e.load_peak > 0.8);
    put("Xruns", e.xruns, e.xruns > 0);
    put("Dropped frames", r.dropped_frames, r.dropped_frames > 0, "Frames the disk did not take in time: silence in the files");
    put("Dropped blocks", r.dropped_blocks, r.dropped_blocks > 0);
    put("Armed channels", r.armed_channels);
    if (r.active) { put("Recorded", fmtBytes(r.bytes)); put("Disk buffer peak", `${Math.round(r.ring_fill_peak * 100)} %`, r.ring_fill_peak > 0.7); }
    if (r.error) put("Recording error", r.error, true);
    put("Disk free", s.disk.known ? fmtBytes(s.disk.free_bytes) : "–");
    put("Disk time left", fmtLeft(s.disk.seconds_left), s.disk.seconds_left != null && s.disk.seconds_left < 600);
    put("Play underruns", s.play.underruns, s.play.underruns > 0);
    put("Lost commands", q.commands_dropped + q.events_dropped + q.automation_dropped, q.commands_dropped + q.events_dropped + q.automation_dropped > 0, "Control, event and automation queues");
    const name = (id) => this.app.store.devices.audio.find((d) => d.id === id)?.name ?? id;
    s.devices.forEach((d, i) => {
      put(name(d.id), !d.present ? "GONE" : i ? `${d.drift_ppm > 0 ? "+" : d.drift_ppm < 0 ? "−" : ""}${Math.abs(d.drift_ppm).toFixed(1)} ppm` : "clock master", !d.present, i ? `Drift against the clock master; ${d.buffer} frames buffered` : d.id);
      if (i || d.resyncs) put("└ resyncs", d.resyncs, d.resyncs > 0, "Times its drift buffer had to be re-centred: a glitch on its tracks");
    });
    put("Round trip", this.app.client.rtt == null ? "–" : `${this.app.client.rtt.toFixed(0)} ms`);
    const box = $("statusTable");
    while (box.children.length > rows.length * 2) box.lastChild.remove();
    while (box.children.length < rows.length * 2) box.append(el("span"), el("b"));
    rows.forEach(([label, value, warn, title], i) => {
      const a = box.children[2 * i], b = box.children[2 * i + 1];
      setText(a, label); setText(b, String(value)); setTitle(a, title || label);
      b.classList.toggle("warn", warn);
    });
    $("rtBadge").hidden = !e.running || e.realtime;
  }

  log(text, level = "info") {
    const box = $("log"), line = el("div", level, `${new Date().toLocaleTimeString("sv")}  ${text}`);
    const end = box.scrollTop + box.clientHeight >= box.scrollHeight - 8;
    box.append(line);
    while (box.children.length > 300) box.firstChild.remove();
    if (end) box.scrollTop = box.scrollHeight;
  }
}
