/* autoindex.c - see autoindex.h. */
#include "autoindex.h"

#include "breadmix/bm_automation.h"
#include "breadmix/bm_util.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define BLOCK_RECORDS  512u
#define HEADER_MIN     64u
#define RECORD_MIN     24u
#define RECORD_MAX     1024u
#define READ_RECORDS   8192u
#define MAX_LANES      65535u     /* an index is 16 bits; far more than a session has */

typedef struct lane {
    bm_ai_lane key;
    uint64_t   changes;
} lane;

/* One parameter in one block of records. */
typedef struct entry {
    uint32_t lane;
    uint32_t changes;
    float    min, max, last;
} entry;

typedef struct block {
    uint64_t f0, f1;              /* first and last frame in it */
    uint32_t e0, ne;              /* its entries */
} block;

typedef struct rec {
    uint64_t frame;
    float    value;
    bm_ai_lane key;
    bool     keyframe;
} rec;

struct bm_ai {
    bm_mutex *lock;               /* everything below except `log` and the reader's own */
    bm_file  *log;
    uint32_t  header_bytes, record_bytes;

    /* the updating thread's alone */
    uint64_t  next_rec;           /* records taken in */
    uint64_t  last_frame;
    bool      ended;              /* an invalid record: nothing after it counts */
    uint8_t  *buf;

    /* shared */
    lane     *lanes;
    uint32_t  n_lanes, cap_lanes;
    uint32_t *hash;               /* lane index + 1; size is a power of two */
    uint32_t  hash_size;
    block    *blocks;             /* complete ones */
    uint64_t  n_blocks, cap_blocks;
    entry    *entries;
    uint64_t  n_entries, cap_entries;
    /* the block being filled */
    entry    *open;               /* at most BLOCK_RECORDS */
    uint32_t  n_open;
    uint32_t  open_records;
    uint64_t  open_f0, open_f1;
    uint32_t *seen;               /* lane -> index + 1 in `open` (stamp below) */
    uint32_t *seen_at;            /* ... valid when equal to open_stamp */
    uint32_t  open_stamp;
};

/* ------------------------------------------------------------------------
 * Records
 * --------------------------------------------------------------------- */

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static float getf(const uint8_t *p)
{
    union { uint32_t u; float f; } v;
    v.u = get32(p);
    return v.f;
}

static void parse(const uint8_t *p, rec *r)
{
    r->frame = (uint64_t)get32(p) | (uint64_t)get32(p + 4) << 32;
    r->key.id = get32(p + 8);
    r->key.kind = p[12];
    r->key.param = p[13];
    r->keyframe = (p[14] & BM_AUTO_KEYFRAME) != 0;
    r->value = getf(p + 16);
    r->key.bus = r->key.param == BM_PARAM_SEND ? get32(p + 20) : 0;
    if (r->key.kind == BM_STRIP_MASTER) r->key.id = 0;
}

static bool usable(const uint8_t *p)
{
    return (p[14] & BM_AUTO_VALID) != 0;
}

/* ------------------------------------------------------------------------
 * Lanes
 * --------------------------------------------------------------------- */

static bool same(const bm_ai_lane *a, const bm_ai_lane *b)
{
    return a->kind == b->kind && a->param == b->param && a->id == b->id && a->bus == b->bus;
}

static uint32_t hash_of(const bm_ai_lane *k)
{
    uint32_t h = k->id * 2654435761u ^ (k->bus * 40503u) ^ ((uint32_t)k->param << 8 | k->kind);
    h ^= h >> 15;
    return h;
}

static uint32_t find_lane(const bm_ai *ai, const bm_ai_lane *k)   /* UINT32_MAX = none */
{
    if (!ai->hash_size) return UINT32_MAX;
    for (uint32_t i = hash_of(k) & (ai->hash_size - 1);; i = (i + 1) & (ai->hash_size - 1)) {
        uint32_t v = ai->hash[i];
        if (!v) return UINT32_MAX;
        if (same(&ai->lanes[v - 1].key, k)) return v - 1;
    }
}

