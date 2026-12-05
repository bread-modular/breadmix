/*
 * mixer.c - the realtime mixing graph (see bm_mixer.h and
 * docs/ARCHITECTURE.md, section 5).
 *
 * How it is built
 *
 * Coefficients.  Every path a signal can take has one gain coefficient:
 * track side -> its post-fader output (2 per track), that output -> the
 * master (1) and -> group k (1 per group slot), track side -> bus k side
 * (2 per send), bus side -> master (2 per bus), master (1).  A
 * coefficient is the product of everything on its path (gate x fader x
 * pan x send level ...), computed from the
 * parameter values whenever one of them changes; nothing is ever updated
 * incrementally, so nothing can drift.  The audio only ever sees a
 * coefficient through its ramp.
 *
 * Ramps.  A ramp is closed form: sample n after the change has the gain
 * start + step * n, and the last one is the target itself.  The value
 * depends on n only, not on how the blocks cut the ramp, which makes the
 * output independent of the block size, and there is no running sum to
 * accumulate rounding errors.
 *
 * Segments.  A block is mixed in segments that end where a frame-stamped
 * change is due, so such a change starts on its exact sample.
 *
 * Side-chains.  Every insert slot of a bus or the master can be keyed by a
 * track (BM_CTL_INSERT_KEY); it has a key buffer of its own (KEY_SLOTS of
 * them).  In each segment the tracks are mixed before the buses and the
 * master, so when a track has run its inserts its signal is copied into the
 * key buffer of every slot it keys (track.key_dst), and the key buffer of
 * a slot whose track had nothing to give is silence.  The keyed processor
 * then gets io and key for the very same frames.  The key goes nowhere
 * else: no sum, no meter.  A track never keys a track, so there is no
 * order to work out and no cycle to refuse.
 *
 * Denormals and garbage.  A strip's input (after its inserts) passes
 * through sane(): anything below BM_MIX_FLOOR, above BM_MIX_CEIL or NaN
 * becomes 0.  A coefficient is 0 or at least COEF_FLOOR, at both ends of
 * every ramp (coef_set floors where a restarted ramp starts), so on a
 * ramp it is at least COEF_FLOOR / (ramp length).  Between two sane()
 * points a signal is multiplied by at most two coefficients (a track's
 * output gain and its switch to the master or to its group), and
 * FLOOR x COEF_FLOOR / (longest ramp) / (longest ramp) is far above the
 * smallest normal float, so no operation in here can produce or meet a
 * denormal, on any CPU, without touching the floating-point mode.  The
 * meters floor the value before squaring it for the same reason.
 *
 * Groups.  A bus slot may be a group: nothing sends to it, and the tracks
 * routed to it (BM_CTL_TRACK_OUTPUT) add their post-fader output there
 * instead of to the master, through one switch coefficient per group slot
 * (to_grp), so that a change of place crosses over on a ramp.  Groups are
 * flat: all tracks are mixed before any bus, so a group's sum is complete
 * when it is processed.  `group` of a track is NO_GROUP or the slot of a
 * group that is on: a group that goes or stops being one lets its members
 * go to the master at once.
 *
 * Everything below bm_mixer_rt_* runs on the audio thread: no locks, no
 * allocation, no system calls.
 */
#include "breadmix/bm_mixer.h"

#include "breadmix/bm_insert.h"
#include "breadmix/bm_model.h"
#include "breadmix/bm_util.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define COEF_FLOOR 1e-10f              /* -200 dB: a gain below this is off */
#define SQRT1_2    0.70710678118654752440f
#define PI_4       0.78539816339744830962

enum { ST_OFF = 0, ST_ON = 1, ST_CLOSING = 2 };

#define NO_GROUP 0xFFu                 /* track.group: the master */

/* Insert slots that can be keyed: those of the buses, then the master's. */
#define KEY_MASTER0 (BM_MAX_BUSES * BM_MAX_INSERTS)
#define KEY_SLOTS   (KEY_MASTER0 + BM_MAX_INSERTS)
#define KEY_WORDS   ((KEY_SLOTS + 63u) / 64u)

/* ------------------------------------------------------------------------
 * A smoothed gain coefficient
 * --------------------------------------------------------------------- */

typedef struct coef {
    float   target;
    float   start, step;       /* of the ramp in progress */
    int32_t pos, len;          /* ramp samples done / in all; pos < len = moving */
} coef;

static inline bool coef_moving(const coef *c)
{
    return c->pos < c->len;
}

/* Nothing passes: at zero and staying there. */
static inline bool coef_silent(const coef *c)
{
    return c->target == 0.0f && c->pos >= c->len;
}

/* The gain of the sample processed last. */
static inline float coef_now(const coef *c)
{
    return c->pos >= c->len ? c->target : c->start + c->step * (float)c->pos;
}

/* A new target: ramp to it from wherever the gain is.  The same target
 * again leaves a ramp in progress alone.  Returns true when it now moves. */
static bool coef_set(coef *c, float target, int32_t len)
{
    if (target == c->target) return coef_moving(c);
    float now = coef_now(c);
    /* A ramp never starts in the dust: restarted again and again near its
     * end, each new ramp would start lower than the last (x 1/len every
     * time) and the gain would sink into the denormals. */
    if (now < COEF_FLOOR) now = 0.0f;
    c->target = target;
    if (now == target || len <= 0) {
        c->pos = c->len = 0;
        return false;
    }
    c->start = now;
    c->step = (target - now) / (float)len;
    c->pos = 0;
    c->len = len;
    return true;
}

/* n samples were processed.  Returns true while it still moves. */
static inline bool coef_advance(coef *c, uint32_t n)
{
    if (c->pos >= c->len) return false;
    const uint32_t left = (uint32_t)(c->len - c->pos);
    if (n >= left) {
        c->pos = c->len = 0;
        return false;
    }
    c->pos += (int32_t)n;
    return true;
}

static inline float coef_floor(float g)
{
    return g < COEF_FLOOR ? 0.0f : g;
}

/* ------------------------------------------------------------------------
 * Kernels.  Plain loops over distinct buffers: the compiler vectorises
 * them.  `k` is the ramp index of the first sample.
 * --------------------------------------------------------------------- */

static void k_add(float *restrict d, const float *restrict s, float g, uint32_t n)
{
    if (g == 1.0f) {
        for (uint32_t i = 0; i < n; i++) d[i] += s[i];
    } else {
        for (uint32_t i = 0; i < n; i++) d[i] += s[i] * g;
    }
}

static void k_add_ramp(float *restrict d, const float *restrict s, float start,
                       float step, int32_t k, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++)
        d[i] += s[i] * (start + step * (float)(k + (int32_t)i));
}

static void k_set(float *restrict d, const float *restrict s, float g, uint32_t n)
{
    if (g == 1.0f) {
        memcpy(d, s, (size_t)n * sizeof *d);
    } else {
        for (uint32_t i = 0; i < n; i++) d[i] = s[i] * g;
    }
}

