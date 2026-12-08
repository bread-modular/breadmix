/*
 * compressor.c - "compressor": a standard compressor with a dry / wet mix
 * (bm_fx.h).
 *
 *   out = in x (1 - mix) + in x gain x make-up x mix
 *
 * Fully wet by default, an ordinary insert compressor; turning the mix down
 * blends the untouched input back in for parallel compression.  The two
 * are sample aligned: the compressor has no delay.  It descends from the
 * firmware's parallel bus (ms_dsp.c), whose sends became the mix.
 *
 * Gain computer: threshold, ratio, a soft knee of adjustable width (a
 * quadratic bend across it, hard at 0 dB), 60 dB range; a peak detector
 * on the louder channel (stereo linked), attack and release smoothing the
 * gain reduction in dB.  Threshold, ratio, knee, make-up and mix move on
 * ramps; attack and release take effect at the next tick (they change how
 * fast the gain moves, not the gain).
 */
#include "fx_private.h"

enum { P_THR, P_RATIO, P_KNEE, P_ATTACK, P_RELEASE, P_MAKEUP, P_MIX, P_COUNT };

static const bm_fx_param_desc compressor_params[P_COUNT] = {
    { "threshold", "Threshold", "dB", "lin", "", -60,  0,    -18, 0.1f },
    { "ratio",     "Ratio",     ":1", "log", "", 1,    20,   4,   0 },
    { "knee",      "Knee",      "dB", "lin", "", 0,    24,   6,   0.5f },
    { "attack",    "Attack",    "ms", "log", "", 0.1f, 200,  10,  0 },
    { "release",   "Release",   "ms", "log", "", 5,    2000, 100, 0 },
    { "makeup",    "Make-up",   "dB", "lin", "", 0,    36,   0,   0.1f },
    { "mix",       "Mix",       "%",  "lin", "", 0,    100,  100, 1 },
};

#define RANGE_DB  60.0f

typedef struct compressor {
    fx_base b;
    fx_ramp thr, slope;   /* slope = 1 - 1 / ratio */
    fx_ramp half_knee;    /* dB */
    fx_ramp dry, wet;     /* dry = 1 - mix; wet = mix x make-up */
    float   att, rel;
    float   gr;           /* gain reduction, dB */
    bool    run;          /* the compressor runs this tick (there is a wet signal) */
} compressor;

static void compressor_tick(fx_base *b, uint32_t changed, bool snap)
{
    compressor *x = (compressor *)b;
    const float *p = b->param;
    const uint32_t t = b->ramp_ticks;
    if (snap || changed) {
        const float mix = p[P_MIX] / 100.0f;
        fx_ramp_aim(&x->thr, p[P_THR], t, snap);
        fx_ramp_aim(&x->slope, 1.0f - 1.0f / p[P_RATIO], t, snap);
        fx_ramp_aim(&x->half_knee, 0.5f * p[P_KNEE], t, snap);
        fx_ramp_aim(&x->dry, 1.0f - mix, t, snap);
        fx_ramp_aim(&x->wet, mix * fx_db_to_lin(p[P_MAKEUP]), t, snap);
    }
    if (snap || (changed & ((1u << P_ATTACK) | (1u << P_RELEASE)))) {
        x->att = fx_time_coef(b->fs, p[P_ATTACK] * 0.001f);
        x->rel = fx_time_coef(b->fs, p[P_RELEASE] * 0.001f);
    }
    fx_ramp_tick(&x->thr);
    fx_ramp_tick(&x->slope);
    fx_ramp_tick(&x->half_knee);
    fx_ramp_tick(&x->dry);
    fx_ramp_tick(&x->wet);
    x->run = x->wet.cur > 0.0f || x->wet.next > 0.0f;
    if (!x->run) x->gr = 0.0f;
}

/* Wanted gain reduction (dB) for a level `over` dB above the threshold:
 * none below the knee, slope x over above it, a quadratic across it. */
static inline float compressor_want(float over, float slope, float hk)
{
    if (over <= -hk) return 0.0f;
    if (over >= hk) return slope * over;
    const float q = over + hk;         /* here hk > 0 */
    return slope * q * q * (0.25f / hk);
}

static void compressor_run(fx_base *b, float *const *io, uint32_t ch, uint32_t n, uint32_t at)
{
    compressor *x = (compressor *)b;
    const float d0 = x->dry.cur, dd = fx_ramp_d(&x->dry);
    bm_dynamics_meter *m = b->meter;
    if (!x->run) {
        if (m)
            for (uint32_t c = 0; c < fx_det_ch(b, ch); c++)
                m->detector = fx_peak(fx_det(b, io, c), n, m->detector);
        if (d0 == 1.0f && dd == 0.0f) return;
        for (uint32_t i = 0; i < n; i++) {
            const float g = d0 + dd * (float)(at + i + 1);
            for (uint32_t c = 0; c < ch; c++) io[c][i] *= g;
        }
        return;
    }
    const float w0 = x->wet.cur, wd = fx_ramp_d(&x->wet);
    const float t0 = x->thr.cur, td = fx_ramp_d(&x->thr);
    const float s0 = x->slope.cur, sd = fx_ramp_d(&x->slope);
    const float k0 = x->half_knee.cur, kd = fx_ramp_d(&x->half_knee);
    const float att = x->att, rel = x->rel;
    float gr = x->gr;
    const uint32_t dch = fx_det_ch(b, ch);
    const float *det[FX_MAX_CH];
    for (uint32_t c = 0; c < dch; c++) det[c] = fx_det(b, io, c);
    for (uint32_t i = 0; i < n; i++) {
        const float k = (float)(at + i + 1);
        float pk = 0.0f;
        for (uint32_t c = 0; c < dch; c++) {
            float a = fabsf(det[c][i]);
            if (a > pk) pk = a;
        }
        const float lvl = FX_DB_PER_LOG2 * fx_log2(pk + 1e-10f);
        float want = compressor_want(lvl - (t0 + td * k), s0 + sd * k, k0 + kd * k);
        if (want > RANGE_DB) want = RANGE_DB;
        gr += (want > gr ? att : rel) * (want - gr);
        if (gr < 1e-9f) gr = 0.0f;
        const float gain = fx_exp2(-FX_LOG2_PER_DB * gr);
        const float wet = w0 + wd * k;
        const float g = (d0 + dd * k) + wet * gain;
        if (m) {
            if (pk > m->detector) m->detector = pk;
            if (wet > 0.0f && gain < m->min_gain) m->min_gain = gain;
        }
        for (uint32_t c = 0; c < ch; c++) io[c][i] *= g;
    }
    x->gr = gr;
}

static void compressor_clear(fx_base *b)
{
    ((compressor *)b)->gr = 0.0f;
}

static const fx_ops compressor_ops = { compressor_tick, compressor_run, compressor_clear, NULL, NULL };
static const bm_processor_vtbl compressor_vt = FX_VTBL_KEYED_METERED("compressor");

static bm_processor *compressor_create(const bm_fx_module *module)
{
    compressor *x = (compressor *)fx_new(sizeof(compressor), &module->desc, &compressor_ops, module->vt);
    return x ? &x->b.proc : NULL;
}

const bm_fx_module bm_fx_compressor_module = {
    .desc = { "compressor", "Compressor", P_COUNT, compressor_params },
    .vt = &compressor_vt,
    .create = compressor_create,
};
