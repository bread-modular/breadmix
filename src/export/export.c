/*
 * export.c - the export's jobs and its thread (bm_export.h).
 *
 * The table of jobs is shared with the server thread under one mutex,
 * which is held only to copy or change a job, never during disk work.  The
 * thread takes the oldest queued job, renders it BM_EXPORT_CHUNK frames at
 * a time into every file at once, and makes the result appear by renaming
 * its directory (see bm_export.h).  Removing files (a deleted export, a
 * stale .part directory) is also its work, so the server thread never
 * waits for a disk.
 */
#include "export_private.h"

#include "breadmix/bm_platform.h"
#include "breadmix/bm_util.h"

#include <math.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MS 1000000ull
#define SPACE_CHECK_NS (1000u * MS)
#define DEFAULT_RECORDING_RATE (16ull << 20)
#define MANIFEST_MAX (64u * 1024u)

typedef struct job {
    bm_export_info      info;
    bm_export_snapshot *snap;        /* until it has run */
    atomic_bool         cancel;
    bool                forget;      /* deleted while running: drop it at the end */
} job;

struct bm_export {
    bm_export_config        cfg;
    const bm_export_source *src;
    bm_lame                *lame;
    char                    lame_version[32];

    bm_mutex  *mu;
    bm_cond   *cv;
    bm_thread *thread;
    bool       stop;                 /* under mu */
    job       *jobs[BM_EXPORT_MAX_JOBS];   /* by id, ascending */
    uint32_t   n_jobs;
    uint32_t   next_id;
    job       *running;
    /* directories to remove (deleted exports), under mu */
    char       trash[BM_EXPORT_MAX_JOBS][BM_PATH_LEN];
    uint32_t   n_trash;

    atomic_uint rev;
    atomic_bool recording;

    /* the thread's own */
    float     *buf;                  /* BM_EXPORT_CHUNK stereo frames */
};

const char *bm_export_what_name(uint8_t what)
{
    switch (what) {
    case BM_EXPORT_MASTER: return "master";
    case BM_EXPORT_STEMS: return "stems";
    case BM_EXPORT_TRACK: return "track";
    default: return "?";
    }
}

const char *bm_export_format_name(uint8_t format)
{
    return format == BM_EXPORT_MP3 ? "mp3" : format == BM_EXPORT_WAV ? "wav" : "?";
}

const char *bm_export_state_name(uint8_t state)
{
    static const char *const names[] = { "queued", "running", "done", "failed", "cancelled" };
    return state < BM_ARRAY_LEN(names) ? names[state] : "?";
}

static void bump(bm_export *e)
{
    atomic_fetch_add(&e->rev, 1u);
}

/* ------------------------------------------------------------------------
 * Names
 * --------------------------------------------------------------------- */

