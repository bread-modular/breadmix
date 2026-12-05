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

// The header navigates real slot addresses. Only the separate picker edits the chain.
export class InsertSlotChooser {
  constructor(root, open) {
    this.root = root;
    this.open = open;
    this.buttons = [];
    const turn = (delta) => {
      const first = this.pages[this.page + delta]?.[0];
      if (first) { open(Number(first.value)); first.focus({ preventScroll: true }); }
    };
    this.prev = btn("fxnavpage", "‹", () => turn(-1), "Previous insert page");
    this.more = btn("fxnavpage", "›", () => turn(1), "Next insert page");
    for (const b of [this.prev, this.more]) b.setAttribute("aria-label", b.title);
    this.add = btn("fxnavadd", "+", (e) => open(this.next, e.detail === 0));
    this.add.setAttribute("aria-label", "Add insert");
    root.append(this.prev, this.more, this.add);
    root.addEventListener("keydown", (e) => {
      if (e.target.tagName !== "BUTTON" || !["Enter", " "].includes(e.key)) return;
      e.preventDefault();
      if (!e.repeat) e.target.click();
    });
    new ResizeObserver(() => this.layout()).observe(root);
  }

  update(store, t, id, slot) {
    const { used, add } = insertPositions(store, t, id);
    const choices = used.includes(slot) ? used : [...used, slot].sort((a, b) => a - b);
    const entries = choices.map((i) => {
      const x = store.insert(t, id, i);
      return [i, `${i + 1} · ${x ? store.fx.get(x.type)?.label ?? x.type : "Empty"}`];
    });
    const sig = JSON.stringify(entries);
    if (sig === this.sig && slot === this.slot && add === this.next) return;
    if (sig !== this.sig) {
      this.sig = sig;
      this.buttons = entries.map(([i, label]) => {
        const b = btn("fxposition", label, () => this.open(i), label);
        b.value = i;
        return b;
      });
      this.root.replaceChildren(this.prev, ...this.buttons, this.more, this.add);
    }
    this.slot = slot;
    this.next = add;
    this.add.hidden = add < 0 || add === slot;
    setTitle(this.add, `Add insert at slot ${add + 1}`);
    for (const b of this.buttons) {
      const active = Number(b.value) === slot;
      b.classList.toggle("sel", active);
      b.setAttribute("aria-pressed", String(active));
    }
    this.layout();
  }

  layout() {
    if (!this.buttons.length || !this.root.clientWidth) return;
    // Measure the labels only when the chain, selection or available space changes.
    // Keep a single row so a long chain never takes space from the charts.
    for (const b of this.buttons) b.hidden = false;
    const widths = this.buttons.map(b => b.offsetWidth);
    let room = this.root.clientWidth - this.add.offsetWidth;
    const fits = widths.reduce((a, b) => a + b, 0) <= room;
    this.prev.hidden = this.more.hidden = fits;
    room -= this.prev.offsetWidth + this.more.offsetWidth;
    const pages = [[]];
    let used = 0;
    this.buttons.forEach((b, i) => {
      if (used && used + widths[i] > room) { pages.push([]); used = 0; }
      pages.at(-1).push(b);
      used += widths[i];
    });
    this.pages = pages;
    this.page = pages.findIndex(page => page.some(b => Number(b.value) === this.slot));
    for (const [i, page] of pages.entries()) for (const b of page) b.hidden = i !== this.page;
    this.prev.disabled = this.page === 0;
    this.more.disabled = this.page === pages.length - 1;
  }
}
