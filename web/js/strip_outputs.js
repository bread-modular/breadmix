// The OUTPUTS section of a bus, group or master strip: one line per output ("3+4 Scarlett",
// "Master"), like the rows of INSERTS, and a dashed "+" for another.  A click on a line opens the
// same small form for all of them: the card, left and right.  The model is outputs.js.

import { OUTPUT_OPS, busOutputs, isMaster, masterOutputs, nextOutput, outputMissing, outputText, withOutput } from "./outputs.js";
import { btn, closePopover, el, fillSelect, popover, setText, setTitle, toast } from "./ui.js";

const HINTS = {
  master: "Into the master: its level, mute and effects apply.",
  direct: "Straight to the sound card: the master's level, mute and effects do not reach this output.",
  further: "The master plays here, after its level, mute and effects.",
};

export class StripOutputs {
  constructor(strip) {
    this.strip = strip;
    this.app = strip.app;
    this.rows = [];
    this.list = el("div", "outs");
    this.list.setAttribute("role", "group");
    this.list.setAttribute("aria-label", "Outputs");
    this.none = el("div", "outnone", "no output");
    this.none.title = "It plays nowhere: add an output";
    this.add = btn("outadd", "+", () => this.edit(-1), "Add an output");
    this.add.setAttribute("aria-label", "Add an output");
    // a mono bus says so here: its outputs are one channel each
    this.width = el("span", "owidth");
    this.node = el("div", "sec outputs", el("div", "cap", el("span", "", "Outputs"), this.width), this.list, this.none, this.add);
  }

  get master() { return this.strip.kind === "master"; }
  get mono() { return !this.master && this.strip.model.channels === 1; }
  get limit() { return this.app.store.limits.outputs ?? 4; }
  entries() { return this.master ? masterOutputs(this.app.store.state) : busOutputs(this.strip.model); }
  #cardName(device, card) { return card?.name ?? this.app.store.deviceName(device); }

  update() {
    const { store } = this.app, list = this.entries(), mono = this.mono, who = this.strip.model.name;
    while (this.rows.length < list.length) {
      const i = this.rows.length, text = el("span", "ssub"), b = btn("outrow", "", () => this.edit(i));
      b.append(text);
      this.rows.push({ b, text });
      this.list.append(b);
    }
    while (this.rows.length > list.length) this.rows.pop().b.remove();
    list.forEach((o, i) => {
      const { b, text } = this.rows[i];
      let missing, name, title;
      if (isMaster(o)) {
        missing = false;
        name = "";
        title = `Into the master: click to change`;
      } else {
        const card = store.outputs().find((x) => x.device === o.device);
        name = this.#cardName(o.device, card);
        missing = outputMissing(o, card, mono);
        const ch = mono ? `Output ${o.left + 1}` : `Output L ${o.left + 1}, R ${o.right + 1}`;
        title = `${ch} of ${name}${this.master ? "" : ", not through the master"}${missing ? ": not available now, it is silent" : ""}: click to change`;
      }
      const line = outputText(o, { mono, name });
      setText(text, line);
      b.classList.toggle("tomaster", isMaster(o));
      b.classList.toggle("missing", missing);
      setTitle(b, title);
      b.setAttribute("aria-label", `${who} output ${i + 1}: ${line}${missing ? ", not available" : ""}`);
    });
    setText(this.width, mono ? "mono" : "");
    this.none.hidden = list.length > 0;
    this.add.hidden = list.length >= this.limit;
  }

  // Row `i`, or -1 = a new one.
  edit(i) {
    this.#editOutput(i, this.entries());
  }