static int grow_lanes(bm_ai *ai)
{
    uint32_t cap = ai->cap_lanes ? ai->cap_lanes * 2 : 64;
    uint32_t size = cap * 4;       /* half full at most */
    lane *l = realloc(ai->lanes, cap * sizeof *l);
    if (!l) return BM_ERR_NOMEM;
    ai->lanes = l;
    uint32_t *seen = realloc(ai->seen, cap * sizeof *seen);
    if (seen) ai->seen = seen;
    uint32_t *seen_at = realloc(ai->seen_at, cap * sizeof *seen_at);
    if (seen_at) {
        memset(seen_at + ai->cap_lanes, 0, (cap - ai->cap_lanes) * sizeof *seen_at);
        ai->seen_at = seen_at;
    }
    uint32_t *hash = calloc(size, sizeof *hash);
    if (!seen || !seen_at || !hash) {
        free(hash);
        return BM_ERR_NOMEM;
    }
    free(ai->hash);
    ai->hash = hash;
    ai->hash_size = size;
    ai->cap_lanes = cap;
    for (uint32_t n = 0; n < ai->n_lanes; n++) {
        uint32_t i = hash_of(&ai->lanes[n].key) & (size - 1);
        while (hash[i]) i = (i + 1) & (size - 1);
        hash[i] = n + 1;
    }
    return BM_OK;
}

static int add_lane(bm_ai *ai, const bm_ai_lane *k, uint32_t *out)
{
    if (ai->n_lanes >= MAX_LANES) return BM_ERR_FULL;
    if (ai->n_lanes == ai->cap_lanes) {
        int rc = grow_lanes(ai);
        if (rc != BM_OK) return rc;
    }
    const uint32_t n = ai->n_lanes++;
    ai->lanes[n].key = *k;
    ai->lanes[n].changes = 0;
    uint32_t i = hash_of(k) & (ai->hash_size - 1);
    while (ai->hash[i]) i = (i + 1) & (ai->hash_size - 1);
    ai->hash[i] = n + 1;
    *out = n;
    return BM_OK;
}

/* ------------------------------------------------------------------------
 * Taking in the log
 * --------------------------------------------------------------------- */

void bm_ai_close(bm_ai *ai)
{
    if (!ai) return;
    bm_mutex_destroy(ai->lock);
    bm_file_close(ai->log);
    free(ai->buf);
    free(ai->lanes);
    free(ai->hash);
    free(ai->blocks);
    free(ai->entries);
    free(ai->open);
    free(ai->seen);
    free(ai->seen_at);
    free(ai);
}

int bm_ai_open(bm_ai **out, const char *log_path)
{
    uint8_t h[HEADER_MIN];
    *out = NULL;
    bm_ai *ai = calloc(1, sizeof *ai);
    if (!ai) return BM_ERR_NOMEM;
    ai->lock = bm_mutex_create();
    ai->open = malloc(BLOCK_RECORDS * sizeof *ai->open);
    ai->open_stamp = 1;
    int rc = ai->lock && ai->open ? bm_file_open(&ai->log, log_path, BM_FILE_READ) : BM_ERR_NOMEM;
    if (rc == BM_OK) {
        int64_t n = bm_file_pread(ai->log, h, sizeof h, 0);
        if (n < 0) rc = (int)n;
        else if (n != (int64_t)sizeof h || memcmp(h, "BMAL", 4) != 0 || get32(h + 4) != 1) rc = BM_ERR_FORMAT;
        else {
            ai->header_bytes = get32(h + 8);
            ai->record_bytes = get32(h + 12);
            if (ai->header_bytes < HEADER_MIN || ai->header_bytes > 65536 ||
                ai->record_bytes < RECORD_MIN || ai->record_bytes > RECORD_MAX)
                rc = BM_ERR_FORMAT;
        }
    }
    if (rc == BM_OK) {
        ai->buf = malloc((size_t)READ_RECORDS * ai->record_bytes);
        if (!ai->buf) rc = BM_ERR_NOMEM;
    }
    if (rc != BM_OK) {
        bm_ai_close(ai);
        return rc;
    }
    *out = ai;
    return BM_OK;
}

