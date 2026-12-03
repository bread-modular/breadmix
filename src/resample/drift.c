/*
 * drift.c - brings a second sound card onto the master's timeline.
 *
 *   capture thread:  bm_drift_push  ->  ring  ->  resampler  ->  bm_drift_pull
 *                                                                (audio thread)
 *
 * What is measured.  Each side hands over (frames, time stamp).  A
 * delay-locked loop per side turns its sequence into a smooth clock line
 * "frame k happened at time t, one frame lasts tf".  At a pull the two
 * lines give, as a continuous number,
 *
 *     fill = frames the device had captured at the end of this master block
 *            - frames taken out of the ring so far - fractional read position
 *
 * This is the content of the ring just before the pull as it would be if
 * the device delivered frame by frame.  The real content is lower by up to
 * one capture period (what the device has captured but not yet handed
 * over) plus the capture thread's lateness; the target fill has room for
 * that.
 *
 * What is steered.  A PI controller on (fill - target) sets
 * ratio = 1 + u.  With the buffer acting as an integrator (d fill / dt =
 * rate * (drift - u)) that is a second-order loop: natural frequency fn,
 * critically damped,
 *
 *     Kp = 2 wn / rate,   Ki = wn^2 / rate,   wn = 2 pi fn
 *
 * with a one-pole low-pass at 4 fn in front against time-stamp noise.  fn
 * starts at FN_ACQ and falls as 2 / (seconds since lock) to FN_TRACK, so
 * the loop locks within seconds and then moves only as fast as a crystal
 * drifts; it widens again while the error is large.  The integral term is
 * the estimate of the drift itself and survives a resync.  The steady-state
 * error for a constant drift is zero: there is no cumulative drift, however
 * long the session.
 *
 * Threads: push side = one capture thread, pull side = the audio thread,
 * statistics = anyone.  The push side publishes its clock line through a
 * sequence lock made of atomics; nothing here blocks or allocates after
 * bm_drift_create.  Portable, no OS headers.
 */
#include "breadmix/bm_resample.h"

#include "breadmix/bm_ring.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#define PI_D        3.14159265358979323846
#define DLL_B_START 8.0     /* Hz, right after a (re)start */
#define DLL_B_FINAL 0.5     /* Hz */
#define DLL_B_AGE   2.0     /* B = DLL_B_AGE / seconds since (re)start */
#define FN_ACQ      0.5     /* Hz, loop natural frequency while acquiring */
#define FN_TRACK    0.03    /* Hz, once locked */
#define FN_AGE      2.0     /* fn = FN_AGE / seconds since lock */
#define LP_MULT     4.0     /* error low-pass corner = LP_MULT * fn */

/* ------------------------------------------------------------------------
 * A clock line through (frame count, time) observations
 * --------------------------------------------------------------------- */

typedef struct clock_dll {
    bool     valid;
    uint32_t obs;       /* observations since the last (re)start */
    uint64_t e0_ns;     /* epoch: `t` counts seconds from here */
    uint64_t k;         /* frame count of the last observation */
    double   t;         /* filtered time of frame k */
    double   tf;        /* seconds per frame */
    double   age;       /* seconds observed since the last (re)start */
} clock_dll;

typedef struct dll_params {
    double rate;        /* nominal frames per second */
    double jump_s;      /* an observation further off than this is a break */
} dll_params;

static void dll_restart(clock_dll *c, const dll_params *p, uint64_t k, uint64_t t_ns)
{
    if (!(c->tf > 0.0)) c->tf = 1.0 / p->rate;
    c->valid = true;
    c->obs = 1;
    c->e0_ns = t_ns;
    c->k = k;
    c->t = 0.0;
    c->age = 0.0;
}

/* Returns true when the observation did not fit the line (a break in the
 * stream): the line was started again from this observation. */
