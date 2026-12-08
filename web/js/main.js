// Start-up and the wiring between the connection, the store and the views.

import { Arrange, Views } from "./arrange.js";
import { Client } from "./client.js";
import { Controls } from "./controls.js";
import { Inserts } from "./inserts.js";
import { Mixer } from "./strips.js";
import { Modes } from "./modes.js";
import { Panel } from "./panel.js";
import { Store } from "./store.js";
import { Transport } from "./transport.js";
import { keyTarget, paramKey } from "./protocol.js";
import { fmtTime } from "./levels.js";
import { Groups } from "./groups.js";
import { $, closePopover, confirmBox, menu, setText, toast } from "./ui.js";

const query = new URLSearchParams(location.search);

const app = {
  store: new Store(),

  // Runs a command; a failure is shown to the user.  Resolves with the ack or null.
  async run(op, members, what) {
    const slow = setTimeout(() => toast(`${what}: still waiting for the daemon…`), 5000);
    try { return await app.client.call(op, members); }
    catch (e) { toast(`${what}: ${e.message}`, "error"); return null; }
    finally { clearTimeout(slow); }
  },

  canStepHistory(redo) {
    const { history, transport } = app.store;
    return !app.historyPending && (app.client?.link === "synced" || app.client?.link === "quiet")
      && transport.state === "stopped" && (redo ? history.canRedo : history.canUndo);
  },

  async stepHistory(redo) {
    if (!app.canStepHistory(redo)) return;
    app.historyPending = true;
    showHistory();
    try { await app.run(redo ? "session.redo" : "session.undo", {}, redo ? "Redo" : "Undo"); }
    finally { app.historyPending = false; showHistory(); }
  },

  // Deletes a whole take, after a question: its files go from the disk.
  async deleteTake(n) {
    const k = app.store.takes.find((t) => t.take === n);
    if (!k) return;
    const what = `${fmtTime(k.length, k.sample_rate, false)}, ${k.tracks} track${k.tracks === 1 ? "" : "s"}.`;
    const title = k.name ? `Delete “${k.name}”?` : `Delete take ${n}?`;
    if (await confirmBox(title, `${what} Its recordings are deleted from the disk. This cannot be undone.`, "Delete take")) await app.run("take.delete", { take: n }, "Delete take");
  },

  // Scrolls a control into view and marks it for a moment.
  reveal(key) {
    if (document.body.classList.contains("drawer")) app.panel.open(false);
    app.views.show("mixer");                                           // faders and knobs are there
    const n = document.querySelector(`[data-map="${CSS.escape(key)}"]`);
    if (!n) return;
    const hidden = n.closest(".strip.member[hidden]");                 // in a group that hides its tracks: show them
    if (hidden) app.groups.setOpen(Number(hidden.dataset.group), true);
    n.scrollIntoView({ block: "nearest", inline: "center", behavior: "smooth" });
    n.focus({ preventScroll: true });
    n.classList.add("flash");
    setTimeout(() => n.classList.remove("flash"), 1500);
  },
};

function showHistory() {
  $("sUndo").disabled = !app.canStepHistory(false);
  $("sRedo").disabled = !app.canStepHistory(true);
}
$("sUndo").onclick = () => app.stepHistory(false);
$("sRedo").onclick = () => app.stepHistory(true);

// ---- MIDI learn: a mode in which a click on a control arms it; also in the control's menu

app.learn = {
  mode: false,
  setMode(on) {
    this.mode = on;
    document.body.classList.toggle("learnmode", on);
    $("learnMode").classList.toggle("on", on);
    $("learnMode").setAttribute("aria-pressed", on);
    setText($("learnModeText"), on ? "Stop MIDI learn" : "Start MIDI learn");
    if (!on && app.store.midi.learn) this.cancel();
    this.show();
  },
  arm(key) {
    const l = app.store.midi.learn;
    if (l && paramKey(l) === key) return this.cancel();
    return app.run("midi.learn", keyTarget(key), "MIDI learn");
  },
  cancel() { return app.run("midi.learn.cancel", {}, "MIDI learn"); },
  show() {
    const l = app.store.midi.learn, bar = $("learnBar");
    bar.hidden = !l && !this.mode;
    bar.classList.toggle("armed", !!l);
    const m = l && app.store.mapByKey.get(paramKey(l));
    setText($("learnBarText"), l ? `${app.store.targetName(l)}: move a controller…` : "MIDI learn: click a fader, knob, M or S");
    $("learnBarCancel").hidden = !l;
    $("learnBarClear").hidden = !m;
    if (m) setText($("learnBarClear"), `Remove CC ${m.cc}`);
  },
};

