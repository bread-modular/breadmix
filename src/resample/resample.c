/*
 * resample.c - variable-ratio resampler for ratios very close to 1.
 *
 * A Kaiser-windowed sinc, tabulated at RS_PHASES fractional offsets, with
 * linear interpolation between neighbouring table rows.  The cut-off is at
 * half the sample rate: with a ratio within 1 % of 1 the images of the
 * audio band start at (fs - 20 kHz), so the filter needs no other cut-off,
 * and a fractional offset of exactly 0 gives the input back unchanged.
 *
 * Position arithmetic is integer (RS_FRAC_BITS fractional bits), so the
 * number of input frames consumed for n output frames is exact:
 *
 *     consumed = (frac + n * inc) >> RS_FRAC_BITS
 *
 * which is what lets the drift corrector take exactly that many frames out
 * of its ring before it calls bm_resampler_process.
 *
 * Portable, no OS headers.  process/needed/reset/phase are RT-safe.
 */
#include "breadmix/bm_resample.h"

#include <stdlib.h>
#include <string.h>

#define RS_PHASES_LOG2 9u
#define RS_PHASES      (1u << RS_PHASES_LOG2)
#define RS_FRAC_BITS   48u
#define RS_FRAC_ONE    ((uint64_t)1 << RS_FRAC_BITS)
#define RS_FRAC_MASK   (RS_FRAC_ONE - 1)
#define RS_MU_BITS     (RS_FRAC_BITS - RS_PHASES_LOG2)
#define RS_MU_MASK     (((uint64_t)1 << RS_MU_BITS) - 1)
#define RS_CHUNK       1024u   /* output frames per inner pass */

struct bm_resampler {
    uint32_t channels;
    uint32_t taps;
    uint32_t cap;      /* frames per channel in `work` */
    uint64_t frac;     /* fractional read position, RS_FRAC_BITS bits */
    float   *table;    /* (RS_PHASES + 1) rows of `taps` coefficients */
    float   *work;     /* channels x cap, planar; [0, taps) = history */
};

/* Modified Bessel function of the first kind, order 0. */
static double bessel_i0(double x)
{
    double sum = 1.0, term = 1.0;
    const double q = x * x * 0.25;
    for (int k = 1; k < 200; k++) {
        term *= q / ((double)k * (double)k);
        sum += term;
        if (term < sum * 1e-17) break;
    }
    return sum;
}

static double sinc(double t)
{
    const double pi = 3.14159265358979323846;
    if (fabs(t) < 1e-9) return 1.0;
    return sin(pi * t) / (pi * t);
}

/*
 * Kaiser beta for `taps`: the stop-band attenuation a transition band of
 * 20..28 kHz at 48 kHz allows, at most 140 dB (a float carries no more);
 * longer filters then get a narrower transition instead.
 */
static double kaiser_beta(uint32_t taps)
{
    const double dw = 2.0 * 3.14159265358979323846 * (8000.0 / 48000.0);
    double att = 2.285 * ((double)taps - 1.0) * dw + 7.95;
    if (att > 140.0) att = 140.0;
    if (att > 50.0) return 0.1102 * (att - 8.7);
    if (att > 21.0) return 0.5842 * pow(att - 21.0, 0.4) + 0.07886 * (att - 21.0);
    return 0.0;
}

static void build_table(float *table, uint32_t taps)
{
    const double beta = kaiser_beta(taps);
    const double i0b = bessel_i0(beta);
    const double half = (double)taps * 0.5;

    for (uint32_t p = 0; p <= RS_PHASES; p++) {
        const double f = (double)p / (double)RS_PHASES;
        double row[BM_RESAMPLE_MAX_TAPS];
        double sum = 0.0;
        for (uint32_t k = 0; k < taps; k++) {
            /* tap k sits at k - (taps/2 - 1) - f input frames from the
             * point being interpolated */
            const double t = (double)k - (half - 1.0) - f;
            const double x = t / half;
            double w = 0.0;
            if (x > -1.0 && x < 1.0) w = bessel_i0(beta * sqrt(1.0 - x * x)) / i0b;
            row[k] = sinc(t) * w;
            /* On a whole frame the sinc is exactly one tap: a fractional
             * offset of 0 hands the input through bit for bit. */
            if (p == 0) row[k] = k == taps / 2u - 1u ? 1.0 : 0.0;
            if (p == RS_PHASES) row[k] = k == taps / 2u ? 1.0 : 0.0;
            sum += row[k];
        }
        /* unity gain at 0 Hz for every phase: no ripple on a steady level */
        for (uint32_t k = 0; k < taps; k++) table[(size_t)p * taps + k] = (float)(row[k] / sum);
    }
}

static uint32_t round_taps(uint32_t taps)
{
    if (taps == 0) taps = BM_RESAMPLE_DEFAULT_TAPS;
    if (taps < BM_RESAMPLE_MIN_TAPS) taps = BM_RESAMPLE_MIN_TAPS;
    if (taps > BM_RESAMPLE_MAX_TAPS) taps = BM_RESAMPLE_MAX_TAPS;
    return (taps + 7u) & ~7u;
}

bm_resampler *bm_resampler_create(uint32_t channels, uint32_t taps)
{
    if (channels == 0) return NULL;
    bm_resampler *rs = calloc(1, sizeof *rs);
    if (!rs) return NULL;

    rs->channels = channels;
    rs->taps = round_taps(taps);
    /* history + what one pass can consume at the largest ratio */
    rs->cap = rs->taps + RS_CHUNK + RS_CHUNK / 64u + 8u;
    rs->table = malloc((size_t)(RS_PHASES + 1u) * rs->taps * sizeof(float));
    rs->work = calloc((size_t)channels * rs->cap, sizeof(float));
    if (!rs->table || !rs->work) {
        bm_resampler_destroy(rs);
        return NULL;
    }
    build_table(rs->table, rs->taps);
    /* calloc's pages are not there until written: write them now, not on
     * the realtime thread */
    volatile float *w = rs->work;
    for (size_t i = 0; i < (size_t)channels * rs->cap; i += 256) w[i] = 0.0f;
    return rs;
}

