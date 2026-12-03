/*
 * replay_log.c - the automation log as playback reads it (bm_playback.h,
 * "The automation log"; format: docs/SESSION_FORMAT.md, section 6).
 *
 * A header, then records of one size in non-decreasing frame order.  That
 * is all a seek needs: the record for a frame is found by binary search,
 * and the state at a frame is the last key frame group at or before it
 * plus the records from there to the frame.
 *
 * Disk threads only.
 */
#include "breadmix/bm_playback.h"

#include "breadmix/bm_platform.h"
#include "breadmix/bm_util.h"

#include <stdlib.h>
#include <string.h>

#define LOG_HEADER_MIN   64u
#define LOG_RECORD_MIN   24u
#define LOG_RECORD_MAX   4096u
#define CACHE_RECORDS    2048u      /* records read at a time */
#define STATE_SLOTS      4096u      /* hash table: power of two, > 2 x the */
                                    /* parameters a session can have       */
#define STATE_MAX        2048u

typedef struct state_entry {
    bm_auto_event ev;
    uint32_t      order;            /* of first appearance; 0 = empty slot */
} state_entry;

struct bm_replay_log {
    bm_file *f;
    uint32_t header_bytes;
    uint32_t record_bytes;
    uint32_t interval;              /* key frame interval, frames */
    uint32_t group0;                /* records in the key frame group at frame 0 */
    uint64_t n_records;             /* valid ones */
    uint64_t cursor;                /* next record for peek / advance */

    /* a window of the file */
    uint8_t *cache;
    uint64_t cache_first;
    uint32_t cache_n;

    /* peeked event */
    bool          have_peek;
    bm_auto_event peek;
    uint64_t      peek_index;

    /* state table, used by seek */
    state_entry *state;
    uint32_t     state_n;
    uint64_t     probes;
};

static uint32_t rd_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint64_t rd_u64(const uint8_t *p)
{
    return (uint64_t)rd_u32(p) | ((uint64_t)rd_u32(p + 4) << 32);
}

static void decode(const uint8_t *p, bm_auto_event *ev)
{
    ev->frame = rd_u64(p);
    ev->strip_id = rd_u32(p + 8);
    ev->strip_kind = p[12];
    ev->param = p[13];
    ev->flags = p[14];
    ev->reserved = p[15];
    uint32_t bits = rd_u32(p + 16);
    memcpy(&ev->value, &bits, sizeof ev->value);
    ev->bus_id = rd_u32(p + 20);
}

/* Record `index`, through the window.  A negative bm_err when it cannot be
 * read. */
static int record_at(bm_replay_log *l, uint64_t index, bm_auto_event *ev)
{
    if (index >= l->n_records) return BM_ERR_NOT_FOUND;
    if (index < l->cache_first || index >= l->cache_first + l->cache_n) {
        uint64_t want = l->n_records - index;
        if (want > CACHE_RECORDS) want = CACHE_RECORDS;
        int64_t got = bm_file_pread(l->f, l->cache, (size_t)want * l->record_bytes,
                                    (uint64_t)l->header_bytes + index * l->record_bytes);
        if (got < 0) return (int)got;
        l->cache_first = index;
        l->cache_n = (uint32_t)((uint64_t)got / l->record_bytes);
        if (l->cache_n == 0) return BM_ERR_IO;
    }
    decode(l->cache + (size_t)(index - l->cache_first) * l->record_bytes, ev);
    return BM_OK;
}

/* One record on its own, for the binary searches: they jump about, and a
 * whole window per probe would read megabytes for nothing. */
static int probe_at(bm_replay_log *l, uint64_t index, bm_auto_event *ev)
{
    if (index >= l->cache_first && index < l->cache_first + l->cache_n)
        return record_at(l, index, ev);
    uint8_t raw[LOG_RECORD_MIN];
    int64_t got = bm_file_pread(l->f, raw, sizeof raw,
                                (uint64_t)l->header_bytes + index * l->record_bytes);
    if (got < 0) return (int)got;
    if (got < (int64_t)sizeof raw) return BM_ERR_IO;
    decode(raw, ev);
    l->probes++;
    return BM_OK;
}

