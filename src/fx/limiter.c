/*
 * limiter.c - "limiter": look-ahead peak limiter (bm_fx.h).
 *
 * The audio (times the drive, over the ceiling, so the limit is 1.0 inside)
 * goes through a delay of D frames, D = the longest look-ahead (5 ms): the
 * latency, the same whatever the look-ahead is set to.  The gain computer
 * reads the same delay line L frames ahead of the audio's output (L = the
 * look-ahead):
 *
 *   wanted gain   1 / |x| above 1.0 (the louder channel: stereo is linked)
 *   hold          smallest wanted gain of the last L + 1 frames
 *   release       the gain rises towards 1 by the release, never above hold;
 *                 auto release: also never above a slow stage (100 ms
 *                 attack, 1 s release), and the release itself is 30 ms
 *   smoothing     average of the last L released gains: a ramp of L frames
 *                 that ends exactly at the peak
 *
 * Each released gain is at most the wanted gain of every frame within L
 * after it, so the average over L is at most the wanted gain of the frame
 * leaving the delay: the output does not exceed the ceiling (a clamp at the
 * ceiling catches the last rounding).  The ceiling a frame was divided by
 * travels through the delay with it and multiplies it on the way out, so a
 * ceiling that moves (a ramp in dB) changes the level nowhere but at the
 * limit.  When L changes, the gain computer
 * catches up (reads the frames it skipped) or waits (frames it already
 * read), which keeps that guarantee through the change; the audio's delay
 * stays D.
 *
 * Released gains are Q24 integers so the running sum of the average never
 * drifts.
 */
#include "fx_private.h"

#include <stdlib.h>

enum { P_DRIVE, P_CEILING, P_RELEASE, P_AUTO, P_LOOKAHEAD, P_COUNT };

#define LA_MAX_MS 5.0f

static const bm_fx_param_desc limiter_params[P_COUNT] = {
    { "drive",     "Drive",        "dB", "lin",  "", 0,   24,         0,    0.1f },
    { "ceiling",   "Ceiling",      "dB", "lin",  "", -24, 0,          -1,   0.1f },
    { "release",   "Release",      "ms", "log",  "", 1,   1000,       100,  0 },
    { "auto",      "Auto release", "",   "bool", "", 0,   1,          1,    1 },
    { "lookahead", "Look-ahead",   "ms", "lin",  "", 0,   LA_MAX_MS,  1.5f, 0.1f },
};

#define GQ_ONE   (1 << 24)
#define GQ       16777216.0f
#define AUTO_FAST_S      0.030f
#define AUTO_SLOW_ATT_S  0.100f
#define AUTO_SLOW_REL_S  1.0f

typedef struct limiter {
    fx_base   b;
    uint32_t  D, mask;                 /* delay; ring size - 1 (a power of two) */
    float    *mem;                     /* one allocation for the rings */
    float    *x[FX_MAX_CH];            /* driven input over the ceiling */
    float    *ceil;                    /* the ceiling of each frame in x */
    int32_t  *g;                       /* released gain per detector frame, Q24 */
    float    *dq_val;                  /* sliding minimum: values ... */
    uint32_t *dq_idx;                  /* ... and their frames, [head, tail) */
    uint32_t  head, tail;
    uint32_t  pos;                     /* frame of the next input */
    uint32_t  det;                     /* next frame the gain computer reads */
    uint32_t  L;                       /* look-ahead, frames */
    int64_t   g_sum;                   /* of the last L released gains */
    float     g_rel, g_slow;
    float     rel, slow_att, slow_rel;
    bool      auto_rel;
    fx_ramp   drive_db, ceil_db;
    float     ig0, ig1;                /* drive / ceiling at the start, end of the tick */
    float     c0, c1;                  /* ceiling at the start, end of the tick */
} limiter;

static void limiter_release(fx_base *b)
{
    limiter *l = (limiter *)b;
    free(l->mem);
    l->mem = NULL;
}

