/*
 * arrange.c - the two threads behind the arrangement view (bm_arrange.h).
 *
 * The list of takes belongs to the bm-peaks thread: only that thread
 * changes it or anything in it, always under the lock, and so may read it
 * without.  The bm-view thread looks at it under the lock, copies what it
 * needs, or keeps a take alive with a reference while it reads files.  No
 * file is touched with the lock held.
 */
#include "breadmix/bm_arrange.h"

#include "autoindex.h"
#include "breadmix/bm_edits.h"
#include "breadmix/bm_json.h"
#include "breadmix/bm_platform.h"
#include "breadmix/bm_rf64.h"
#include "breadmix/bm_session.h"
#include "breadmix/bm_transport.h"
#include "breadmix/bm_util.h"
#include "peaks.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LIVE_BYTES      (1u << 20)    /* of a track per look, while it is recorded */
#define SLICE_BYTES     (8u << 20)    /* of a track per step, otherwise */
#define AUTO_BYTES      (4u << 20)
#define QUEUE_MAX       256u
#define PROGRESS_MS     1000u         /* a revision at most this often for progress */
#define LANES_MAX       1024u
#define TAKE_JSON_MAX   (1u << 20)

typedef enum cache_state {
    CACHE_NONE = 0,          /* nothing to show: unfinished take, unreadable file */
    CACHE_BUILDING = 1,      /* as far as `frames` */
    CACHE_READY = 2,
    CACHE_FAILED = 3         /* cannot be written: no waveform */
} cache_state;

static const char *const cache_names[] = { "none", "building", "ready", "failed" };

/* What only bm-peaks looks at: never under the lock, so it must not lie in
 * anything that bm-view copies. */
typedef struct own {
    bm_pk_builder *b;
    bool     checked;        /* whether there is a good cache has been looked at */
} own;

typedef struct track {
    uint32_t id;
    uint8_t  channels;
    char     name[BM_NAME_LEN];
    char     file[64];
    cache_state state;
    uint64_t frames;         /* cached */
    uint64_t bins[BM_PK_LEVELS];
    own     *o;              /* set once, when the take is made */
} track;

typedef struct take {
    int      refs;           /* under the lock */
    uint32_t number;
    int64_t  start_ms;
    uint32_t sample_rate;
    uint64_t length;         /* 0 while it is recorded */
    bool     recording;      /* has its marker */
    bool     recovered;
    bool     live;           /* being recorded now */
    bool     recheck;        /* a query found a file of the cache missing */
    char     dir[BM_PATH_LEN];
    char     cache[BM_PATH_LEN];
    cache_state auto_state;
    bm_ai   *ai;
    uint32_t auto_lanes;     /* of them, with changes: for the revision */
    bm_edits edits;          /* what was deleted in it */
    uint32_t n_tracks;
    track    t[BM_MAX_TRACKS];
    own      o[BM_MAX_TRACKS];
} take;

typedef struct job {
    struct job *next;
    bm_arrange_query q;
} job;

typedef struct done {
    struct done *next;
    bm_arrange_reply r;
} done;

struct bm_arrange {
    bm_arrange_config cfg;
    bm_mutex  *lock;
    bm_cond   *work;             /* for bm-peaks */
    bm_cond   *ask;              /* for bm-view */
    bm_thread *builder, *viewer;
    bool       stop;

    bm_arrange_state state;      /* as last told */
    bool       scan_wanted;
    bool       busy;             /* bm-peaks has something to do */
    bool       again;            /* asked for while it was busy: look once more */
    bool       index_wanted;     /* somebody looks: automation indexes are made */
    uint32_t   rev;

    take     **takes;            /* ascending number */
    uint32_t   n_takes;

    job       *jobs, **jobs_end;
    uint32_t   n_jobs;
    done      *ready, **ready_end;

    /* bm-peaks only */
    bm_arrange_state cur;        /* what the list was made for */
    uint64_t   progress_ns;
    uint64_t   space_ns;
    bool       space_ok;
};

/* ------------------------------------------------------------------------
 * Takes
 * --------------------------------------------------------------------- */

static void take_free(take *t)
{
    bm_ai_close(t->ai);
    bm_edits_free(&t->edits);
    free(t);
}

static void take_unref(bm_arrange *a, take *t)
{
    bm_mutex_lock(a->lock);
    const bool last = --t->refs == 0;
    bm_mutex_unlock(a->lock);
    if (last) take_free(t);
}

static bool track_paths(const take *t, const track *tr, char audio[BM_PATH_LEN], char base[BM_PATH_LEN])
{
    char name[32];
    snprintf(name, sizeof name, "track-%04u", (unsigned)tr->id);
    return bm_path_join(audio, BM_PATH_LEN, t->dir, tr->file) &&
           bm_path_join(base, BM_PATH_LEN, t->cache, name);
}

/* The cache of a take that was deleted: its three files per track, and
 * nothing else that may lie there. */
static void remove_cache(const take *t)
{
    char audio[BM_PATH_LEN], base[BM_PATH_LEN], path[BM_PATH_LEN + 8];
    for (uint32_t i = 0; i < t->n_tracks; i++) {
        if (!track_paths(t, &t->t[i], audio, base)) continue;
        for (uint32_t L = 0; L < BM_PK_LEVELS; L++) {
            snprintf(path, sizeof path, "%s.p%u", base, (unsigned)L);
            (void)bm_fs_remove(path);
        }
    }
    (void)bm_fs_remove(t->cache);
}

/* bm-peaks: the take leaves the list, because it was deleted or because the
 * session was closed. */