/* A file name of [A-Za-z0-9._-] made from a track's name. */
static void clean_name(char *out, size_t len, const char *name)
{
    size_t n = 0;
    bool dash = false;
    for (const unsigned char *p = (const unsigned char *)name; *p && n + 1 < len; p++) {
        const bool ok = (*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') ||
                        (*p >= '0' && *p <= '9') || *p == '_';
        if (ok) {
            out[n++] = (char)*p;
            dash = false;
        } else if (n > 0 && !dash) {
            out[n++] = '-';
            dash = true;
        }
    }
    while (n > 0 && out[n - 1] == '-') n--;
    out[n] = '\0';
}

/* UTC date and time of a wall clock value, "20261204-060312". */
static void utc_stamp(int64_t ms, char out[32])
{
    int64_t s = ms / 1000, days = s / 86400, rem = s % 86400;
    if (rem < 0) {
        rem += 86400;
        days--;
    }
    /* days since 1970-01-01 -> civil date (H. Hinnant's algorithm) */
    days += 719468;
    const int64_t era = (days >= 0 ? days : days - 146096) / 146097;
    const int64_t doe = days - era * 146097;
    const int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const int64_t mp = (5 * doy + 2) / 153;
    const int64_t d = doy - (153 * mp + 2) / 5 + 1;
    const int64_t m = mp < 10 ? mp + 3 : mp - 9;
    const int64_t y = yoe + era * 400 + (m <= 2);
    snprintf(out, 32, "%04d%02d%02d-%02d%02d%02d", (int)(y % 10000), (int)m, (int)d,
             (int)(rem / 3600), (int)(rem / 60 % 60), (int)(rem % 60));
}

/* The files of a job, in the order they are rendered. */
static void plan_files(bm_export_info *info)
{
    const bm_export_request *rq = &info->rq;
    const char *ext = bm_export_format_name(rq->format);
    info->n_files = 0;
    if (rq->what == BM_EXPORT_MASTER || (rq->what == BM_EXPORT_STEMS && rq->with_master)) {
        bm_export_file_info *f = &info->files[info->n_files++];
        f->kind = 0;
        snprintf(f->name, sizeof f->name, "take-%04u-master.%s", (unsigned)rq->take, ext);
    }
    for (uint32_t i = 0; i < rq->n_tracks && info->n_files < BM_EXPORT_MAX_FILES; i++) {
        if (rq->what == BM_EXPORT_MASTER) break;
        if (rq->what == BM_EXPORT_TRACK && rq->track_ids[i] != rq->track_id) continue;
        char clean[BM_NAME_LEN];
        clean_name(clean, sizeof clean, rq->track_names[i]);
        bm_export_file_info *f = &info->files[info->n_files++];
        f->kind = 1;
        f->track_id = rq->track_ids[i];
        snprintf(f->name, sizeof f->name, "take-%04u-track-%02u%s%.40s.%s", (unsigned)rq->take,
                 (unsigned)rq->track_ids[i], clean[0] ? "-" : "", clean, ext);
    }
}

/* ------------------------------------------------------------------------
 * The API
 * --------------------------------------------------------------------- */

static void export_thread(void *arg);

bm_export *bm_export_create(const bm_export_config *cfg)
{
    bm_export *e = calloc(1, sizeof *e);
    if (!e) return NULL;
    if (cfg) e->cfg = *cfg;
    e->cfg.mp3_lib = NULL;   /* not kept */
    if (!e->cfg.reserve_bytes) e->cfg.reserve_bytes = BM_EXPORT_RESERVE;
    if (!e->cfg.recording_rate) e->cfg.recording_rate = DEFAULT_RECORDING_RATE;
    e->src = cfg && cfg->source ? cfg->source : bm_export_render_source();
    e->lame = bm_lame_load(cfg ? cfg->mp3_lib : NULL, e->lame_version, sizeof e->lame_version);
    e->next_id = 1;
    atomic_init(&e->rev, 1u);
    atomic_init(&e->recording, false);
    e->mu = bm_mutex_create();
    e->cv = bm_cond_create();
    e->buf = malloc(sizeof(float) * 2u * BM_EXPORT_CHUNK);
    if (!e->mu || !e->cv || !e->buf) {
        bm_export_destroy(e);
        return NULL;
    }
    e->thread = bm_thread_create("bm-export", BM_PRIO_NORMAL, export_thread, e);
    if (!e->thread) {
        bm_export_destroy(e);
        return NULL;
    }
    return e;
}

static void free_job(job *j)
{
    if (!j) return;
    free(j->snap);
    free(j);
}

void bm_export_destroy(bm_export *e)
{
    if (!e) return;
    if (e->thread) {
        bm_mutex_lock(e->mu);
        e->stop = true;
        if (e->running) atomic_store(&e->running->cancel, true);
        bm_cond_broadcast(e->cv);
        bm_mutex_unlock(e->mu);
        bm_thread_join(e->thread);
    }
    for (uint32_t i = 0; i < e->n_jobs; i++) free_job(e->jobs[i]);
    bm_lame_unload(e->lame);
    bm_cond_destroy(e->cv);
    bm_mutex_destroy(e->mu);
    free(e->buf);
    free(e);
}

void bm_export_get_caps(bm_export *e, bm_export_caps *out)
{
    memset(out, 0, sizeof *out);
    out->renderer = e->src != bm_export_render_source() || bm_export_have_renderer();
    out->mp3 = e->lame != NULL;
    bm_strlcpy(out->mp3_version, e->lame_version, sizeof out->mp3_version);
}

static bool ended(const job *j)
{
    return j->info.state >= BM_EXPORT_DONE;
}

static int check_request(bm_export *e, const bm_export_request *rq)
{
    if (!rq->session_dir[0] || rq->take == 0 || rq->sample_rate == 0) return BM_ERR_INVALID;
    if (rq->from >= rq->to) return BM_ERR_INVALID;
    if (rq->what > BM_EXPORT_TRACK || rq->n_tracks > BM_MAX_TRACKS) return BM_ERR_INVALID;
    if (rq->format == BM_EXPORT_WAV) {
        if (rq->bits != 16 && rq->bits != 24) return BM_ERR_INVALID;
    } else if (rq->format == BM_EXPORT_MP3) {
        if (rq->kbps != 128 && rq->kbps != 160 && rq->kbps != 192 && rq->kbps != 256 &&
            rq->kbps != 320)
            return BM_ERR_INVALID;
        if (!e->lame) return BM_ERR_UNSUPPORTED;
    } else {
        return BM_ERR_INVALID;
    }
    if (rq->what == BM_EXPORT_TRACK) {
        uint32_t i = 0;
        while (i < rq->n_tracks && rq->track_ids[i] != rq->track_id) i++;
        if (i == rq->n_tracks) return BM_ERR_NOT_FOUND;
    }
    if (rq->what == BM_EXPORT_STEMS && rq->n_tracks == 0 && !rq->with_master)
        return BM_ERR_INVALID;
    if (e->src == bm_export_render_source() && !bm_export_have_renderer())
        return BM_ERR_UNSUPPORTED;
    return BM_OK;
}

int bm_export_submit(bm_export *e, const bm_export_request *rq, const bm_export_snapshot *snap,
                     uint32_t *id)
{
    if (!e || !rq || !snap) return BM_ERR_INVALID;
    int rc = check_request(e, rq);
    if (rc != BM_OK) return rc;
    job *j = calloc(1, sizeof *j);
    if (!j) return BM_ERR_NOMEM;
    j->snap = malloc(sizeof *j->snap);
    if (!j->snap) {
        free(j);
        return BM_ERR_NOMEM;
    }
    *j->snap = *snap;
    j->info.rq = *rq;
    j->info.state = BM_EXPORT_QUEUED;
    j->info.created_ms = bm_wallclock_ms();
    atomic_init(&j->cancel, false);
    plan_files(&j->info);

    bm_mutex_lock(e->mu);
    uint32_t queued = 0;
    for (uint32_t i = 0; i < e->n_jobs; i++) queued += e->jobs[i]->info.state == BM_EXPORT_QUEUED;
    rc = queued >= BM_EXPORT_MAX_QUEUED ? BM_ERR_FULL : BM_OK;
    if (rc == BM_OK && e->n_jobs == BM_EXPORT_MAX_JOBS) {
        /* forget the oldest that has ended (its files stay) */
        uint32_t i = 0;
        while (i < e->n_jobs && !ended(e->jobs[i])) i++;
        if (i == e->n_jobs) {
            rc = BM_ERR_FULL;
        } else {
            free_job(e->jobs[i]);
            memmove(&e->jobs[i], &e->jobs[i + 1], (e->n_jobs - i - 1) * sizeof e->jobs[0]);
            e->n_jobs--;
        }
    }
    if (rc == BM_OK) {
        j->info.id = e->next_id++;
        if (e->next_id == 0) e->next_id = 1;
        e->jobs[e->n_jobs++] = j;
        if (id) *id = j->info.id;
        bump(e);
        bm_cond_broadcast(e->cv);
    }
    bm_mutex_unlock(e->mu);
    if (rc != BM_OK) free_job(j);
    return rc;
}

static int find(bm_export *e, uint32_t id)
{
    for (uint32_t i = 0; i < e->n_jobs; i++)
        if (e->jobs[i]->info.id == id) return (int)i;
    return -1;
}

int bm_export_cancel(bm_export *e, uint32_t id)
{
    bm_mutex_lock(e->mu);
    const int i = find(e, id);
    int rc = BM_ERR_NOT_FOUND;
    if (i >= 0) {
        job *j = e->jobs[i];
        if (ended(j)) {
            rc = BM_ERR_STATE;
        } else {
            rc = BM_OK;
            atomic_store(&j->cancel, true);
            if (j->info.state == BM_EXPORT_QUEUED) {
                j->info.state = BM_EXPORT_CANCELLED;
                free(j->snap);
                j->snap = NULL;
                bump(e);
            }
        }
    }
    bm_mutex_unlock(e->mu);
    return rc;
}

int bm_export_delete(bm_export *e, uint32_t id)
{
    bm_mutex_lock(e->mu);
    const int i = find(e, id);
    int rc = i < 0 ? BM_ERR_NOT_FOUND : BM_OK;
    if (i >= 0) {
        job *j = e->jobs[i];
        if (j == e->running) {
            atomic_store(&j->cancel, true);
            j->forget = true;   /* the thread removes its .part and drops it */
        } else {
            if (j->info.state == BM_EXPORT_DONE && e->n_trash < BM_EXPORT_MAX_JOBS)
                bm_strlcpy(e->trash[e->n_trash++], j->info.dir, BM_PATH_LEN);
            free_job(j);
            memmove(&e->jobs[i], &e->jobs[i + 1], (e->n_jobs - (uint32_t)i - 1) * sizeof e->jobs[0]);
            e->n_jobs--;
            bm_cond_broadcast(e->cv);
        }
        bump(e);
    }
    bm_mutex_unlock(e->mu);
    return rc;
}

uint32_t bm_export_revision(bm_export *e)
{
    return atomic_load(&e->rev);
}

void bm_export_set_recording(bm_export *e, bool recording)
{
    atomic_store(&e->recording, recording);
}

int bm_export_list(bm_export *e, const char *session_dir, bm_export_info *out, int max)
{
    int n = 0;
    bm_mutex_lock(e->mu);
    for (uint32_t i = 0; i < e->n_jobs; i++) {
        const job *j = e->jobs[i];
        if (session_dir && strcmp(session_dir, j->info.rq.session_dir) != 0) continue;
        if (j->forget) continue;
        if (n < max) {
            out[n] = j->info;
            memset(out[n].rq.track_names, 0, sizeof out[n].rq.track_names);
        }
        n++;
    }
    bm_mutex_unlock(e->mu);
    return n;
}

int bm_export_file_path(bm_export *e, const char *session_dir, uint32_t id, const char *name,
                        char *path, size_t path_len, uint8_t *format)
{
    int rc = BM_ERR_NOT_FOUND;
    bm_mutex_lock(e->mu);
    const int i = find(e, id);
    if (i >= 0) {
        const bm_export_info *info = &e->jobs[i]->info;
        if (info->state == BM_EXPORT_DONE && !e->jobs[i]->forget &&
            (!session_dir || strcmp(session_dir, info->rq.session_dir) == 0)) {
            for (uint32_t f = 0; f < info->n_files; f++) {
                if (strcmp(info->files[f].name, name) != 0) continue;
                if (bm_path_join(path, path_len, info->dir, name)) {
                    if (format) *format = info->rq.format;
                    rc = BM_OK;
                }
                break;
            }
        }
    }
    bm_mutex_unlock(e->mu);
    return rc;
}

/* ------------------------------------------------------------------------
 * The disk
 * --------------------------------------------------------------------- */

typedef struct dir_walk {
    char        dir[BM_PATH_LEN];
    bool        stale_parts;     /* exports/: remove ".*.part" directories */
} dir_walk;

static bool remove_entry(void *user, const char *name, bool is_dir)
{
    const dir_walk *w = user;
    char path[BM_PATH_LEN];
    if (is_dir || !bm_path_join(path, sizeof path, w->dir, name)) return true;
    bm_fs_remove(path);
    return true;
}

/* Removes the files of a directory of ours, then the directory. */
static void remove_dir(const char *dir)
{
    dir_walk w;
    memset(&w, 0, sizeof w);
    if (!bm_strlcpy(w.dir, dir, sizeof w.dir)) return;
    bm_fs_list(dir, remove_entry, &w);
    bm_fs_remove(dir);
}

static bool collect_part(void *user, const char *name, bool is_dir)
{
    const dir_walk *w = user;
    const size_t n = strlen(name);
    char path[BM_PATH_LEN];
    if (is_dir && name[0] == '.' && n > 6 && strcmp(name + n - 5, ".part") == 0 &&
        bm_path_join(path, sizeof path, w->dir, name))
        remove_dir(path);
    return true;
}

/* What a crash, or a failure that could not clean up, left: only this
 * thread writes .part directories, and it is not writing one now. */
static void remove_stale_parts(const char *exports)
{
    dir_walk w;
    memset(&w, 0, sizeof w);
    if (!bm_strlcpy(w.dir, exports, sizeof w.dir)) return;
    w.stale_parts = true;
    bm_fs_list(exports, collect_part, &w);
}

/* The manifest: what was made, for a person who finds the folder. */
static int write_manifest(const char *dir, const bm_export_info *info)
{
    char *t = malloc(MANIFEST_MAX);
    if (!t) return BM_ERR_NOMEM;
    const bm_export_request *rq = &info->rq;
    size_t n = 0;
#define PUT(...) do { int k_ = snprintf(t + n, MANIFEST_MAX - n, __VA_ARGS__); \
                      if (k_ < 0 || (size_t)k_ >= MANIFEST_MAX - n) { free(t); return BM_ERR_FULL; } \
                      n += (size_t)k_; } while (0)
    PUT("{\"format_version\":1,\"take\":%u,\"what\":\"%s\",\"from\":%llu,\"to\":%llu,"
        "\"take_sample_rate\":%u,\"format\":\"%s\"",
        (unsigned)rq->take, bm_export_what_name(rq->what), (unsigned long long)rq->from,
        (unsigned long long)rq->to, (unsigned)rq->sample_rate, bm_export_format_name(rq->format));
    if (rq->format == BM_EXPORT_WAV) PUT(",\"bits\":%u,\"sample_rate\":%u", rq->bits, (unsigned)rq->sample_rate);
    else PUT(",\"kbps\":%u,\"sample_rate\":%u", rq->kbps, (unsigned)bm_export_mp3_rate(rq->sample_rate));
    PUT(",\"created_ms\":%lld,\"files\":[", (long long)info->created_ms);
    for (uint32_t i = 0; i < info->n_files; i++) {
        const bm_export_file_info *f = &info->files[i];
        PUT("%s{\"name\":\"%s\",\"kind\":\"%s\"", i ? "," : "", f->name, f->kind ? "track" : "master");
        if (f->kind) PUT(",\"track\":%u", (unsigned)f->track_id);
        PUT(",\"bytes\":%llu,\"clipped\":%llu,\"peak\":%.6g}", (unsigned long long)f->bytes,
            (unsigned long long)f->clipped, (double)f->peak);
    }
    PUT("]}\n");
#undef PUT
    char path[BM_PATH_LEN];
    int rc = bm_path_join(path, sizeof path, dir, "export.json") ? bm_fs_write_atomic(path, t, n)
                                                                 : BM_ERR_INVALID;
    free(t);
    return rc;
}

