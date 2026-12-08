/*
 * multiband.c - "multiband": three-band dynamics (bm_fx.h).
 *
 *   in -> LR4 split at the low / mid frequency -> low  -> all pass at the
 *         |                                              mid / high split
 *         +-> LR4 split at the mid / high frequency -> mid
 *                                                    -> high
 *   each band x its own compressor's gain x band gain x output -> sum
 *
 * The Linkwitz-Riley splits (two Butterworth sections each way) are made of
 * state-variable filters, and the low band gets the all pass of the upper
 * split, so with no compression the three bands add up to an all pass of
 * the input: a flat magnitude.  Each band is keyed by itself or the matching band of the external track. Its
 * compressor reads that band only (both channels: the louder, or the mean
 * square in RMS mode), so a loud bass does not duck the highs.
 *
 * The compressor: gain computer in dB (threshold, ratio, 6 dB soft knee or
 * none, 60 dB range), attack and release on the gain reduction, amount
 * scales the reduction.  Splits, thresholds, ratios, gains, a band switched
 * on or off and the band solo move on ramps.
 */
#include "fx_private.h"

enum {
    P_SPLIT_LO, P_SPLIT_HI, P_DETECTOR, P_KNEE, P_AMOUNT, P_OUTPUT, P_SOLO,
    P_LO_ON, P_LO_THR, P_LO_RATIO, P_LO_ATTACK, P_LO_RELEASE, P_LO_GAIN,
    P_MID_ON, P_MID_THR, P_MID_RATIO, P_MID_ATTACK, P_MID_RELEASE, P_MID_GAIN,
    P_HI_ON, P_HI_THR, P_HI_RATIO, P_HI_ATTACK, P_HI_RELEASE, P_HI_GAIN,
    P_SC_GAIN, P_COUNT
};
#define BAND_PARAMS (P_MID_ON - P_LO_ON)
enum { B_ON, B_THR, B_RATIO, B_ATTACK, B_RELEASE, B_GAIN };

#define BAND(p, name, def_thr, def_ratio, def_att, def_rel)                                   \
    { p "_on",      name " band",     "",   "bool", "", 0,    1,    1,         1 },            \
    { p "_thr",     name " threshold", "dB", "lin", "", -60,  0,    def_thr,   0.5f },         \
    { p "_ratio",   name " ratio",    ":1", "log",  "", 1,    20,   def_ratio, 0 },            \
    { p "_attack",  name " attack",   "ms", "log",  "", 0.1f, 200,  def_att,   0 },            \
    { p "_release", name " release",  "ms", "log",  "", 5,    2000, def_rel,   0 },            \
    { p "_gain",    name " gain",     "dB", "lin",  "", -24,  12,   0,         0.1f }

static const bm_fx_param_desc multiband_params[P_COUNT] = {
    { "split_lo", "Low / mid split",  "Hz", "log",  "",                 40,   800,   120,  0 },
    { "split_hi", "Mid / high split", "Hz", "log",  "",                 1000, 10000, 2500, 0 },
    { "detector", "Detector",         "",   "enum", "Peak,RMS",         0,    1,     0,    1 },
    { "knee",     "Soft knee",        "",   "bool", "",                 0,    1,     1,    1 },
    { "amount",   "Amount",           "%",  "lin",  "",                 0,    100,   100,  1 },
    { "output",   "Output",           "dB", "lin",  "",                 -24,  12,    0,    0.1f },
    { "solo",     "Solo band",        "",   "enum", "Off,Low,Mid,High", 0,    3,     0,    1 },
    BAND("lo",  "Low",  -24, 3,    1, 120),
    BAND("mid", "Mid",  -24, 1.5f, 3, 100),
    BAND("hi",  "High", -24, 1,    5, 80),
    { "sc_gain", "Sidechain gain", "dB", "lin", "", -24, 24, 0, 0.5f },
};

#define BANDS     3
#define KNEE_DB   6.0f
#define RANGE_DB  60.0f
#define RMS_S     0.010f

typedef struct band {
    fx_ramp thr, slope;      /* slope = 1 - 1 / ratio */
    fx_ramp amount;          /* amount x on, 0 .. 1 */
    fx_ramp gain;            /* band gain x output x solo */
    float   att, rel;
    float   gr, ms;          /* gain reduction (dB), mean square */
    bool    run;             /* the compressor runs this tick */
} band;

typedef struct crossover {
    fx_svf_state s1[3], s2[3], ap;
} crossover;

typedef struct multiband {
    fx_base      b;
    fx_ramp      f1, f2;     /* log2 of the split frequencies */
    fx_svf       x1, x2;
    crossover    program[FX_MAX_CH], key[FX_MAX_CH];
    uint32_t     last_key_ch;
    fx_ramp      sc_gain;
    fx_ramp      knee;
    float        half_knee, inv_2knee;
    bool         rms;
    float        rms_coef;
    band         band[BANDS];
} multiband;

