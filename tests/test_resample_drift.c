/*
 * Tests for the drift corrector (src/resample/drift.c) without hardware:
 * two simulated clocks, a master pulling blocks and a second card pushing
 * periods at a slightly different rate, in simulated time.  An hour of
 * session runs in a few seconds, exactly repeatably.
 *
 * The second card "captures" a sine whose phase is a function of its own
 * frame count.  What comes out on the master's timeline is checked three
 * ways:
 *
 *   continuity   y[m+1] + y[m-1] - 2 cos(w') y[m] is zero for a sine.  One
 *                lost or repeated frame makes it jump to about A w^2, some
 *                hundred times the limit used here.
 *   latency      demodulating the output against a reference at the exact
 *                output frequency gives its phase, hence the delay through
 *                the buffer, to a thousandth of a frame.  A bounded delay
 *                IS "no cumulative drift"; its slope is the pitch error.
 *   book-keeping frames pushed = frames resampled + skipped + buffered,
 *                and frames resampled / frames delivered = the clock ratio.
 *
 * BM_TEST_DRIFT_HOURS sets the length of the long run (default 2 simulated
 * hours; under a sanitizer 3 minutes).
 */
#include "bm_test.h"

#include "breadmix/bm_platform.h"
#include "breadmix/bm_resample.h"

#include <stdatomic.h>
#include <stdlib.h>

#define TWO_PI 6.28318530717958647692

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define BM_TEST_SLOW_BUILD 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define BM_TEST_SLOW_BUILD 1
#endif
#endif
#ifndef BM_TEST_SLOW_BUILD
#define BM_TEST_SLOW_BUILD 0
#endif

/* ------------------------------------------------------------------------
 * The simulation
 * --------------------------------------------------------------------- */

typedef struct sim_cfg {
    uint32_t rate, block, period, channels, taps;
    double   ppm;            /* the card's clock against the master's */
    double   wander_ppm;     /* + this * sin(2 pi t / wander_s) */
    double   wander_s;
    double   stamp_jitter;   /* +- seconds, uniform, on every time stamp */
    double   push_late;      /* the capture thread runs up to this late (s) */
    double   tone_hz;
    double   check_from;     /* seconds: continuity and latency are checked */
                             /* from here (the loop has locked by then)     */
} sim_cfg;

typedef struct sim {
    sim_cfg   c;
    bm_drift *d;
    uint32_t  seed;

    /* the card */
    uint64_t  gen;           /* frames it will have captured at t_card */
    uint64_t  pushed;        /* frames handed to the corrector */
    double    t_card;        /* time its current period completes */
    double    w;             /* tone: radians per card frame */
    bool      card_off;      /* captures, but delivers nothing */

    /* the master */
    uint64_t  pulled;        /* frames delivered to the "engine" */
    double    nominal;       /* the delay the corrector is built to hold */

    /* buffers */
    bm_sample_t *in;         /* interleaved, one period */
    bm_sample_t *out[4];

    /* continuity */
    double    y1, y2;        /* the two previous output samples */
    uint64_t  run_len;       /* consecutive checked frames */
    double    max_resid;     /* worst continuity residual */

    /* latency by demodulation, in windows of `win` frames */
    uint32_t  win, win_fill;
    double    acc_i, acc_q;
    double    lat_prev;
    bool      lat_have;
    double    lat_min, lat_max;
    double    max_slope_ppm; /* largest latency change between windows, as */
                             /* a rate error */
    uint64_t  windows;
    uint64_t  silent_frames; /* output frames that were exactly 0 */
    double    ratio_min, ratio_max;
} sim;

static double sim_rand(sim *s)   /* uniform in [-1, 1) */
{
    s->seed = s->seed * 1664525u + 1013904223u;
    return (double)(s->seed >> 8) / 8388608.0 - 1.0;
}

static uint64_t sim_ns(double t)
{
    /* an offset keeps jittered stamps positive and looks like an uptime */
    return (uint64_t)llrint((t + 1000.0) * 1e9);
}

static double sim_card_rate(const sim *s, double t)
{
    double ppm = s->c.ppm;
    if (s->c.wander_s > 0.0) ppm += s->c.wander_ppm * sin(TWO_PI * t / s->c.wander_s);
    return (double)s->c.rate * (1.0 + ppm * 1e-6);
}

