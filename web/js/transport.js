// The transport bar: record, play, stop, the clock, the seek line, the take selector, and
// the compact status numbers at its right end.

import { drag } from "./drag.js";
import { clamp01, fmtLeft, fmtTime, parseTime } from "./levels.js";
import { $, fillSelect, setText, setTitle } from "./ui.js";

export const takeLabel = (t) => `${t.name || `Take ${t.take}`} · ${fmtTime(t.length, t.sample_rate, false)}${t.recovered ? " · repaired" : ""}`;

const FAVICON = (c) => `data:image/svg+xml,${encodeURIComponent(`<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 16 16"><rect width="16" height="16" rx="3" fill="#1a1a19"/><circle cx="8" cy="8" r="5" fill="${c}"/></svg>`)}`;

export class Transport {
  constructor(app) {
    this.app = app;
    this.frame = 0;
    this.seeking = null;
    const { store } = app;
    $("rec").onclick = () => app.run("transport.record", {}, "Record");
    $("play").onclick = () => app.run("transport.play", {}, "Play");
    $("stop").onclick = () => app.run("transport.stop", {}, "Stop");
    $("toStart").onclick = () => this.seekTo(0);
    // off -> on -> off; on with lanes muted ("some") -> on, every lane heard again
    $("auto").onclick = () => (store.automation === "some" ? app.run("lanes.unmute", {}, "Automation")
      : app.run("transport.set", { automation: !store.transport.automation }, "Automation"));
    $("take").onchange = () => app.modes.openTake(Number($("take").value)).then((ok) => { if (!ok) this.takes(); });
    $("takeDel").onclick = () => app.deleteTake(store.transport.take);
    $("soloOff").onclick = () => app.mixer.clearSolo();
    for (const id of ["sCpu", "sXrun", "sDrop", "sDisk", "sEngine"]) $(id).onclick = () => app.panel.show(id === "sEngine" ? "audio" : "status");
    this.#clock();
    this.#seekLine();
    this.favicon = document.querySelector('link[rel="icon"]');
  }

  get rate() { return this.app.store.transport.sample_rate || 48000; }
  get canSeek() { const t = this.app.store.transport; return this.app.client.link === "synced" && t.state !== "recording" && t.take > 0 && t.length > 0; }

  seekTo(frame) {
    if (!this.canSeek) return;
    this.app.run("transport.seek", { frame: Math.round(Math.max(0, Math.min(frame, this.app.store.transport.length))) }, "Seek");
  }

  // ---- messages

  update() {
    const t = this.app.store.transport, rec = t.state === "recording", play = t.state === "playing";
    this.frame = t.frame;
    document.body.classList.toggle("recording", rec);
    document.body.classList.toggle("playing", play);
    $("rec").classList.toggle("active", rec);
    $("play").classList.toggle("on", play);
    setText($("recTag"), rec ? `RECORDING TAKE ${t.recording_take}` : "");
    $("recTag").hidden = !rec;
    $("rec").disabled = t.state !== "stopped";
    $("play").disabled = rec || !t.take;
    $("toStart").disabled = !this.canSeek;
    setTitle($("play"), t.take ? `Play take ${t.take} (Space)` : "Play (Space): no take is selected");
    $("take").disabled = t.state !== "stopped";
    $("takeDel").disabled = t.state !== "stopped" || !t.take;
    this.auto();
    this.seek.setAttribute("aria-disabled", !this.canSeek);
    this.seek.classList.toggle("off", !this.canSeek);
    this.favicon.href = FAVICON(rec ? "#d03b3b" : play ? "#e3a443" : "#8f8e85");
    this.title = "";
    this.takes();
    this.draw();
  }

  // AUTOMATION: what it does depends on where the page is (docs/USER_GUIDE.md, section 8).
  auto() {
    const { store } = this.app, t = store.transport, a = store.automation, b = $("auto"), n = store.muted.size;
    b.classList.toggle("on", a === "on");
    b.classList.toggle("some", a === "some");
    b.setAttribute("aria-pressed", a === "off" ? "false" : a === "on" ? "true" : "mixed");
    b.disabled = t.state === "recording";
    setTitle(b, t.state === "recording" ? "Automation: not used while recording; every move is recorded"
      : a === "some" ? `Automation: on, with ${n} lane${n === 1 ? "" : "s"} muted. Click to hear every lane again`
      : !t.take ? (a === "on" ? "Automation: on. MIDI controllers move the mixer. Click: they no longer do (in LIVE)"
        : "Automation: off. MIDI controllers do not move the mixer in LIVE. Click to let them")
      : a === "on" ? "Automation: a take is heard with the moves it was recorded with. Mute a lane in the arrangement to leave out one parameter"
      : "Automation: off. A take plays with the live mix: the controls are yours, not the recorded moves. Click to hear the recording's moves");
  }

  takes() {
    const { takes, transport: t } = this.app.store, list = takes.map((x) => [x.take, takeLabel(x), x.recording]), chosen = t.state === "recording" ? t.recording_take : t.take;
    if (!chosen) list.unshift([0, takes.length ? "Choose a take" : "No takes"]);
    else if (!takes.some((x) => x.take === chosen)) list.push([chosen, `Take ${chosen}`]);
    fillSelect($("take"), list, chosen);
  }