static bool dll_update(clock_dll *c, const dll_params *p, uint64_t k, uint64_t t_ns)
{
    if (!c->valid) {
        dll_restart(c, p, k, t_ns);
        return false;
    }
    if (k <= c->k) return false;

    const double dk = (double)(k - c->k);
    const double t_obs = (double)(int64_t)(t_ns - c->e0_ns) * 1e-9;
    const double t_pred = c->t + dk * c->tf;
    const double e = t_obs - t_pred;
    if (fabs(e) > p->jump_s) {
        dll_restart(c, p, k, t_ns);
        return true;
    }

    const double dt = dk / p->rate;
    c->age += dt;
    double b = DLL_B_AGE / c->age;
    if (b < DLL_B_FINAL) b = DLL_B_FINAL;
    if (b > DLL_B_START) b = DLL_B_START;
    double w = 2.0 * PI_D * b * dt;
    if (w > 0.5) w = 0.5;

    c->t = t_pred + 1.4142135623730951 * w * e;
    c->tf += w * w * e / dk;
    /* a sound card is never 1 % off; a wild estimate must not escape */
    const double nominal = 1.0 / p->rate;
    if (c->tf < nominal * 0.99) c->tf = nominal * 0.99;
    if (c->tf > nominal * 1.01) c->tf = nominal * 1.01;
    c->k = k;
    if (c->obs < UINT32_MAX) c->obs++;      /* 0 would read as "not valid" */
    return false;
}

/* ------------------------------------------------------------------------
 * The object
 * --------------------------------------------------------------------- */

static inline uint64_t dbl_bits(double v)
{
    uint64_t b;
    memcpy(&b, &v, sizeof b);
    return b;
}

static inline double bits_dbl(uint64_t b)
{
    double v;
    memcpy(&v, &b, sizeof v);
    return v;
}

/* What the pull side needs to know about the push side, taken as one
 * consistent set. */
typedef struct push_snapshot {
    bool     valid;
    uint32_t obs;
    uint64_t e0_ns, k, dropped, epoch, last_ns;
    double   t, tf;
} push_snapshot;

enum { ST_WAIT = 0, ST_RUN = 1 };

struct bm_drift {
    bm_drift_config cfg;
    double   rate;
    double   target;          /* frames */
    double   hi_limit;        /* fill - target above this: re-centre */
    double   max_u;           /* largest |ratio - 1| */
    double   lock_band;       /* |error| below this counts as settled */
    double   wide_band;       /* |error| above this widens the loop */
    uint64_t stall_ns;        /* no push for this long: the device stalled */
    size_t   fsz;             /* bytes per frame in the ring */
    uint32_t latency;

    bm_ring      *ring;
    bm_resampler *rs;
    bm_sample_t  *scratch;    /* contiguous input for one block */
    uint32_t      scratch_frames;

    /* ---- push side: the capture thread only ---- */
    dll_params push_par;
    clock_dll  push_dll;
    uint64_t   push_k;        /* frames offered: accepted + dropped */
    uint64_t   push_dropped;
    uint64_t   push_epoch;    /* counts breaks in the stream */
    uint64_t   push_last_ns;

    /* ---- published by the push side (sequence lock) ---- */
    atomic_uint_fast64_t pub_seq;
    atomic_uint_fast64_t pub_valid_obs;   /* obs, or 0 when not valid */
    atomic_uint_fast64_t pub_e0_ns, pub_k, pub_dropped, pub_epoch, pub_last_ns;
    atomic_uint_fast64_t pub_t_bits, pub_tf_bits;

    /* ---- pull side: the audio thread only ---- */
    dll_params    pull_par;
    clock_dll     pull_dll;
    push_snapshot snap;       /* the last one read */
    uint64_t pull_k;          /* frames asked for so far */
    uint64_t read_total;      /* frames taken out of the ring */
    uint64_t seen_epoch, seen_dropped;
    int      state;
    bool     fade_in;
    bool     pull_reset;    /* bm_drift_pull_reset() since the last pull */
    double   e_lp;            /* low-passed fill error, frames */
    double   integ;           /* the drift estimate, as ratio - 1 */
    double   u;               /* ratio - 1 in use */
    double   lock_age;        /* seconds since the loop was (re)centred */

    /* ---- statistics: written by their side, read by anyone ---- */
    atomic_uint_fast64_t st_ratio_bits, st_drift_bits, st_err_bits;
    atomic_uint_fast64_t st_resyncs, st_resampled, st_skipped, st_out;
    atomic_uint_fast64_t st_pushed, st_dropped;
    atomic_bool          st_locked;
};