static int limiter_alloc(fx_base *b)
{
    limiter *l = (limiter *)b;
    l->D = (uint32_t)(LA_MAX_MS * 0.001f * b->fs + 0.5f);
    uint32_t size = 1;
    while (size < l->D + 2) size <<= 1;
    l->mask = size - 1;
    /* x rings, ceil, g, dq_val, dq_idx: 4-byte elements each */
    l->mem = malloc((size_t)size * (FX_MAX_CH + 4) * sizeof(float));
    if (!l->mem) return BM_ERR_NOMEM;
    for (uint32_t c = 0; c < FX_MAX_CH; c++) l->x[c] = l->mem + (size_t)c * size;
    l->ceil = l->mem + (size_t)FX_MAX_CH * size;
    l->g = (int32_t *)(void *)(l->mem + (size_t)(FX_MAX_CH + 1) * size);
    l->dq_val = l->mem + (size_t)(FX_MAX_CH + 2) * size;
    l->dq_idx = (uint32_t *)(void *)(l->mem + (size_t)(FX_MAX_CH + 3) * size);
    b->latency = l->D;
    return BM_OK;
}

/* Writes every page of the rings, so none is first touched on the RT thread. */
static void limiter_clear(fx_base *b)
{
    limiter *l = (limiter *)b;
    const uint32_t size = l->mask + 1;
    for (uint32_t c = 0; c < FX_MAX_CH; c++) memset(l->x[c], 0, size * sizeof(float));
    for (uint32_t i = 0; i < size; i++) {
        l->ceil[i] = 1.0f;
        l->g[i] = GQ_ONE;
        l->dq_val[i] = 1.0f;
        l->dq_idx[i] = 0;
    }
    l->head = l->tail = 0;
    l->pos = 0;
    l->g_rel = l->g_slow = 1.0f;
}

static uint32_t lookahead_frames(const limiter *l)
{
    uint32_t L = (uint32_t)(l->b.param[P_LOOKAHEAD] * 0.001f * l->b.fs + 0.5f);
    return L > l->D ? l->D : L;
}

static void limiter_tick(fx_base *b, uint32_t changed, bool snap)
{
    limiter *l = (limiter *)b;
    if (snap) {
        fx_ramp_snap(&l->drive_db, b->param[P_DRIVE]);
        fx_ramp_snap(&l->ceil_db, b->param[P_CEILING]);
        l->c1 = fx_db_to_lin(l->ceil_db.next);
        l->ig1 = fx_db_to_lin(l->drive_db.next) / l->c1;
        /* after clear: every released gain is 1 */
        l->L = lookahead_frames(l);
        l->det = l->pos - l->D + l->L;
        l->g_sum = (int64_t)l->L * GQ_ONE;
    } else if (changed) {
        fx_ramp_set(&l->drive_db, b->param[P_DRIVE], b->ramp_ticks);
        fx_ramp_set(&l->ceil_db, b->param[P_CEILING], b->ramp_ticks);
        const uint32_t L = lookahead_frames(l);
        if (L != l->L) {
            l->L = L;
            int64_t sum = 0;
            for (uint32_t k = 1; k <= L; k++) sum += l->g[(l->det - k) & l->mask];
            l->g_sum = sum;
        }
    }
    fx_ramp_tick(&l->drive_db);
    fx_ramp_tick(&l->ceil_db);
    /* the gains move in dB from tick to tick, in a line within one */
    l->c0 = l->c1;
    l->ig0 = l->ig1;
    if (fx_ramp_moving(&l->drive_db) || fx_ramp_moving(&l->ceil_db)) {
        l->c1 = fx_db_to_lin(l->ceil_db.next);
        l->ig1 = fx_db_to_lin(l->drive_db.next) / l->c1;
    }
    if (snap || (changed & ((1u << P_RELEASE) | (1u << P_AUTO)))) {
        l->auto_rel = fx_on(b->param[P_AUTO]);
        l->rel = fx_time_coef(b->fs, l->auto_rel ? AUTO_FAST_S : b->param[P_RELEASE] * 0.001f);
        l->slow_att = fx_time_coef(b->fs, AUTO_SLOW_ATT_S);
        l->slow_rel = fx_time_coef(b->fs, AUTO_SLOW_REL_S);
    }
}