static int close_block(bm_ai *ai)
{
    if (ai->n_blocks == ai->cap_blocks) {
        uint64_t cap = ai->cap_blocks ? ai->cap_blocks * 2 : 256;
        block *b = realloc(ai->blocks, (size_t)cap * sizeof *b);
        if (!b) return BM_ERR_NOMEM;
        ai->blocks = b;
        ai->cap_blocks = cap;
    }
    if (ai->n_entries + ai->n_open > ai->cap_entries) {
        uint64_t cap = ai->cap_entries ? ai->cap_entries * 2 : 4096;
        while (cap < ai->n_entries + ai->n_open) cap *= 2;
        if (cap > UINT32_MAX) return BM_ERR_FULL;
        entry *e = realloc(ai->entries, (size_t)cap * sizeof *e);
        if (!e) return BM_ERR_NOMEM;
        ai->entries = e;
        ai->cap_entries = cap;
    }
    block *b = &ai->blocks[ai->n_blocks++];
    b->f0 = ai->open_f0;
    b->f1 = ai->open_f1;
    b->e0 = (uint32_t)ai->n_entries;
    b->ne = ai->n_open;
    memcpy(ai->entries + ai->n_entries, ai->open, ai->n_open * sizeof *ai->open);
    ai->n_entries += ai->n_open;
    ai->n_open = 0;
    ai->open_records = 0;
    ai->open_stamp++;
    return BM_OK;
}

/* Every record of the file belongs to a block (so a block's place in the
 * file follows from its number); one that means nothing has no entry. */
static int take_in(bm_ai *ai, const rec *r, bool meaningful)
{
    if (ai->open_records == 0) ai->open_f0 = r->frame;
    if (meaningful) {
        uint32_t l = find_lane(ai, &r->key);
        if (l == UINT32_MAX) {
            int rc = add_lane(ai, &r->key, &l);
            if (rc != BM_OK) return rc;
        }
        const uint32_t changed = r->keyframe ? 0 : 1;
        ai->lanes[l].changes += changed;
        if (ai->seen_at[l] != ai->open_stamp) {
            ai->seen_at[l] = ai->open_stamp;
            ai->seen[l] = ai->n_open;
            ai->open[ai->n_open++] = (entry){ l, changed, r->value, r->value, r->value };
        } else {
            entry *e = &ai->open[ai->seen[l]];
            e->changes += changed;
            if (r->value < e->min) e->min = r->value;
            if (r->value > e->max) e->max = r->value;
            e->last = r->value;
        }
    }
    ai->open_f1 = r->frame;
    return ++ai->open_records == BLOCK_RECORDS ? close_block(ai) : BM_OK;
}

int64_t bm_ai_update(bm_ai *ai, size_t max_bytes)
{
    int64_t total = 0;
    while (!ai->ended && (size_t)total * ai->record_bytes < max_bytes) {
        const uint64_t at = ai->header_bytes + ai->next_rec * ai->record_bytes;
        int64_t got = bm_file_pread(ai->log, ai->buf, (size_t)READ_RECORDS * ai->record_bytes, at);
        if (got < 0) return got;
        const uint32_t n = (uint32_t)((uint64_t)got / ai->record_bytes);   /* whole ones */
        if (n == 0) break;
        int rc = BM_OK;
        uint32_t i = 0;
        bm_mutex_lock(ai->lock);
        for (; i < n && rc == BM_OK; i++) {
            const uint8_t *p = ai->buf + (size_t)i * ai->record_bytes;
            rec r;
            /* Not (yet) a record: the writer is in the middle of one, or the
             * take was cut by a crash.  Look again at the next update. */
            if (!usable(p)) break;
            parse(p, &r);
            if (r.frame < ai->last_frame) {        /* breaks the format's order rule */
                ai->ended = true;
                break;
            }
            ai->last_frame = r.frame;
            rc = take_in(ai, &r, r.key.kind <= BM_STRIP_MASTER && !isnan(r.value) &&
                                     bm_param_is_automatable((bm_param)r.key.param));
            ai->next_rec++;
            total++;
        }
        bm_mutex_unlock(ai->lock);
        if (rc != BM_OK) return rc;
        if (i < n) break;
    }
    return total;
}

uint32_t bm_ai_lanes(bm_ai *ai, bm_ai_lane_info *out, uint32_t max)
{
    bm_mutex_lock(ai->lock);
    const uint32_t n = ai->n_lanes;
    for (uint32_t i = 0; i < n && i < max; i++)
        out[i] = (bm_ai_lane_info){ ai->lanes[i].key, ai->lanes[i].changes };
    bm_mutex_unlock(ai->lock);
    return n;
}

uint64_t bm_ai_records(bm_ai *ai)
{
    bm_mutex_lock(ai->lock);
    const uint64_t n = ai->next_rec;
    bm_mutex_unlock(ai->lock);
    return n;
}