  status() {
    const s = this.app.store.status;
    if (!s) return;
    const put = (id, text, warn, title) => { const n = $(id); setText(n.lastElementChild, text); n.classList.toggle("warn", !!warn); if (title) setTitle(n, title); };
    put("sCpu", `${Math.round(s.engine.load * 100)} %`, s.engine.load_peak > 0.8, `Time per block: ${(s.engine.load * 100).toFixed(1)} %, peak ${(s.engine.load_peak * 100).toFixed(1)} %`);
    put("sXrun", String(s.engine.xruns), s.engine.xruns > 0, "Dropouts of the clock master since the engine started");
    put("sDrop", String(s.rec.dropped_frames), s.rec.dropped_frames > 0, "Frames the disk did not take in time (they are silence in the files)");
    const left = s.disk.seconds_left;
    put("sDisk", fmtLeft(left), left != null && left < 600, left == null ? "Recording time left: unknown (no session open, or no track armed)" : "Recording time left on this disk with the armed tracks");
    put("sEngine", s.engine.running ? `${+(s.engine.sample_rate / 1000).toFixed(1)} kHz` : "Stopped", !s.engine.running, s.engine.running ? `Engine running: ${s.engine.sample_rate} Hz, blocks of ${s.engine.block_frames}` : "The audio engine is stopped");
    // with the panel closed, the menu button carries a dot for what needs action now (not old xruns)
    $("menu").classList.toggle("statwarn", ["sDisk", "sEngine"].some((id) => $(id).classList.contains("warn")));
  }

  // The position of a meter frame.
  position(f) { if (f.state !== "stopped" && f.state === this.app.store.transport.state) this.frame = f.frame; }

  // ---- drawing, once per animation frame

  draw() {
    const t = this.app.store.transport, at = this.seeking ?? this.frame, text = fmtTime(at, this.rate);
    if (text !== this.text) {
      this.text = text;
      if (this.time.hidden !== true) this.time.textContent = text;
      const sec = text.slice(0, -2), name = this.app.store.state?.session.name;
      const title = t.state === "recording" ? `● REC ${sec}` : t.state === "playing" ? `▶ ${sec}` : name || "";
      if (title !== this.title) { this.title = title; document.title = title ? `${title} – BreadMix` : "BreadMix"; }
    }
    // in steps of half a pixel of a wide window: a long take would else repaint the line for nothing
    const n = t.state === "recording" ? 1 : t.length > 0 ? Math.round(clamp01(at / t.length) * 4000) / 4000 : 0;
    if (n !== this.n) { this.n = n; this.fill.style.transform = `scaleX(${n.toFixed(5)})`; }
  }

  // ---- the clock: click to type a position

  #clock() {
    this.time = $("time");
    this.timeInput = $("timeInput");
    this.time.onclick = () => {
      if (!this.canSeek) return;
      this.timeInput.value = this.text.replace(/\.\d$/, "");
      this.time.hidden = true;
      this.timeInput.hidden = false;
      this.timeInput.focus();
      this.timeInput.select();
    };
    const finish = (apply) => {
      if (this.timeInput.hidden) return;
      const s = parseTime(this.timeInput.value);
      this.timeInput.hidden = true;
      this.time.hidden = false;
      this.time.textContent = this.text;
      if (apply && !Number.isNaN(s)) this.seekTo(s * this.rate);
    };
    this.timeInput.onkeydown = (e) => { e.stopPropagation(); if (e.key === "Enter") finish(true); else if (e.key === "Escape") finish(false); };
    this.timeInput.onblur = () => finish(false);
  }

  // ---- the seek line

  #seekLine() {
    const s = this.seek = $("seek"), tip = $("seekTip");
    this.fill = $("seekFill");
    const frameAt = (e) => { const r = s.getBoundingClientRect(); return clamp01((e.clientX - r.left) / r.width) * this.app.store.transport.length; };
    const show = (e) => {
      if (!this.canSeek) { tip.hidden = true; return; }
      const r = s.getBoundingClientRect();
      tip.hidden = false;
      setText(tip, fmtTime(frameAt(e), this.rate, false));
      tip.style.left = `${Math.max(28, Math.min(e.clientX - r.left, r.width - 28))}px`;
    };
    drag(s, {
      can: () => this.canSeek,
      start: (e) => { s.focus({ preventScroll: true }); this.seeking = frameAt(e); show(e); },
      move: (e) => { this.seeking = frameAt(e); },
      end: (done) => { const f = this.seeking; this.seeking = null; if (done) { this.frame = f; this.seekTo(f); } },
    });
    s.addEventListener("pointermove", show);         // also without a press
    s.addEventListener("pointerleave", () => { if (this.seeking === null) tip.hidden = true; });
    s.addEventListener("keydown", (e) => {
      const step = { ArrowLeft: -5, ArrowRight: 5, PageDown: -60, PageUp: 60 }[e.key];
      if (step) this.seekTo(this.frame + step * this.rate * (e.shiftKey ? 12 : 1));
      else if (e.key === "Home") this.seekTo(0);
      else if (e.key === "End") this.seekTo(this.app.store.transport.length);
      else return;
      e.preventDefault();
    });
  }
}