static bool sim_init(sim *s, const sim_cfg *c, uint32_t target_fill)
{
    memset(s, 0, sizeof *s);
    s->c = *c;
    s->seed = 12345;
    bm_drift_config dc;
    memset(&dc, 0, sizeof dc);
    dc.channels = c->channels;
    dc.sample_rate = c->rate;
    dc.block_frames = c->block;
    dc.capture_period = c->period;
    dc.target_fill = target_fill;
    dc.taps = c->taps;
    s->d = bm_drift_create(&dc);
    if (!s->d) return false;

    s->w = TWO_PI * c->tone_hz / (double)c->rate;
    s->gen = c->period;
    s->t_card = (double)c->period / sim_card_rate(s, 0.0);
    bm_drift_stats st;
    bm_drift_get_stats(s->d, &st);
    /* latency_frames = target fill + filter delay; the fill is measured at
     * the end of a block, one block later than the block's first frame */
    s->nominal = (double)st.latency_frames - (double)c->block;
    s->in = malloc((size_t)c->period * c->channels * sizeof(bm_sample_t));
    for (uint32_t ch = 0; ch < c->channels; ch++) s->out[ch] = malloc(c->block * sizeof(bm_sample_t));
    s->win = c->rate / 10u;
    s->lat_min = 1e18;
    s->lat_max = -1e18;
    s->ratio_min = 1e18;
    s->ratio_max = -1e18;
    return s->in != NULL;
}

static void sim_free(sim *s)
{
    bm_drift_destroy(s->d);
    free(s->in);
    for (uint32_t ch = 0; ch < 4; ch++) free(s->out[ch]);
}

/* Frames the card has captured at time t (a continuous number).  t is
 * within a few periods of the period being captured. */
static double sim_card_frames(const sim *s, double t)
{
    return (double)s->gen - (s->t_card - t) * sim_card_rate(s, s->t_card);
}

/* The card completes a period: the capture thread hands it over. */
static void sim_push(sim *s)
{
    const uint32_t n = s->c.period, nch = s->c.channels;
    if (!s->card_off) {
        /* frame g carries sin(w g); channel c the same shifted by c radians */
        for (uint32_t ch = 0; ch < nch; ch++) {
            const double ph = fmod(s->w * (double)(s->gen - n), TWO_PI) + (double)ch;
            /* a rotating phasor: two sin/cos per period instead of per frame */
            double cr = cos(ph), sr = sin(ph);
            const double cw = cos(s->w), sw = sin(s->w);
            for (uint32_t i = 0; i < n; i++) {
                s->in[(size_t)i * nch + ch] = (bm_sample_t)(0.5 * sr);
                const double t = cr * cw - sr * sw;
                sr = sr * cw + cr * sw;
                cr = t;
            }
        }
        const double stamp = s->t_card + s->c.stamp_jitter * sim_rand(s);
        bm_drift_push(s->d, s->in, n, sim_ns(stamp));
        s->pushed += n;
    }
    s->t_card += (double)n / sim_card_rate(s, s->t_card);
    s->gen += n;
}

static void sim_analyse(sim *s, double t_now)
{
    const uint32_t n = s->c.block;
    const bm_sample_t *y = s->out[0];
    const bool check = t_now >= s->c.check_from;
    /* radians per output frame, were the delay constant */
    const double w_out = s->w * sim_card_rate(s, t_now) / (double)s->c.rate;
    const double k2 = 2.0 * cos(w_out);

    /* Reference: the tone the card is capturing at the moment the master
     * captures each frame of this block, sin(w * card frames at that
     * moment).  A rotating phasor, seeded per block from the card's clock. */
    const double ph0 = fmod(s->w * sim_card_frames(s, t_now), TWO_PI);
    double cr = cos(ph0), sr = sin(ph0);
    const double cw = cos(w_out), sw = sin(w_out);

    for (uint32_t i = 0; i < n; i++) {
        const double v = (double)y[i];
        if (y[i] == 0.0f) s->silent_frames++;

        if (check) {
            if (s->run_len >= 2) {
                const double resid = fabs(v + s->y2 - k2 * s->y1);
                if (resid > s->max_resid) s->max_resid = resid;
            }
            s->run_len++;
        } else {
            s->run_len = 0;
        }
        s->y2 = s->y1;
        s->y1 = v;

        s->acc_i += v * sr;      /* in phase with the reference */
        s->acc_q += v * cr;
        const double t = cr * cw - sr * sw;
        sr = sr * cw + cr * sw;
        cr = t;

        if (++s->win_fill == s->win) {
            /* y = A sin(ref phase - w lat): acc_i ~ cos(w lat), acc_q ~
             * -sin(w lat).  The phase gives the delay modulo one cycle of
             * the tone (48 frames at 1 kHz): the first window takes the
             * cycle nearest the nominal delay, later ones follow on.  The
             * real fill of the ring, which the tests also bound, is what
             * rules out being a whole number of cycles off. */
            double lat = atan2(-s->acc_q, s->acc_i) / s->w;
            const double cycle = TWO_PI / s->w;
            const double near = s->lat_have ? s->lat_prev : s->nominal;
            lat += cycle * floor((near - lat) / cycle + 0.5);
            if (check) {
                if (s->lat_have && s->windows > 0) {
                    const double slope = fabs(lat - s->lat_prev) / (double)s->win * 1e6;
                    if (slope > s->max_slope_ppm) s->max_slope_ppm = slope;
                }
                if (lat < s->lat_min) s->lat_min = lat;
                if (lat > s->lat_max) s->lat_max = lat;
                s->windows++;
            }
            s->lat_prev = lat;
            s->lat_have = true;
            s->win_fill = 0;
            s->acc_i = 0.0;
            s->acc_q = 0.0;
        }
    }
    if (check) {
        bm_drift_stats st;
        bm_drift_get_stats(s->d, &st);
        if (st.ratio < s->ratio_min) s->ratio_min = st.ratio;
        if (st.ratio > s->ratio_max) s->ratio_max = st.ratio;
    }
}

