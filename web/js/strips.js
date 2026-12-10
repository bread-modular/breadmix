// The mixer: channel strips made once and then kept in step with the `state` message.  A
// state never rebuilds what is already there, so a fader being dragged survives it.

import { CHOICES, paramKey } from "./protocol.js";
import { GROUP_OPS, dropIndex, groupBuses, isGroup, isMix, layout, meterOffsets, mixBuses, outputOfTrack, sendBuses, siblings, stepIndex } from "./group_model.js";
import { Meter, StripMeters, METER_NO_DATA_MS } from "./meters.js";
import { OUTPUT_OPS } from "./outputs.js";
import { StripOutputs } from "./strip_outputs.js";
import { $, btn, closePopover, confirmBox, el, fillSelect, menu, popover, select, setText, setTitle, toast } from "./ui.js";

export class Mixer {
  constructor(app) {
    this.app = app;
    this.strips = new Map();                     // "track:3" -> Strip
    this.order = { tracks: [], buses: [], groups: [], meters: [] };
    this.lastFrame = 0;
    this.minHeight = 0;
    this.root = $("mixer");
    this.tracks = $("tracks");
    this.buses = $("buses");
    this.masterBox = $("master");
    this.sizes = new ResizeObserver((list) => { for (const e of list) e.target.strip?.meters.resize(); });
    this.seen = new IntersectionObserver((list) => {
      for (const e of list) if (e.target.strip) e.target.strip.meters.visible = e.isIntersecting;
    }, { root: this.root, rootMargin: "60px" });
    const ro = new ResizeObserver(() => this.layout());
    ro.observe(this.root);
    if (this.root.parentElement) ro.observe(this.root.parentElement);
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
      if (it.track) { const s = byId.get(it.track.id); s.inGroup(null); s.toBus(outputOfTrack(state, it.track)); shown.push(s); order.push(s); continue; }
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
    // Strips have different sections above the fader (sends on a track, outputs on a bus): every
    // fader gets the room the fullest strip has left, so all scales line up, and every strip stays
    // at least as tall as the tallest strip's content so its border never cuts across its controls.
    const cs = getComputedStyle(this.root);
    const padY = (parseFloat(cs.paddingTop) || 0) + (parseFloat(cs.paddingBottom) || 0);
    const avail = this.root.clientHeight - padY;
    const floor = parseFloat(cs.getPropertyValue("--strip-floor")) || 330;
    const shown = [...this.strips.values()].filter((s) => !s.root.hidden && s.root.clientHeight > 0);
    if (shown.length) {
      const aboveOf = (s) => {
        const above = s.fadrow.parentNode.previousElementSibling;         // the strip is its offset parent
        return above ? above.offsetTop + above.offsetHeight : 0;
      };
      const fadMinOf = (s) => {
        const sec = s.fadrow.parentNode, fcs = getComputedStyle(sec), rcs = getComputedStyle(s.fadrow);
        const cap = sec.firstElementChild, foot = sec.lastElementChild;
        const capH = cap.offsetHeight + (parseFloat(getComputedStyle(cap).marginBottom) || 0);
        const rowMin = (parseFloat(rcs.minHeight) || 50) + (parseFloat(rcs.marginTop) || 0) + (parseFloat(rcs.marginBottom) || 0);
        return Math.max(100, Math.ceil((parseFloat(fcs.borderTopWidth) || 0) + (parseFloat(fcs.paddingTop) || 0) + (parseFloat(fcs.paddingBottom) || 0) + capH + rowMin + foot.offsetHeight));
      };
      const borderY = Math.max(...shown.map((s) => s.root.offsetHeight - s.root.clientHeight));
      const maxAbove = Math.max(...shown.map(aboveOf));
      const maxFadMin = Math.max(...shown.map(fadMinOf));
      const minStripH = Math.ceil(Math.max(floor, maxAbove + maxFadMin + borderY));
      const stripH = Math.max(avail, minStripH);
      const fad = Math.max(maxFadMin, Math.floor(stripH - borderY - maxAbove));
      const hbar = Math.max(0, this.root.offsetHeight - this.root.clientHeight);
      this.minHeight = minStripH + padY + hbar;
      this.root.style.setProperty("--fad-min", `${maxFadMin}px`);
      this.root.style.setProperty("--strip-min-h", `${minStripH}px`);
      this.root.style.setProperty("--fad-h", `${fad}px`);
      // Cap the compact FX bar height so scaling it upward never squeezes or cuts off channel strips.
      const workH = this.root.parentElement?.clientHeight || 0;
      if (workH > 0) {
        const fxMax = `${Math.max(0, Math.floor(workH - 10 - this.minHeight))}px`;
        if (document.documentElement.style.getPropertyValue("--fx-max-h") !== fxMax)
          document.documentElement.style.setProperty("--fx-max-h", fxMax);
      }
    } else {
      this.minHeight = 0;
      this.root.style.removeProperty("--fad-min");
      this.root.style.removeProperty("--strip-min-h");
      this.root.style.removeProperty("--fad-h");
      document.documentElement.style.removeProperty("--fx-max-h");
    }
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
      // where its main output goes: the master, a mix bus or its group; shown while there is a choice
      this.routeSub = el("span", "ssub");
      this.routeBtn = btn("sinput sroute", "", () => this.#routeMenu());
      this.routeBtn.append(this.routeSub);
      this.routeBtn.hidden = true;
      this.root.append(this.routeBtn);
    } else if (kind === "bus") {
      if (this.group) this.head.append(this.subNode);          // how many tracks it has
      // a bus is a send bus (a send knob on every track) or a mix bus (tracks play into it); a group is neither
      if (!this.group) {
        this.roleSend = btn("", "Send", () => this.#setRole("return"));
        this.roleMix = btn("", "Mix", () => this.#setRole("mix"), "Mix bus: tracks can play into it instead of the master (choose it as a track's output)");
        this.roleSeg = el("div", "seg srole", this.roleSend, this.roleMix);
        this.roleSeg.setAttribute("role", "group");
        this.roleSeg.setAttribute("aria-label", "Send bus or mix bus");
        this.root.append(this.roleSeg);
      }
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

    // outputs of a bus, a group and the master: one line each and Add (strip_outputs.js)
    if (kind !== "track") {
      this.outputs = new StripOutputs(this);
      this.root.append(this.outputs.node);
    }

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
      this.#updateRoute(m, state);
    } else if (this.kind === "bus") {
      if ((m.channels || 2) !== this.channels) this.#meters(m.channels || 2);
      this.#updateBus(m, state);
      this.outputs.update();
    } else {
      this.outputs.update();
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

  // A bus's or group's width and, for a bus, whether tracks send to it or play into it.
  #updateBus(m, state) {
    const mono = m.channels === 1;
    // one channel has a place between left and right, two have a balance
    setText(this.panCap, mono ? "Pan" : "Balance");
    this.root.classList.toggle("mix", isMix(m));
    if (this.group) { setTitle(this.head, `${m.name}: click to rename, choose its tracks, mono or stereo, or ungroup`); return; }
    const mix = isMix(m), letter = mix ? "" : busLetter(sendBuses(state).indexOf(m));
    setText(this.roleSend, mix ? "Send" : `Send ${letter}`);
    setTitle(this.roleSend, mix ? "Send bus: every track gets a send knob to it" : `Send bus: send ${letter} of every track feeds it`);
    for (const [b, on] of [[this.roleSend, !mix], [this.roleMix, mix]]) {
      b.classList.toggle("sel", on);
      b.setAttribute("aria-pressed", on);
    }
    this.root.setAttribute("aria-label", `${mix ? "Mix bus" : "Send bus"} ${m.name}`);
  }

  // Makes the bus a send bus ("return") or a mix bus.
  #setRole(role) {
    const m = this.model;
    if ((isMix(m) ? "mix" : "return") === role) return;
    if (this.app.store.transport.state === "recording") { toast("Buses cannot be changed while recording", "warning"); return; }
    this.#run(...OUTPUT_OPS.role(this.id, role), role === "mix" ? "Mix bus" : "Send bus");
  }

  #setWidth(channels) {
    if (this.app.store.transport.state === "recording") { toast("Buses cannot be changed while recording", "warning"); return; }
    this.#run(...OUTPUT_OPS.width(this.id, channels, this.group), channels === 1 ? "Mono" : "Stereo");
  }

  // A track's output line: where its main output goes.  Only while there is something to choose
  // (a mix bus), so that sessions without one look as they did.
  #updateRoute(m, state) {
    const dest = outputOfTrack(state, m), any = mixBuses(state).length > 0;
    this.routeBtn.hidden = !any;
    setText(this.routeSub, `→ ${dest ? dest.name : "Master"}`);
    this.routeBtn.classList.toggle("tobus", !!dest);
    setTitle(this.routeBtn, `Output: ${dest ? `${isGroup(dest) ? "the group" : "the mix bus"} ${dest.name}` : "the master"}: click to choose`);
    this.routeBtn.setAttribute("aria-label", `${m.name} output: ${dest ? dest.name : "Master"}`);
  }