static void take_drop(bm_arrange *a, uint32_t i, bool deleted)
{
    take *t = a->takes[i];
    for (uint32_t k = 0; k < t->n_tracks; k++) {
        bm_pk_end(t->t[k].o->b);
        t->t[k].o->b = NULL;
    }
    bm_mutex_lock(a->lock);
    memmove(&a->takes[i], &a->takes[i + 1], (a->n_takes - i - 1) * sizeof *a->takes);
    a->n_takes--;
    a->rev++;
    bm_mutex_unlock(a->lock);
    if (deleted) remove_cache(t);
    take_unref(a, t);
}

/* Which tracks the take has, from its take.json. */
static void read_tracks(take *t)
{
    char path[BM_PATH_LEN];
    char *text = NULL;
    size_t len;
    if (!bm_path_join(path, sizeof path, t->dir, "take.json") ||
        bm_fs_read_all(path, &text, &len, TAKE_JSON_MAX) != BM_OK)
        return;
    bm_json *v = bm_json_parse(text, len, NULL, 0);
    free(text);
    const bm_json *list = bm_json_get(v, "tracks");
    const size_t n = bm_json_typeof(list) == BM_JSON_ARRAY ? bm_json_len(list) : 0;
    for (size_t i = 0; i < n && t->n_tracks < BM_MAX_TRACKS; i++) {
        const bm_json *e = bm_json_at(list, i);
        const char *file = bm_json_str(bm_json_get(e, "file"), "");
        int64_t id, ch;
        track *tr = &t->t[t->n_tracks];
        tr->o = &t->o[t->n_tracks];
        if (!bm_json_int(bm_json_get(e, "id"), 1, UINT32_MAX, &id) ||
            !bm_json_int(bm_json_get(e, "channels"), 1, 2, &ch) || !*file || strchr(file, '/') ||
            !bm_strlcpy(tr->file, file, sizeof tr->file))
            continue;
        tr->id = (uint32_t)id;
        tr->channels = (uint8_t)ch;
        bm_strlcpy(tr->name, bm_json_str(bm_json_get(e, "name"), ""), sizeof tr->name);
        t->n_tracks++;
    }
    bm_json_free(v);
}

static take *take_new(const bm_arrange *a, const bm_take_entry *e)
{
    take *t = calloc(1, sizeof *t);
    if (!t) return NULL;
    char rel[48];
    snprintf(rel, sizeof rel, "cache/peaks/%04u", (unsigned)e->number);
    t->refs = 1;
    t->number = e->number;
    t->start_ms = e->start_unix_ms;
    t->sample_rate = e->sample_rate;
    bm_strlcpy(t->dir, e->dir, sizeof t->dir);
    if (!bm_path_join(t->cache, sizeof t->cache, a->cur.session_dir, rel)) {
        free(t);
        return NULL;
    }
    t->auto_state = CACHE_BUILDING;
    read_tracks(t);
    return t;
}

/* What a listing says about a take, new or known. */
static void take_refresh(bm_arrange *a, take *t, const bm_take_entry *e)
{
    const bool live = e->recording && a->cur.recording_take == e->number;
    bool changed = t->length != e->length || t->recording != e->recording ||
                   t->recovered != e->recovered || t->live != live;
    /* A take without its marker is complete: every cache is (re)checked,
     * one that was followed while it grew is finished.  One with the marker
     * that nobody records was cut short by a crash and not repaired: there is
     * nothing to show. */
    for (uint32_t i = 0; i < t->n_tracks; i++) {
        track *tr = &t->t[i];
        if (e->recording && !live) {
            bm_pk_end(tr->o->b);
            tr->o->b = NULL;
            bm_mutex_lock(a->lock);
            tr->state = CACHE_NONE;
            tr->frames = 0;
            bm_mutex_unlock(a->lock);
            tr->o->checked = false;
        } else if (tr->state == CACHE_FAILED && !live) {
            tr->o->checked = false;             /* try once more */
        } else if (t->live && !live) {
            tr->o->checked = tr->o->b != NULL;     /* go on with the builder we have */
        } else if (!e->recording && !tr->o->checked && tr->state == CACHE_NONE) {
            /* Not looked at yet, which is not "unreadable". */
            bm_mutex_lock(a->lock);
            tr->state = CACHE_BUILDING;
            bm_mutex_unlock(a->lock);
        }
    }
    /* What was deleted in it.  A file that cannot be read counts as none, as
     * it does for playback, which tells the user. */
    bm_edits edits;
    (void)bm_edits_load(t->dir, &edits);
    if (!bm_edits_equal(&edits, &t->edits)) changed = true;

    bm_mutex_lock(a->lock);
    bm_edits old = t->edits;
    t->edits = edits;
    /* The automation of a take that was cut short and not repaired is not
     * looked at either (its log may end anywhere): "none", not "building"
     * for ever.  Once it is repaired (or turns out to be the take that is
     * being recorded) it is looked at like any other. */
    if (e->recording && !live && !t->ai && t->auto_state == CACHE_BUILDING) {
        t->auto_state = CACHE_NONE;
        changed = true;
    } else if (((t->recording && !e->recording) || (live && !t->live)) && !t->ai &&
               t->auto_state == CACHE_NONE) {
        t->auto_state = CACHE_BUILDING;
        changed = true;
    }
    t->length = e->length;
    t->recording = e->recording;
    t->recovered = e->recovered;
    t->live = live;
    if (changed) a->rev++;
    bm_mutex_unlock(a->lock);
    bm_edits_free(&old);
}

