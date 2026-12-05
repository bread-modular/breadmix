// node docs/notes/master-views/compare.mjs <folder containing pinned index.html and demo.js> <output folder>
// Starts a private dummy sine-wave daemon; no sound devices or existing sessions used.
import { Firefox, serve } from '../../../tests/web/bidi.mjs';
import assert from 'node:assert/strict';
import { mkdir, mkdtemp, rm } from 'node:fs/promises';
import { createServer } from 'node:net';
import { spawn } from 'node:child_process';
import { join, resolve } from 'node:path';
import { tmpdir } from 'node:os';
const [original, out] = process.argv.slice(2);
const root = await mkdtemp(join(tmpdir(), 'bm-master-'));
await mkdir(out, {recursive:true});
const site = await serve(resolve(original));
const port = await new Promise(r => { const s = createServer(); s.listen(0,'127.0.0.1', () => { const p=s.address().port; s.close(()=>r(p)); }); });
const d = spawn('build/breadmixd',['--backend','dummy','--mode','realtime','--tracks','4','--inputs','4','--signal','sine','--port',String(port),'--web',resolve('web'),'--sessions',root,'--quiet'],{stdio:'inherit'});
let f;
try {
  f = await Firefox.start({bin:process.env.FIREFOX || 'firefox'});
  for (const [size,w,h] of [['desktop',1366,768],['phone',390,844]]) {
    await f.viewport(w,h);
    for (const api of ['reference','breadmix']) {
      await f.open(api==='reference' ? `${site.url}/?demo` : `http://127.0.0.1:${port}/?test=1`);
      await f.until(api==='reference' ? '!!document.querySelector(".slot[data-pid]")' : 'window.breadmix?.store.state?.tracks.length');
      for (const [type,id] of [['filter','o_flt'],['limiter','lim'],['compressor','par'],['glue','glue'],['multiband','mb']]) {
        if (api==='reference') await f.eval(`document.querySelector('.slot[data-pid="${id}_on"]').click()`);
        else {
          await f.eval(`breadmix.client.call("insert_set",{strip:"master",id:0,slot:0,type:"${type}"})`);
          await f.until(`breadmix.store.state.master.inserts[0]?.type === "${type}"`);
          await f.eval('breadmix.fx.open({t:"master",id:0,slot:0})');
          await f.until(`breadmix.fx.type === "${type}" && !!document.querySelector('.master-view .chart path[d]')`);
          assert.equal(await f.eval(`!!document.querySelector('#fxEditor .fxpager')`), false, `${type}: no pager`);
          const param = id => `breadmix.store.state.master.inserts[0].params[breadmix.fx.desc.params.find(p=>p.id===${JSON.stringify(id)}).index]`;
          if (type==='limiter') {
            await f.until('!!breadmix.fx.currentFrame()', 'live limiter history');
            for (const id of ['drive','ceiling','release','auto','lookahead'])
              assert.ok(await f.eval(`document.querySelector('.master-view [data-param="${id}"]').offsetWidth`));
          }
          if (type==='multiband') {
            await f.until("['gr_lo','gr_mid','gr_hi'].every(k=>Number.isFinite(breadmix.fx.currentFrame()?.[k]))", 'native per-band meters');
            await f.click('.master-view [data-param="detector"] button:last-child');
            await f.until(`${param('detector')} === 1`, 'daemon accepted RMS');
            await f.drag('.master-view [data-param="sc_gain"] svg',0,-18);
            await f.until(`${param('sc_gain')} > 0`, 'daemon accepted external detector gain');
            await f.eval(`(() => {const p=document.querySelector('.band-key'); p.selectedIndex=1; p.dispatchEvent(new Event('change'));})()`);
            await f.until('breadmix.store.state.master.inserts[0].sidechain?.on');
            await f.click(size==='phone' ? '.btab:nth-child(2)' : '.bandrow:nth-child(2) .grcell');
            await f.click('.band-source .seg button:last-child');
            await f.until('breadmix.store.state.master.inserts[0].sidechain?.on === false');
            await f.click('.band-source .seg button:first-child');
            await f.until('breadmix.store.state.master.inserts[0].sidechain?.track === breadmix.store.state.tracks[0].id && breadmix.store.state.master.inserts[0].sidechain?.on');
          }
        }
        await new Promise(r=>setTimeout(r,250));
        await f.shot(join(out,`${size}-${type}-${api}.png`));
      }
    }
  }
} finally { if(f) { console.log(f.console.filter(x=>x.level==='error').slice(-3)); await f.stop(); } d.kill(); site.close(); await rm(root,{recursive:true,force:true}); }
