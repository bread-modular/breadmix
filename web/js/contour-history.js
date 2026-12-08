// Editor-local history, also available without an open session. Store only
// parameters touched by a local gesture; never replay a whole mixer snapshot.
export class ContourHistory {
  constructor() { this.past = []; this.future = []; this.replaying = false; }

  record(param, before, after, token, selected) {
    if (this.replaying || before === after) return;
    let entry = this.past.at(-1);
    if (!token || entry?.token !== token || this.future.length) {
      entry = { token, selected, changes: new Map() };
      this.past.push(entry);
      if (this.past.length > 128) this.past.shift();
    }
    this.future.length = 0;
    const initial = entry.changes.get(param)?.before ?? before;
    if (initial === after) entry.changes.delete(param);
    else entry.changes.set(param, {before: initial, after});
    if (!entry.changes.size) this.past.pop();
  }

  step(redo, read, write) {
    const from = redo ? this.future : this.past, to = redo ? this.past : this.future;
    const entry = from.at(-1);
    if (!entry) return;
    const changes = [...entry.changes], source = redo ? 'before' : 'after', target = redo ? 'after' : 'before';
    // A session undo or a second controller may have changed the same field.
    // Allow float round-trips, but don't overwrite a conflicting value.
    if (changes.some(([p,c]) => Math.abs(read(p)-c[source]) > 1e-6*Math.max(1, Math.abs(c[source])))) {
      this.past.length = this.future.length = 0;
      return;
    }
    this.replaying = true;
    try { for (const [p,c] of redo ? changes : changes.reverse()) write(p,c[target]); }
    finally { this.replaying = false; }
    from.pop(); entry.token = null; to.push(entry);
    return entry.selected;
  }
}
