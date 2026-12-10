/*
 * mixer.c - the realtime mixing graph (see bm_mixer.h and
 * docs/ARCHITECTURE.md, section 5).
 *
 * How it is built
 *
 * Coefficients.  Every path a signal can take has one gain coefficient:
 * track side -> its post-fader output (2 per track) and its mono
 * post-fader output (2), those outputs -> the master (1) and -> group k (1
 * per group slot), track side -> bus k side (2 per send), bus side -> its
 * post-fader output (2 per bus), that output -> a master side (2) and ->
 * each of its direct outs (1 per out), master (1), the master -> each of
 * its further outputs (1 per output).  A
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
 * track (BM_CTL_INSERT_KEY). The tracks run first; each tapped track copies
 * its post-insert signal once into a scratch buffer shared by all its keyed
 * processors. A key whose track has nothing to give is silent. The keyed
 * processor gets io and key for the very same frames.  The key goes nowhere
 * else: no sum, no meter.  A track never keys a track, so there is no
 * order to work out and no cycle to refuse.
 *
 * Denormals and garbage.  A strip's input (after its inserts) passes
 * through sane(): anything below BM_MIX_FLOOR, above BM_MIX_CEIL or NaN
 * becomes 0.  A coefficient is 0 or at least COEF_FLOOR, at both ends of
 * every ramp (coef_set floors where a restarted ramp starts), so on a
 * ramp it is at least COEF_FLOOR / (ramp length).  Between two sane()
 * points a signal is multiplied by at most two coefficients (a track's
 * output gain and its switch to the master or to its group; a bus's
 * output gain and its way to the master or to a direct out), and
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
 * Width.  A bus or group has one channel or two.  A mono one sums into
 * bsum[k][0] only: a send to it goes there from both sides of the track
 * (a mono track's second side with a gain of 0), a member's main output
 * through a mono output of its own (`dirm`, the fader without the pan).
 * Into the master it goes through `mst`, which holds its pan.
 *
 * Direct outs.  What a bus plays (after `out`) goes to the master through
 * `mst` and to bm_mix_io.bus_out[k][j] through `dir[j]`, each a switch of
 * its own (0 or 1) that changes on a ramp: a bus moved from the master to
 * a direct out crosses over.  The direct outs are added after the master
 * has been written, with the gains the segment was mixed with.  The
 * master's further outputs (`ext[j]`, bm_mix_io.master_out) are the
 * master as it was written, added the same way.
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

/* Track targets use the pre-insert tap to avoid insert dependencies (and cycles).
 * Buses and master keep the post-insert tap. Both are before the fader. */
enum { KEY_PRE, KEY_POST, KEY_TAPS };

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
    coef     trim;                     /* track input gain before the inserts */
    coef     dir[2];                   /* source side -> post-fader output */
    coef     dirm[2];                  /* source side -> mono post-fader output */
    coef     to_mst;                   /* post-fader output -> master sum */
    coef     to_grp[BM_MAX_BUSES];     /* post-fader output -> group k's sum */
                                       /* (the mono one for a mono group)    */
    coef     send[BM_MAX_BUSES][2];    /* source side -> bus side */
    bm_insert_chain chain;
    uint32_t key_users[KEY_TAPS];      /* pre/post tap listeners */
    meter    in[2], out[2];
} track;

