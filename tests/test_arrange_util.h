/*
 * test_arrange_util.h - a small writer of automation logs, straight from
 * docs/SESSION_FORMAT.md section 6, for the tests of the arrangement view.
 * It shares no code with src/automation/ or src/arrange/.  And a way to
 * make a small take.  Header only.
 */
#ifndef BM_TEST_ARRANGE_UTIL_H
#define BM_TEST_ARRANGE_UTIL_H

#include "breadmix/bm_automation.h"
#include "breadmix/bm_platform.h"
#include "breadmix/bm_recorder.h"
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

/*
 * A take of noise, without an engine: track 1 "Mono", track 2 "Stereo",
 * 24 bits, 48 kHz, `frames` long (the directory must not exist).
 */
static inline bool alw_make_take(const char *dir, uint64_t frames, uint32_t seed)
{
    bm_recorder_config rc = { 48000, 256, 4, 0, 0 };
    bm_recorder *rec = bm_recorder_create(&rc);
    bm_take_spec *spec = calloc(1, sizeof *spec);
    static bm_sample_t l[256], s[256];
    const bm_sample_t *ch[3] = { l, l, s };
    if (!rec || !spec) return false;
    bm_strlcpy(spec->dir, dir, sizeof spec->dir);
    spec->sample_rate = 48000;
    spec->bit_depth = 24;
    spec->start_unix_ms = 1796259301000ll + seed;
    spec->n_tracks = 2;
    spec->tracks[0] = (bm_take_track){ 1, 1, "Mono" };
    spec->tracks[1] = (bm_take_track){ 2, 2, "Stereo" };
    for (int i = 0; i < 16; i++) spec->take_uuid[i] = (uint8_t)(seed + (uint32_t)i);
    bool ok = bm_recorder_start(rec, spec) == BM_OK;
    for (uint64_t f = 0; ok && f < frames; f += 256) {
        for (int i = 0; i < 256; i++) {
            seed = seed * 1664525u + 1013904223u;
            l[i] = (float)((int32_t)seed) / 4294967296.0f * 0.5f;
            s[i] = -l[i] * 0.7f;
        }
        while (!bm_recorder_rt_write(rec, f, 256, ch, 3)) bm_sleep_ns(1000000);
    }
    ok = ok && bm_recorder_stop(rec, frames) == BM_OK;
    bm_recorder_destroy(rec);
    free(spec);
    return ok;
}

#endif /* BM_TEST_ARRANGE_UTIL_H */
