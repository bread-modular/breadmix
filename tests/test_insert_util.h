/*
 * test_insert_util.h - a processor factory for the tests of the insert
 * slots' life cycle (test_app_inserts.c, test_render_inserts.c).  Header
 * only; include it after bm_test.h.
 *
 * ti_create (for bm_app_set_fx_factory and bm_render_spec.fx_create) makes
 * a real effect with bm_fx_create and wraps it: every call is counted and
 * checked against the contract of bm_insert.h (prepared before it runs,
 * the channel count it was prepared for, no more frames than max_block,
 * destroyed once), and the wrapper can fail its prepare or replace what
 * the effect does by something a test can predict.
 */
#ifndef BM_TEST_INSERT_UTIL_H
#define BM_TEST_INSERT_UTIL_H

#include "breadmix/bm_fx.h"

#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

typedef enum ti_mode {
    TI_REAL = 0,      /* the effect itself */
    TI_ZERO,          /* silence out */
    TI_NEGATE,        /* the input, its sign turned */
    TI_NAN,           /* not a number out */
    TI_DUCK           /* keyed: the input x (1 - |key|), the louder key
                       * channel; unkeyed: the input as it is */
} ti_mode;

typedef struct ti_counts {
    atomic_uint created, prepared, destroyed, resets, params;
    atomic_uint process_calls;
    atomic_uint keyed_calls;      /* of them, process_keyed */
    atomic_uint bad;              /* calls against the contract */
    atomic_uint max_frames;       /* largest nframes seen */
    atomic_uint min_frames;       /* smallest (0 = none yet) */
    atomic_uint channels_seen;    /* bit c: process() was given c channels */
    atomic_int  fail_prepare;     /* the next n prepares fail */
    atomic_int  fail_create;      /* the next n creates return NULL */
    atomic_int  mode;             /* ti_mode of the processors made from now on */
} ti_counts;

typedef struct ti_proc {
    bm_processor  base;
    bm_processor *inner;
    ti_counts    *c;
    ti_mode       mode;
    uint32_t      channels, max_block;
    bool          prepared;
    atomic_bool   destroyed;
} ti_proc;

static inline void ti_counts_init(ti_counts *c)
{
    memset(c, 0, sizeof *c);
    atomic_init(&c->created, 0);
    atomic_init(&c->prepared, 0);
    atomic_init(&c->destroyed, 0);
    atomic_init(&c->resets, 0);
    atomic_init(&c->params, 0);
    atomic_init(&c->process_calls, 0);
    atomic_init(&c->keyed_calls, 0);
    atomic_init(&c->bad, 0);
    atomic_init(&c->max_frames, 0);
    atomic_init(&c->min_frames, 0);
    atomic_init(&c->channels_seen, 0);
    atomic_init(&c->fail_prepare, 0);
    atomic_init(&c->fail_create, 0);
    atomic_init(&c->mode, TI_REAL);
}

/* Processors made and not destroyed. */
static inline unsigned ti_alive(ti_counts *c)
{
    return atomic_load(&c->created) - atomic_load(&c->destroyed);
}

static inline int ti_prepare(bm_processor *bp, const bm_proc_setup *s)
{
    ti_proc *p = (ti_proc *)bp;
    if (atomic_load(&p->destroyed)) atomic_fetch_add(&p->c->bad, 1);
    if (atomic_load(&p->c->fail_prepare) > 0) {
        atomic_fetch_sub(&p->c->fail_prepare, 1);
        return BM_ERR_NOMEM;
    }
    const int rc = p->inner->vt->prepare(p->inner, s);
    if (rc != BM_OK) return rc;
    p->channels = s->channels;
    p->max_block = s->max_block;
    p->prepared = true;
    atomic_fetch_add(&p->c->prepared, 1);
    return BM_OK;
}

static inline void ti_reset(bm_processor *bp)
{
    ti_proc *p = (ti_proc *)bp;
    if (!p->prepared || atomic_load(&p->destroyed)) atomic_fetch_add(&p->c->bad, 1);
    atomic_fetch_add(&p->c->resets, 1);
    p->inner->vt->reset(p->inner);
}

/* process (key NULL) and process_keyed: the key goes to the effect's own
 * process_keyed, or is not heard by one that has none. */
