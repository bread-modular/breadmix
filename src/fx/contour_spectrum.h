/* Watched Contour analyzer. Pre and post each pack the two real channels into
 * one complex FFT. Consecutive Hann windows overlap by 75%; windowing, FFT
 * butterflies and band reduction are spread across input frames. No holes in
 * the capture and no allocation, locking or whole FFT in an audio callback. */
#ifndef BM_CONTOUR_SPECTRUM_H
#define BM_CONTOUR_SPECTRUM_H
#include "fx_private.h"

enum { FFT_N = 8192, HOP = FFT_N/4, COPY = 16, BUTTERFLIES = 64 };
_Static_assert(FFT_N/COPY + 13*(FFT_N/2)/BUTTERFLIES + BM_SPECTRUM_BINS <= HOP,
               "analysis must finish before the next window");
typedef struct { float re, im; } eq_complex;
typedef struct {
    eq_complex ring[2][FFT_N], data[2][FFT_N], twiddle[FFT_N/2];
    float window[FFT_N], mix[BM_SPECTRUM_BINS], previous[2][BM_SPECTRUM_BINS];
    uint16_t reverse[FFT_N], first[BM_SPECTRUM_BINS], last[BM_SPECTRUM_BINS];
    unsigned pos, write, until, start, copy, half, butterfly, bin;
    bm_spectrum building, latest;
} eq_analyzer;

static void analyzer_reset(eq_analyzer *a)
{
    a->pos = a->write = 0;
    a->until = FFT_N;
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
    double edge = pow(1000.0, 0.5 / (BM_SPECTRUM_BINS-1));
    for (unsigned i = 0; i < BM_SPECTRUM_BINS; i++) {
        double c = 20.0 * pow(1000.0, (double)i / (BM_SPECTRUM_BINS-1)) * FFT_N / rate;
        unsigned lo = (unsigned)ceil(c / edge), hi = (unsigned)floor(c * edge);
        a->mix[i] = -1;
        if (c < FFT_N/2-1 && c*(edge-1/edge) < 1) {
            /* Sub-bin positions at the bass end: interpolate measured power,
             * rather than repeating one rounded bin across several columns. */
            c = fmax(c,1); lo = (unsigned)c; hi = lo+1; a->mix[i] = (float)(c-lo);
        }
        a->first[i] = (uint16_t)fmin(FFT_N/2,fmax(1,lo));
        a->last[i] = (uint16_t)fmin(FFT_N/2-1,fmax(1,hi));
    }
    analyzer_reset(a);
}

static float bin_power(const eq_complex *data, unsigned k)
{
    eq_complex x = data[k], y = data[FFT_N-k];
    return x.re*x.re + x.im*x.im + y.re*y.re + y.im*y.im;
}

static void analyzer_sample(eq_analyzer *a, float l, float r, float yl, float yr)
{
    a->ring[0][a->write] = (eq_complex){l,r};
    a->ring[1][a->write] = (eq_complex){yl,yr};
    a->write = (a->write+1) & (FFT_N-1);
    if (a->pos < FFT_N) ++a->pos;
    if (--a->until == 0) {
        a->until = HOP; a->start = a->write; a->copy = a->butterfly = a->bin = 0; a->half = 1;
    }
    if (a->pos < FFT_N) return;
    if (a->copy < FFT_N) {
        /* Oldest samples first, faster than the capture cursor replaces them. */
        for (unsigned j = 0; j < COPY; j++) {
            unsigned i = a->copy++, dest = a->reverse[i], src = (a->start+i) & (FFT_N-1);
            for (unsigned t = 0; t < 2; t++) {
                eq_complex x = a->ring[t][src]; float w = a->window[i];
                a->data[t][dest] = (eq_complex){x.re*w,x.im*w};
            }
        }
        return;
    }
    if (a->half < FFT_N) {
        for (unsigned step = 0; step < BUTTERFLIES; step++) {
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
    if (a->bin == BM_SPECTRUM_BINS) return;
    unsigned b = a->bin++, lo = a->first[b], hi = a->last[b];
    for (unsigned t = 0; t < 2; t++) {
        float power = 0;
        if (a->mix[b] >= 0) power = (1-a->mix[b])*bin_power(a->data[t],lo) + a->mix[b]*bin_power(a->data[t],hi);
        else for (unsigned k = lo; k <= hi; k++) power = fmaxf(power,bin_power(a->data[t],k));
        float avg = a->latest.ready ? .65f*power + .35f*a->previous[t][b] : power;
        a->previous[t][b] = power;
        float level = avg > 0 ? 96 + 10 * log10f(avg * (4.0f/(FFT_N*FFT_N))) : 0;
        a->building.level[t][b] = (uint8_t)fminf(180, fmaxf(0, level + 0.5f));
    }
    if (a->bin == BM_SPECTRUM_BINS) { a->latest = a->building; a->latest.ready = true; }
}
#endif