static void k_set_ramp(float *restrict d, const float *restrict s, float start,
                       float step, int32_t k, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++)
        d[i] = s[i] * (start + step * (float)(k + (int32_t)i));
}

static void k_scale(float *d, float g, uint32_t n)
{
    if (g == 1.0f) return;
    for (uint32_t i = 0; i < n; i++) d[i] *= g;
}

static void k_scale_ramp(float *d, float start, float step, int32_t k, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++)
        d[i] *= start + step * (float)(k + (int32_t)i);
}

/* How many of the next n samples are on the linear part of c's ramp.  The
 * sample that completes the ramp is not among them: it gets the target
 * itself, like every sample after it. */
static inline uint32_t ramp_part(const coef *c, uint32_t n)
{
    if (c->pos >= c->len) return 0;
    const uint32_t linear = (uint32_t)(c->len - c->pos) - 1;
    return n < linear ? n : linear;
}

/* d += s * c over n samples. */
static void path_add(float *restrict d, const float *restrict s, const coef *c, uint32_t n)
{
    const uint32_t r = ramp_part(c, n);
    if (r) k_add_ramp(d, s, c->start, c->step, c->pos + 1, r);
    if (r < n && c->target != 0.0f) k_add(d + r, s + r, c->target, n - r);
}

/* d = s * c over n samples. */
static void path_set(float *restrict d, const float *restrict s, const coef *c, uint32_t n)
{
    const uint32_t r = ramp_part(c, n);
    if (r) k_set_ramp(d, s, c->start, c->step, c->pos + 1, r);
    if (r < n) {
        if (c->target != 0.0f) k_set(d + r, s + r, c->target, n - r);
        else memset(d + r, 0, (size_t)(n - r) * sizeof *d);
    }
}

/* d *= c over n samples. */
static void path_scale(float *d, const coef *c, uint32_t n)
{
    const uint32_t r = ramp_part(c, n);
    if (r) k_scale_ramp(d, c->start, c->step, c->pos + 1, r);
    if (r < n) {
        if (c->target != 0.0f) k_scale(d + r, c->target, n - r);
        else memset(d + r, 0, (size_t)(n - r) * sizeof *d);
    }
}

/* What is not a signal becomes silence (see the top of the file).  The
 * comparison is written so that NaN fails it. */
static inline float sane(float x)
{
    const float a = fabsf(x);
    return (a >= BM_MIX_FLOOR && a <= BM_MIX_CEIL) ? x : 0.0f;
}

static void k_sanitize(float *d, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) d[i] = sane(d[i]);
}

/* ------------------------------------------------------------------------
 * Meters
 * --------------------------------------------------------------------- */

typedef struct meter {
    float    peak;
    uint32_t clip;
    double   sumsq;
} meter;

#define LANES 8u

/*
 * The magnitude of a float is its bit pattern without the sign, and for
 * magnitudes the order of the patterns as integers is the order of the
 * values.  The meters work on the patterns: floor, peak and absolute value
 * become integer operations without a branch, which every compiler turns
 * into vector code, where the same in float comparisons stays scalar.
 */
static inline int32_t mag_bits(float f)
{
    uint32_t u;
    memcpy(&u, &f, sizeof u);
    return (int32_t)(u & 0x7FFFFFFFu);
}

static inline float bits_mag(int32_t b)
{
    float f;
    memcpy(&f, &b, sizeof f);
    return f;
}

/* One sample into lane j: the peak as a pattern, the square as a float.
 * The value is floored first, so that a * a cannot underflow. */
#define METER_LANE(j, sample)                                           \
    do {                                                                \
        int32_t u_ = mag_bits(sample);                                  \
        u_ &= -(int32_t)(u_ >= floor_bits);                             \
        pk[j] = pk[j] > u_ ? pk[j] : u_;                                \
        const float a_ = bits_mag(u_);                                  \
        sq[j] += a_ * a_;                                               \
    } while (0)

static void meter_finish(meter *mt, const float *x, uint32_t n, const int32_t *pk,
                         const float *sq)
{
    int32_t top = 0;
    float sum = 0.0f;
    for (uint32_t j = 0; j < LANES; j++) {
        if (pk[j] > top) top = pk[j];
        sum += sq[j];
    }
    const float peak = bits_mag(top);
    if (peak > mt->peak) mt->peak = peak;
    mt->sumsq += (double)sum;
    if (peak > 1.0f) {   /* rare: count the samples beyond full scale */
        uint32_t over = 0;
        for (uint32_t i = 0; i < n; i++) over += fabsf(x[i]) > 1.0f ? 1u : 0u;
        mt->clip += over;
    }
}

/* Adds n samples to a meter.  LANES independent partial results, so the
 * loop has no dependency from one sample to the next.  The samples are
 * finite: they come out of the mixer's own arithmetic. */
static void meter_acc(meter *mt, const float *x, uint32_t n)
{
    const int32_t floor_bits = mag_bits(BM_MIX_FLOOR);
    int32_t pk[LANES] = { 0 };
    float sq[LANES] = { 0 };
    uint32_t i = 0;
    for (; i + LANES <= n; i += LANES)
        for (uint32_t j = 0; j < LANES; j++) METER_LANE(j, x[i + j]);
    for (uint32_t j = 0; i < n; i++, j++) METER_LANE(j, x[i]);
    meter_finish(mt, x, n, pk, sq);
}

/* A track's input: d = sane(s), metered on the way. */
static void input_copy(float *restrict d, const float *restrict s, uint32_t n, meter *mt)
{
    const int32_t floor_bits = mag_bits(BM_MIX_FLOOR);
    int32_t pk[LANES] = { 0 };
    float sq[LANES] = { 0 };
    uint32_t i = 0;
    for (; i + LANES <= n; i += LANES)
        for (uint32_t j = 0; j < LANES; j++) {
            const float v = sane(s[i + j]);
            d[i + j] = v;
            METER_LANE(j, v);
        }
    for (uint32_t j = 0; i < n; i++, j++) {
        const float v = sane(s[i]);
        d[i] = v;
        METER_LANE(j, v);
    }
    meter_finish(mt, d, n, pk, sq);
}

static void meter_take(meter *mt, double inv_frames, float *peak, float *rms, uint32_t *clip)
{
    *peak = mt->peak;
    *rms = (float)sqrt(mt->sumsq * inv_frames);
    *clip = mt->clip;
    mt->peak = 0.0f;
    mt->sumsq = 0.0;
    mt->clip = 0;
}

/* ------------------------------------------------------------------------
 * Strips
 * --------------------------------------------------------------------- */

