// A headless browser driven over WebDriver BiDi (Firefox) or CDP (Chrome/Chromium),
// and a static file server: just enough for tests/web/*.mjs.
// Only Node's own modules; nothing here is part of the product.
import { spawn } from "node:child_process";
import { accessSync, constants } from "node:fs";
import { createServer } from "node:http";
import { mkdtemp, readFile, rm, writeFile } from "node:fs/promises";
import { tmpdir } from "node:os";
import { basename, delimiter, extname, join, normalize } from "node:path";

const TYPES = { ".html": "text/html; charset=utf-8", ".css": "text/css", ".js": "text/javascript", ".svg": "image/svg+xml" };
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

const DEFAULT_BROWSERS = [
  "firefox",
  "/Applications/Firefox.app/Contents/MacOS/firefox",
  "google-chrome",
  "google-chrome-stable",
  "chromium",
  "chromium-browser",
  "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome",
  "/Applications/Chromium.app/Contents/MacOS/Chromium",
];

function findExecutable(name) {
  if (!name) return null;
  if (name.includes("/")) {
    try { accessSync(name, constants.X_OK); return name; } catch { return null; }
  }
  for (const dir of (process.env.PATH || "").split(delimiter)) {
    if (!dir) continue;
    const p = join(dir, name);
    try { accessSync(p, constants.X_OK); return p; } catch { /* next */ }
  }
  return null;
}

export function resolveBrowser(bin) {
  if (bin) return bin;
  const env = process.env.BROWSER || process.env.FIREFOX || process.env.CHROME;
  if (env) return env;
  for (const candidate of DEFAULT_BROWSERS) {
    const found = findExecutable(candidate);
    if (found) return found;
  }
  throw new Error("no browser found: install Firefox or Chrome, or set BROWSER / FIREFOX / CHROME");
}

function isChromeBin(bin) {
  return /chrom|brave|edge/i.test(basename(bin));
}

export async function serve(root) {
  const server = createServer(async (req, res) => {
    const path = new URL(req.url, "http://x").pathname, file = join(root, normalize(path === "/" ? "/index.html" : path));
    try {
      const body = await readFile(file);
      res.writeHead(200, { "Content-Type": TYPES[extname(file)] || "application/octet-stream", "Cache-Control": "no-cache" });
      res.end(body);
    } catch { res.writeHead(404); res.end(); }
  });
  await new Promise((r) => server.listen(0, "127.0.0.1", r));
  return { url: `http://127.0.0.1:${server.address().port}`, close: () => { server.closeAllConnections(); server.close(); } };
}

class Driver {
  async until(code, what = code, ms = 5000) {
    const end = Date.now() + ms;
    for (;;) {
      if (await this.eval(`Boolean((${code}))`)) return;
      if (Date.now() > end) throw new Error(`timeout waiting for: ${what}`);
      await sleep(10);
    }
  }

  // Real input.  at: a selector or [x, y]
  async point(at) {
    if (Array.isArray(at)) return at;
    const p = await this.eval(`(() => {
      const n = document.querySelector(${JSON.stringify(at)}); if (!n) return null;
      let r = n.getBoundingClientRect();
      if (n.closest("#mixer") && !n.contains(document.elementFromPoint(r.x+r.width/2, r.y+r.height/2))) {
        n.scrollIntoView({block:"nearest", inline:"center", behavior:"instant"});
        r = n.getBoundingClientRect();
      }
      return [Math.round(r.x + r.width / 2), Math.round(r.y + r.height / 2)]; })()`);
    if (!p) throw new Error(`no element ${at}`);
    return p;
  }

