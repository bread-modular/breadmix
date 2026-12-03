/*
 * autoindex.h - range queries on a take's automation log
 * (docs/SESSION_FORMAT.md, "Automation log"), whatever its length.  Reading
 * only.  Private to src/arrange/ and its tests.
 *
 * The log is read once, in pieces, into an index in memory: one entry per
 * parameter per block of 512 records (min, max, last value, number of
 * changes).  A query uses the entries for every block that lies within one
 * column and reads only the blocks a column boundary falls into, so it
 * costs about the same for ten events and for ten million.
 *
 * One thread updates (bm_ai_update), any thread may query at the same time.
 */
#ifndef BM_ARRANGE_AUTOINDEX_H
#define BM_ARRANGE_AUTOINDEX_H

#include "breadmix/bm_platform.h"
#include "breadmix/bm_types.h"

typedef struct bm_ai bm_ai;

/* A parameter as the log addresses it. */
typedef struct bm_ai_lane {
    uint8_t  kind;          /* bm_strip_kind */
    uint8_t  param;         /* bm_param: gain, pan, mute, solo, send */
    uint32_t id;            /* 0 for the master */
    uint32_t bus;           /* for a send, else 0 */
} bm_ai_lane;

typedef struct bm_ai_lane_info {
    bm_ai_lane lane;
    uint64_t   changes;     /* records that are not key frames */
} bm_ai_lane_info;

/* BM_ERR_NOT_FOUND when there is no log, BM_ERR_FORMAT when it is not one. */
int  bm_ai_open(bm_ai **out, const char *log_path);
void bm_ai_close(bm_ai *ai);

/* Takes in what has been appended, at most about max_bytes of it.  Returns
 * the records taken in (0 = up to date) or a negative bm_err. */
int64_t bm_ai_update(bm_ai *ai, size_t max_bytes);

/* Every parameter in the log, in order of appearance: up to max are copied,
 * the number there are is returned. */
uint32_t bm_ai_lanes(bm_ai *ai, bm_ai_lane_info *out, uint32_t max);

uint64_t bm_ai_records(bm_ai *ai);     /* in the index */
size_t   bm_ai_memory(bm_ai *ai);      /* bytes the index takes */

/* ---- a query ----------------------------------------------------------------- */

#define BM_AI_MAX_COLS    4096u
#define BM_AI_MAX_LANES   64u
#define BM_AI_MAX_EVENTS  1024u

typedef struct bm_ai_col {
    float min, max;         /* of the value over the column, held values included */
    float last;             /* at its end */
} bm_ai_col;

typedef struct bm_ai_event {
    uint64_t frame;
    float    value;
} bm_ai_event;

typedef enum bm_ai_mode {
    BM_AI_NONE    = 0,      /* the log does not have this parameter */
    BM_AI_EVENTS  = 1,      /* every change in the range */
    BM_AI_COLUMNS = 2       /* min / max / last per column */
} bm_ai_mode;

typedef struct bm_ai_result {
    bm_ai_mode   mode;
    float        start;     /* the value just before the range (NAN: none yet) */
    uint32_t     n;         /* events or columns */
    bm_ai_event *events;    /* BM_AI_EVENTS */
    bm_ai_col   *cols;      /* BM_AI_COLUMNS */
} bm_ai_result;

/*
 * The range is n_cols columns of 2^k frames from column `first`.  A
 * parameter with at most BM_AI_MAX_EVENTS changes in the range comes as
 * events, any other as columns.  out[i] belongs to lanes[i]; free it with
 * bm_ai_result_free.  Columns before the parameter's first record have NAN.
 */
int  bm_ai_query(bm_ai *ai, const bm_ai_lane *lanes, uint32_t n_lanes, uint32_t k, uint64_t first,
                 uint32_t n_cols, bm_ai_result *out);
void bm_ai_result_free(bm_ai_result *out, uint32_t n);

#endif /* BM_ARRANGE_AUTOINDEX_H */