typedef struct track {
    uint8_t  state;                    /* ST_* */
    uint8_t  channels;                 /* 1 or 2 */
    uint8_t  group;                    /* bus slot of its group, or NO_GROUP */
    bool     mute, solo, to_master;
    bool     send_pre[BM_MAX_BUSES];
    bool     moving;                   /* any coefficient is on a ramp */
    uint32_t send_live;                /* bit k: something reaches bus k */
    uint32_t grp_live;                 /* bit k: its output reaches group k */
    /* the parameters as linear gains */
    float    pan;                      /* the position, for a change of channels */
    float    fader, pan_l, pan_r;
    float    send_gain[BM_MAX_BUSES];
    /* the paths */
    coef     dir[2];                   /* source side -> post-fader output */
    coef     to_mst;                   /* post-fader output -> master sum */
    coef     to_grp[BM_MAX_BUSES];     /* post-fader output -> group k's sum */
    coef     send[BM_MAX_BUSES][2];    /* source side -> bus side */
    bm_insert_chain chain;
    uint8_t  fx_ch[BM_MAX_INSERTS];    /* channels when the slot got its processor */
    uint64_t key_dst[KEY_WORDS];         /* bit d: it keys insert slot d (KEY_*) */
    meter    in[2], out[2];
} track;

typedef struct bus {
    uint8_t state;
    bool    group;                     /* a group: fed by its members, not by sends */
    bool    mute, solo;
    bool    moving;
    float   fader, bal_l, bal_r;
    coef    out[2];                    /* bus side -> master sum */
    bm_insert_chain chain;
    meter   mt[2];
} bus;

typedef struct insert_watch {
    const bm_insert_chain *chain;
    uint32_t slot;
    uint64_t stream;
    bm_insert_meter_sample sample;
} insert_watch;

struct bm_mixer {
    bm_mixer_config cfg;
    int32_t ramp, ramp_fast;           /* frames */

    track trk[BM_MAX_TRACKS];
    bus   bus[BM_MAX_BUSES];
    struct {
        float fader;
        bool  mute;
        coef  out;
        bm_insert_chain chain;
        meter mt[2];
    } mst;

    /* any_track_solo: a track that is soloed, or in a group that is */
    bool     any_track_solo, any_bus_solo;
    uint32_t bus_mask;                 /* bit k: bus k is not ST_OFF */

    /* side-chains, per keyable insert slot (KEY_*) */
    uint32_t key[KEY_SLOTS];           /* track slot, BM_KEY_SELF or BM_KEY_SILENT */
    uint8_t  key_ch[KEY_SLOTS];        /* channels in kbuf this segment */
    uint64_t keyed[KEY_WORDS];         /* bit d: key[d] is not BM_KEY_SELF */

    /* stamped changes waiting for their sample, in frame order */
    bm_ctl_msg  pend[BM_MIX_MAX_TIMED];
    uint32_t    pend_head, pend_n;
    uint64_t    pend_overflows;
    bm_frames_t next_frame;            /* first frame not processed yet */

    insert_watch watch[BM_INSERT_METER_WATCHES];
    uint32_t watching;                 /* bit i: watch i has a chain */
    uint64_t meter_frames;             /* since the last collect */

    /* scratch, block_frames samples each */
    float *mem;
    float *tin[2];                     /* the track being mixed: its source */
    float *tout[2];                    /* ... and its post-fader output */
    float *bsum[BM_MAX_BUSES][2];
    float *msum[2];
    float *kbuf[KEY_SLOTS][2];         /* the key of each keyable slot */
};

void bm_mixer_pan_gains(uint32_t channels, float pan, float *left, float *right)
{
    if (!(pan >= -1.0f)) pan = -1.0f;   /* also NaN */
    if (pan > 1.0f) pan = 1.0f;
    if (channels == 1) {
        /* Constant power.  The ends and the centre are exact. */
        if (pan == -1.0f) {
            *left = 1.0f;
            *right = 0.0f;
        } else if (pan == 1.0f) {
            *left = 0.0f;
            *right = 1.0f;
        } else if (pan == 0.0f) {
            *left = *right = SQRT1_2;
        } else {
            const double th = ((double)pan + 1.0) * PI_4;
            *left = (float)cos(th);
            *right = (float)sin(th);
        }
    } else {
        /* Balance: the far side goes down linearly, the near side stays. */
        *left = pan > 0.0f ? 1.0f - pan : 1.0f;
        *right = pan < 0.0f ? 1.0f + pan : 1.0f;
    }
}

/* A track's slots that run: occupied, not bypassed, and prepared for the
 * channel count the track has (a processor installed before a change
 * between mono and stereo waits for its replacement). */
static bool track_fx_runs(const track *t, uint32_t i)
{
    const bm_insert_slot *sl = &t->chain.slot[i];
    return sl->proc && !sl->bypass && t->fx_ch[i] == t->channels;
}

static bool track_fx_active(const track *t)
{
    for (uint32_t i = 0; i < BM_MAX_INSERTS; i++)
        if (track_fx_runs(t, i)) return true;
    return false;
}

/* The only metered processing call. Multiple viewers of the same slot
 * share one DSP pass, but keep independent window/selection state. */
static void run_insert(bm_mixer *m, const bm_insert_chain *chain, uint32_t slot,
                       bm_processor *p, bm_sample_t *const *io, uint32_t ch,
                       const bm_sample_t *const *key, uint32_t kch, uint32_t n)
{
    uint32_t matches = 0;
    if (m->watching && p->vt->process_metered) {
        for (uint32_t i = 0; i < BM_INSERT_METER_WATCHES; i++)
            if (m->watch[i].chain == chain && m->watch[i].slot == slot) matches |= 1u << i;
    }
    if (!matches) {
        if (kch) p->vt->process_keyed(p, io, ch, key, kch, n);
        else p->vt->process(p, io, ch, n);
        return;
    }
    bm_dynamics_meter sample;
    p->vt->process_metered(p, io, ch, key, kch, n, &sample);
    for (uint32_t i = 0; i < BM_INSERT_METER_WATCHES; i++) {
        if (!(matches & (1u << i))) continue;
        insert_watch *w = &m->watch[i];
        bm_dynamics_meter *d = &w->sample.meter;
        if (!w->sample.stream) *d = sample;
        else {
            if (sample.input > d->input) d->input = sample.input;
            if (sample.output > d->output) d->output = sample.output;
            if (sample.detector > d->detector) d->detector = sample.detector;
            if (sample.min_gain < d->min_gain) d->min_gain = sample.min_gain;
        }
        w->sample.stream = w->stream;
    }
}

static void track_fx_process(bm_mixer *m, track *t, bm_sample_t *const *io, uint32_t n)
{
    for (uint32_t i = 0; i < BM_MAX_INSERTS; i++)
        if (track_fx_runs(t, i)) {
            bm_processor *p = t->chain.slot[i].proc;
            run_insert(m, &t->chain, i, p, io, t->channels, NULL, 0, n);
        }
}

/* ---- coefficients from parameters ------------------------------------- */

/* Whether the track is soloed for the solo rules: by its own switch or by
 * its group's (a soloed group solos its members). */
