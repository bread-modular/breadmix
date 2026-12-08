// The exact settled response of src/fx/contour.c. In normalized analog
// coordinates, LP = 1/D, BP = jw/D and D = 1-w²+jkw (bilinear warp).
export const COLORS = ["#ba816d", "#699eae", "#9e88b7", "#859f78", "#b57e97"];
export const GAIN_SPANS = [12,18,24,36,48,72,96,144,192,240];
const limitGain = db => Math.min(30,Math.max(-30,db));
export const hasGain = type => type >= 1 && type <= 3;
export const defaultType = (hz, db) => hz < 80 ? (db < -8 ? 4 : 2) : hz > 6000 ? (db < -8 ? 5 : 3) : 1;
export function response(b, fs) {
  let k = 1 / b.q, g = Math.tan(Math.PI * Math.min(b.freq / fs, 0.45)), dry = 1, bp = 0, lp = 0;
  const a = 10 ** (b.gain / 40);
  switch (b.type) {
    case 1: k /= a * [1, 0.5, 2][b.curve]; bp = k * (a*a-1); break;
    case 2: g /= Math.sqrt(a); bp = k*(a-1); lp = a*a-1; break;
    case 3: g *= Math.sqrt(a); dry = a*a; bp = k*(a-dry); lp = 1-dry; break;
    case 4: bp = -k; lp = -1; break;
    case 5: dry = 0; lp = 1; break;
    case 6: dry = 0; bp = k; break;
    case 7: bp = -k; break;
  }
  return warped => {
    const w = warped / g, re = 1-w*w, im = k*w;
    return 10*Math.log10(Math.max(1e-16, ((dry*re+lp)**2 + (dry*im+bp*w)**2)/(re*re+im*im)));
  };
}

export function axes(w, h, fs, span = GAIN_SPANS[0]) {
  const left = 29, right = w-29, top = 14, bottom = h-21, maxHz = Math.min(20000, fs*0.45);
  const width = Math.max(1,right-left), height = Math.max(1,bottom-top), log = Math.log(maxHz/20);
  const y = d => top + (1-d/span)*height/2;
  return { left, right, top, bottom, height, maxHz, span, x: f => left+width*Math.log(f/20)/log,
    hz: x => 20*Math.exp(Math.min(1,Math.max(0,(x-left)/width))*log),
    y, gain: py => limitGain(span*(1-2*(py-top)/height)),
    handleY: d => y(Math.min(span,Math.max(-span,d))),
    level: d => bottom-height*Math.min(1, Math.max(0,(d+96)/96)) };
}

// Display ballistics only: preserve raw bins. Never blend across streams or gaps.
export function smoothSpectrum(last, frame, now = performance.now()) {
  if (!frame?.pre || !frame.post) return null;
  if (!last || frame.pre.length !== last.pre.length || frame.stream !== last.frame.stream || frame.rate !== last.frame.rate ||
      frame.frame < last.frame.frame || frame.at-last.frame.at > 500) {
    return {frame, at:now, moving:false, pre:frame.pre.slice(), post:frame.post.slice()};
  }
  if (last.frame === frame && !last.moving) return last;
  const dt = Math.max(0,now-last.at), rise = -Math.expm1(-dt/60), fall = -Math.expm1(-dt/210);
  last.moving = false;
  for (const name of ["pre","post"]) {
    const out = last[name], raw = frame[name];
    for (let i=0; i<out.length; i++) {
      const delta = raw[i]-out[i];
      if (Math.abs(delta) < 0.12) out[i] = raw[i];
      else { out[i] += delta*(delta>0 ? rise : fall); last.moving = true; }
    }
  }
  last.frame = frame; last.at = now; return last;
}

// A slope-limited cubic passes through each measured bin without adding peaks.
function spectrumPath(trace, a) {
  const path = new Path2D(), step = (a.x(20000)-a.left)/(trace.length-1);
  const y = trace.map(d => a.level(d));
  const slope = i => {
    const l = y[i]-y[Math.max(0,i-1)], r = y[Math.min(y.length-1,i+1)]-y[i];
    return l*r > 0 ? 2*l*r/(l+r) : 0;
  };
  path.moveTo(a.left,y[0]);
  for (let i=1; i<y.length; i++) {
    const x = a.left+i*step;
    path.bezierCurveTo(x-step*2/3,y[i-1]+slope(i-1)/3,x-step/3,y[i]-slope(i)/3,x,y[i]);
  }
  return path;
}

