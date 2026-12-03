/*
 * autolog.c - reading automation.bmal (bm_automation.h, "the log: reading").
 *
 * Memory is constant: one window of records.  The log of a take that is
 * still being recorded can be read too; it ends where it ended when it was
 * opened.
 */
#include "autolog_format.h"

#include "breadmix/bm_platform.h"
#include "breadmix/bm_util.h"

#include <stdlib.h>

#define WINDOW_BYTES (64u * 1024u)

struct bm_autolog {
    bm_file    *f;
    uint32_t    header, record, sample_rate, interval;
    uint64_t    n;              /* records */
    uint64_t    next;           /* index of the record bmal_next_record yields */
    uint64_t    group;          /* records of the key frame at frame 0 */
    bm_frames_t last_frame;     /* of the record before it (order check) */
    /* window */
    uint8_t    *buf;
    uint32_t    cap;            /* records it holds at most */
    uint64_t    win_first;
    uint32_t    win_n;
};

/* Record i, or NULL when it cannot be read. */
static const uint8_t *record_at(bm_autolog *l, uint64_t i)
{
    if (i >= l->n) return NULL;
    if (i < l->win_first || i >= l->win_first + l->win_n) {
        uint64_t want = l->n - i;
        if (want > l->cap) want = l->cap;
        l->win_n = 0;
        const int64_t got = bm_file_pread(l->f, l->buf, (size_t)want * l->record,
                                          l->header + i * l->record);
        if (got < (int64_t)l->record) return NULL;
        l->win_first = i;
        l->win_n = (uint32_t)((uint64_t)got / l->record);
    }
    return l->buf + (size_t)(i - l->win_first) * l->record;
}

int bm_autolog_open(bm_autolog **out, const char *take_dir)
{
    if (!out) return BM_ERR_INVALID;
    *out = NULL;
    char path[BM_PATH_LEN];
    if (!take_dir || !bm_path_join(path, sizeof path, take_dir, BMAL_NAME)) return BM_ERR_INVALID;

    bm_autolog *l = calloc(1, sizeof *l);
    if (!l) return BM_ERR_NOMEM;
    int rc = bm_file_open(&l->f, path, BM_FILE_READ);
    if (rc != BM_OK) {
        free(l);
        return rc;
    }
    uint8_t h[BMAL_HEADER];
    const int64_t got = bm_file_pread(l->f, h, sizeof h, 0);
    const int64_t size = bm_file_size(l->f);
    if (got < 0 || size < 0) {
        rc = BM_ERR_IO;
    } else if (got < (int64_t)sizeof h || memcmp(h, "BMAL", 4) != 0 ||
               bmal_get32(h + 4) != BMAL_FORMAT || bmal_get32(h + 8) < BMAL_HEADER ||
               bmal_get32(h + 12) < BMAL_RECORD || bmal_get32(h + 12) > 4096 ||
               bmal_get32(h + 16) == 0) {
        rc = BM_ERR_FORMAT;
    } else {
        l->header = bmal_get32(h + 8);
        l->record = bmal_get32(h + 12);
        l->sample_rate = bmal_get32(h + 16);
        l->interval = bmal_get32(h + 20);
        l->n = (uint64_t)size > l->header ? ((uint64_t)size - l->header) / l->record : 0;
        l->cap = WINDOW_BYTES / l->record;
        l->buf = malloc((size_t)l->cap * l->record);
        if (!l->buf) rc = BM_ERR_NOMEM;
    }
    if (rc != BM_OK) {
        bm_autolog_close(l);
        return rc;
    }
    /* Records that a crash left half written at the end (a take that has
     * not been through the recovery pass yet). */
    const uint8_t *r;
    while (l->n && (!(r = record_at(l, l->n - 1)) || !(r[14] & BM_AUTO_VALID))) l->n--;
    while ((r = record_at(l, l->group)) && (r[14] & BM_AUTO_KEYFRAME) && bmal_get64(r) == 0)
        l->group++;
    *out = l;
    return BM_OK;
}

void bm_autolog_close(bm_autolog *log)
{
    if (!log) return;
    bm_file_close(log->f);
    free(log->buf);
    free(log);
}

uint32_t bm_autolog_sample_rate(const bm_autolog *log)
{
    return log->sample_rate;
}

/* ---- in order ------------------------------------------------------------ */

void bmal_rewind(bm_autolog *l)
{
    l->next = 0;
    l->last_frame = 0;
}