static inline bool track_soloed(const bm_mixer *m, const track *t)
{
    return t->solo || (t->group != NO_GROUP && m->bus[t->group].solo);
}

static void track_update(bm_mixer *m, track *t, int32_t len)
{
    const bool on = t->state == ST_ON;
    const bool any_solo = m->any_track_solo || m->any_bus_solo;
    const bool soloed = track_soloed(m, t);
    /* A strip's own solo overrides its mute: soloed, it is heard; unsoloed,
     * the mute holds again.  Its group's solo does not unmute it. */
    const bool open = on && (!t->mute || t->solo);
    const float direct = (open && (!any_solo || soloed)) ? t->fader : 0.0f;
    bool moving = false;

    /* The switches to the master and to the groups, alone: a strip that
     * comes or goes fades on `dir`.  While nothing comes out of the strip
     * (new, muted, fader off) they are thrown unheard; ramping them would
     * let a strip that is just fading in be heard through a switch that is
     * on its way to off.  The output goes to one place: from one to the
     * other it crosses over on the ramps. */
    const float main_on = t->to_master ? 1.0f : 0.0f;
    const float to_mst = t->group == NO_GROUP ? main_on : 0.0f;
    const bool quiet = coef_now(&t->dir[0]) == 0.0f && coef_now(&t->dir[1]) == 0.0f;
    if (quiet) {
        memset(&t->to_mst, 0, sizeof t->to_mst);
        t->to_mst.target = to_mst;
    } else {
        moving |= coef_set(&t->to_mst, to_mst, len);
    }
    uint32_t glive = 0;
    for (uint32_t k = 0; k < BM_MAX_BUSES; k++) {
        coef *g = &t->to_grp[k];
        const float want = t->group == k ? main_on : 0.0f;
        if (quiet || m->bus[k].state == ST_OFF) {
            memset(g, 0, sizeof *g);
            g->target = m->bus[k].state == ST_OFF ? 0.0f : want;
        } else {
            moving |= coef_set(g, want, len);
        }
        if (!coef_silent(g)) glive |= 1u << k;
    }
    t->grp_live = glive;
    moving |= coef_set(&t->dir[0], coef_floor(direct * t->pan_l), len);
    moving |= coef_set(&t->dir[1], coef_floor(direct * t->pan_r), len);

    uint32_t live = 0;
    for (uint32_t k = 0; k < BM_MAX_BUSES; k++) {
        /* A bus that is fading out keeps its sends: it fades by itself.
         * Nothing is sent to a group. */
        const bus *b = &m->bus[k];
        const bool pass = open && b->state != ST_OFF && !b->group &&
                          (!any_solo || soloed || b->solo);
        const float s = pass ? t->send_gain[k] : 0.0f;
        float l, r;
        if (t->send_pre[k]) {
            /* before the fader, at centre pan */
            l = r = t->channels == 1 ? s * SQRT1_2 : s;
        } else {
            l = s * t->fader * t->pan_l;
            r = s * t->fader * t->pan_r;
        }
        coef *c = t->send[k];
        if (b->state == ST_OFF) {
            /* nobody listens: no need to ramp */
            memset(c, 0, 2 * sizeof *c);
            continue;
        }
        moving |= coef_set(&c[0], coef_floor(l), len);
        moving |= coef_set(&c[1], coef_floor(r), len);
        if (!coef_silent(&c[0]) || !coef_silent(&c[1])) live |= 1u << k;
    }
    t->send_live = live;
    t->moving = moving;
}

static void bus_update(bm_mixer *m, bus *b, int32_t len)
{
    const bool any_solo = m->any_track_solo || m->any_bus_solo;
    const bool open = b->state == ST_ON && (!b->mute || b->solo) &&
                      (!any_solo || b->solo || m->any_track_solo);
    const float g = open ? b->fader : 0.0f;
    bool moving = false;
    moving |= coef_set(&b->out[0], coef_floor(g * b->bal_l), len);
    moving |= coef_set(&b->out[1], coef_floor(g * b->bal_r), len);
    b->moving = moving;
}

static void master_update(bm_mixer *m, int32_t len)
{
    coef_set(&m->mst.out, m->mst.mute ? 0.0f : coef_floor(m->mst.fader), len);
}

static void update_all(bm_mixer *m, int32_t len)
{
    for (uint32_t i = 0; i < BM_MAX_TRACKS; i++)
        if (m->trk[i].state != ST_OFF) track_update(m, &m->trk[i], len);
    for (uint32_t k = 0; k < BM_MAX_BUSES; k++)
        if (m->bus[k].state != ST_OFF) bus_update(m, &m->bus[k], len);
}

/* Counted afresh every time: there is no solo counter to get out of step. */
static void solo_refresh(bm_mixer *m)
{
    bool ts = false, bs = false;
    for (uint32_t i = 0; i < BM_MAX_TRACKS; i++)
        ts |= m->trk[i].state == ST_ON && track_soloed(m, &m->trk[i]);
    for (uint32_t k = 0; k < BM_MAX_BUSES; k++)
        bs |= m->bus[k].state == ST_ON && m->bus[k].solo;
    m->any_track_solo = ts;
    m->any_bus_solo = bs;
}

/* ---- strips switched on and off --------------------------------------- */

static void track_defaults(track *t)
{
    t->mute = t->solo = false;
    t->to_master = true;
    t->group = NO_GROUP;
    t->fader = 1.0f;
    t->pan = 0.0f;
    for (uint32_t k = 0; k < BM_MAX_BUSES; k++) {
        t->send_pre[k] = false;
        t->send_gain[k] = 0.0f;
    }
}

static void track_config(bm_mixer *m, uint32_t slot, uint32_t channels)
{
    track *t = &m->trk[slot];
    if (channels > BM_MAX_TRACK_CHANNELS) channels = 0;

    if (channels == 0) {
        if (t->state != ST_ON) return;
        const bool was_solo = track_soloed(m, t);
        t->state = ST_CLOSING;
        t->solo = false;
        if (was_solo) {
            solo_refresh(m);
            update_all(m, m->ramp_fast);
        } else {
            track_update(m, t, m->ramp_fast);
        }
        return;
    }
    if (t->state == ST_ON) {
        if (t->channels == channels) return;       /* a re-sync: nothing new */
        /* mono <-> stereo: same values, another pan law */
        t->channels = (uint8_t)channels;
        bm_mixer_pan_gains(channels, t->pan, &t->pan_l, &t->pan_r);
        track_update(m, t, m->ramp_fast);
        return;
    }
    /* A new strip.  From off its gains start at 0; one that was still
     * fading out goes on from where its gains are. */
    t->state = ST_ON;
    t->channels = (uint8_t)channels;
    track_defaults(t);
    bm_mixer_pan_gains(channels, 0.0f, &t->pan_l, &t->pan_r);
    track_update(m, t, m->ramp_fast);
}