/* ------------------------------------------------------------------------
 * One job
 * --------------------------------------------------------------------- */

typedef struct run {
    bm_export        *e;
    job              *j;
    bm_export_info    info;          /* the thread's copy; published by publish() */
    const bm_export_snapshot *snap;
    char              exports[BM_PATH_LEN], part[BM_PATH_LEN], final[BM_PATH_LEN];
    void             *src[BM_EXPORT_MAX_FILES];
    bm_export_writer *w[BM_EXPORT_MAX_FILES];
    uint32_t          out_rate;
    char              why[160];
} run;

static int fail(run *r, int rc, const char *fmt, ...) BM_PRINTF(3, 4);
static int fail(run *r, int rc, const char *fmt, ...)
{
    if (!r->why[0]) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(r->why, sizeof r->why, fmt, ap);
        va_end(ap);
    }
    return rc;
}

static void publish(run *r, uint8_t state, double progress)
{
    bm_export *e = r->e;
    bm_mutex_lock(e->mu);
    job *j = r->j;
    j->info.progress = progress;
    j->info.state = state;
    j->info.n_files = r->info.n_files;
    memcpy(j->info.files, r->info.files, sizeof j->info.files);
    bm_strlcpy(j->info.dir, r->info.dir, sizeof j->info.dir);
    bump(e);
    bm_mutex_unlock(e->mu);
}