  // An output of a bus, group or the master: the interface and its channels.
  #editOutput(i, list) {
    const { store } = this.app, { strip, master, mono } = this;
    if (store.transport.state === "recording") { toast(`${master ? "The master's outputs" : "Buses"} cannot be changed while recording`, "warning"); return; }
    const now = i >= 0 ? list[i] : null, cards = store.outputs();
    // the master is offered to a bus that is not in it yet, and in the row that is it
    const canMaster = !master && (now ? isMaster(now) || !list.some(isMaster) : !list.some(isMaster));
    const others = list.filter((o, k) => k !== i && !isMaster(o));
    let device = now ? now.device : canMaster && !list.length ? "" : cards[0]?.device ?? "";
    popover(i >= 0 ? this.rows[i].b : this.add, (box) => {
      box.append(el("div", "mhead", `${strip.model.name}: ${now ? "output" : "add an output"}`));
      const dev = el("select", "vsel"), outL = el("select", "vsel"), outR = el("select", "vsel");
      dev.setAttribute("aria-label", "Output card");
      outL.setAttribute("aria-label", mono ? "Channel" : "Left output");
      outR.setAttribute("aria-label", "Right output");
      const fldL = el("label", "fld", mono ? "Channel" : "Left", outL), fldR = el("label", "fld", "Right", outR), note = el("div", "hint");
      const options = [];
      if (canMaster) options.push(["", "Master"]);
      for (const o of cards) options.push([o.device, o.name]);
      if (now?.device && !cards.some((o) => o.device === now.device)) options.push([now.device, `${this.#cardName(now.device)} (not available)`]);
      const ok = btn("btn primary", now ? "Set" : "Add", () => {
        const value = device ? { device, left: Number(outL.value), right: mono ? Number(outL.value) : Number(outR.value) } : { device: "", left: 0, right: 0 };
        if (device && (outL.value === "" || (!mono && outR.value === ""))) return;
        closePopover();
        this.#send(i, value, now ? "Output" : "Add output");
      });
      const fill = () => {
        const card = cards.find((o) => o.device === device), n = card?.channels ?? 0, opts = Array.from({ length: n }, (_, c) => [c, `Output ${c + 1}`]);
        const same = now && device === now.device, want = same ? now : card ? nextOutput(others, card, mono) : { left: 0, right: 0 };
        // channels the card does not have now stay what they are until another is chosen
        const withKept = (v) => (same && v >= n ? [...opts, [v, `Output ${v + 1} (not available)`]] : opts);
        const l = withKept(want.left), r = withKept(want.right);
        fillSelect(outL, l.length ? l : [["", "–"]], l.length ? want.left : "");
        fillSelect(outR, r.length ? r : [["", "–"]], r.length ? want.right : "");
        fldL.hidden = !device;
        fldR.hidden = !device || mono;
        ok.disabled = !!device && (!l.length || (!mono && !r.length));
        setText(note, !device ? HINTS.master : master ? HINTS.further : HINTS.direct);
      };
      fillSelect(dev, options.length ? options : [["", "no output card is open"]], device);
      if (!options.length) ok.disabled = true;
      dev.addEventListener("change", () => { device = dev.value; fill(); });
      fill();
      if (!options.length) ok.disabled = true;
      box.append(el("label", "fld", "Card", dev), fldL, fldR, note);
      if (!store.state.engine.running) box.append(el("div", "hint", "The engine is stopped: these are the interfaces of the settings."));
      const remove = now ? btn("btn", "Remove", () => { closePopover(); this.#send(i, null, "Remove output"); }, "Remove this output") : null;
      box.append(el("div", "dbtns", remove, el("span", "grow"), btn("btn", "Cancel", () => closePopover()), ok));
    }, "form");
  }

  // The list with row `i` replaced, removed (value null) or a new one appended (i = -1).
  #send(i, value, what) {
    const list = this.entries();
    if (this.master) {
      const [op, m] = OUTPUT_OPS.master(withOutput(list, i, value));
      return this.app.run(op, m, what);
    }
    const [op, m] = OUTPUT_OPS.bus(this.strip.id, withOutput(list, i, value), this.strip.group);
    return this.app.run(op, m, what);
  }
}
