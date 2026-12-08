/*
 * glue.c - "glue": a bus compressor as a circuit model (bm_fx.h).
 *
 * The side chain of an analog VCA bus compressor (SSL G series), modelled
 * as a circuit and not copied from one unit:
 *
 *   in --+------------------------------> audio gain cell --> out
 *        |                                      ^
 *        +--> side-chain gain cell --> rectifier, threshold, ratio --> diode --> attack R --+--> buffer
 *                    ^                                                                     |      |
 *                    |                                                       timing capacitor     |
 *                    +----------------------------------------------------- (gain reduction) <----+
 *
 * - Feedback: the detector reads the signal behind a second gain cell that
 *   follows the audio one, so it sees the compressed level.  The gain behind
 *   the threshold is ratio - 1, which closes to the ratio on the switch; the
 *   loop makes the attack faster the harder it works.
 * - Timing: the capacitor voltage is the gain reduction in dB.  The attack
 *   resistor charges it through a diode, the release resistor discharges it
 *   all the time, so a slow attack with a fast release compresses less.
 *   Release A is two capacitors in series, each with its own resistor
 *   (91k x 0.47 uF and 750k x 6.8 uF): a small fast one that takes a short
 *   peak and a large slow one that fills while the compressor works.
 * - Each sample is one implicit step of that network, loop included: no
 *   delay in the feedback, stable at the fastest attack.
 * - Control: the audio gain cell follows the capacitor through a 0.1 ms low
 *   pass (its control bandwidth), and the audio waits 0.1 ms to line up with
 *   it: the latency.  The detector still reads the capacitor itself.
 * - Colour: the rectifier's halves are 0.25 dB apart (a little second
 *   harmonic under gain reduction); the gain cell adds second and third
 *   harmonics that grow with its input level.
 *
 * Stereo is linked: the detector reads the louder channel.  The ratio (with
 * its knee), threshold, make-up, dry / wet, side-chain high pass and the
 * soft clip move on ramps.
 */
#include "fx_private.h"

enum { P_THR, P_RATIO, P_ATTACK, P_RELEASE, P_MAKEUP, P_RANGE, P_MIX, P_SC_HP, P_CLIP, P_COUNT };

static const bm_fx_param_desc glue_params[P_COUNT] = {
    { "threshold", "Threshold",                    "dB", "lin",  "",                     -40, 0,   -10, 0.1f },
    { "ratio",     "Ratio",                        "",   "enum", "2,4,10",               0,   2,   0,   1 },
    { "attack",    "Attack (ms)",                  "",   "enum", ".01,.1,.3,1,3,10,30",  0,   6,   5,   1 },
    { "release",   "Release (s)",                  "",   "enum", ".1,.2,.4,.6,.8,1.2,A", 0,   6,   6,   1 },
    { "makeup",    "Make-up",                      "dB", "lin",  "",                     0,   20,  0,   0.1f },
    { "range",     "Range (max reduction)",        "dB", "lin",  "",                     1,   40,  40,  0.5f },
    { "mix",       "Dry / wet",                    "%",  "lin",  "",                     0,   100, 100, 1 },
    { "sc_hp",     "Side-chain high pass (20 = off)", "Hz", "log", "",                   20,  500, 20,  0 },
    { "clip",      "Soft clip",                    "",   "bool", "",                     0,   1,   0,   1 },
};

static const float glue_ratio[] = { 2.0f, 4.0f, 10.0f };
/* Width of the bend in the curve, in dB of input level: softest at 2:1. */
static const float glue_knee_db[] = { 6.0f, 4.0f, 4.0f };
static const float glue_attack_ms[] = { 0.01f, 0.1f, 0.3f, 1.0f, 3.0f, 10.0f, 30.0f };
static const float glue_release_s[] = { 0.1f, 0.2f, 0.4f, 0.6f, 0.8f, 1.2f };
#define REL_AUTO 6
#define AUTO_FAST_S   0.0428f
#define AUTO_SLOW_S   5.1f
#define AUTO_CAP_RATIO (0.47f / 6.8f)
#define CV_S          0.0001f
#define DLY_SIZE      128u        /* > 0.1 ms at 768 kHz; a power of two */
#define SC_HP_OFF     20.5f

#define RECT_SKEW_DB  0.25f
#define COLOUR_2      0.002f
#define COLOUR_3      0.005f
#define COLOUR_MAX    2.0f
/* Soft clip: linear to -6 dB, then bends towards -0.5 dB. */
#define CLIP_KNEE     0.5f
#define CLIP_MAX      0.944f

typedef struct glue {
    fx_base      b;
    fx_ramp      thr, ratio, knee;    /* ratio and knee move together */
    float        fb, half_knee, inv_knee, inv_lin;
    float        keep1, keep2, chg1, chg2, chg, inv_chg;
    float        cv_coef, range;
    fx_ramp      makeup, wet, clip;
    fx_ramp      hp_f;                /* log2 Hz */
    fx_svf       hp;
    bool         hp_run;
    fx_svf_state hp_s[FX_MAX_CH];
    uint32_t     dly, dpos;
    float        dbuf[FX_MAX_CH][DLY_SIZE];
    float        v1, v2, cv;          /* capacitors, gain cell control: dB of reduction */
} glue;