int bm_replay_log_open(bm_replay_log **out, const char *take_dir)
{
    if (!out) return BM_ERR_INVALID;
    *out = NULL;
    char path[BM_PATH_LEN];
    if (!take_dir || !bm_path_join(path, sizeof path, take_dir, "automation.bmal"))
        return BM_ERR_INVALID;

    bm_file *f = NULL;
    int rc = bm_file_open(&f, path, BM_FILE_READ);
    if (rc != BM_OK) return rc;

    uint8_t hdr[LOG_HEADER_MIN];
    int64_t got = bm_file_pread(f, hdr, sizeof hdr, 0);
    int64_t size = bm_file_size(f);
    if (got < 0) rc = (int)got;
    else if (size < 0) rc = (int)size;
    else if (got < (int64_t)sizeof hdr || memcmp(hdr, "BMAL", 4) != 0) rc = BM_ERR_FORMAT;
    else if (rd_u32(hdr + 4) != 1) rc = BM_ERR_FORMAT;   /* a later format: do not guess */
    const uint32_t header_bytes = rc == BM_OK ? rd_u32(hdr + 8) : 0;
    const uint32_t record_bytes = rc == BM_OK ? rd_u32(hdr + 12) : 0;
    if (rc == BM_OK && (header_bytes < LOG_HEADER_MIN || record_bytes < LOG_RECORD_MIN ||
                        record_bytes > LOG_RECORD_MAX || (uint64_t)size < header_bytes))
        rc = BM_ERR_FORMAT;
    if (rc != BM_OK) {
        bm_file_close(f);
        return rc;
    }

    bm_replay_log *l = calloc(1, sizeof *l);
    if (l) {
        l->cache = malloc((size_t)CACHE_RECORDS * record_bytes);
        l->state = calloc(STATE_SLOTS, sizeof *l->state);
    }
    if (!l || !l->cache || !l->state) {
        if (l) {
            free(l->cache);
            free(l->state);
        }
        free(l);
        bm_file_close(f);
        return BM_ERR_NOMEM;
    }
    l->f = f;
    l->header_bytes = header_bytes;
    l->record_bytes = record_bytes;
    l->interval = rd_u32(hdr + 20);
    l->n_records = ((uint64_t)size - header_bytes) / record_bytes;

    /* A record without its valid bit is where the file ends (a log that grew
     * but whose data never reached the disk).  Valid records are a prefix,
     * so the end is found by bisection. */
    uint64_t lo = 0, hi = l->n_records;
    while (lo < hi) {
        uint64_t mid = lo + (hi - lo) / 2;
        bm_auto_event ev;
        rc = probe_at(l, mid, &ev);
        if (rc != BM_OK) {
            bm_replay_log_close(l);
            return rc;
        }
        if (ev.flags & BM_AUTO_VALID) lo = mid + 1;
        else hi = mid;
    }
    l->n_records = lo;
    l->cache_n = 0;

    /* How many records a complete key frame group has: as many as the one
     * at frame 0 (SESSION_FORMAT.md 6.2).  A writer that died can leave the
     * last group of the file short, and a seek must not start from it. */
    while (l->group0 < l->n_records) {
        bm_auto_event ev;
        rc = record_at(l, l->group0, &ev);
        if (rc != BM_OK) {
            bm_replay_log_close(l);
            return rc;
        }
        if (!(ev.flags & BM_AUTO_KEYFRAME) || ev.frame != 0) break;
        l->group0++;
    }
    l->cache_n = 0;
    l->probes = 0;
    *out = l;
    return BM_OK;
}

void bm_replay_log_close(bm_replay_log *l)
{
    if (!l) return;
    bm_file_close(l->f);
    free(l->cache);
    free(l->state);
    free(l);
}

uint64_t bm_replay_log_records(const bm_replay_log *l)
{
    return l ? l->n_records : 0;
}

uint32_t bm_replay_log_interval(const bm_replay_log *l)
{
    return l ? l->interval : 0;
}

/* The first record whose frame is greater than `frame` (upper = true) or
 * not less than it (upper = false); n_records when there is none. */
static int bound(bm_replay_log *l, bm_frames_t frame, bool upper, uint64_t *out)
{
    uint64_t lo = 0, hi = l->n_records;
    while (lo < hi) {
        uint64_t mid = lo + (hi - lo) / 2;
        bm_auto_event ev;
        int rc = probe_at(l, mid, &ev);
        if (rc != BM_OK) return rc;
        if (upper ? ev.frame <= frame : ev.frame < frame) lo = mid + 1;
        else hi = mid;
    }
    *out = lo;
    return BM_OK;
}

/* ---- the state table ---------------------------------------------------- */

static uint32_t state_hash(const bm_auto_event *ev)
{
    uint32_t h = ev->strip_id * 0x9E3779B1u;
    h ^= ((uint32_t)ev->strip_kind << 8 | ev->param) * 0x85EBCA6Bu;
    h ^= ev->bus_id * 0xC2B2AE35u;
    h ^= h >> 15;
    return h & (STATE_SLOTS - 1u);
}

static bool same_param(const bm_auto_event *x, const bm_auto_event *y)
{
    return x->strip_id == y->strip_id && x->strip_kind == y->strip_kind &&
           x->param == y->param && x->bus_id == y->bus_id;
}

static void state_put(bm_replay_log *l, const bm_auto_event *ev)
{
    uint32_t i = state_hash(ev);
    for (uint32_t n = 0; n < STATE_SLOTS; n++, i = (i + 1) & (STATE_SLOTS - 1u)) {
        state_entry *e = &l->state[i];
        if (e->order == 0) {
            if (l->state_n >= STATE_MAX) return;   /* more parameters than a session has */
            e->ev = *ev;
            e->order = ++l->state_n;
            return;
        }
        if (same_param(&e->ev, ev)) {
            e->ev.value = ev->value;
            return;
        }
    }
}