/* bm-peaks: looks at the session again. */
static void scan(bm_arrange *a, const bm_arrange_state *st)
{
    if (strcmp(st->session_dir, a->cur.session_dir) != 0)
        while (a->n_takes) take_drop(a, a->n_takes - 1, false);
    a->cur = *st;
    a->space_ns = 0;

    int n = st->session_dir[0] ? bm_session_list_takes(st->session_dir, NULL, 0) : 0;
    bm_take_entry *list = n > 0 ? calloc((size_t)n, sizeof *list) : NULL;
    if (n > 0 && !list) return;
    if (n > 0) {
        const int m = bm_session_list_takes(st->session_dir, list, n);
        n = m < n ? m : n;
    }
    if (n < 0) {
        free(list);
        return;
    }
    for (uint32_t i = a->n_takes; i-- > 0;) {
        int k = 0;
        while (k < n && (list[k].number != a->takes[i]->number ||
                         list[k].start_unix_ms != a->takes[i]->start_ms))
            k++;
        if (k == n) take_drop(a, i, true);
    }
    for (int k = 0; k < n; k++) {
        uint32_t i = 0;
        while (i < a->n_takes && a->takes[i]->number < list[k].number) i++;
        if (i < a->n_takes && a->takes[i]->number == list[k].number) {
            take_refresh(a, a->takes[i], &list[k]);
            continue;
        }
        take *t = take_new(a, &list[k]);
        if (!t) break;
        take_refresh(a, t, &list[k]);
        take **more = malloc((a->n_takes + 1) * sizeof *more);
        if (!more) {
            take_free(t);
            break;
        }
        bm_mutex_lock(a->lock);
        for (uint32_t m = 0; m < i; m++) more[m] = a->takes[m];
        more[i] = t;
        for (uint32_t m = i; m < a->n_takes; m++) more[m + 1] = a->takes[m];
        take **old = a->takes;
        a->takes = more;
        a->n_takes++;
        a->rev++;
        bm_mutex_unlock(a->lock);
        free(old);
    }
    free(list);
}

/* ------------------------------------------------------------------------
 * bm-peaks: the peak caches
 * --------------------------------------------------------------------- */

static void set_track(bm_arrange *a, track *tr, cache_state state, uint64_t frames,
                      const uint64_t bins[BM_PK_LEVELS], bool tell)
{
    bm_mutex_lock(a->lock);
    if (tr->state != state) tell = true;
    tr->state = state;
    tr->frames = frames;
    if (bins) memcpy(tr->bins, bins, sizeof tr->bins);
    if (tell) a->rev++;
    bm_mutex_unlock(a->lock);
}

static void fail_track(bm_arrange *a, take *t, track *tr, int rc)
{
    bm_pk_end(tr->o->b);
    tr->o->b = NULL;
    tr->o->checked = true;
    set_track(a, tr, CACHE_FAILED, 0, NULL, true);
    bm_log(BM_LOG_WARN, "take %u, track %u: no waveform, its peak cache failed: %s",
           (unsigned)t->number, (unsigned)tr->id, bm_strerror(rc));
}

/* The cache gives way to the recordings long before the disk is full. */
static bool space(bm_arrange *a)
{
    const uint64_t now = bm_time_ns();
    if (!a->space_ns || now - a->space_ns > 2000000000ull) {
        uint64_t left;
        a->space_ns = now;
        a->space_ok = bm_fs_free_bytes(a->cur.session_dir, &left) != BM_OK ||
                      left >= a->cfg.min_free_bytes;
    }
    return a->space_ok;
}

static int begin_track(bm_arrange *a, take *t, track *tr)
{
    char audio[BM_PATH_LEN], base[BM_PATH_LEN];
    if (!track_paths(t, tr, audio, base)) return BM_ERR_INVALID;
    if (!space(a)) return BM_ERR_NO_SPACE;
    int rc = bm_fs_mkdir_p(t->cache);
    if (rc == BM_OK) rc = bm_pk_begin(&tr->o->b, audio, base);
    if (rc == BM_OK && bm_pk_source(tr->o->b)->channels != tr->channels) {
        bm_pk_end(tr->o->b);
        tr->o->b = NULL;
        rc = BM_ERR_FORMAT;
    }
    return rc;
}

static void publish(bm_arrange *a, track *tr, bool tell)
{
    uint64_t bins[BM_PK_LEVELS];
    bm_pk_bins(tr->o->b, bins);
    set_track(a, tr, CACHE_BUILDING, bins[0] << BM_PK_SHIFT(0), bins, tell);
}

/* The take being recorded: what the OS has of every track, at most
 * LIVE_BYTES each per look (which is many times real time), so that a cache
 * that fell behind never competes with the recorder for the disk. */
static void follow(bm_arrange *a, take *t)
{
    for (uint32_t i = 0; i < t->n_tracks; i++) {
        track *tr = &t->t[i];
        if (tr->state == CACHE_FAILED) continue;
        int rc = tr->o->b ? BM_OK : begin_track(a, t, tr);
        if (rc == BM_OK && !space(a)) rc = BM_ERR_NO_SPACE;
        int64_t have = rc == BM_OK ? bm_pk_audio_frames(bm_pk_source(tr->o->b)) : 0;
        int64_t got = have < 0 ? have : 0;
        if (rc == BM_OK && have > 0) got = bm_pk_feed(tr->o->b, (uint64_t)have, LIVE_BYTES);
        if (rc == BM_OK && got < 0) rc = (int)got;
        if (rc == BM_OK) publish(a, tr, false);
        else fail_track(a, t, tr, rc);
    }
}

/* A complete take's tracks that have not been looked at: is there a good
 * cache?  One take per call; true if there was one. */