static int glue_alloc(fx_base *b)
{
    glue *g = (glue *)b;
    g->dly = (uint32_t)(b->fs * CV_S + 0.5f);
    if (g->dly > DLY_SIZE - 1) g->dly = DLY_SIZE - 1;
    b->latency = g->dly;
    return BM_OK;
}

static void glue_tick(fx_base *b, uint32_t changed, bool snap)
{
    glue *g = (glue *)b;
    const float *p = b->param;
    const uint32_t t = b->ramp_ticks;
    const float fs = b->fs;

    if (snap || changed) {
        const int ri = fx_index(p[P_RATIO]);
        fx_ramp_aim(&g->thr, p[P_THR], t, snap);
        fx_ramp_aim(&g->ratio, glue_ratio[ri], t, snap);
        fx_ramp_aim(&g->knee, glue_knee_db[ri], t, snap);
        fx_ramp_aim(&g->makeup, fx_db_to_lin(p[P_MAKEUP]), t, snap);
        fx_ramp_aim(&g->wet, p[P_MIX] * 0.01f, t, snap);
        fx_ramp_aim(&g->clip, fx_on(p[P_CLIP]) ? 1.0f : 0.0f, t, snap);
        fx_ramp_aim(&g->hp_f, log2f(p[P_SC_HP]), t, snap);
        g->range = p[P_RANGE];
    }
    fx_ramp_tick(&g->thr);
    fx_ramp_tick(&g->ratio);
    fx_ramp_tick(&g->knee);
    fx_ramp_tick(&g->makeup);
    fx_ramp_tick(&g->wet);
    fx_ramp_tick(&g->clip);
    fx_ramp_tick(&g->hp_f);

    const bool times = snap || (changed & ((1u << P_ATTACK) | (1u << P_RELEASE)));
    if (times) {
        /* attack and release are the RC products of the timing network;
         * expm1 makes a step of the open network the exact exponential */
        const float att = expm1f(1.0f / (fs * glue_attack_ms[fx_index(p[P_ATTACK])] * 0.001f));
        const int rel = fx_index(p[P_RELEASE]);
        if (rel < REL_AUTO) {
            g->keep1 = g->keep2 = expf(-1.0f / (fs * glue_release_s[rel]));
            g->chg1 = att * g->keep1;
            g->chg2 = 0.0f;
        } else {
            g->keep1 = expf(-1.0f / (fs * AUTO_FAST_S));
            g->keep2 = expf(-1.0f / (fs * AUTO_SLOW_S));
            g->chg1 = att * g->keep1;
            g->chg2 = att * AUTO_CAP_RATIO * g->keep2;
        }
        g->chg = g->chg1 + g->chg2;
        g->inv_chg = 1.0f / g->chg;
    }
    if (times || fx_ramp_moving(&g->ratio)) {
        const float r = g->ratio.next;
        g->fb = r - 1.0f;
        /* a bend `knee` wide at the detector is knee x (1 + ratio) / 2 wide at the input */
        const float knee = 2.0f * g->knee.next / (1.0f + r);
        g->half_knee = 0.5f * knee;
        g->inv_knee = 1.0f / knee;
        g->inv_lin = 1.0f / (1.0f + g->chg * r);
    }
    if (snap) g->cv_coef = fx_time_coef(fs, CV_S);

    const bool hp = p[P_SC_HP] > SC_HP_OFF || fx_ramp_moving(&g->hp_f);
    if (hp && (snap || !g->hp_run || fx_ramp_moving(&g->hp_f))) fx_svf_set(&g->hp, fs, exp2f(g->hp_f.next), FX_SQRT1_2);
    if (!hp) memset(g->hp_s, 0, sizeof g->hp_s);
    g->hp_run = hp;
    for (uint32_t c = 0; c < FX_MAX_CH; c++) fx_svf_flush(&g->hp_s[c]);
}

static inline float soft_clip(float x)
{
    float a = fabsf(x);
    if (a <= CLIP_KNEE) return x;
    float u = (a - CLIP_KNEE) * (1.0f / (CLIP_MAX - CLIP_KNEE));
    float y = CLIP_KNEE + (CLIP_MAX - CLIP_KNEE) * u / (1.0f + u);
    return x < 0.0f ? -y : y;
}