/* The sends to a bus slot end with the bus: whoever uses the slot next
 * starts with all of them off and post-fader. */
static void bus_forget_sends(bm_mixer *m, uint32_t slot)
{
    for (uint32_t i = 0; i < BM_MAX_TRACKS; i++) {
        m->trk[i].send_gain[slot] = 0.0f;
        m->trk[i].send_pre[slot] = false;
    }
}

/* A group that goes, or stops being one: its members go to the master. */
static void group_release(bm_mixer *m, uint32_t slot)
{
    for (uint32_t i = 0; i < BM_MAX_TRACKS; i++)
        if (m->trk[i].group == slot) m->trk[i].group = NO_GROUP;
}

static void bus_config(bm_mixer *m, uint32_t slot, bool on, bool group)
{
    bus *b = &m->bus[slot];
    if (on) {
        if (b->state == ST_ON) {
            if (b->group == group) return;
            /* The same slot in another role (a restored mix): a group has
             * no sends, a bus no members. */
            b->group = group;
            if (group) bus_forget_sends(m, slot);
            else group_release(m, slot);
            solo_refresh(m);
            update_all(m, m->ramp_fast);
            return;
        }
        if (b->state == ST_CLOSING) bus_forget_sends(m, slot);   /* it never got to off */
        group_release(m, slot);
        b->state = ST_ON;
        b->group = group;
        b->mute = b->solo = false;
        b->fader = 1.0f;
        b->bal_l = b->bal_r = 1.0f;
        m->bus_mask |= 1u << slot;
        bus_update(m, b, m->ramp_fast);
        /* the tracks' sends to it open (those set while it was away) */
        for (uint32_t i = 0; i < BM_MAX_TRACKS; i++)
            if (m->trk[i].state != ST_OFF) track_update(m, &m->trk[i], m->ramp_fast);
        return;
    }
    if (b->state != ST_ON) return;
    /* Fades out on its own gain; mix_segment switches it off at the end.
     * The members of a group cross over to the master meanwhile. */
    b->state = ST_CLOSING;
    b->solo = false;
    group_release(m, slot);
    solo_refresh(m);
    update_all(m, m->ramp_fast);
}

/* Where a track's main output goes (BM_CTL_TRACK_OUTPUT). */
static void track_output(bm_mixer *m, uint32_t slot, uint32_t group)
{
    track *t = &m->trk[slot];
    if (t->state != ST_ON) return;
    const uint8_t g = group < BM_MAX_BUSES && m->bus[group].state == ST_ON && m->bus[group].group
                          ? (uint8_t)group : (uint8_t)NO_GROUP;
    if (t->group == g) return;
    t->group = g;
    /* Its own paths cross over like a switch of to_master.  A group that is
     * soloed solos it: the others may hear of that too (their targets
     * change; this track's are set, and its ramps go on). */
    const bool ts = m->any_track_solo, bs = m->any_bus_solo;
    solo_refresh(m);
    track_update(m, t, m->ramp);
    if (ts != m->any_track_solo || bs != m->any_bus_solo) update_all(m, m->ramp_fast);
}

/* ---- parameters -------------------------------------------------------- */

static void apply_param(bm_mixer *m, const bm_ctl_msg *msg)
{
    const bm_param p = (bm_param)msg->param;
    const float v = bm_param_clamp(p, msg->value.f);
    const bool sw = v >= 0.5f;

    switch (msg->strip_kind) {
    case BM_STRIP_TRACK: {
        if (msg->strip >= BM_MAX_TRACKS) return;
        track *t = &m->trk[msg->strip];
        if (t->state != ST_ON) return;
        switch (p) {
        case BM_PARAM_GAIN:
            t->fader = bm_db_to_gain(v);
            track_update(m, t, m->ramp);
            break;
        case BM_PARAM_PAN:
            t->pan = v;
            bm_mixer_pan_gains(t->channels, v, &t->pan_l, &t->pan_r);
            track_update(m, t, m->ramp);
            break;
        case BM_PARAM_MUTE:
            t->mute = sw;
            track_update(m, t, m->ramp_fast);
            break;
        case BM_PARAM_SOLO:
            if (t->solo == sw) break;
            t->solo = sw;
            solo_refresh(m);
            update_all(m, m->ramp_fast);
            break;
        case BM_PARAM_SEND:
            if (msg->index >= BM_MAX_BUSES) return;
            t->send_gain[msg->index] = bm_db_to_gain(v);
            track_update(m, t, m->ramp);
            break;
        case BM_PARAM_SEND_PRE:
            if (msg->index >= BM_MAX_BUSES) return;
            t->send_pre[msg->index] = sw;
            track_update(m, t, m->ramp);
            break;
        case BM_PARAM_TO_MASTER:
            t->to_master = sw;
            track_update(m, t, m->ramp);
            break;
        default:
            break;   /* SOURCE and REC_ARM are the engine's */
        }
        break;
    }
    case BM_STRIP_BUS: {
        if (msg->strip >= BM_MAX_BUSES) return;
        bus *b = &m->bus[msg->strip];
        if (b->state != ST_ON) return;
        switch (p) {
        case BM_PARAM_GAIN:
            b->fader = bm_db_to_gain(v);
            bus_update(m, b, m->ramp);
            break;
        case BM_PARAM_PAN:
            bm_mixer_pan_gains(2, v, &b->bal_l, &b->bal_r);
            bus_update(m, b, m->ramp);
            break;
        case BM_PARAM_MUTE:
            b->mute = sw;
            bus_update(m, b, m->ramp_fast);
            break;
        case BM_PARAM_SOLO:
            if (b->solo == sw) break;
            b->solo = sw;
            solo_refresh(m);
            update_all(m, m->ramp_fast);
            break;
        default:
            break;
        }
        break;
    }
    case BM_STRIP_MASTER:
        if (p == BM_PARAM_GAIN) {
            m->mst.fader = bm_db_to_gain(v);
            master_update(m, m->ramp);
        } else if (p == BM_PARAM_MUTE) {
            m->mst.mute = sw;
            master_update(m, m->ramp_fast);
        }
        break;
    default:
        break;
    }
}

/* ---- stamped changes --------------------------------------------------- */

static inline bm_ctl_msg *pend_at(bm_mixer *m, uint32_t i)
{
    return &m->pend[(m->pend_head + i) % BM_MIX_MAX_TIMED];
}

/* Keeps the queue in frame order; changes for the same frame stay in the
 * order they came.  They normally arrive in order, so nothing moves. */
static void pend_insert(bm_mixer *m, const bm_ctl_msg *msg)
{
    uint32_t i = m->pend_n;
    while (i > 0 && pend_at(m, i - 1)->frame > msg->frame) {
        *pend_at(m, i) = *pend_at(m, i - 1);
        i--;
    }
    *pend_at(m, i) = *msg;
    m->pend_n++;
}

static inline void pend_pop(bm_mixer *m)
{
    m->pend_head = (m->pend_head + 1) % BM_MIX_MAX_TIMED;
    m->pend_n--;
}

