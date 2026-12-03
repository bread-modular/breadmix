/*
 * test_arrange_util.h - a small writer of automation logs, straight from
 * docs/SESSION_FORMAT.md section 6, for the tests of the arrangement view.
 * It shares no code with src/automation/ or src/arrange/.  Header only.
 */
#ifndef BM_TEST_ARRANGE_UTIL_H
#define BM_TEST_ARRANGE_UTIL_H

#include "breadmix/bm_automation.h"
#include "breadmix/bm_platform.h"
#include "breadmix/bm_util.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct autolog_writer {
    bm_file *f;
    uint8_t  buf[24 * 4096];
    size_t   used;
    uint64_t records;
} autolog_writer;

static inline void alw_le(uint8_t *p, uint64_t v, int bytes)
{
    for (int i = 0; i < bytes; i++) p[i] = (uint8_t)(v >> (8 * i));
}

static inline void alw_encode(uint8_t p[24], const bm_auto_event *e)
{
    union { float f; uint32_t u; } v;
    v.f = e->value;
    alw_le(p, e->frame, 8);
    alw_le(p + 8, e->strip_id, 4);
    p[12] = e->strip_kind;
    p[13] = e->param;
    p[14] = (uint8_t)(e->flags | BM_AUTO_VALID);
    p[15] = 0;
    alw_le(p + 16, v.u, 4);
    alw_le(p + 20, e->bus_id, 4);
}

static inline bool alw_open(autolog_writer *w, const char *take_dir, uint32_t rate,
                            const uint8_t uuid[16], int64_t start_ms)
{
    char path[BM_PATH_LEN];
    uint8_t h[64];
    w->used = 0;
    w->records = 0;
    if (!bm_path_join(path, sizeof path, take_dir, "automation.bmal") ||
        bm_file_open(&w->f, path, BM_FILE_WRITE | BM_FILE_CREATE | BM_FILE_TRUNC) != BM_OK)
        return false;
    memset(h, 0, sizeof h);
    memcpy(h, "BMAL", 4);
    alw_le(h + 4, 1, 4);
    alw_le(h + 8, 64, 4);
    alw_le(h + 12, 24, 4);
    alw_le(h + 16, rate, 4);
    alw_le(h + 20, 60ull * rate, 4);
    if (uuid) memcpy(h + 24, uuid, 16);
    alw_le(h + 40, (uint64_t)start_ms, 8);
    return bm_file_write(w->f, h, sizeof h) == BM_OK;
}

/* To the OS, so that a reader sees it. */
static inline bool alw_flush(autolog_writer *w)
{
    const size_t n = w->used;
    w->used = 0;
    return n == 0 || bm_file_write(w->f, w->buf, n) == BM_OK;
}

static inline bool alw_put(autolog_writer *w, const bm_auto_event *e)
{
    if (w->used + 24 > sizeof w->buf && !alw_flush(w)) return false;
    alw_encode(w->buf + w->used, e);
    w->used += 24;
    w->records++;
    return true;
}

static inline bool alw_close(autolog_writer *w)
{
    bool ok = alw_flush(w);
    ok = w->f && bm_file_sync(w->f) == BM_OK && ok;
    bm_file_close(w->f);
    w->f = NULL;
    return ok;
}

#endif /* BM_TEST_ARRANGE_UTIL_H */
