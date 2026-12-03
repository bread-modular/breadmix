// LIVE / TAKE: which of the two mixes the page shows and edits.
//
// LIVE is the mixer itself: what the inputs go through, what the controllers move and what the
// next take records.  TAKE is the mix of the selected take: the recorded faders, pans, sends,
// mutes and solos at the transport's position, and the edits made to them afterwards.  The
// choice is this page's alone; what is heard is the transport's business.

import { $, setText, setTitle } from "./ui.js";

export class Modes {
  constructor(app) {
    this.app = app;
    $("modeLive").onclick = () => this.show("live");
    $("modeTake").onclick = () => this.show("take");
    $("takeReset").onclick = () => app.run("take.reset", {}, "Back to the recorded mix");
    this.update();
  }

  get current() { return this.app.store.mode; }
  get possible() { const t = this.app.store.transport; return t.take > 0 && t.state !== "recording"; }
  toggle() { this.show(this.current === "live" ? "take" : "live"); }

  show(mode) {
    const { store, client, controls } = this.app;
    if (mode === "take" && !this.possible) mode = "live";
    if (mode !== store.mode) {
      document.activeElement?.closest?.(".vbox")?.querySelector("input").blur();      // what is being typed belongs to the mix it was typed in
      client.letGo();
      store.mode = mode;
      controls.refreshAll();
      this.app.mixer.solo();
      this.app.arrange.dirty = true;
    }
    this.update();
  }

  // A take was chosen: it is the one that plays, and its mix is shown.
  async openTake(take) {
    const { store, run } = this.app;
    if (take !== store.transport.take && !(await run("take.select", { take }, "Take"))) return false;
    for (let i = 0; i < 40 && store.transport.take !== take; i++) await new Promise((r) => setTimeout(r, 25));      // the ack comes before the `transport`
    this.show("take");
    return true;
  }

  // After every message that says something about the transport, the takes or the take's mix.
  update() {
    const { store } = this.app, t = store.transport;
    if (store.mode === "take" && !this.possible) { this.show("live"); return; }
    const on = store.mode === "take", n = store.edited.size;
    document.body.classList.toggle("takemode", on);
    for (const [id, sel] of [["modeLive", !on], ["modeTake", on]]) { $(id).classList.toggle("sel", sel); $(id).setAttribute("aria-pressed", sel); }
    setText($("modeTake"), t.take ? `TAKE ${t.take}` : "TAKE");
    $("modeTake").disabled = !this.possible;
    setTitle($("modeTake"), t.state === "recording" ? "Recording: the live mix is what is recorded"
      : t.take ? `The mix of take ${t.take}: as recorded, with your changes (T)` : "No take is selected");
    $("takeBar").hidden = !on;
    if (!on) return;
    setText($("takeBarText"), n ? `Take ${t.take}: ${n} change${n === 1 ? "" : "s"} to the recorded mix` : `Take ${t.take}: the recorded mix`);
    setText($("takeBarHint"), t.automation ? "Changes here are kept with the take and heard when it plays" : "AUTOMATION is off: the take plays through the live mix, not this one");
    $("takeBarHint").classList.toggle("warn", !t.automation);
    $("takeReset").disabled = n === 0;
  }
}