static bool check_caches(bm_arrange *a)
{
    for (uint32_t i = 0; i < a->n_takes; i++) {
        take *t = a->takes[i];
        bool found = false;
        if (t->recording) continue;
        bm_mutex_lock(a->lock);
        const bool recheck = t->recheck;
        t->recheck = false;
        bm_mutex_unlock(a->lock);
        for (uint32_t k = 0; k < t->n_tracks; k++) {
            track *tr = &t->t[k];
            if (recheck && !tr->o->b) tr->o->checked = false;
            if (tr->o->checked) continue;
            char audio[BM_PATH_LEN], base[BM_PATH_LEN];
            bm_pk_audio src;
            uint64_t frames = 0;
            bm_rf64_reader *r = NULL;
            found = true;
            tr->o->checked = true;
            int rc = track_paths(t, tr, audio, base) ? bm_rf64_open(&r, audio, NULL, NULL, &frames)
                                                     : BM_ERR_INVALID;
            if (rc == BM_OK) bm_rf64_reader_close(r);
            if (rc == BM_OK) rc = bm_pk_audio_open(&src, audio);
            if (rc != BM_OK) {
                bm_log(BM_LOG_WARN, "take %u: %s cannot be read: %s", (unsigned)t->number, tr->file,
                       bm_strerror(rc));
                set_track(a, tr, CACHE_NONE, 0, NULL, true);
                continue;
            }
            if (src.channels == tr->channels && bm_pk_valid(base, &src, frames)) {
                uint64_t bins[BM_PK_LEVELS];
                for (uint32_t L = 0; L < BM_PK_LEVELS; L++)
                    bins[L] = (frames + (1ull << BM_PK_SHIFT(L)) - 1) >> BM_PK_SHIFT(L);
                set_track(a, tr, CACHE_READY, frames, bins, true);
            } else {
                set_track(a, tr, CACHE_BUILDING, 0, NULL, true);
            }
            bm_pk_audio_close(&src);
        }
        if (found) return true;
    }
    return false;
}

/* One slice of one track whose cache is missing or not finished: first the
 * ones already begun (the take that has just ended), then the newest. */
static bool build(bm_arrange *a)
{
    take *t = NULL;
    track *tr = NULL;
    for (uint32_t i = a->n_takes; i-- > 0;) {
        take *x = a->takes[i];
        if (x->recording) continue;
        for (uint32_t k = 0; k < x->n_tracks; k++)
            if (x->t[k].state == CACHE_BUILDING && (!tr || (!tr->o->b && x->t[k].o->b))) {
                t = x;
                tr = &x->t[k];
            }
        if (tr && tr->o->b) break;
    }
    if (!tr) return false;

    char audio[BM_PATH_LEN], base[BM_PATH_LEN];
    uint64_t total = 0;
    bm_rf64_reader *r = NULL;
    int rc = tr->o->b ? BM_OK : begin_track(a, t, tr);
    if (rc == BM_OK && !space(a)) rc = BM_ERR_NO_SPACE;
    if (rc == BM_OK && !track_paths(t, tr, audio, base)) rc = BM_ERR_INVALID;
    if (rc == BM_OK) rc = bm_rf64_open(&r, audio, NULL, NULL, &total);
    if (rc == BM_OK) bm_rf64_reader_close(r);
    if (rc == BM_OK && bm_pk_frames(tr->o->b) < total) {
        int64_t got = bm_pk_feed(tr->o->b, total, SLICE_BYTES);
        if (got < 0) rc = (int)got;
    }
    if (rc == BM_OK && bm_pk_frames(tr->o->b) >= total) {
        rc = bm_pk_finish(tr->o->b, total);
        if (rc == BM_OK) {
            uint64_t bins[BM_PK_LEVELS];
            bm_pk_bins(tr->o->b, bins);
            bm_pk_end(tr->o->b);
            tr->o->b = NULL;
            tr->o->checked = true;
            set_track(a, tr, CACHE_READY, total, bins, true);
            return true;
        }
    }
    if (rc != BM_OK) {
        fail_track(a, t, tr, rc);
        return true;
    }
    const uint64_t now = bm_time_ns();
    const bool tell = now - a->progress_ns >= PROGRESS_MS * 1000000ull;
    if (tell) a->progress_ns = now;
    publish(a, tr, tell);
    /* A take that plays needs the disk more than a waveform does. */
    if (a->cur.playing) bm_sleep_ns(200u * 1000000ull);
    return true;
}

/* ------------------------------------------------------------------------
 * bm-peaks: the automation indexes
 * --------------------------------------------------------------------- */

static void set_auto(bm_arrange *a, take *t, cache_state state)
{
    uint32_t with_changes = 0;
    if (t->ai) {
        bm_ai_lane_info *info = malloc(LANES_MAX * sizeof *info);
        const uint32_t n = info ? bm_ai_lanes(t->ai, info, LANES_MAX) : 0;
        for (uint32_t i = 0; i < n && i < LANES_MAX; i++) with_changes += info[i].changes > 0;
        free(info);
    }
    bm_mutex_lock(a->lock);
    if (t->auto_state != state || t->auto_lanes != with_changes) a->rev++;
    t->auto_state = state;
    t->auto_lanes = with_changes;
    bm_mutex_unlock(a->lock);
}

/* Reads more of a take's log.  True if there is more to read. */
static bool index_log(bm_arrange *a, take *t)
{
    if (!t->ai) {
        char path[BM_PATH_LEN];
        bm_ai *ai = NULL;
        int rc = bm_path_join(path, sizeof path, t->dir, "automation.bmal") ? bm_ai_open(&ai, path)
                                                                            : BM_ERR_INVALID;
        if (rc != BM_OK) {
            /* The take being recorded may get its log, or the log its
             * header, in a moment. */
            if (!t->live) set_auto(a, t, rc == BM_ERR_NOT_FOUND ? CACHE_NONE : CACHE_FAILED);
            return false;
        }
        bm_mutex_lock(a->lock);
        t->ai = ai;
        bm_mutex_unlock(a->lock);
    }
    int64_t n = bm_ai_update(t->ai, AUTO_BYTES);
    if (n < 0) {
        bm_log(BM_LOG_WARN, "take %u: its automation log cannot be read: %s", (unsigned)t->number,
               bm_strerror((int)n));
        set_auto(a, t, CACHE_FAILED);
        return false;
    }
    if (t->live || n == 0) set_auto(a, t, t->live ? CACHE_BUILDING : CACHE_READY);
    return n > 0;
}

