/*
 * filter.c - "filter": a low cut and a high cut (bm_fx.h).
 *
 * Each cut is up to four state-variable sections in series: 12 dB/oct is
 * one, 24 two, 48 four, at the Butterworth Qs; the resonance scales the Q of
 * the sharpest section, so 0.71 is a plain Butterworth at every slope.
 *
 * Nothing switches abruptly.  The frequency and each section's Q move on
 * ramps in octaves, the filter computed again at every tick of the move and
 * its coefficients interpolated sample by sample in between; a section that
 * comes or goes (the slope, the switch) fades between passing the signal
 * and filtering it.  A section that has faded
 * out stops and forgets its state.
 */
#include "fx_private.h"

enum {
    P_LC_ON, P_LC_FREQ, P_LC_Q, P_LC_SLOPE,
    P_HC_ON, P_HC_FREQ, P_HC_Q, P_HC_SLOPE,
    P_COUNT
};

#define SLOPES "12 dB/oct,24 dB/oct,48 dB/oct"

static const bm_fx_param_desc filter_params[P_COUNT] = {
    { "lc_on",    "Low cut",             "",   "bool", "",     0,     1,       1,       1 },
    { "lc_freq",  "Low cut frequency",   "Hz", "log",  "",     10,    20000,   30,      0 },
    { "lc_q",     "Low cut resonance",   "Q",  "log",  "",     0.5f,  6,       0.7071f, 0 },
    { "lc_slope", "Low cut slope",       "",   "enum", SLOPES, 0,     2,       0,       1 },
    { "hc_on",    "High cut",            "",   "bool", "",     0,     1,       0,       1 },
    { "hc_freq",  "High cut frequency",  "Hz", "log",  "",     10,    20000,   16000,   0 },
    { "hc_q",     "High cut resonance",  "Q",  "log",  "",     0.5f,  6,       0.7071f, 0 },
    { "hc_slope", "High cut slope",      "",   "enum", SLOPES, 0,     2,       0,       1 },
};

#define CUT_MAX 4

typedef struct cut {
    bool         lp;                      /* high cut (low pass) */
    fx_ramp      f;                       /* log2 of the frequency */
    fx_ramp      q[CUT_MAX];              /* log2 of each section's Q */
    fx_ramp      mix[CUT_MAX];            /* 0 passes the signal, 1 filters it */
    fx_svf       c0[CUT_MAX], c[CUT_MAX]; /* at the start and the end of the tick */
    bool         glide;                   /* c0 != c */
    fx_svf_state s[FX_MAX_CH][CUT_MAX];
    uint32_t     run;                     /* sections that run this tick */
} cut;

typedef struct filter {
    fx_base b;
    cut     cut[2];                       /* low cut, high cut */
} filter;

/* Butterworth section Qs, the sharpest last. */
static const float q12[] = { 0.70710678f };
static const float q24[] = { 0.54119610f, 1.30656296f };
static const float q48[] = { 0.50979558f, 0.60134489f, 0.89997622f, 2.56291545f };

static void cut_tick(cut *k, const fx_base *b, const float *p, bool set, bool snap)
{
    bool coefs = snap;
    memcpy(k->c0, k->c, sizeof k->c);

    if (set) {
        const bool on = fx_on(p[0]);
        const int slope = fx_index(p[3]);
        const uint32_t ns = slope >= 2 ? 4 : slope == 1 ? 2 : 1;
        const float *bq = slope >= 2 ? q48 : slope == 1 ? q24 : q12;
        for (uint32_t i = 0; i < CUT_MAX; i++) {
            const bool live = k->mix[i].cur > 0.0f || k->mix[i].next > 0.0f;
            /* A section beyond the slope keeps its Q while it fades out; one
             * that is silent takes its new Q at once. */
            float q = i < ns ? log2f(bq[i] * (i == ns - 1 ? p[2] * FX_SQRT2 : 1.0f))
                    : live && !snap ? k->q[i].target : log2f(q48[i]);
            if (!live && !snap && k->q[i].next != q) {
                fx_ramp_snap(&k->q[i], q);
                coefs = true;
            }
            fx_ramp_aim(&k->q[i], q, b->ramp_ticks, snap);
            fx_ramp_aim(&k->mix[i], on && i < ns ? 1.0f : 0.0f, b->ramp_ticks, snap);
        }
        fx_ramp_aim(&k->f, log2f(p[1]), b->ramp_ticks, snap);
    }
    for (uint32_t i = 0; i < CUT_MAX; i++) {
        fx_ramp_tick(&k->q[i]);
        fx_ramp_tick(&k->mix[i]);
        coefs |= fx_ramp_moving(&k->q[i]);
    }
    fx_ramp_tick(&k->f);
    coefs |= fx_ramp_moving(&k->f);
    if (coefs) {
        const float f = exp2f(k->f.next);
        for (uint32_t i = 0; i < CUT_MAX; i++) fx_svf_set(&k->c[i], b->fs, f, exp2f(k->q[i].next));
        if (snap) memcpy(k->c0, k->c, sizeof k->c);
    }
    k->glide = coefs && !snap;

    k->run = 0;
    for (uint32_t i = 0; i < CUT_MAX; i++) {
        bool live = k->mix[i].cur > 0.0f || k->mix[i].next > 0.0f;
        for (uint32_t c = 0; c < FX_MAX_CH; c++) {
            if (live) fx_svf_flush(&k->s[c][i]);
            else k->s[c][i] = (fx_svf_state){ 0.0f, 0.0f };
        }
        if (live) k->run = i + 1;
    }
}

