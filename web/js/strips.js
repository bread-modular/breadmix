// The mixer: channel strips made once and then kept in step with the `state` message.  A
// state never rebuilds what is already there, so a fader being dragged survives it.

import { CHOICES, paramKey } from "./protocol.js";
import { GROUP_OPS, dropIndex, isGroup, layout, meterOffsets, sendBuses, siblings, stepIndex } from "./group_model.js";
import { Meter, StripMeters, METER_NO_DATA_MS } from "./meters.js";
import { $, btn, closePopover, confirmBox, el, fillSelect, menu, popover, select, setText, setTitle, toast } from "./ui.js";

export class Mixer {
  constructor(app) {
    this.app = app;
    this.strips = new Map();                     // "track:3" -> Strip
    this.order = { tracks: [], buses: [], groups: [], meters: [] };
    this.lastFrame = 0;
    this.root = $("mixer");
    this.tracks = $("tracks");
    this.buses = $("buses");
    this.masterBox = $("master");
    this.sizes = new ResizeObserver((list) => { for (const e of list) e.target.strip?.meters.resize(); });
    this.seen = new IntersectionObserver((list) => {
      for (const e of list) if (e.target.strip) e.target.strip.meters.visible = e.isIntersecting;
    }, { root: this.root, rootMargin: "60px" });
    new ResizeObserver(() => this.layout()).observe(this.root);
    this.tracks.addEventListener("scroll", (e) => this.#syncSends(e), true);
  }

  // ---- structure

  clear() {
    for (const s of this.strips.values()) s.destroy();
    this.strips.clear();
  }

  update(state) {
    const wanted = new Set();
    const make = (kind, m, k = `${kind}:${m.id ?? 0}`) => {
      wanted.add(k);
      let s = this.strips.get(k);
      if (!s) { s = new Strip(this, kind, m.id ?? 0, m, k.startsWith("group:")); this.strips.set(k, s); }
      s.update(m, state);
      return s;
    };
    const tracks = state.tracks.map((t) => make("track", t));
    // a group is a bus (group_model.js), with a strip key of its own: a bus is never taken for one
    const buses = state.buses.map((b) => make("bus", b, isGroup(b) ? `group:${b.id}` : undefined));
    const master = make("master", { name: "Master", ...state.master });
    for (const [k, s] of this.strips) if (!wanted.has(k)) { s.destroy(); this.strips.delete(k); }
    // layout A: a group's strip where its first track was, its tracks after it; the other tracks where they are
    const byId = new Map(tracks.map((s) => [s.id, s])), shown = [], order = [], groups = [];
    for (const it of layout(state)) {
      if (it.track) { const s = byId.get(it.track.id); s.inGroup(null); shown.push(s); order.push(s); continue; }
      const g = this.strips.get(`group:${it.group.id}`), open = this.app.groups?.isOpen(it.group.id) ?? true, members = it.members.map((t) => byId.get(t.id));
      members.forEach((s, i) => s.inGroup(it.group, open, i === 0, i === members.length - 1));
      g.showMembers(members, open);
      groups.push(g);
      shown.push(g, ...members);
      order.push(...members);
    }
    const sends = buses.filter((s) => !s.group);
    place(this.tracks, shown.map((s) => s.root), $("trackAdders"));
    place(this.buses, sends.map((s) => s.root), $("addBus"));
    place(this.masterBox, [master.root], null);
    const at = meterOffsets(state);
    this.order = { tracks: order, buses: sends, groups, master, meters: [...tracks, ...buses, master].map((s) => [s, at.get(s.meterKey)]) };
    const { limits } = this.app.store;
    $("addTrack").disabled = state.tracks.length >= limits.tracks;
    $("addBus").disabled = state.buses.length >= limits.buses;
    if ($("addGroup")) $("addGroup").disabled = state.buses.length >= limits.buses;
    $("empty").hidden = state.tracks.length > 0;
    this.solo();
    this.layout();
    this.app.controls.tagAll();
  }

  // A state that changed the insert slots and nothing else.
  inserts() {
    let resize = false;
    for (const s of this.strips.values()) {
      const rows = s.inserts.rows;
      s.inserts.update();
      resize ||= rows !== s.inserts.rows;
    }
    if (resize) this.layout();
  }

  // Buses stay beside the master at the right edge while there is room for both.
  layout() {
    // Line up the faders with the tallest *occupied* track chain, not a
    // fixed bank of empty position buttons. Longer chains scroll in place.
    const rows = Math.max(1, ...this.order.tracks.filter((s) => !s.root.hidden).map((s) => s.inserts.rows));
    const h = `calc(${rows} * var(--fx-row, 22px) + ${3 * (rows - 1) + 6}px)`;
    if (this.tracks.style.getPropertyValue("--track-fx-height") !== h)
      this.tracks.style.setProperty("--track-fx-height", h);
    // buses and the master have fewer sections: their faders get the height of the tracks', so all scales line up
    const fad = this.order.tracks.find((s) => !s.root.hidden)?.root.querySelector(".sec.fad").offsetHeight;
    if (fad) this.root.style.setProperty("--fad-h", `${fad}px`); else this.root.style.removeProperty("--fad-h");
    const pinned = this.buses.offsetWidth + this.masterBox.offsetWidth;
    this.root.style.setProperty("--master-w", `${this.masterBox.offsetWidth}px`);
    this.root.style.setProperty("--pinned-w", `${pinned}px`);
    this.root.classList.toggle("overflowing", this.root.scrollWidth > this.root.clientWidth);
    document.body.classList.toggle("pinbuses", pinned < this.root.clientWidth * 0.48);
  }

  // All tracks show the same sends of a long list, so the faders' neighbours line up.
  #syncSends(e) {
    if (!e.target.classList?.contains("sends") || this.syncing) return;
    this.syncing = true;
    const top = e.target.scrollTop;
    for (const s of this.order.tracks) if (s.sends !== e.target) s.sends.scrollTop = top;
    requestAnimationFrame(() => { this.syncing = false; });
  }