size_t bm_ai_memory(bm_ai *ai)
{
    bm_mutex_lock(ai->lock);
    const size_t n = (size_t)(ai->cap_blocks * sizeof(block) + ai->cap_entries * sizeof(entry) +
                              ai->cap_lanes * (sizeof(lane) + 8) + ai->hash_size * sizeof(uint32_t)) +
                     BLOCK_RECORDS * sizeof(entry) + sizeof *ai;
    bm_mutex_unlock(ai->lock);
    return n;
}

/* ------------------------------------------------------------------------
 * Queries
 * --------------------------------------------------------------------- */

/* Block b and its entries; the block being filled counts as the last one. */
typedef struct blk {
    uint64_t f0, f1;
    const entry *e;
    uint32_t ne;
    uint64_t rec0;
    uint32_t nrec;
} blk;

static uint64_t block_count(const bm_ai *ai)
{
    return ai->n_blocks + (ai->open_records ? 1 : 0);
}

static void block_get(const bm_ai *ai, uint64_t b, blk *o)
{
    o->rec0 = b * BLOCK_RECORDS;
    if (b < ai->n_blocks) {
        const block *q = &ai->blocks[b];
        o->f0 = q->f0;
        o->f1 = q->f1;
        o->e = ai->entries + q->e0;
        o->ne = q->ne;
        o->nrec = BLOCK_RECORDS;
    } else {
        o->f0 = ai->open_f0;
        o->f1 = ai->open_f1;
        o->e = ai->open;
        o->ne = ai->n_open;
        o->nrec = ai->open_records;
    }
}

/* The number of the first block whose last frame is >= frame. */
static uint64_t first_block(const bm_ai *ai, uint64_t frame)
{
    uint64_t lo = 0, hi = block_count(ai);
    while (lo < hi) {
        const uint64_t mid = lo + (hi - lo) / 2;
        blk b;
        block_get(ai, mid, &b);
        if (b.f1 >= frame) hi = mid;
        else lo = mid + 1;
    }
    return lo;
}

/* What one requested lane is doing while the range is walked. */
typedef struct walk {
    uint32_t lane;                /* index, or UINT32_MAX when the log has not got it */
    uint32_t col;                 /* columns up to this one are filled in */
    float    value;               /* now; NAN = nothing yet */
    uint64_t changes;             /* in the blocks of the range */
    bool     overflow;            /* as events it does not fit */
} walk;

/* Column `to` is the next one something happens in: until then, and at its
 * start, the value is what it was. */
static void hold(walk *w, bm_ai_result *o, uint32_t to)
{
    for (; w->col < to; w->col++) o->cols[w->col + 1] = (bm_ai_col){ w->value, w->value, w->value };
}

static void into_column(bm_ai_col *c, float min, float max, float last)
{
    if (isnan(c->min) || min < c->min) c->min = min;
    if (isnan(c->max) || max > c->max) c->max = max;
    c->last = last;
}

typedef struct query {
    uint64_t start, end;          /* frames */
    uint64_t first;
    uint32_t k, n_lanes, known_lanes;
    uint32_t events_max;          /* capacity of a result */
    uint32_t *of_lane;            /* lane -> request + 1; known_lanes long */
    uint8_t  *raw;
    walk     *w;
    bm_ai_result *out;
} query;

/* Reads a block's records with the lock released: what is in the file up to
 * the count the index has does not change.  Fewer than counted only if the
 * file was cut behind our back; then what is there is used. */
static int read_block(bm_ai *ai, const blk *b, uint8_t *raw, uint32_t *n)
{
    const uint64_t at = ai->header_bytes + b->rec0 * ai->record_bytes;
    const size_t len = (size_t)b->nrec * ai->record_bytes;
    bm_mutex_unlock(ai->lock);
    const int64_t got = bm_file_pread(ai->log, raw, len, at);
    bm_mutex_lock(ai->lock);
    *n = got < 0 ? 0 : (uint32_t)((uint64_t)got / ai->record_bytes);
    return got < 0 ? (int)got : BM_OK;
}

static uint32_t request_of(const bm_ai *ai, const query *q, const bm_ai_lane *key)
{
    const uint32_t l = find_lane(ai, key);
    return l < q->known_lanes ? q->of_lane[l] : 0;
}