typedef struct bus {
    uint8_t state;
    uint8_t channels;                  /* 1 or 2 */
    bool    group;                     /* a group: fed by its members, not by sends */
    bool    to_master;                 /* plays into the master */
    uint8_t dir_on;                    /* bit j: its direct out j is on */
    bool    mute, solo;
    bool    moving;
    float   pan;                       /* the position, for a change of channels */
    float   fader, bal_l, bal_r;
    coef    out[2];                    /* bus side -> its post-fader output */
    coef    mst[2];                    /* that output -> master side (mono: */
                                       /* from its one channel to both)     */
    coef    dir[BM_STRIP_OUTPUTS];     /* that output -> its direct out j */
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
        coef  ext[BM_STRIP_OUTPUTS];   /* what it plays -> its further output j */
        bm_insert_chain chain;
        meter mt[2];
    } mst;

    /* any_track_solo: a track that is soloed, or in a group that is */
    bool     any_track_solo, any_bus_solo;
    uint32_t bus_mask;                 /* bit k: bus k is not ST_OFF */
    uint32_t mono_mask;                /* bit k: bus k has one channel */

    bm_insert_pool insert_pool;
    uint8_t key_ch[KEY_TAPS][BM_MAX_TRACKS]; /* 0: this segment has no signal */
    uint32_t pre_key_users;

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
    float *toutm;                      /* ... and the mono one, for mono groups */
    float *bsum[BM_MAX_BUSES][2];
    float *msum[2];
    float *kbuf[KEY_TAPS][BM_MAX_TRACKS][2];
    float *silent_key;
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
static bool track_fx_runs(const track *t, const bm_insert_slot *s)
{
    return !s->bypass && s->channels == t->channels;
}

static bool track_fx_active(const track *t)
{
    for (const bm_insert_slot *s = t->chain.head; s; s = s->next)
        if (track_fx_runs(t, s)) return true;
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
        else bm_dynamics_meter_merge(d, &sample);
        w->sample.stream = w->stream;
    }
}

static void run_slot(bm_mixer *m, const bm_insert_chain *chain, const bm_insert_slot *s,
                     bm_sample_t *const *io, uint32_t ch, uint32_t tap, uint32_t n)
{
    bm_processor *p = s->proc;
    if (s->key != BM_KEY_SELF && p->vt->process_keyed) {
        const uint32_t d = s->key;
        const uint32_t kch = d < BM_MAX_TRACKS ? m->key_ch[tap][d] : 0;
        const bm_sample_t *const key[2] = { kch ? m->kbuf[tap][d][0] : m->silent_key,
                                            kch == 2 ? m->kbuf[tap][d][1] : m->silent_key };
        run_insert(m, chain, s->index, p, io, ch, key, kch ? kch : 1, n);
    } else {
        run_insert(m, chain, s->index, p, io, ch, NULL, 0, n);
    }
}

