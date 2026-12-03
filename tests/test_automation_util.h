/*
 * test_automation_util.h - what the automation tests share: a model to
 * record, an INDEPENDENT reader for automation.bmal and for Standard MIDI
 * Files.  Header only; include it after bm_test.h and bm_test_util.h.
 * Neither reader shares code with src/automation/.
 */
#ifndef BM_TEST_AUTOMATION_UTIL_H
#define BM_TEST_AUTOMATION_UTIL_H

#include "breadmix/bm_automation.h"
#include "breadmix/bm_platform.h"
#include "breadmix/bm_util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const uint8_t k_uuid[16] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 };

static inline void at_model(bm_model *m, uint32_t tracks)
{
    bm_model_init(m);
    for (uint32_t i = 0; i < tracks; i++) (void)bm_model_add_track(m, NULL, 1, NULL);
}

/* ---- automation.bmal, read whole ----------------------------------------- */

typedef struct at_log {
    uint32_t       rate, interval;
    uint8_t        uuid[16];
    int64_t        start_ms;
    bm_auto_event *ev;
    uint64_t       n;
    uint64_t       bad;       /* records that break a rule of SESSION_FORMAT 6.2 */
    uint64_t       size;
} at_log;

static inline uint64_t at_le(const uint8_t *p, int bytes)
{
    uint64_t v = 0;
    for (int i = bytes - 1; i >= 0; i--) v = v << 8 | p[i];
    return v;
}

static inline void at_log_free(at_log *l)
{
    free(l->ev);
    memset(l, 0, sizeof *l);
}

static inline bool at_log_read(at_log *l, const char *take_dir)
{
    memset(l, 0, sizeof *l);
    char path[BM_PATH_LEN];
    char *data;
    size_t len;
    if (!bm_path_join(path, sizeof path, take_dir, "automation.bmal") ||
        bm_fs_read_all(path, &data, &len, (size_t)1 << 31) != BM_OK)
        return false;
    const uint8_t *b = (const uint8_t *)data;
    bool ok = len >= 64 && memcmp(b, "BMAL", 4) == 0 && at_le(b + 4, 4) == 1 &&
              at_le(b + 8, 4) == 64 && at_le(b + 12, 4) == 24 && (len - 64) % 24 == 0;
    for (int i = 48; ok && i < 64; i++) ok = b[i] == 0;
    if (ok) {
        l->size = len;
        l->rate = (uint32_t)at_le(b + 16, 4);
        l->interval = (uint32_t)at_le(b + 20, 4);
        memcpy(l->uuid, b + 24, 16);
        l->start_ms = (int64_t)at_le(b + 40, 8);
        l->n = (len - 64) / 24;
        l->ev = calloc(l->n ? l->n : 1, sizeof *l->ev);
        ok = l->ev != NULL;
    }
    for (uint64_t i = 0; ok && i < l->n; i++) {
        const uint8_t *r = b + 64 + 24 * i;
        bm_auto_event *e = &l->ev[i];
        e->frame = at_le(r, 8);
        e->strip_id = (uint32_t)at_le(r + 8, 4);
        e->strip_kind = r[12];
        e->param = r[13];
        e->flags = r[14];
        e->reserved = r[15];
        const uint32_t bits = (uint32_t)at_le(r + 16, 4);
        memcpy(&e->value, &bits, 4);
        e->bus_id = (uint32_t)at_le(r + 20, 4);
        l->bad += !(e->flags & 0x80) || (e->flags & 0x7E) || e->reserved || e->strip_kind > 2 ||
                  e->param > 4 || (i && e->frame < l->ev[i - 1].frame) ||
                  (e->param == 4) != (e->bus_id != 0) || (e->strip_kind == 2 && e->strip_id) ||
                  ((e->flags & 1) && e->frame % l->interval != 0);
    }
    free(data);
    return ok;
}

/* ---- Standard MIDI File --------------------------------------------------- */

typedef struct mid_event {
    int      track;        /* chunk number, 0 = the first */
    uint64_t tick;
    uint8_t  channel, cc, value;
} mid_event;

typedef struct mid_file {
    int        format, tracks, division;
    uint32_t   tempo_us;
    char       text[64];             /* first text event */
    char       name[128][64];        /* per chunk */
    mid_event *ev;
    size_t     n;
    char       err[120];             /* "" = well formed */
} mid_file;

