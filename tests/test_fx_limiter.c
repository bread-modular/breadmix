/*
 * test_fx_limiter.c - "limiter" (bm_fx.h): never above the ceiling, by gain
 * and not by clipping; the audio delayed by the constant latency; the
 * look-ahead starts the gain's ramp exactly that early; release and auto
 * release; drive; stereo linked; look-ahead edits while it plays.
 */
#include "bm_test.h"
#include "test_fx_util.h"

static bm_processor *limiter(uint32_t rate, uint32_t ch, float drive, float ceil, float la_ms,
                             bool auto_rel, float rel_ms)
{
    bm_processor *p = fxt_make("limiter", rate, ch);
    if (!p) return NULL;
    fxt_set(p, "drive", drive);
    fxt_set(p, "ceiling", ceil);
    fxt_set(p, "lookahead", la_ms);
    fxt_set(p, "auto", auto_rel);
    fxt_set(p, "release", rel_ms);
    p->vt->reset(p);
    return p;
}

static uint32_t frames_of(double ms, uint32_t rate) { return (uint32_t)lround(ms * 0.001 * rate); }

BM_TEST(output_never_exceeds_the_ceiling)
{
    static const uint32_t rates[] = { 44100, 48000, 96000 };
    static const float las[] = { 0.0f, 0.1f, 1.5f, 5.0f };
    static const float ceils[] = { -1.0f, -12.0f };
    for (unsigned r = 0; r < 3; r++) {
        const size_t n = rates[r] / 2;
        float *l = fxt_alloc(n), *rr = fxt_alloc(n);
        for (unsigned a = 0; a < 4; a++) {
            for (unsigned c = 0; c < 2; c++) {
                for (int au = 0; au < 2; au++) {
                    bm_processor *p = limiter(rates[r], 2, 24, ceils[c], las[a], au, 5);
                    BM_REQUIRE(p != NULL);
                    /* noise, a spike train and a tone, louder and louder */
                    fxt_noise(l, n, 1.0, 3 + a);
                    fxt_sine(rr, n, rates[r], 97, 1.0);
                    for (size_t i = 0; i < n; i++) {
                        float ramp = (float)i / (float)n * 4.0f;
                        l[i] *= ramp;
                        rr[i] = rr[i] * ramp + (i % 1009 == 0 ? 8.0f : 0.0f);
                    }
                    float *io[2] = { l, rr };
                    fxt_run(p, io, 2, n, 97);
                    double lim = pow(10.0, ceils[c] / 20.0) * (1.0 + 1e-6);
                    double pk = fxt_peak(l, 0, n), pr = fxt_peak(rr, 0, n);
                    if (pk > lim || pr > lim)
                        BM_FAIL_("%u Hz look-ahead %g ms ceiling %g auto %d: peaks %.7f %.7f > %.7f",
                                 rates[r], las[a], ceils[c], au, pk, pr, lim);
                    BM_CHECK(pk > 0.9 * lim);   /* and it is used */
                    fxt_free(p);
                }
            }
        }
        free(l);
        free(rr);
    }
}

/* With a look-ahead the ceiling is kept by turning the gain down before a
 * peak: few samples sit at the ceiling.  A clipper flattens every crest. */
BM_TEST(it_limits_by_gain_not_by_clipping)
{
    const uint32_t rate = 48000;
    const size_t n = rate;
    float *x = fxt_alloc(n);
    bm_processor *p = limiter(rate, 1, 12, -1, 1.5f, true, 100);
    BM_REQUIRE(p != NULL);
    fxt_sine(x, n, rate, 220, 0.9);   /* +12 dB of drive: 4 x over the ceiling */
    fxt_run_mono(p, x, n, 256);
    const double ceil = pow(10.0, -1.0 / 20.0);
    size_t at_ceiling = 0;
    for (size_t i = n / 2; i < n; i++) if (fabs(x[i]) > ceil * 0.999) at_ceiling++;
    /* a sine whose crest is at the ceiling spends 2.9 % of its time within
     * 0.1 % of it, the sine clipped here 84 % */
    BM_CHECK(at_ceiling < (n / 2) / 25);
    /* what comes out is a sine at the ceiling, its third harmonic 40 dB down */
    BM_CHECK_NEAR(fxt_db(fxt_tone(x, n / 2, n, rate, 220)), -1.0, 0.1);
    BM_CHECK(fxt_tone(x, n / 2, n, rate, 660) < 0.01 * fxt_tone(x, n / 2, n, rate, 220));
    fxt_free(p);
    free(x);
}

