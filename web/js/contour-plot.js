// The exact settled response of src/fx/contour.c. In normalized analog
// coordinates, LP = 1/D, BP = jw/D and D = 1-w²+jkw (bilinear warp).
export const COLORS = ["#ebbc8e", "#a9cbd6", "#c6b6db", "#baccab", "#dfaab5"];
export const hasGain = type => type >= 1 && type <= 3;
export const defaultType = (hz, db) => hz < 80 ? (db < -8 ? 4 : 2) : hz > 6000 ? (db < -8 ? 5 : 3) : 1;
export function response(b, fs, focus = false) {
  let k = 1 / b.q, g = Math.tan(Math.PI * Math.min(b.freq / fs, 0.45)), dry = 1, bp = 0, lp = 0;
  const a = 10 ** (b.gain / 40);
  if (focus) k = 1 / Math.max(3, b.q);
  switch (focus ? 6 : b.type) {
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

export function axes(w, h, fs) {
  const left = 29, right = w-29, top = 14, bottom = h-21, maxHz = Math.min(20000, fs*0.45);
  const width = Math.max(1,right-left), height = Math.max(1,bottom-top), log = Math.log(maxHz/20);
  return { left, right, top, bottom, maxHz, x: f => left+width*Math.log(f/20)/log,
    hz: x => 20*Math.exp(Math.min(1,Math.max(0,(x-left)/width))*log),
    y: d => top + (18-d)/36 * height, gain: y => Math.min(18,Math.max(-18,18-(y-top)/height*36)),
    level: d => bottom-height*Math.min(1, Math.max(0,(d+96)/96)) };
}

// Display ballistics only: preserve raw bins. Never blend across streams or gaps.
export function smoothSpectrum(last, frame, now = performance.now()) {
  if (!frame?.pre || !frame.post) return null;
  if (!last || frame.stream !== last.frame.stream || frame.rate !== last.frame.rate ||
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

export function drawPlot(canvas, bands, selected, listen, fs, meter, bypass, display, palette) {
  const w = canvas.clientWidth, h = canvas.clientHeight, ratio = window.devicePixelRatio || 1;
  if (!w || !h) return;
  if (canvas.width !== Math.round(w*ratio) || canvas.height !== Math.round(h*ratio)) {
    canvas.width = Math.round(w*ratio); canvas.height = Math.round(h*ratio);
  }
  const ctx = canvas.getContext("2d"), a = axes(w,h,fs);
  ctx.setTransform(ratio,0,0,ratio,0,0); ctx.clearRect(0,0,w,h);
  ctx.font = "10px system-ui";
  function line(x,y,x1,y1,color) {
    ctx.beginPath(); ctx.strokeStyle = color; ctx.lineWidth = 1; ctx.moveTo(x,y); ctx.lineTo(x1,y1); ctx.stroke();
  }
  ctx.textAlign = "right";
  for (const db of [-18,-12,-6,0,6,12,18]) {
    const y = a.y(db); line(a.left,y,a.right,y,db ? "#292925" : "#575449");
    if (h > 150 || db % 12 === 0) { ctx.fillStyle = "#aaa99c"; ctx.fillText(db > 0 ? `+${db}` : db, a.left-5,y+3); }
  }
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
    ctx.fillStyle = palette[name]; ctx.globalAlpha = name === "post" ? 0.13 : 0.06; ctx.fill(area);
    traces.push({name,path});
  }
  ctx.globalAlpha = 1;
  for (const {name,path} of traces) {
    ctx.strokeStyle = palette[name]; ctx.lineWidth = name === "pre" ? 2.6 : 1.8;
    ctx.setLineDash(name === "pre" ? [4,4] : []); ctx.stroke(path);
  }
  ctx.setLineDash([]);
  const target = (listen-1)%bands.length, audition = listen && bands[target]?.type && bands[target]?.on;
  const curves = bands.map((b,i) => b.type && response(b,fs,audition && listen > bands.length && i === target));
  const points = Math.max(64,Math.min(600,Math.ceil((a.right-a.left)/2)));
  const xs = Array.from({length: points+1}, (_,i) => a.left+(a.right-a.left)*i/points);
  const warped = xs.map(x => Math.tan(Math.PI*a.hz(x)/fs)), sum = xs.map(() => 0);
  function curve(values, color, weight, fill) {
    ctx.beginPath(); xs.forEach((x,i) => i ? ctx.lineTo(x,a.y(values[i])) : ctx.moveTo(x,a.y(values[i])));
    ctx.strokeStyle = color; ctx.lineWidth = weight; ctx.stroke();
    if (fill) { ctx.lineTo(a.right,a.y(0)); ctx.lineTo(a.left,a.y(0)); ctx.closePath(); ctx.fillStyle = fill; ctx.fill(); }
  }
  bands.forEach((b,i) => {
    if (!curves[i]) return;
    const active = !bypass && b.on && (!audition || i === target), values = warped.map(curves[i]);
    if (active) values.forEach((v,k) => { sum[k] += v; });
    ctx.setLineDash(active ? [] : [3,4]);
    curve(values, COLORS[i]+(active ? "ed" : "77"),active ? (i === selected ? 3.6 : 2.8) : 1.4,
      active ? COLORS[i]+(i === selected ? "28" : "12") : null);
  });
  ctx.setLineDash([]); curve(sum,"#e3a443",1.65); ctx.restore();
  bands.forEach((b,i) => {
    if (!b.type) return;
    const x = a.x(Math.min(b.freq,a.maxHz)), y = a.y(hasGain(b.type) ? b.gain : 0);
    ctx.beginPath(); ctx.arc(x,y,8,0,2*Math.PI); ctx.fillStyle = b.on ? COLORS[i] : "#353531"; ctx.fill();
    ctx.strokeStyle = COLORS[i]; ctx.lineWidth = 1; ctx.stroke();
    if (i === selected) { ctx.beginPath(); ctx.arc(x,y,11,0,2*Math.PI); ctx.stroke(); }
    ctx.fillStyle = b.on ? "#232320" : COLORS[i]; ctx.font = "bold 10px system-ui"; ctx.fillText(i+1,x,y+3.5);
  });
}