/* ------------------------------------------------------------------------
 * Life cycle
 * --------------------------------------------------------------------- */

bm_mixer *bm_mixer_create(const bm_mixer_config *cfg)
{
    if (!cfg || cfg->block_frames == 0 || cfg->block_frames > BM_MAX_BLOCK ||
        cfg->sample_rate == 0)
        return NULL;
    bm_mixer *m = malloc(sizeof *m);
    if (!m) return NULL;
    memset(m, 0, sizeof *m);
    bm_mem_touch(m, sizeof *m);         /* the memset may have become a calloc */
    m->cfg = *cfg;

    const size_t n = cfg->block_frames;
    const size_t bufs = 4 + 2 * BM_MAX_BUSES + 2 + 2 * KEY_SLOTS;
    m->mem = malloc(bufs * n * sizeof *m->mem);
    if (!m->mem) {
        free(m);
        return NULL;
    }
    memset(m->mem, 0, bufs * n * sizeof *m->mem);
    bm_mem_touch(m->mem, bufs * n * sizeof *m->mem);
    float *p = m->mem;
    for (uint32_t s = 0; s < 2; s++, p += n) m->tin[s] = p;
    for (uint32_t s = 0; s < 2; s++, p += n) m->tout[s] = p;
    for (uint32_t k = 0; k < BM_MAX_BUSES; k++)
        for (uint32_t s = 0; s < 2; s++, p += n) m->bsum[k][s] = p;
    for (uint32_t s = 0; s < 2; s++, p += n) m->msum[s] = p;
    for (uint32_t d = 0; d < KEY_SLOTS; d++) {
        for (uint32_t s = 0; s < 2; s++, p += n) m->kbuf[d][s] = p;
        m->key[d] = BM_KEY_SELF;
        m->key_ch[d] = 1;
    }

    const uint64_t rate = cfg->sample_rate;
    m->ramp = (int32_t)(rate * BM_MIX_RAMP_MS / 1000u);
    m->ramp_fast = (int32_t)(rate * BM_MIX_RAMP_FAST_MS / 1000u);
    if (m->ramp < 1) m->ramp = 1;
    if (m->ramp_fast < 1) m->ramp_fast = 1;

    for (uint32_t i = 0; i < BM_MAX_TRACKS; i++) {
        track *t = &m->trk[i];
        t->channels = 1;
        track_defaults(t);
        bm_mixer_pan_gains(1, 0.0f, &t->pan_l, &t->pan_r);
        bm_insert_chain_init(&t->chain);
    }
    for (uint32_t k = 0; k < BM_MAX_BUSES; k++) {
        bus *b = &m->bus[k];
        b->fader = b->bal_l = b->bal_r = 1.0f;
        bm_insert_chain_init(&b->chain);
    }
    bm_insert_chain_init(&m->mst.chain);
    /* The master starts silent and opens to 0 dB, or to wherever the
     * messages before the first block send it.  Starting open, a session
     * whose master is down or muted would be heard for the length of the
     * ramp that closes it. */
    m->mst.fader = 1.0f;
    master_update(m, m->ramp);
    return m;
}

void bm_mixer_destroy(bm_mixer *m)
{
    if (!m) return;
    free(m->mem);
    free(m);
}

uint32_t bm_mixer_ramp_frames(const bm_mixer *m, bm_param param)
{
    return (uint32_t)((param == BM_PARAM_MUTE || param == BM_PARAM_SOLO) ? m->ramp_fast
                                                                         : m->ramp);
}

bool bm_mixer_rt_settled(const bm_mixer *m)
{
    if (m->pend_n || coef_moving(&m->mst.out)) return false;
    for (uint32_t i = 0; i < BM_MAX_TRACKS; i++)
        if (m->trk[i].state != ST_OFF && (m->trk[i].moving || m->trk[i].state == ST_CLOSING))
            return false;
    for (uint32_t k = 0; k < BM_MAX_BUSES; k++)
        if (m->bus[k].state != ST_OFF && (m->bus[k].moving || m->bus[k].state == ST_CLOSING))
            return false;
    return true;
}

uint64_t bm_mixer_timed_overflows(const bm_mixer *m)
{
    return m->pend_overflows;
}

/* ------------------------------------------------------------------------
 * Realtime entry points
 * --------------------------------------------------------------------- */

static bm_insert_chain *chain_of(bm_mixer *m, const bm_ctl_msg *msg)
{
    switch (msg->strip_kind) {
    case BM_STRIP_TRACK:
        return msg->strip < BM_MAX_TRACKS ? &m->trk[msg->strip].chain : NULL;
    case BM_STRIP_BUS:
        return msg->strip < BM_MAX_BUSES ? &m->bus[msg->strip].chain : NULL;
    case BM_STRIP_MASTER:
        return &m->mst.chain;
    default:
        return NULL;
    }
}

/* Stop publishing under the old watch cookie before the audio path changes.
 * The app queues a new watch after the edit. This also discards a partial
 * window if the edit landed after the server last reconciled its watches. */
static void watch_invalidate(bm_mixer *m, const bm_insert_chain *chain, uint32_t slot)
{
    if (!m->watching || !chain) return;
    for (uint32_t i = 0; i < BM_INSERT_METER_WATCHES; i++) {
        if (m->watch[i].chain == chain && m->watch[i].slot == slot) {
            m->watch[i] = (insert_watch){ 0 };
            m->watching &= ~(1u << i);
        }
    }
}

/* The keyable slot a message is about: KEY_SLOTS for none (a track, a
 * strip or slot out of range). */
static uint32_t key_slot_of(const bm_ctl_msg *msg)
{
    if (msg->index >= BM_MAX_INSERTS) return KEY_SLOTS;
    if (msg->strip_kind == BM_STRIP_BUS && msg->strip < BM_MAX_BUSES)
        return (uint32_t)msg->strip * BM_MAX_INSERTS + msg->index;
    if (msg->strip_kind == BM_STRIP_MASTER) return KEY_MASTER0 + msg->index;
    return KEY_SLOTS;
}

/* Slot d listens to `src` (a track slot, BM_KEY_SELF or BM_KEY_SILENT). */
static void key_assign(bm_mixer *m, uint32_t d, uint32_t src)
{
    const uint32_t word = d / 64u;
    const uint64_t bit = UINT64_C(1) << (d % 64u);
    if (m->key[d] < BM_MAX_TRACKS) m->trk[m->key[d]].key_dst[word] &= ~bit;
    m->key[d] = src;
    if (src < BM_MAX_TRACKS) m->trk[src].key_dst[word] |= bit;
    if (src == BM_KEY_SELF) m->keyed[word] &= ~bit;
    else m->keyed[word] |= bit;
}