$("learnBarCancel").onclick = () => app.learn.cancel();
$("learnBarDone").onclick = () => app.learn.setMode(false);
$("learnBarClear").onclick = async () => {
  const l = app.store.midi.learn;
  if (l && await app.run("midi.unmap", l, "Remove mapping")) app.learn.cancel();
};

// In learn mode the controls do not work: a press arms them.  The long press of a touch
// screen and the right button open the control's menu in any mode.
const mapped = (e) => e.target.closest?.("[data-map]");
let press = null, swallow = false;
for (const main of [$("mixer"), $("arrange")]) {
main.addEventListener("pointerdown", (e) => {
  swallow = false;
  const n = mapped(e);
  if (!n) return;
  if (app.learn.mode && e.button === 0) {
    e.preventDefault();
    e.stopPropagation();
    swallow = true;
    app.learn.arm(n.dataset.map);
  } else if (e.pointerType !== "mouse" && e.isPrimary) {
    const at = { x: e.clientX, y: e.clientY };
    press = { at, timer: setTimeout(() => { press = null; swallow = true; controlMenu(n.dataset.map, at); }, 600) };
  }
}, true);
const endPress = (e) => { if (press && (e.type !== "pointermove" || Math.hypot(e.clientX - press.at.x, e.clientY - press.at.y) > 8)) { clearTimeout(press.timer); press = null; } };
for (const t of ["pointermove", "pointerup", "pointercancel"]) main.addEventListener(t, endPress, true);
main.addEventListener("click", (e) => { if (swallow) { swallow = false; e.preventDefault(); e.stopPropagation(); } }, true);
main.addEventListener("wheel", (e) => { if (app.learn.mode && mapped(e)) e.stopPropagation(); }, true);
main.addEventListener("keydown", (e) => {
  swallow = false;
  const n = mapped(e);
  if (n && app.learn.mode && (e.key === "Enter" || e.key === " ")) { e.preventDefault(); e.stopPropagation(); app.learn.arm(n.dataset.map); }
  else if (n && (e.key === "ContextMenu" || (e.key === "F10" && e.shiftKey))) { e.preventDefault(); controlMenu(n.dataset.map, n); }
}, true);
main.addEventListener("contextmenu", (e) => {
  const n = mapped(e);
  if (!n) return;
  e.preventDefault();
  if (e.pointerType !== "touch") controlMenu(n.dataset.map, { x: e.clientX, y: e.clientY });
});
}

function controlMenu(key, at) {
  const m = app.store.mapByKey.get(key), l = app.store.midi.learn, armed = l && paramKey(l) === key;
  menu(at, [
    app.store.targetName(keyTarget(key)),
    armed ? ["Cancel MIDI learn", () => app.learn.cancel()] : ["Learn MIDI", () => app.learn.arm(key)],
    m && [`Remove mapping (CC ${m.cc} ch ${m.channel + 1})`, () => app.run("midi.unmap", keyTarget(key), "Remove mapping")],
    app.store.isEdited(key) && ["Back to the recorded value", () => app.run("take.reset", keyTarget(key), "Back to the recorded value")],
  ]);
}

