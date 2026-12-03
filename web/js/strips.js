// The mixer: channel strips made once and then kept in step with the `state` message.  A
// state never rebuilds what is already there, so a fader being dragged survives it.

import { CHOICES, paramKey } from "./protocol.js";
import { Meter, StripMeters, METER_NO_DATA_MS } from "./meters.js";
import { $, btn, closePopover, confirmBox, el, fillSelect, menu, popover, select, setText, setTitle, toast } from "./ui.js";

export class Mixer {
  constructor(app) {
    this.app = app;
    this.strips = new Map();                     // "track:3" -> Strip
    this.order = { tracks: [], buses: [] };
    this.lastFrame = 0;
    this.insertsOpen = innerHeight >= 860;
    this.root = $("mixer");
    this.tracks = $("tracks");
    this.buses = $("buses");
    this.masterBox = $("master");
    this.sizes = new ResizeObserver((list) => { for (const e of list) e.target.strip?.meters.resize(); });
    this.seen = new IntersectionObserver((list) => {
      for (const e of list) if (e.target.strip) e.target.strip.meters.visible = e.isIntersecting;
    }, { root: this.root, rootMargin: "60px" });
    new ResizeObserver(() => this.layout()).observe(this.root);
    document.body.classList.toggle("fx-open", this.insertsOpen);
    this.tracks.addEventListener("scroll", (e) => this.#syncSends(e), true);
  }

  // ---- structure

  clear() {
    for (const s of this.strips.values()) s.destroy();
    this.strips.clear();
  }

  update(state) {
    const wanted = new Set();
    const make = (kind, m) => {
      const k = `${kind}:${m.id ?? 0}`;
      wanted.add(k);
      let s = this.strips.get(k);
      if (!s) { s = new Strip(this, kind, m.id ?? 0, m); this.strips.set(k, s); }
      s.update(m, state);
      return s;
    };
    const tracks = state.tracks.map((t) => make("track", t)), buses = state.buses.map((b) => make("bus", b));
    const master = make("master", { name: "Master", ...state.master });
    for (const [k, s] of this.strips) if (!wanted.has(k)) { s.destroy(); this.strips.delete(k); }
    place(this.tracks, tracks.map((s) => s.root), $("addTrack"));
    place(this.buses, buses.map((s) => s.root), $("addBus"));
    place(this.masterBox, [master.root], null);
    this.order = { tracks, buses, master };
    const { limits } = this.app.store;
    $("addTrack").disabled = state.tracks.length >= limits.tracks;
    $("addBus").disabled = state.buses.length >= limits.buses;
    $("empty").hidden = state.tracks.length > 0;
    this.solo();
    this.layout();
    this.app.controls.tagAll();
  }

  // Buses stay beside the master at the right edge while there is room for both.
  layout() {
    // buses and the master have fewer sections: their faders get the height of the tracks', so all scales line up
    const fad = this.order.tracks[0]?.root.querySelector(".sec.fad").offsetHeight;
    if (fad) this.root.style.setProperty("--fad-h", `${fad}px`); else this.root.style.removeProperty("--fad-h");
    const pinned = this.buses.offsetWidth + this.masterBox.offsetWidth;
    this.root.style.setProperty("--master-w", `${this.masterBox.offsetWidth}px`);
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

  // Strips that are silent because of mute or somebody's solo are dimmed.
  solo() {
    const { store } = this.app;
    for (const list of [this.order.tracks, this.order.buses]) {
      const any = list.some((s) => store.value(s.key("solo")));
      for (const s of list) s.root.classList.toggle("silent", !!store.value(s.key("mute")) || (any && !store.value(s.key("solo"))));
    }
    this.order.master?.root.classList.toggle("silent", !!store.value("master:0:mute"));
    const n = [...this.order.tracks, ...this.order.buses].filter((s) => store.value(s.key("solo"))).length;
    $("soloOff").hidden = n === 0;
    setTitle($("soloOff"), `${n} strip${n === 1 ? " is" : "s are"} soloed: click to clear`);
  }

  clearSolo() {
    for (const s of [...this.order.tracks, ...this.order.buses]) if (this.app.store.value(s.key("solo"))) this.app.controls.set(s.key("solo"), 0, null);
    this.solo();
  }

  toggleInserts() {
    this.insertsOpen = !this.insertsOpen;
    document.body.classList.toggle("fx-open", this.insertsOpen);
    this.layout();
  }

  // ---- meters

  frame(f) {
    const now = performance.now(), { tracks, buses, master } = this.order;
    this.lastFrame = now;
    let at = 0;
    for (const s of tracks) { s.meters.push(f.levels, at, now); at += 4; }
    for (const s of buses) { s.meters.push(f.levels, at, now); at += 2; }
    master?.meters.push(f.levels, at, now);
  }

  tick(now, dt) {
    const live = now - this.lastFrame < METER_NO_DATA_MS;
    for (const s of this.strips.values()) s.meters.tick(now, dt, live);
  }
}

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
  constructor(mixer, kind, id, model) {
    this.mixer = mixer;
    this.app = mixer.app;
    this.kind = kind;
    this.id = id;
    this.model = model;
    this.parts = [];                             // bound views, to unbind at the end
    this.sendRows = new Map();
    this.root = el("section", `strip ${kind}`);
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
    this.root.append(el("div", "stop", this.head));
    if (kind === "track") {
      this.inputBtn = btn("sinput", "", () => this.#inputMenu());
      this.inputBtn.append(this.subNode);
      this.root.append(this.inputBtn);
      this.#headerDrag();
    } else if (kind === "bus") { this.head.append(this.subNode); } else { this.subNode.textContent = "out"; this.head.append(this.subNode); }

    // switches
    const row = el("div", "mbtns");
    row.append(this.#keep(controls.toggle(this.key("mute"), "mb off", "M", "Mute")));
    if (kind !== "master") row.append(this.#keep(controls.toggle(this.key("solo"), "mb solo", "S", "Solo")));
    if (kind === "track") {
      row.append(this.#keep(controls.toggle(this.key("arm"), "mb arm", "R", "Record arm: the next take records this track")));
      const seg = this.#keep(controls.seg(this.key("source"), ["IN", "TAKE"], ["Hear the live input", "Hear the recorded take"]));
      this.root.append(row, el("div", "srcrow", seg));
      // sends
      this.sends = el("div", "sends");
      this.addSend = btn("mini addsend", "+ send", () => this.#addSend(), "Add a send: creates a new bus, and every track gets a send to it");
      this.root.append(el("div", "sec sendsec", this.sends, this.addSend));
    } else this.root.append(row);

    // pan
    if (kind !== "master") {
      const p = this.key("pan"), cap = el("div", "cap", el("span", "", kind === "bus" ? "Balance" : "Pan"));
      cap.firstChild.dataset.tag = p;
      const k = controls.knob(p, `${label()} ${kind === "bus" ? "balance" : "pan"}`, "pan"), box = controls.box(p, `${label()} pan`, "pan");
      const kr = el("div", "knobrow", this.#keep(k), this.#keep(box));
      const sec = el("div", "sec pansec", cap, kr);
      if (kind === "track") cap.append(this.#keep(controls.toggle(this.key("to_master"), "mb mst", "MST", "To master: the track feeds the master directly, besides its sends")));
      this.root.append(sec);
    }

    // inserts: the shape only, v1 has no effects
    const ins = el("div", "sec inserts"), slots = el("div", "slots");
    for (let i = 0; i < this.app.store.limits.inserts; i++) slots.append(el("div", "slot"));
    ins.append(btn("cap fold", "Inserts", () => this.mixer.toggleInserts(), "Effect slots (none in this version); click to fold"), slots);
    this.root.append(ins);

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

  #meters(channels) {
    this.channels = channels;
    const track = this.kind === "track";
    const input = track ? new Meter(channels, { width: channels === 2 ? 3 : 5, gap: 1, input: true }) : null;
    const out = new Meter(channels, { width: track ? (channels === 2 ? 5 : 8) : 8, gap: 2 });
    this.meters = new StripMeters({ out, input, peak: this.peak, clip: this.clip });
    if (input) { input.node.title = "Input level: what is recorded"; input.node.removeAttribute("aria-hidden"); input.node.setAttribute("role", "img"); input.node.setAttribute("aria-label", "input level"); }
    out.node.title = "Output level, after the fader";
    this.fadrow.replaceChildren(...(input ? [input.node] : []), this.fader, out.node);
    if (this.fadrow.isConnected) this.meters.resize();
  }

  update(m, state) {
    this.model = m;
    setText(this.nameNode, m.name);
    const rec = this.kind === "track" ? "drag to move, " : "";
    setTitle(this.head, this.kind === "master" ? "Master" : `${m.name}: click to rename, remove${this.kind === "track" ? " or move" : ""}${rec && " (mouse: drag sideways)"}`);
    if (this.kind === "track") {
      if (m.channels !== this.channels) this.#meters(m.channels);
      this.#updateInput(m);
      this.#updateSends(m, state);
    } else if (this.kind === "bus") setText(this.subNode, `bus ${state.buses.indexOf(m) + 1}`);
    else {
      const [l, r] = state.engine.out;
      setText(this.subNode, `out ${l + 1}+${r + 1}`);
    }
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

  #updateSends(m, state) {
    const { controls } = this.app, rows = [];
    for (const [id, row] of this.sendRows) if (!state.buses.some((b) => b.id === id)) { for (const p of row.parts) controls.unbind(p.view); row.node.remove(); this.sendRows.delete(id); }
    for (const b of state.buses) {
      let row = this.sendRows.get(b.id);
      if (!row) {
        const k = this.key("send", b.id), label = `${m.name} send to ${b.name}`;
        const name = el("span", "bname"), cap = el("div", "cap", name), tagNode = el("span", "stag");
        tagNode.dataset.tag = k;
        cap.append(tagNode);
        const knob = controls.knob(k, label, "send"), box = controls.box(k, label, "send");
        const pre = controls.toggle(this.key("send_pre", b.id), "mb pre", "POST", "Pre-fader / post-fader send", ["POST", "PRE"]);
        const node = el("div", "send", cap, el("div", "knobrow", knob.node, el("div", "sendcol", box.node, pre.node)));
        const dim = { plain: true, show: (v) => node.classList.toggle("off", v <= this.app.store.taper.min) };
        controls.bind(k, null, dim);
        row = { node, name, parts: [knob, box, pre, { view: dim }] };
        this.sendRows.set(b.id, row);
      }
      setText(row.name, b.name);
      setTitle(row.name, `Send to ${b.name}`);
      rows.push(row.node);
    }
    place(this.sends, rows, null);
    this.addSend.disabled = state.buses.length >= this.app.store.limits.buses;
  }

  destroy() {
    for (const c of this.parts) { c.stop?.(); this.app.controls.unbind(c.view); }
    for (const r of this.sendRows.values()) for (const p of r.parts) this.app.controls.unbind(p.view);
    this.mixer.sizes.unobserve(this.fadrow);
    this.mixer.seen.unobserve(this.root);
    this.root.remove();
  }

  // ---- header: rename, move, remove

  async #addSend() {
    const n = this.app.store.state.buses.length + 1;
    if (await confirmBox("Add a send", `Every send feeds its own bus: this adds "Bus ${n}" and a send to it on every track.`, "Add", false)) this.#run("bus.add", {}, "Add bus");
  }

  #headerMenu() {
    if (this.kind === "master") return;
    const { store } = this.app, rec = store.transport.state === "recording", track = this.kind === "track";
    const list = store.state.tracks, at = list.findIndex((t) => t.id === this.id), op = track ? "track" : "bus";
    menu(this.head, [
      rec ? "Strips cannot be changed while recording" : null,
      ["Rename…", () => this.rename(), { disabled: rec }],
      track && ["Input…", () => this.#inputMenu(), { disabled: rec }],
      track && ["Move left", () => this.#move(at - 1), { disabled: rec || at <= 0 }],
      track && ["Move right", () => this.#move(at + 1), { disabled: rec || at >= list.length - 1 }],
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
      if (apply && name && name !== this.model.name) this.#run(`${this.kind}.set`, { id: this.id, name }, "Rename");
    };
    input.addEventListener("keydown", (e) => { e.stopPropagation(); if (e.key === "Enter") finish(true); else if (e.key === "Escape") finish(false); });
    input.addEventListener("blur", () => finish(true));
  }

  // Mouse only: on a touch screen a sideways drag on the header scrolls the mixer.
  #headerDrag() {
    this.head.addEventListener("pointerdown", (e) => {
      if (e.button !== 0 || e.pointerType !== "mouse" || this.app.store.transport.state === "recording") return;
      const list = this.mixer.order.tracks, from = list.indexOf(this), x0 = e.clientX, scroll0 = this.mixer.root.scrollLeft;
      const mid = (s) => s.root.offsetLeft + s.root.offsetWidth / 2, home = mid(this), mids = list.map(mid), step = this.root.offsetWidth + 4;
      let dragging = false, to = from;
      const shift = () => list.forEach((s, i) => { if (s !== this) s.root.style.transform = i > from && i <= to ? `translateX(${-step}px)` : i < from && i >= to ? `translateX(${step}px)` : ""; });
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
        for (const s of list) s.root.style.transform = "";
        if (ev.type === "pointerup" && to !== from) this.#move(to);
      };
      this.head.addEventListener("pointermove", move);
      this.head.addEventListener("pointerup", up);
      this.head.addEventListener("pointercancel", up);
    });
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
}