  #pointer(actions, type = "mouse", keys = null) {
    const list = [{ type: "pointer", id: type, parameters: { pointerType: type }, actions }];
    return this.cmd("input.performActions", { context: this.ctx, actions: keys ? [{ type: "key", id: "k", actions: keys }, ...list] : list });
  }

  async click(at, { button = 0, count = 1, type = "mouse", hold = 0 } = {}) {
    const [x, y] = await this.point(at), a = [{ type: "pointerMove", x, y }];
    for (let i = 0; i < count; i++) a.push({ type: "pointerDown", button }, { type: "pause", duration: hold }, { type: "pointerUp", button });
    await this.#pointer(a, type);
  }

  async drag(at, dx, dy, { type = "mouse", steps = 10, shift = false, release = true, ms = 8 } = {}) {
    const [x, y] = await this.point(at), a = [{ type: "pointerMove", x, y }, { type: "pointerDown", button: 0 }];
    for (let i = 1; i <= steps; i++) a.push({ type: "pointerMove", x: Math.round(x + (dx * i) / steps), y: Math.round(y + (dy * i) / steps), duration: ms });
    if (release) a.push({ type: "pointerUp", button: 0 });
    await this.#pointer(a, type, shift ? [{ type: "keyDown", value: "\uE008" }, ...a.map(() => ({ type: "pause" })), { type: "keyUp", value: "\uE008" }] : null);
  }

  release() { return this.cmd("input.releaseActions", { context: this.ctx }); }

  async wheel(at, deltaY, { shift = false } = {}) {
    const [x, y] = await this.point(at), scroll = { type: "wheel", id: "w", actions: [{ type: "pause" }, { type: "scroll", x, y, deltaX: 0, deltaY }, { type: "pause" }] };
    const keys = { type: "key", id: "k", actions: [{ type: "keyDown", value: "\uE008" }, { type: "pause" }, { type: "keyUp", value: "\uE008" }] };
    await this.cmd("input.performActions", { context: this.ctx, actions: shift ? [keys, scroll] : [scroll] });
  }

  async key(...keys) {
    const K = { Enter: "\uE007", Escape: "\uE00C", ArrowUp: "\uE013", ArrowDown: "\uE015", Home: "\uE011", End: "\uE010", Space: " ", Delete: "\uE017" };
    await this.cmd("input.performActions", { context: this.ctx, actions: [{ type: "key", id: "k", actions: keys.flatMap((k) => [{ type: "keyDown", value: K[k] || k }, { type: "keyUp", value: K[k] || k }]) }] });
  }

  type(text) { return this.key(...text); }
}

const CDP_KEYS = {
  "\uE003": { key: "Backspace", code: "Backspace", keyCode: 8 },
  "\uE004": { key: "Tab", code: "Tab", keyCode: 9 },
  "\uE007": { key: "Enter", code: "Enter", keyCode: 13, text: "\r" },
  "\uE008": { key: "Shift", code: "ShiftLeft", keyCode: 16, mod: 8 },
  "\uE009": { key: "Control", code: "ControlLeft", keyCode: 17, mod: 2 },
  "\uE00A": { key: "Alt", code: "AltLeft", keyCode: 18, mod: 1 },
  "\uE00C": { key: "Escape", code: "Escape", keyCode: 27 },
  "\uE00E": { key: "PageUp", code: "PageUp", keyCode: 33 },
  "\uE00F": { key: "PageDown", code: "PageDown", keyCode: 34 },
  "\uE010": { key: "End", code: "End", keyCode: 35 },
  "\uE011": { key: "Home", code: "Home", keyCode: 36 },
  "\uE012": { key: "ArrowLeft", code: "ArrowLeft", keyCode: 37 },
  "\uE013": { key: "ArrowUp", code: "ArrowUp", keyCode: 38 },
  "\uE014": { key: "ArrowRight", code: "ArrowRight", keyCode: 39 },
  "\uE015": { key: "ArrowDown", code: "ArrowDown", keyCode: 40 },
  "\uE017": { key: "Delete", code: "Delete", keyCode: 46 },
  "\uE03D": { key: "Meta", code: "MetaLeft", keyCode: 91, mod: 4 },
  " ": { key: " ", code: "Space", keyCode: 32, text: " " },
};

const CDP_PUNCT = {
  "-": ["Minus", 189], "_": ["Minus", 189], "=": ["Equal", 187], "+": ["Equal", 187],
  "[": ["BracketLeft", 219], "{": ["BracketLeft", 219], "]": ["BracketRight", 221], "}": ["BracketRight", 221],
  ";": ["Semicolon", 186], ":": ["Semicolon", 186], "'": ["Quote", 222], '"': ["Quote", 222],
  ",": ["Comma", 188], "<": ["Comma", 188], ".": ["Period", 190], ">": ["Period", 190],
  "/": ["Slash", 191], "?": ["Slash", 191], "\\": ["Backslash", 220], "|": ["Backslash", 220],
  "`": ["Backquote", 192], "~": ["Backquote", 192],
};