/* The master delivers a block: the audio thread pulls. */
static void sim_pull(sim *s)
{
    const double t_first = (double)s->pulled / (double)s->c.rate;
    const double stamp = t_first + s->c.stamp_jitter * sim_rand(s);
    bm_drift_pull(s->d, s->out, s->c.block, sim_ns(stamp));
    sim_analyse(s, t_first);
    s->pulled += s->c.block;
}

/* Runs until the master has delivered `seconds` more.  Pushes and pulls
 * happen in the order of the moments their threads would run. */
static void sim_run(sim *s, double seconds)
{
    const uint64_t until = s->pulled + (uint64_t)(seconds * (double)s->c.rate);
    double late = s->c.push_late * 0.5 * (1.0 + sim_rand(s));
    while (s->pulled < until) {
        /* a block is handed over when its last frame has been captured */
        const double t_pull = (double)(s->pulled + s->c.block) / (double)s->c.rate + 50e-6;
        const double t_push = s->t_card + 50e-6 + late;
        if (t_push <= t_pull) {
            sim_push(s);
            late = s->c.push_late * 0.5 * (1.0 + sim_rand(s));
        } else {
            sim_pull(s);
        }
    }
}

/* Forgets what the checks have seen so far (after a deliberate upset). */
static void sim_restart_checks(sim *s, double check_from)
{
    s->c.check_from = check_from;
    s->lat_have = false;     /* windows of silence left a meaningless phase */
    s->run_len = 0;
    s->max_resid = 0.0;
    s->lat_min = 1e18;
    s->lat_max = -1e18;
    s->max_slope_ppm = 0.0;
    s->windows = 0;
    s->ratio_min = 1e18;
    s->ratio_max = -1e18;
}

static sim_cfg base_cfg(void)
{
    sim_cfg c;
    memset(&c, 0, sizeof c);
    c.rate = 48000;
    c.block = 256;
    c.period = 256;
    c.channels = 1;
    c.taps = 0;
    c.tone_hz = 1000.0;
    c.check_from = 8.0;
    return c;
}

/* The delay the corrector is built to hold, seen from outside: output
 * frame m is the card's frame (frames the card had captured when the
 * master captured frame m) - this. */
static double expected_latency(const sim *s, const bm_drift_stats *st)
{
    (void)st;
    return s->nominal;
}

static void check_books(const bm_drift_stats *st)
{
    BM_CHECK_EQ_U(st->frames_pushed,
                  st->frames_resampled + st->frames_skipped + st->fill_frames);
}

/* ------------------------------------------------------------------------
 * Tests
 * --------------------------------------------------------------------- */