void *bm_mixer_rt_apply(bm_mixer *m, const bm_ctl_msg *msg)
{
    switch (msg->type) {
    case BM_CTL_PARAM: {
        const bool later = msg->frame != BM_FRAME_NOW && msg->frame > m->next_frame;
        if (!later && m->pend_n == 0) {
            apply_param(m, msg);
            break;
        }
        /* Not due yet, or others are waiting: it takes its place in the
         * line, so that changes always happen in frame order and, on the
         * same frame, in the order they came.  "Now" is the next block's
         * first frame. */
        if (m->pend_n == BM_MIX_MAX_TIMED) {
            apply_param(m, pend_at(m, 0));      /* full: the one due first goes early */
            pend_pop(m);
            m->pend_overflows++;
        }
        bm_ctl_msg q = *msg;
        if (!later) q.frame = m->next_frame;
        pend_insert(m, &q);
        break;
    }

    case BM_CTL_TRACK_CONFIG:
        if (msg->strip < BM_MAX_TRACKS) track_config(m, msg->strip, msg->value.u);
        break;

    case BM_CTL_BUS_CONFIG:
        if (msg->strip < BM_MAX_BUSES)
            bus_config(m, msg->strip, msg->value.u != 0, msg->value.u == BM_BUS_CONFIG_GROUP);
        break;

    case BM_CTL_TRACK_OUTPUT:
        if (msg->strip < BM_MAX_TRACKS) track_output(m, msg->strip, msg->value.u);
        break;

    case BM_CTL_INSERT_WATCH: {
        const uint32_t i = msg->aux;
        if (i >= BM_INSERT_METER_WATCHES) break;
        const bm_insert_chain *chain = msg->data.u64 && msg->index < BM_MAX_INSERTS
                                    ? chain_of(m, msg) : NULL;
        m->watch[i] = (insert_watch){ .chain = chain, .slot = msg->index, .stream = msg->data.u64 };
        if (chain) m->watching |= 1u << i;
        else m->watching &= ~(1u << i);
        break;
    }

    case BM_CTL_INSERT_SET: {
        bm_insert_chain *c = chain_of(m, msg);
        if (!c || msg->index >= BM_MAX_INSERTS) return msg->data.ptr;
        if (msg->strip_kind == BM_STRIP_TRACK) m->trk[msg->strip].fx_ch[msg->index] = m->trk[msg->strip].channels;
        watch_invalidate(m, c, msg->index);
        /* A new processor starts by listening to itself. */
        const uint32_t d = key_slot_of(msg);
        if (d < KEY_SLOTS) key_assign(m, d, BM_KEY_SELF);
        return bm_insert_chain_set(c, msg->index, msg->data.ptr);
    }

    case BM_CTL_INSERT_KEY: {
        const uint32_t d = key_slot_of(msg);
        const uint32_t src = msg->value.u;
        if (d < KEY_SLOTS && m->key[d] != src &&
            (src < BM_MAX_TRACKS || src == BM_KEY_SELF || src == BM_KEY_SILENT)) {
            watch_invalidate(m, chain_of(m, msg), msg->index);
            key_assign(m, d, src);
        }
        break;
    }

    case BM_CTL_INSERT_BYPASS: {
        bm_insert_chain *c = chain_of(m, msg);
        const bool bypass = msg->value.u != 0;
        if (c && msg->index < BM_MAX_INSERTS && c->slot[msg->index].bypass != bypass) {
            watch_invalidate(m, c, msg->index);
            bm_insert_chain_bypass(c, msg->index, bypass);
        }
        break;
    }

    case BM_CTL_INSERT_PARAM: {
        bm_insert_chain *c = chain_of(m, msg);
        if (c) bm_insert_chain_set_param(c, msg->index, msg->aux, msg->value.f);
        break;
    }

    default:
        break;
    }
    return NULL;
}

/* The ramps of a track move on by n samples. */
static void track_advance(bm_mixer *m, track *t, uint32_t n)
{
    if (!t->moving) return;
    bool moving = false;
    moving |= coef_advance(&t->dir[0], n);
    moving |= coef_advance(&t->dir[1], n);
    moving |= coef_advance(&t->to_mst, n);
    uint32_t live = 0, glive = 0;
    for (uint32_t k = 0; k < BM_MAX_BUSES; k++) {
        coef *c = t->send[k];
        moving |= coef_advance(&c[0], n);
        moving |= coef_advance(&c[1], n);
        if (!coef_silent(&c[0]) || !coef_silent(&c[1])) live |= 1u << k;
        moving |= coef_advance(&t->to_grp[k], n);
        if (!coef_silent(&t->to_grp[k])) glive |= 1u << k;
    }
    t->send_live = live & m->bus_mask;
    t->grp_live = glive & m->bus_mask;
    t->moving = moving;
}

static void mix_track(bm_mixer *m, track *t, const bm_sample_t *const *src,
                      uint32_t off, uint32_t n)
{
    const uint32_t nch = t->channels;
    bool have = false;
    for (uint32_t c = 0; c < nch; c++) have |= src[c] != NULL;

    /* Nothing comes in and no insert could make a sound of its own: the
     * strip is silent, only its ramps move. */
    const bool fx = track_fx_active(t);
    if (!have && !fx) return;

    for (uint32_t c = 0; c < nch; c++) {
        if (src[c]) input_copy(m->tin[c], src[c] + off, n, &t->in[c]);
        else memset(m->tin[c], 0, (size_t)n * sizeof(float));
    }
    if (fx) {
        track_fx_process(m, t, m->tin, n);
        for (uint32_t c = 0; c < nch; c++) k_sanitize(m->tin[c], n);
    }

    /* What it keys hears it here: after its inserts, before anything that
     * decides whether it is heard. */
    for (uint32_t w = 0; w < KEY_WORDS; w++) {
        for (uint64_t dst = t->key_dst[w]; dst; dst &= dst - 1) {
            uint32_t bit = 0;
            while (!((dst >> bit) & 1u)) bit++;
            const uint32_t d = w * 64u + bit;
            for (uint32_t c = 0; c < nch; c++) memcpy(m->kbuf[d][c], m->tin[c], (size_t)n * sizeof(float));
            m->key_ch[d] = (uint8_t)nch;
        }
    }

    /* A mono track feeds both sides from its one channel. */
    const float *const x[2] = { m->tin[0], nch == 2 ? m->tin[1] : m->tin[0] };

    for (uint32_t s = 0; s < 2; s++) {
        const coef *d = &t->dir[s];
        if (coef_silent(d)) continue;
        path_set(m->tout[s], x[s], d, n);
        meter_acc(&t->out[s], m->tout[s], n);
        if (!coef_silent(&t->to_mst)) path_add(m->msum[s], m->tout[s], &t->to_mst, n);
        for (uint32_t live = t->grp_live; live; live &= live - 1) {
            uint32_t k = 0;
            while (!((live >> k) & 1u)) k++;
            path_add(m->bsum[k][s], m->tout[s], &t->to_grp[k], n);
        }
    }

    for (uint32_t live = t->send_live; live; live &= live - 1) {
        uint32_t k = 0;
        while (!((live >> k) & 1u)) k++;
        for (uint32_t s = 0; s < 2; s++) {
            const coef *c = &t->send[k][s];
            if (!coef_silent(c)) path_add(m->bsum[k][s], x[s], c, n);
        }
    }
}

