// The folder picker: the folders of the daemon's disk (dir.list), not those of the machine the
// browser runs on.  Minimal on purpose: walk down by a click, up by "Up", or type a path.

import { btn, dialog, el, setText } from "./ui.js";

// Resolves with the absolute path chosen, or undefined when cancelled.
//   start    the folder to begin in; undefined = the sessions folder (or home while there is none)
//   ok       the label of the button that takes the folder shown
//   pick     a click on a session in the list takes it at once (for opening one)
export function pickFolder(app, { title = "Choose a folder", start, ok = "Choose this folder", hint = "", pick = false } = {}) {
  return dialog(title, (body, close, form) => {
    const path = el("input"), list = el("div", "sesslist folders"), err = el("div", "derr");
    const up = btn("btn", "Up", () => shown?.parent && go(shown.parent), "The folder above");
    const home = btn("btn", "Home", () => go(shown?.home || "/"), "Your home folder on the daemon's machine");
    const take = btn("btn primary", ok);
    let shown = null, busy = false;
    path.placeholder = "/absolute/path";
    path.spellcheck = false;
    path.setAttribute("aria-label", "Folder");
    take.type = "submit";
    take.disabled = true;

    const go = async (p) => {
      if (busy) return;
      busy = true;
      list.classList.add("busy");
      setText(err, "");
      try { await app.client.call("dir.list", p === undefined ? {} : { path: p }); }
      catch (x) {
        busy = false;
        list.classList.remove("busy");
        if (!shown && p !== undefined) { go(); return; }               // the start is not there (yet): the daemon's choice
        setText(err, x.message);
        path.value = shown?.path ?? "";
      }
    };
    app.onDirs = (m) => {
      busy = false;
      list.classList.remove("busy");
      shown = m;
      path.value = m.path;
      up.disabled = !m.parent;
      take.disabled = false;
      const at = (name) => (m.path === "/" ? `/${name}` : `${m.path}/${name}`);
      list.replaceChildren(...(m.dirs.length ? m.dirs.map((d) => {
        const b = btn(`slotrow folder${d.session ? " session" : ""}`, "", () => (d.session && pick ? close(at(d.name)) : go(at(d.name))), at(d.name));
        b.append(el("span", "slotname", d.name), el("span", "slotsum", d.session ? (pick ? "session: open it" : "session") : ""));
        return b;
      }) : [el("div", "pempty", "No folders in here.")]), ...(m.more ? [el("div", "pempty", "More folders than are shown: type the path.")] : []));
      list.scrollTop = 0;
    };

    path.addEventListener("keydown", (e) => {
      if (e.key !== "Enter") return;
      e.preventDefault();
      const p = path.value.trim();
      if (p.startsWith("/")) go(p); else setText(err, "A path from the top: it begins with /");
    });
    form.addEventListener("submit", () => {
      if (shown && !busy && path.value.trim() === shown.path) close(shown.path);
      else if (path.value.trim().startsWith("/")) go(path.value.trim());
    });
    body.append(el("div", "pathrow", path, up, home), list);
    if (hint) body.append(el("div", "hint", hint));
    body.append(err);
    form.append(el("div", "dbtns", btn("btn", "Cancel", () => close()), take));
    go(start);
  }).then((v) => { app.onDirs = null; return v; });
}
