// Group tracks on the page: whether a group shows its tracks, the dialogs that make a group,
// choose its tracks and rename it, and the menu items of both views.  What a group is, and the
// commands: group_model.js.
//
// Showing or hiding a group's tracks is this page's alone: nothing is sent, nothing is heard
// differently.  It is remembered per session and group, and both views follow it.

import { GROUP_OPS, groupBuses, groupOfTrack, membersOf, membershipChanges, nextGroupName } from "./group_model.js";
import { btn, confirmBox, dialog, el, setText, setTitle, toast } from "./ui.js";

const KEY = "bm-groups";                      // localStorage: "<session dir>#<id>" of the groups whose tracks are hidden
const tracksText = (n) => `${n} track${n === 1 ? "" : "s"}`;

export class Groups {
  constructor(app) {
    this.app = app;
    try { this.shut = new Set(JSON.parse(localStorage.getItem(KEY) || "[]")); } catch { this.shut = new Set(); }
  }

  // ---- showing the tracks

  #key(id) { return `${this.app.store.state?.session.dir ?? ""}#${id}`; }
  isOpen(id) { return !this.shut.has(this.#key(id)); }
  setOpen(id, open) {
    if (open === this.isOpen(id)) return;
    if (open) this.shut.delete(this.#key(id)); else this.shut.add(this.#key(id));
    try { localStorage.setItem(KEY, JSON.stringify([...this.shut].slice(-200))); } catch { /* private mode: for this page only */ }
    const s = this.app.store.state;
    if (s) { this.app.mixer.update(s); this.app.arrange.update(s); }
  }
  toggle(id) { this.setOpen(id, !this.isOpen(id)); }

  // The button that shows and hides a group's tracks, for a strip or a header.  It shows how many
  // there are; aria-controls names the strips it hides (their DOM ids).
  disclosure() {
    const b = btn("gdisc", "");
    let id = 0;
    b.addEventListener("click", (e) => { e.stopPropagation(); this.toggle(id); });
    const show = (group, members, ids) => {
      id = group.id;
      const open = this.isOpen(id), n = members.length, label = n ? `${open ? "Hide" : "Show"} the ${tracksText(n)} of ${group.name}` : `${group.name} has no tracks`;
      setText(b, String(n));
      b.disabled = !n;
      b.classList.toggle("open", open);
      b.setAttribute("aria-expanded", open);
      b.setAttribute("aria-label", label);
      if (ids.length) b.setAttribute("aria-controls", ids.join(" ")); else b.removeAttribute("aria-controls");
      setTitle(b, `${label}: the page only, nothing is heard differently`);
    };
    return { node: b, show };
  }

  // ---- what can be done

  get #state() { return this.app.store.state; }
  get #recording() { return this.app.store.transport.state === "recording"; }
  #refuse() {
    if (this.#recording) { toast("Groups cannot be changed while recording", "warning"); return true; }
    return false;
  }
  get full() { const s = this.#state; return !s || s.buses.length >= this.app.store.limits.buses; }
  #fullText() { return `There are ${this.app.store.limits.buses} buses and groups already: a group takes the place of a bus`; }

  // A new group of these tracks (ids), after the dialog.
  async create(ids = []) {
    if (this.#refuse()) return;
    if (this.full) { toast(this.#fullText(), "warning"); return; }
    await this.#pick({
      title: "New group", ok: "Make group", group: null, checked: new Set(ids),
      hint: "The tracks play through the group's fader, mute, solo and inserts instead of going to the master. Their sends stay as they are.",
      go: async ({ name, tracks }) => { await this.app.client.call(...GROUP_OPS.create(tracks, name)); },
    });
  }

  // Which tracks a group has, after the dialog.
  async edit(id) {
    const g = this.#group(id);
    if (!g || this.#refuse()) return;
    await this.#pick({
      title: `Tracks of ${g.name}`, ok: "Set tracks", group: g, checked: new Set(membersOf(this.#state, id).map((t) => t.id)),
      hint: "A track that is not ticked goes back to the master. A track is in one group at most.",
      go: async ({ tracks }) => { for (const [g, ids] of membershipChanges(this.#state, id, tracks)) await this.app.client.call(...GROUP_OPS.assign(g, ids)); },
    });
  }

  // One track into a group (from any other), or back to the master (group 0).
  join(track, group) {
    if (this.#refuse()) return null;
    const [op, m] = GROUP_OPS.assign(group, [track]), g = this.#group(group);
    return this.app.run(op, m, group ? `Into ${g?.name ?? "the group"}` : "Out of the group");
  }

  async rename(id) {
    const g = this.#group(id);
    if (!g || this.#refuse()) return;
    await dialog(`Rename ${g.name}`, (body, close, form) => {
      const name = el("input"), err = el("div", "derr");
      name.value = g.name;
      name.maxLength = 47;
      name.autofocus = true;
      err.setAttribute("role", "alert");
      body.append(el("label", "fld wide", "Name", name), err);
      const ok = btn("btn primary", "Rename");
      ok.type = "submit";
      form.append(el("div", "dbtns", btn("btn", "Cancel", () => close()), ok));
      form.addEventListener("submit", async () => {
        const n = name.value.trim();
        if (!n) { setText(err, "A name is needed."); return; }
        if (n === g.name) { close(); return; }
        try { await this.app.client.call(...GROUP_OPS.rename(id, n)); close(); } catch (x) { setText(err, x.message); }
      });
      setTimeout(() => name.select(), 0);
    });
  }

  async ungroup(id) {
    const g = this.#group(id);
    if (!g || this.#refuse()) return;
    const n = membersOf(this.#state, id).length;
    const text = `${n ? `Its ${tracksText(n)} go back to the master, as they are.` : "It has no tracks."} The group's fader, inserts and MIDI mappings go with it. Nothing recorded is deleted.`;
    if (await confirmBox(`Ungroup "${g.name}"?`, text, "Ungroup")) {
      const [op, m] = GROUP_OPS.ungroup(id);
      await this.app.run(op, m, "Ungroup");
    }
  }

  #group(id) { return groupBuses(this.#state ?? { buses: [] }).find((b) => b.id === id) ?? null; }

  // ---- menus: [label, action, options] for ui.js menu()

  // A track's: a new group with it, into another group, out of its own.
  trackItems(track) {
    const s = this.#state, rec = this.#recording, t = s.tracks.find((x) => x.id === track);
    if (!t) return [];
    const own = groupOfTrack(s, t), items = [["New group with this track…", () => this.create([track]), { disabled: rec || this.full, title: this.full ? this.#fullText() : "" }]];
    for (const g of groupBuses(s)) if (g.id !== own?.id) items.push([`Into group ${g.name}`, () => this.join(track, g.id), { disabled: rec }]);
    if (own) items.push([`Out of group ${own.name}`, () => this.join(track, 0), { disabled: rec, title: "Back to the master" }]);
    return items;
  }

  // A group's.  rename: what "Rename…" does (the mixer renames on the strip itself).
  // output: what "Width and output…" does (only the mixer's strip has it).
  groupItems(id, rename = () => this.rename(id), output = null) {
    const s = this.#state, g = this.#group(id), rec = this.#recording;
    if (!g) return [];
    const n = membersOf(s, id).length, open = this.isOpen(id);
    return [
      [open ? "Hide its tracks" : "Show its tracks", () => this.toggle(id), { disabled: !n }],
      ["Tracks…", () => this.edit(id), { disabled: rec }],
      output && ["Width and output…", output, { disabled: rec }],
      ["Rename…", rename, { disabled: rec }],
      ["Ungroup…", () => this.ungroup(id), { disabled: rec, danger: true }],
    ];
  }

  // ---- the dialog: a name (new groups) and the tracks, as check boxes

  #pick({ title, ok, group, checked, hint, go }) {
    const s = this.#state;
    return dialog(title, (body, close, form) => {
      const err = el("div", "derr"), list = el("fieldset", "gpick"), boxes = [];
      err.setAttribute("role", "alert");
      let name = null;
      if (!group) {
        name = el("input");
        name.maxLength = 47;
        name.placeholder = nextGroupName(s);
        name.autofocus = true;
        body.append(el("label", "fld wide", "Name", name));
      }
      list.append(el("legend", "", "Tracks"));
      for (const t of s.tracks) {
        const box = el("input"), other = groupOfTrack(s, t);
        box.type = "checkbox";
        box.checked = checked.has(t.id);
        box.value = String(t.id);
        if (!name && boxes.length === 0) box.autofocus = true;
        boxes.push(box);
        const note = other && other.id !== group?.id ? el("span", "gnote", `in ${other.name}`) : null;
        list.append(el("label", "dcheck", box, el("span", "gname", t.name), note));
      }
      if (!s.tracks.length) list.append(el("div", "pempty", "There are no tracks."));
      body.append(list, el("div", "hint", hint), err);
      const okBtn = btn("btn primary", ok);
      okBtn.type = "submit";
      form.append(el("div", "dbtns", btn("btn", "Cancel", () => close()), okBtn));
      let busy = false;
      form.addEventListener("submit", async () => {
        if (busy) return;
        const tracks = boxes.filter((b) => b.checked).map((b) => Number(b.value));
        if (!group && !tracks.length) { setText(err, "Tick the tracks the group is for."); return; }
        busy = true;
        okBtn.disabled = true;
        try { await go({ name: name?.value.trim() || "", tracks }); close(true); }
        catch (x) { setText(err, x.message); }
        finally { busy = false; okBtn.disabled = false; }
      });
    });
  }
}