int bm_replay_log_seek(bm_replay_log *l, bm_frames_t take_frame,
                       bm_auto_event *state, int max, bm_replay_seek_info *info)
{
    if (!l || max < 0 || (max > 0 && !state)) return BM_ERR_INVALID;
    l->have_peek = false;
    l->probes = 0;

    /* Everything before `end` is at or before the frame. */
    uint64_t end = 0;
    int rc = bound(l, take_frame, true, &end);
    if (rc != BM_OK) return rc;

    /*
     * Where to begin.  A key frame group is a run of records with the key
     * frame flag and one frame number, and the last one that starts before
     * `end` is what we want.  It should lie within one interval before the
     * frame; look there first, and further back (twice as far each time)
     * only when a log has none where the format promises one.
     */
    uint64_t begin = 0;
    bool from_key = false;
    uint64_t scanned = 0;
    if (end > 0) {
        const uint64_t interval = l->interval ? l->interval : 60u * 48000u;
        uint64_t span = interval + 1;          /* frames to look back */
        uint64_t hi = end;                     /* records at and after hi are known to hold no key frame */
        for (;;) {
            uint64_t lo = 0;
            if (take_frame >= span) {
                rc = bound(l, take_frame - span, false, &lo);
                if (rc != BM_OK) return rc;
            }
            if (lo > hi) lo = hi;
            /* The last key frame record in [lo, hi), and the start of its group. */
            bool found = false;
            uint64_t last = 0;
            bm_frames_t group_frame = 0;
            for (uint64_t i = lo; i < hi; i++) {
                bm_auto_event ev;
                rc = record_at(l, i, &ev);
                if (rc != BM_OK) return rc;
                scanned++;
                if (!(ev.flags & BM_AUTO_KEYFRAME)) continue;
                if (!found || ev.frame != group_frame) {
                    last = i;
                    group_frame = ev.frame;
                }
                found = true;
            }
            if (found) {
                /* The group may have begun before lo. */
                while (last > 0) {
                    bm_auto_event ev;
                    rc = record_at(l, last - 1, &ev);
                    if (rc != BM_OK) return rc;
                    if (!(ev.flags & BM_AUTO_KEYFRAME) || ev.frame != group_frame) break;
                    last--;
                    scanned++;
                }
                /* A group cut short is none: look before it. */
                uint64_t members = 0;
                while (members < l->group0 && last + members < l->n_records) {
                    bm_auto_event ev;
                    rc = record_at(l, last + members, &ev);
                    if (rc != BM_OK) return rc;
                    if (!(ev.flags & BM_AUTO_KEYFRAME) || ev.frame != group_frame) break;
                    members++;
                }
                if (members < l->group0) {
                    hi = last;
                    if (hi == 0) break;
                    continue;
                }
                begin = last;
                from_key = true;
                break;
            }
            if (lo == 0) break;                /* no key frame at all: from the start */
            hi = lo;
            span = span > UINT64_MAX / 4 ? UINT64_MAX : span * 2;
        }
    }

    memset(l->state, 0, STATE_SLOTS * sizeof *l->state);
    l->state_n = 0;
    for (uint64_t i = begin; i < end; i++) {
        bm_auto_event ev;
        rc = record_at(l, i, &ev);
        if (rc != BM_OK) return rc;
        scanned++;
        state_put(l, &ev);
    }
    l->cursor = end;

    /* In order of first appearance: the same order every time. */
    int n = 0;
    if (max > 0 && l->state_n > 0) {
        const uint32_t total = l->state_n < (uint32_t)max ? l->state_n : (uint32_t)max;
        for (uint32_t i = 0; i < STATE_SLOTS; i++) {
            const state_entry *e = &l->state[i];
            if (e->order == 0 || e->order > total) continue;
            bm_auto_event *o = &state[e->order - 1];
            *o = e->ev;
            o->frame = take_frame;
            o->flags = BM_AUTO_VALID;
        }
        n = (int)total;
    }
    if (info) {
        info->first_record = begin;
        info->scanned = scanned;
        info->probes = l->probes;
        info->from_keyframe = from_key;
    }
    return n;
}

int bm_replay_log_peek(bm_replay_log *l, bm_auto_event *out)
{
    if (!l) return BM_ERR_NOT_FOUND;
    while (!l->have_peek) {
        if (l->cursor >= l->n_records) return BM_ERR_NOT_FOUND;
        bm_auto_event ev;
        int rc = record_at(l, l->cursor, &ev);
        if (rc != BM_OK) return rc;
        if (ev.flags & BM_AUTO_KEYFRAME) {
            l->cursor++;
            continue;
        }
        l->peek = ev;
        l->peek_index = l->cursor;
        l->have_peek = true;
    }
    if (out) *out = l->peek;
    return BM_OK;
}

void bm_replay_log_advance(bm_replay_log *l)
{
    if (!l || !l->have_peek) return;
    l->have_peek = false;
    l->cursor = l->peek_index + 1;
}

uint64_t bm_replay_log_tell(const bm_replay_log *l)
{
    if (!l) return 0;
    return l->have_peek ? l->peek_index : l->cursor;
}

void bm_replay_log_rewind(bm_replay_log *l, uint64_t place)
{
    if (!l) return;
    l->have_peek = false;
    l->cursor = place < l->n_records ? place : l->n_records;
}
