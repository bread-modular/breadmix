// Small DOM helpers: elements, toasts, menus, dialogs.

export const $ = (id) => document.getElementById(id);

// el("div", "cls", "text" | child, ...)
export function el(tag, cls = "", ...kids) {
  const n = document.createElement(tag);
  if (cls) n.className = cls;
  for (const k of kids) if (k != null) n.append(k);
  return n;
}

// btn("mini", "Label", onclick, title)
export function btn(cls, label, onclick, title = "") {
  const b = el("button", cls, label);
  b.type = "button";
  if (title) b.title = title;
  if (onclick) b.addEventListener("click", onclick);
  return b;
}

export function select(options, value, onchange, label = "") {
  const s = el("select", "vsel");
  fillSelect(s, options, value);
  if (label) s.setAttribute("aria-label", label);
  if (onchange) s.addEventListener("change", () => onchange(s.value));
  return s;
}

// options: [[value, text, disabled?]]; touches the DOM only if something differs.
export function fillSelect(s, options, value) {
  const sig = JSON.stringify(options);
  if (s.dataset.sig !== sig) {
    s.dataset.sig = sig;
    s.replaceChildren(...options.map(([v, text, off]) => { const o = el("option", "", text); o.value = v; o.disabled = !!off; return o; }));
  }
  if (value !== undefined && s.value !== String(value)) s.value = String(value);
}

export const setText = (n, t) => { if (n.textContent !== t) n.textContent = t; };
export const setTitle = (n, t) => { if (n.title !== t) n.title = t; };

const ICONS = {
  play: '<path d="M3 1.5v9l7-4.5z" fill="currentColor"/>',
  stop: '<rect x="2" y="2" width="8" height="8" fill="currentColor"/>',
  menu: '<path d="M1 2h10M1 6h10M1 10h10"/>',
  close: '<path d="M2 2l8 8M10 2l-8 8"/>',
  start: '<path d="M2 2v8M10 2L5 6l5 4z" fill="currentColor"/>',
};
export function icon(name, size = 12) {
  const s = el("span", "ico");
  s.innerHTML = `<svg width="${size}" height="${size}" viewBox="0 0 12 12" aria-hidden="true">${ICONS[name]}</svg>`;
  return s;
}

// ---- toasts

let toastBox;
export function toast(text, level = "info", ms = level === "error" ? 8000 : 5000) {
  if (!toastBox) { toastBox = el("div"); toastBox.id = "toasts"; toastBox.setAttribute("role", "status"); document.body.append(toastBox); }
  const same = [...toastBox.children].find((t) => t.dataset.text === text);
  if (same) same.remove();
  const t = el("div", `toast ${level}`, text);
  t.dataset.text = text;
  t.onclick = () => t.remove();
  t.title = "Click to dismiss";
  toastBox.append(t);
  while (toastBox.children.length > 4) toastBox.firstChild.remove();
  setTimeout(() => t.remove(), ms);
  document.dispatchEvent(new CustomEvent("bm-log", { detail: { text, level } }));
}

// ---- a menu or small form at a place on the screen

let pop = null;
export function closePopover() { if (pop) { const p = pop; pop = null; p.box.remove(); p.back?.focus?.({ preventScroll: true }); } }

// at: an element (below it) or { x, y }.  fill(box) puts the contents in.
export function popover(at, fill, cls = "") {
  closePopover();
  const box = el("div", `popover ${cls}`);
  pop = { box, back: document.activeElement };
  fill(box);
  document.body.append(box);
  const r = at.getBoundingClientRect ? at.getBoundingClientRect() : { left: at.x, bottom: at.y, top: at.y };
  const w = box.offsetWidth, h = box.offsetHeight, below = r.bottom + 4 + h <= innerHeight - 6;
  box.style.left = `${Math.max(6, Math.min(r.left, innerWidth - w - 6))}px`;
  box.style.top = `${Math.max(6, below ? r.bottom + 4 : Math.min(r.top - 4 - h, innerHeight - h - 6))}px`;
  (box.querySelector("[autofocus]") || box.querySelector("button:not(:disabled), select, input"))?.focus();
  return box;
}
document.addEventListener("pointerdown", (e) => { if (pop && !pop.box.contains(e.target)) closePopover(); }, true);
document.addEventListener("keydown", (e) => {
  if (!pop) return;
  if (e.key === "Escape") { e.stopPropagation(); closePopover(); }
  if ((e.key === "ArrowDown" || e.key === "ArrowUp") && pop.box.classList.contains("menu")) {
    const items = [...pop.box.querySelectorAll("button:not(:disabled)")], i = items.indexOf(document.activeElement);
    items[(i + (e.key === "ArrowDown" ? 1 : items.length - 1) + items.length) % items.length]?.focus();
    e.preventDefault();
  }
}, true);

// items: [label, action, { disabled, danger, title }] or a string (heading)
export function menu(at, items) {
  return popover(at, (box) => {
    for (const it of items) {
      if (!it) continue;
      if (typeof it === "string") { box.append(el("div", "mhead", it)); continue; }
      const [label, action, o = {}] = it, b = btn(`mitem${o.danger ? " danger" : ""}`, label, () => { closePopover(); action(); }, o.title || "");
      b.disabled = !!o.disabled;
      box.append(b);
    }
  }, "menu");
}

// ---- dialogs (the browser's own <dialog>)

// build(body, close) fills the body; returns a promise of what close(value) got.
export function dialog(title, build) {
  return new Promise((resolve) => {
    const d = el("dialog"), form = el("form", "dbox"), body = el("div", "dfields");
    let value;
    const close = (v) => { value = v; d.close(); };
    form.append(el("div", "dtitle", title), body);
    form.addEventListener("submit", (e) => e.preventDefault());
    d.append(form);
    document.body.append(d);
    d.addEventListener("close", () => { d.remove(); resolve(value); });
    d.addEventListener("click", (e) => { if (e.target === d) close(); });
    build(body, close, form);
    d.showModal();
  });
}

export const confirmBox = (title, text, yes, danger = true) => dialog(title, (body, close, form) => {
  body.append(el("p", "dtext", text));
  const ok = btn(`btn ${danger ? "active" : "primary"}`, yes, () => close(true));
  const no = btn("btn", "Cancel", () => close(false));
  no.autofocus = true;
  form.append(el("div", "dbtns", no, ok));
});
