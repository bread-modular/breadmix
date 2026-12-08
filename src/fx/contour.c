/* Contour EQ: independent stereo TPT state-variable sections in series.
 * Each output is a weighted sum of dry, band-pass and low-pass. Glide the
 * integrator coefficients and output weights together, including to/from dry. */
#include "contour_spectrum.h"

enum { EMPTY, BELL, LOW_SHELF, HIGH_SHELF, HP, LP, BP, NOTCH };
enum { TYPE, ENABLED, HZ, GAIN, Q, CURVE, STRIDE, BANDS = 5, LISTEN = STRIDE * BANDS };
enum { FOCUS_STAGE = BANDS, SECTIONS };
#define BAND(i) \
    {"b" #i "_type", "Band " #i " type", "", "enum", "Empty,Bell,Low shelf,High shelf,High pass,Low pass,Band pass,Notch", 0,7,0,1}, \
    {"b" #i "_on", "Band " #i " enabled", "", "bool", "", 0,1,1,1}, \
    {"b" #i "_freq", "Band " #i " frequency", "Hz", "log", "", 20,20000,1000,0}, \
    {"b" #i "_gain", "Band " #i " gain", "dB", "lin", "", -30,30,0,0.1f}, \
    {"b" #i "_q", "Band " #i " Q", "Q", "log", "", 0.25f,12,1,0}, \
    {"b" #i "_curve", "Band " #i " bell curve", "", "enum", "Classic,Broad,Tight", 0,2,0,1}
static const bm_fx_param_desc params[] = {
    BAND(1), BAND(2), BAND(3), BAND(4), BAND(5),
    {"listen", "Listen", "", "enum", "Full EQ,Solo 1,Solo 2,Solo 3,Solo 4,Solo 5,Focus 1,Focus 2,Focus 3,Focus 4,Focus 5", 0,10,0,1}
};
typedef struct {
    fx_ramp coef[6];  /* SVF a1,a2,a3, then dry, band and low weights */
    fx_svf_state state[2];
    bool dry;
} eq_band;
typedef struct {
    fx_base base;
    eq_band section[SECTIONS];
    eq_analyzer analyzer;
} contour;

static void aim(eq_band *b, const fx_base *base, const float *p, int type, float q, bool snap)
{
    float a = powf(10, p[GAIN]/40), k = 1/q;
    float g = tanf(3.14159265f * fminf(p[HZ]/base->fs, 0.45f));
    float dry = 1, band = 0, low = 0;
    switch (type) {
    case BELL:
        k /= a * (p[CURVE] == 1 ? 0.5f : p[CURVE] == 2 ? 2 : 1);
        band = k*(a*a-1); break;
    case LOW_SHELF: g /= sqrtf(a); band = k*(a-1); low = a*a-1; break;
    case HIGH_SHELF: g *= sqrtf(a); dry = a*a; band = k*(a-dry); low = 1-dry; break;
    case HP: band = -k; low = -1; break;
    case LP: dry = 0; low = 1; break;
    case BP: dry = 0; band = k; break;
    case NOTCH: band = -k; break;
    default: break;
    }
    float a1 = 1/(1+g*(g+k)), v[] = {a1,g*a1,g*g*a1,dry,band,low};
    for (int j = 0; j < 6; j++) fx_ramp_aim(&b->coef[j], v[j], base->ramp_ticks, snap);
}

static void tick(fx_base *base, uint32_t changed, bool snap)
{
    contour *eq = (contour *)base;
    int listen = fx_index(base->param[LISTEN]), target = (listen+BANDS-1)%BANDS;
    const float *p = &base->param[target*STRIDE];
    if (!p[TYPE] || !p[ENABLED]) listen = 0;
    if (changed || snap) {
        /* Focus adds a band-pass after the soloed EQ band; it doesn't replace it. */
        bool focus = listen > BANDS;
        aim(&eq->section[FOCUS_STAGE], base, p, focus ? BP : EMPTY, fmaxf(3, p[Q]), snap);
        for (int i = 0; i < BANDS; i++) {
            p = &base->param[i*STRIDE];
            int type = p[ENABLED] && (!listen || i == target) ? fx_index(p[TYPE]) : EMPTY;
            aim(&eq->section[i], base, p, type, p[Q], snap);
        }
    }
    for (int i = 0; i < SECTIONS; i++) {
        eq_band *b = &eq->section[i];
        bool dry = true;
        for (int j = 0; j < 6; j++) {
            fx_ramp *r = &b->coef[j];
            fx_ramp_tick(r);
            if (j >= 3 && (r->cur != (j == 3) || r->next != (j == 3))) dry = false;
        }
        if (dry && !b->dry) memset(b->state, 0, sizeof b->state);
        b->dry = dry;
        if (!dry) for (int c = 0; c < 2; c++) fx_svf_flush(&b->state[c]);
    }
}

static void run(fx_base *base, float *const *io, uint32_t ch, uint32_t n, uint32_t at)
{
    contour *eq = (contour *)base;
    float pre[2][FX_TICK];
    if (base->meter) for (unsigned c = 0; c < ch; c++) memcpy(pre[c], io[c], n*sizeof(float));
    for (int j = 0; j < SECTIONS; j++) {
        eq_band *b = &eq->section[j];
        if (b->dry) continue;
        float start[6], step[6];
        for (int k = 0; k < 6; k++) { start[k] = b->coef[k].cur; step[k] = fx_ramp_d(&b->coef[k]); }
        for (unsigned i = 0; i < n; i++) {
            float v[6];
            for (int k = 0; k < 6; k++) v[k] = start[k] + (at+i+1)*step[k];
            for (unsigned c = 0; c < ch; c++) {
                fx_svf_state *s = &b->state[c];
                float x = io[c][i], v3 = x-s->ic2;
                float bp = v[0]*s->ic1 + v[1]*v3, lp = s->ic2 + v[1]*s->ic1 + v[2]*v3;
                s->ic1 = 2*bp-s->ic1; s->ic2 = 2*lp-s->ic2;
                io[c][i] = v[3]*x + v[4]*bp + v[5]*lp;
            }
        }
    }
    if (base->meter) {
        for (unsigned i = 0; i < n; i++)
            analyzer_sample(&eq->analyzer, pre[0][i], pre[ch-1][i], io[0][i], io[ch-1][i]);
        base->meter->spectrum = eq->analyzer.latest;
    } else if (eq->analyzer.pos || eq->analyzer.latest.ready) analyzer_reset(&eq->analyzer);
}

static int prepare(fx_base *b) { analyzer_prepare(&((contour *)b)->analyzer, b->fs); return BM_OK; }
static void clear(fx_base *b)
{
    contour *eq = (contour *)b;
    memset(eq->section, 0, sizeof eq->section);
    analyzer_reset(&eq->analyzer);
}
static const fx_ops ops = { tick, run, clear, prepare, NULL };
static const bm_processor_vtbl vt = FX_VTBL_METERED("contour");
static bm_processor *contour_create(const bm_fx_module *module)
{
    fx_base *b = fx_new(sizeof(contour), &module->desc, &ops, module->vt);
    return b ? &b->proc : NULL;
}

const bm_fx_module bm_fx_contour_module = {
    .desc = { "contour", "Contour EQ", LISTEN+1, params },
    .vt = &vt,
    .create = contour_create,
};
