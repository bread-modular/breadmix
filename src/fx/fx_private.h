/*
 * fx_private.h - what the devices of src/fx/ share: the processor base
 * (parameters, the control tick), ramps, the state-variable filter, the
 * compressor's gain computer and fast log / exp.  Not a public header.
 *
 * Time in a device runs in control ticks of FX_TICK frames on a grid that
 * starts at prepare() / reset().  At each tick the parameters changed since
 * the last one are turned into targets, every ramp takes one step, and
 * coefficients that moved are computed again.  Between two ticks a ramped
 * gain goes linearly, per sample, from the value of one tick to the next.
 * Because the grid does not depend on the blocks process() is given, neither
 * does the output.
 */
#ifndef BREADMIX_FX_PRIVATE_H
#define BREADMIX_FX_PRIVATE_H

#include "breadmix/bm_fx.h"

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define FX_TICK      32u        /* frames per control tick */
#define FX_MAX_CH     2u        /* channels a device processes */
#define FX_RAMP_S    0.020f     /* how long a parameter takes to move */
#define FX_MIN_RATE  8000u
#define FX_MAX_RATE  768000u

#define FX_DB_PER_LOG2 6.0205999f
#define FX_LOG2_PER_DB 0.16609640f
#define FX_SQRT2       1.41421356f
#define FX_SQRT1_2     0.70710678f
/* A level parameter at its minimum (-60 dB) is off: silent. */
#define FX_LEVEL_OFF_DB -59.95f

/* ---- the processor base -------------------------------------------------- */

typedef struct fx_base fx_base;

typedef struct fx_ops {
    /* RT.  At a tick: params[i] with bit i of `changed` set moved since the
     * last tick; `snap` = start every ramp at its target (prepare, reset). */
    void (*tick)(fx_base *b, uint32_t changed, bool snap);
    /* RT.  Process frames [0, n) of io (n <= FX_TICK, within one tick),
     * starting `at` frames into the current tick. */
    void (*run)(fx_base *b, float *const *io, uint32_t ch, uint32_t n, uint32_t at);
    /* RT.  Clear the history (delay lines, filter states, envelopes). */
    void (*clear)(fx_base *b);
    /* control.  Allocate for b->rate (called by prepare); may be NULL. */
    int (*alloc)(fx_base *b);
    /* control.  Free what alloc took; may be NULL. */
    void (*release)(fx_base *b);
} fx_ops;

struct fx_base {
    bm_processor      proc;              /* first: a bm_processor * is an fx_base * */
    const bm_fx_desc *desc;
    const fx_ops     *ops;
    float             param[BM_FX_MAX_PARAMS];
    uint32_t          changed;           /* bit i: param[i] changed since the last tick */
    uint32_t          rate;              /* after prepare */
    float             fs;
    uint32_t          channels;
    uint32_t          ramp_ticks;        /* ticks in FX_RAMP_S */
    uint32_t          tick_pos;          /* frames into the current tick; FX_TICK = tick due */
    uint32_t          latency;
    bool              prepared;
    /* What the detector of a device with a side-chain input reads in the
     * current run(): key[c] for c < key_ch, aligned with io; key_ch 0 =
     * io itself (no key).  Set by fx_process / fx_process_keyed. */
    const float      *key[FX_MAX_CH];
    uint32_t          key_ch;
    bm_dynamics_meter *meter;    /* only during a metered process call */
};

/* Every device's create function. */
bm_processor *bm_fx_contour_create(void);
extern const bm_fx_desc bm_fx_contour_desc;
bm_processor *bm_fx_filter_create(void);
bm_processor *bm_fx_limiter_create(void);
bm_processor *bm_fx_multiband_create(void);
bm_processor *bm_fx_compressor_create(void);
bm_processor *bm_fx_glue_create(void);
bm_processor *bm_fx_delayverb_create(void);
bm_processor *bm_fx_resonator_create(void);

extern const bm_fx_desc bm_fx_filter_desc;
extern const bm_fx_desc bm_fx_limiter_desc;
extern const bm_fx_desc bm_fx_multiband_desc;
extern const bm_fx_desc bm_fx_compressor_desc;
extern const bm_fx_desc bm_fx_glue_desc;
extern const bm_fx_desc bm_fx_delayverb_desc;
extern const bm_fx_desc bm_fx_resonator_desc;

