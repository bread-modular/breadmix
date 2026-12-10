// Where a bus, a group and the master play: the list of their outputs, as the daemon says it and
// as the strips show it.  No DOM in here; tests/web/ runs it in Node.
//
// The contract is PROTOCOL.md 5.2.2:
//   state.buses[i].outputs   [{ device, left, right }], up to `limits.outputs`: device "" = into the
//                            master (at most once), otherwise a direct out, any two output channels
//                            (from 0) of that card; a mono bus uses `left` alone.  [] = it plays nowhere.
//   state.master.outputs     the master's further outputs, direct outs only, one less than a bus can
//                            have: its first output is the engine's (`engine.master.device`, `engine.out`).
//   commands                 OUTPUT_OPS below

const whole = (v, d = 0) => (Number.isInteger(v) && v >= 0 ? v : d);
const ref = (o) => (o?.device ? { device: String(o.device), left: whole(o.left ?? o.channel), right: whole(o.right, whole(o.left ?? o.channel) + 1) } : { device: "", left: 0, right: 0 });

// A bus's or group's outputs.  A state from before the lists had one `output` (`channel`: a pair);
// one without either plays into the master.
export function busOutputs(bus) {
  if (Array.isArray(bus?.outputs)) return bus.outputs.map(ref);
  return [ref(bus?.output)];
}
export const isMaster = (o) => !o?.device;
export const toMaster = (bus) => busOutputs(bus).some(isMaster);

// The master's: its own two outputs first (`main`, changed by engine.set), then the further ones.
export function masterOutputs(state) {
  const e = state?.engine, [left = 0, right = 1] = e?.out ?? [];
  return [{ main: true, device: e?.master?.device ?? "", left, right }, ...(state?.master?.outputs ?? []).map(ref)];
}

// "3+4" / "3" (a mono bus plays one channel), counted from 1 as the cards are labelled.
export const channelsText = (o, mono = false) => (mono ? `${o.left + 1}` : `${o.left + 1}+${o.right + 1}`);
// The one line of an output: "Master", "3+4 Scarlett 18i20", "no output" (a master without a card).
export function outputText(o, { mono = false, name = "" } = {}) {
  if (o.main && !o.device) return "no output";
  if (isMaster(o)) return "Master";
  return `${channelsText(o, mono)} ${name || o.device}`;
}
// Whether a direct out cannot play now: `card` is the open card with that id ({ channels }), if any.
export function outputMissing(o, card, mono = false) {
  if (isMaster(o)) return false;
  return !card || Math.max(o.left, mono ? o.left : o.right) >= card.channels;
}

// What "+" offers first: the next two outputs of `card` that none of `outs` uses (a mono bus: the
// next one), or the first ones when all are taken.
export function nextOutput(outs, card, mono = false) {
  const used = new Set();
  for (const o of outs) if (o.device === card.device) { used.add(o.left); if (!mono) used.add(o.right); }
  const n = card.channels ?? 0, step = mono ? 1 : 2;
  for (let c = 0; c + step <= n; c += step) if (!used.has(c) && (mono || !used.has(c + 1))) return { device: card.device, left: c, right: mono ? c : c + 1 };
  return { device: card.device, left: 0, right: mono || n < 2 ? 0 : 1 };
}

// The list with entry `at` replaced (`value` null: removed; `at` -1 or past the end: appended).
export function withOutput(outs, at, value) {
  const list = outs.map(ref);
  if (value === null) { if (at >= 0 && at < list.length) list.splice(at, 1); return list; }
  if (at >= 0 && at < list.length) list[at] = ref(value); else list.push(ref(value));
  return list;
}

// The commands, as [op, members].  A list replaces all the strip has; an output that stays plays on
// untouched.  A group is a bus: group_set says the same.
export const OUTPUT_OPS = Object.freeze({
  bus: (id, outputs, group = false) => [group ? "group_set" : "bus.set", { id, outputs }],
  master: (outputs) => ["master.set", { outputs: outputs.filter((o) => !o.main).map(({ device, left, right }) => ({ device, left, right })) }],
  width: (id, channels, group = false) => [group ? "group_set" : "bus.set", { id, channels }],
  role: (id, role) => ["bus.set", { id, role }],                              // "return" (a send bus) or "mix"
});
