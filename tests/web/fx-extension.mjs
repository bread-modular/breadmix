// The editor in isolation (no mixer DOM or daemon). With --wire, verify an
// opt-in catalog on a running dummy daemon instead, without Firefox.
import assert from "node:assert/strict";
import { fileURLToPath } from "node:url";
import { Firefox, serve } from "./bidi.mjs";
import { gainDemoDescriptor } from "./fx-demo-ui.js";

async function wire(url) {
  const ws = new WebSocket(url), messages = [];
  ws.addEventListener("message", (event) => {
    if (typeof event.data === "string") messages.push(JSON.parse(event.data));
  });
  async function wait(match) {
    for (let i = 0; i < 200; i++) {
      const m = messages.find(match);
      if (m) return m;
      if (ws.readyState === WebSocket.CLOSED) throw new Error(`Connection closed: ${url}`);
      await new Promise((resolve) => setTimeout(resolve, 25));
    }
    throw new Error(`Timed out waiting for ${match}`);
  }
  let seq = 0;
  async function send(op, fields) {
    const id = ++seq;
    ws.send(JSON.stringify({ op, seq: id, strip: "master", id: 0, slot: 0, ...fields }));
    const result = await wait((m) => m.seq === id && (m.op === "ack" || m.op === "error"));
    assert.equal(result.op, "ack", JSON.stringify(result));
  }
  try {
    const hello = await wait((m) => m.op === "hello");
    const demo = hello.fx.at(-1);
    assert.equal(demo.type, gainDemoDescriptor.type);
    assert.deepEqual(demo.params.map((p) => p.id), ["gain"]);
    await send("insert_set", { type: demo.type });
    await wait((m) => m.op === "state" && m.master.inserts[0]?.type === demo.type && m.master.inserts[0].params[0] === 1);
    await send("insert_param", { param: 0, value: 1.25 });
    await wait((m) => m.op === "state" && m.master.inserts[0]?.params[0] === 1.25);
    await send("insert_set", { type: "" });
    console.log("FX wire fixture passed: advertised, installed and edited Gain Demo on the unchanged master host");
  } finally {
    ws.close();
  }
}

async function browser() {
  const web = await serve(fileURLToPath(new URL("../../", import.meta.url)));
  let f;
  try {
    f = await Firefox.start({ bin: process.env.FIREFOX });
    await f.viewport(1024, 670);
    await f.open(`${web.url}/tests/web/fx-fixture.html`);
    await f.until(`document.querySelector('.fxpick[data-type="gain_demo"]') !== null`);
    await f.click('.fxpick[data-type="gain_demo"]');
    await f.until(`document.querySelector('[data-page="Settings"] [data-param="gain"]') !== null`);
    await f.click("#specialized");
    await f.until(`document.querySelector('[data-page="Demo gain"] .klabel')?.textContent === 'Multiply'`);
    await f.click(".kvalue");
    await f.eval(`(() => { const input = document.querySelector('.kinput'); input.value = '1.25';
      input.dispatchEvent(new KeyboardEvent('keydown', { key: 'Enter' })); })()`);
    assert.equal(await f.eval(`document.getElementById('value').textContent`), "[1.25]");
    assert.equal(await f.eval(`document.querySelector('.kvalue').textContent`), "1.25×");
    await f.click("#generic");
    assert.equal(await f.eval(`document.querySelector('.kvalue').textContent`), "1.25 x");
    console.log("FX UI fixture passed: descriptor-only chooser, generic and specialized editor, typed parameter edit");
  } finally {
    await f?.stop();
    web.close();
  }
}

if (process.argv[2] === "--wire") await wire(process.argv[3]);
else await browser();