void bm_resampler_destroy(bm_resampler *rs)
{
    if (!rs) return;
    free(rs->table);
    free(rs->work);
    free(rs);
}

void bm_resampler_reset(bm_resampler *rs)
{
    rs->frac = 0;
    for (uint32_t c = 0; c < rs->channels; c++)
        memset(rs->work + (size_t)c * rs->cap, 0, rs->taps * sizeof(float));
}

uint32_t bm_resampler_latency(bm_resampler *rs)
{
    return rs->taps / 2u;
}

double bm_resampler_phase(const bm_resampler *rs)
{
    return (double)rs->frac * (1.0 / (double)RS_FRAC_ONE);
}

static uint64_t ratio_to_inc(double ratio)
{
    if (!(ratio > BM_RESAMPLE_MIN_RATIO)) ratio = BM_RESAMPLE_MIN_RATIO;   /* also NaN */
    if (ratio > BM_RESAMPLE_MAX_RATIO) ratio = BM_RESAMPLE_MAX_RATIO;
    return (uint64_t)llrint(ratio * (double)RS_FRAC_ONE);
}

uint32_t bm_resampler_needed(const bm_resampler *rs, double ratio, uint32_t out_frames)
{
    const uint64_t inc = ratio_to_inc(ratio);
    uint64_t frac = rs->frac;
    uint64_t total = 0;
    while (out_frames) {
        const uint32_t n = out_frames < RS_CHUNK ? out_frames : RS_CHUNK;
        frac += (uint64_t)n * inc;
        total += frac >> RS_FRAC_BITS;
        frac &= RS_FRAC_MASK;
        out_frames -= n;
    }
    return total > UINT32_MAX ? UINT32_MAX : (uint32_t)total;
}

/*
 * Sum of x[k] * h[k].  Eight separate partial sums: the compiler can turn
 * that into SIMD without reordering any floating-point operation, so the
 * result is the same with or without SIMD.  n is a multiple of 8.
 */
static inline float dot(const float *x, const float *h, uint32_t n)
{
    float a[8] = { 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f };
    for (uint32_t k = 0; k < n; k += 8)
        for (uint32_t j = 0; j < 8; j++) a[j] += x[k + j] * h[k + j];
    return ((a[0] + a[4]) + (a[2] + a[6])) + ((a[1] + a[5]) + (a[3] + a[7]));
}

uint32_t bm_resampler_process(bm_resampler *rs, double ratio,
                              const bm_sample_t *in, uint32_t in_frames,
                              bm_sample_t *const *out, uint32_t out_frames)
{
    const uint64_t inc = ratio_to_inc(ratio);
    const uint32_t taps = rs->taps;
    const uint32_t nch = rs->channels;
    uint32_t done = 0, consumed = 0;

    while (done < out_frames) {
        const uint32_t n = out_frames - done < RS_CHUNK ? out_frames - done : RS_CHUNK;
        const uint32_t need = (uint32_t)((rs->frac + (uint64_t)n * inc) >> RS_FRAC_BITS);
        const uint32_t left = in_frames - consumed;
        const uint32_t have = need < left ? need : left;

        /* new input behind the history, one channel after the other */
        for (uint32_t c = 0; c < nch; c++) {
            float *w = rs->work + (size_t)c * rs->cap + taps;
            const bm_sample_t *src = in + (size_t)consumed * nch + c;
            for (uint32_t i = 0; i < have; i++) w[i] = src[(size_t)i * nch];
        }

        /* Each output frame first moves the read position on by `inc`,
         * taking in the frames it passes, then interpolates at the new
         * position: the window is the newest `taps` frames taken in. */
        uint32_t rd = 0;    /* window start: frames consumed in this pass */
        uint32_t i = 0;
        uint64_t frac = rs->frac;
        for (; i < n; i++) {
            frac += inc;
            rd += (uint32_t)(frac >> RS_FRAC_BITS);
            frac &= RS_FRAC_MASK;
            if (rd > have) break;

            const uint32_t row = (uint32_t)(frac >> RS_MU_BITS);
            const float mu = (float)(frac & RS_MU_MASK) * (1.0f / (float)((uint64_t)1 << RS_MU_BITS));
            const float *t0 = rs->table + (size_t)row * taps;
            const float *t1 = t0 + taps;
            float h[BM_RESAMPLE_MAX_TAPS];
            for (uint32_t k = 0; k < taps; k++) h[k] = t0[k] + mu * (t1[k] - t0[k]);

            for (uint32_t c = 0; c < nch; c++)
                out[c][done + i] = dot(rs->work + (size_t)c * rs->cap + rd, h, taps);
        }

        if (i < n) {
            /* The input ran out.  Keep what arrived as history, start the
             * position afresh, silence for the rest. */
            for (uint32_t c = 0; c < nch; c++) {
                float *w = rs->work + (size_t)c * rs->cap;
                memmove(w, w + have, taps * sizeof(float));
                memset(out[c] + done + i, 0, (size_t)(out_frames - done - i) * sizeof(bm_sample_t));
            }
            rs->frac = 0;
            return in_frames;
        }

        /* rd == need: the newest `taps` frames become the history */
        for (uint32_t c = 0; c < nch; c++) {
            float *w = rs->work + (size_t)c * rs->cap;
            memmove(w, w + need, taps * sizeof(float));
        }
        rs->frac = frac;
        consumed += need;
        done += n;
    }
    return consumed;
}