BM_TEST(drift_create_and_defaults)
{
    BM_CHECK(bm_drift_create(NULL) == NULL);
    bm_drift_config dc;
    memset(&dc, 0, sizeof dc);
    BM_CHECK(bm_drift_create(&dc) == NULL);

    dc.channels = 2;
    dc.sample_rate = 48000;
    dc.block_frames = 256;
    dc.capture_period = 256;
    bm_drift *d = bm_drift_create(&dc);
    BM_REQUIRE(d != NULL);
    bm_drift_stats st;
    bm_drift_get_stats(d, &st);
    /* 256 + 256 + max(128, 96) buffered, + 24 frames of filter */
    BM_CHECK_EQ_U(st.latency_frames, 640 + 24);
    BM_CHECK_NEAR(st.ratio, 1.0, 0.0);
    BM_CHECK(!st.locked);
    BM_CHECK_EQ_U(st.resyncs, 0);

    /* pulling before anything was pushed: silence, no resync */
    static bm_sample_t a[256], b[256];
    bm_sample_t *out[2] = { a, b };
    a[3] = 1.0f;
    b[7] = 1.0f;
    bm_drift_pull(d, out, 256, 1000000);
    BM_CHECK(a[3] == 0.0f && b[7] == 0.0f);
    bm_drift_get_stats(d, &st);
    BM_CHECK_EQ_U(st.resyncs, 0);
    bm_drift_destroy(d);

    /* a target below block + period is raised */
    dc.target_fill = 10;
    d = bm_drift_create(&dc);
    BM_REQUIRE(d != NULL);
    bm_drift_get_stats(d, &st);
    BM_CHECK_EQ_U(st.latency_frames, 512 + 24);
    bm_drift_destroy(d);
    bm_drift_destroy(NULL);
}

/* A card 300 ppm fast: locks within seconds, then holds the delay to a
 * fraction of a frame and finds the 300 ppm. */
BM_TEST(drift_locks_on_a_fast_card)
{
    sim_cfg c = base_cfg();
    c.ppm = 300.0;
    sim s;
    BM_REQUIRE(sim_init(&s, &c, 0));
    sim_run(&s, 3.0);
    bm_drift_stats st;
    bm_drift_get_stats(s.d, &st);
    BM_CHECK(st.locked);
    sim_run(&s, 117.0);
    bm_drift_get_stats(s.d, &st);

    printf("   drift +300 ppm, 2 min: delay %.3f..%.3f frames (nominal %.0f), ratio %.2f ppm, "
           "worst pitch error %.2f ppm, continuity %.1e\n",
           s.lat_min, s.lat_max, expected_latency(&s, &st), (st.ratio - 1.0) * 1e6,
           s.max_slope_ppm, s.max_resid);
    BM_CHECK(st.locked);
    BM_CHECK_EQ_U(st.resyncs, 0);
    BM_CHECK_EQ_U(st.frames_dropped, 0);
    BM_CHECK_NEAR(st.drift_ppm, 300.0, 0.5);
    BM_CHECK_NEAR((st.ratio - 1.0) * 1e6, 300.0, 0.5);
    BM_CHECK(s.max_resid < 2e-5);
    BM_CHECK_NEAR(s.lat_min, expected_latency(&s, &st), 1.5);
    BM_CHECK_NEAR(s.lat_max, expected_latency(&s, &st), 1.5);
    BM_CHECK(s.lat_max - s.lat_min < 1.0);
    BM_CHECK(s.max_slope_ppm < 60.0);
    check_books(&st);
    sim_free(&s);
}

/* A slow card with a period unlike the master's block, stereo. */
BM_TEST(drift_locks_on_a_slow_card)
{
    sim_cfg c = base_cfg();
    c.ppm = -420.0;
    c.block = 128;
    c.period = 441;
    c.channels = 2;
    sim s;
    BM_REQUIRE(sim_init(&s, &c, 0));
    sim_run(&s, 60.0);
    bm_drift_stats st;
    bm_drift_get_stats(s.d, &st);
    printf("   drift -420 ppm, block 128 / period 441: delay %.3f..%.3f frames (nominal %.0f)\n",
           s.lat_min, s.lat_max, expected_latency(&s, &st));
    BM_CHECK(st.locked);
    BM_CHECK_EQ_U(st.resyncs, 0);
    BM_CHECK_NEAR(st.drift_ppm, -420.0, 1.0);
    BM_CHECK(s.max_resid < 2e-5);
    BM_CHECK_NEAR(0.5 * (s.lat_min + s.lat_max), expected_latency(&s, &st), 1.5);
    BM_CHECK(s.lat_max - s.lat_min < 1.0);
    check_books(&st);

    /* the second channel is the same tone one radian on: same continuity */
    double worst = 0.0;
    const double k2 = 2.0 * cos(s.w * (1.0 + c.ppm * 1e-6));
    for (uint32_t i = 2; i < c.block; i++) {
        double r = fabs((double)s.out[1][i] + s.out[1][i - 2] - k2 * s.out[1][i - 1]);
        if (r > worst) worst = r;
    }
    BM_CHECK(worst < 2e-5);
    sim_free(&s);
}