static void publish(bm_drift *d)
{
    const clock_dll *c = &d->push_dll;
    uint64_t seq = atomic_load(&d->pub_seq);
    atomic_store(&d->pub_seq, seq + 1);       /* odd: being written */
    atomic_store(&d->pub_valid_obs, c->valid ? c->obs : 0);
    atomic_store(&d->pub_e0_ns, c->e0_ns);
    atomic_store(&d->pub_k, c->k);
    atomic_store(&d->pub_t_bits, dbl_bits(c->t));
    atomic_store(&d->pub_tf_bits, dbl_bits(c->tf));
    atomic_store(&d->pub_dropped, d->push_dropped);
    atomic_store(&d->pub_epoch, d->push_epoch);
    atomic_store(&d->pub_last_ns, d->push_last_ns);
    atomic_store(&d->pub_seq, seq + 2);
}

/* Leaves *s as it was when the writer keeps getting in the way (it cannot,
 * for long: it writes once per capture period). */
static void read_snapshot(bm_drift *d, push_snapshot *s)
{
    for (int tries = 0; tries < 64; tries++) {
        uint64_t s1 = atomic_load(&d->pub_seq);
        if (s1 & 1u) continue;
        push_snapshot v;
        uint64_t obs = atomic_load(&d->pub_valid_obs);
        v.valid = obs != 0;
        v.obs = (uint32_t)obs;
        v.e0_ns = atomic_load(&d->pub_e0_ns);
        v.k = atomic_load(&d->pub_k);
        v.t = bits_dbl(atomic_load(&d->pub_t_bits));
        v.tf = bits_dbl(atomic_load(&d->pub_tf_bits));
        v.dropped = atomic_load(&d->pub_dropped);
        v.epoch = atomic_load(&d->pub_epoch);
        v.last_ns = atomic_load(&d->pub_last_ns);
        if (atomic_load(&d->pub_seq) == s1) {
            *s = v;
            return;
        }
    }
}

/* Writes to every page, so that the realtime threads never wait for the
 * OS to map one (calloc and malloc hand out pages that are not there yet). */
static void touch_pages(void *mem, size_t bytes)
{
    volatile unsigned char *p = mem;
    for (size_t i = 0; i < bytes; i += 1024) p[i] = 0;
    if (bytes) p[bytes - 1] = 0;
}

bm_drift *bm_drift_create(const bm_drift_config *cfg)
{
    if (!cfg || cfg->channels == 0 || cfg->sample_rate == 0 || cfg->block_frames == 0)
        return NULL;
    bm_drift *d = calloc(1, sizeof *d);
    if (!d) return NULL;

    d->cfg = *cfg;
    if (d->cfg.capture_period == 0) d->cfg.capture_period = d->cfg.block_frames;
    const uint32_t block = d->cfg.block_frames;
    const uint32_t period = d->cfg.capture_period;
    d->rate = (double)cfg->sample_rate;

    uint32_t margin = cfg->sample_rate / 500u;          /* 2 ms */
    if (margin < period / 2u) margin = period / 2u;
    uint32_t target = cfg->target_fill ? cfg->target_fill : block + period + margin;
    if (target < block + period) target = block + period;
    d->cfg.target_fill = target;
    d->target = (double)target;
    d->hi_limit = (double)target;

    uint32_t max_ppm = cfg->max_ppm ? cfg->max_ppm : 1000u;
    if (max_ppm > 9000u) max_ppm = 9000u;
    d->cfg.max_ppm = max_ppm;
    d->max_u = (double)max_ppm * 1e-6;

    const double slack = (double)(target - block - period);
    d->lock_band = slack / 4.0 > 4.0 ? slack / 4.0 : 4.0;
    d->wide_band = slack / 3.0 > 8.0 ? slack / 3.0 : 8.0;

    uint64_t stall_frames = 4ull * period;
    if (stall_frames < cfg->sample_rate / 10u) stall_frames = cfg->sample_rate / 10u;
    d->stall_ns = stall_frames * 1000000000ull / cfg->sample_rate;

    d->push_par.rate = d->rate;
    d->push_par.jump_s = 4.0 * (double)period / d->rate;
    if (d->push_par.jump_s < 0.05) d->push_par.jump_s = 0.05;
    d->pull_par.rate = d->rate;
    d->pull_par.jump_s = 4.0 * (double)block / d->rate;
    if (d->pull_par.jump_s < 0.05) d->pull_par.jump_s = 0.05;

    d->fsz = (size_t)cfg->channels * sizeof(bm_sample_t);
    const size_t ring_frames = 3u * (size_t)target + 4u * period + 2u * block;
    d->ring = bm_ring_create(ring_frames * d->fsz);
    d->rs = bm_resampler_create(cfg->channels, cfg->taps);
    d->scratch_frames = block + block / 64u + 8u;
    d->scratch = malloc((size_t)d->scratch_frames * d->fsz);
    if (!d->ring || !d->rs || !d->scratch) {
        bm_drift_destroy(d);
        return NULL;
    }
    d->latency = target + bm_resampler_latency(d->rs);
    d->state = ST_WAIT;
    touch_pages(d->scratch, (size_t)d->scratch_frames * d->fsz);
    bm_ring_span v[2];
    bm_ring_write_vec(d->ring, v);          /* empty: the whole ring */
    touch_pages(v[0].ptr, v[0].len);
    touch_pages(v[1].ptr, v[1].len);

    atomic_init(&d->pub_seq, 0);
    atomic_init(&d->pub_valid_obs, 0);
    atomic_init(&d->pub_e0_ns, 0);
    atomic_init(&d->pub_k, 0);
    atomic_init(&d->pub_dropped, 0);
    atomic_init(&d->pub_epoch, 0);
    atomic_init(&d->pub_last_ns, 0);
    atomic_init(&d->pub_t_bits, dbl_bits(0.0));
    atomic_init(&d->pub_tf_bits, dbl_bits(1.0 / d->rate));
    atomic_init(&d->st_ratio_bits, dbl_bits(1.0));
    atomic_init(&d->st_drift_bits, dbl_bits(0.0));
    atomic_init(&d->st_err_bits, dbl_bits(0.0));
    atomic_init(&d->st_resyncs, 0);
    atomic_init(&d->st_resampled, 0);
    atomic_init(&d->st_skipped, 0);
    atomic_init(&d->st_out, 0);
    atomic_init(&d->st_pushed, 0);
    atomic_init(&d->st_dropped, 0);
    atomic_init(&d->st_locked, false);
    return d;
}