/* ------------------------------------------------------------------------
 * The bm-peaks thread
 * --------------------------------------------------------------------- */

/* One piece of work.  True if there may be more at once. */
static bool step(bm_arrange *a)
{
    take *live = NULL;
    for (uint32_t i = 0; i < a->n_takes; i++)
        if (a->takes[i]->live) live = a->takes[i];
    if (live) {
        /* A cache deleted while it was being written: from the start, at the
         * pace of follow(). */
        bm_mutex_lock(a->lock);
        const bool recheck = live->recheck, wanted = a->index_wanted;
        live->recheck = false;
        bm_mutex_unlock(a->lock);
        for (uint32_t i = 0; recheck && i < live->n_tracks; i++) {
            char audio[BM_PATH_LEN], base[BM_PATH_LEN];
            if (!track_paths(live, &live->t[i], audio, base) || bm_pk_present(base)) continue;
            bm_pk_end(live->t[i].o->b);
            live->t[i].o->b = NULL;
        }
        follow(a, live);
        while (wanted && index_log(a, live)) {
        }
        return false;           /* nothing else while recording: the disk is the recorder's */
    }
    if (check_caches(a)) return true;
    bm_mutex_lock(a->lock);
    const bool wanted = a->index_wanted;
    bm_mutex_unlock(a->lock);
    for (uint32_t i = a->n_takes; wanted && i-- > 0;)
        if (!a->takes[i]->recording && a->takes[i]->auto_state == CACHE_BUILDING) {
            index_log(a, a->takes[i]);
            return true;
        }
    return build(a);
}

static void builder_thread(void *arg)
{
    bm_arrange *a = arg;
    bm_arrange_state *st = malloc(sizeof *st);
    bm_mutex_lock(a->lock);
    while (!a->stop) {
        if (a->scan_wanted && st) {
            a->scan_wanted = false;
            a->busy = true;
            *st = a->state;
            bm_mutex_unlock(a->lock);
            scan(a, st);
            bm_mutex_lock(a->lock);
            continue;
        }
        a->busy = true;
        a->again = false;
        bm_mutex_unlock(a->lock);
        bool more = step(a);
        bm_mutex_lock(a->lock);
        more = more || a->again;
        bool live = false;
        for (uint32_t i = 0; i < a->n_takes; i++) live = live || a->takes[i]->live || a->takes[i]->recheck;
        a->busy = more || live;
        if (!more && !a->scan_wanted && !a->stop) bm_cond_wait_ms(a->work, a->lock, live ? a->cfg.live_ms : 1000);
    }
    bm_mutex_unlock(a->lock);
    free(st);
    while (a->n_takes) take_drop(a, a->n_takes - 1, false);
}

/* ------------------------------------------------------------------------
 * The bm-view thread: answers
 * --------------------------------------------------------------------- */

static void le(uint8_t *p, uint64_t v, int bytes)
{
    for (int i = 0; i < bytes; i++) p[i] = (uint8_t)(v >> (8 * i));
}

static void lef(uint8_t *p, float f)
{
    union { float f; uint32_t u; } v;
    v.f = f;
    le(p, v.u, 4);
}

static void put_kv_int(bm_json_out *o, const char *key, int64_t v)
{
    bm_json_key(o, key);
    bm_json_put_int(o, v);
}

static void put_kv_str(bm_json_out *o, const char *key, const char *v)
{
    bm_json_key(o, key);
    bm_json_put_str(o, v);
}

static void put_kv_bool(bm_json_out *o, const char *key, bool v)
{
    bm_json_key(o, key);
    bm_json_put_bool(o, v);
}

/* A reference to every take, so that they can be looked at in peace. */
static take **hold_takes(bm_arrange *a, uint32_t *n, uint32_t *rate, uint32_t *rev)
{
    bm_mutex_lock(a->lock);
    take **list = malloc((a->n_takes + 1) * sizeof *list);
    *n = list ? a->n_takes : 0;
    *rate = a->state.sample_rate;
    *rev = a->rev;
    for (uint32_t i = 0; i < *n; i++) {
        list[i] = a->takes[i];
        list[i]->refs++;
    }
    bm_mutex_unlock(a->lock);
    return list;
}

static take *hold_take(bm_arrange *a, uint32_t number)
{
    take *t = NULL;
    bm_mutex_lock(a->lock);
    for (uint32_t i = 0; i < a->n_takes; i++)
        if (a->takes[i]->number == number) t = a->takes[i];
    if (t) t->refs++;
    bm_mutex_unlock(a->lock);
    return t;
}

static const char *const kind_names[] = { "track", "bus", "master" };
static const char *const param_names[] = { "gain", "pan", "mute", "solo", "send" };

/* The stretches that were deleted from a track, as [[from, to], ...]. */
static void put_cuts(bm_json_out *o, const bm_edits *e, uint32_t track_id)
{
    bm_span *s;
    const int n = bm_edits_spans(e, track_id, &s);
    bm_json_key(o, "cuts");
    bm_json_begin_array(o);
    for (int i = 0; i < n; i++) {
        bm_json_begin_array(o);
        bm_json_put_uint(o, s[i].from);
        bm_json_put_uint(o, s[i].to);
        bm_json_end_array(o);
    }
    bm_json_end_array(o);
    free(s);
}