/* Time stamps that are off by up to a quarter of a millisecond either way,
 * and a capture thread up to 2 ms late: the delay still holds and the
 * ratio barely moves. */
BM_TEST(drift_rides_through_jitter)
{
    sim_cfg c = base_cfg();
    c.ppm = 137.0;
    c.stamp_jitter = 250e-6;
    c.push_late = 2e-3;
    c.check_from = 60.0;
    sim s;
    BM_REQUIRE(sim_init(&s, &c, 0));
    sim_run(&s, 300.0);
    bm_drift_stats st;
    bm_drift_get_stats(s.d, &st);
    printf("   drift +137 ppm, stamps +-250 us, capture up to 2 ms late: delay %.2f..%.2f frames, "
           "ratio %.1f..%.1f ppm\n",
           s.lat_min, s.lat_max, (s.ratio_min - 1.0) * 1e6, (s.ratio_max - 1.0) * 1e6);
    BM_CHECK(st.locked);
    BM_CHECK_EQ_U(st.resyncs, 0);
    BM_CHECK(s.max_resid < 2e-5);
    BM_CHECK_NEAR(0.5 * (s.lat_min + s.lat_max), expected_latency(&s, &st), 3.0);
    BM_CHECK(s.lat_max - s.lat_min < 6.0);
    /* the pitch stays within a few ppm of the truth */
    BM_CHECK((s.ratio_min - 1.0) * 1e6 > 137.0 - 15.0);
    BM_CHECK((s.ratio_max - 1.0) * 1e6 < 137.0 + 15.0);
    check_books(&st);
    sim_free(&s);
}

/* A crystal warming up: the offset wanders by +-40 ppm every five minutes. */
BM_TEST(drift_follows_a_wandering_clock)
{
    sim_cfg c = base_cfg();
    c.ppm = -80.0;
    c.wander_ppm = 40.0;
    c.wander_s = 300.0;
    c.check_from = 30.0;
    sim s;
    BM_REQUIRE(sim_init(&s, &c, 0));
    sim_run(&s, 900.0);
    bm_drift_stats st;
    bm_drift_get_stats(s.d, &st);
    /* the reference frequency is the mean one, so the measured delay
     * includes the wander's own integral: ask the corrector instead */
    printf("   drift -80 +-40 ppm wander: ratio %.1f..%.1f ppm, fill error now %.2f frames\n",
           (s.ratio_min - 1.0) * 1e6, (s.ratio_max - 1.0) * 1e6, st.fill_error);
    BM_CHECK(st.locked);
    BM_CHECK_EQ_U(st.resyncs, 0);
    BM_CHECK(s.max_resid < 2e-5);
    BM_CHECK((s.ratio_min - 1.0) * 1e6 > -125.0 && (s.ratio_min - 1.0) * 1e6 < -110.0);
    BM_CHECK((s.ratio_max - 1.0) * 1e6 < -35.0 && (s.ratio_max - 1.0) * 1e6 > -50.0);
    BM_CHECK(fabs(st.fill_error) < 4.0);
    check_books(&st);
    sim_free(&s);
}

/* The card stops delivering for half a second (unplugged, or its driver
 * stalled) and comes back: silence meanwhile, one resync, lock again, and
 * the drift estimate was not forgotten. */
BM_TEST(drift_card_dropout_recovers)
{
    sim_cfg c = base_cfg();
    c.ppm = 250.0;
    sim s;
    BM_REQUIRE(sim_init(&s, &c, 0));
    sim_run(&s, 30.0);
    bm_drift_stats st;
    bm_drift_get_stats(s.d, &st);
    BM_REQUIRE(st.locked && st.resyncs == 0);

    const uint64_t silent_before = s.silent_frames;
    s.card_off = true;
    sim_run(&s, 0.5);
    bm_drift_get_stats(s.d, &st);
    BM_CHECK(!st.locked);
    BM_CHECK_EQ_U(st.resyncs, 1);
    /* silent for the half second less what was buffered */
    BM_CHECK(s.silent_frames - silent_before > 24000 - 1024);
    BM_CHECK_EQ_U(st.fill_frames, 0);
    BM_CHECK_NEAR(st.drift_ppm, 250.0, 2.0);

    s.card_off = false;
    sim_run(&s, 1.5);
    bm_drift_get_stats(s.d, &st);
    BM_CHECK(st.locked);
    BM_CHECK_EQ_U(st.resyncs, 1);

    sim_restart_checks(&s, 36.0);
    sim_run(&s, 30.0);
    bm_drift_get_stats(s.d, &st);
    printf("   drift dropout 0.5 s: 1 resync, afterwards delay %.3f..%.3f frames (nominal %.0f)\n",
           s.lat_min, s.lat_max, expected_latency(&s, &st));
    BM_CHECK(st.locked);
    BM_CHECK_EQ_U(st.resyncs, 1);
    BM_CHECK(s.max_resid < 2e-5);
    BM_CHECK_NEAR(0.5 * (s.lat_min + s.lat_max), expected_latency(&s, &st), 1.5);
    BM_CHECK_NEAR(st.drift_ppm, 250.0, 1.0);
    check_books(&st);
    sim_free(&s);
}

