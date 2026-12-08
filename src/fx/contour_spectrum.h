/* Private Contour analyzer. A Hann window of actual stereo samples, with L/R
 * packed into a complex FFT for each tap. Work is sliced across callbacks;
 * an unwatched insert neither captures audio nor runs the FFT. */
#ifndef BM_CONTOUR_SPECTRUM_H
#define BM_CONTOUR_SPECTRUM_H
#include "fx_private.h"

enum { FFT_N = 4096 };
typedef struct { float re, im; } eq_complex;
typedef struct {
    eq_complex data[2][FFT_N], twiddle[FFT_N/2];
    float window[FFT_N];
    uint16_t reverse[FFT_N], first[BM_SPECTRUM_BINS], last[BM_SPECTRUM_BINS];
    unsigned pos, half, butterfly, bin;
    bm_spectrum building, latest;
} eq_analyzer;

static void analyzer_reset(eq_analyzer *a)
{
    a->pos = a->half = a->butterfly = a->bin = 0;
    a->latest.ready = false;
}

static void analyzer_prepare(eq_analyzer *a, float rate)
{
    for (unsigned i = 0; i < FFT_N; i++) {
        double w = 6.283185307179586 * i / FFT_N;
        a->window[i] = (float)(0.5 - 0.5 * cos(w));
        if (i < FFT_N/2) a->twiddle[i] = (eq_complex){ (float)cos(w), (float)-sin(w) };
        a->reverse[i] = (uint16_t)((a->reverse[i/2] >> 1) | ((i & 1u) * FFT_N/2));
    }
    for (unsigned i = 0; i < BM_SPECTRUM_BINS; i++) {
        double center = 20.0 * pow(1000.0, (double)i / (BM_SPECTRUM_BINS-1)) * FFT_N / rate;
        double edge = pow(1000.0, 0.5 / (BM_SPECTRUM_BINS-1));
        unsigned lo = (unsigned)ceil(center / edge), hi = (unsigned)floor(center * edge);
        if (hi < lo) lo = hi = (unsigned)round(center);
        a->first[i] = (uint16_t)fmax(1, lo);
        a->last[i] = (uint16_t)fmin(FFT_N/2 - 1, fmax(1, hi));
    }
}

static void analyzer_sample(eq_analyzer *a, float l, float r, float yl, float yr)
{
    if (a->pos < FFT_N) {
        unsigned i = a->pos++, dest = a->reverse[i];
        float w = a->window[i];
        a->data[0][dest] = (eq_complex){l*w, r*w};
        a->data[1][dest] = (eq_complex){yl*w, yr*w};
        if (a->pos == FFT_N) a->half = 1;
        return;
    }
    if (a->half < FFT_N) {
        /* Fixed budget, even on a single-frame host callback. */
        for (unsigned step = 0; step < 16; step++) {
            unsigned h = a->half, j = a->butterfly++, k = j & (h-1), i = 2*(j-k) + k;
            eq_complex w = a->twiddle[k * (FFT_N/2 / h)];
            for (unsigned t = 0; t < 2; t++) {
                eq_complex x = a->data[t][i], y = a->data[t][i+h];
                float re = y.re*w.re - y.im*w.im, im = y.re*w.im + y.im*w.re;
                a->data[t][i] = (eq_complex){x.re+re, x.im+im};
                a->data[t][i+h] = (eq_complex){x.re-re, x.im-im};
            }
            if (a->butterfly == FFT_N/2) { a->butterfly = 0; a->half *= 2; }
        }
        return;
    }
    unsigned b = a->bin++;
    for (unsigned t = 0; t < 2; t++) {
        float peak = 0;
        for (unsigned k = a->first[b]; k <= a->last[b]; k++) {
            eq_complex x = a->data[t][k], y = a->data[t][FFT_N-k];
            float power = x.re*x.re + x.im*x.im + y.re*y.re + y.im*y.im;
            if (power > peak) peak = power;
        }
        /* Stereo mean power (not L+R), Hann coherent-gain corrected. */
        float level = peak > 0 ? 96 + 10 * log10f(peak * (4.0f/(FFT_N*FFT_N))) : 0;
        a->building.level[t][b] = (uint8_t)fminf(180, fmaxf(0, level + 0.5f));
    }
    if (a->bin == BM_SPECTRUM_BINS) {
        a->latest = a->building;
        a->latest.ready = true;
        a->pos = a->bin = 0;
    }
}
#endif
