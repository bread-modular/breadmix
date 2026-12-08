// LIVE / TAKE: with no take selected the page is LIVE, with one it is in that take.
//
// LIVE is the mixer and nothing else: the tracks are their inputs.  In a take the tracks are
// what was recorded, and the controls are the take's mix: the recorded faders, pans, sends,
// mutes and solos at the transport's position, and the edits made to them afterwards.  A take
// that is being recorded is selected too, but its mix is the live one: that is what it records.
//
// The selection is the daemon's (take.select; 0 = none), so every page is in the same mode.

import { $, setText, setTitle } from "./ui.js";

export class Modes {
  constructor(app) {
    this.app = app;
    this.last = 0;                                   // the take that was selected before LIVE
    $("modeLive").onclick = () => this.show("live");
    $("modeTake").onclick = () => this.show("take");
    $("takeReset").onclick = () => app.run("take.reset", {}, "Back to the recorded mix");
    this.update();
  }

  // The selected take; while recording, the new one.
  get selected() { const t = this.app.store.transport; return t.state === "recording" ? t.recording_take : t.take; }
  get current() { return this.selected ? "take" : "live"; }
  toggle() { this.show(this.current === "live" ? "take" : "live"); }
  // What TAKE goes to: the take from before, or the newest.
  #back() {
    const list = this.app.store.takes.filter((k) => !k.recording).map((k) => k.take);
    return list.includes(this.last) ? this.last : Math.max(0, ...list);
  }

  async show(mode) {
    const { store, run } = this.app;
    if (mode === this.current || store.transport.state !== "stopped") return;
    if (mode === "live") await run("take.select", { take: 0 }, "Live");
    else if (this.#back()) await this.openTake(this.#back());
  }

  // A take was chosen: it is the one that plays, and its mix is shown.
  async openTake(take) {
    const { store, run } = this.app;
    if (take !== store.transport.take && !(await run("take.select", { take }, "Take"))) return false;
    for (let i = 0; i < 40 && store.transport.take !== take; i++) await new Promise((r) => setTimeout(r, 25));      // the ack comes before the `transport`
    return store.transport.take === take;
  }

  // Whose values the controls show.
  #values(mode, take) {
    const { store, client, controls, mixer, arrange } = this.app;
    if (mode === store.mode && take === this.mixTake) return;
    document.activeElement?.closest?.(".vbox")?.querySelector("input").blur();      // what is being typed belongs to the mix it was typed in
    if (mode !== store.mode) client.letGo();
    store.mode = mode;
    this.mixTake = take;
    controls.refreshAll();
    mixer.solo();
    arrange.dirty = true;
  }

  // After every message that says something about the transport, the takes or the take's mix.
  update() {
    const { store, views } = this.app, t = store.transport, live = this.current === "live", rec = t.state === "recording", n = store.edited.size;
    if (t.take) this.last = t.take;
    const on = !live && !rec;
    this.#values(on ? "take" : "live", on ? t.take_instance ?? t.take : 0);
    if (store.state) views.mode(live, rec);          // not before the daemon has said what is selected
    document.body.classList.toggle("takemode", on);
    for (const [id, sel] of [["modeLive", live], ["modeTake", !live]]) { $(id).classList.toggle("sel", sel); $(id).setAttribute("aria-pressed", sel); }
    $("modeLive").disabled = t.state !== "stopped";
    setTitle($("modeLive"), rec ? "Can't go to LIVE while recording: stop first" : t.state === "playing" ? "Can't go to LIVE while playing: stop first"
      : "The mixer with the live inputs (T)");
    $("modeTake").disabled = live && !this.#back();
    setTitle($("modeTake"), rec ? `Take ${t.recording_take} is being recorded` : !live ? `Take ${t.take}: as recorded, with your changes (T)`
      : this.#back() ? `Back to take ${this.#back()} (T)` : "There is no take yet");
    $("takeBar").hidden = !on;
    if (!on) return;
    const title = store.takeName(t.take);
    setText($("takeBarText"), n ? `${title}: ${n} change${n === 1 ? "" : "s"} to the recorded mix` : `${title}: the recorded mix`);
    const muted = store.muted.size;
    setText($("takeBarHint"), !t.automation ? "AUTOMATION is off: the take plays through the live mix, and the controls are the live ones"
      : muted ? `${muted} automation lane${muted === 1 ? " is" : "s are"} muted: ${muted === 1 ? "its control is" : "their controls are"} the live one${muted === 1 ? "" : "s"}`
      : "Changes here are kept with the take and heard when it plays");
    $("takeBarHint").classList.toggle("warn", !t.automation || muted > 0);
    $("takeReset").disabled = n === 0;
  }
}