function cdpKeyInfo(val) {
  if (CDP_KEYS[val]) return CDP_KEYS[val];
  if (val.length === 1) {
    if (val >= "a" && val <= "z") return { key: val, code: `Key${val.toUpperCase()}`, keyCode: val.toUpperCase().charCodeAt(0), text: val };
    if (val >= "A" && val <= "Z") return { key: val, code: `Key${val}`, keyCode: val.charCodeAt(0), text: val };
    if (val >= "0" && val <= "9") return { key: val, code: `Digit${val}`, keyCode: val.charCodeAt(0), text: val };
    if (CDP_PUNCT[val]) return { key: val, code: CDP_PUNCT[val][0], keyCode: CDP_PUNCT[val][1], text: val };
    return { key: val, code: "", keyCode: val.charCodeAt(0), text: val };
  }
  return { key: val, code: val, keyCode: 0 };
}

const MOUSE_BUTTONS = { 0: ["left", 1], 1: ["middle", 4], 2: ["right", 2] };

class Chrome extends Driver {
  static async start({ bin }) {
    const c = new Chrome();
    c.profile = await mkdtemp(join(tmpdir(), "breadmix-chrome-"));
    c.proc = spawn(bin, [
      "--headless=new",
      "--remote-debugging-port=0",
      `--user-data-dir=${c.profile}`,
      "--no-first-run",
      "--no-default-browser-check",
      "--disable-gpu",
      "--disable-extensions",
      "--disable-sync",
      "--disable-default-apps",
      "--disable-crash-reporter",
      "--disable-background-networking",
      "--disable-component-update",
      "--disable-background-timer-throttling",
      "--disable-backgrounding-occluded-windows",
      "--disable-renderer-backgrounding",
      "--metrics-recording-only",
      "--no-pings",
      "--mute-audio",
      "--autoplay-policy=no-user-gesture-required",
      "about:blank",
    ], { stdio: ["ignore", "ignore", "pipe"] });
    let stderrTail = "";
    const browserWs = await new Promise((resolve, reject) => {
      let err = "";
      const t = setTimeout(() => reject(new Error(`Chrome did not open its debugging port:\n${err}`)), 30000);
      c.proc.stderr.on("data", (d) => {
        const s = String(d);
        stderrTail = (stderrTail + s).slice(-2000);
        if (!c._started) {
          err += s;
          const m = /DevTools listening on (ws:\/\/\S+)/.exec(err);
          if (m) { c._started = true; clearTimeout(t); resolve(m[1]); }
        }
      });
      c.proc.on("exit", (code) => { if (!c._started) { clearTimeout(t); reject(new Error(`Chrome exited (${code}):\n${err}`)); } });
    });
    c._stderr = () => stderrTail;
    const host = new URL(browserWs).host;
    const ver = await fetch(`http://${host}/json/version`).then((r) => r.json());
    const [browserName, browserVersion] = (ver.Browser || "Chrome/0").split("/");
    c.info = { browserName: browserName.toLowerCase(), browserVersion: browserVersion || "" };
    c.seq = 0;
    c.waiting = new Map();
    c.listeners = new Map();
    c.console = [];
    c._mx = 0;
    c._my = 0;
    c._tx = 0;
    c._ty = 0;
    c._buttons = 0;
    c._touchDown = false;
    c._modifiers = 0;
    c._downKeys = new Set();
    c.sock = new WebSocket(browserWs);
    await new Promise((r, j) => { c.sock.onopen = r; c.sock.onerror = () => j(new Error("no CDP connection")); });
    c.sock.onclose = (ev) => {
      const pending = [...c.waiting.values()].map((w) => w.method).join(", ");
      const msg = `CDP connection closed (code=${ev.code}, exit=${c.proc.exitCode}/${c.proc.signalCode}, pending=[${pending}])\n${c._stderr()}`;
      for (const w of c.waiting.values()) w.reject(new Error(msg));
      c.waiting.clear();
      for (const q of c.listeners.values()) for (const fn of q) fn(new Error(msg));
      c.listeners.clear();
    };
    c.sock.onmessage = (e) => {
      const m = JSON.parse(e.data);
      if (m.method) {
        if (!m.sessionId || m.sessionId === c.sessionId) c.#onEvent(m.method, m.params);
        return;
      }
      const w = c.waiting.get(m.id);
      c.waiting.delete(m.id);
      if (m.error) w?.reject(new Error(`${m.error.code}: ${m.error.message}`)); else w?.resolve(m.result);
    };
    let page = null;
    for (let i = 0; i < 50 && !page; i++) {
      const { targetInfos } = await c.browserCdp("Target.getTargets");
      page = targetInfos.find((t) => t.type === "page");
      if (!page) await sleep(50);
    }
    if (!page) throw new Error("Chrome has no page target");
    c.ctx = page.targetId;
    c.sessionId = (await c.browserCdp("Target.attachToTarget", { targetId: page.targetId, flatten: true })).sessionId;
    await c.cdp("Page.enable");
    await c.cdp("Runtime.enable");
    await c.cdp("Emulation.setFocusEmulationEnabled", { enabled: true });
    await c.cdp("Emulation.setEmulatedMedia", { features: [{ name: "prefers-reduced-motion", value: "no-preference" }] });
    return c;
  }