/* The capture thread reports a break (its card had an xrun): one resync. */
BM_TEST(drift_push_reset_recentres)
{
    sim_cfg c = base_cfg();
    c.ppm = -150.0;
    sim s;
    BM_REQUIRE(sim_init(&s, &c, 0));
    sim_run(&s, 20.0);
    bm_drift_stats st;
    bm_drift_get_stats(s.d, &st);
    BM_REQUIRE(st.locked && st.resyncs == 0);

    /* the card loses 30 ms and says so */
    s.t_card += 0.030;
    s.gen += 1440;
    bm_drift_push_reset(s.d);
    sim_run(&s, 1.5);
    bm_drift_get_stats(s.d, &st);
    BM_CHECK_EQ_U(st.resyncs, 1);
    BM_CHECK(st.locked);

    sim_restart_checks(&s, 25.0);
    sim_run(&s, 20.0);
    bm_drift_get_stats(s.d, &st);
    BM_CHECK_EQ_U(st.resyncs, 1);
    BM_CHECK(s.max_resid < 2e-5);
    BM_CHECK_NEAR(0.5 * (s.lat_min + s.lat_max), expected_latency(&s, &st), 1.5);
    BM_CHECK(s.lat_max - s.lat_min < 1.0);
    check_books(&st);
    sim_free(&s);
}

/* The master stalls for 300 ms (its own xrun): the buffer overflows its
 * bounds, is re-centred, and the delay is back where it belongs. */
BM_TEST(drift_master_stall_recentres)
{
    sim_cfg c = base_cfg();
    c.ppm = 90.0;
    sim s;
    BM_REQUIRE(sim_init(&s, &c, 0));
    sim_run(&s, 20.0);
    bm_drift_stats st;
    bm_drift_get_stats(s.d, &st);
    BM_REQUIRE(st.locked && st.resyncs == 0);

    /* The card keeps pushing while the master is away.  The master's frame
     * counter is continuous but 300 ms of its time are missing; in this
     * simulation master time is its frame counter, so the card's clock is
     * moved back afterwards instead (the same thing seen from the master).
     * What the corrector sees is what a stall looks like to it: 300 ms of
     * pushes without a pull, then stamps that do not fit the clock line. */
    const double resume = s.t_card + 0.300;
    while (s.t_card < resume) sim_push(&s);
    s.t_card -= 0.300;
    sim_run(&s, 2.5);
    bm_drift_get_stats(s.d, &st);
    BM_CHECK(st.resyncs >= 1 && st.resyncs <= 3);
    BM_CHECK(st.locked);
    const uint64_t resyncs = st.resyncs;

    sim_restart_checks(&s, 26.0);
    sim_run(&s, 20.0);
    bm_drift_get_stats(s.d, &st);
    BM_CHECK_EQ_U(st.resyncs, resyncs);
    BM_CHECK(s.max_resid < 2e-5);
    BM_CHECK_NEAR(0.5 * (s.lat_min + s.lat_max), expected_latency(&s, &st), 1.5);
    BM_CHECK(st.fill_frames < 2 * 640);
    check_books(&st);
    sim_free(&s);
}

/* Beyond the correction range the loop cannot hold: it must not creep
 * away silently, it resyncs (and says so) and keeps the delay bounded. */
BM_TEST(drift_out_of_range_resyncs_but_stays_bounded)
{
    sim_cfg c = base_cfg();
    c.ppm = 3000.0;          /* limit: 1000 */
    c.check_from = 1e9;
    sim s;
    BM_REQUIRE(sim_init(&s, &c, 0));
    uint32_t worst_fill = 0;
    for (int i = 0; i < 600; i++) {
        sim_run(&s, 0.1);
        bm_drift_stats st;
        bm_drift_get_stats(s.d, &st);
        if (st.fill_frames > worst_fill) worst_fill = st.fill_frames;
    }
    bm_drift_stats st;
    bm_drift_get_stats(s.d, &st);
    BM_CHECK(st.resyncs >= 5);
    BM_CHECK(st.ratio <= 1.001 + 1e-9);
    BM_CHECK(worst_fill <= 2 * 640 + 2 * 256);
    check_books(&st);
    sim_free(&s);
}