// Cache this model across meter frames. Include exact band centers so narrow
// resonances contribute to the range even on a small phone canvas.
export function responseModel(bands, selected, listen, fs, bypass, steps) {
  const hi = Math.min(20000,fs*.45), log = Math.log(hi/20);
  const fraction = Array.from({length:steps+1}, (_,i) => i/steps);
  for (const b of bands) if (b.type) fraction.push(Math.log(Math.min(hi,b.freq)/20)/log);
  fraction.sort((a,b) => a-b);
  const warped = fraction.map(t => Math.tan(Math.PI*20*Math.exp(log*t)/fs));
  const target = (listen-1)%bands.length, audition = listen && bands[target]?.type && bands[target]?.on;
  let focus = null;
  if (!bypass && audition && listen > bands.length) {
    const b = bands[target], g = Math.tan(Math.PI*Math.min(b.freq/fs,0.45));
    const k = 1/Math.max(3,b.q); // Focus band-pass from src/fx/contour.c
    // Half-power edges of the band-pass in warped frequency, then back to Hz.
    const edge = (Math.hypot(2,k)+k)/2;
    focus = {target, lowHz:Math.max(20,fs/Math.PI*Math.atan(g/edge)),
      highHz:Math.min(hi,fs/Math.PI*Math.atan(g*edge))};
  }
  const accent = focus?.target ?? selected;
  const sum = fraction.map(() => 0), gainSum = sum.slice();
  let highlight = null, highlightActive = false, extent = 0;
  for (const [i,b] of bands.entries()) {
    if (!b.type) continue;
    const gainBand = hasGain(b.type);
    if (gainBand) extent = Math.max(extent,Math.abs(b.gain)); // all handles stay reachable
    // Focus keeps the Full EQ curve for context; Solo still shows the audible curve.
    const active = !bypass && b.on && (focus || !audition || i === target);
    if (!active && i !== accent && i !== selected) continue;
    const values = warped.map(response(b,fs));
    if (i === accent) { highlight = values; highlightActive = active; }
    for (let k=0;k<values.length;k++) {
      const v = values[k];
      if (active) { sum[k] += v; if (gainBand) gainSum[k] += v; }
      if (i === selected) extent = Math.max(extent,gainBand ? Math.abs(v) : v);
    }
  }
  // Don't zoom out to fit the infinite attenuation of a notch or a pass filter.
  for (let k=0;k<sum.length;k++) extent = Math.max(extent,sum[k],Math.min(-sum[k],-gainSum[k]));
  const span = GAIN_SPANS.find(v => v >= extent*1.06) ?? GAIN_SPANS.at(-1);
  return {fraction,sum,highlight,highlightActive,accent,focus,span};
}

// Anchor the gain and pixels-to-dB mapping at pointerdown. Redrawing at a
// different span must not change the gain for the same pointer coordinates.
// In Auto, the outer part of the starting plot lets narrow views reach ±30 dB.
export function dragGain(base, start, delta, auto = true) {
  let db = start + delta*base;
  if (auto && base < 30) {
    const sign = Math.sign(db), edge = Math.min(1,Math.abs(db)/base);
    const knee = Math.max(.76,sign*start/base);
    if (edge > knee) db += sign*(30-base)*(edge-knee)/(1-knee);
  }
  return limitGain(db);
}

const AXIS_MS = 220;

// Retarget from the last drawn span and tick mix so rapid edits never snap back.
export function animateGainAxis(last, target, now, reducedMotion = false) {
  const settled = () => ({target, span:target, ticks:new Map([[target,1]]), from:null});
  if (!last || reducedMotion) return settled();
  const from = last.target !== target ? {span:last.span, ticks:last.ticks, at:now} : last.from;
  if (!from) return last;
  const t = (now-from.at)/AXIS_MS;
  if (t >= 1) return settled();
  const p = t*t*(3-2*t);
  const ticks = new Map([...from.ticks].map(([db,alpha]) => [db,alpha*(1-p)]));
  ticks.set(target,(ticks.get(target) ?? 0)+p);
  return {target, span:from.span+(target-from.span)*p, ticks, from};
}

