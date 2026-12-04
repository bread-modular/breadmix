// The arrangement’s Export Audio dialog. Audio rendering and files stay on the daemon.

import { ExportJobs } from "./export_jobs.js";
import { fmtTime } from "./levels.js";
import { $, btn, el, fillSelect, setText, setTitle } from "./ui.js";

function field(name, id, description) {
  const label = el("label", "", name), select = el("select", "vsel");
  select.id = id;
  label.htmlFor = id;
  if (description) select.setAttribute("aria-describedby", description.id);
  return [el("div", "export-field", label, select, description), select];
}

export class AudioExport {
  constructor(view) {
    this.view = view;
    const { app } = view;
    this.jobs = new ExportJobs({
      get: (path, init) => (app.fetch ?? fetch)(path, init),
      call: (op, members) => app.client.call(op, members),
      session: () => view.dir,
      changed: () => this.changed(),
    });
    this.button = $("arrExport");
    this.button.onclick = () => this.open();
    const dialog = this.dialog = el("dialog", "audio-export"), title = el("h2", "dtitle", "Export Audio");
    dialog.id = "exportAudio";
    dialog.tabIndex = -1;   // Firefox otherwise makes the modal itself a Tab stop after each field
    title.id = "exportTitle";
    this.button.setAttribute("aria-controls", dialog.id);
    dialog.setAttribute("aria-labelledby", title.id);
    this.take = el("p", "dtext");
    this.take.id = "exportTake";
    dialog.setAttribute("aria-describedby", this.take.id);
    const rangeHint = el("p", "dtext"), trackHint = el("p", "dtext");
    rangeHint.id = "exportRangeHint";
    trackHint.id = "exportTrackHint";
    const formatHint = this.formatHint = el("p", "dtext");
    formatHint.id = "exportFormatHint";
    const [formatField, format] = field("Format", "exportFormat", formatHint);
    const [rangeField, range] = field("Time range", "exportRange", rangeHint);
    const [outputField, output] = field("Output", "exportOutput", trackHint);
    this.format = format;
    this.range = range;
    this.output = output;
    this.rangeHint = rangeHint;
    this.trackHint = trackHint;
    fillSelect(format, [["wav", "WAV"], ["mp3", "MP3", true]], "wav");
    format.autofocus = true;
    this.availability = el("p", "dtext");
    this.availability.setAttribute("role", "status");
    this.status = el("p", "dtext");
    this.status.setAttribute("role", "status");
    this.error = el("p", "dtext export-error");
    this.error.setAttribute("role", "alert");
    this.downloads = el("ul", "export-downloads");
    this.dismiss = btn("btn", "Close", () => dialog.close());
    this.submit = btn("btn primary", "Export");
    this.submit.type = "submit";
    const form = el("form", "dbox", title, this.take, el("div", "dfields", formatField, rangeField, outputField),
      el("div", "", this.availability, this.status, this.error, this.downloads), el("div", "dbtns", this.dismiss, this.submit));
    form.addEventListener("submit", (e) => { e.preventDefault(); this.#start(); });
    form.addEventListener("change", () => this.changed());
    dialog.addEventListener("close", () => {
      if (dialog.open) return;
      dialog.remove();
      const focus = this.view.root.hidden ? $("viewMixer") : this.button.disabled ? $("take") : this.button;
      focus.focus({ preventScroll: true });
    });
    dialog.append(form);
  }

  #unavailable() {
    const { take, app } = this.view;
    if (app.store.transport.state === "recording" || take?.live) return "Audio cannot be exported while recording.";
    if (!app.store.state?.session.open || !take) return "Choose a finished take to export.";
    if (this.view.layoutDir !== this.view.dir) return "Waiting for this session’s take to load.";
    if (take.unfinished) return "This take is unfinished.";
    if (!take.length || !take.tracks.length) return "This take has no recorded audio.";
    return "";
  }

  #context() {
    const { dir, take, sel } = this.view, ids = sel.ids();
    const from = Math.max(0, Math.floor(sel.from / take.scale)), to = Math.min(take.length, Math.ceil(sel.to / take.scale));
    const range = ids.length && to > from ? [from, to] : null;
    const track = ids.length === 1 ? { id: ids[0], name: this.view.heads.get(`track:${ids[0]}`)?.model.name ?? `Track ${ids[0]}` } : null;
    return { key: JSON.stringify([dir, take.take, take.start_ms]), take: take.take, length: take.length, rate: take.rate, range, track };
  }

  // While an export runs, its dialog can be closed and reopened without losing the job.
  changed() {
    const why = this.#unavailable();
    this.button.disabled = !!why && !this.busy;
    setTitle(this.button, this.busy ? "Export in progress" : why || "Export audio from this take");
    if (this.dialog.open && !this.busy) this.#syncSubmit();
  }