static int free_space_ok(run *r, uint64_t need, uint64_t reserve)
{
    uint64_t free_bytes = 0;
    int rc = bm_fs_free_bytes(r->exports, &free_bytes);
    if (rc != BM_OK) return BM_OK;   /* no answer: the writes will tell */
    if (free_bytes < need + reserve)
        return fail(r, BM_ERR_NO_SPACE,
                    "not enough disk space: the export needs %llu MiB and %llu MiB must stay free",
                    (unsigned long long)(need >> 20), (unsigned long long)(reserve >> 20));
    return BM_OK;
}

static int make_dirs(run *r)
{
    const bm_export_request *rq = &r->info.rq;
    char stamp[32], name[128];
    if (!bm_path_join(r->exports, sizeof r->exports, rq->session_dir, "exports"))
        return fail(r, BM_ERR_INVALID, "the session's path is too long");
    int rc = bm_fs_mkdir_p(r->exports);
    if (rc != BM_OK) return fail(r, rc, "cannot make the exports folder of the session");
    remove_stale_parts(r->exports);

    utc_stamp(r->info.created_ms, stamp);
    for (unsigned n = 1; n < 100; n++) {
        bm_fs_info st;
        char part_name[140];
        snprintf(name, sizeof name, "take-%04u-%s-%s%s%.0u", (unsigned)rq->take, stamp,
                 bm_export_what_name(rq->what), n > 1 ? "-" : "", n > 1 ? n : 0u);
        snprintf(part_name, sizeof part_name, ".%s.part", name);
        if (!bm_path_join(r->final, sizeof r->final, r->exports, name) ||
            !bm_path_join(r->part, sizeof r->part, r->exports, part_name))
            return fail(r, BM_ERR_INVALID, "the session's path is too long");
        if (bm_fs_stat(r->final, &st) == BM_ERR_NOT_FOUND) {
            rc = bm_fs_mkdir(r->part);
            if (rc == BM_OK) return BM_OK;
            if (rc != BM_ERR_EXISTS) return fail(r, rc, "cannot make a folder for the export");
        }
    }
    return fail(r, BM_ERR_EXISTS, "too many exports of this take at the same second");
}