static void multiband_tick(fx_base *b, uint32_t changed, bool snap)
{
    multiband *m = (multiband *)b;
    const float *p = b->param;
    const uint32_t t = b->ramp_ticks;

    if (snap || changed) {
        fx_ramp_aim(&m->f1, log2f(p[P_SPLIT_LO]), t, snap);
        fx_ramp_aim(&m->f2, log2f(p[P_SPLIT_HI]), t, snap);
        fx_ramp_aim(&m->knee, fx_on(p[P_KNEE]) ? KNEE_DB : 0.0f, t, snap);
        fx_ramp_aim(&m->sc_gain, fx_db_to_lin(p[P_SC_GAIN]), t, snap);
        m->rms = fx_index(p[P_DETECTOR]) == 1;
        if (snap) m->rms_coef = fx_time_coef(b->fs, RMS_S);
        const float out = fx_db_to_lin(p[P_OUTPUT]);
        const int solo = fx_index(p[P_SOLO]);
        for (int i = 0; i < BANDS; i++) {
            band *d = &m->band[i];
            const float *q = &p[P_LO_ON + i * BAND_PARAMS];
            fx_ramp_aim(&d->thr, q[B_THR], t, snap);
            fx_ramp_aim(&d->slope, 1.0f - 1.0f / q[B_RATIO], t, snap);
            fx_ramp_aim(&d->amount, fx_on(q[B_ON]) ? p[P_AMOUNT] * 0.01f : 0.0f, t, snap);
            fx_ramp_aim(&d->gain, solo && solo != i + 1 ? 0.0f : fx_db_to_lin(q[B_GAIN]) * out, t, snap);
            const uint32_t times = (1u << (P_LO_ATTACK + i * BAND_PARAMS)) | (1u << (P_LO_RELEASE + i * BAND_PARAMS));
            if (snap || (changed & times)) {
                d->att = fx_time_coef(b->fs, q[B_ATTACK] * 0.001f);
                d->rel = fx_time_coef(b->fs, q[B_RELEASE] * 0.001f);
            }
        }
    }

    fx_ramp_tick(&m->f1);
    fx_ramp_tick(&m->f2);
    fx_ramp_tick(&m->knee);
    fx_ramp_tick(&m->sc_gain);
    if (snap || fx_ramp_moving(&m->f1)) fx_svf_set(&m->x1, b->fs, exp2f(m->f1.next), FX_SQRT1_2);
    if (snap || fx_ramp_moving(&m->f2)) fx_svf_set(&m->x2, b->fs, exp2f(m->f2.next), FX_SQRT1_2);
    if (snap || fx_ramp_moving(&m->knee)) {
        m->half_knee = 0.5f * m->knee.next;
        m->inv_2knee = m->knee.next > 0.01f ? 1.0f / (2.0f * m->knee.next) : 0.0f;
    }
    for (int i = 0; i < BANDS; i++) {
        band *d = &m->band[i];
        fx_ramp_tick(&d->thr);
        fx_ramp_tick(&d->slope);
        fx_ramp_tick(&d->amount);
        fx_ramp_tick(&d->gain);
        d->run = d->amount.cur > 0.0f || d->amount.next > 0.0f;
        if (!d->run) d->gr = d->ms = 0.0f;   /* starts afresh when it comes back */
    }
    for (uint32_t c = 0; c < FX_MAX_CH; c++) {
        for (int k = 0; k < 3; k++) {
            fx_svf_flush(&m->program[c].s1[k]);
            if (c < m->last_key_ch) fx_svf_flush(&m->key[c].s1[k]);
            fx_svf_flush(&m->program[c].s2[k]);
            if (c < m->last_key_ch) fx_svf_flush(&m->key[c].s2[k]);
        }
        fx_svf_flush(&m->program[c].ap);
    }
}