  // Strips that are silent because of mute or somebody's solo are dimmed. A
  // strip's own solo overrides its mute.
  solo() {
    const { store } = this.app, buses = [...this.order.buses, ...this.order.groups];
    for (const list of [this.order.tracks, buses]) {
      const any = list.some((s) => store.value(s.key("solo")));
      for (const s of list) s.root.classList.toggle("silent", !store.value(s.key("solo")) && (!!store.value(s.key("mute")) || any));
    }
    this.order.master?.root.classList.toggle("silent", !!store.value("master:0:mute"));
    const n = [...this.order.tracks, ...buses].filter((s) => store.value(s.key("solo"))).length;
    $("soloOff").hidden = n === 0;
    setTitle($("soloOff"), `${n} strip${n === 1 ? " is" : "s are"} soloed: click to clear`);
  }

  clearSolo() {
    const gesture = this.app.client.newGesture();
    for (const s of [...this.order.tracks, ...this.order.buses, ...this.order.groups]) if (this.app.store.value(s.key("solo"))) this.app.controls.set(s.key("solo"), 0, null, gesture);
    this.solo();
  }

  // ---- meters

  frame(f) {
    const now = performance.now();
    this.lastFrame = now;
    for (const [s, at] of this.order.meters) if (at !== undefined) s.meters.push(f.levels, at, now);
  }

  tick(now, dt) {
    const live = now - this.lastFrame < METER_NO_DATA_MS;
    for (const s of this.strips.values()) s.meters.tick(now, dt, live);
  }
}

// Bus 0 is send A, bus 1 send B…: the letters of the knobs on the tracks.
const busLetter = (i) => String.fromCharCode(65 + i);
const MST_HELP = "To master: the track feeds the master directly, besides its sends";

// Puts `nodes` before `anchor` in this order with as few moves as possible: a node that is
// moved loses focus and pointer capture in browsers without moveBefore.
function place(box, nodes, anchor) {
  const move = (n, before) => {
    if (n.parentNode === box && box.moveBefore) box.moveBefore(n, before); else box.insertBefore(n, before);
  };
  let cur = box.firstElementChild;
  for (const want of nodes) {
    if (cur !== want && cur && cur !== anchor && cur.nextElementSibling === want) { const c = cur; cur = want; move(c, anchor); }
    if (cur === want) { cur = cur.nextElementSibling; continue; }
    move(want, cur);
  }
}

class Strip {
  // group: a bus whose role is "group" (group_model.js); its parameters are a bus's
  constructor(mixer, kind, id, model, group = false) {
    this.mixer = mixer;
    this.app = mixer.app;
    this.kind = kind;
    this.id = id;
    this.group = group;
    this.meterKey = `${kind}:${id}`;
    this.model = model;
    this.parts = [];                             // bound views, to unbind at the end
    this.sendRows = new Map();
    this.root = el("section", `strip ${kind}${group ? " group" : ""}`);
    this.root.id = `strip-${group ? "group" : kind}-${id}`;
    this.root.strip = this;
    this.#build();
    mixer.seen.observe(this.root);
  }