static int open_all(run *r)
{
    bm_export *e = r->e;
    const bm_export_request *rq = &r->info.rq;
    for (uint32_t i = 0; i < r->info.n_files; i++) {
        const bm_export_file_info *f = &r->info.files[i];
        bm_export_target t = { f->kind, f->track_id };
        char why[120] = "";
        int rc = e->src->open(e->src->user, rq, r->snap, t, &r->src[i], why, sizeof why);
        if (rc != BM_OK) {
            r->src[i] = NULL;
            if (f->kind) return fail(r, rc, "track %u cannot be rendered%s%s", (unsigned)f->track_id,
                                     why[0] ? ": " : "", why);
            return fail(r, rc, "the master cannot be rendered%s%s", why[0] ? ": " : "", why);
        }
        char path[BM_PATH_LEN];
        if (!bm_path_join(path, sizeof path, r->part, f->name))
            return fail(r, BM_ERR_INVALID, "the session's path is too long");
        rc = rq->format == BM_EXPORT_MP3
                 ? bm_export_mp3_open(&r->w[i], e->lame, path, rq->sample_rate, rq->kbps)
                 : bm_export_wav_open(&r->w[i], path, rq->sample_rate, rq->bits);
        if (rc != BM_OK) return fail(r, rc, "cannot write %s: %s", f->name, bm_strerror(rc));
    }
    return BM_OK;
}