/* Gain of band d for each of n frames of its signal x[ch]. */
static void band_gain(multiband *m, int index, const float *const x[FX_MAX_CH], uint32_t ch,
                      float *gain, uint32_t n, uint32_t at)
{
    band *d = &m->band[index];
    const float g0 = d->gain.cur, gd = fx_ramp_d(&d->gain);
    if (!d->run) {
        for (uint32_t i = 0; i < n; i++) gain[i] = g0 + gd * (float)(at + i + 1);
        return;
    }
    const float t0 = d->thr.cur, td = fx_ramp_d(&d->thr);
    const float s0 = d->slope.cur, sd = fx_ramp_d(&d->slope);
    const float a0 = d->amount.cur, ad = fx_ramp_d(&d->amount);
    const float hk = m->half_knee, ik = m->inv_2knee, rc = m->rms_coef, att = d->att, rel = d->rel;
    const float inv_ch = 1.0f / (float)ch;
    float gr = d->gr, ms = d->ms;
    bm_dynamics_meter *meter = m->b.meter;
    float max_level = 0.0f;
    for (uint32_t i = 0; i < n; i++) {
        const float k = (float)(at + i + 1);
        float pk = 0.0f, sq = 0.0f;
        for (uint32_t c = 0; c < ch; c++) {
            float v = x[c][i];
            float a = fabsf(v);
            if (a > pk) pk = a;
            sq += v * v;
        }
        ms += rc * (sq * inv_ch + 1e-20f - ms);
        float lvl = m->rms ? (0.5f * FX_DB_PER_LOG2) * fx_log2(ms)
                           : FX_DB_PER_LOG2 * fx_log2(pk + 1e-10f);
        float want = fx_comp_want(lvl, t0 + td * k, s0 + sd * k, hk, ik);
        if (want > RANGE_DB) want = RANGE_DB;
        gr += (want > gr ? att : rel) * (want - gr);
        if (gr < 1e-9f) gr = 0.0f;
        float amt = a0 + ad * k;
        const float cell = fx_exp2(-FX_LOG2_PER_DB * amt * gr);
        gain[i] = cell * (g0 + gd * k);
        if (meter) {
            const float reduction = amt * gr;
            float level = m->rms ? ms : pk;
            if (level > max_level) max_level = level;
            if (cell < meter->min_gain) meter->min_gain = cell;
            if (reduction > meter->band_gr_db[index]) meter->band_gr_db[index] = reduction;
        }
    }
    if (meter) {
        float peak = m->rms ? sqrtf(max_level) : max_level;
        if (peak > meter->detector) meter->detector = peak;
    }
    d->gr = gr;
    d->ms = ms;
}

/* Only program bands recombine, so only their low path needs the all-pass. */
static void split(const multiband *m, crossover *s, const float *in, float *lo,
                  float *mid, float *hi, uint32_t n, bool program)
{
    fx_svf_split(&m->x1, &s->s1[0], in, lo, hi, n);
    fx_svf_lp(&m->x1, &s->s1[1], lo, lo, n);
    fx_svf_hp(&m->x1, &s->s1[2], hi, hi, n);
    if (program) fx_svf_ap(&m->x2, &s->ap, lo, lo, n);
    fx_svf_split(&m->x2, &s->s2[0], hi, mid, hi, n);
    fx_svf_lp(&m->x2, &s->s2[1], mid, mid, n);
    fx_svf_hp(&m->x2, &s->s2[2], hi, hi, n);
}

static void multiband_run(fx_base *b, float *const *io, uint32_t ch, uint32_t n, uint32_t at)
{
    multiband *m = (multiband *)b;
    float program[BANDS][FX_MAX_CH][FX_TICK], key[BANDS][FX_MAX_CH][FX_TICK];
    float gain[BANDS][FX_TICK];
    for (uint32_t c = 0; c < ch; c++)
        split(m, &m->program[c], io[c], program[0][c], program[1][c], program[2][c], n, true);

    if (b->key_ch != m->last_key_ch) {
        memset(m->key, 0, sizeof m->key);
        m->last_key_ch = b->key_ch;
    }
    for (uint32_t c = 0; c < b->key_ch; c++) {
        float trimmed[FX_TICK];
        const float g = m->sc_gain.cur, dg = fx_ramp_d(&m->sc_gain);
        for (uint32_t i = 0; i < n; i++)
            trimmed[i] = b->key[c][i] * (g + dg * (float)(at + i + 1));
        split(m, &m->key[c], trimmed, key[0][c], key[1][c], key[2][c], n, false);
    }
    for (int i = 0; i < BANDS; i++) {
        float (*src)[FX_TICK] = b->key_ch ? key[i] : program[i];
        const float *det[FX_MAX_CH] = { src[0], src[1] };
        band_gain(m, i, det, fx_det_ch(b, ch), gain[i], n, at);
    }
    for (uint32_t c = 0; c < ch; c++) {
        float *y = io[c];
        for (uint32_t i = 0; i < n; i++)
            y[i] = program[0][c][i] * gain[0][i] + program[1][c][i] * gain[1][i]
                 + program[2][c][i] * gain[2][i];
    }
}

static void multiband_clear(fx_base *b)
{
    multiband *m = (multiband *)b;
    memset(m->program, 0, sizeof m->program);
    memset(m->key, 0, sizeof m->key);
    m->last_key_ch = 0;
    for (int i = 0; i < BANDS; i++) m->band[i].gr = m->band[i].ms = 0.0f;
}

static const fx_ops multiband_ops = { multiband_tick, multiband_run, multiband_clear, NULL, NULL };
static const bm_processor_vtbl multiband_vt = FX_VTBL_KEYED_METERED("multiband");

static bm_processor *multiband_create(const bm_fx_module *module)
{
    multiband *m = (multiband *)fx_new(sizeof(multiband), &module->desc, &multiband_ops, module->vt);
    return m ? &m->b.proc : NULL;
}

const bm_fx_module bm_fx_multiband_module = {
    .desc = { "multiband", "Multiband dynamics", P_COUNT, multiband_params },
    .vt = &multiband_vt,
    .create = multiband_create,
};