/* The gain computer reads frame j. */
static inline void consume(limiter *l, uint32_t j, uint32_t ch)
{
    const uint32_t mask = l->mask, L = l->L;
    float a = fabsf(l->x[0][j & mask]);
    for (uint32_t c = 1; c < ch; c++) {
        float v = fabsf(l->x[c][j & mask]);
        if (v > a) a = v;
    }
    if (l->b.meter) {
        const float level = a * l->ceil[j & mask];
        if (level > l->b.meter->detector) l->b.meter->detector = level;
    }
    const float want = a > 1.0f ? 1.0f / a : 1.0f;

    while (l->head != l->tail && (int32_t)(j - l->dq_idx[l->head & mask]) > (int32_t)L) l->head++;
    while (l->tail != l->head && l->dq_val[(l->tail - 1) & mask] >= want) l->tail--;
    l->dq_val[l->tail & mask] = want;
    l->dq_idx[l->tail & mask] = j;
    l->tail++;
    const float hold = l->dq_val[l->head & mask];

    float g = l->g_rel + l->rel * (1.0f - l->g_rel);
    l->g_slow += (hold < l->g_slow ? l->slow_att : l->slow_rel) * (hold - l->g_slow);
    if (l->auto_rel && g > l->g_slow) g = l->g_slow;
    if (g > hold) g = hold;
    l->g_rel = g;
    if (L) {
        int32_t gq = (int32_t)(g * GQ);
        l->g_sum += gq - l->g[(j - L) & mask];
        l->g[j & mask] = gq;
    }
}

static void limiter_run(fx_base *b, float *const *io, uint32_t ch, uint32_t n, uint32_t at)
{
    limiter *l = (limiter *)b;
    const uint32_t mask = l->mask, D = l->D;
    const float ig0 = l->ig0, igd = (l->ig1 - l->ig0) * (1.0f / (float)FX_TICK);
    const float c0 = l->c0, cd = (l->c1 - l->c0) * (1.0f / (float)FX_TICK);

    for (uint32_t i = 0; i < n; i++) {
        const float k = (float)(at + i + 1);
        const float ig = ig0 + igd * k;
        const uint32_t pos = l->pos;
        for (uint32_t c = 0; c < ch; c++) l->x[c][pos & mask] = io[c][i] * ig;
        l->ceil[pos & mask] = c0 + cd * k;

        /* read up to L frames ahead of the output, catching up after the
         * look-ahead grew, waiting after it shrank */
        while ((int32_t)(pos - D + l->L - l->det) >= 0) consume(l, l->det++, ch);
        const float g = l->L ? (float)l->g_sum * (1.0f / ((float)l->L * GQ)) : l->g_rel;

        if (b->meter && g < b->meter->min_gain) b->meter->min_gain = g;
        const uint32_t out = (pos - D) & mask;
        const float og = l->ceil[out];
        for (uint32_t c = 0; c < ch; c++) {
            float y = l->x[c][out] * g * og;
            if (y > og) y = og;
            if (y < -og) y = -og;
            io[c][i] = y;
        }
        l->pos = pos + 1;
    }
}

static const fx_ops limiter_ops = { limiter_tick, limiter_run, limiter_clear, limiter_alloc, limiter_release };
static const bm_processor_vtbl limiter_vt = FX_VTBL_METERED("limiter");

static bm_processor *limiter_create(const bm_fx_module *module)
{
    limiter *l = (limiter *)fx_new(sizeof(limiter), &module->desc, &limiter_ops, module->vt);
    return l ? &l->b.proc : NULL;
}

const bm_fx_module bm_fx_limiter_module = {
    .desc = { "limiter", "Limiter", P_COUNT, limiter_params },
    .vt = &limiter_vt,
    .create = limiter_create,
};