/* Counts samples beyond full scale, keeps the peak, makes a NaN or an
 * infinity silence (an encoder must not see them) and clips the rest to full
 * scale, so that every format clips as PROTOCOL.md 10 says (the WAV writer
 * would; LAME would encode the overshoot). */
static void measure(float *s, uint32_t n, bm_export_file_info *f)
{
    float peak = f->peak;
    uint64_t clipped = 0;
    for (uint32_t i = 0; i < n; i++) {
        float a = fabsf(s[i]);
        if (!(a <= 3.4e38f)) {   /* NaN, inf */
            s[i] = 0.0f;
            clipped++;
            continue;
        }
        if (a > peak) peak = a;
        if (a > 1.0f) {
            clipped++;
            s[i] = s[i] > 0.0f ? 1.0f : -1.0f;
        }
    }
    f->peak = peak;
    f->clipped += clipped;
}

static int render_all(run *r)
{
    bm_export *e = r->e;
    const bm_export_request *rq = &r->info.rq;
    const uint64_t total = rq->to - rq->from;
    const uint64_t bytes_per_frame = rq->format == BM_EXPORT_MP3
                                         ? (uint64_t)rq->kbps * 125u / rq->sample_rate + 1u
                                         : 2u * (rq->bits / 8u);
    uint64_t done = 0, budget_bytes = 0;
    uint64_t space_ns = bm_time_ns(), progress_ns = 0, slow_start = 0;
    bool slow = false;

    while (done < total) {
        if (atomic_load(&r->j->cancel)) return BM_ERR_STATE;
        const uint32_t want = (uint32_t)(total - done < BM_EXPORT_CHUNK ? total - done : BM_EXPORT_CHUNK);
        for (uint32_t i = 0; i < r->info.n_files; i++) {
            uint32_t got = 0;
            while (got < want) {
                int64_t n = e->src->read(r->src[i], e->buf + 2u * got, want - got);
                if (n < 0) return fail(r, (int)n, "rendering %s failed", r->info.files[i].name);
                if (n == 0 || (uint64_t)n > want - got)
                    return fail(r, BM_ERR_FORMAT, "the renderer gave %s a wrong length",
                                r->info.files[i].name);
                got += (uint32_t)n;
            }
            measure(e->buf, 2u * want, &r->info.files[i]);
            int rc = bm_export_writer_write(r->w[i], e->buf, want);
            if (rc == BM_ERR_NO_SPACE) return fail(r, rc, "the disk is full");
            if (rc != BM_OK) return fail(r, rc, "writing %s failed", r->info.files[i].name);
        }
        done += want;

        const uint64_t now = bm_time_ns();
        if (now - progress_ns >= 100u * MS || done == total) {
            progress_ns = now;
            publish(r, BM_EXPORT_RUNNING, (double)done / (double)total * 0.999);
        }
        if (now - space_ns >= SPACE_CHECK_NS) {
            space_ns = now;
            const uint64_t left = (total - done) * bytes_per_frame * r->info.n_files;
            int rc = free_space_ok(r, left, e->cfg.reserve_bytes / 2u);
            if (rc != BM_OK) return rc;
        }
        /* While a take is recorded the recorder has the disk: no more than
         * recording_rate bytes a second from here. */
        if (atomic_load(&e->recording)) {
            if (!slow) {
                slow = true;
                slow_start = now;
                budget_bytes = 0;
            }
            budget_bytes += (uint64_t)want * bytes_per_frame * r->info.n_files;
            const uint64_t due = slow_start + budget_bytes * 1000000000ull / e->cfg.recording_rate;
            if (due > now) bm_sleep_until_ns(due < now + 500u * MS ? due : now + 500u * MS);
        } else {
            slow = false;
        }
    }
    return BM_OK;
}