int bmal_next_record(bm_autolog *l, bm_auto_event *out)
{
    const uint8_t *r = record_at(l, l->next);
    if (!r) return l->next < l->n ? BM_ERR_IO : BM_ERR_NOT_FOUND;
    /* A record that is none, or goes back in time, ends the log (6.2). */
    if (!(r[14] & BM_AUTO_VALID) || bmal_get64(r) < l->last_frame) {
        l->n = l->next;
        return BM_ERR_NOT_FOUND;
    }
    bmal_get_event(r, out);
    l->last_frame = out->frame;
    l->next++;
    return BM_OK;
}

int bm_autolog_next(bm_autolog *log, bm_auto_event *out)
{
    if (!log || !out) return BM_ERR_INVALID;
    int rc;
    do {
        rc = bmal_next_record(log, out);
    } while (rc == BM_OK && (out->flags & BM_AUTO_KEYFRAME));
    return rc;
}

/* ---- seek ---------------------------------------------------------------- */

/* Index of the first record at or after `frame` (l->n if none). */
static uint64_t lower_bound(bm_autolog *l, bm_frames_t frame)
{
    uint64_t lo = 0, hi = l->n;
    while (lo < hi) {
        const uint64_t mid = lo + (hi - lo) / 2;
        const uint8_t *r = record_at(l, mid);
        if (!r || bmal_get64(r) >= frame) hi = mid;
        else lo = mid + 1;
    }
    return lo;
}

/* The parameters seen so far: an open-addressed table of indexes into the
 * caller's array. */
typedef struct seen {
    uint32_t *slot;      /* index + 1; 0 = empty */
    uint32_t  mask;
} seen;

static uint32_t hash_param(const bm_auto_event *e)
{
    uint32_t h = e->strip_id * 0x9E3779B1u;
    h ^= (e->bus_id * 0x85EBCA77u) ^ ((uint32_t)e->strip_kind << 8) ^ e->param;
    h ^= h >> 15;
    h *= 0xC2B2AE3Du;
    return h ^ (h >> 13);
}

static bool same_param(const bm_auto_event *a, const bm_auto_event *b)
{
    return a->strip_id == b->strip_id && a->bus_id == b->bus_id && a->param == b->param &&
           a->strip_kind == b->strip_kind;
}

int bm_autolog_seek(bm_autolog *log, bm_frames_t take_frame, bm_auto_event *state, int max)
{
    if (!log || max < 0 || (max && !state)) return BM_ERR_INVALID;
    const uint64_t end = take_frame == UINT64_MAX ? log->n : lower_bound(log, take_frame + 1);

    /* The last key frame group at or before take_frame.  Groups stand at
     * multiples of the interval; after a crash, or in a take shorter than
     * one, the ones near the end may be missing, and the last one may be
     * cut short (a log that is being written, or was not repaired): it
     * counts only if it is as long as the one at frame 0. */
    uint64_t start = 0;
    const uint8_t *tail = end ? record_at(log, end - 1) : NULL;
    if (log->interval && tail) {
        const bm_frames_t last = bmal_get64(tail);
        for (bm_frames_t at = last - last % log->interval;; at -= log->interval) {
            const uint64_t i = lower_bound(log, at);
            const uint8_t *r = log->group && i + log->group <= end
                                   ? record_at(log, i + log->group - 1) : NULL;
            if (r && bmal_get64(r) == at && (r[14] & BM_AUTO_KEYFRAME)) {
                start = i;
                break;
            }
            if (at == 0) break;
        }
    }

    uint32_t buckets = 64;
    while (buckets < 2u * (uint32_t)max) buckets *= 2;
    seen s = { calloc(buckets, sizeof(uint32_t)), buckets - 1 };
    if (!s.slot) return BM_ERR_NOMEM;
    int n = 0;
    bm_auto_event e;
    log->next = start;
    log->last_frame = 0;
    while (log->next < end && bmal_next_record(log, &e) == BM_OK) {
        uint32_t h = hash_param(&e) & s.mask;
        while (s.slot[h] && !same_param(&state[s.slot[h] - 1], &e)) h = (h + 1) & s.mask;
        if (!s.slot[h]) {
            if (n == max) continue;      /* as documented: up to max */
            s.slot[h] = (uint32_t)++n;
        }
        bm_auto_event *st = &state[s.slot[h] - 1];
        *st = e;
        st->frame = take_frame;
    }
    free(s.slot);
    return n;
}
