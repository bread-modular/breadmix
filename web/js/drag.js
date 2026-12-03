// A press that is dragged and let go, for the things that follow one pointer: the seek line, the
// ruler, the overview and a lane's grip.  Faders, strip headers and the arrangement's picture have
// rules of their own (touch slop, sorting, two fingers) and do not use it.  No DOM is looked up.

// can(): may a drag begin?  start(e), move(e), end(done): done is false when the browser took the
// pointer away (pointercancel, or the capture lost before the pointer was let go).  Only the main
// button counts, and only the pointer that began the drag: a second finger is left to the page and
// cannot move or end the first one's drag.  move and end come only after a start, end only once.
export function drag(node, { can, start, move, end }) {
  let id = null;                                     // the pointer being followed, or null
  const stop = (done) => { id = null; end?.(done); };
  const mine = (e) => id !== null && e.pointerId === id;
  node.addEventListener("pointerdown", (e) => {
    if (id !== null || e.button !== 0 || (can && !can())) return;
    e.preventDefault();
    id = e.pointerId;
    start(e);
    try { node.setPointerCapture(e.pointerId); } catch { /* a scripted event has no real pointer */ }
  });
  node.addEventListener("pointermove", (e) => { if (mine(e)) move(e); });
  node.addEventListener("pointerup", (e) => { if (mine(e)) stop(true); });
  // After a normal let go the drag is already over, so the capture released with it is ignored.
  for (const t of ["pointercancel", "lostpointercapture"]) node.addEventListener(t, (e) => { if (mine(e)) stop(false); });
}