  key(p, bus) { return paramKey({ t: this.kind, id: this.id, p, bus }); }
  #keep(c) { this.parts.push(c); return c.node; }
  #run(op, members, what) { return this.app.run(op, members, what); }

  #build() {
    const { controls } = this.app, { kind } = this, label = () => this.model.name;
    // header
    this.nameNode = el("span", "sname");
    this.subNode = el("span", "ssub");
    this.head = btn("shead", "", (e) => { if (!this.head.dataset.dragged) this.#headerMenu(e); });
    this.head.append(this.nameNode);
    const top = el("div", "stop", this.head);
    if (this.group) { this.disc = this.app.groups.disclosure(); top.append(this.disc.node); }
    this.root.append(top);
    if (kind === "track") {
      this.inputBtn = btn("sinput", "", () => this.#inputMenu());
      this.inputBtn.append(this.subNode);
      this.root.append(this.inputBtn);
      this.#headerDrag();
    } else if (kind === "bus") {
      this.head.append(this.subNode);
      // where it plays (the master or its direct out) and how wide it is: as a track's input line
      this.outSub = el("span", "ssub");
      this.outBtn = btn("sout", "", () => this.#busOutputMenu());
      this.outBtn.append(this.outSub);
      this.root.append(this.outBtn);
    } else {
      this.outputBtn = btn("sinput soutput", "", () => this.#masterOutputMenu());
      this.outputBtn.append(this.subNode);
      this.root.append(this.outputBtn);
    }

    // switches
    const row = el("div", "mbtns");
    row.append(this.#keep(controls.toggle(this.key("mute"), "mb off", "M", "Mute")));
    if (kind !== "master") row.append(this.#keep(controls.toggle(this.key("solo"), "mb solo", "S", "Solo")));
    if (kind === "track") {
      row.append(this.#keep(controls.toggle(this.key("arm"), "mb arm", "R", "Record arm: the next take records this track")));
      this.root.append(row);
      // sends: one small knob per bus, lettered A, B, C… as in Ableton; a new bus lands here by itself
      this.sends = el("div", "sends");
      this.root.append(el("div", "sec sendsec", el("div", "cap", el("span", "", "Sends")), this.sends));
    } else this.root.append(row);

    // pan
    if (kind !== "master") {
      const p = this.key("pan"), cap = el("div", "cap", el("span", "", kind === "bus" ? "Balance" : "Pan"));
      cap.firstChild.dataset.tag = p;
      this.panCap = cap.firstChild;
      // just the knob, as in Ableton (its value is in the tooltip); a track's MST sits beside it
      const kr = el("div", "knobrow", this.#keep(controls.knob(p, `${label()} ${kind === "bus" ? "balance" : "pan"}`, "pan")));
      if (kind === "track") { const mst = controls.toggle(this.key("to_master"), "mb mst", "MST", MST_HELP); this.mst = mst.node; kr.append(this.#keep(mst)); }
      this.root.append(el("div", "sec pansec", cap, kr));
    }

    // inserts: occupied slots and Add; a click opens the editor at the bottom (inserts.js)
    this.inserts = this.app.fx.strip(this);
    this.root.append(this.inserts.node);

    // fader and meters
    const g = this.key("gain"), capL = el("span", "", "Level");
    capL.dataset.tag = g;
    const peak = el("span", "peak", "−∞"), clip = el("b", "clip", "▲ CLIP");
    clip.hidden = true;
    peak.title = "Highest output level, held for 1.5 s (dB)";
    const f = controls.fader(g, `${label()} level`);
    this.parts.push(f);
    this.fadrow = el("div", "fadrow");
    this.fadrow.strip = this;
    this.fader = f.node;
    this.peak = peak;
    this.clip = clip;
    const foot = el("div", "fadfoot", this.#keep(controls.box(g, `${label()} level`, "gain")), el("span", "unit", "dB"));
    this.root.append(el("div", "sec fad", el("div", "cap", capL, peak, clip), this.fadrow, foot));
    this.#meters(this.model.channels || 2);
    this.mixer.sizes.observe(this.fadrow);

    // a right click (long press) anywhere on a mappable control: app.js handles it
  }

  // One bar for a mono strip, two (left, right) for a stereo one: tracks, buses, groups; the master has two.
  #meters(channels) {
    this.channels = channels;
    const track = this.kind === "track";
    const input = track ? new Meter(channels, { width: channels === 2 ? 3 : 5, gap: 1, input: true }) : null;
    const out = new Meter(channels, { width: track ? (channels === 2 ? 5 : 8) : 8, gap: 2 });
    this.meters = new StripMeters({ out, input, peak: this.peak, clip: this.clip });
    if (input) input.node.title = "Input level: what is recorded";
    out.node.title = channels === 2 ? "Output level, after the fader: left and right" : "Output level, after the fader";
    out.node.dataset.bars = channels;
    this.fadrow.replaceChildren(...(input ? [input.node] : []), this.fader, out.node);
    if (this.fadrow.isConnected) this.meters.resize();
  }

  update(m, state) {
    this.model = m;
    setText(this.nameNode, m.name);
    this.inserts.update();
    const rec = this.kind === "track" ? "drag to move, " : "";
    setTitle(this.head, this.kind === "master" ? "Master" : `${m.name}: click to rename, remove${this.kind === "track" ? " or move" : ""}${rec && " (mouse: drag sideways)"}`);
    if (this.kind === "track") {
      if (m.channels !== this.channels) this.#meters(m.channels);
      this.#updateInput(m);
      this.#updateSends(m, state);
    } else if (this.kind === "bus") {
      if ((m.channels || 2) !== this.channels) this.#meters(m.channels || 2);
      this.#updateBusOutput(m);
      if (this.group) setTitle(this.head, `${m.name}: click to rename, choose its tracks, its output or ungroup`);
      else setText(this.subNode, `send ${busLetter(sendBuses(state).indexOf(m))}`);
    } else {
      this.#updateMasterOutput(state);
    }
  }

  #updateMasterOutput(state) {
    const e = state.engine, [l, r] = e.out, ch = `${l + 1}+${r + 1}`;
    const id = this.app.store.masterDevice(), dev = this.app.store.masterOutputs().find((o) => o.device === id);
    const name = dev?.name ?? this.app.store.devices.audio.find((d) => d.id === id)?.name ?? id;
    const missing = id && (!dev || dev.missing || Math.max(l, r) >= dev.channels);
    setText(this.subNode, id ? `${ch} ${name}` : "no output");
    this.outputBtn.classList.toggle("missing", !!missing);
    this.outputBtn.classList.toggle("none", !id);
    setTitle(this.outputBtn, id
      ? `Output L ${l + 1}, R ${r + 1}${name ? ` of ${name}` : ""}${missing ? ": not available now" : ""}`
      : "No output: click to choose one");
    this.refreshOutput?.();
  }

  #updateInput(m) {
    const dev = this.app.store.inputs().find((i) => i.device === m.input.device), ch = m.channels === 2 ? `${m.input.channel + 1}+${m.input.channel + 2}` : `${m.input.channel + 1}`;
    const missing = m.input.device && (!dev || m.input.channel + m.channels > dev.channels);
    const name = dev?.name ?? this.app.store.devices.audio.find((d) => d.id === m.input.device)?.name ?? m.input.device;
    setText(this.subNode, m.input.device ? `${ch} ${name}` : "no input");
    this.inputBtn.classList.toggle("missing", !!missing);
    this.inputBtn.classList.toggle("none", !m.input.device);
    setTitle(this.inputBtn, m.input.device ? `Input ${ch} of ${name}${missing ? ": not available now, the track is silent" : ""} (${m.channels === 2 ? "stereo" : "mono"})` : "No input: click to choose one");
  }

  // A bus's or group's width and where it plays: the master, or outputs of the card (its direct out).
  #updateBusOutput(m) {
    const mono = m.channels === 1, out = m.output ?? { device: "", channel: 0 }, direct = !!out.device;
    const dev = this.app.store.outputs().find((o) => o.device === out.device), ch = mono ? `${out.channel + 1}` : `${out.channel + 1}+${out.channel + 2}`;
    const missing = direct && (!dev || out.channel + (mono ? 1 : 2) > dev.channels);
    const name = dev?.name ?? this.app.store.devices.audio.find((d) => d.id === out.device)?.name ?? out.device;
    // the card's name is in the title: one card plays, and the strip is narrow
    setText(this.outSub, `${mono ? "mono " : ""}→ ${direct ? `out ${ch}` : "master"}`);
    this.outBtn.classList.toggle("missing", !!missing);
    this.outBtn.classList.toggle("direct", direct);
    const width = mono ? "Mono" : "Stereo", where = direct ? `direct out ${ch} of ${name}, not in the master${missing ? ": not available now, it is silent" : ""}` : "into the master";
    setTitle(this.outBtn, `${width}, ${where}: click to change`);
    this.outBtn.setAttribute("aria-label", `${m.name} output: ${width.toLowerCase()}, ${direct ? `direct out ${ch} of ${name}` : "master"}`);
    // one channel has a place between left and right, two have a balance
    setText(this.panCap, mono ? "Pan" : "Balance");
  }

  // In a group or not: the mark, whether the strip is shown, and where its main output goes.
  inGroup(g, open = true, first = false, last = false) {
    const r = this.root, help = g ? `To the group: the track's main output feeds ${g.name} instead of the master, besides its sends` : MST_HELP;
    r.classList.toggle("member", !!g);
    r.classList.toggle("gfirst", !!g && first);
    r.classList.toggle("glast", !!g && last);
    r.hidden = !!g && !open;
    if (g) r.dataset.group = g.id; else delete r.dataset.group;
    r.setAttribute("aria-label", g ? `${this.model.name}, in group ${g.name}` : this.model.name);
    setText(this.mst, g ? "GRP" : "MST");
    this.mst.dataset.help = help;                // its title: update() ends with tagAll()
  }

  // A group's strip: how many tracks it has, the button that hides them.
  showMembers(members, open) {
    const n = members.length;
    setText(this.subNode, n ? `${n} track${n === 1 ? "" : "s"}` : "no tracks");
    this.disc.show(this.model, members.map((s) => s.model), members.map((s) => s.root.id));
    this.root.classList.toggle("lone", !open || !n);
    this.root.setAttribute("aria-label", `Group ${this.model.name}`);
  }

  #updateSends(m, state) {
    const { controls } = this.app, rows = [], buses = sendBuses(state);
    for (const [id, row] of this.sendRows) if (!buses.some((b) => b.id === id)) { for (const p of row.parts) controls.unbind(p.view); row.node.remove(); this.sendRows.delete(id); }
    for (const b of buses) {
      let row = this.sendRows.get(b.id);
      if (!row) {
        const k = this.key("send", b.id), label = `${m.name} send to ${b.name}`;
        const knob = controls.knob(k, label, "send");
        // the letter is the pre / post switch: amber = pre-fader
        const pre = controls.toggle(this.key("send_pre", b.id), "sletter", "", "");
        const tagNode = el("span", "stag");
        tagNode.dataset.tag = k;
        const node = el("div", "send", knob.node, pre.node, tagNode);
        const dim = { plain: true, show: (v) => node.classList.toggle("off", v <= this.app.store.taper.min) };
        controls.bind(k, null, dim);
        row = { node, name: pre.node, parts: [knob, pre, { view: dim }] };
        this.sendRows.set(b.id, row);
      }
      const letter = busLetter(buses.indexOf(b)), help = `Send ${letter} to ${b.name}: click to switch post- / pre-fader (amber = pre)`;
      setText(row.name, letter);
      setTitle(row.name, help);
      row.name.dataset.help = help;
      rows.push(row.node);
    }
    place(this.sends, rows, null);
  }

  destroy() {
    for (const c of this.parts) { c.stop?.(); this.app.controls.unbind(c.view); }
    for (const r of this.sendRows.values()) for (const p of r.parts) this.app.controls.unbind(p.view);
    this.inserts.destroy();
    this.mixer.sizes.unobserve(this.fadrow);
    this.mixer.seen.unobserve(this.root);
    this.root.remove();
  }

  // ---- header: rename, move, remove

  #headerMenu() {
    if (this.kind === "master") return;
    const { store } = this.app, rec = store.transport.state === "recording", track = this.kind === "track";
    if (this.group) { menu(this.head, [rec ? "Groups cannot be changed while recording" : this.model.name, ...this.app.groups.groupItems(this.id, () => this.rename(), () => this.#busOutputMenu())]); return; }
    const op = track ? "track" : "bus", left = track ? stepIndex(store.state, this.id, -1) : -1, right = track ? stepIndex(store.state, this.id, 1) : -1;
    menu(this.head, [
      rec ? "Strips cannot be changed while recording" : null,
      ["Rename…", () => this.rename(), { disabled: rec }],
      track && ["Input…", () => this.#inputMenu(), { disabled: rec }],
      !track && ["Width and output…", () => this.#busOutputMenu(), { disabled: rec }],
      track && Number.isFinite(this.model.trim) && ["Input trim…", () => {
        const key = this.key("trim"), title = `${this.model.name} input trim`;
        this.trimBox ??= this.#keep(this.app.controls.box(key, title, "trim"));
        popover(this.head, (box) => box.append(el("label", "fld", "Input trim (dB)", this.trimBox)), "form");
        this.trimBox.querySelector("input").select();
      }, { disabled: !store.canSet(this.key("trim")) }],
      track && ["Move left", () => this.#move(left), { disabled: rec || left < 0 }],
      track && ["Move right", () => this.#move(right), { disabled: rec || right < 0 }],
      ...(track ? this.app.groups.trackItems(this.id) : []),
      [`Remove ${op}…`, async () => {
        const what = track ? "Its settings and MIDI mappings go with it. Recorded takes stay on disk." : "Every track loses its send to it, with the MIDI mappings.";
        if (await confirmBox(`Remove "${this.model.name}"?`, what, "Remove")) this.#run(`${op}.remove`, { id: this.id }, "Remove");
      }, { disabled: rec, danger: true }],
    ]);
  }

  #move(index) { this.#run("track.move", { id: this.id, index: CHOICES.moveIndex(index) }, "Move track"); }

  rename() {
    const input = el("input", "rename");
    input.value = this.model.name;
    input.maxLength = 47;
    input.setAttribute("aria-label", "Name");
    this.nameNode.hidden = true;
    this.head.after(input);
    this.head.hidden = true;
    input.focus();
    input.select();
    let done = false;
    const finish = (apply) => {
      if (done) return;
      done = true;
      const name = input.value.trim();
      input.remove();
      this.head.hidden = false;
      this.nameNode.hidden = false;
      if (apply && name && name !== this.model.name) this.#run(...(this.group ? GROUP_OPS.rename(this.id, name) : [`${this.kind}.set`, { id: this.id, name }]), "Rename");
    };
    input.addEventListener("keydown", (e) => { e.stopPropagation(); if (e.key === "Enter") finish(true); else if (e.key === "Escape") finish(false); });
    input.addEventListener("blur", () => finish(true));
  }

  // Mouse only: on a touch screen a sideways drag on the header scrolls the mixer.  A track moves
  // among its neighbours: those of its group, or the other tracks and whole groups (group_model.js).
  #headerDrag() {
    this.head.addEventListener("pointerdown", (e) => {
      if (e.button !== 0 || e.pointerType !== "mouse" || this.app.store.transport.state === "recording") return;
      const strip = (k) => this.mixer.strips.get(k)?.root, shown = (n) => n && !n.hidden;
      const list = siblings(this.app.store.state, this.id).map((u) => (u.group ? [strip(`group:${u.group}`), ...u.tracks.map((t) => strip(`track:${t}`))] : [strip(`track:${u.tracks[0]}`)]).filter(shown)).filter((nodes) => nodes.length);
      const from = list.findIndex((nodes) => nodes.length === 1 && nodes[0] === this.root), x0 = e.clientX, scroll0 = this.mixer.root.scrollLeft;
      if (from < 0) return;
      const mid = (nodes) => (nodes[0].offsetLeft + nodes.at(-1).offsetLeft + nodes.at(-1).offsetWidth) / 2, home = mid(list[from]), mids = list.map(mid), step = this.root.offsetWidth + 4;
      let dragging = false, to = from;
      const shift = () => list.forEach((nodes, i) => { if (i !== from) for (const n of nodes) n.style.transform = i > from && i <= to ? `translateX(${-step}px)` : i < from && i >= to ? `translateX(${step}px)` : ""; });
      const move = (ev) => {
        const dx = ev.clientX - x0 + this.mixer.root.scrollLeft - scroll0;
        if (!dragging) {
          if (Math.abs(dx) < 8) return;
          dragging = true;
          this.root.classList.add("dragging");
          this.mixer.root.classList.add("sorting");
          try { this.head.setPointerCapture(ev.pointerId); } catch { /* scripted */ }
        }
        this.root.style.transform = `translateX(${dx}px)`;
        const x = home + dx;
        to = mids.filter((m, i) => i !== from && m < x).length;
        shift();
      };
      const up = (ev) => {
        this.head.removeEventListener("pointermove", move);
        this.head.removeEventListener("pointerup", up);
        this.head.removeEventListener("pointercancel", up);
        if (!dragging) return;
        this.head.dataset.dragged = "1";
        setTimeout(() => { delete this.head.dataset.dragged; }, 0);
        this.root.classList.remove("dragging");
        this.mixer.root.classList.remove("sorting");
        for (const nodes of list) for (const n of nodes) n.style.transform = "";
        const index = ev.type === "pointerup" && to !== from ? dropIndex(this.app.store.state, this.id, to) : -1;
        if (index >= 0) this.#move(index);
      };
      this.head.addEventListener("pointermove", move);
      this.head.addEventListener("pointerup", up);
      this.head.addEventListener("pointercancel", up);
    });
  }

  // A bus or group: mono or stereo; into the master, or straight to outputs of the card.
  #busOutputMenu() {
    const { store } = this.app;
    if (store.transport.state === "recording") { toast("Buses cannot be changed while recording", "warning"); return; }
    const outs = store.outputs(), m = this.model, now = m.output ?? { device: "", channel: 0 };
    let device = now.device, channels = m.channels === 1 ? 1 : 2;
    popover(this.outBtn, (box) => {
      box.append(el("div", "mhead", `${m.name}: width and output`));
      const chan = el("select", "vsel"), chanFld = el("label", "fld", "Channel", chan), options = [["", "Master"], ...outs.map((o) => [o.device, o.name])];
      if (now.device && !outs.some((o) => o.device === now.device)) options.push([now.device, `${store.devices.audio.find((d) => d.id === now.device)?.name ?? now.device} (not available)`]);
      const note = el("div", "hint");
      const fill = () => {
        const n = outs.find((o) => o.device === device)?.channels ?? 0, list = [];
        for (let c = 0; c + channels <= n; c++) list.push([c, channels === 2 ? `${c + 1} + ${c + 2}` : `${c + 1}`]);
        fillSelect(chan, list.length ? list : [["", "–"]]);
        if (device === now.device && now.channel + channels <= n) chan.value = String(now.channel);
        chanFld.hidden = !device;
        note.textContent = device ? "A direct out is not in the master: the master's level, mute and effects do not reach it." : channels === 1 ? "One channel, panned into the master." : "";
        note.hidden = !note.textContent;
      };
      const width = el("div", "seg"), mono = btn("", "Mono"), stereo = btn("", "Stereo");
      const mark = () => { mono.classList.toggle("sel", channels === 1); stereo.classList.toggle("sel", channels === 2); mono.setAttribute("aria-pressed", channels === 1); stereo.setAttribute("aria-pressed", channels === 2); };
      mono.onclick = () => { channels = 1; mark(); fill(); };
      stereo.onclick = () => { channels = 2; mark(); fill(); };
      width.append(mono, stereo);
      const dev = select(options, device, (v) => { device = v; fill(); }, "Output");
      chan.setAttribute("aria-label", "Channel");
      mark();
      fill();
      box.append(el("label", "fld", "Width", width), el("label", "fld", "Output", dev), chanFld, note);
      if (!store.state.engine.running) box.append(el("div", "hint", "The engine is stopped: this is the card of the settings."));
      const send = () => {
        const output = !device ? { device: "", channel: 0 } : chan.value === "" ? (device === now.device ? now : null) : { device, channel: Number(chan.value) };
        if (!output) { toast("That card has no free output for this width", "warning"); return; }
        closePopover();
        this.#run("bus.set", { id: this.id, channels, output }, "Width and output");
      };
      box.append(el("div", "dbtns", btn("btn primary", "Set", send)));
    }, "form");
  }

  #inputMenu() {
    const { store } = this.app;
    if (store.transport.state === "recording") { toast("Inputs cannot be changed while recording", "warning"); return; }
    const inputs = store.inputs(), m = this.model;
    let device = m.input.device || inputs[0]?.device || "", channels = m.channels;
    popover(this.inputBtn, (box) => {
      box.append(el("div", "mhead", `${m.name}: input`));
      const chan = el("select", "vsel"), options = inputs.map((i) => [i.device, i.name]);
      if (m.input.device && !inputs.some((i) => i.device === m.input.device)) options.push([m.input.device, `${m.input.device} (not available)`]);
      const fill = () => {
        const n = inputs.find((i) => i.device === device)?.channels ?? 0, list = [];
        for (let c = 0; c + channels <= n; c++) list.push([c, channels === 2 ? `${c + 1} + ${c + 2}` : `${c + 1}`]);
        fillSelect(chan, list.length ? list : [["", "–"]]);
        if (device === m.input.device && m.input.channel + channels <= n) chan.value = String(m.input.channel);
      };
      const width = el("div", "seg"), mono = btn("", "Mono"), stereo = btn("", "Stereo");
      const mark = () => { mono.classList.toggle("sel", channels === 1); stereo.classList.toggle("sel", channels === 2); };
      mono.onclick = () => { channels = 1; mark(); fill(); };
      stereo.onclick = () => { channels = 2; mark(); fill(); };
      width.append(mono, stereo);
      const dev = select(options.length ? options : [["", "no input card is open"]], device, (v) => { device = v; fill(); }, "Input card");
      chan.setAttribute("aria-label", "Channel");
      mark();
      fill();
      box.append(el("label", "fld", "Card", dev), el("label", "fld", "Width", width), el("label", "fld", "Channel", chan));
      if (!store.state.engine.running) box.append(el("div", "hint", "The engine is stopped: these are the cards of the settings."));
      const send = (input) => { closePopover(); this.#run("track.set", { id: this.id, channels, input }, "Input"); };
      const ok = btn("btn primary", "Set", () => send(chan.value === "" ? m.input : { device, channel: Number(chan.value) }));
      box.append(el("div", "dbtns", btn("btn", "No input", () => send({ device: "", channel: 0 })), ok));
    }, "form");
  }

  #masterOutputMenu() {
    const { store } = this.app;
    if (store.transport.state !== "stopped") { toast("Stop the transport before changing the output", "warning"); return; }
    const e = store.state.engine, curMaster = store.masterDevice();
    let device = curMaster || store.masterOutputs()[0]?.device || "";
    popover(this.outputBtn, (box) => {
      box.append(el("div", "mhead", "Master: output"));
      const dev = el("select", "vsel"), outL = el("select", "vsel"), outR = el("select", "vsel");
      dev.setAttribute("aria-label", "Output card");
      outL.setAttribute("aria-label", "Left output");
      outR.setAttribute("aria-label", "Right output");
      const ok = btn("btn primary", "Set", () => {
        if (outL.value === "" || outR.value === "") return;
        const patch = store.outputSettings(device, Number(outL.value), Number(outR.value));
        closePopover();
        if (patch) this.#run("engine.set", patch, "Output");
      });
      const fillChannels = (reset) => {
        const info = store.masterOutputs().find((o) => o.device === device), n = info?.channels ?? 0;
        const list = Array.from({ length: n }, (_, i) => [i, `Output ${i + 1}`]);
        const opts = list.length ? list : [["", "–"]];
        const wantL = !reset && outL.value !== "" && Number(outL.value) < n ? Number(outL.value)
          : device === curMaster && e.out[0] < n ? e.out[0] : 0;
        const wantR = !reset && outR.value !== "" && Number(outR.value) < n ? Number(outR.value)
          : device === curMaster && e.out[1] < n ? e.out[1] : Math.min(1, n - 1);
        fillSelect(outL, opts, n ? wantL : "");
        fillSelect(outR, opts, n ? wantR : "");
        ok.disabled = !n;
      };
      const fillDevices = (reset) => {
        const outputs = store.masterOutputs();
        const options = outputs.map((o) => [o.device, o.missing ? `${o.name} (not available)` : o.busy && !o.open ? `${o.name} (in use)` : o.name]);
        if (device && !outputs.some((o) => o.device === device)) options.push([device, `${device} (not available)`]);
        if (!device && outputs.length) device = outputs[0].device;
        fillSelect(dev, options.length ? options : [["", "no output card found"]], device);
        fillChannels(reset);
      };
      dev.addEventListener("change", () => { device = dev.value; fillChannels(true); });
      fillDevices(true);
      box.append(el("label", "fld", "Card", dev), el("label", "fld", "Left", outL), el("label", "fld", "Right", outR));
      box.append(el("div", "hint", e.running
        ? "Applying restarts the audio engine."
        : "The engine is stopped: these are the cards of the settings."));
      box.append(el("div", "dbtns", btn("btn", "Cancel", () => closePopover()), ok));
      this.refreshOutput = () => {
        if (!box.isConnected) { this.refreshOutput = null; return; }
        fillDevices(false);
      };
    }, "form");
    if (this.app.client?.link === "synced") this.app.client.call("devices.get").catch(() => {});
  }
}
