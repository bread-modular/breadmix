// The drag of the seek line, the ruler, the overview and the lane grips, in Node:
//   node --test tests/web/drag.test.js
import test from "node:test";
import assert from "node:assert/strict";
import { drag } from "../../web/js/drag.js";

// A node that writes down what the drag does.
function rig({ can, capture = () => {} } = {}) {
  const node = new EventTarget(), log = [];
  node.setPointerCapture = (id) => { log.push(`capture ${id}`); capture(); };
  drag(node, { can, start: (e) => log.push(`start ${e.clientX}`), move: (e) => log.push(`move ${e.clientX}`), end: (done) => log.push(`end ${done}`) });
  const send = (type, clientX = 0, button = 0, pointerId = 7) => {
    const e = Object.assign(new Event(type, { cancelable: true }), { clientX, button, pointerId });
    node.dispatchEvent(e);
    return e.defaultPrevented;
  };
  return { log, send };
}

test("press, drag, let go; nothing before and nothing after", () => {
  const { log, send } = rig();
  send("pointermove", 1);
  send("pointerup");
  assert.deepEqual(log, []);
  assert.equal(send("pointerdown", 2), true);
  send("pointermove", 3);
  send("pointerup");
  send("pointermove", 4);
  send("pointercancel");
  assert.deepEqual(log, ["start 2", "capture 7", "move 3", "end true"]);
});

test("a cancelled drag ends as not done, once, and the next one works", () => {
  const { log, send } = rig();
  send("pointerdown", 1);
  send("pointercancel");
  send("pointerup");
  send("pointerdown", 2);
  send("pointerup");
  assert.deepEqual(log, ["start 1", "capture 7", "end false", "start 2", "capture 7", "end true"]);
});

test("another button, or a drag that may not begin, is left to the page", () => {
  let may = false;
  const { log, send } = rig({ can: () => may });
  assert.equal(send("pointerdown", 1), false);
  may = true;
  assert.equal(send("pointerdown", 1, 2), false);
  send("pointermove", 2);
  send("pointerup");
  assert.deepEqual(log, []);
  assert.equal(send("pointerdown", 3), true);
  may = false;                                       // asked at the start only
  send("pointermove", 4);
  send("pointerup");
  assert.deepEqual(log, ["start 3", "capture 7", "move 4", "end true"]);
});

test("a pointer that cannot be captured still drags; end may be left out", () => {
  const { log, send } = rig({ capture: () => { throw new Error("no such pointer"); } });
  send("pointerdown", 1);
  send("pointermove", 2);
  send("pointerup");
  assert.deepEqual(log, ["start 1", "capture 7", "move 2", "end true"]);

  const node = new EventTarget(), moves = [];
  drag(node, { start: () => {}, move: () => moves.push(1) });
  for (const t of ["pointerdown", "pointermove", "pointerup", "pointermove"]) node.dispatchEvent(Object.assign(new Event(t), { button: 0, pointerId: 1 }));
  assert.equal(moves.length, 1);
});

test("a second finger neither steals nor moves nor ends the first one's drag", () => {
  const { log, send } = rig();
  send("pointerdown", 1, 0, 7);
  assert.equal(send("pointerdown", 2, 0, 8), false);  // left to the page
  send("pointermove", 3, 0, 8);
  send("pointermove", 4, 0, 7);
  send("pointerup", 0, 0, 8);
  send("pointercancel", 0, 0, 8);
  send("lostpointercapture", 0, 0, 8);
  send("pointermove", 5, 0, 7);
  send("pointerup", 0, 0, 7);
  send("pointermove", 6, 0, 8);                      // the second finger, still down, does nothing
  send("pointerup", 0, 0, 8);
  assert.deepEqual(log, ["start 1", "capture 7", "move 4", "move 5", "end true"]);
  send("pointerdown", 7, 0, 8);                      // once free, any pointer may begin
  send("pointerup", 0, 0, 8);
  assert.deepEqual(log.slice(5), ["start 7", "capture 8", "end true"]);
});

test("a capture lost mid-drag ends it as not done; the release after a let go does not end it twice", () => {
  const { log, send } = rig();
  send("pointerdown", 1);
  send("lostpointercapture");
  send("pointermove", 2);
  send("pointerup");
  assert.deepEqual(log, ["start 1", "capture 7", "end false"]);

  log.length = 0;
  send("pointerdown", 3);
  send("pointerup");
  send("lostpointercapture");                        // the browser releases the capture after pointerup
  send("pointercancel");
  assert.deepEqual(log, ["start 3", "capture 7", "end true"]);
});