BM_TEST(quiet_audio_passes_delayed_by_the_latency)
{
    static const uint32_t rates[] = { 44100, 48000, 96000, 192000 };
    for (unsigned r = 0; r < 4; r++) {
        for (int la = 0; la <= 5; la += 5) {
            /* drive 6 dB, ceiling -6 dB: x 2, and nothing reaches the ceiling */
            bm_processor *p = limiter(rates[r], 1, 6.0206f, -6.0206f, (float)la, true, 100);
            BM_REQUIRE(p != NULL);
            const uint32_t D = p->vt->latency_frames(p);
            BM_CHECK_EQ_U(D, frames_of(5.0, rates[r]));
            const size_t n = rates[r] / 10;
            float *x = fxt_alloc(n), *y = fxt_alloc(n);
            fxt_noise(x, n, 0.2, 31);
            memcpy(y, x, n * sizeof(float));
            fxt_run_mono(p, y, n, 128);
            double err = 0.0;
            for (size_t i = 0; i < D; i++) err = fmax(err, fabs(y[i]));
            for (size_t i = D; i < n; i++) err = fmax(err, fabs(y[i] - 2.0 * x[i - D]));
            if (err > 1e-6) BM_FAIL_("%u Hz look-ahead %d ms: off by %g", rates[r], la, err);
            fxt_free(p);
            free(x);
            free(y);
        }
    }
}

/*
 * DC at 0.1 with one sample at 1.0 (ceiling 0.5): the gain on the DC drops
 * first at the output sample L frames before the peak, not one earlier, and
 * the peak itself comes out at the ceiling.
 */
BM_TEST(look_ahead_starts_the_ramp_exactly_that_early)
{
    const uint32_t rate = 48000;
    static const float las[] = { 0.0f, 0.5f, 1.5f, 5.0f };
    for (unsigned a = 0; a < 4; a++) {
        bm_processor *p = limiter(rate, 1, 0, -6.0206f, las[a], false, 50);
        BM_REQUIRE(p != NULL);
        const uint32_t D = p->vt->latency_frames(p), L = frames_of(las[a], rate);
        const size_t n = 4800, N = 2000;
        float *x = fxt_alloc(n);
        for (size_t i = 0; i < n; i++) x[i] = 0.1f;
        x[N] = 1.0f;
        fxt_run_mono(p, x, n, 64);
        /* output frame s carries input frame s - D */
        BM_CHECK_NEAR(x[N - L - 1 + D], 0.1, 1e-6);
        if (L > 0 && !(x[N - L + D] < 0.1f * (1.0f - 1e-4f)))
            BM_FAIL_("look-ahead %g ms: no ramp at L = %u frames before the peak (%.8f)", las[a], L, x[N - L + D]);
        BM_CHECK_NEAR(x[N + D], 0.5, 1e-5);
        for (size_t i = N - L + D; i < N + D; i++) BM_CHECK(x[i] <= x[i - 1] + 1e-9f);   /* a ramp down */
        fxt_free(p);
        free(x);
    }
}

/* Frames after the peak until the gain on the DC is back within 1 dB. */
static size_t recovery(bm_processor *p, uint32_t rate, size_t burst)
{
    const size_t n = rate * 4, N = rate / 10;
    float *x = fxt_alloc(n);
    for (size_t i = 0; i < n; i++) x[i] = 0.1f;
    for (size_t i = N; i < N + burst; i++) x[i] = (i % 2 ? 1.0f : -1.0f) * 4.0f;   /* 32 dB over the DC */
    fxt_run_mono(p, x, n, 128);
    const uint32_t D = p->vt->latency_frames(p);
    size_t i = N + burst + D;
    while (i < n && !(x[i] >= 0.1f * 0.891f)) i++;
    free(x);
    return i - (N + burst + D);
}

BM_TEST(release_sets_how_fast_the_gain_returns)
{
    static const uint32_t rates[] = { 44100, 96000 };
    for (unsigned r = 0; r < 2; r++) {
        const uint32_t rate = rates[r];
        bm_processor *fast = limiter(rate, 1, 0, -1, 1, false, 10);
        bm_processor *slow = limiter(rate, 1, 0, -1, 1, false, 300);
        BM_REQUIRE(fast && slow);
        double tf = (double)recovery(fast, rate, 10) / rate, ts = (double)recovery(slow, rate, 10) / rate;
        /* the gain came down by ~32 dB, so ~0.97 of the way: back within 1 dB
         * after ln(0.97 / 0.109) ~ 2.2 time constants */
        if (fabs(tf / 0.010 - 2.2) > 0.4 || fabs(ts / 0.300 - 2.2) > 0.4)
            BM_FAIL_("%u Hz: release 10 ms took %.4f s, 300 ms took %.4f s", rate, tf, ts);
        fxt_free(fast);
        fxt_free(slow);
    }
}