static void put_lanes(bm_json_out *o, take *t, bm_ai *ai)
{
    bm_ai_lane_info *info = ai ? malloc(LANES_MAX * sizeof *info) : NULL;
    const uint32_t n = info ? bm_ai_lanes(ai, info, LANES_MAX) : 0;
    (void)t;
    bm_json_key(o, "lanes");
    bm_json_begin_array(o);
    for (uint32_t i = 0; i < n && i < LANES_MAX; i++) {
        const bm_ai_lane *l = &info[i].lane;
        bm_json_begin_object(o);
        put_kv_str(o, "t", kind_names[l->kind]);
        if (l->kind != BM_STRIP_MASTER) put_kv_int(o, "id", l->id);
        put_kv_str(o, "p", param_names[l->param]);
        if (l->param == BM_PARAM_SEND) put_kv_int(o, "bus", l->bus);
        put_kv_int(o, "n", (int64_t)info[i].changes);
        bm_json_end_object(o);
    }
    bm_json_end_array(o);
    free(info);
}

static void answer_layout(bm_arrange *a, bm_json_out *o, bm_arrange_reply *r)
{
    uint32_t n, rate, rev;
    take **list = hold_takes(a, &n, &rate, &rev);
    bm_json_out_clear(o);
    bm_json_begin_object(o);
    put_kv_int(o, "rev", rev);
    put_kv_int(o, "sample_rate", rate);
    bm_json_key(o, "takes");
    bm_json_begin_array(o);
    /* Takes lie end to end, in number order (PROTOCOL.md 9.1). */
    uint64_t pos = 0;
    for (uint32_t i = 0; i < n; i++) {
        take *t = list[i];
        struct { uint32_t number, rate; int64_t start; uint64_t len; bool rec, recovered, live; } c;
        track *tr = malloc(sizeof t->t);
        bm_ai *ai;
        cache_state as;
        bm_mutex_lock(a->lock);
        c.number = t->number;
        c.rate = t->sample_rate ? t->sample_rate : rate;
        c.start = t->start_ms;
        c.len = t->length;
        c.rec = t->recording;
        c.recovered = t->recovered;
        c.live = t->live;
        as = t->auto_state;
        ai = t->ai;
        const uint32_t nt = tr ? t->n_tracks : 0;
        if (tr) memcpy(tr, t->t, sizeof t->t);
        bm_edits edits;
        if (!bm_edits_copy(&edits, &t->edits)) bm_edits_init(&edits);
        bm_mutex_unlock(a->lock);
        /* The take being recorded has no length in its files yet. */
        for (uint32_t k = 0; c.live && k < nt; k++)
            if (tr[k].frames > c.len) c.len = tr[k].frames;

        bm_json_begin_object(o);
        put_kv_int(o, "take", c.number);
        put_kv_int(o, "pos", (int64_t)pos);
        put_kv_int(o, "length", (int64_t)c.len);
        put_kv_int(o, "sample_rate", c.rate);
        put_kv_int(o, "start_ms", c.start);
        put_kv_bool(o, "recording", c.rec);
        put_kv_bool(o, "live", c.live);
        put_kv_bool(o, "recovered", c.recovered);
        bm_json_key(o, "tracks");
        bm_json_begin_array(o);
        for (uint32_t k = 0; k < nt; k++) {
            bm_json_begin_object(o);
            put_kv_int(o, "id", tr[k].id);
            put_kv_str(o, "name", tr[k].name);
            put_kv_int(o, "channels", tr[k].channels);
            put_kv_str(o, "peaks", cache_names[tr[k].state]);
            put_kv_int(o, "frames", (int64_t)tr[k].frames);
            put_cuts(o, &edits, tr[k].id);
            bm_json_end_object(o);
        }
        bm_json_end_array(o);
        put_kv_int(o, "undo", edits.applied);
        put_kv_int(o, "redo", edits.n - edits.applied);
        bm_edits_free(&edits);
        put_kv_str(o, "auto", as == CACHE_FAILED ? "failed" : as == CACHE_NONE ? "none"
                              : as == CACHE_READY ? "ready" : "building");
        put_lanes(o, t, ai);
        bm_json_end_object(o);
        /* The transport's rule, not a second one (bm_transport.h). */
        const bm_take_entry on_timeline = { .length = c.len, .sample_rate = c.rate };
        pos += bm_timeline_length(&on_timeline, rate);
        free(tr);
    }
    bm_json_end_array(o);
    bm_json_end_object(o);
    for (uint32_t i = 0; i < n; i++) take_unref(a, list[i]);
    free(list);

    size_t len;
    const char *text = bm_json_out_text(o, &len);
    r->content_type = "application/json";
    r->body = text ? malloc(len) : NULL;
    r->status = r->body ? 200 : 500;
    if (r->body) {
        memcpy(r->body, text, len);
        r->len = len;
    }
}

#define PEAKS_HEAD  24u
#define TRACK_HEAD  24u