  #onEvent(method, params) {
    if (method === "Runtime.consoleAPICalled") {
      const level = params.type === "warning" ? "warn"
        : params.type === "error" || params.type === "assert" ? "error"
        : params.type === "debug" ? "debug" : "info";
      const text = (params.args || []).map((a) => (a.value !== undefined ? String(a.value) : a.description || a.type)).join(" ");
      this.console.push({ level, text });
    } else if (method === "Runtime.exceptionThrown") {
      const d = params.exceptionDetails || {};
      this.console.push({ level: "error", text: d.exception?.description || d.text || "uncaught exception" });
    } else if (method === "Log.entryAdded") {
      const e = params.entry || {};
      const text = e.text || "";
      if (text.startsWith("Canvas2D: Multiple readback operations using getImageData")) return;
      const level = e.level === "warning" ? "warn" : e.level || "info";
      this.console.push({ level, text });
    }
    const q = this.listeners.get(method);
    if (q) {
      this.listeners.delete(method);
      for (const fn of q) fn(params);
    }
  }

  #once(method, ms = 15000) {
    let entry;
    const promise = new Promise((resolve, reject) => {
      const t = setTimeout(() => {
        const list = this.listeners.get(method);
        if (list) {
          const i = list.indexOf(entry);
          if (i >= 0) list.splice(i, 1);
          if (!list.length) this.listeners.delete(method);
        }
        reject(new Error(`timeout waiting for CDP event ${method}`));
      }, ms);
      entry = (p) => { clearTimeout(t); if (p instanceof Error) reject(p); else resolve(p); };
      entry.cancel = () => clearTimeout(t);
      const list = this.listeners.get(method) || [];
      list.push(entry);
      this.listeners.set(method, list);
    });
    promise.cancel = () => {
      entry?.cancel();
      const list = this.listeners.get(method);
      if (list) {
        const i = list.indexOf(entry);
        if (i >= 0) list.splice(i, 1);
        if (!list.length) this.listeners.delete(method);
      }
    };
    return promise;
  }

  browserCdp(method, params = {}) {
    if (this.sock.readyState !== WebSocket.OPEN) return Promise.reject(new Error(`CDP socket not open (${this.sock.readyState})`));
    return new Promise((resolve, reject) => {
      const id = ++this.seq;
      this.waiting.set(id, { resolve, reject, method });
      this.sock.send(JSON.stringify({ id, method, params }));
    });
  }

  cdp(method, params = {}) {
    if (this.sock.readyState !== WebSocket.OPEN) return Promise.reject(new Error(`CDP socket not open (${this.sock.readyState})`));
    return new Promise((resolve, reject) => {
      const id = ++this.seq;
      this.waiting.set(id, { resolve, reject, method });
      this.sock.send(JSON.stringify({ id, sessionId: this.sessionId, method, params }));
    });
  }

  async cmd(method, params = {}) {
    if (method === "input.performActions") return this.#performActions(params.actions || []);
    if (method === "input.releaseActions") return this.#releaseActions();
    throw new Error(`unsupported BiDi method on Chrome: ${method}`);
  }

  async viewport(width, height, dpr = 1) {
    await this.cdp("Emulation.setDeviceMetricsOverride", { width, height, deviceScaleFactor: dpr, mobile: false });
    await this.eval("new Promise((r) => requestAnimationFrame(r))").catch(() => {});
  }

  async open(url) {
    const loaded = this.#once("Page.loadEventFired", 30000);
    loaded.catch(() => {});
    let nav;
    try {
      nav = await this.cdp("Page.navigate", { url });
    } catch (e) {
      loaded.cancel();
      throw e;
    }
    if (nav.errorText) {
      loaded.cancel();
      throw new Error(`navigate failed: ${nav.errorText}`);
    }
    if (nav.loaderId) await loaded;
    else loaded.cancel();
  }

  async eval(code) {
    const r = await this.cdp("Runtime.evaluate", {
      expression: `(async () => JSON.stringify(await (${code})))()`,
      awaitPromise: true,
      returnByValue: true,
    });
    if (r.exceptionDetails) {
      const msg = r.exceptionDetails.exception?.description || r.exceptionDetails.text;
      throw new Error(`${msg}\n  in: ${code}`);
    }
    return r.result.type === "undefined" ? undefined : JSON.parse(r.result.value);
  }

  async shot(file) {
    const r = await this.cdp("Page.captureScreenshot", { format: "png", optimizeForSpeed: true });
    await writeFile(file, Buffer.from(r.data, "base64"));
  }

  #activeButton() {
    if (this._buttons & 1) return "left";
    if (this._buttons & 4) return "middle";
    if (this._buttons & 2) return "right";
    return "none";
  }

  async #performActions(sources) {
    const maxLen = sources.reduce((m, s) => Math.max(m, s.actions.length), 0);
    let lastClick = { button: -1, x: 0, y: 0, count: 0 };
    const pending = [];
    const send = (method, params) => pending.push(this.cdp(method, params));
    for (let i = 0; i < maxLen; i++) {
      let pause = 0;
      for (const s of sources) {
        const a = s.actions[i];
        if (!a) continue;
        if (a.duration) pause = Math.max(pause, a.duration);
        if (a.type === "pause") continue;
        if (s.type === "key") {
          const info = cdpKeyInfo(a.value);
          if (a.type === "keyDown") {
            const autoRepeat = this._downKeys.has(a.value);
            this._downKeys.add(a.value);
            if (info.mod) this._modifiers |= info.mod;
            const printable = info.text && !(this._modifiers & (2 | 4));
            send("Input.dispatchKeyEvent", {
              type: printable ? "keyDown" : "rawKeyDown",
              key: info.key,
              code: info.code || "",
              windowsVirtualKeyCode: info.keyCode || 0,
              nativeVirtualKeyCode: info.keyCode || 0,
              modifiers: this._modifiers,
              autoRepeat,
              ...(printable ? { text: info.text, unmodifiedText: info.text } : {}),
            });
          } else if (a.type === "keyUp") {
            this._downKeys.delete(a.value);
            if (info.mod) this._modifiers &= ~info.mod;
            send("Input.dispatchKeyEvent", {
              type: "keyUp",
              key: info.key,
              code: info.code || "",
              windowsVirtualKeyCode: info.keyCode || 0,
              nativeVirtualKeyCode: info.keyCode || 0,
              modifiers: this._modifiers,
            });
          }
        } else if (s.type === "pointer") {
          const touch = s.parameters?.pointerType === "touch";
          if (touch) {
            if (a.type === "pointerMove") {
              this._tx = a.x;
              this._ty = a.y;
              if (this._touchDown) {
                send("Input.dispatchTouchEvent", { type: "touchMove", touchPoints: [{ x: this._tx, y: this._ty, id: 0 }], modifiers: this._modifiers });
              }
            } else if (a.type === "pointerDown") {
              this._touchDown = true;
              send("Input.dispatchTouchEvent", { type: "touchStart", touchPoints: [{ x: this._tx, y: this._ty, id: 0 }], modifiers: this._modifiers });
            } else if (a.type === "pointerUp") {
              if (this._touchDown) {
                this._touchDown = false;
                send("Input.dispatchTouchEvent", { type: "touchEnd", touchPoints: [], modifiers: this._modifiers });
              }
            }
          } else {
            if (a.type === "pointerMove") {
              this._mx = a.x;
              this._my = a.y;
              send("Input.dispatchMouseEvent", {
                type: "mouseMoved",
                x: this._mx,
                y: this._my,
                button: this.#activeButton(),
                buttons: this._buttons,
                modifiers: this._modifiers,
              });
            } else if (a.type === "pointerDown") {
              const [name, mask] = MOUSE_BUTTONS[a.button ?? 0] || MOUSE_BUTTONS[0];
              const same = lastClick.button === (a.button ?? 0)
                && Math.abs(this._mx - lastClick.x) <= 4 && Math.abs(this._my - lastClick.y) <= 4;
              const count = same ? lastClick.count + 1 : 1;
              lastClick = { button: a.button ?? 0, x: this._mx, y: this._my, count };
              this._buttons |= mask;
              send("Input.dispatchMouseEvent", {
                type: "mousePressed",
                x: this._mx,
                y: this._my,
                button: name,
                buttons: this._buttons,
                clickCount: count,
                modifiers: this._modifiers,
              });
            } else if (a.type === "pointerUp") {
              const [name, mask] = MOUSE_BUTTONS[a.button ?? 0] || MOUSE_BUTTONS[0];
              this._buttons &= ~mask;
              send("Input.dispatchMouseEvent", {
                type: "mouseReleased",
                x: this._mx,
                y: this._my,
                button: name,
                buttons: this._buttons,
                clickCount: lastClick.count || 1,
                modifiers: this._modifiers,
              });
            }
          }
        } else if (s.type === "wheel" && a.type === "scroll") {
          send("Input.dispatchMouseEvent", {
            type: "mouseWheel",
            x: a.x,
            y: a.y,
            deltaX: a.deltaX || 0,
            deltaY: a.deltaY || 0,
            modifiers: this._modifiers,
          });
        }
      }
      if (pause > 0) await sleep(pause);
    }
    await Promise.all(pending);
  }

  async #releaseActions() {
    if (this._touchDown) {
      this._touchDown = false;
      await this.cdp("Input.dispatchTouchEvent", { type: "touchEnd", touchPoints: [], modifiers: this._modifiers });
    }
    for (const [, [name, mask]] of Object.entries(MOUSE_BUTTONS)) {
      if (this._buttons & mask) {
        this._buttons &= ~mask;
        await this.cdp("Input.dispatchMouseEvent", {
          type: "mouseReleased",
          x: this._mx,
          y: this._my,
          button: name,
          buttons: this._buttons,
          clickCount: 1,
          modifiers: this._modifiers,
        });
      }
    }
    for (const val of [...this._downKeys]) {
      const info = cdpKeyInfo(val);
      this._downKeys.delete(val);
      if (info.mod) this._modifiers &= ~info.mod;
      await this.cdp("Input.dispatchKeyEvent", {
        type: "keyUp",
        key: info.key,
        code: info.code || "",
        windowsVirtualKeyCode: info.keyCode || 0,
        nativeVirtualKeyCode: info.keyCode || 0,
        modifiers: this._modifiers,
      });
    }
  }

  async stop() {
    try { await Promise.race([this.browserCdp("Browser.close"), sleep(3000)]); } catch { /* going away */ }
    try { this.sock.close(); } catch { /* ignore */ }
    if (this.proc.exitCode === null) {
      this.proc.kill();
      await Promise.race([new Promise((r) => this.proc.once("exit", r)), sleep(5000)]);
      if (this.proc.exitCode === null) this.proc.kill("SIGKILL");
    }
    await rm(this.profile, { recursive: true, force: true, maxRetries: 5, retryDelay: 200 });
  }
}