  linkChanged(link) {
    if (link === "synced" && (this.dialog.open || this.busy)) this.jobs.refresh();
    this.changed();
  }

  #syncSubmit() {
    const mp3 = this.jobs.info?.formats?.mp3, available = mp3?.available === true;
    fillSelect(this.format, [["wav", "WAV"], ["mp3", "MP3", !available]], this.format.value || "wav");
    setText(this.formatHint, available ? (mp3.encoder ? `MP3 encoder: ${mp3.encoder}` : "") :
      this.jobs.info ? "MP3 encoding is not available on this server." : "");
    const blocked = this.#blocked();
    setText(this.availability, blocked);
    this.submit.disabled = !!blocked;
  }

  #blocked() {
    const why = this.#unavailable();
    if (why) return why;
    if (this.view.root.inert) return "Reconnect to the daemon to export audio.";
    const { info, problem } = this.jobs;
    if (!info) return problem || "Checking audio export availability…";
    const { renderer, available } = info;
    if (renderer === false || available === false || renderer?.available === false) {
      return renderer?.reason || "Audio rendering is not available on this server.";
    }
    if (this.format.value === "mp3" && !info.formats?.mp3?.available) return "Choose WAV to export without an MP3 encoder.";
    const now = this.#context(), before = this.context;
    if (now.key !== before.key || now.length !== before.length ||
        (this.range.value === "selection" && String(now.range) !== String(before.range)) ||
        (this.output.value === "track" && now.track?.id !== before.track?.id)) {
      return "The take or selection changed. Close and reopen Export Audio to try again.";
    }
    return "";
  }

  open() {
    if (this.dialog.open) return;
    if (!this.busy) {
      if (this.#unavailable()) return;
      const c = this.#context();
      if (this.context?.key !== c.key) { this.status.textContent = ""; this.downloads.replaceChildren(); }
      this.context = c;
      this.take.textContent = `Take ${c.take}`;
      this.format.value = "wav";
      fillSelect(this.range, [["entire", "Entire take"], ["selection", "Selected time range", !c.range]],
        c.range && (c.range[0] > 0 || c.range[1] < c.length) ? "selection" : "entire");
      this.rangeHint.textContent = c.range ? `${fmtTime(c.range[0], c.rate)} to ${fmtTime(c.range[1], c.rate)}` : "Select a time range in the arrangement to use it here.";
      fillSelect(this.output, [["master", "Master only"], ["stems", "All stems"], ["track", "Selected track only", !c.track]], "master");
      this.trackHint.textContent = c.track ? `Selected track: ${c.track.name}` : "Select exactly one recorded track to export it on its own.";
      this.error.textContent = "";
      this.#syncSubmit();
    }
    document.body.append(this.dialog);
    this.dialog.showModal();
    if (!this.busy) { this.jobs.refresh(); this.#syncSubmit(); }
  }

  async #start() {
    if (this.busy) return;
    const blocked = this.#blocked();
    if (blocked) { this.#syncSubmit(); return; }
    const c = this.context, format = this.format.value, output = this.output.value;
    const range = this.range.value === "selection" ? c.range : null;
    const track = output === "track" ? c.track?.id : undefined;
    // Do not silently turn an unavailable range or track into a full take/master export.
    if (!this.range.selectedOptions.length || this.range.selectedOptions[0].disabled ||
        !this.output.selectedOptions.length || this.output.selectedOptions[0].disabled || !["wav", "mp3"].includes(format)) return;
    this.error.textContent = "";
    this.status.textContent = "Exporting audio…";
    this.downloads.replaceChildren();
    this.busy = true;
    this.dismiss.focus();
    this.#lock(true);
    try {
      const files = await this.jobs.start({ take: c.take, format, output, range, track }, (text) => setText(this.status, text));
      if (!files?.length) throw new Error("The export returned no downloadable files.");
      this.downloads.replaceChildren(...files.map(({ name, filename, url, clipped }) => {
        const target = new URL(url, location.href);
        if (!url || target.origin !== location.origin || target.username || target.password ||
            !["http:", "https:"].includes(target.protocol)) throw new Error("The export returned an invalid download link.");
        name = name || filename || decodeURIComponent(target.pathname.split("/").at(-1)) || `take-${c.take}.${format}`;
        const link = el("a", "", `Download ${name}`);
        link.href = target.href;
        link.download = name;
        return el("li", "", link, clipped ? " (clipped)" : null);
      }));
      this.status.textContent = "Export ready.";
    } catch (err) {
      this.status.textContent = "";
      this.error.textContent = `Export failed: ${err?.message || "Please try again."}`;
    } finally {
      this.busy = false;
      this.#lock(false);
    }
  }

  #lock(busy) {
    for (const select of [this.format, this.range, this.output]) select.disabled = busy;
    if (busy) this.submit.disabled = true;
    else this.#syncSubmit();
    this.changed();
  }
}