void bm_drift_destroy(bm_drift *d)
{
    if (!d) return;
    bm_ring_destroy(d->ring);
    bm_resampler_destroy(d->rs);
    free(d->scratch);
    free(d);
}

/* ------------------------------------------------------------------------
 * Push side
 * --------------------------------------------------------------------- */

void bm_drift_push(bm_drift *d, const bm_sample_t *interleaved, uint32_t frames,
                   uint64_t time_ns)
{
    if (frames == 0) return;
    if (bm_ring_write(d->ring, interleaved, (size_t)frames * d->fsz)) {
        atomic_fetch_add_explicit(&d->st_pushed, frames, memory_order_relaxed);
    } else {
        d->push_dropped += frames;
        atomic_fetch_add_explicit(&d->st_dropped, frames, memory_order_relaxed);
    }
    d->push_k += frames;
    d->push_last_ns = time_ns;
    if (dll_update(&d->push_dll, &d->push_par, d->push_k, time_ns)) d->push_epoch++;
    publish(d);
}

void bm_drift_push_reset(bm_drift *d)
{
    d->push_dll.valid = false;   /* tf, the rate estimate, is kept */
    d->push_dll.obs = 0;
    d->push_epoch++;
    publish(d);
}

/* ------------------------------------------------------------------------
 * Pull side
 * --------------------------------------------------------------------- */

void bm_drift_pull_reset(bm_drift *d)
{
    d->pull_dll.valid = false;   /* tf, the rate estimate, is kept */
    d->pull_dll.obs = 0;
    d->pull_reset = true;
}

static void silence(bm_drift *d, bm_sample_t *const *out, uint32_t n)
{
    for (uint32_t c = 0; c < d->cfg.channels; c++) memset(out[c], 0, n * sizeof(bm_sample_t));
}

static void skip_frames(bm_drift *d, uint64_t frames)
{
    if (frames == 0) return;
    size_t done = bm_ring_skip(d->ring, (size_t)frames * d->fsz) / d->fsz;
    d->read_total += done;
    atomic_fetch_add_explicit(&d->st_skipped, done, memory_order_relaxed);
}

static void publish_pull_stats(bm_drift *d)
{
    atomic_store_explicit(&d->st_ratio_bits, dbl_bits(1.0 + d->u), memory_order_relaxed);
    atomic_store_explicit(&d->st_drift_bits, dbl_bits(d->integ * 1e6), memory_order_relaxed);
    atomic_store_explicit(&d->st_err_bits, dbl_bits(d->e_lp), memory_order_relaxed);
    atomic_store_explicit(&d->st_locked,
                          d->state == ST_RUN && d->lock_age > 1.0 &&
                              fabs(d->e_lp) < d->lock_band,
                          memory_order_relaxed);
}