static void answer_peaks(bm_arrange *a, const bm_arrange_query *q, bm_arrange_reply *r)
{
    r->content_type = "application/octet-stream";
    take *t = hold_take(a, q->take);
    if (!t) {
        r->status = 404;
        return;
    }
    const size_t most = PEAKS_HEAD + q->n_list * (TRACK_HEAD + (size_t)q->n_cols * 2 * 4);
    uint8_t *body = malloc(most);
    int16_t *cols = malloc((size_t)q->n_cols * 2 * 2 * sizeof *cols);
    bm_pk_view *v = malloc(sizeof *v);
    if (!body || !cols || !v) {
        free(body);
        free(cols);
        free(v);
        take_unref(a, t);
        r->status = 500;
        return;
    }
    memset(body, 0, PEAKS_HEAD);
    memcpy(body, "BMPR", 4);
    le(body + 4, 1, 2);
    le(body + 6, q->n_list, 2);
    le(body + 8, q->take, 4);
    body[12] = (uint8_t)q->k;
    le(body + 16, q->first, 8);
    size_t at = PEAKS_HEAD;
    for (uint32_t i = 0; i < q->n_list; i++) {
        uint8_t *h = body + at;
        uint64_t known = 0;
        cache_state state = CACHE_NONE;
        uint32_t n = 0;
        uint8_t channels = 0;
        bool found = false;
        memset(h, 0, TRACK_HEAD);

        bm_mutex_lock(a->lock);
        for (uint32_t k = 0; k < t->n_tracks; k++) {
            const track *tr = &t->t[k];
            if (tr->id != q->track[i]) continue;
            found = track_paths(t, tr, v->audio, v->base);
            state = tr->state;
            channels = tr->channels;
            v->channels = tr->channels;
            v->complete = tr->state == CACHE_READY;
            v->frames = tr->frames;
            memcpy(v->bins, tr->bins, sizeof v->bins);
        }
        bm_mutex_unlock(a->lock);

        if (found && (state == CACHE_READY || state == CACHE_BUILDING)) {
            int rc = bm_pk_query(v, q->k, q->first, q->n_cols, cols, &known);
            if (rc == BM_OK) {
                n = q->n_cols;
            } else {
                /* Deleted behind our back, most likely: have it looked at. */
                bm_mutex_lock(a->lock);
                t->recheck = true;
                a->busy = a->again = true;      /* from now on, not from when it wakes up */
                bm_cond_signal(a->work);
                bm_mutex_unlock(a->lock);
                state = CACHE_BUILDING;
                known = 0;
            }
        }
        le(h, q->track[i], 4);
        h[4] = channels;
        h[5] = (uint8_t)state;
        le(h + 8, n, 4);
        le(h + 16, known, 8);
        at += TRACK_HEAD;
        for (size_t k = 0; k < (size_t)n * channels * 2; k++, at += 2) le(body + at, (uint16_t)cols[k], 2);
    }
    free(cols);
    free(v);
    take_unref(a, t);
    r->status = 200;
    r->body = body;
    r->len = at;
}

#define AUTO_HEAD  32u
#define LANE_HEAD  16u

static void answer_auto(bm_arrange *a, const bm_arrange_query *q, bm_arrange_reply *r)
{
    r->content_type = "application/octet-stream";
    take *t = hold_take(a, q->take);
    if (!t) {
        r->status = 404;
        return;
    }
    bm_ai_lane lanes[BM_ARRANGE_MAX_LIST];
    bm_ai_result res[BM_ARRANGE_MAX_LIST];
    memset(res, 0, sizeof res);
    for (uint32_t i = 0; i < q->n_list; i++)
        lanes[i] = (bm_ai_lane){ q->lane[i].kind, q->lane[i].param, q->lane[i].id, q->lane[i].bus };
    bm_mutex_lock(a->lock);
    bm_ai *ai = t->ai;                 /* lives as long as the take */
    const cache_state state = t->auto_state;
    bm_mutex_unlock(a->lock);

    int rc = ai ? bm_ai_query(ai, lanes, q->n_list, q->k, q->first, q->n_cols, res) : BM_OK;
    size_t len = AUTO_HEAD;
    for (uint32_t i = 0; rc == BM_OK && i < q->n_list; i++)
        len += LANE_HEAD + res[i].n * (res[i].mode == BM_AI_COLUMNS ? 12u : 16u);
    uint8_t *body = rc == BM_OK ? calloc(1, len) : NULL;
    if (!body) {
        if (rc == BM_OK) rc = BM_ERR_NOMEM;
        bm_log(BM_LOG_WARN, "take %u: automation query: %s", (unsigned)q->take, bm_strerror(rc));
        bm_ai_result_free(res, q->n_list);
        take_unref(a, t);
        r->status = 500;
        return;
    }
    memcpy(body, "BMAR", 4);
    le(body + 4, 1, 2);
    le(body + 6, q->n_list, 2);
    le(body + 8, q->take, 4);
    body[12] = (uint8_t)q->k;
    body[13] = (uint8_t)state;
    le(body + 16, q->first, 8);
    le(body + 24, q->n_cols, 4);
    uint8_t *p = body + AUTO_HEAD;
    for (uint32_t i = 0; i < q->n_list; i++) {
        p[0] = (uint8_t)res[i].mode;
        le(p + 4, res[i].n, 4);
        lef(p + 8, res[i].mode == BM_AI_NONE ? NAN : res[i].start);
        p += LANE_HEAD;
        for (uint32_t k = 0; k < res[i].n; k++) {
            if (res[i].mode == BM_AI_COLUMNS) {
                lef(p, res[i].cols[k].min);
                lef(p + 4, res[i].cols[k].max);
                lef(p + 8, res[i].cols[k].last);
                p += 12;
            } else {
                le(p, res[i].events[k].frame, 8);
                lef(p + 8, res[i].events[k].value);
                p += 16;
            }
        }
    }
    bm_ai_result_free(res, q->n_list);
    take_unref(a, t);
    r->status = 200;
    r->body = body;
    r->len = len;
}