static inline void ti_process_any(bm_processor *bp, bm_sample_t *const *io, uint32_t channels,
                                  const bm_sample_t *const *key, uint32_t key_channels,
                                  uint32_t nframes)
{
    ti_proc *p = (ti_proc *)bp;
    ti_counts *c = p->c;
    if (!p->prepared || atomic_load(&p->destroyed) || channels != p->channels ||
        nframes == 0 || nframes > p->max_block ||
        (key && (key_channels < 1 || key_channels > 2 || !key[0] ||
                 (key_channels > 1 && !key[1]) || key[0] == io[0]))) {
        atomic_fetch_add(&c->bad, 1);
        return;
    }
    atomic_fetch_add(&c->process_calls, 1);
    if (key) atomic_fetch_add(&c->keyed_calls, 1);
    atomic_fetch_or(&c->channels_seen, 1u << channels);
    unsigned m = atomic_load(&c->max_frames);
    while (nframes > m && !atomic_compare_exchange_weak(&c->max_frames, &m, nframes)) {
    }
    m = atomic_load(&c->min_frames);
    while ((m == 0 || nframes < m) && !atomic_compare_exchange_weak(&c->min_frames, &m, nframes)) {
    }
    switch (p->mode) {
    case TI_REAL:
        if (key && p->inner->vt->process_keyed)
            p->inner->vt->process_keyed(p->inner, io, channels, key, key_channels, nframes);
        else
            p->inner->vt->process(p->inner, io, channels, nframes);
        break;
    case TI_ZERO:
        for (uint32_t ch = 0; ch < channels; ch++) memset(io[ch], 0, nframes * sizeof(float));
        break;
    case TI_NEGATE:
        for (uint32_t ch = 0; ch < channels; ch++)
            for (uint32_t i = 0; i < nframes; i++) io[ch][i] = -io[ch][i];
        break;
    case TI_NAN:
        for (uint32_t ch = 0; ch < channels; ch++)
            for (uint32_t i = 0; i < nframes; i++) io[ch][i] = nanf("");
        break;
    case TI_DUCK:
        if (!key) break;
        for (uint32_t i = 0; i < nframes; i++) {
            float k = fabsf(key[0][i]);
            if (key_channels > 1 && fabsf(key[1][i]) > k) k = fabsf(key[1][i]);
            const float g = k >= 1.0f ? 0.0f : 1.0f - k;
            for (uint32_t ch = 0; ch < channels; ch++) io[ch][i] *= g;
        }
        break;
    }
}

static inline void ti_process(bm_processor *bp, bm_sample_t *const *io, uint32_t channels,
                              uint32_t nframes)
{
    ti_process_any(bp, io, channels, NULL, 0, nframes);
}

static inline void ti_process_keyed(bm_processor *bp, bm_sample_t *const *io, uint32_t channels,
                                    const bm_sample_t *const *key, uint32_t key_channels,
                                    uint32_t nframes)
{
    ti_process_any(bp, io, channels, key, key_channels, nframes);
}

static inline void ti_set_param(bm_processor *bp, uint32_t param, float value)
{
    ti_proc *p = (ti_proc *)bp;
    if (!p->prepared || atomic_load(&p->destroyed)) atomic_fetch_add(&p->c->bad, 1);
    atomic_fetch_add(&p->c->params, 1);
    p->inner->vt->set_param(p->inner, param, value);
}

static inline uint32_t ti_latency(bm_processor *bp)
{
    ti_proc *p = (ti_proc *)bp;
    return p->inner->vt->latency_frames(p->inner);
}

static inline void ti_destroy(bm_processor *bp)
{
    ti_proc *p = (ti_proc *)bp;
    if (atomic_exchange(&p->destroyed, true)) {
        atomic_fetch_add(&p->c->bad, 1);       /* twice: never freed, to see it */
        return;
    }
    atomic_fetch_add(&p->c->destroyed, 1);
    p->inner->vt->destroy(p->inner);
    free(p);
}

static const bm_processor_vtbl ti_vtbl = {
    "test-wrapper", ti_prepare, ti_reset, ti_process, ti_set_param, ti_latency, ti_destroy,
    ti_process_keyed, NULL,
};

/* The factory: `user` is a ti_counts. */
static inline bm_processor *ti_create(void *user, const char *type)
{
    ti_counts *c = user;
    if (atomic_load(&c->fail_create) > 0) {
        atomic_fetch_sub(&c->fail_create, 1);
        return NULL;
    }
    bm_processor *inner = bm_fx_create(type);
    if (!inner) return NULL;
    ti_proc *p = calloc(1, sizeof *p);
    if (!p) {
        inner->vt->destroy(inner);
        return NULL;
    }
    p->base.vt = &ti_vtbl;
    p->inner = inner;
    p->c = c;
    p->mode = (ti_mode)atomic_load(&c->mode);
    atomic_init(&p->destroyed, false);
    atomic_fetch_add(&c->created, 1);
    return &p->base;
}

/* A type to test with, and one of its parameters that is continuous (or
 * any), from the build's own list. */
static inline const bm_fx_desc *ti_type(unsigned i)
{
    const unsigned n = bm_fx_count();
    return n ? bm_fx_at(i % n) : NULL;
}

#endif /* BM_TEST_INSERT_UTIL_H */
