// Slot numbers belong to the session. Hiding a hole must not renumber the chain.
import { btn, el, setTitle } from "./ui.js";

export function insertPositions(store, t, id) {
  const used = [], limit = store.limits.inserts;
  let hole = -1;
  for (let i = 0; i < limit; i++) {
    if (store.insert(t, id, i)) used.push(i);
    else if (hole < 0) hole = i;
  }
  const end = (used.at(-1) ?? -1) + 1;
  // Append by default; at the end of the address range reuse an earlier hole.
  return { used, add: end < limit ? end : hole };
}

// A compact native chooser: no row of numbered buttons to fit on a phone.
export class InsertSlotChooser {
  constructor(root, open) {
    this.select = el("select", "fxposition");
    this.select.setAttribute("aria-label", "Insert slot");
    this.select.addEventListener("change", () => open(Number(this.select.value)));
    this.add = btn("fxnavadd", "+", (e) => open(this.next, e.detail === 0));
    this.add.setAttribute("aria-label", "Add insert");
    root.append(this.select, this.add);
  }

  update(store, t, id, slot) {
    const { used, add } = insertPositions(store, t, id);
    const choices = used.includes(slot) ? used : [...used, slot].sort((a, b) => a - b);
    const entries = choices.map((i) => {
      const x = store.insert(t, id, i);
      return [i, `${i + 1} · ${x ? store.fx.get(x.type)?.label ?? x.type : "Empty"}`];
    });
    const sig = JSON.stringify(entries);
    if (sig !== this.sig) {
      this.sig = sig;
      this.select.replaceChildren(...entries.map(([i, label]) => new Option(label, i)));
    }
    if (this.select.value !== String(slot)) this.select.value = String(slot);
    this.next = add;
    this.add.hidden = add < 0 || add === slot;
    setTitle(this.add, `Add insert at slot ${add + 1}`);
  }
}