static void glue_run(fx_base *b, float *const *io, uint32_t ch, uint32_t n, uint32_t at)
{
    glue *g = (glue *)b;
    float sc[FX_MAX_CH][FX_TICK];
    const float *det[FX_MAX_CH];
    const uint32_t dch = fx_det_ch(b, ch);      /* the key's, when keyed */
    for (uint32_t c = 0; c < dch; c++) {
        const float *x = fx_det(b, io, c);
        if (g->hp_run) {
            fx_svf_hp(&g->hp, &g->hp_s[c], x, sc[c], n);
            det[c] = sc[c];
        } else {
            det[c] = x;
        }
    }

    const float t0 = g->thr.cur, td = fx_ramp_d(&g->thr);
    const float m0 = g->makeup.cur, md = fx_ramp_d(&g->makeup);
    const float w0 = g->wet.cur, wd = fx_ramp_d(&g->wet);
    const float c0 = g->clip.cur, cd = fx_ramp_d(&g->clip);
    const bool clip = c0 > 0.0f || g->clip.next > 0.0f;
    const float fb = g->fb, hk = g->half_knee, ik = g->inv_knee, inv_lin = g->inv_lin;
    const float keep1 = g->keep1, keep2 = g->keep2, chg = g->chg, chg1 = g->chg1, chg2 = g->chg2;
    const float inv_chg = g->inv_chg, range = g->range, cvc = g->cv_coef;
    const uint32_t dly = g->dly, dmask = DLY_SIZE - 1;
    float v1 = g->v1, v2 = g->v2, cv = g->cv;
    uint32_t dpos = g->dpos;
    bm_dynamics_meter *m = b->meter;
    float det_db = -200.0f;

    for (uint32_t i = 0; i < n; i++) {
        const float k = (float)(at + i + 1);
        /* the louder channel, with its sign (the rectifier's halves differ) */
        float d = det[0][i];
        for (uint32_t c = 1; c < dch; c++)
            if (fabsf(det[c][i]) > fabsf(d)) d = det[c][i];
        float lvl = FX_DB_PER_LOG2 * fx_log2(fabsf(d) + 1e-10f);
        if (d < 0.0f) lvl -= RECT_SKEW_DB;
        const float v = v1 + v2;
        /* level behind the side-chain gain cell, over the threshold */
        const float over = lvl - (t0 + td * k) - v;
        v1 *= keep1;
        v2 *= keep2;
        if (over > -hk) {
            float want, slope, inv;
            if (over >= hk) {
                want = fb * over;
                slope = fb;
                inv = inv_lin;
            } else {
                float q = over + hk;
                slope = fb * q * ik;
                want = 0.5f * q * slope;
                inv = 1.0f / (1.0f + chg * (1.0f + slope));
            }
            if (want > v) {
                /* The diode conducts.  The new capacitor voltage vn solves
                 *   vn = rest + chg x (want + slope x (v - vn) - vn)
                 * where the middle term is how the detector falls as vn rises. */
                const float rest = v1 + v2;
                float vn = (rest + chg * (want + slope * v)) * inv;
                if (vn > range) vn = range;
                float across = (vn - rest) * inv_chg;
                if (across > 0.0f) {
                    v1 += chg1 * across;
                    v2 += chg2 * across;
                }
            }
        }
        if (v1 < 1e-9f) v1 = 0.0f;
        if (v2 < 1e-9f) v2 = 0.0f;
        cv += cvc * (v1 + v2 - cv);
        if (cv < 1e-9f) cv = 0.0f;
        const float gain = fx_exp2(-FX_LOG2_PER_DB * cv);
        const float makeup = m0 + md * k, wet = w0 + wd * k;
        if (m) {
            if (lvl - v > det_db) det_db = lvl - v;
            if (wet > 0.0f && gain < m->min_gain) m->min_gain = gain;
        }

        for (uint32_t c = 0; c < ch; c++) {
            g->dbuf[c][dpos & dmask] = io[c][i];
            const float a = g->dbuf[c][(dpos - dly) & dmask];
            const float lim = a > COLOUR_MAX ? COLOUR_MAX : (a < -COLOUR_MAX ? -COLOUR_MAX : a);
            const float vca = (a + lim * lim * (COLOUR_2 - COLOUR_3 * lim)) * gain;
            float y = a + wet * (vca * makeup - a);
            if (clip) y += (c0 + cd * k) * (soft_clip(y) - y);
            io[c][i] = y;
        }
        dpos++;
    }
    if (m) {
        const float peak = fx_exp2(FX_LOG2_PER_DB * det_db);
        if (peak > m->detector) m->detector = peak;
    }
    g->v1 = v1;
    g->v2 = v2;
    g->cv = cv;
    g->dpos = dpos;
}

static void glue_clear(fx_base *b)
{
    glue *g = (glue *)b;
    memset(g->dbuf, 0, sizeof g->dbuf);
    memset(g->hp_s, 0, sizeof g->hp_s);
    g->dpos = 0;
    g->v1 = g->v2 = g->cv = 0.0f;
    g->hp_run = false;
}

static const fx_ops glue_ops = { glue_tick, glue_run, glue_clear, glue_alloc, NULL };
static const bm_processor_vtbl glue_vt = FX_VTBL_KEYED_METERED("glue");

static bm_processor *glue_create(const bm_fx_module *module)
{
    glue *g = (glue *)fx_new(sizeof(glue), &module->desc, &glue_ops, module->vt);
    return g ? &g->b.proc : NULL;
}

const bm_fx_module bm_fx_glue_module = {
    .desc = { "glue", "Glue compressor", P_COUNT, glue_params },
    .vt = &glue_vt,
    .create = glue_create,
};