/*
 * The common half of a device (fx.c).  fx_new allocates `size` bytes (the
 * device struct, starting with an fx_base), sets the parameters to their
 * defaults and the vtable to the shared functions below with `type`.
 */
fx_base *fx_new(size_t size, const bm_fx_desc *desc, const fx_ops *ops,
                const bm_processor_vtbl *vt);
int      fx_prepare(bm_processor *p, const bm_proc_setup *setup);
void     fx_reset(bm_processor *p);
void     fx_process(bm_processor *p, bm_sample_t *const *io, uint32_t channels, uint32_t nframes);
void     fx_process_keyed(bm_processor *p, bm_sample_t *const *io, uint32_t channels,
                          const bm_sample_t *const *key, uint32_t key_channels, uint32_t nframes);
void     fx_set_param(bm_processor *p, uint32_t param, float value);
uint32_t fx_latency(bm_processor *p);
void     fx_destroy(bm_processor *p);

void fx_process_metered(bm_processor *p, bm_sample_t *const *io, uint32_t channels,
                        const bm_sample_t *const *key, uint32_t key_channels,
                        uint32_t nframes, bm_dynamics_meter *out);

/* Two optional capabilities, independent of one another. */
#define FX_VTBL_CAPS(name, keyed, metered) \
    { name, fx_prepare, fx_reset, fx_process, fx_set_param, fx_latency, fx_destroy, keyed, metered }
#define FX_VTBL(name) FX_VTBL_CAPS(name, NULL, NULL)
#define FX_VTBL_KEYED(name) FX_VTBL_CAPS(name, fx_process_keyed, NULL)
#define FX_VTBL_METERED(name) FX_VTBL_CAPS(name, NULL, fx_process_metered)
#define FX_VTBL_KEYED_METERED(name) FX_VTBL_CAPS(name, fx_process_keyed, fx_process_metered)

/* RT peak. NaN samples do not contribute; finite conversion belongs to the
 * wire encoder, not to the audio path. */
static inline float fx_peak(const float *x, uint32_t n, float peak)
{
    for (uint32_t i = 0; i < n; i++) {
        const float v = fabsf(x[i]);
        if (v > peak) peak = v;
    }
    return peak;
}

/* RT, in run() of a device with a side-chain input: how many channels its
 * detector reads, and channel c of them: the key while there is one, else
 * io itself. */
static inline uint32_t fx_det_ch(const fx_base *b, uint32_t ch)
{
    return b->key_ch ? b->key_ch : ch;
}

static inline const float *fx_det(const fx_base *b, float *const *io, uint32_t c)
{
    return b->key_ch ? b->key[c] : io[c];
}

/* ---- small helpers -------------------------------------------------------- */

static inline bool fx_on(float v) { return v >= 0.5f; }
static inline int fx_index(float v) { return (int)(v + 0.5f); }

static inline float fx_db_to_lin(float db) { return powf(10.0f, db * 0.05f); }

/* A level that is off at its minimum. */
static inline float fx_level(float db) { return db <= FX_LEVEL_OFF_DB ? 0.0f : fx_db_to_lin(db); }

/* One-pole coefficient for a time constant (1 = instant). */
static inline float fx_time_coef(float fs, float seconds)
{
    if (seconds <= 0.0f) return 1.0f;
    return 1.0f - expf(-1.0f / (fs * seconds));
}

/* Cubic through the ends of each octave: continuous, no table.  Error
 * below 0.006 dB as a level; x > 0. */
static inline float fx_log2(float x)
{
    union { float f; uint32_t i; } u = { x };
    int e = (int)((u.i >> 23) & 0xFF) - 127;
    u.i = (u.i & 0x007FFFFFu) | 0x3F800000u;
    float t = u.f - 1.0f;
    return (float)e + t * (1.0f + (t - 1.0f) * (-0.42286531f + 0.15922010f * t));
}

/* 2^x, error below 0.0015 dB; x >= -126. */
static inline float fx_exp2(float x)
{
    if (x < -126.0f) x = -126.0f;
    int i = (int)x;
    if ((float)i > x) i--;
    float t = x - (float)i;
    union { float f; uint32_t u; } s;
    s.u = (uint32_t)(i + 127) << 23;
    return s.f * (1.0f + t * (1.0f + (t - 1.0f) * (0.30410988f + 0.07924493f * t)));
}

