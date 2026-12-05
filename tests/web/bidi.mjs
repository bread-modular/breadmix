// A headless Firefox driven over WebDriver BiDi, and a static file server: just enough for
// tests/web/browser.mjs.  Only Node's own modules; nothing here is part of the product.
import { spawn } from "node:child_process";
import { createServer } from "node:http";
import { mkdtemp, readFile, rm, writeFile } from "node:fs/promises";
import { tmpdir } from "node:os";
import { extname, join, normalize } from "node:path";

const TYPES = { ".html": "text/html; charset=utf-8", ".css": "text/css", ".js": "text/javascript", ".svg": "image/svg+xml" };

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

export class Firefox {
  static async start({ bin = "firefox" } = {}) {
    const f = new Firefox();
    f.profile = await mkdtemp(join(tmpdir(), "breadmix-firefox-"));
    await writeFile(join(f.profile, "user.js"), [
      'user_pref("browser.shell.checkDefaultBrowser", false);', 'user_pref("datareporting.policy.dataSubmissionEnabled", false);',
      'user_pref("toolkit.telemetry.enabled", false);', 'user_pref("app.update.enabled", false);', 'user_pref("browser.startup.page", 0);',
      'user_pref("network.captive-portal-service.enabled", false);', 'user_pref("network.connectivity-service.enabled", false);',
      'user_pref("ui.prefersReducedMotion", 0);',
      'user_pref("focusmanager.testmode", true);',   // a headless window is never focused: without this no focus event fires
    ].join("\n"));
    f.proc = spawn(bin, ["--headless", "--no-remote", "--profile", f.profile, "--remote-debugging-port", "0", "about:blank"], { stdio: ["ignore", "ignore", "pipe"] });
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
  async until(code, what = code, ms = 5000) {
    const end = Date.now() + ms;
    for (;;) {
      if (await this.eval(code)) return;
      if (Date.now() > end) throw new Error(`timeout waiting for: ${what}`);
      await new Promise((r) => setTimeout(r, 40));
    }
  }

  async shot(file) {
    const r = await this.cmd("browsingContext.captureScreenshot", { context: this.ctx });
    await writeFile(file, Buffer.from(r.data, "base64"));
  }

  // Real input.  at: a selector or [x, y]
  async point(at) {
    if (Array.isArray(at)) return at;
    const p = await this.eval(`(() => { const n = document.querySelector(${JSON.stringify(at)}); if (!n) return null;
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
  async drag(at, dx, dy, { type = "mouse", steps = 10, shift = false, release = true, ms = 16 } = {}) {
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

  async stop() {
    try { await Promise.race([this.cmd("browser.close", {}), new Promise((r) => setTimeout(r, 3000))]); } catch { /* going away */ }
    if (this.proc.exitCode === null) { this.proc.kill(); await Promise.race([new Promise((r) => this.proc.once("exit", r)), new Promise((r) => setTimeout(r, 5000))]); if (this.proc.exitCode === null) this.proc.kill("SIGKILL"); }
    await rm(this.profile, { recursive: true, force: true, maxRetries: 5, retryDelay: 200 });
  }
}
