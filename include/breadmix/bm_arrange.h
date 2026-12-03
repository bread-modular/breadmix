/*
 * bm_arrange.h - what the arrangement view is made of: the takes of the
 * open session on one timeline, waveforms at any resolution, automation
 * curves over any range.
 *
 * OWNER: phase (i).  Implementation in src/arrange/, tests in
 * tests/test_arrange*.c.  Used by the server (src/server/arrange_routes.c), which
 * turns it into the routes of docs/PROTOCOL.md, section 9.
 *
 * It only reads what others write: track files, take.json, automation
 * logs.  What it writes itself, the peak cache under <session>/cache/
 * (docs/SESSION_FORMAT.md, section 11), can be deleted at any time.  It has
 * no connection to the engine, the recorder or the audio thread and cannot
 * disturb a take: a failure here costs a waveform, nothing else.
 *
 * Two threads of its own, both at normal priority:
 *
 *   bm-peaks   follows the take being recorded, finishes its cache when it
 *              ends, and builds the caches that are missing (not while a
 *              take is being recorded, slowly while one is being played);
 *   bm-view    answers the queries, so that a slow disk never holds up the
 *              server thread.
 */
#ifndef BREADMIX_BM_ARRANGE_H
#define BREADMIX_BM_ARRANGE_H

#include "bm_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct bm_arrange bm_arrange;

typedef struct bm_arrange_config {
    uint32_t live_ms;           /* how often a take being recorded is looked at; 0 = 200 */
    uint64_t min_free_bytes;    /* no cache is written with less than this free on its  */
                                /* volume; 0 = 256 MiB (the recorder's own reserve is   */
                                /* smaller: the cache gives way first)                  */
} bm_arrange_config;

/* NULL when out of memory or the threads cannot be created. */
bm_arrange *bm_arrange_create(const bm_arrange_config *cfg);

/* Stops the threads (within a few milliseconds of disk work) and frees
 * everything.  NULL is allowed. */
void bm_arrange_destroy(bm_arrange *a);

/* What the rest of the daemon is doing.  Never waits for the disk: the
 * bm-peaks thread looks at the takes again afterwards.  Call it when a
 * session is opened, created or closed, when the list of takes changed and
 * when the transport changed. */
typedef struct bm_arrange_state {
    char     session_dir[BM_PATH_LEN];   /* "" = no session open */
    uint32_t sample_rate;                /* of the session: the timeline's unit */
    uint32_t recording_take;             /* 0 = not recording */
    bool     playing;
} bm_arrange_state;

void bm_arrange_update(bm_arrange *a, const bm_arrange_state *st);

/* Changes whenever the answer to BM_ARRANGE_LAYOUT changed in a way a page
 * must know: takes, a cache finished or failed, automation found. */
uint32_t bm_arrange_revision(bm_arrange *a);

/* ---- queries --------------------------------------------------------------- */

#define BM_ARRANGE_MAX_LIST 64u          /* tracks or lanes in one query */
#define BM_ARRANGE_MAX_COLS 4096u
#define BM_ARRANGE_MAX_K    30u

typedef enum bm_arrange_query_type {
    BM_ARRANGE_LAYOUT = 1,               /* JSON: takes, tracks, lanes (PROTOCOL 9.1) */
    BM_ARRANGE_PEAKS  = 2,               /* binary: PROTOCOL 9.2 */
    BM_ARRANGE_AUTO   = 3                /* binary: PROTOCOL 9.3 */
} bm_arrange_query_type;

typedef struct bm_arrange_lane {
    uint8_t  kind;                       /* bm_strip_kind */
    uint8_t  param;                      /* bm_param */
    uint32_t id, bus;
} bm_arrange_lane;

typedef struct bm_arrange_query {
    bm_arrange_query_type type;
    uint64_t tag;                        /* comes back with the answer */
    uint32_t take;
    uint32_t k;                          /* a column is 2^k take frames ... */
    uint64_t first;                      /* ... and column 0 starts at take frame 0 */
    uint32_t n_cols;
    uint32_t n_list;
    uint32_t track[BM_ARRANGE_MAX_LIST]; /* BM_ARRANGE_PEAKS: track ids */
    bm_arrange_lane lane[BM_ARRANGE_MAX_LIST];
} bm_arrange_query;

typedef struct bm_arrange_reply {
    uint64_t    tag;
    int         status;                  /* 200, 404 (no such take), 500 */
    const char *content_type;
    uint8_t    *body;                    /* malloc'ed; the receiver frees it */
    size_t      len;
} bm_arrange_reply;

/* Queues a query for the bm-view thread.  False when its queue is full. */
bool bm_arrange_submit(bm_arrange *a, const bm_arrange_query *q);

/* Nobody waits for this answer any more: if it has not been started it never
 * will be, otherwise it arrives and is thrown away by the receiver. */
void bm_arrange_cancel(bm_arrange *a, uint64_t tag);

/* The next finished answer, if any.  Never waits. */
bool bm_arrange_collect(bm_arrange *a, bm_arrange_reply *out);

/* Whether nothing is being built, finished or waited for (for tests, and
 * for a status line). */
bool bm_arrange_idle(bm_arrange *a);

/* Memory held by automation indexes, bytes. */
size_t bm_arrange_index_bytes(bm_arrange *a);

#ifdef __cplusplus
}
#endif

#endif /* BREADMIX_BM_ARRANGE_H */