document.addEventListener("keydown", (e) => {
  if (e.key === "Escape" && !e.defaultPrevented && !e.isComposing && !e.target.isContentEditable &&
      !e.target.closest?.("input, select, textarea, dialog, .popover") && !document.querySelector("dialog[open]")) {
    if (app.store.midi.learn) app.learn.cancel(); else if (app.learn.mode) app.learn.setMode(false);
    else if (document.body.classList.contains("drawer") && app.panel.isOpen) app.panel.open(false);
    else if (app.fx.isOpen && (app.views.current === "mixer" || app.arrange.sel.empty)) app.fx.escape(e);   // in the arrangement after its selection
  }
  // T: LIVE / TAKE.  Tab (or V) switches between the mixer and the arrangement in a take and while recording;
  // in LIVE, which is the mixer only, Tab does nothing.  In a field, a dialog or a menu Tab stays the way from
  // control to control, and Shift + Tab is that everywhere; so is Tab in the insert editor (inserts.js).  The
  // arrangement's own keys work where no control wants them.
  if (e.key === "Tab" && !e.shiftKey && !e.ctrlKey && !e.metaKey && !e.altKey && !document.querySelector("dialog[open]")
      && !e.target.closest?.("input, select, textarea, dialog, .popover")) {
    e.preventDefault();
    if (!e.repeat && !app.views.live) app.views.toggle();
    return;
  }
  const nativeEditing = e.target.isContentEditable || e.target.closest?.("input, select, textarea, dialog, .popover");
  const appKeys = !e.defaultPrevented && !e.isComposing && !nativeEditing && !document.querySelector("dialog[open]");
  if (appKeys && !e.altKey && (e.ctrlKey || e.metaKey)) {
    const key = e.key.toLowerCase();
    if (key === "z" || key === "y") {
      e.preventDefault();
      if (!e.repeat) app.stepHistory(key === "y" || e.shiftKey);
      return;
    }
  }
  if (appKeys && app.views.current === "arrange" && !app.learn.mode && app.arrange.sel.key(e)) { e.preventDefault(); return; }
  const typing = e.target.closest?.("input, select, textarea, dialog, .popover, [role=slider]");
  if (!typing && !e.ctrlKey && !e.metaKey && !e.altKey && !document.querySelector("dialog[open]")) {
    if ((e.key === "v" || e.key === "V") && !e.repeat) { e.preventDefault(); app.views.toggle(); return; }
    if ((e.key === "t" || e.key === "T") && !e.repeat) { e.preventDefault(); app.modes.toggle(); return; }
    if (app.views.current === "arrange" && app.arrange.key(e)) { e.preventDefault(); return; }
  }
  // Space plays and stops a take; it never ends a recording.
  if (e.key === " " && !e.repeat && e.target === document.body && app.client.link === "synced") {
    e.preventDefault();
    const t = app.store.transport;
    if (t.state === "playing") $("stop").click(); else if (t.state === "stopped" && t.take) $("play").click();
  }
});

// ---- the connection

let linkBefore = "";
const LINK = {
  connecting: ["Connecting…", "warn"], synced: ["Connected", "on"], quiet: ["Daemon not answering", "warn"],
  lost: ["Not connected", "warn"], incompatible: ["Other version", "warn"],
};
function showLink(link) {
  // the take list is not among the messages sent on connect (PROTOCOL.md 3): ask for it
  if (link === "synced" && linkBefore !== "quiet") { app.client.call("takes.get").catch(() => {}); app.arrange?.refresh(); }
  linkBefore = link;
  const [text, cls] = LINK[link], rec = app.store.transport.state === "recording";
  $("link").className = `badge ${cls}`;
  setText($("linkText"), text);
  // the status lives in the side panel: a closed panel still says when something is wrong
  $("menu").classList.toggle("linkwarn", cls === "warn");
  document.body.classList.toggle("offline", link !== "synced" && link !== "quiet");
  const usable = link === "synced" || link === "quiet";
  for (const id of ["mixer", "arrange", "controlsBox", "tabs", "fxEditor"]) $(id).inert = !usable;
  $("banner").hidden = usable || (link === "connecting" && !app.store.state);
  setText($("banner"), link === "incompatible"
    ? `The daemon speaks protocol ${app.store.hello?.proto}, this page another one. Reload the page.`
    : `Connection to the daemon lost: trying again…${rec ? " It was recording and goes on recording as long as it runs." : ""}`);
  app.arrange?.exportAudio.linkChanged(link);
  app.fx?.linkChanged(link);
  if (link !== "synced") closePopover();
  if (app.transport && app.store.state) app.transport.update();
  showHistory();
  app.panel?.log(text, usable ? "info" : "warning");
}