static void close_all(run *r, bool keep, int *rc)
{
    for (uint32_t i = 0; i < r->info.n_files; i++) {
        if (r->src[i]) r->e->src->close(r->src[i]);
        r->src[i] = NULL;
        if (r->w[i]) {
            int c = bm_export_writer_close(r->w[i], keep && *rc == BM_OK, &r->info.files[i].bytes);
            if (keep && *rc == BM_OK && c != BM_OK)
                *rc = fail(r, c, c == BM_ERR_NO_SPACE ? "the disk is full" : "finishing %s failed",
                           r->info.files[i].name);
        }
        r->w[i] = NULL;
    }
}

static int finish_dir(run *r)
{
    int rc = bm_fs_sync_dir(r->part);
    if (rc == BM_OK) rc = write_manifest(r->part, &r->info);
    if (rc != BM_OK) return fail(r, rc, "cannot write export.json");
    rc = bm_fs_rename(r->part, r->final);
    if (rc != BM_OK) return fail(r, rc, "cannot rename the export's folder");
    bm_fs_sync_dir(r->exports);
    bm_strlcpy(r->info.dir, r->final, sizeof r->info.dir);
    return BM_OK;
}

static void run_job(bm_export *e, job *j, const bm_export_snapshot *snap)
{
    run *r = calloc(1, sizeof *r);
    int rc = BM_ERR_NOMEM;
    if (r) {
        r->e = e;
        r->j = j;
        r->snap = snap;
        bm_mutex_lock(e->mu);
        r->info = j->info;
        bm_mutex_unlock(e->mu);

        const bm_export_request *rq = &r->info.rq;
        uint64_t need = 0;
        for (uint32_t i = 0; i < r->info.n_files; i++)
            need += bm_export_estimate(rq->format, rq->bits, rq->kbps, rq->sample_rate, rq->to - rq->from);
        rc = make_dirs(r);
        if (rc == BM_OK) rc = free_space_ok(r, need, e->cfg.reserve_bytes);
        if (rc == BM_OK) rc = open_all(r);
        if (rc == BM_OK) rc = render_all(r);
        close_all(r, true, &rc);
        if (rc == BM_OK && atomic_load(&j->cancel)) rc = BM_ERR_STATE;
        if (rc == BM_OK) rc = finish_dir(r);
        if (rc != BM_OK && r->part[0]) remove_dir(r->part);
    }

    bm_mutex_lock(e->mu);
    if (atomic_load(&j->cancel) && (rc == BM_OK || rc == BM_ERR_STATE)) {
        /* a cancel that came after the rename: the files go again */
        if (rc == BM_OK && r && e->n_trash < BM_EXPORT_MAX_JOBS)
            bm_strlcpy(e->trash[e->n_trash++], r->info.dir, BM_PATH_LEN);
        j->info.state = BM_EXPORT_CANCELLED;
    } else if (rc == BM_OK) {
        j->info.state = BM_EXPORT_DONE;
        j->info.progress = 1.0;
    } else {
        j->info.state = BM_EXPORT_FAILED;
        j->info.err = rc;
        snprintf(j->info.error, sizeof j->info.error, "%s", r && r->why[0] ? r->why : bm_strerror(rc));
    }
    if (r) {
        j->info.n_files = r->info.n_files;
        memcpy(j->info.files, r->info.files, sizeof j->info.files);
        bm_strlcpy(j->info.dir, j->info.state == BM_EXPORT_DONE ? r->info.dir : "", sizeof j->info.dir);
    }
    if (j->info.state == BM_EXPORT_FAILED)
        bm_log(BM_LOG_WARN, "export %u failed: %s", (unsigned)j->info.id, j->info.error);
    free(j->snap);
    j->snap = NULL;
    e->running = NULL;
    if (j->forget) {
        const int i = find(e, j->info.id);
        if (i >= 0) {
            memmove(&e->jobs[i], &e->jobs[i + 1], (e->n_jobs - (uint32_t)i - 1) * sizeof e->jobs[0]);
            e->n_jobs--;
        }
        free_job(j);
    }
    bump(e);
    bm_mutex_unlock(e->mu);
    free(r);
}

static void export_thread(void *arg)
{
    bm_export *e = arg;
    bm_mutex_lock(e->mu);
    while (!e->stop) {
        if (e->n_trash > 0) {
            char dir[BM_PATH_LEN];
            bm_strlcpy(dir, e->trash[--e->n_trash], sizeof dir);
            bm_mutex_unlock(e->mu);
            remove_dir(dir);
            bm_mutex_lock(e->mu);
            continue;
        }
        job *j = NULL;
        for (uint32_t i = 0; i < e->n_jobs && !j; i++)
            if (e->jobs[i]->info.state == BM_EXPORT_QUEUED) j = e->jobs[i];
        if (!j) {
            bm_cond_wait(e->cv, e->mu);
            continue;
        }
        j->info.state = BM_EXPORT_RUNNING;
        j->info.progress = 0.0;
        e->running = j;
        bump(e);
        const bm_export_snapshot *snap = j->snap;
        bm_mutex_unlock(e->mu);
        run_job(e, j, snap);
        bm_mutex_lock(e->mu);
    }
    bm_mutex_unlock(e->mu);
}