static inline uint32_t mid_be(const uint8_t *p, int bytes)
{
    uint32_t v = 0;
    for (int i = 0; i < bytes; i++) v = v << 8 | p[i];
    return v;
}

static inline void mid_free(mid_file *m)
{
    free(m->ev);
    m->ev = NULL;
    m->n = 0;
}

/* Reads the file the way the specification says: any chunk lengths, running
 * status, meta and SysEx events of any kind. */
static inline bool mid_read(mid_file *m, const char *path)
{
    memset(m, 0, sizeof *m);
    char *data;
    size_t len, cap = 0;
    if (bm_fs_read_all(path, &data, &len, (size_t)1 << 31) != BM_OK) {
        snprintf(m->err, sizeof m->err, "cannot read the file");
        return false;
    }
    const uint8_t *b = (const uint8_t *)data, *end = b + len, *p = b;
#define MID_BAD(...)                                \
    do {                                            \
        snprintf(m->err, sizeof m->err, __VA_ARGS__); \
        free(data);                                 \
        return false;                               \
    } while (0)
    if (len < 14 || memcmp(p, "MThd", 4) != 0 || mid_be(p + 4, 4) != 6) MID_BAD("no MThd");
    m->format = (int)mid_be(p + 8, 2);
    m->tracks = (int)mid_be(p + 10, 2);
    m->division = (int)mid_be(p + 12, 2);
    p += 14;
    for (int t = 0; t < m->tracks; t++) {
        if (end - p < 8 || memcmp(p, "MTrk", 4) != 0) MID_BAD("chunk %d: no MTrk", t);
        const uint32_t clen = mid_be(p + 4, 4);
        p += 8;
        if ((uint64_t)(end - p) < clen) MID_BAD("chunk %d is longer than the file", t);
        const uint8_t *ce = p + clen;
        uint64_t tick = 0;
        uint8_t status = 0;
        bool ended = false;
        while (p < ce) {
            if (ended) MID_BAD("chunk %d: something after its end event", t);
            uint32_t v = 0;
            int k = 0;
            do {
                if (p >= ce || k++ == 4) MID_BAD("chunk %d: bad delta", t);
                v = v << 7 | (*p & 0x7F);
            } while (*p++ & 0x80);
            tick += v;
            if (p >= ce) MID_BAD("chunk %d: cut short", t);
            if (*p & 0x80) status = *p++;
            if (status == 0xFF || status == 0xF0 || status == 0xF7) {
                const uint8_t type = status == 0xFF ? *p++ : 0;
                uint32_t n = 0;
                k = 0;
                do {
                    if (p >= ce || k++ == 4) MID_BAD("chunk %d: bad length", t);
                    n = n << 7 | (*p & 0x7F);
                } while (*p++ & 0x80);
                if ((uint64_t)(ce - p) < n) MID_BAD("chunk %d: meta event too long", t);
                const int cut = n < 63 ? (int)n : 63;
                if (type == 0x2F) ended = true;
                if (type == 0x51 && n == 3) m->tempo_us = mid_be(p, 3);
                if (type == 0x03 && t < 128) snprintf(m->name[t], 64, "%.*s", cut, (const char *)p);
                if (type == 0x01 && !m->text[0] && t == 0)
                    snprintf(m->text, 64, "%.*s", cut, (const char *)p);
                p += n;
                status = 0;
                continue;
            }
            if (status < 0x80) MID_BAD("chunk %d: data without status", t);
            const int need = (status & 0xE0) == 0xC0 ? 1 : 2;
            if (ce - p < need || (p[0] | p[need - 1]) & 0x80) MID_BAD("chunk %d: bad event", t);
            if ((status & 0xF0) == 0xB0) {
                if (m->n == cap) {
                    cap = cap ? cap * 2 : 1024;
                    mid_event *more = realloc(m->ev, cap * sizeof *more);
                    if (!more) MID_BAD("out of memory");
                    m->ev = more;
                }
                m->ev[m->n++] = (mid_event){ t, tick, status & 0x0F, p[0], p[1] };
            }
            p += need;
        }
        if (!ended) MID_BAD("chunk %d has no end event", t);
    }
    if (p != end) MID_BAD("%ld bytes after the last chunk", (long)(end - p));
#undef MID_BAD
    free(data);
    return true;
}

#endif /* BM_TEST_AUTOMATION_UTIL_H */