static void filter_tick(fx_base *b, uint32_t changed, bool snap)
{
    filter *f = (filter *)b;
    cut_tick(&f->cut[0], b, &b->param[P_LC_ON], snap || (changed & 0x0Fu), snap);
    cut_tick(&f->cut[1], b, &b->param[P_HC_ON], snap || (changed & 0xF0u), snap);
}

/* One section over n samples in place, frames at + 1 .. at + n of the tick:
 * coefficients from c0 to c1, the mix on its ramp. */
static void section(const fx_svf *c0, const fx_svf *c1, bool glide, fx_svf_state *s, bool lp,
                    const fx_ramp *mix, float *x, uint32_t n, uint32_t at)
{
    float ic1 = s->ic1, ic2 = s->ic2;
    if (!glide && mix->cur == 1.0f && mix->next == 1.0f) {
        const fx_svf *c = c1;
        const float k = c->k;
        if (lp) {
            for (uint32_t i = 0; i < n; i++) {
                FX_SVF_TICK(c, x[i])
                (void)v1;
                x[i] = v2;
            }
        } else {
            for (uint32_t i = 0; i < n; i++) {
                float in = x[i];
                FX_SVF_TICK(c, in)
                x[i] = in - k * v1 - v2;
            }
        }
    } else {
        const float m0 = mix->cur, d = fx_ramp_d(mix);
        const float d1 = c1->a1 - c0->a1, d2 = c1->a2 - c0->a2, d3 = c1->a3 - c0->a3, dk = c1->k - c0->k;
        for (uint32_t i = 0; i < n; i++) {
            const float t = (float)(at + i + 1) * (1.0f / (float)FX_TICK);
            const fx_svf cc = { c0->a1 + d1 * t, c0->a2 + d2 * t, c0->a3 + d3 * t, c0->k + dk * t };
            const fx_svf *c = &cc;
            float in = x[i];
            FX_SVF_TICK(c, in)
            float y = lp ? v2 : in - cc.k * v1 - v2;
            float m = m0 + d * (float)(at + i + 1);
            x[i] = in + m * (y - in);
        }
    }
    s->ic1 = ic1;
    s->ic2 = ic2;
}

static void filter_run(fx_base *b, float *const *io, uint32_t ch, uint32_t n, uint32_t at)
{
    filter *f = (filter *)b;
    for (uint32_t c = 0; c < ch; c++) {
        for (int j = 0; j < 2; j++) {
            cut *k = &f->cut[j];
            for (uint32_t i = 0; i < k->run; i++) {
                if (k->mix[i].cur == 0.0f && k->mix[i].next == 0.0f) continue;
                section(&k->c0[i], &k->c[i], k->glide, &k->s[c][i], k->lp, &k->mix[i], io[c], n, at);
            }
        }
    }
}

static void filter_clear(fx_base *b)
{
    filter *f = (filter *)b;
    for (int j = 0; j < 2; j++) memset(f->cut[j].s, 0, sizeof f->cut[j].s);
}

static const fx_ops filter_ops = { filter_tick, filter_run, filter_clear, NULL, NULL };
static const bm_processor_vtbl filter_vt = FX_VTBL_METERED("filter");

static bm_processor *filter_create(const bm_fx_module *module)
{
    filter *f = (filter *)fx_new(sizeof(filter), &module->desc, &filter_ops, module->vt);
    if (!f) return NULL;
    f->cut[1].lp = true;
    return &f->b.proc;
}

const bm_fx_module bm_fx_filter_module = {
    .desc = { "filter", "Filter", P_COUNT, filter_params },
    .vt = &filter_vt,
    .create = filter_create,
};