export class Firefox extends Driver {
  static async start({ bin } = {}) {
    const resolved = resolveBrowser(bin);
    if (isChromeBin(resolved)) return Chrome.start({ bin: resolved });
    const f = new Firefox();
    f.profile = await mkdtemp(join(tmpdir(), "breadmix-firefox-"));
    await writeFile(join(f.profile, "user.js"), [
      'user_pref("browser.shell.checkDefaultBrowser", false);', 'user_pref("datareporting.policy.dataSubmissionEnabled", false);',
      'user_pref("toolkit.telemetry.enabled", false);', 'user_pref("app.update.enabled", false);', 'user_pref("browser.startup.page", 0);',
      'user_pref("network.captive-portal-service.enabled", false);', 'user_pref("network.connectivity-service.enabled", false);',
      'user_pref("ui.prefersReducedMotion", 0);',
      'user_pref("focusmanager.testmode", true);',   // a headless window is never focused: without this no focus event fires
    ].join("\n"));
    f.proc = spawn(resolved, ["--headless", "--no-remote", "--profile", f.profile, "--remote-debugging-port", "0", "about:blank"], { stdio: ["ignore", "ignore", "pipe"] });
    const ws = await new Promise((resolve, reject) => {
      let err = "";
      const t = setTimeout(() => reject(new Error(`Firefox did not open its debugging port:\n${err}`)), 30000);
      f.proc.stderr.on("data", (d) => { err += d; const m = /WebDriver BiDi listening on (ws:\S+)/.exec(err); if (m) { clearTimeout(t); resolve(m[1]); } });
      f.proc.on("exit", (c) => { clearTimeout(t); reject(new Error(`Firefox exited (${c}):\n${err}`)); });
    });
    f.seq = 0;
    f.waiting = new Map();
    f.console = [];
    f.sock = new WebSocket(`${ws}/session`);
    await new Promise((r, j) => { f.sock.onopen = r; f.sock.onerror = () => j(new Error("no BiDi connection")); });
    f.sock.onmessage = (e) => {
      const m = JSON.parse(e.data);
      if (m.type === "event") {
        if (m.method === "log.entryAdded") f.console.push({ level: m.params.level, text: m.params.text });
        return;
      }
      const w = f.waiting.get(m.id);
      f.waiting.delete(m.id);
      if (m.type === "error") w?.reject(new Error(`${m.error}: ${m.message}`)); else w?.resolve(m.result);
    };
    f.info = (await f.cmd("session.new", { capabilities: { alwaysMatch: { acceptInsecureCerts: false } } })).capabilities;
    await f.cmd("session.subscribe", { events: ["log.entryAdded"] });
    f.ctx = (await f.cmd("browsingContext.getTree", {})).contexts[0].context;
    return f;
  }