export function drawPlot(canvas, bands, selected, fs, meter, display, palette, model, axis) {
  const w = canvas.clientWidth, h = canvas.clientHeight, ratio = window.devicePixelRatio || 1;
  if (!w || !h) return;
  if (canvas.width !== Math.round(w*ratio) || canvas.height !== Math.round(h*ratio)) {
    canvas.width = Math.round(w*ratio); canvas.height = Math.round(h*ratio);
  }
  const ctx = canvas.getContext("2d"), a = axes(w,h,fs,axis.span);
  ctx.setTransform(ratio,0,0,ratio,0,0); ctx.clearRect(0,0,w,h);
  ctx.font = "10px system-ui";
  function line(x,y,x1,y1,color) {
    ctx.beginPath(); ctx.strokeStyle = color; ctx.lineWidth = 1; ctx.moveTo(x,y); ctx.lineTo(x1,y1); ctx.stroke();
  }
  ctx.textAlign = "right";
  const maxTicks = h > 155 ? 3 : 2;
  const ticks = new Map([[0,1]]); // Shared ticks (especially 0 dB) don't flicker.
  for (const [span,alpha] of axis.ticks) {
    const step = [3,6,12,18,24,36,48,72,96,120].find(v => v >= span/maxTicks && span%v === 0) ?? span;
    for (let db=step;db<=span;db+=step) ticks.set(db,(ticks.get(db) ?? 0)+alpha);
  }
  for (const [db,weight] of ticks) {
    const y = a.y(db), outside = Math.max(a.top-y,y-a.bottom,0);
    ctx.globalAlpha = Math.min(1,weight)*Math.max(0,1-outside/7);
    if (!ctx.globalAlpha) continue;
    const row = Math.max(a.top,Math.min(a.bottom,y));
    for (const mark of db ? [db,-db] : [0]) {
      const py = mark < 0 ? a.top+a.bottom-row : row;
      line(a.left,py,a.right,py,mark ? "#292925" : "#575449");
      ctx.fillStyle = "#aaa99c"; ctx.fillText(mark > 0 ? `+${mark}` : mark, a.left-5,py+3);
    }
  }
  ctx.globalAlpha = 1;
  ctx.textAlign = "left"; ctx.fillStyle = "#97998f";
  for (const db of [0,-48,-96]) ctx.fillText(db,a.right+4,a.level(db)+3);
  ctx.textAlign = "center";
  for (const f of (w > 480 ? [20,50,100,200,500,1000,2000,5000,10000,20000] : [20,100,1000,10000])) {
    if (f > a.maxHz) continue;
    const x = a.x(f); line(x,a.top,x,a.bottom,"#2e2e29"); ctx.fillStyle = "#aaa99c";
    ctx.fillText(f < 1000 ? f : `${f/1000}k`, x,a.bottom+15);
  }
  ctx.save(); ctx.beginPath(); ctx.rect(a.left,a.top,a.right-a.left,a.bottom-a.top); ctx.clip();
  // Dashed pre over solid post keeps both visible even when they coincide.
  const traces = [];
  for (const name of ["post","pre"]) {
    if (!meter?.[name] || (display !== "both" && name !== display)) continue;
    const path = spectrumPath(meter[name],a), area = new Path2D(path);
    area.lineTo(a.x(20000),a.bottom); area.lineTo(a.left,a.bottom); area.closePath();
    const fade = ctx.createLinearGradient(0,a.top,0,a.bottom);
    fade.addColorStop(0,palette[name]); fade.addColorStop(1,"transparent");
    ctx.fillStyle = fade; ctx.globalAlpha = name === "post" ? .42 : .18; ctx.fill(area);
    traces.push({name,path});
  }
  ctx.globalAlpha = 1;
  for (const {name,path} of traces) {
    ctx.strokeStyle = palette[name]; ctx.lineWidth = name === "pre" ? 1.25 : 1.6;
    ctx.setLineDash(name === "pre" && display === "both" ? [3,3] : []); ctx.stroke(path);
  }
  ctx.setLineDash([]);
  function curve(values,color,weight,fill) {
    ctx.beginPath(); model.fraction.forEach((t,i) => {
      const x = a.left+t*(a.right-a.left); if (i) ctx.lineTo(x,a.y(values[i])); else ctx.moveTo(x,a.y(values[i]));
    });
    ctx.strokeStyle = color; ctx.lineWidth = weight; ctx.stroke();
    if (fill) { ctx.lineTo(a.right,a.y(0)); ctx.lineTo(a.left,a.y(0)); ctx.closePath(); ctx.fillStyle = fill; ctx.fill(); }
  }
  const {focus, accent} = model, muted = "#77786e";
  if (focus) {
    const lo = a.x(focus.lowHz), hi = a.x(focus.highHz), height = a.bottom-a.top;
    ctx.fillStyle = "rgba(16,16,15,.55)";
    ctx.fillRect(a.left,a.top,lo-a.left,height); ctx.fillRect(hi,a.top,a.right-hi,height);
    ctx.fillStyle = COLORS[accent]+"22"; ctx.fillRect(lo,a.top,hi-lo,height);
    line(lo,a.top,lo,a.bottom,COLORS[accent]+"99"); line(hi,a.top,hi,a.bottom,COLORS[accent]+"99");
    curve(model.sum,muted,2);
    ctx.save(); ctx.beginPath(); ctx.rect(lo,a.top,hi-lo,height); ctx.clip();
  }
  if (model.highlight) {
    ctx.setLineDash(model.highlightActive ? [] : [3,4]);
    // A wider outline remains visible under the sum even for a single band.
    curve(model.highlight,COLORS[accent],4.5,COLORS[accent]+"26");
  }
  ctx.setLineDash([]); curve(model.sum,palette.sum,2);
  if (focus) ctx.restore();
  ctx.restore();
  bands.forEach((b,i) => {
    if (!b.type) return;
    const color = focus && i !== focus.target ? muted : COLORS[i];
    const x = a.x(Math.min(b.freq,a.maxHz)), y = a.handleY(hasGain(b.type) ? b.gain : 0);
    ctx.beginPath(); ctx.arc(x,y,9,0,2*Math.PI); ctx.fillStyle = b.on ? color : "#353531"; ctx.fill();
    ctx.strokeStyle = b.on ? "#201f22" : color; ctx.lineWidth = 1.7; ctx.stroke();
    if (i === selected || i === focus?.target) { ctx.beginPath(); ctx.arc(x,y,11.5,0,2*Math.PI); ctx.strokeStyle = color; ctx.lineWidth = 2; ctx.stroke(); }
    ctx.fillStyle = b.on ? "#131318" : color; ctx.font = "bold 10px system-ui"; ctx.fillText(i+1,x,y+3.5);
  });
}
