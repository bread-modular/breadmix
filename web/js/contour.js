import { btn, el, setText } from "./ui.js";
import { fText } from "./fx.js";
import { responseModel, dragGain, smoothSpectrum, axes, COLORS, GAIN_SPANS, defaultType, drawPlot, hasGain, animateGainAxis } from "./contour-plot.js";

export function contourView(ed, desc) {
  const lookup = Object.fromEntries(desc.params.map(p => [p.id,p])), listen = lookup.listen;
  const fields = ["type","on","freq","gain","q","curve"];
  const bands = COLORS.map((_,i) => Object.fromEntries(fields.map(k => [k,lookup[`b${i+1}_${k}`]])));
  const { client } = ed.app;
  const val = p => ed.value(p), set = (p,v) => { if (val(p) !== v) ed.set(p,v,action); };
  const read = () => bands.map(b => Object.fromEntries(fields.map(k => [k,val(b[k])])));
  const fs = () => ed.app.store.state?.engine?.sample_rate || 48000;
  const mode = () => val(listen), listened = () => (mode()-1)%bands.length;
  let selected = mode() ? listened() : -1, drag = null, tap = null, action = null, spectrum = null;
  let model, modelKey, axis;
  const reducedMotion = matchMedia("(prefers-reduced-motion: reduce)");
  function edit(fn, gesture) {
    const previous = action;
    action ??= gesture ?? client.newGesture();
    try { return fn(); } finally { action = previous; }
  }

  const stage = el("div","eq-stage"), graph = el("section","eq-graph"), rail = el("section","eq-inspector");
  const head = el("div","eq-heading"), badge = el("strong","eq-caption","Frequency response"), legend = el("div","eq-legend");
  const pre = el("span","eq-pre","Pre"), post = el("span","eq-post","Post");
  legend.append(pre,post,el("span","eq-sum","Combined"));
  head.append(badge,legend);
  const well = el("div","eq-well"), canvas = el("canvas"), status = el("div","eq-status");
  const footer = el("div","eq-footer"), picker = el("select","eq-display vsel"), range = el("select","eq-span vsel");
  range.setAttribute("aria-label","EQ axis range");
  range.add(new Option("Auto","auto"));
  for (const db of GAIN_SPANS) range.add(new Option(`±${db} dB`,db));
  range.onchange = () => render();
  picker.setAttribute("aria-label","Spectrum display");
  for (const [key,label] of [["both","Pre + Post"],["pre","Pre only"],["post","Post only"]]) picker.add(new Option(label,key));
  const preference = localStorage.getItem("bm.contour.spectrum");
  if (["pre","post"].includes(preference)) picker.value = preference;
  picker.onchange = () => { localStorage.setItem("bm.contour.spectrum",picker.value); render(); };
  footer.append(el("label","eq-range",el("span","","EQ axis"),range),picker,status); canvas.tabIndex = -1;
  canvas.setAttribute("role","img"); canvas.setAttribute("aria-label","Log frequency graph. Click to add a band; drag a numbered point to edit. Double-click or tap a point to toggle it. Delete removes the selected band; Escape clears the selection. Keyboard users can use Add band and the inspector.");
  well.append(canvas); graph.append(head,well,footer); stage.append(graph,rail); ed.body.append(stage);
  const theme = getComputedStyle(stage), palette = { pre:theme.getPropertyValue("--text-muted").trim(), post:theme.getPropertyValue("--level").trim(), sum:theme.getPropertyValue("--eq-sum").trim() };
  const tabs = el("div","eq-tabs"), inspectors = el("div","eq-details");
  const empty = el("div","eq-empty"), emptyTitle = el("strong"), hint = el("span"); empty.append(emptyTitle,hint);
  const add = btn("mini eq-add","+ Band", () => edit(() => create(1000,0)), "Add a bell at 1 kHz");
  rail.append(tabs,empty,inspectors);
  const parts = bands.map((b,i) => {
    const tab = btn("mini eq-tab",String(i+1),() => {
      if (selected !== i) select(i);
      else clearSelection();
    }); tab.style.setProperty("--band", COLORS[i]);
    tab.setAttribute("aria-label",`Select band ${i+1}`); tabs.append(tab);
    const section = el("div","eq-band"), header = el("div","eq-bandhead"), title = el("strong","eq-caption");
    title.style.color = COLORS[i];
    const remove = btn("mini eq-delete","Delete",() => removeBand(i),`Delete band ${i+1}`);
    header.append(title,remove);
    const selects = el("div","eq-selects"), type = el("select","vsel"), curve = el("select","vsel");
    function selector(p,node,name,skip) {
      const label = el("label","eq-field"); label.append(el("span","",name),node);
      node.dataset.param = p.id; node.setAttribute("aria-label",p.label);
      p.options.forEach((text,j) => { if (j>=skip) node.add(new Option(text,j)); });
      node.onchange = () => { set(p,Number(node.value)); render(); }; return label;
    }
    const curveBox = selector(b.curve,curve,"Bell curve",0);
    selects.append(selector(b.type,type,"Filter type",1),curveBox);
    const knobs = el("div","eq-knobs"), gain = ed.knob(b.gain,"Gain");
    knobs.append(ed.knob(b.freq,"Frequency"),gain,ed.knob(b.q,"Q"));
    const actions = el("div","eq-actions"), enabled = btn("tg","Enabled",() => toggleBand(i),"Bypass this band without losing its settings");
    const solo = btn("tg","Solo",() => audition(i,false),"Hear this filter alone on the full input");
    const focus = btn("tg","Focus",() => audition(i,true),"Hear this filter on a narrow range around its frequency");
    actions.append(enabled,solo,focus); section.append(header,selects,knobs,actions); inspectors.append(section);
    return {tab,section,title,type,curve,curveBox,gain,enabled,solo,focus};
  });
  tabs.append(add);
  function endListen(i) { if (listened() === i) set(listen,0); }
  function removeBand(i) {
    if (!bands[i] || !val(bands[i].type)) return;
    edit(() => { endListen(i); set(bands[i].type,0); });
    tap = null; render(); add.focus({preventScroll:true});
  }
  function toggleBand(i) {
    edit(() => { const b = bands[i]; if (val(b.on)) endListen(i); set(b.on,val(b.on) ? 0 : 1); }); render();
  }
  function select(i) {
    if (mode() && listened() !== i) set(listen, val(bands[i].on) ? i+1+(mode()>bands.length ? bands.length : 0) : 0);
    selected = i; render();
  }
  function clearSelection() {
    if (selected === -1) return false;
    // The inspector is about to hide; keep keyboard focus on a visible band tab.
    const {tab,section} = parts[selected];
    if (section.contains(document.activeElement)) (tab.hidden ? add : tab).focus({preventScroll:true});
    if (drag) {
      const {id} = drag;
      release();
      if (canvas.hasPointerCapture(id)) canvas.releasePointerCapture(id);
    }
    selected = -1; tap = null; render();
    return true; // Inspection only: retain all band and audition settings.
  }
  ed.escapeBody = clearSelection;
  function audition(i,focus) {
    const m = i+1+(focus ? bands.length : 0); set(listen,mode() === m ? 0 : m); render();
  }
  function create(hz,db) {
    const i = bands.findIndex(b => !val(b.type)); if (i < 0) return -1;
    const b = bands[i], type = defaultType(hz,db); selected = i;
    // Initialize an empty position before engaging it (including reused positions).
    set(b.freq,Math.round(hz)); set(b.gain,hasGain(type) ? db : 0);
    set(b.q,hasGain(type) ? 1 : 0.7071); set(b.curve,0); set(b.on,1); set(b.type,type);
    select(i); return i;
  }
  function pressed(n,on) { n.classList.toggle("on",!!on); n.setAttribute("aria-pressed",!!on); }
  function render() {
    const values = read(), m = mode(), bypass = ed.bypassed(), frame = ed.currentFrame();
    if (!values[selected]?.type) selected = -1;
    const count = values.filter(b => b.type).length;
    pre.hidden = picker.value === "post"; post.hidden = picker.value === "pre";
    rail.style.setProperty("--band",COLORS[selected] ?? "var(--line)");
    empty.hidden = selected !== -1;
    setText(emptyTitle,count ? "Select a band" : "Start with a flat EQ");
    setText(hint,count ? "Choose a numbered point or tab to see its response against the combined curve." : "Click the graph to place a band, or use + Band."); add.disabled = count === bands.length;
    values.forEach((b,i) => {
      const p = parts[i]; p.tab.hidden = !b.type; p.section.hidden = selected !== i;
      p.tab.classList.toggle("disabled-band",!b.on); pressed(p.tab,selected === i);
      p.tab.title = `Band ${i+1}: ${fText(b.freq)}${b.on ? "" : " (disabled)"}`;
      if (selected !== i) return;
      setText(p.title,`Band ${i+1}  /  ${fText(b.freq)}`);
      p.type.value = b.type; p.curve.value = b.curve; p.curveBox.hidden = b.type !== 1;
      p.gain.hidden = !hasGain(b.type); pressed(p.enabled,b.on); setText(p.enabled,b.on ? "Enabled" : "Disabled");
      pressed(p.solo, m === i+1); pressed(p.focus, m === i+1+bands.length); p.focus.disabled = p.solo.disabled = !b.on;
    });
    const state = bypass ? "Insert bypassed" : m ? `${m > bands.length ? "Focus" : "Solo"} · Band ${listened()+1}` : "Full EQ";
    setText(status,`${state}   ·   ${count}/${bands.length} bands   ·   ${frame?.pre ? "Live spectrum (dBFS)" : "No spectrum"}`);
    spectrum = smoothSpectrum(spectrum,frame);
    if (spectrum?.moving) ed.liveDirty = true;
    const rate = fs(), steps = Math.max(128,Math.min(1200,canvas.clientWidth));
    const key = JSON.stringify([values,selected,m,rate,bypass,steps]);
    if (modelKey !== key) { model = responseModel(values,selected,m,rate,bypass,steps); modelKey = key; }
    const target = range.value === "auto" ? model.span : Number(range.value);
    axis = animateGainAxis(axis,target,performance.now(),reducedMotion.matches);
    if (axis.from) ed.liveDirty = true;
    drawPlot(canvas,values,selected,rate,spectrum,picker.value,palette,model,axis);
  }
  function point(e) {
    const r = canvas.getBoundingClientRect(), x = e.clientX-r.left, y = e.clientY-r.top;
    const a = axes(r.width,r.height,fs(),axis.span); return { x,y,a,hz:a.hz(x),db:a.gain(y) };
  }
  canvas.addEventListener("pointerdown",e => {
    if (e.button || drag) return;
    const {x,y,a,hz,db} = point(e), values = read();
    const hits = values.map((b,i) => ({i,d: b.type ? Math.hypot(a.x(Math.min(b.freq,a.maxHz))-x,a.handleY(hasGain(b.type) ? b.gain : 0)-y) : Infinity}));
    hits.sort((u,v) => u.d-v.d || (v.i === selected)-(u.i === selected));
    let i = hits[0].d < (e.pointerType === "mouse" ? 13 : 19) ? hits[0].i : -1;
    const existing = i >= 0;
    if (!existing && (x<a.left || x>a.right || y<a.top || y>a.bottom || !values.some(b => !b.type))) return;
    edit(() => {
      if (existing) select(i); else i = create(hz,db);
      const b = bands[i], keys = [ed.key(b.freq),ed.key(b.gain)];
      // Save the handle and axis geometry, not the point within the hit target.
      const freq = val(b.freq), gain = val(b.gain);
      keys.forEach(k => client.hold(k,action));
      drag = {id:e.pointerId,i,keys,gesture:action,x,y,existing,moved:false,a,freq,gain,
        px:e.clientX,py:e.clientY,auto:range.value === "auto"};
    });
    canvas.focus({preventScroll:true});
    e.preventDefault(); if (canvas.hasPointerCapture(e.pointerId) || e.isTrusted) canvas.setPointerCapture(e.pointerId);
  });
  canvas.addEventListener("pointermove",e => {
    if (!drag || e.pointerId !== drag.id || !client.isHolding(drag.keys[0],drag.gesture)) return;
    const b = bands[drag.i], {a,freq,gain,px,py,auto,gesture} = drag; if (!val(b.type)) return;
    const dx = e.clientX-px, dy = py-e.clientY;
    if (!drag.moved && Math.hypot(dx,dy) < (e.pointerType === "mouse" ? 3 : 7)) return;
    drag.moved = true; tap = null;
    edit(() => {
      set(b.freq,dx ? Math.round(a.hz(a.x(Math.min(freq,a.maxHz))+dx)) : freq);
      if (hasGain(val(b.type))) set(b.gain,dragGain(a.span,gain,2*dy/a.height,auto));
    },gesture);
  });
  function release(e) {
    if (!drag || (e && e.pointerId !== drag.id)) return;
    const {i,existing,moved,keys,gesture,x,y} = drag; drag = null;
    const held = client.isHolding(keys[0],gesture);
    keys.forEach(k => client.release(k,gesture));
    if (held && existing && !moved && e?.type === "pointerup") {
      const second = tap?.i === i && tap.kind === e.pointerType && e.timeStamp-tap.time < 400 && Math.hypot(x-tap.x,y-tap.y) < 12;
      // Touch toggles on the first tap. Swallow the second half of a double tap.
      if (e.pointerType === "touch" ? !second : second) edit(() => toggleBand(i),gesture);
      tap = second ? null : {i,x,y,kind:e.pointerType,time:e.timeStamp};
    } else tap = null;
    if (e) render();
  }
  for (const name of ["pointerup","pointercancel","lostpointercapture"]) canvas.addEventListener(name,release);
  stage.addEventListener("keydown",e => {
    if (e.altKey || e.isComposing || e.target.isContentEditable || e.target.closest("input,textarea,select")) return;
    const key = e.key.toLowerCase(), mod = e.ctrlKey || e.metaKey;
    if (!mod && (key === "delete" || key === "backspace")) {
      e.preventDefault(); e.stopPropagation(); if (!e.repeat && !drag) removeBand(selected);
    }
  },true);
  const resize = new ResizeObserver(render); resize.observe(well);
  ed.observers.push({disconnect() { resize.disconnect(); release(); }});
  ed.charts.push({live:true,render}); render();
}