/*
 * The long run: hours of session, a card 275 ppm off whose crystal wanders,
 * jittery time stamps, a capture thread that is sometimes late.  Nothing
 * may be lost, repeated or pile up.
 */
BM_TEST(drift_long_run)
{
    double hours = BM_TEST_SLOW_BUILD ? 0.05 : 2.0;
    const char *env = getenv("BM_TEST_DRIFT_HOURS");
    if (env && atof(env) > 0.0) hours = atof(env);

    sim_cfg c = base_cfg();
    c.ppm = 275.0;
    c.wander_ppm = 6.0;
    c.wander_s = 1800.0;
    c.stamp_jitter = 100e-6;
    c.push_late = 1e-3;
    c.check_from = 60.0;
    sim s;
    BM_REQUIRE(sim_init(&s, &c, 0));

    const uint64_t t0 = bm_time_ns();
    uint32_t fill_min = UINT32_MAX, fill_max = 0;
    double err_max = 0.0;
    const double total = hours * 3600.0;
    for (double done = 0.0; done < total; done += 10.0) {
        sim_run(&s, total - done < 10.0 ? total - done : 10.0);
        if (done < 60.0) continue;
        bm_drift_stats st;
        bm_drift_get_stats(s.d, &st);
        if (st.fill_frames < fill_min) fill_min = st.fill_frames;
        if (st.fill_frames > fill_max) fill_max = st.fill_frames;
        if (fabs(st.fill_error) > err_max) err_max = fabs(st.fill_error);
    }
    const double wall = (double)(bm_time_ns() - t0) / 1e9;

    bm_drift_stats st;
    bm_drift_get_stats(s.d, &st);
    const double nominal = expected_latency(&s, &st);
    /* frames taken from the card per frame delivered, against the clocks */
    const double used_ratio = (double)st.frames_resampled / (double)st.frames_out;
    const double t_end = (double)s.pulled / (double)c.rate;
    const double true_ratio = sim_card_frames(&s, t_end) / (double)s.pulled;

    printf("   drift long run: %.2f h simulated in %.1f s (%.0fx real time)\n", hours, wall,
           total / wall);
    printf("     card +275 ppm, +-6 ppm wander, stamps +-100 us, capture up to 1 ms late\n");
    printf("     frames: %llu pushed, %llu resampled, %llu skipped, %llu dropped, %u buffered\n",
           (unsigned long long)st.frames_pushed, (unsigned long long)st.frames_resampled,
           (unsigned long long)st.frames_skipped, (unsigned long long)st.frames_dropped,
           (unsigned)st.fill_frames);
    printf("     resyncs %llu; buffer %u..%u frames; smoothed fill error <= %.2f frames\n",
           (unsigned long long)st.resyncs, (unsigned)fill_min, (unsigned)fill_max, err_max);
    printf("     delay %.2f..%.2f frames (nominal %.0f); ratio %.2f..%.2f ppm; continuity %.1e\n",
           s.lat_min, s.lat_max, nominal, (s.ratio_min - 1.0) * 1e6, (s.ratio_max - 1.0) * 1e6,
           s.max_resid);
    printf("     consumed / delivered = 1 %+.3f ppm; the clocks: 1 %+.3f ppm\n",
           (used_ratio - 1.0) * 1e6, (true_ratio - 1.0) * 1e6);

    BM_CHECK(st.locked);
    BM_CHECK_EQ_U(st.resyncs, 0);
    BM_CHECK_EQ_U(st.frames_dropped, 0);
    check_books(&st);
    /* the only frames ever thrown away are those of the first centring */
    BM_CHECK(st.frames_skipped <= 2 * 640);
    /* no discontinuity anywhere */
    BM_CHECK(s.max_resid < 2e-5);
    BM_CHECK_EQ_U(s.run_len + (uint64_t)(60.0 * c.rate), s.pulled);
    /* the delay never left a band of a few frames around its nominal value */
    BM_CHECK(s.lat_min > nominal - 5.0);
    BM_CHECK(s.lat_max < nominal + 5.0);
    BM_CHECK(err_max < 3.0);
    /* The real buffer after a pull: the target less the block just taken
     * (384), less up to a period not yet handed over and 1 ms of lateness;
     * never dry, never above. */
    BM_CHECK(fill_min >= 32);
    BM_CHECK(fill_max <= 400);
    /* What went through is what the card produced meanwhile: all its
     * frames but those still on their way (the delay) and the few skipped
     * when the loop first centred.  The difference does not grow. */
    const double on_the_way = sim_card_frames(&s, t_end) -
                              (double)(st.frames_resampled + st.frames_skipped);
    BM_CHECK(on_the_way > 0.0 && on_the_way < 2.0 * 640.0);
    BM_CHECK(fabs(used_ratio - true_ratio) * (double)st.frames_out < 2.0 * 640.0);
    BM_CHECK(s.ratio_min > 1.0 + 255e-6 && s.ratio_max < 1.0 + 295e-6);
    sim_free(&s);
}

