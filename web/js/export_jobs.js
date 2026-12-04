// Daemon adapter for the arrangement's audio exports. The dialog owns one job; the server
// owns rendering and files. WebSocket updates are backed up by GET after reconnect or a missed tick.

const jobsIn = (m) => [m.exports, m.jobs].find(Array.isArray);
const terminalError = { failed: "The render failed.", error: "The render failed.", cancelled: "The export was cancelled.", canceled: "The export was cancelled." };

export class ExportJobs {
  constructor({ get, call, session, changed }) {
    this.get = get;
    this.call = call;
    this.session = session;
    this.changed = changed;
  }

  async refresh() {
    if (this.loading) return this.loading;
    const active = this.active, generation = active?.generation;
    this.problem = "";
    this.loading = (async () => {
      try {
        const res = await this.get("/api/exports", { cache: "no-store", signal: AbortSignal.timeout(5000) });
        if (!res.ok) {
          if (res.status === 404 || res.status === 501) throw new Error("Audio export is not available on this server.");
          throw new Error(`Could not check audio export (HTTP ${res.status}).`);
        }
        const data = await res.json(), list = jobsIn(data);
        if (!list) throw new Error("The server returned invalid export status.");
        this.info = data;
        if (active && this.active === active && active.generation === generation) {
          const job = list.find((j) => j.id === active.id);
          if (job) this.#apply(job);
          else if (this.session() !== active.session || ++active.missing >= 3) this.#finish(new Error("The server no longer has this export."));
        }
      } catch (err) {
        this.info = null;
        this.problem = err?.message || "Could not check audio export.";
        this.active?.progress("Waiting for export status…");
      }
    })();
    try { await this.loading; }
    finally { this.loading = null; this.changed(); }
  }

  message(m) {
    const active = this.active;
    if (!active) return;
    const job = jobsIn(m)?.find((j) => j.id === active.id);
    if (job) this.#apply(job);
    else this.refresh();
  }

  async start({ take, format, output, range, track }, progress) {
    const session = this.session(), members = { take, format, what: output };
    if (output === "track") members.track = track;
    if (range) [members.from, members.to] = range;
    const { id } = await this.call("export.start", members);
    if (id == null) throw new Error("The server did not return an export ID.");
    if (this.session() !== session) throw new Error("The session changed before export started.");
    return new Promise((resolve, reject) => {
      this.active = { id, session, progress, resolve, reject, generation: 0, missing: 0 };
      this.timer = setInterval(() => this.refresh(), 2000);
      this.refresh();   // the first tick can arrive before the start acknowledgement
    });
  }

  #apply(job) {
    const a = this.active;
    if (this.session() !== a.session) return this.#finish(new Error("The session changed during export."));
    a.generation++;
    a.missing = 0;
    if (["done", "ready", "completed"].includes(job.state)) return this.#finish(null, job.files);
    const failure = terminalError[job.state];
    if (typeof failure === "string") return this.#finish(new Error(job.error?.msg || job.error?.message || job.msg ||
      (typeof job.error === "string" && job.error) || failure));
    if (job.state === "queued") return a.progress("Export queued…");
    const n = job.progress, percent = typeof n === "number" && Number.isFinite(n) ? ` ${Math.round(Math.max(0, Math.min(100, n <= 1 ? n * 100 : n)))}%` : "";
    a.progress(`Exporting audio…${percent}`);
  }

  #finish(err, files) {
    const a = this.active;
    this.active = null;
    clearInterval(this.timer);
    if (err) a.reject(err); else a.resolve(files);
  }
}