static void track_fx_process(bm_mixer *m, track *t, bm_sample_t *const *io, uint32_t n)
{
    for (bm_insert_slot *s = t->chain.head; s; s = s->next)
        if (track_fx_runs(t, s))
            run_slot(m, &t->chain, s, io, t->channels, KEY_PRE, n);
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
    const bool quiet = coef_now(&t->dir[0]) == 0.0f && coef_now(&t->dir[1]) == 0.0f &&
                       coef_now(&t->dirm[0]) == 0.0f && coef_now(&t->dirm[1]) == 0.0f;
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
    /* The same output in mono, for a mono group: before the pan, a mono
     * track at unity, the sides of a stereo track at half each. */
    const float mono_l = t->channels == 1 ? 1.0f : 0.5f, mono_r = t->channels == 1 ? 0.0f : 0.5f;
    moving |= coef_set(&t->dirm[0], coef_floor(direct * mono_l), len);
    moving |= coef_set(&t->dirm[1], coef_floor(direct * mono_r), len);

    uint32_t live = 0;
    for (uint32_t k = 0; k < BM_MAX_BUSES; k++) {
        /* A bus that is fading out keeps its sends: it fades by itself.
         * Nothing is sent to a group. */
        const bus *b = &m->bus[k];
        const bool pass = open && b->state != ST_OFF && !b->group &&
                          (!any_solo || soloed || b->solo);
        const float s = pass ? t->send_gain[k] : 0.0f;
        float l, r;
        if (b->channels == 1) {
            /* into the one channel of a mono bus, before the pan */
            const float g = t->send_pre[k] ? s : s * t->fader;
            l = g * mono_l;
            r = g * mono_r;
        } else if (t->send_pre[k]) {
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
    const bool mono = b->channels == 1;
    bool moving = false;

    /* Where it plays, alone: a bus that comes or goes fades on `out`.
     * While nothing comes out of it the switches are thrown unheard, as a
     * track's are (track_update).  A mono bus is panned into the master
     * here; a direct out is its one channel as it is. */
    const float to_mst = b->to_master ? 1.0f : 0.0f;
    float want[2 + BM_STRIP_OUTPUTS] = { coef_floor(mono ? to_mst * b->bal_l : to_mst),
                                         coef_floor(mono ? to_mst * b->bal_r : to_mst) };
    coef *sw[2 + BM_STRIP_OUTPUTS] = { &b->mst[0], &b->mst[1] };
    for (uint32_t j = 0; j < BM_STRIP_OUTPUTS; j++) {
        want[2 + j] = (b->dir_on >> j) & 1u ? 1.0f : 0.0f;
        sw[2 + j] = &b->dir[j];
    }
    const bool quiet = coef_now(&b->out[0]) == 0.0f && coef_now(&b->out[1]) == 0.0f;
    for (uint32_t i = 0; i < 2 + BM_STRIP_OUTPUTS; i++) {
        if (quiet) {
            memset(sw[i], 0, sizeof *sw[i]);
            sw[i]->target = want[i];
        } else {
            moving |= coef_set(sw[i], want[i], len);
        }
    }
    moving |= coef_set(&b->out[0], coef_floor(mono ? g : g * b->bal_l), len);
    if (mono) memset(&b->out[1], 0, sizeof b->out[1]);      /* it has no second channel */
    else moving |= coef_set(&b->out[1], coef_floor(g * b->bal_r), len);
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
    t->trim = (coef){ .target = 1.0f };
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

/* A bus's width: its pan law, and where the tracks' sends to it go. */
static void bus_width(bm_mixer *m, uint32_t slot, uint32_t channels)
{
    bus *b = &m->bus[slot];
    b->channels = (uint8_t)channels;
    bm_mixer_pan_gains(channels, b->pan, &b->bal_l, &b->bal_r);
    if (channels == 1) m->mono_mask |= 1u << slot;
    else m->mono_mask &= ~(1u << slot);
}

/* The bus has just changed its width: the gains into it and out of it are
 * at their new values at once.  Its signal moves to the other set of
 * channels with the block; a gain still on its way from the old law would
 * mix the new channels wrongly meanwhile (both sides of a track at their
 * stereo gains into the one channel: up to 6 dB too much).  Switched
 * together, what was in the centre stays where it was, sample for sample.
 * The `moving` flags put themselves right in the next segment. */
static inline void coef_arrive(coef *c)
{
    c->pos = c->len = 0;
}

static void bus_snap(bm_mixer *m, uint32_t slot)
{
    bus *b = &m->bus[slot];
    coef_arrive(&b->out[0]);
    coef_arrive(&b->out[1]);
    coef_arrive(&b->mst[0]);
    coef_arrive(&b->mst[1]);
    for (uint32_t i = 0; i < BM_MAX_TRACKS; i++) {
        track *t = &m->trk[i];
        if (t->state == ST_OFF) continue;
        coef_arrive(&t->send[slot][0]);
        coef_arrive(&t->send[slot][1]);
        if (coef_silent(&t->send[slot][0]) && coef_silent(&t->send[slot][1]))
            t->send_live &= ~(1u << slot);
    }
}

static void bus_config(bm_mixer *m, uint32_t slot, bool on, bool group, uint32_t channels)
{
    bus *b = &m->bus[slot];
    if (channels != 1) channels = 2;
    if (on) {
        if (b->state == ST_ON) {
            if (b->group == group && b->channels == channels) return;
            if (b->group != group) {
                /* The same slot in another role (a restored mix): a group
                 * has no sends, a bus no members. */
                b->group = group;
                if (group) bus_forget_sends(m, slot);
                else group_release(m, slot);
            }
            /* mono <-> stereo: same values, another pan law; what feeds it
             * goes to the other set of channels with the block */
            const bool wider = b->channels != channels;
            if (wider) bus_width(m, slot, channels);
            solo_refresh(m);
            update_all(m, m->ramp_fast);
            if (wider) bus_snap(m, slot);
            return;
        }
        if (b->state == ST_CLOSING) bus_forget_sends(m, slot);   /* it never got to off */
        group_release(m, slot);
        b->state = ST_ON;
        b->group = group;
        b->to_master = true;
        b->dir_on = 0;
        b->mute = b->solo = false;
        b->fader = 1.0f;
        b->pan = 0.0f;
        bus_width(m, slot, channels);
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

/* One of the places a bus or the master plays, on or off
 * (BM_CTL_BUS_OUTPUT). */
static void strip_output(bm_mixer *m, const bm_ctl_msg *msg)
{
    const bool on = msg->value.u != 0;
    if (msg->strip_kind == BM_STRIP_MASTER) {
        if (msg->index >= BM_STRIP_OUTPUTS) return;
        coef *c = &m->mst.ext[msg->index];
        const float want = on ? 1.0f : 0.0f;
        if (coef_now(&m->mst.out) == 0.0f) {
            /* nothing comes out of the master: thrown unheard */
            memset(c, 0, sizeof *c);
            c->target = want;
        } else {
            coef_set(c, want, m->ramp);
        }
        return;
    }
    if (msg->strip_kind != BM_STRIP_BUS || msg->strip >= BM_MAX_BUSES) return;
    bus *b = &m->bus[msg->strip];
    if (b->state != ST_ON) return;
    if (msg->index == BM_OUT_MASTER) {
        if (b->to_master == on) return;
        b->to_master = on;
    } else if (msg->index < BM_STRIP_OUTPUTS) {
        const uint8_t bit = (uint8_t)(1u << msg->index);
        if (((b->dir_on & bit) != 0) == on) return;
        b->dir_on = on ? (uint8_t)(b->dir_on | bit) : (uint8_t)(b->dir_on & ~bit);
    } else {
        return;
    }
    bus_update(m, b, m->ramp);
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
        case BM_PARAM_TRIM:
            coef_set(&t->trim, bm_db_to_gain(v), m->ramp);
            break;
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
            b->pan = v;
            bm_mixer_pan_gains(b->channels, v, &b->bal_l, &b->bal_r);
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
    const size_t bufs = 5 + 2 * BM_MAX_BUSES + 2 + 2 * KEY_TAPS * BM_MAX_TRACKS + 1;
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
    m->toutm = p;
    p += n;
    for (uint32_t k = 0; k < BM_MAX_BUSES; k++)
        for (uint32_t s = 0; s < 2; s++, p += n) m->bsum[k][s] = p;
    for (uint32_t s = 0; s < 2; s++, p += n) m->msum[s] = p;
    for (uint32_t tap = 0; tap < KEY_TAPS; tap++)
        for (uint32_t d = 0; d < BM_MAX_TRACKS; d++)
            for (uint32_t s = 0; s < 2; s++, p += n) m->kbuf[tap][d][s] = p;
    m->silent_key = p;
    bm_insert_pool_init(&m->insert_pool);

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
        bm_insert_chain_init(&t->chain, &m->insert_pool);
    }
    for (uint32_t k = 0; k < BM_MAX_BUSES; k++) {
        bus *b = &m->bus[k];
        b->channels = 2;
        b->fader = b->bal_l = b->bal_r = 1.0f;
        bm_insert_chain_init(&b->chain, &m->insert_pool);
    }
    bm_insert_chain_init(&m->mst.chain, &m->insert_pool);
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
    for (uint32_t j = 0; j < BM_STRIP_OUTPUTS; j++)
        if (coef_moving(&m->mst.ext[j])) return false;
    for (uint32_t i = 0; i < BM_MAX_TRACKS; i++)
        if (m->trk[i].state != ST_OFF && (m->trk[i].moving || coef_moving(&m->trk[i].trim) ||
                                         m->trk[i].state == ST_CLOSING))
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

/* Keys live with the occupied node; count listeners to avoid copying
 * tracks that aren't used as a key. */
static void key_assign(bm_mixer *m, bm_insert_slot *s, uint32_t src, bool to_track)
{
    const uint32_t tap = to_track ? KEY_PRE : KEY_POST;
    if (s->key < BM_MAX_TRACKS) {
        m->trk[s->key].key_users[tap]--;
        if (to_track) m->pre_key_users--;
    }
    s->key = src;
    if (src < BM_MAX_TRACKS) {
        m->trk[src].key_users[tap]++;
        if (to_track) m->pre_key_users++;
    }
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
            bus_config(m, msg->strip, msg->value.u != 0, msg->value.u == BM_BUS_CONFIG_GROUP,
                       msg->aux);
        break;

    case BM_CTL_BUS_OUTPUT:
        strip_output(m, msg);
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
        watch_invalidate(m, c, msg->index);
        bm_insert_slot *s = bm_insert_chain_find(c, msg->index);
        if (s) key_assign(m, s, BM_KEY_SELF, msg->strip_kind == BM_STRIP_TRACK);
        bm_processor *old = bm_insert_chain_set(c, msg->index, msg->data.ptr);
        if (msg->data.ptr && (s = bm_insert_chain_find(c, msg->index))) {
            s->key = BM_KEY_SELF;
            s->channels = msg->strip_kind == BM_STRIP_TRACK ? m->trk[msg->strip].channels
                          : msg->strip_kind == BM_STRIP_BUS ? m->bus[msg->strip].channels : 2;
        }
        return old;
    }

    case BM_CTL_INSERT_KEY: {
        bm_insert_chain *c = chain_of(m, msg);
        bm_insert_slot *s = c ? bm_insert_chain_find(c, msg->index) : NULL;
        const uint32_t src = msg->value.u;
        if (s && s->key != src && (src < BM_MAX_TRACKS || src == BM_KEY_SELF || src == BM_KEY_SILENT)) {
            watch_invalidate(m, c, msg->index);
            key_assign(m, s, src, msg->strip_kind == BM_STRIP_TRACK);
        }
        break;
    }

    case BM_CTL_INSERT_BYPASS: {
        bm_insert_chain *c = chain_of(m, msg);
        const bool bypass = msg->value.u != 0;
        const bm_insert_slot *s = c ? bm_insert_chain_find(c, msg->index) : NULL;
        if (s && s->bypass != bypass) {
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
    moving |= coef_advance(&t->dirm[0], n);
    moving |= coef_advance(&t->dirm[1], n);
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

/* Read and meter raw input and advance trim exactly once, either in the
 * pre-insert tap pass or just before running the track's inserts. */
static bool track_input(track *t, const bm_sample_t *const *src, uint32_t off,
                        bm_sample_t *const *dst, uint32_t n, bool fx)
{
    const uint32_t nch = t->channels;
    bool have = false;
    for (uint32_t c = 0; c < nch; c++) have |= src[c] != NULL;
    if (!have && !fx) { coef_advance(&t->trim, n); return false; }

    for (uint32_t c = 0; c < nch; c++) {
        if (src[c]) input_copy(dst[c], src[c] + off, n, &t->in[c]);
        else memset(dst[c], 0, (size_t)n * sizeof(float));
    }
    /* Leave raw input meters and recorder alone. Both channels see the same ramp. */
    if (coef_moving(&t->trim) || t->trim.target != 1.0f) {
        const coef *g = &t->trim;
        const uint32_t left = (uint32_t)(g->len - g->pos);
        const uint32_t ramp = n < left ? n : left;
        for (uint32_t c = 0; c < nch; c++) {
            uint32_t i = 0;
            for (; i < ramp; i++) dst[c][i] *= g->start + g->step * (float)(g->pos + (int32_t)i + 1);
            for (; i < n; i++) dst[c][i] *= g->target;
        }
        coef_advance(&t->trim, n);
    }
    return true;
}

static void mix_track(bm_mixer *m, uint32_t track_slot, const bm_sample_t *const *src,
                      uint32_t off, uint32_t n)
{
    track *t = &m->trk[track_slot];
    const uint32_t nch = t->channels;
    const bool fx = track_fx_active(t);
    if (t->key_users[KEY_PRE]) {
        if (!m->key_ch[KEY_PRE][track_slot]) return; /* already advanced trim; nothing to mix */
        for (uint32_t c = 0; c < nch; c++) memcpy(m->tin[c], m->kbuf[KEY_PRE][track_slot][c], (size_t)n * sizeof(float));
    } else if (!track_input(t, src, off, m->tin, n, fx)) return;

    if (fx) {
        track_fx_process(m, t, m->tin, n);
        for (uint32_t c = 0; c < nch; c++) k_sanitize(m->tin[c], n);
    }

    /* Bus and master keys listen after the source's inserts. */
    if (t->key_users[KEY_POST]) {
        for (uint32_t c = 0; c < nch; c++) memcpy(m->kbuf[KEY_POST][track_slot][c], m->tin[c], (size_t)n * sizeof(float));
        m->key_ch[KEY_POST][track_slot] = (uint8_t)nch;
    }

    /* A mono track feeds both sides from its one channel. */
    const float *const x[2] = { m->tin[0], nch == 2 ? m->tin[1] : m->tin[0] };

    for (uint32_t s = 0; s < 2; s++) {
        const coef *d = &t->dir[s];
        if (coef_silent(d)) continue;
        path_set(m->tout[s], x[s], d, n);
        meter_acc(&t->out[s], m->tout[s], n);
        if (!coef_silent(&t->to_mst)) path_add(m->msum[s], m->tout[s], &t->to_mst, n);
        for (uint32_t live = t->grp_live & ~m->mono_mask; live; live &= live - 1) {
            uint32_t k = 0;
            while (!((live >> k) & 1u)) k++;
            path_add(m->bsum[k][s], m->tout[s], &t->to_grp[k], n);
        }
    }

    /* A mono group takes the main output in mono, before the pan. */
    const uint32_t mono_grp = t->grp_live & m->mono_mask;
    if (mono_grp && !(coef_silent(&t->dirm[0]) && coef_silent(&t->dirm[1]))) {
        path_set(m->toutm, x[0], &t->dirm[0], n);
        if (!coef_silent(&t->dirm[1])) path_add(m->toutm, x[1], &t->dirm[1], n);
        for (uint32_t live = mono_grp; live; live &= live - 1) {
            uint32_t k = 0;
            while (!((live >> k) & 1u)) k++;
            path_add(m->bsum[k][0], m->toutm, &t->to_grp[k], n);
        }
    }

    for (uint32_t live = t->send_live; live; live &= live - 1) {
        uint32_t k = 0;
        while (!((live >> k) & 1u)) k++;
        const bool mono = (m->mono_mask >> k) & 1u;
        for (uint32_t s = 0; s < 2; s++) {
            const coef *c = &t->send[k][s];
            if (!coef_silent(c)) path_add(m->bsum[k][mono ? 0 : s], x[s], c, n);
        }
    }
}

/* Bus and master inserts run after the tracks have filled the post taps.
 * Like a track's, a bus's processor runs on the channel count the bus had
 * when it was put in. */
static void chain_run(bm_mixer *m, bm_insert_chain *c, bm_sample_t *const *io, uint32_t nch,
                      uint32_t n)
{
    for (bm_insert_slot *s = c->head; s; s = s->next)
        if (!s->bypass && s->channels == nch) run_slot(m, c, s, io, nch, KEY_POST, n);
}

/* What a segment's direct outs need once the master has been written: the
 * buses that play there (bit 2k + s: side s of bus k has a signal in
 * bsum), which of their direct outs are open (bit j of outs[k]), and the
 * gain each of those had in this segment. */
typedef struct direct_outs {
    uint32_t sides;
    uint8_t  outs[BM_MAX_BUSES];
    coef     gain[BM_MAX_BUSES][BM_STRIP_OUTPUTS];
} direct_outs;

static void mix_bus(bm_mixer *m, bus *b, uint32_t k, uint32_t n, direct_outs *dout)
{
    const uint32_t nch = b->channels;
    chain_run(m, &b->chain, m->bsum[k], nch, n);
    uint8_t direct = 0;
    for (uint32_t j = 0; j < BM_STRIP_OUTPUTS; j++) {
        if (coef_silent(&b->dir[j])) continue;
        dout->gain[k][j] = b->dir[j];
        direct |= (uint8_t)(1u << j);
    }
    dout->outs[k] = direct;
    for (uint32_t s = 0; s < nch; s++) {
        float *x = m->bsum[k][s];
        const coef *c = &b->out[s];
        if (coef_silent(c)) continue;
        k_sanitize(x, n);
        path_scale(x, c, n);
        meter_acc(&b->mt[s], x, n);
        if (nch == 2) {
            if (!coef_silent(&b->mst[s])) path_add(m->msum[s], x, &b->mst[s], n);
        } else {
            /* its one channel to both sides of the master, panned */
            for (uint32_t d = 0; d < 2; d++)
                if (!coef_silent(&b->mst[d])) path_add(m->msum[d], x, &b->mst[d], n);
        }
        if (direct) dout->sides |= 1u << (2 * k + s);
    }
    if (b->moving) {
        bool moving = false;
        moving |= coef_advance(&b->out[0], n);
        moving |= coef_advance(&b->out[1], n);
        moving |= coef_advance(&b->mst[0], n);
        moving |= coef_advance(&b->mst[1], n);
        for (uint32_t j = 0; j < BM_STRIP_OUTPUTS; j++) moving |= coef_advance(&b->dir[j], n);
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
    /* Prepare all keys for track inserts before any track can process them.
     * Missing sources (including finished tracks) stay silent for this segment. */
    memset(m->key_ch, 0, sizeof m->key_ch);
    if (m->pre_key_users) {
        for (uint32_t d = 0; d < BM_MAX_TRACKS; d++) {
            track *t = &m->trk[d];
            if (t->state != ST_OFF && t->key_users[KEY_PRE] &&
                track_input(t, io->track_in[d], off, m->kbuf[KEY_PRE][d], n, track_fx_active(t)))
                m->key_ch[KEY_PRE][d] = t->channels;
        }
    }

    bool closed = false;
    direct_outs dout;
    dout.sides = 0;
    for (uint32_t i = 0; i < BM_MAX_TRACKS; i++) {
        track *t = &m->trk[i];
        if (t->state == ST_OFF) continue;
        mix_track(m, i, io->track_in[i], off, n);
        track_advance(m, t, n);
        if (t->state == ST_CLOSING && !t->moving) {
            t->state = ST_OFF;          /* faded out */
            t->send_live = t->grp_live = 0;
        }
    }
    for (uint32_t k = 0; k < BM_MAX_BUSES; k++) {
        bus *b = &m->bus[k];
        if (b->state == ST_OFF) continue;
        mix_bus(m, b, k, n, &dout);
        if (b->state == ST_CLOSING && !b->moving) {
            b->state = ST_OFF;          /* faded out */
            m->bus_mask &= ~(1u << k);
            bus_forget_sends(m, k);
            closed = true;
        }
    }
    if (closed) update_all(m, m->ramp_fast);   /* sends to a bus that is gone */

    chain_run(m, &m->mst.chain, m->msum, 2, n);
    bm_sample_t *const out[2] = { io->out_left, io->out_right };
    for (uint32_t s = 0; s < 2; s++) {
        float *x = m->msum[s];
        k_sanitize(x, n);
        path_scale(x, &m->mst.out, n);
        meter_acc(&m->mst.mt[s], x, n);
        if (out[s]) memcpy(out[s] + off, x, bytes);
    }
    coef_advance(&m->mst.out, n);

    /* The master's further outputs: what it has just played, on top of
     * whatever shares their buffers. */
    for (uint32_t j = 0; j < BM_STRIP_OUTPUTS; j++) {
        coef *c = &m->mst.ext[j];
        if (coef_silent(c)) continue;
        for (uint32_t s = 0; s < 2; s++) {
            bm_sample_t *d = io->master_out[j][s];
            if (d) path_add(d + off, m->msum[s], c, n);
        }
        coef_advance(c, n);
    }

    /* The direct outs, on top of whatever shares their buffers. */
    for (uint32_t sides = dout.sides; sides; sides &= sides - 1) {
        uint32_t i = 0;
        while (!((sides >> i) & 1u)) i++;
        const uint32_t k = i / 2, s = i % 2;
        for (uint32_t outs = dout.outs[k]; outs; outs &= outs - 1) {
            uint32_t j = 0;
            while (!((outs >> j) & 1u)) j++;
            bm_sample_t *d = io->bus_out[k][j][s];
            if (d) path_add(d + off, m->bsum[k][s], &dout.gain[k][j], n);
        }
    }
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