/* ------------------------------------------------------------------------
 * Two real threads, real time: what ThreadSanitizer looks at
 * --------------------------------------------------------------------- */

typedef struct thr_ctx {
    bm_drift *d;
    uint32_t  rate, period;
    double    ppm;
    atomic_bool run;
} thr_ctx;

static void thr_capture(void *arg)
{
    thr_ctx *t = arg;
    static bm_sample_t buf[512];
    const uint64_t t0 = bm_time_ns();
    uint64_t pushed = 0;
    const double rate = (double)t->rate * (1.0 + t->ppm * 1e-6);
    while (atomic_load(&t->run)) {
        pushed += t->period;
        const uint64_t due = t0 + (uint64_t)((double)pushed / rate * 1e9);
        bm_sleep_until_ns(due);
        for (uint32_t i = 0; i < t->period; i++) buf[i] = 0.25f;
        bm_drift_push(t->d, buf, t->period, due);
    }
}

BM_TEST(drift_two_threads)
{
    bm_drift_config dc;
    memset(&dc, 0, sizeof dc);
    dc.channels = 1;
    dc.sample_rate = 48000;
    dc.block_frames = 256;
    dc.capture_period = 256;
    dc.target_fill = 256 + 256 + 480;      /* 10 ms of slack: a busy test machine */
    bm_drift *d = bm_drift_create(&dc);
    BM_REQUIRE(d != NULL);

    thr_ctx ctx;
    ctx.d = d;
    ctx.rate = 48000;
    ctx.period = 256;
    ctx.ppm = 400.0;
    atomic_init(&ctx.run, true);
    bm_thread *th = bm_thread_create("cap-test", BM_PRIO_NORMAL, thr_capture, &ctx);
    BM_REQUIRE(th != NULL);

    static bm_sample_t out[256];
    bm_sample_t *outp[1] = { out };
    const uint64_t t0 = bm_time_ns();
    uint64_t pulled = 0, live = 0;
    const uint32_t blocks = BM_TEST_SLOW_BUILD ? 300 : 560;      /* 1.6 / 3 s */
    for (uint32_t b = 0; b < blocks; b++) {
        const uint64_t first = t0 + pulled * 1000000000ull / 48000ull;
        bm_sleep_until_ns(first + 256ull * 1000000000ull / 48000ull);
        bm_drift_pull(d, outp, 256, first);
        pulled += 256;
        if (out[255] != 0.0f) live++;
        if (b % 50 == 0) {
            bm_drift_stats st;
            bm_drift_get_stats(d, &st);       /* a third thread's view */
            BM_CHECK(st.ratio > 0.99 && st.ratio < 1.01);
        }
    }
    atomic_store(&ctx.run, false);
    bm_thread_join(th);

    bm_drift_stats st;
    bm_drift_get_stats(d, &st);
    check_books(&st);
    BM_CHECK(st.frames_out > 0);
    BM_CHECK(live > blocks / 2);
    /* a loaded machine may cost a resync; it must not be a habit */
    BM_CHECK(st.resyncs <= 5);
    bm_drift_destroy(d);
}

BM_TEST_MAIN("drift",
             BM_CASE(drift_create_and_defaults),
             BM_CASE(drift_locks_on_a_fast_card),
             BM_CASE(drift_locks_on_a_slow_card),
             BM_CASE(drift_rides_through_jitter),
             BM_CASE(drift_follows_a_wandering_clock),
             BM_CASE(drift_card_dropout_recovers),
             BM_CASE(drift_push_reset_recentres),
             BM_CASE(drift_master_stall_recentres),
             BM_CASE(drift_out_of_range_resyncs_but_stays_bounded),
             BM_CASE(drift_long_run),
             BM_CASE(drift_two_threads))