static void lose_lock(bm_drift *d)
{
    d->state = ST_WAIT;
    d->e_lp = 0.0;
    d->u = d->integ;       /* keep what is known about the drift */
    d->lock_age = 0.0;
    bm_resampler_reset(d->rs);
    atomic_fetch_add_explicit(&d->st_resyncs, 1, memory_order_relaxed);
}

/* One step of the control loop; returns the ratio for this block. */
static double control(bm_drift *d, double err, double dt)
{
    d->lock_age += dt;
    /* no older than the narrow loop needs: widening starts from here */
    if (d->lock_age > FN_AGE / FN_TRACK) d->lock_age = FN_AGE / FN_TRACK;
    if (fabs(d->e_lp) > d->wide_band) {
        /* far off: go back towards the wide loop, twice as fast as it
         * narrows */
        d->lock_age -= 3.0 * dt;
        if (d->lock_age < FN_AGE / FN_ACQ) d->lock_age = FN_AGE / FN_ACQ;
    }
    double fn = FN_AGE / d->lock_age;
    if (fn < FN_TRACK) fn = FN_TRACK;
    if (fn > FN_ACQ) fn = FN_ACQ;
    const double wn = 2.0 * PI_D * fn;

    double a = LP_MULT * wn * dt;
    if (a > 1.0) a = 1.0;
    d->e_lp += a * (err - d->e_lp);

    /* no windup: while the output is at its limit the integrator does not
     * push further into it */
    const double prop = 2.0 * wn / d->rate * d->e_lp;
    const double di = wn * wn / d->rate * d->e_lp * dt;
    const double pre = prop + d->integ;
    if (!((pre >= d->max_u && di > 0.0) || (pre <= -d->max_u && di < 0.0))) d->integ += di;
    if (d->integ > d->max_u) d->integ = d->max_u;
    if (d->integ < -d->max_u) d->integ = -d->max_u;

    double want = prop + d->integ;
    if (want > d->max_u) want = d->max_u;
    if (want < -d->max_u) want = -d->max_u;

    /* The ratio never moves faster than a full-range swing at the loop's
     * own frequency would: no steps, whatever the measurement does. */
    const double step = wn * d->max_u * dt;
    double du = want - d->u;
    if (du > step) du = step;
    if (du < -step) du = -step;
    d->u += du;
    return 1.0 + d->u;
}