let limitsSeen = "", shapeSeen = "", insertsSeen = "", diskWarned = false;
function onMessage(r, m) {
  const { store, controls, mixer, transport, panel, learn, arrange, modes } = app;
  controls.changed(r.keys);
  if (["state", "session_history", "history", "transport"].includes(m.op)) showHistory();
  switch (m.op) {
    case "hello": {
      const l = JSON.stringify(m.limits);
      if (limitsSeen && limitsSeen !== l) mixer.clear();               // tapers and ranges are built into the controls
      limitsSeen = l;
      setText($("version"), m.version);
      shapeSeen = "";                                                  // a new connection: everything is drawn again
      app.fx.hello();
      panel.log(`breadmixd ${m.version}, connection ${m.client}`);
      break;
    }
    case "state": {
      // The daemon answers every change of an insert with a whole state, up to 30 a second while a knob of
      // the insert editor turns: a state that differs from the last one in its inserts alone updates them only.
      const shape = JSON.stringify(m, (k, v) => (k === "inserts" || k === "rev" ? undefined : v));
      const inserts = JSON.stringify([m.master?.inserts, ...m.tracks.map((x) => x.inserts), ...m.buses.map((x) => x.inserts)]);
      const only = shape === shapeSeen && inserts !== insertsSeen && mixer.strips.size > 0;
      shapeSeen = shape;
      insertsSeen = inserts;
      if (only) { mixer.inserts(); app.fx.update(); arrange.inserts(); break; }
      mixer.update(m);
      app.fx.update();
      arrange.update(m);
      panel.session();
      panel.audio();
      panel.midi();
      panel.takes();
      transport.title = "";
      transport.text = "";
      break;
    }
    case "param":
      if (m.p === "mute" || m.p === "solo") { mixer.solo(); arrange.dirty = true; }
      break;
    case "take_mix": case "take_param":
      if (store.mode === "take" && (m.op === "take_mix" || m.p === "mute" || m.p === "solo")) { mixer.solo(); arrange.dirty = true; }
      modes.update();
      break;
    case "insert.meter": app.fx.meter(m); break;
    case "arrange": arrange.message(m); break;
    case "exports": arrange.exportAudio.jobs.message(m); break;
    case "transport": transport.update(); modes.update(); mixer.solo(); arrange.lanes(); arrange.transport(); panel.takes(); if (store.state) { panel.session(); panel.audio(); } break;
    case "midi": controls.tagAll(); panel.midi(); learn.show(); break;
    case "devices": if (store.state) { panel.audio(); mixer.update(store.state); } panel.midi(); controls.tagAll(); break;
    case "status": {
      transport.status();
      panel.status();
      const left = m.disk.seconds_left, low = left != null && left < 600;
      if (low && !diskWarned) toast("Less than ten minutes of recording fit on the disk", "warning", 15000);
      diskWarned = low;
      break;
    }
    case "takes": transport.takes(); modes.update(); panel.takes(); arrange.transport(); break;
    case "sessions": panel.onSessions?.(m); break;
    case "dirs": app.onDirs?.(m); break;
    case "notice": toast(m.msg, m.level); break;
  }
}

async function boot() {
  let connect = () => new WebSocket(`${location.protocol === "https:" ? "wss" : "ws"}://${location.host}/ws`);
  if (query.get("mock") === "1") {                                     // the only place that knows about the test aid
    const { MockServer } = await import("./mock.js");
    const num = (k, d) => (query.has(k) ? Number(query.get(k)) : d);
    app.mock = new MockServer({ tracks: num("tracks", 8), buses: num("buses", 2), groups: num("groups", 0), session: num("session", 1) === 1, engine: num("engine", 1) === 1 });
    connect = () => app.mock.socket();
    app.fetch = (path, init) => app.mock.fetch(path, init);
    $("mockTag").hidden = false;
    window.breadmix = app;                                             // for tests/web/browser.mjs
  }
  if (query.get("test") === "1") window.breadmix = app;                // for tests/web/arrange.mjs
  app.client = new Client({
    connect, store: app.store,
    on: {
      message: onMessage, link: showLink,
      meters: (f) => { app.mixer.frame(f); app.arrange.frame(f); app.transport.position(f); },
      error: (e, op) => { toast(`${op === "param" ? "A control could not be set" : "The daemon reports"}: ${e.message}`, "error"); },
    },
  });
  app.controls = new Controls(app.client, app.store);
  app.fx = new Inserts(app);
  app.mixer = new Mixer(app);
  app.panel = new Panel(app);
  app.transport = new Transport(app);
  app.arrange = new Arrange(app);
  app.views = new Views(app);
  app.modes = new Modes(app);
  $("addTrack").onclick = () => app.run("track.add", { channels: 1 }, "Add track");
  $("addBus").onclick = () => app.run("bus.add", {}, "Add bus");
  app.groups = new Groups(app);
  $("addGroup").onclick = () => app.groups.create();
  // mute and solo of this page change what is dimmed too
  const set = app.controls.set.bind(app.controls);
  app.controls.set = (key, v, from, gesture) => { set(key, v, from, gesture); if (app.store.mode === "take") app.modes.update(); if (key.endsWith(":mute") || key.endsWith(":solo")) { app.mixer.solo(); app.arrange.dirty = true; } };

  let last = performance.now();
  const loop = (now) => {
    const dt = Math.min(100, Math.max(0, now - last));
    last = now;
    app.controls.tick(dt);
    app.mixer.tick(now, dt);
    app.fx.tick(now);
    app.arrange.tick(now, dt);
    app.transport.draw();
    requestAnimationFrame(loop);
  };
  requestAnimationFrame(loop);
  showLink("connecting");
  app.client.start();
}

boot();