/* ---- ramps -----------------------------------------------------------------
 *
 * A value that moves to a new target in a straight line over a number of
 * ticks.  cur is the value at the start of the current tick, next at its
 * end; a new target during a ramp starts again from where the value is,
 * the same target again changes nothing.
 */
typedef struct fx_ramp {
    float    cur, next, target, step;
    uint32_t left;            /* ticks to go */
} fx_ramp;

static inline void fx_ramp_snap(fx_ramp *r, float v)
{
    r->cur = r->next = r->target = v;
    r->step = 0.0f;
    r->left = 0;
}

/* At a tick, before fx_ramp_tick: aim at `target` over `ticks` ticks. */
static inline void fx_ramp_set(fx_ramp *r, float target, uint32_t ticks)
{
    if (target == r->target) return;
    r->target = target;
    r->left = ticks ? ticks : 1;
    r->step = (target - r->next) / (float)r->left;
}

/* At a tick, before fx_ramp_tick: snap to `target` or aim at it. */
static inline void fx_ramp_aim(fx_ramp *r, float target, uint32_t ticks, bool snap)
{
    if (snap) fx_ramp_snap(r, target);
    else fx_ramp_set(r, target, ticks);
}

/* At a tick: one step (nothing for a ramp at its target). */
static inline void fx_ramp_tick(fx_ramp *r)
{
    r->cur = r->next;
    if (r->left) {
        r->left--;
        r->next = r->left ? r->next + r->step : r->target;
    }
}

static inline bool fx_ramp_moving(const fx_ramp *r) { return r->cur != r->next; }

/* Per-sample slope within the tick: value at frame k = cur + d x (k + 1). */
static inline float fx_ramp_d(const fx_ramp *r) { return (r->next - r->cur) * (1.0f / (float)FX_TICK); }

/* ---- the state-variable filter ---------------------------------------------
 *
 * Second order, trapezoidal (Zavalishin / Simper): one kernel gives the low
 * pass, high pass and all pass; well conditioned in single precision down to
 * 10 Hz, and its coefficients can move while it runs.
 */
typedef struct fx_svf {
    float a1, a2, a3, k;      /* k = 1 / Q */
} fx_svf;

typedef struct fx_svf_state {
    float ic1, ic2;
} fx_svf_state;

void fx_svf_set(fx_svf *c, float fs, float f, float q);

#define FX_SVF_TICK(c, x)                                \
    float v3 = (x) - ic2;                                \
    float v1 = (c)->a1 * ic1 + (c)->a2 * v3;             \
    float v2 = ic2 + (c)->a2 * ic1 + (c)->a3 * v3;       \
    ic1 = 2.0f * v1 - ic1;                               \
    ic2 = 2.0f * v2 - ic2;

/* In place over n samples. */
void fx_svf_hp(const fx_svf *c, fx_svf_state *s, const float *in, float *out, uint32_t n);
void fx_svf_lp(const fx_svf *c, fx_svf_state *s, const float *in, float *out, uint32_t n);
void fx_svf_ap(const fx_svf *c, fx_svf_state *s, const float *in, float *out, uint32_t n);
/* Low and high pass of the same input from one filter. */
void fx_svf_split(const fx_svf *c, fx_svf_state *s, const float *in, float *lo, float *hi, uint32_t n);

/* A state that has decayed to nothing becomes 0 (no denormals). */
static inline void fx_svf_flush(fx_svf_state *s)
{
    if (fabsf(s->ic1) < 1e-15f) s->ic1 = 0.0f;
    if (fabsf(s->ic2) < 1e-15f) s->ic2 = 0.0f;
}

/* ---- the compressor's gain computer ----------------------------------------
 *
 * Wanted gain reduction in dB (>= 0) for a level in dB: none below the knee,
 * slope x (level - threshold) above it, a quadratic bend across it.
 */
static inline float fx_comp_want(float lvl, float thr, float slope, float half_knee, float inv_2knee)
{
    float over = lvl - thr;
    if (over <= -half_knee) return 0.0f;
    if (over >= half_knee) return slope * over;
    float q = over + half_knee;
    return slope * q * q * inv_2knee;
}

#endif /* BREADMIX_FX_PRIVATE_H */