static void pull_block(bm_drift *d, bm_sample_t *const *out, uint32_t n, uint64_t time_ns)
{
    read_snapshot(d, &d->snap);
    const push_snapshot *s = &d->snap;

    /* the master's clock line; observation: frame pull_k was captured at
     * time_ns */
    const bool pull_break =
        dll_update(&d->pull_dll, &d->pull_par, d->pull_k, time_ns) || d->pull_reset;
    d->pull_reset = false;
    d->pull_k += n;

    const size_t avail = bm_ring_read_avail(d->ring) / d->fsz;
    const bool have_clock = s->valid && s->obs >= 2;

    /* time since the device last delivered, against "now" = block end */
    const uint64_t now_ns = time_ns + (uint64_t)n * 1000000000ull / d->cfg.sample_rate;
    const bool stalled = !s->valid ||
                         (now_ns > s->last_ns && now_ns - s->last_ns > d->stall_ns);

    /* the smooth fill at the end of this block */
    double fill = 0.0;
    if (have_clock) {
        const double t_end = d->pull_dll.t + (double)n * d->pull_dll.tf;
        const double dt = (double)(int64_t)(d->pull_dll.e0_ns - s->e0_ns) * 1e-9 + t_end - s->t;
        const int64_t base = (int64_t)(s->k - s->dropped - d->read_total);
        fill = (double)base + dt / s->tf - bm_resampler_phase(d->rs);
    }

    if (d->state == ST_RUN) {
        if (s->epoch != d->seen_epoch || s->dropped != d->seen_dropped || pull_break ||
            !have_clock || stalled || fill - d->target > d->hi_limit)
            lose_lock(d);
    }

    if (d->state == ST_WAIT) {
        /* frames were dropped at the ring's end: what it holds is from
         * before the gap */
        const bool overflowed = s->dropped != d->seen_dropped;
        d->seen_epoch = s->epoch;
        d->seen_dropped = s->dropped;
        if (stalled || !have_clock || overflowed) {
            /* nothing is coming, or not in one piece: what is left in the
             * ring is stale */
            skip_frames(d, avail);
        } else {
            const double over = floor(fill - d->target);
            if (over >= 0.0 && (double)avail >= over + (double)n + 2.0) {
                skip_frames(d, (uint64_t)over);
                d->state = ST_RUN;
                d->fade_in = true;
                d->e_lp = 0.0;
                d->lock_age = 0.0;
                fill -= over;
            } else if (over > (double)avail) {
                /* the clock says more than the ring holds: start over */
                skip_frames(d, avail);
            }
        }
    }

    if (d->state == ST_RUN) {
        const double ratio = control(d, fill - d->target, (double)n / d->rate);
        const uint32_t need = bm_resampler_needed(d->rs, ratio, n);
        const size_t have = bm_ring_read_avail(d->ring) / d->fsz;
        if (need > have || need > d->scratch_frames) {
            lose_lock(d);       /* ran dry */
        } else {
            const size_t bytes = (size_t)need * d->fsz;
            bm_ring_span v[2];
            bm_ring_read_vec(d->ring, v);
            const bm_sample_t *in;
            if (v[0].len >= bytes) {
                in = v[0].ptr;                    /* frames are float-aligned */
            } else {
                memcpy(d->scratch, v[0].ptr, v[0].len);
                memcpy((char *)d->scratch + v[0].len, v[1].ptr, bytes - v[0].len);
                in = d->scratch;
            }
            bm_resampler_process(d->rs, ratio, in, need, out, n);
            bm_ring_read_advance(d->ring, bytes);
            d->read_total += need;
            atomic_fetch_add_explicit(&d->st_resampled, need, memory_order_relaxed);
            atomic_fetch_add_explicit(&d->st_out, n, memory_order_relaxed);

            if (d->fade_in) {
                /* coming out of silence: no click */
                const float step = 1.0f / (float)n;
                for (uint32_t c = 0; c < d->cfg.channels; c++)
                    for (uint32_t i = 0; i < n; i++) out[c][i] *= (float)i * step;
                d->fade_in = false;
            }
            publish_pull_stats(d);
            return;
        }
    }

    silence(d, out, n);
    publish_pull_stats(d);
}

void bm_drift_pull(bm_drift *d, bm_sample_t *const *out, uint32_t frames, uint64_t time_ns)
{
    const uint32_t block = d->cfg.block_frames;
    if (frames <= block) {
        pull_block(d, out, frames, time_ns);
        return;
    }
    /* more than one block at once: piece by piece */
    bm_sample_t *ptrs[BM_MAX_INPUTS];
    const uint32_t nch = d->cfg.channels < BM_MAX_INPUTS ? d->cfg.channels : BM_MAX_INPUTS;
    for (uint32_t done = 0; done < frames;) {
        const uint32_t n = frames - done < block ? frames - done : block;
        for (uint32_t c = 0; c < nch; c++) ptrs[c] = out[c] + done;
        pull_block(d, ptrs, n, time_ns + (uint64_t)done * 1000000000ull / d->cfg.sample_rate);
        done += n;
    }
}

void bm_drift_get_stats(bm_drift *d, bm_drift_stats *out)
{
    memset(out, 0, sizeof *out);
    out->ratio = bits_dbl(atomic_load_explicit(&d->st_ratio_bits, memory_order_relaxed));
    out->drift_ppm = bits_dbl(atomic_load_explicit(&d->st_drift_bits, memory_order_relaxed));
    out->fill_error = bits_dbl(atomic_load_explicit(&d->st_err_bits, memory_order_relaxed));
    out->fill_frames = (uint32_t)(bm_ring_read_avail(d->ring) / d->fsz);
    out->latency_frames = d->latency;
    out->resyncs = atomic_load_explicit(&d->st_resyncs, memory_order_relaxed);
    out->locked = atomic_load_explicit(&d->st_locked, memory_order_relaxed);
    out->frames_pushed = atomic_load_explicit(&d->st_pushed, memory_order_relaxed);
    out->frames_dropped = atomic_load_explicit(&d->st_dropped, memory_order_relaxed);
    out->frames_resampled = atomic_load_explicit(&d->st_resampled, memory_order_relaxed);
    out->frames_skipped = atomic_load_explicit(&d->st_skipped, memory_order_relaxed);
    out->frames_out = atomic_load_explicit(&d->st_out, memory_order_relaxed);
}