static void viewer_thread(void *arg)
{
    bm_arrange *a = arg;
    bm_json_out *json = bm_json_out_create();
    bm_mutex_lock(a->lock);
    for (;;) {
        while (!a->stop && !a->jobs) bm_cond_wait(a->ask, a->lock);
        if (a->stop) break;
        job *j = a->jobs;
        a->jobs = j->next;
        if (!a->jobs) a->jobs_end = &a->jobs;
        bm_mutex_unlock(a->lock);

        done *d = calloc(1, sizeof *d);
        if (d) {
            d->r.tag = j->q.tag;
            d->r.content_type = "text/plain";
            d->r.status = 500;
            if (j->q.type == BM_ARRANGE_PEAKS) answer_peaks(a, &j->q, &d->r);
            else if (j->q.type == BM_ARRANGE_AUTO) answer_auto(a, &j->q, &d->r);
            else if (json) answer_layout(a, json, &d->r);
        }
        free(j);

        bm_mutex_lock(a->lock);
        a->n_jobs--;
        if (d) {
            *a->ready_end = d;
            a->ready_end = &d->next;
        }
    }
    bm_mutex_unlock(a->lock);
    bm_json_out_destroy(json);
}

/* ------------------------------------------------------------------------
 * The interface
 * --------------------------------------------------------------------- */

bm_arrange *bm_arrange_create(const bm_arrange_config *cfg)
{
    bm_arrange *a = calloc(1, sizeof *a);
    if (!a) return NULL;
    if (cfg) a->cfg = *cfg;
    if (!a->cfg.live_ms) a->cfg.live_ms = 200;
    if (!a->cfg.min_free_bytes) a->cfg.min_free_bytes = 256ull << 20;
    a->rev = 1;
    a->jobs_end = &a->jobs;
    a->ready_end = &a->ready;
    a->lock = bm_mutex_create();
    a->work = bm_cond_create();
    a->ask = bm_cond_create();
    if (a->lock && a->work && a->ask) {
        a->builder = bm_thread_create("bm-peaks", BM_PRIO_NORMAL, builder_thread, a);
        a->viewer = bm_thread_create("bm-view", BM_PRIO_NORMAL, viewer_thread, a);
    }
    if (!a->builder || !a->viewer) {
        bm_arrange_destroy(a);
        return NULL;
    }
    return a;
}

void bm_arrange_destroy(bm_arrange *a)
{
    if (!a) return;
    if (a->lock && a->work && a->ask) {
        bm_mutex_lock(a->lock);
        a->stop = true;
        bm_cond_broadcast(a->work);
        bm_cond_broadcast(a->ask);
        bm_mutex_unlock(a->lock);
    }
    bm_thread_join(a->builder);
    bm_thread_join(a->viewer);
    while (a->jobs) {
        job *j = a->jobs;
        a->jobs = j->next;
        free(j);
    }
    while (a->ready) {
        done *d = a->ready;
        a->ready = d->next;
        free(d->r.body);
        free(d);
    }
    free(a->takes);
    bm_cond_destroy(a->work);
    bm_cond_destroy(a->ask);
    bm_mutex_destroy(a->lock);
    free(a);
}

void bm_arrange_update(bm_arrange *a, const bm_arrange_state *st)
{
    bm_mutex_lock(a->lock);
    a->state = *st;
    a->scan_wanted = true;
    bm_cond_signal(a->work);
    bm_mutex_unlock(a->lock);
}

uint32_t bm_arrange_revision(bm_arrange *a)
{
    bm_mutex_lock(a->lock);
    const uint32_t rev = a->rev;
    bm_mutex_unlock(a->lock);
    return rev;
}

bool bm_arrange_submit(bm_arrange *a, const bm_arrange_query *q)
{
    job *j = malloc(sizeof *j);
    if (!j) return false;
    j->next = NULL;
    j->q = *q;
    bm_mutex_lock(a->lock);
    const bool ok = a->n_jobs < QUEUE_MAX;
    if (ok && !a->index_wanted) {
        a->index_wanted = true;      /* from the first look on */
        a->busy = a->again = true;
        bm_cond_signal(a->work);
    }
    if (ok) {
        a->n_jobs++;
        *a->jobs_end = j;
        a->jobs_end = &j->next;
        bm_cond_signal(a->ask);
    }
    bm_mutex_unlock(a->lock);
    if (!ok) free(j);
    return ok;
}

void bm_arrange_cancel(bm_arrange *a, uint64_t tag)
{
    job *gone = NULL;
    bm_mutex_lock(a->lock);
    for (job **at = &a->jobs; *at; at = &(*at)->next)
        if ((*at)->q.tag == tag) {
            gone = *at;
            *at = gone->next;
            if (!gone->next) a->jobs_end = at;
            a->n_jobs--;
            break;
        }
    bm_mutex_unlock(a->lock);
    free(gone);
}

bool bm_arrange_collect(bm_arrange *a, bm_arrange_reply *out)
{
    bm_mutex_lock(a->lock);
    done *d = a->ready;
    if (d) {
        a->ready = d->next;
        if (!a->ready) a->ready_end = &a->ready;
    }
    bm_mutex_unlock(a->lock);
    if (!d) return false;
    *out = d->r;
    free(d);
    return true;
}

bool bm_arrange_idle(bm_arrange *a)
{
    bm_mutex_lock(a->lock);
    const bool idle = !a->scan_wanted && !a->busy && !a->jobs && !a->n_jobs;
    bm_mutex_unlock(a->lock);
    return idle;
}

size_t bm_arrange_index_bytes(bm_arrange *a)
{
    uint32_t n, rate, rev;
    size_t sum = 0;
    take **list = hold_takes(a, &n, &rate, &rev);
    for (uint32_t i = 0; i < n; i++) {
        bm_mutex_lock(a->lock);
        bm_ai *ai = list[i]->ai;
        bm_mutex_unlock(a->lock);
        if (ai) sum += bm_ai_memory(ai);
        take_unref(a, list[i]);
    }
    free(list);
    return sum;
}