/* The value of every lane just before the range. */
static int start_values(bm_ai *ai, query *q, uint64_t b0, uint64_t nb)
{
    uint32_t missing = 0;
    for (uint32_t i = 0; i < q->n_lanes; i++) {
        q->w[i].value = NAN;
        if (q->w[i].lane != UINT32_MAX) missing++;
    }
    /* Newest first.  Key frames once a minute keep this short. */
    for (uint64_t b = b0; b-- > 0 && missing;) {
        blk x;
        block_get(ai, b, &x);
        for (uint32_t e = 0; e < x.ne; e++) {
            const uint32_t i = x.e[e].lane < q->known_lanes ? q->of_lane[x.e[e].lane] : 0;
            if (i && isnan(q->w[i - 1].value)) {
                q->w[i - 1].value = x.e[e].last;
                missing--;
            }
        }
    }
    if (b0 >= nb) return BM_OK;
    /* The block the range starts in may have older records of its own. */
    blk x;
    block_get(ai, b0, &x);
    if (x.f0 >= q->start) return BM_OK;
    uint32_t n;
    int rc = read_block(ai, &x, q->raw, &n);
    for (uint32_t r = 0; r < n; r++) {
        rec y;
        parse(q->raw + (size_t)r * ai->record_bytes, &y);
        if (y.frame >= q->start) break;
        const uint32_t i = isnan(y.value) ? 0 : request_of(ai, q, &y.key);
        if (i) q->w[i - 1].value = y.value;
    }
    return rc;
}

static void apply_record(query *q, const rec *x, uint32_t i)
{
    walk *w = &q->w[i];
    bm_ai_result *o = &q->out[i];
    if (o->mode == BM_AI_COLUMNS) {
        const uint32_t col = (uint32_t)((x->frame >> q->k) - q->first);
        hold(w, o, col);
        into_column(&o->cols[col], x->value, x->value, x->value);
    } else if (isnan(w->value) && x->frame == q->start) {
        o->start = x->value;                       /* known from the range's first frame on */
    } else if (!x->keyframe || x->value != w->value) {
        if (o->n < q->events_max) o->events[o->n++] = (bm_ai_event){ x->frame, x->value };
        else w->overflow = true;
    }
    w->value = x->value;
}

static int walk_blocks(bm_ai *ai, query *q, uint64_t b0, uint64_t nb)
{
    for (uint64_t b = b0; b < nb; b++) {
        blk x;
        block_get(ai, b, &x);
        if (x.f0 >= q->end) break;
        /* Within one column, the block's summary is all a column needs. */
        bool scan_it = x.f0 < q->start || x.f1 >= q->end || x.f0 >> q->k != x.f1 >> q->k;
        for (uint32_t e = 0; !scan_it && e < x.ne; e++) {
            const entry *y = &x.e[e];
            const uint32_t i = y->lane < q->known_lanes ? q->of_lane[y->lane] : 0;
            if (!i || q->out[i - 1].mode != BM_AI_EVENTS) continue;
            const float v = q->w[i - 1].value;
            scan_it = y->changes || y->min != v || y->max != v;
        }
        if (!scan_it) {
            const uint32_t col = (uint32_t)((x.f0 >> q->k) - q->first);
            for (uint32_t e = 0; e < x.ne; e++) {
                const entry *y = &x.e[e];
                const uint32_t i = y->lane < q->known_lanes ? q->of_lane[y->lane] : 0;
                if (!i || q->out[i - 1].mode != BM_AI_COLUMNS) continue;
                hold(&q->w[i - 1], &q->out[i - 1], col);
                into_column(&q->out[i - 1].cols[col], y->min, y->max, y->last);
                q->w[i - 1].value = y->last;
            }
            continue;
        }
        uint32_t n;
        int rc = read_block(ai, &x, q->raw, &n);
        if (rc != BM_OK) return rc;
        for (uint32_t r = 0; r < n; r++) {
            rec y;
            parse(q->raw + (size_t)r * ai->record_bytes, &y);
            if (y.frame >= q->end) break;
            const uint32_t i = y.frame < q->start || isnan(y.value) ? 0 : request_of(ai, q, &y.key);
            if (i) apply_record(q, &y, i - 1);
        }
    }
    return BM_OK;
}