BM_TEST(auto_release_depends_on_the_program)
{
    const uint32_t rate = 48000;
    bm_processor *p = limiter(rate, 1, 0, -1, 1, true, 100);
    BM_REQUIRE(p != NULL);
    double lone = (double)recovery(p, rate, 48) / rate;              /* 1 ms of peaks */
    p->vt->reset(p);
    double sustained = (double)recovery(p, rate, 2 * rate) / rate;   /* 2 s of them */
    /* a lone peak lets go with the fast stage (30 ms), a long stretch of
     * limiting with the slow one (1 s) */
    if (!(lone < 0.15 && sustained > 0.5 && sustained > 5.0 * lone))
        BM_FAIL_("lone peak %.3f s, sustained %.3f s", lone, sustained);
    fxt_free(p);
}

BM_TEST(drive_raises_the_level_below_the_ceiling)
{
    const uint32_t rate = 48000;
    const size_t n = rate / 2;
    float *x = fxt_alloc(n);
    bm_processor *p = limiter(rate, 1, 12, -1, 1.5f, true, 100);
    BM_REQUIRE(p != NULL);
    fxt_sine(x, n, rate, 1000, 0.0316);   /* -30 dBFS, -18 after the drive */
    fxt_run_mono(p, x, n, 256);
    BM_CHECK_NEAR(fxt_db(fxt_tone(x, n / 2, n, rate, 1000)), -18.0, 0.01);
    fxt_free(p);
    free(x);
}

BM_TEST(stereo_channels_share_one_gain)
{
    const uint32_t rate = 48000;
    const size_t n = rate / 2;
    float *l = fxt_alloc(n), *r = fxt_alloc(n);
    bm_processor *p = limiter(rate, 2, 0, -6, 1.5f, false, 200);
    BM_REQUIRE(p != NULL);
    fxt_sine(l, n, rate, 100, 1.0);    /* 6 dB over */
    fxt_sine(r, n, rate, 1000, 0.05);  /* far under */
    float *io[2] = { l, r };
    fxt_run(p, io, 2, n, 256);
    double gl = fxt_db(fxt_tone(l, n / 2, n, rate, 100));
    double gr = fxt_db(fxt_tone(r, n / 2, n, rate, 1000) / 0.05);
    BM_CHECK(gl < -5.5);
    BM_CHECK_NEAR(gr, gl, 0.5);   /* the quiet side is turned down as much */
    fxt_free(p);
    free(l);
    free(r);
}

/* The look-ahead moved while it plays (automation): the latency, the
 * alignment of the audio and the ceiling hold all the way. */
BM_TEST(look_ahead_edits_keep_latency_and_ceiling)
{
    const uint32_t rate = 48000;
    const size_t n = rate * 2;
    float *x = fxt_alloc(n), *y = fxt_alloc(n);
    for (int loud = 0; loud < 2; loud++) {
        bm_processor *p = limiter(rate, 1, loud ? 18.0f : 0.0f, -3, 1.5f, true, 100);
        BM_REQUIRE(p != NULL);
        const uint32_t D = p->vt->latency_frames(p);
        fxt_noise(x, n, loud ? 1.0 : 0.3, 17);
        memcpy(y, x, n * sizeof(float));
        uint32_t seed = 5;
        for (size_t at = 0; at < n; at += 333) {
            seed = seed * 1664525u + 1013904223u;
            fxt_set(p, "lookahead", (float)(seed >> 8) / 16777216.0f * 5.0f);
            size_t k = n - at < 333 ? n - at : 333;
            fxt_run_mono(p, y + at, k, (uint32_t)k);
            BM_CHECK_EQ_U(p->vt->latency_frames(p), D);
        }
        if (loud) {
            BM_CHECK(fxt_peak(y, 0, n) <= pow(10.0, -3.0 / 20.0) * (1.0 + 1e-6));
        } else {
            /* under the ceiling the audio is the input, delayed by D, whatever the look-ahead */
            double err = 0.0;
            for (size_t i = D; i < n; i++) err = fmax(err, fabs(y[i] - x[i - D]));
            BM_CHECK(err < 1e-6);
        }
        fxt_free(p);
    }
    free(x);
    free(y);
}

BM_TEST_MAIN("fx_limiter",
    BM_CASE(output_never_exceeds_the_ceiling),
    BM_CASE(it_limits_by_gain_not_by_clipping),
    BM_CASE(quiet_audio_passes_delayed_by_the_latency),
    BM_CASE(look_ahead_starts_the_ramp_exactly_that_early),
    BM_CASE(release_sets_how_fast_the_gain_returns),
    BM_CASE(auto_release_depends_on_the_program),
    BM_CASE(drive_raises_the_level_below_the_ceiling),
    BM_CASE(stereo_channels_share_one_gain),
    BM_CASE(look_ahead_edits_keep_latency_and_ceiling))
