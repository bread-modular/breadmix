/*
 * test_fx_util.h - helpers of the effects' tests (tests/test_fx*.c): make a
 * device, set parameters by name, run signals through it, measure them.
 */
#ifndef BM_TEST_FX_UTIL_H
#define BM_TEST_FX_UTIL_H

#include "breadmix/bm_fx.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FXT_PI 3.14159265358979323846

/* Index of parameter `id` of a device, -1 if it has none. */
static inline int fxt_index(const char *type, const char *id)
{
    const bm_fx_desc *d = bm_fx_find(type);
    if (!d) return -1;
    for (unsigned i = 0; i < d->n_params; i++)
        if (strcmp(d->params[i].id, id) == 0) return (int)i;
    return -1;
}

/* Sets parameter `id` of processor p; aborts the test program on a name
 * the device does not have (a test that sets nothing must not pass). */
static inline void fxt_set(bm_processor *p, const char *id, float v)
{
    int i = fxt_index(p->vt->type, id);
    if (i < 0) {
        fprintf(stderr, "test_fx: %s has no parameter %s\n", p->vt->type, id);
        abort();
    }
    p->vt->set_param(p, (uint32_t)i, v);
}

/* A prepared processor (NULL if create or prepare failed). */
static inline bm_processor *fxt_make(const char *type, uint32_t rate, uint32_t channels)
{
    bm_processor *p = bm_fx_create(type);
    if (!p) return NULL;
    bm_proc_setup s = { rate, 4096, channels };
    if (p->vt->prepare(p, &s) != BM_OK) {
        p->vt->destroy(p);
        return NULL;
    }
    return p;
}

static inline void fxt_free(bm_processor *p)
{
    if (p) p->vt->destroy(p);
}

/* Runs `frames` frames of x[0..ch) through p in place, `block` at a time. */
static inline void fxt_run(bm_processor *p, float *const *x, uint32_t ch, size_t frames, uint32_t block)
{
    for (size_t at = 0; at < frames; at += block) {
        uint32_t n = (uint32_t)(frames - at < block ? frames - at : block);
        float *io[2] = { x[0] + at, ch > 1 ? x[1] + at : NULL };
        p->vt->process(p, io, ch, n);
    }
}

static inline void fxt_run_mono(bm_processor *p, float *x, size_t frames, uint32_t block)
{
    float *io[1] = { x };
    fxt_run(p, io, 1, frames, block);
}

static inline float *fxt_alloc(size_t frames)
{
    float *x = calloc(frames ? frames : 1, sizeof(float));
    if (!x) abort();
    return x;
}

static inline void fxt_sine(float *x, size_t frames, double rate, double freq, double amp)
{
    for (size_t i = 0; i < frames; i++) x[i] = (float)(amp * sin(2.0 * FXT_PI * freq * (double)i / rate));
}

/* Adds a sine to x. */
static inline void fxt_add_sine(float *x, size_t frames, double rate, double freq, double amp)
{
    for (size_t i = 0; i < frames; i++) x[i] += (float)(amp * sin(2.0 * FXT_PI * freq * (double)i / rate));
}

/* Deterministic white noise in [-amp, amp]. */
static inline void fxt_noise(float *x, size_t frames, double amp, uint32_t seed)
{
    uint32_t s = seed ? seed : 1u;
    for (size_t i = 0; i < frames; i++) {
        s ^= s << 13; s ^= s >> 17; s ^= s << 5;
        x[i] = (float)(amp * ((double)s / 2147483648.0 - 1.0));
    }
}

static inline double fxt_rms(const float *x, size_t from, size_t to)
{
    double s = 0.0;
    for (size_t i = from; i < to; i++) s += (double)x[i] * (double)x[i];
    return to > from ? sqrt(s / (double)(to - from)) : 0.0;
}

static inline double fxt_peak(const float *x, size_t from, size_t to)
{
    double m = 0.0;
    for (size_t i = from; i < to; i++) if (fabs((double)x[i]) > m) m = fabs((double)x[i]);
    return m;
}

static inline double fxt_db(double lin) { return 20.0 * log10(lin > 1e-30 ? lin : 1e-30); }

/* Largest |second difference|: how sharp the sharpest corner in x is.  A
 * sine of amplitude A at f has A x (2 pi f / rate)^2; a step of h, h. */
static inline double fxt_corner(const float *x, size_t from, size_t to)
{
    double m = 0.0;
    for (size_t i = from + 2; i < to; i++) {
        double d = fabs((double)x[i] - 2.0 * (double)x[i - 1] + (double)x[i - 2]);
        if (d > m) m = d;
    }
    return m;
}

/* Amplitude of the sine at f in x[from, to): its DFT bin.  Exact for a
 * whole number of periods in the window. */
static inline double fxt_tone(const float *x, size_t from, size_t to, double rate, double f)
{
    double re = 0.0, im = 0.0;
    for (size_t i = from; i < to; i++) {
        double ph = 2.0 * FXT_PI * f * (double)i / rate;
        re += (double)x[i] * cos(ph);
        im += (double)x[i] * sin(ph);
    }
    return to > from ? 2.0 * sqrt(re * re + im * im) / (double)(to - from) : 0.0;
}

static inline int fxt_finite(const float *x, size_t frames)
{
    for (size_t i = 0; i < frames; i++) if (!isfinite(x[i])) return 0;
    return 1;
}

/* Gain (dB) of p for a sine at f: RMS out over RMS in, the second half of
 * `seconds`. Mono, a fresh copy of p's state is not made: reset first. */
static inline double fxt_sine_gain_db(bm_processor *p, double rate, double f, double amp, double seconds)
{
    size_t n = (size_t)(rate * seconds);
    float *x = fxt_alloc(n), *y = fxt_alloc(n);
    fxt_sine(x, n, rate, f, amp);
    memcpy(y, x, n * sizeof(float));
    p->vt->reset(p);
    fxt_run_mono(p, y, n, 256);
    uint32_t lat = p->vt->latency_frames(p);
    double g = fxt_rms(y, n / 2, n) / fxt_rms(x, n / 2 - lat, n - lat);
    free(x);
    free(y);
    return fxt_db(g);
}

#endif /* BM_TEST_FX_UTIL_H */