  // The choice: the master, a mix bus, or a group.
  #routeMenu() {
    const { store } = this.app, state = store.state, now = outputOfTrack(state, this.model), rec = store.transport.state === "recording";
    const go = (id, name) => () => { if (id !== (now?.id ?? 0)) this.#run(...GROUP_OPS.assign(id, [this.id]), `Output: ${name}`); };
    const item = (id, name, label = name) => [`${id === (now?.id ?? 0) ? "✓ " : ""}${label}`, go(id, name), { disabled: rec }];
    menu(this.routeBtn.hidden ? this.head : this.routeBtn, [
      rec ? "Outputs cannot be changed while recording" : `${this.model.name}: output`,
      item(0, "Master"),
      ...mixBuses(state).map((b) => item(b.id, b.name)),
      ...groupBuses(state).map((b) => item(b.id, b.name, `Group ${b.name}`)),
    ]);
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
    this.mst.dataset.help = help;
    setTitle(this.mst, help);
  }

  // A track outside the groups: its main output feeds the master, or the mix bus `b`.
  toBus(b) {
    if (!b || !isMix(b)) return;
    setText(this.mst, "BUS");
    this.mst.dataset.help = `To the bus: the track's main output feeds the mix bus ${b.name} instead of the master, besides its sends`;
    setTitle(this.mst, this.mst.dataset.help);
    this.root.setAttribute("aria-label", `${this.model.name}, to bus ${b.name}`);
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
    const mono = this.model.channels === 1, width = [mono ? "Make stereo" : "Make mono", () => this.#setWidth(mono ? 2 : 1), { disabled: rec }];
    if (this.group) { menu(this.head, [rec ? "Groups cannot be changed while recording" : this.model.name, ...this.app.groups.groupItems(this.id, () => this.rename(), width)]); return; }
    const mix = this.kind === "bus" && isMix(this.model);
    const op = track ? "track" : "bus", left = track ? stepIndex(store.state, this.id, -1) : -1, right = track ? stepIndex(store.state, this.id, 1) : -1;
    menu(this.head, [
      rec ? "Strips cannot be changed while recording" : null,
      ["Rename…", () => this.rename(), { disabled: rec }],
      track && ["Input…", () => this.#inputMenu(), { disabled: rec }],
      !track && width,
      !track && [mix ? "Make send bus" : "Make mix bus", () => this.#setRole(mix ? "return" : "mix"), { disabled: rec, title: mix ? "Every track gets a send knob to it; the tracks that play into it go back to the master" : "Tracks can play into it instead of the master; the sends to it go" }],
      track && mixBuses(store.state).length > 0 && ["Output…", () => this.#routeMenu(), { disabled: rec }],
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
        const what = track ? "Its settings and MIDI mappings go with it. Recorded takes stay on disk." : mix ? "The tracks that play into it go back to the master." : "Every track loses its send to it, with the MIDI mappings.";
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
