/*
 * test_playback_util.h - what the playback tests share: takes with known
 * content written straight to disk, a small writer for automation logs
 * (the capture side is another module; this one follows
 * docs/SESSION_FORMAT.md, section 6, and nothing else), and a brute-force
 * reference for the state of a log.  Header only; include it after
 * bm_test.h and bm_test_util.h.
 */
#ifndef BM_TEST_PLAYBACK_UTIL_H
#define BM_TEST_PLAYBACK_UTIL_H

#include "breadmix/bm_automation.h"
#include "breadmix/bm_platform.h"
#include "breadmix/bm_playback.h"
#include "breadmix/bm_rf64.h"
#include "breadmix/bm_types.h"
#include "breadmix/bm_util.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- pseudo-random numbers (the same on every machine) ------------------ */

typedef struct pbt_rng {
    uint64_t s;
} pbt_rng;

static inline uint64_t pbt_next(pbt_rng *r)
{
    uint64_t z = (r->s += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

static inline uint64_t pbt_below(pbt_rng *r, uint64_t n)
{
    return n ? pbt_next(r) % n : 0;
}

/* ---- the signal ---------------------------------------------------------
 *
 * What track `id`, channel `ch` holds at take frame `frame` of take `take`:
 * a 20-bit number that depends on all four, as an exact 24-bit sample.  So
 * a 24-bit file gives it back bit for bit, a sample that is one frame off
 * or from another track is a different number, and sixteen of them summed
 * stay below full scale.
 */
static inline bm_sample_t pbt_sample(uint32_t take, uint32_t id, uint32_t ch, bm_frames_t frame)
{
    uint64_t x = frame * 7919u + (uint64_t)id * 104729u + (uint64_t)ch * 1299709u +
                 (uint64_t)take * 15485863u;
    x ^= x >> 13;
    x *= 0x9E3779B1u;
    x ^= x >> 17;
    const int32_t v = (int32_t)(x & 0xFFFFFu) - 0x80000;        /* -2^19 .. 2^19-1 */
    return (bm_sample_t)v / 8388608.0f;
}

typedef struct pbt_track {
    uint32_t id;
    uint32_t channels;
} pbt_track;

static inline void pbt_uuid(uint32_t take, uint8_t out[16])
{
    for (int i = 0; i < 16; i++) out[i] = (uint8_t)(take * 31u + (uint32_t)i * 7u + 1u);
}

static inline bool pbt_write_text(const char *dir, const char *name, const char *text)
{
    char path[BM_PATH_LEN];
    return bm_path_join(path, sizeof path, dir, name) &&
           bm_fs_write_atomic(path, text, strlen(text)) == BM_OK;
}

/* take.json for a take made here. */
static inline bool pbt_write_take_json(const char *dir, uint32_t take, const pbt_track *tracks,
                                       uint32_t n, uint32_t rate, uint32_t bits, int64_t start_ms)
{
    size_t cap = 256 + (size_t)n * 128;
    char *text = malloc(cap);
    if (!text) return false;
    uint8_t uuid[16];
    pbt_uuid(take, uuid);
    size_t o = 0;
    int r = snprintf(text + o, cap - o, "{\"format\":1,\"app\":\"test\",\"take\":%u,\"uuid\":\"",
                     (unsigned)take);
    if (r < 0 || (size_t)r >= cap - o) { free(text); return false; }
    o += (size_t)r;
    for (int i = 0; i < 16; i++) {
        r = snprintf(text + o, cap - o, "%02x", uuid[i]);
        if (r < 0 || (size_t)r >= cap - o) { free(text); return false; }
        o += (size_t)r;
    }
    r = snprintf(text + o, cap - o, "\",\"start_ms\":%lld,\"sample_rate\":%u,\"bit_depth\":%u,\"tracks\":[",
                 (long long)start_ms, (unsigned)rate, (unsigned)bits);
    if (r < 0 || (size_t)r >= cap - o) { free(text); return false; }
    o += (size_t)r;
    for (uint32_t t = 0; t < n; t++) {
        r = snprintf(text + o, cap - o, "%s{\"id\":%u,\"name\":\"T%u\",\"channels\":%u,\"file\":\"track-%04u.wav\"}",
                     t ? "," : "", (unsigned)tracks[t].id, (unsigned)tracks[t].id,
                     (unsigned)tracks[t].channels, (unsigned)tracks[t].id);
        if (r < 0 || (size_t)r >= cap - o) { free(text); return false; }
        o += (size_t)r;
    }
    r = snprintf(text + o, cap - o, "]}\n");
    if (r < 0 || (size_t)r >= cap - o) { free(text); return false; }
    bool ok = pbt_write_text(dir, "take.json", text);
    free(text);
    return ok;
}

/*
 * One track file with the signal of pbt_sample in [0, frames).  With
 * `sparse_until` > 0 the frames before it are not written but left as a
 * hole (silence): that is how a file of several GiB is made in no time.
 */
static inline bool pbt_write_track(const char *dir, uint32_t take, const pbt_track *tr,
                                   uint64_t frames, uint32_t rate, uint32_t bits,
                                   uint64_t sparse_until, int64_t start_ms)
{
    char path[BM_PATH_LEN], name[40];
    snprintf(name, sizeof name, "track-%04u.wav", (unsigned)tr->id);
    if (!bm_path_join(path, sizeof path, dir, name)) return false;
    bm_wav_format fmt = { rate, (uint16_t)tr->channels, (uint16_t)bits };
    bm_wav_ident ident;
    memset(&ident, 0, sizeof ident);
    ident.track_id = tr->id;
    pbt_uuid(take, ident.take_uuid);
    ident.start_unix_ms = start_ms;
    bm_rf64_writer *w = NULL;
    if (bm_rf64_create(&w, path, &fmt, &ident) != BM_OK) return false;

    enum { CHUNK = 16384 };
    bm_sample_t *buf = malloc(sizeof(bm_sample_t) * CHUNK * 2);
    bool ok = buf != NULL;
    uint64_t at = 0;
    if (ok && sparse_until > 0) {
        if (sparse_until > frames) sparse_until = frames;
        ok = bm_rf64_write_silence(w, sparse_until) == BM_OK;
        at = sparse_until;
    }
    while (ok && at < frames) {
        const uint32_t n = frames - at < CHUNK ? (uint32_t)(frames - at) : CHUNK;
        const bm_sample_t *chans[2] = { buf, buf + CHUNK };
        for (uint32_t c = 0; c < tr->channels; c++)
            for (uint32_t i = 0; i < n; i++) buf[c * CHUNK + i] = pbt_sample(take, tr->id, c, at + i);
        ok = bm_rf64_write(w, chans, n) == BM_OK;
        at += n;
    }
    free(buf);
    if (bm_rf64_close(w) != BM_OK) ok = false;
    return ok;
}

/* A whole take directory: take.json and one file per track. */
static inline bool pbt_make_take(const char *dir, uint32_t take, const pbt_track *tracks,
                                 uint32_t n, uint64_t frames, uint32_t rate, uint32_t bits,
                                 int64_t start_ms)
{
    if (bm_fs_mkdir_p(dir) != BM_OK) return false;
    if (!pbt_write_take_json(dir, take, tracks, n, rate, bits, start_ms)) return false;
    for (uint32_t t = 0; t < n; t++)
        if (!pbt_write_track(dir, take, &tracks[t], frames, rate, bits, 0, start_ms)) return false;
    return true;
}

/* ---- automation logs ---------------------------------------------------- */

typedef struct pbt_log {
    bm_file *f;
    uint8_t *buf;
    size_t   used, cap;
    uint64_t offset;
    uint64_t records;
    bool     ok;
} pbt_log;

static inline void pbt_put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static inline void pbt_put64(uint8_t *p, uint64_t v)
{
    pbt_put32(p, (uint32_t)v);
    pbt_put32(p + 4, (uint32_t)(v >> 32));
}

static inline void pbt_log_flush(pbt_log *l)
{
    if (l->used && bm_file_pwrite(l->f, l->buf, l->used, l->offset) != BM_OK) l->ok = false;
    l->offset += l->used;
    l->used = 0;
}

/* Creates <dir>/automation.bmal with its 64-byte header. */
static inline bool pbt_log_create(pbt_log *l, const char *dir, uint32_t take, uint32_t rate,
                                  uint32_t interval_frames)
{
    memset(l, 0, sizeof *l);
    char path[BM_PATH_LEN];
    if (!bm_path_join(path, sizeof path, dir, "automation.bmal")) return false;
    if (bm_file_open(&l->f, path, BM_FILE_WRITE | BM_FILE_CREATE | BM_FILE_TRUNC) != BM_OK)
        return false;
    l->cap = 24u * 8192u;
    l->buf = malloc(l->cap);
    if (!l->buf) return false;
    l->ok = true;
    uint8_t h[64];
    memset(h, 0, sizeof h);
    memcpy(h, "BMAL", 4);
    pbt_put32(h + 4, 1);
    pbt_put32(h + 8, 64);
    pbt_put32(h + 12, 24);
    pbt_put32(h + 16, rate);
    pbt_put32(h + 20, interval_frames);
    pbt_uuid(take, h + 24);
    memcpy(l->buf, h, sizeof h);
    l->used = sizeof h;
    return true;
}

static inline void pbt_log_put(pbt_log *l, const bm_auto_event *ev)
{
    if (l->used + 24 > l->cap) pbt_log_flush(l);
    uint8_t *p = l->buf + l->used;
    pbt_put64(p, ev->frame);
    pbt_put32(p + 8, ev->strip_id);
    p[12] = ev->strip_kind;
    p[13] = ev->param;
    p[14] = ev->flags;
    p[15] = 0;
    uint32_t bits;
    memcpy(&bits, &ev->value, sizeof bits);
    pbt_put32(p + 16, bits);
    pbt_put32(p + 20, ev->bus_id);
    l->used += 24;
    l->records++;
}

static inline void pbt_log_event(pbt_log *l, bm_frames_t frame, bm_strip_kind kind, uint32_t id,
                                 bm_param param, uint32_t bus_id, float value, bool key)
{
    bm_auto_event ev;
    memset(&ev, 0, sizeof ev);
    ev.frame = frame;
    ev.strip_kind = (uint8_t)kind;
    ev.strip_id = id;
    ev.param = (uint8_t)param;
    ev.bus_id = bus_id;
    ev.value = value;
    ev.flags = (uint8_t)(BM_AUTO_VALID | (key ? BM_AUTO_KEYFRAME : 0));
    pbt_log_put(l, &ev);
}

static inline bool pbt_log_close(pbt_log *l)
{
    if (!l->f) return false;
    pbt_log_flush(l);
    bm_file_close(l->f);
    free(l->buf);
    l->f = NULL;
    l->buf = NULL;
    return l->ok;
}

/* ---- a parameter table: the reference for "the state at a frame" -------- */

#define PBT_MAX_PARAMS 1024

typedef struct pbt_state {
    bm_auto_event p[PBT_MAX_PARAMS];
    bool          set[PBT_MAX_PARAMS];
    int           n;
} pbt_state;

static inline int pbt_state_find(pbt_state *s, uint8_t kind, uint32_t id, uint8_t param,
                                 uint32_t bus_id, bool add)
{
    for (int i = 0; i < s->n; i++)
        if (s->p[i].strip_kind == kind && s->p[i].strip_id == id && s->p[i].param == param &&
            s->p[i].bus_id == bus_id)
            return i;
    if (!add || s->n == PBT_MAX_PARAMS) return -1;
    memset(&s->p[s->n], 0, sizeof s->p[0]);
    s->p[s->n].strip_kind = kind;
    s->p[s->n].strip_id = id;
    s->p[s->n].param = param;
    s->p[s->n].bus_id = bus_id;
    s->set[s->n] = false;
    return s->n++;
}

static inline void pbt_state_apply(pbt_state *s, const bm_auto_event *ev)
{
    int i = pbt_state_find(s, ev->strip_kind, ev->strip_id, ev->param, ev->bus_id, true);
    if (i < 0) return;
    s->p[i].value = ev->value;
    s->set[i] = true;
}

#endif /* BM_TEST_PLAYBACK_UTIL_H */