  cmd(method, params) {
    return new Promise((resolve, reject) => { const id = ++this.seq; this.waiting.set(id, { resolve, reject }); this.sock.send(JSON.stringify({ id, method, params })); });
  }
  viewport(width, height, dpr = 1) { return this.cmd("browsingContext.setViewport", { context: this.ctx, viewport: { width, height }, devicePixelRatio: dpr }); }
  open(url) { return this.cmd("browsingContext.navigate", { context: this.ctx, url, wait: "complete" }); }

  // Runs an expression in the page; the value comes back as JSON.
  async eval(code) {
    const r = await this.cmd("script.evaluate", {
      expression: `(async () => JSON.stringify(await (${code})))()`, target: { context: this.ctx }, awaitPromise: true, resultOwnership: "none",
    });
    if (r.type === "exception") throw new Error(`${r.exceptionDetails.text}\n  in: ${code}`);
    return r.result.type === "undefined" ? undefined : JSON.parse(r.result.value);
  }

  async shot(file) {
    const r = await this.cmd("browsingContext.captureScreenshot", { context: this.ctx });
    await writeFile(file, Buffer.from(r.data, "base64"));
  }

  async stop() {
    try { await Promise.race([this.cmd("browser.close", {}), sleep(3000)]); } catch { /* going away */ }
    if (this.proc.exitCode === null) { this.proc.kill(); await Promise.race([new Promise((r) => this.proc.once("exit", r)), sleep(5000)]); if (this.proc.exitCode === null) this.proc.kill("SIGKILL"); }
    await rm(this.profile, { recursive: true, force: true, maxRetries: 5, retryDelay: 200 });
  }
}

export { Firefox as Browser };