static int prepare_result(query *q, uint32_t i, uint32_t n_cols)
{
    walk *w = &q->w[i];
    bm_ai_result *o = &q->out[i];
    const bool columns = w->overflow || w->changes > q->events_max;
    free(o->events);
    free(o->cols);
    memset(o, 0, sizeof *o);
    if (w->lane == UINT32_MAX) return BM_OK;       /* BM_AI_NONE */
    w->col = 0;
    o->start = w->value;
    if (columns) {
        o->mode = BM_AI_COLUMNS;
        o->n = n_cols;
        o->cols = malloc(n_cols * sizeof *o->cols);
        if (!o->cols) return BM_ERR_NOMEM;
        o->cols[0] = (bm_ai_col){ w->value, w->value, w->value };
    } else {
        o->mode = BM_AI_EVENTS;
        o->events = malloc(q->events_max * sizeof *o->events);
        if (!o->events) return BM_ERR_NOMEM;
    }
    return BM_OK;
}

int bm_ai_query(bm_ai *ai, const bm_ai_lane *lanes, uint32_t n_lanes, uint32_t k, uint64_t first,
                uint32_t n_cols, bm_ai_result *out)
{
    if (!n_lanes || n_lanes > BM_AI_MAX_LANES || !n_cols || n_cols > BM_AI_MAX_COLS || k > 30 ||
        first > (UINT64_MAX >> 2 >> k))
        return BM_ERR_INVALID;
    memset(out, 0, n_lanes * sizeof *out);

    query q = { .start = first << k, .end = (first + n_cols) << k, .first = first, .k = k,
                .n_lanes = n_lanes, .out = out };
    /* As events a lane may need a block read per event, so many lanes
     * together get fewer each. */
    q.events_max = 4096u / n_lanes;
    if (q.events_max > BM_AI_MAX_EVENTS) q.events_max = BM_AI_MAX_EVENTS;
    q.w = calloc(n_lanes, sizeof *q.w);
    q.raw = malloc((size_t)BLOCK_RECORDS * ai->record_bytes);

    bm_mutex_lock(ai->lock);
    q.known_lanes = ai->n_lanes;
    q.of_lane = calloc((size_t)q.known_lanes + 1, sizeof *q.of_lane);
    int rc = q.w && q.raw && q.of_lane ? BM_OK : BM_ERR_NOMEM;
    if (rc == BM_OK) {
        for (uint32_t i = 0; i < n_lanes; i++) {
            q.w[i].lane = find_lane(ai, &lanes[i]);
            /* the same parameter asked for twice: the second time it is NONE */
            if (q.w[i].lane != UINT32_MAX && q.of_lane[q.w[i].lane]) q.w[i].lane = UINT32_MAX;
            if (q.w[i].lane != UINT32_MAX) q.of_lane[q.w[i].lane] = i + 1;
        }
        const uint64_t nb = block_count(ai), b0 = first_block(ai, q.start);
        for (uint64_t b = b0; b < nb; b++) {
            blk x;
            block_get(ai, b, &x);
            if (x.f0 >= q.end) break;
            for (uint32_t e = 0; e < x.ne; e++) {
                const uint32_t i = x.e[e].lane < q.known_lanes ? q.of_lane[x.e[e].lane] : 0;
                if (i) q.w[i - 1].changes += x.e[e].changes;
            }
        }
        /* Twice at most: only a log whose key frames contradict it can give
         * more events than changes were counted. */
        for (int round = 0; round < 2 && rc == BM_OK; round++) {
            rc = start_values(ai, &q, b0, nb);
            for (uint32_t i = 0; rc == BM_OK && i < n_lanes; i++) rc = prepare_result(&q, i, n_cols);
            if (rc == BM_OK) rc = walk_blocks(ai, &q, b0, nb);
            bool again = false;
            for (uint32_t i = 0; i < n_lanes; i++) again = again || q.w[i].overflow;
            if (!again) break;
        }
        for (uint32_t i = 0; rc == BM_OK && i < n_lanes; i++)
            if (out[i].mode == BM_AI_COLUMNS) hold(&q.w[i], &out[i], n_cols - 1);
    }
    bm_mutex_unlock(ai->lock);

    free(q.of_lane);
    free(q.raw);
    free(q.w);
    if (rc != BM_OK) bm_ai_result_free(out, n_lanes);
    return rc;
}

void bm_ai_result_free(bm_ai_result *out, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) {
        free(out[i].events);
        free(out[i].cols);
        memset(&out[i], 0, sizeof out[i]);
    }
}