/* The inserts of a bus or the master (starting at keyable slot d0), in
 * order, in place: a keyed slot whose processor has a side-chain input
 * listens to its key. */
static void chain_run(bm_mixer *m, bm_insert_chain *c, uint32_t d0, bm_sample_t *const *io,
                      uint32_t n)
{
    for (uint32_t i = 0; i < BM_MAX_INSERTS; i++) {
        bm_processor *p = c->slot[i].proc;
        if (!p || c->slot[i].bypass) continue;
        const uint32_t d = d0 + i;
        if (m->key[d] != BM_KEY_SELF && p->vt->process_keyed) {
            const bm_sample_t *const key[2] = { m->kbuf[d][0], m->kbuf[d][1] };
            run_insert(m, c, i, p, io, 2, key, m->key_ch[d], n);
        } else {
            run_insert(m, c, i, p, io, 2, NULL, 0, n);
        }
    }
}

static void mix_bus(bm_mixer *m, bus *b, uint32_t k, uint32_t n)
{
    chain_run(m, &b->chain, k * BM_MAX_INSERTS, m->bsum[k], n);
    for (uint32_t s = 0; s < 2; s++) {
        float *x = m->bsum[k][s];
        const coef *c = &b->out[s];
        if (coef_silent(c)) continue;
        k_sanitize(x, n);
        path_scale(x, c, n);
        meter_acc(&b->mt[s], x, n);
        k_add(m->msum[s], x, 1.0f, n);
    }
    if (b->moving) {
        bool moving = false;
        moving |= coef_advance(&b->out[0], n);
        moving |= coef_advance(&b->out[1], n);
        b->moving = moving;
    }
}

/* Mixes frames off .. off + n - 1 of the block with the gains as they are. */
static void mix_segment(bm_mixer *m, const bm_mix_io *io, uint32_t off, uint32_t n)
{
    const size_t bytes = (size_t)n * sizeof(float);
    memset(m->msum[0], 0, bytes);
    memset(m->msum[1], 0, bytes);
    for (uint32_t k = 0; k < BM_MAX_BUSES; k++)
        if (m->bus[k].state != ST_OFF) {
            memset(m->bsum[k][0], 0, bytes);
            memset(m->bsum[k][1], 0, bytes);
        }
    /* A key is silence unless its track has something to give (mix_track
     * copies it in). */
    for (uint32_t w = 0; w < KEY_WORDS; w++) {
        for (uint64_t keyed = m->keyed[w]; keyed; keyed &= keyed - 1) {
            uint32_t bit = 0;
            while (!((keyed >> bit) & 1u)) bit++;
            const uint32_t d = w * 64u + bit;
            memset(m->kbuf[d][0], 0, bytes);
            memset(m->kbuf[d][1], 0, bytes);
            m->key_ch[d] = 1;
        }
    }

    bool closed = false;
    for (uint32_t i = 0; i < BM_MAX_TRACKS; i++) {
        track *t = &m->trk[i];
        if (t->state == ST_OFF) continue;
        mix_track(m, t, io->track_in[i], off, n);
        track_advance(m, t, n);
        if (t->state == ST_CLOSING && !t->moving) {
            t->state = ST_OFF;          /* faded out */
            t->send_live = t->grp_live = 0;
        }
    }
    for (uint32_t k = 0; k < BM_MAX_BUSES; k++) {
        bus *b = &m->bus[k];
        if (b->state == ST_OFF) continue;
        mix_bus(m, b, k, n);
        if (b->state == ST_CLOSING && !b->moving) {
            b->state = ST_OFF;          /* faded out */
            m->bus_mask &= ~(1u << k);
            bus_forget_sends(m, k);
            closed = true;
        }
    }
    if (closed) update_all(m, m->ramp_fast);   /* sends to a bus that is gone */

    chain_run(m, &m->mst.chain, KEY_MASTER0, m->msum, n);
    bm_sample_t *const out[2] = { io->out_left, io->out_right };
    for (uint32_t s = 0; s < 2; s++) {
        float *x = m->msum[s];
        k_sanitize(x, n);
        path_scale(x, &m->mst.out, n);
        meter_acc(&m->mst.mt[s], x, n);
        if (out[s]) memcpy(out[s] + off, x, bytes);
    }
    coef_advance(&m->mst.out, n);
}

void bm_mixer_rt_process(bm_mixer *m, const bm_mix_io *io)
{
    const bm_frames_t f0 = io->frame;
    const uint32_t total = io->nframes;
    uint32_t off = 0;

    while (off < total) {
        const bm_frames_t now = f0 + off;
        while (m->pend_n && pend_at(m, 0)->frame <= now) {
            apply_param(m, pend_at(m, 0));
            pend_pop(m);
        }
        uint32_t n = total - off;
        if (m->pend_n) {
            const bm_frames_t due = pend_at(m, 0)->frame - now;   /* > 0 */
            if (due < n) n = (uint32_t)due;
        }
        if (n > m->cfg.block_frames) n = m->cfg.block_frames;      /* the scratch */
        mix_segment(m, io, off, n);
        off += n;
    }
    m->next_frame = f0 + total;
    m->meter_frames += total;
}

void bm_mixer_rt_collect_meters(bm_mixer *m, bm_meter_snapshot *out)
{
    const double inv = m->meter_frames ? 1.0 / (double)m->meter_frames : 0.0;
    for (uint32_t i = 0; i < BM_MAX_TRACKS; i++) {
        track *t = &m->trk[i];
        for (uint32_t s = 0; s < 2; s++) {
            meter_take(&t->in[s], inv, &out->track_in[i][s], &out->track_in_rms[i][s],
                       &out->track_in_clip[i][s]);
            meter_take(&t->out[s], inv, &out->track_out[i][s], &out->track_out_rms[i][s],
                       &out->track_out_clip[i][s]);
        }
    }
    for (uint32_t k = 0; k < BM_MAX_BUSES; k++)
        for (uint32_t s = 0; s < 2; s++)
            meter_take(&m->bus[k].mt[s], inv, &out->bus_out[k][s], &out->bus_out_rms[k][s],
                       &out->bus_out_clip[k][s]);
    for (uint32_t s = 0; s < 2; s++)
        meter_take(&m->mst.mt[s], inv, &out->master_out[s], &out->master_out_rms[s],
                   &out->master_out_clip[s]);
    for (uint32_t i = 0; i < BM_INSERT_METER_WATCHES; i++) {
        out->insert[i] = m->watch[i].sample;
        m->watch[i].sample.stream = 0;
    }
    m->meter_frames = 0;
}
