/*
 * test_fx_dynamics.c - the compressors of bm_fx.h:
 *   "multiband"  the bands add up flat, each is keyed by itself, the static
 *                curve, the splits, solo, band gains, amount, RMS;
 *   "compressor" fully wet by default; the static curve with its knee;
 *                make-up; the mix (0 = the input, dry and wet aligned,
 *                parallel compression); stereo linked; attack and release
 *                the same in seconds at every rate;
 *   "glue"       latency and dry / wet; the reduction of each ratio; range;
 *                side-chain high pass; attack; release A; soft clip.
 */
#include "bm_test.h"
#include "test_fx_util.h"

#define RATE 48000u

/* Output amplitude of a tone at f, amplitude amp, through p (mono), over the
 * last half of `seconds`; p is reset first. */
static double tone_out(bm_processor *p, double f, double amp, double seconds)
{
    size_t n = (size_t)(RATE * seconds);
    float *x = fxt_alloc(n);
    fxt_sine(x, n, RATE, f, amp);
    p->vt->reset(p);
    fxt_run_mono(p, x, n, 256);
    double a = fxt_tone(x, n / 2, n, RATE, f);
    free(x);
    return a;
}

/* ---- multiband ------------------------------------------------------------ */

/* A multiband with every band's compressor neutral. */
static bm_processor *multiband(void)
{
    bm_processor *p = fxt_make("multiband", RATE, 1);
    if (!p) return NULL;
    static const char *const bands[] = { "lo", "mid", "hi" };
    char id[32];
    for (int b = 0; b < 3; b++) {
        snprintf(id, sizeof id, "%s_ratio", bands[b]);
        fxt_set(p, id, 1);
    }
    fxt_set(p, "knee", 0);
    p->vt->reset(p);
    return p;
}

BM_TEST(multiband_bands_add_up_flat)
{
    static const float splits[][2] = { { 120, 2500 }, { 40, 10000 }, { 800, 1000 } };
    static const double fs[] = { 24, 40, 80, 120, 300, 800, 1000, 2500, 5000, 10000, 18000 };
    static const uint32_t rates[] = { 44100, 48000, 96000 };
    for (unsigned r = 0; r < 3; r++) {
        for (unsigned s = 0; s < 3; s++) {
            bm_processor *p = fxt_make("multiband", rates[r], 1);
            BM_REQUIRE(p != NULL);
            fxt_set(p, "amount", 0);
            fxt_set(p, "split_lo", splits[s][0]);
            fxt_set(p, "split_hi", splits[s][1]);
            for (unsigned i = 0; i < sizeof fs / sizeof fs[0]; i++) {
                double g = fxt_sine_gain_db(p, rates[r], fs[i], 0.5, 0.5);
                if (fabs(g) > 0.02)
                    BM_FAIL_("%u Hz, splits %g / %g: %g Hz at %.3f dB", rates[r], splits[s][0], splits[s][1], fs[i], g);
            }
            fxt_free(p);
        }
    }
}

BM_TEST(multiband_each_band_is_keyed_by_itself)
{
    const size_t n = RATE;
    float *x = fxt_alloc(n), *y = fxt_alloc(n);
    bm_processor *p = multiband();
    BM_REQUIRE(p != NULL);
    fxt_set(p, "lo_thr", -40);
    fxt_set(p, "lo_ratio", 10);
    /* a loud bass and a quiet treble together */
    fxt_sine(x, n, RATE, 60, 0.5);
    fxt_add_sine(x, n, RATE, 5000, 0.05);
    memcpy(y, x, n * sizeof(float));
    p->vt->reset(p);
    fxt_run_mono(p, y, n, 256);
    double bass = fxt_tone(y, n / 2, n, RATE, 60), treble = fxt_tone(y, n / 2, n, RATE, 5000);
    BM_CHECK(fxt_db(bass / 0.5) < -15.0);              /* 34 dB over, 10:1 */
    BM_CHECK_NEAR(fxt_db(treble / 0.05), 0.0, 0.1);    /* not ducked by the bass */
    fxt_free(p);
    free(x);
    free(y);
}

BM_TEST(multiband_static_curve)
{
    /* the mid band alone (splits far away), a 1 kHz tone with its peak at
     * -6 dBFS: peak detector, fast attack and a release that holds a crest
     * to the next (and forgets the onset within the second) */
    struct { float thr, ratio, amount; int rms; double want_db; } cases[] = {
        { -24, 3, 100, 0, -6.0 - (1 - 1.0 / 3) * 18 },            /* -18 */
        { -24, 1, 100, 0, -6.0 },
        { -24, 3, 50,  0, -6.0 - 0.5 * (1 - 1.0 / 3) * 18 },      /* -12 */
        { -24, 20, 100, 0, -6.0 - (1 - 1.0 / 20) * 18 },
        { -24, 3, 100, 1, -6.0 - (1 - 1.0 / 3) * (18 - 3.01) },  /* RMS: 3 dB under the peak */
        { 0, 4, 100, 0, -6.0 },                                  /* under the threshold */
    };
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        bm_processor *p = multiband();
        BM_REQUIRE(p != NULL);
        fxt_set(p, "split_lo", 40);
        fxt_set(p, "split_hi", 10000);
        fxt_set(p, "mid_thr", cases[i].thr);
        fxt_set(p, "mid_ratio", cases[i].ratio);
        fxt_set(p, "mid_attack", 0.1f);
        fxt_set(p, "mid_release", 200);
        fxt_set(p, "amount", cases[i].amount);
        fxt_set(p, "detector", (float)cases[i].rms);
        double got = fxt_db(tone_out(p, 1000, 0.5012, 1.0));
        if (fabs(got - cases[i].want_db) > 0.3)
            BM_FAIL_("case %u: %.2f dBFS, want %.2f", i, got, cases[i].want_db);
        fxt_free(p);
    }
}

BM_TEST(multiband_soft_knee_bends_the_curve)
{
    /* at the threshold a 6 dB knee already reduces by slope x 3^2 / 12 */
    bm_processor *p = multiband();
    BM_REQUIRE(p != NULL);
    fxt_set(p, "split_lo", 40);
    fxt_set(p, "split_hi", 10000);
    fxt_set(p, "mid_thr", -6);
    fxt_set(p, "mid_ratio", 4);
    fxt_set(p, "mid_attack", 0.1f);
    fxt_set(p, "mid_release", 200);
    double hard = fxt_db(tone_out(p, 1000, 0.5012, 1.0));
    fxt_set(p, "knee", 1);
    double soft = fxt_db(tone_out(p, 1000, 0.5012, 1.0));
    BM_CHECK_NEAR(hard, -6.0, 0.1);
    BM_CHECK_NEAR(soft, -6.0 - 0.75 * 9.0 / 12.0, 0.1);
    fxt_free(p);
}

BM_TEST(multiband_split_moves_a_tone_between_bands)
{
    bm_processor *p = multiband();
    BM_REQUIRE(p != NULL);
    fxt_set(p, "lo_thr", -40);
    fxt_set(p, "lo_ratio", 20);
    fxt_set(p, "split_lo", 80);     /* 400 Hz in the mid band: untouched */
    double in_mid = fxt_db(tone_out(p, 400, 0.5, 1.0) / 0.5);
    fxt_set(p, "split_lo", 800);    /* now in the low band: compressed */
    double in_low = fxt_db(tone_out(p, 400, 0.5, 1.0) / 0.5);
    BM_CHECK_NEAR(in_mid, 0.0, 0.2);
    BM_CHECK(in_low < -20.0);
    fxt_free(p);
}

BM_TEST(multiband_solo_band_gain_and_switch)
{
    bm_processor *p = multiband();
    BM_REQUIRE(p != NULL);
    fxt_set(p, "split_lo", 100);
    fxt_set(p, "split_hi", 4000);
    fxt_set(p, "solo", 2);          /* mid */
    BM_CHECK(fxt_db(tone_out(p, 30, 0.5, 1.0) / 0.5) < -40.0);
    BM_CHECK(fxt_db(tone_out(p, 15000, 0.5, 0.5) / 0.5) < -40.0);
    BM_CHECK_NEAR(fxt_db(tone_out(p, 800, 0.5, 0.5) / 0.5), 0.0, 0.1);
    fxt_set(p, "solo", 0);
    fxt_set(p, "mid_gain", 6);
    fxt_set(p, "output", -3);
    BM_CHECK_NEAR(fxt_db(tone_out(p, 800, 0.1, 0.5) / 0.1), 3.0, 0.1);
    BM_CHECK_NEAR(fxt_db(tone_out(p, 30, 0.1, 1.0) / 0.1), -3.0, 0.1);
    /* a band switched off does not compress, however it is set */
    fxt_set(p, "lo_thr", -60);
    fxt_set(p, "lo_ratio", 20);
    BM_CHECK(fxt_db(tone_out(p, 30, 0.5, 1.0) / 0.5) < -20.0);
    fxt_set(p, "lo_on", 0);
    BM_CHECK_NEAR(fxt_db(tone_out(p, 30, 0.5, 1.0) / 0.5), -3.0, 0.1);
    fxt_free(p);
}

BM_TEST(multiband_attack_and_release_are_per_band)
{
    /* a burst of 1 kHz: with a 0.1 ms attack the reduction is there after
     * 2 ms; with 100 ms hardly */
    const size_t n = RATE / 10;
    float *x = fxt_alloc(n);
    double got[2];
    for (int slow = 0; slow < 2; slow++) {
        bm_processor *p = multiband();
        BM_REQUIRE(p != NULL);
        fxt_set(p, "split_lo", 40);
        fxt_set(p, "split_hi", 10000);
        fxt_set(p, "mid_thr", -30);
        fxt_set(p, "mid_ratio", 10);
        fxt_set(p, "mid_attack", slow ? 100.0f : 0.1f);
        p->vt->reset(p);
        fxt_sine(x, n, RATE, 1000, 0.5);
        fxt_run_mono(p, x, n, 256);
        got[slow] = fxt_db(fxt_tone(x, 96, 192, RATE, 1000) / 0.5);   /* 2 .. 4 ms */
        fxt_free(p);
    }
    BM_CHECK(got[0] < -20.0);
    BM_CHECK(got[1] > -3.0);
    free(x);
}

/* ---- compressor ------------------------------------------------------------ */

/* A compressor with a fast attack and a release that holds a crest to the
 * next: a 1 kHz tone comes out at the static curve. */
static bm_processor *compressor(float thr, float ratio, float knee)
{
    bm_processor *p = fxt_make("compressor", RATE, 1);
    if (!p) return NULL;
    fxt_set(p, "threshold", thr);
    fxt_set(p, "ratio", ratio);
    fxt_set(p, "knee", knee);
    fxt_set(p, "attack", 0.1f);
    fxt_set(p, "release", 2000);
    p->vt->reset(p);
    return p;
}

BM_TEST(compressor_defaults_are_a_fully_wet_compressor)
{
    const bm_fx_desc *d = bm_fx_find("compressor");
    BM_REQUIRE(d != NULL);
    BM_CHECK_STR(d->label, "Compressor");
    BM_CHECK(d != bm_fx_find("glue"));
    int mix = fxt_index("compressor", "mix"), makeup = fxt_index("compressor", "makeup");
    BM_REQUIRE(mix >= 0 && makeup >= 0);
    BM_CHECK(d->params[mix].def == 100.0f && d->params[mix].min == 0.0f && d->params[mix].max == 100.0f);
    BM_CHECK_STR(d->params[mix].unit, "%");
    BM_CHECK(d->params[makeup].def == 0.0f);
    /* under the threshold (-18 dB, 6 dB knee) the input, bit for bit, no delay */
    const size_t n = RATE / 2;
    float *x = fxt_alloc(n), *y = fxt_alloc(n);
    bm_processor *p = fxt_make("compressor", RATE, 1);
    BM_REQUIRE(p != NULL);
    BM_CHECK_EQ_U(p->vt->latency_frames(p), 0);
    fxt_noise(x, n, 0.06, 3);           /* peaks under -24 dBFS */
    memcpy(y, x, n * sizeof(float));
    fxt_run_mono(p, y, n, 100);
    BM_CHECK(memcmp(x, y, n * sizeof(float)) == 0);
    /* above it nothing of the dry signal is left: 12 dB over at 4:1 asks
     * for 9 dB of reduction (the 10 ms attack and 100 ms release on a peak
     * detector take part of it) */
    double out = fxt_db(tone_out(p, 1000, 0.5012, 1.0));
    if (!(out < -9.0 && out > -15.3)) BM_FAIL_("defaults: -6 dBFS in, %.2f out", out);
    fxt_free(p);
    free(x);
    free(y);
}

BM_TEST(compressor_static_curve)
{
    /* a 1 kHz tone with its peak at -6 dBFS */
    struct { float thr, ratio, knee; double want_db; } cases[] = {
        { -30, 4,  0,  -6.0 - 0.75 * 24 },              /* -24 */
        { -30, 4,  6,  -6.0 - 0.75 * 24 },              /* past the knee: hard */
        { -30, 1,  6,  -6.0 },
        { -30, 20, 0,  -6.0 - 0.95 * 24 },
        { -60, 20, 0,  -6.0 - 0.95 * 54 },              /* 51.3 dB, within the 60 dB range */
        { -6,  4,  0,  -6.0 },                          /* at a hard threshold: none yet */
        { -6,  4,  12, -6.0 - 0.75 * 36.0 / 24.0 },     /* the middle of a 12 dB knee */
        { -10, 4,  12, -6.0 - 0.75 * 100.0 / 24.0 },    /* 4 dB into it: slope x (4 + 6)^2 / 24 */
        { 0,   4,  6,  -6.0 },                          /* under the knee */
    };
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        bm_processor *p = compressor(cases[i].thr, cases[i].ratio, cases[i].knee);
        BM_REQUIRE(p != NULL);
        double got = fxt_db(tone_out(p, 1000, 0.5012, 1.0));
        if (fabs(got - cases[i].want_db) > 0.25)
            BM_FAIL_("case %u: %.2f dBFS, want %.2f", i, got, cases[i].want_db);
        fxt_free(p);
    }
}

BM_TEST(compressor_makeup_is_a_gain_on_the_compressed_signal)
{
    bm_processor *p = compressor(-30, 4, 0);
    BM_REQUIRE(p != NULL);
    fxt_set(p, "makeup", 12);
    BM_CHECK_NEAR(fxt_db(tone_out(p, 1000, 0.5012, 1.0)), -24.0 + 12.0, 0.25);
    fxt_free(p);
}

BM_TEST(compressor_mix_zero_is_the_input)
{
    const size_t n = RATE / 2;
    float *x = fxt_alloc(n), *y = fxt_alloc(n);
    bm_processor *p = compressor(-50, 20, 0);
    BM_REQUIRE(p != NULL);
    fxt_set(p, "makeup", 30);
    fxt_set(p, "mix", 0);
    p->vt->reset(p);
    fxt_noise(x, n, 1.0, 3);
    memcpy(y, x, n * sizeof(float));
    fxt_run_mono(p, y, n, 100);
    BM_CHECK(memcmp(x, y, n * sizeof(float)) == 0);
    fxt_free(p);
    free(x);
    free(y);
}

BM_TEST(compressor_mix_adds_dry_and_wet_in_time)
{
    /* under the threshold the compressor is unity: out = in x (dry + wet x make-up) */
    const size_t n = 4800;
    float *x = fxt_alloc(n);
    bm_processor *p = compressor(-20, 4, 0);
    BM_REQUIRE(p != NULL);
    fxt_set(p, "mix", 50);
    fxt_set(p, "makeup", 6.0206f);
    p->vt->reset(p);
    x[1000] = 0.01f;
    x[1001] = -0.005f;
    fxt_run_mono(p, x, n, 64);
    BM_CHECK_NEAR(x[1000], 0.015, 1e-6);
    BM_CHECK_NEAR(x[1001], -0.0075, 1e-6);
    BM_CHECK(x[999] == 0.0f && x[1002] == 0.0f);
    fxt_free(p);
    /* over it: the dry half and the compressed half add in phase */
    p = compressor(-30, 4, 0);
    BM_REQUIRE(p != NULL);
    fxt_set(p, "mix", 50);
    BM_CHECK_NEAR(tone_out(p, 1000, 0.5012, 1.0) / 0.5012, 0.5 + 0.5 * pow(10.0, -18.0 / 20.0), 0.005);
    fxt_set(p, "mix", 25);
    BM_CHECK_NEAR(tone_out(p, 1000, 0.5012, 1.0) / 0.5012, 0.75 + 0.25 * pow(10.0, -18.0 / 20.0), 0.005);
    fxt_free(p);
    free(x);
}

BM_TEST(compressor_parallel_mix_lifts_quiet_passages_more_than_loud)
{
    /* parallel compression: half dry, half heavily compressed and made up */
    bm_processor *p = compressor(-35, 10, 6);
    BM_REQUIRE(p != NULL);
    fxt_set(p, "makeup", 20);
    fxt_set(p, "mix", 50);
    static const double levels[] = { -60, -45, -30, -15, -3 };
    double gains[5], prev_out = -1e9;
    for (unsigned i = 0; i < 5; i++) {
        double amp = pow(10.0, levels[i] / 20.0);
        double out = fxt_db(tone_out(p, 1000, amp, 1.0));
        gains[i] = out - levels[i];
        /* louder in, louder out (the dry half keeps the dynamics' order),
         * never more gain for a louder passage */
        if (!(out > prev_out && (i == 0 || gains[i] <= gains[i - 1] + 0.01)))
            BM_FAIL_("%g dBFS in: %.2f out (gain %.2f), the one before %.2f", levels[i], out, gains[i], prev_out);
        prev_out = out;
    }
    /* quiet (under the knee): dry + 10 x wet, 20 log10(0.5 + 5) */
    BM_CHECK_NEAR(gains[0], 14.81, 0.05);
    BM_CHECK_NEAR(gains[1], 14.81, 0.05);
    /* loud: mostly the dry half; 28.8 dB of reduction on the wet */
    BM_CHECK_NEAR(gains[4], fxt_db(0.5 + 5.0 * pow(10.0, -0.9 * 32.0 / 20.0)), 0.25);
    BM_CHECK(gains[0] - gains[4] > 15.0);
    fxt_free(p);
}

BM_TEST(compressor_stereo_is_linked)
{
    /* a quiet left and a loud right: both get the right's reduction */
    const size_t n = RATE;
    float *l = fxt_alloc(n), *r = fxt_alloc(n);
    bm_processor *p = fxt_make("compressor", RATE, 2);
    BM_REQUIRE(p != NULL);
    fxt_set(p, "threshold", -30);
    fxt_set(p, "knee", 0);
    fxt_set(p, "attack", 0.1f);
    fxt_set(p, "release", 2000);
    p->vt->reset(p);
    fxt_sine(l, n, RATE, 1000, 0.01);
    fxt_sine(r, n, RATE, 1000, 0.5012);
    float *io[2] = { l, r };
    fxt_run(p, io, 2, n, 256);
    BM_CHECK_NEAR(fxt_db(fxt_tone(l, n / 2, n, RATE, 1000) / 0.01), -18.0, 0.25);
    BM_CHECK_NEAR(fxt_db(fxt_tone(r, n / 2, n, RATE, 1000) / 0.5012), -18.0, 0.25);
    fxt_free(p);
    free(l);
    free(r);
}

/*
 * Attack and release are time constants of the gain reduction in dB, the
 * same in seconds at every rate.  A step of DC from -6 dBFS (24 dB over,
 * 10:1) to -46 dBFS (under): the reduction rises to 1 - 1/e of where it
 * settles in one attack time and falls to 1/e of it in one release time.
 */
BM_TEST(compressor_times_are_the_same_at_every_rate)
{
    static const uint32_t rates[] = { 44100, 48000, 96000, 192000 };
    static const float attack_ms = 10.0f, release_ms = 150.0f;
    for (unsigned r = 0; r < sizeof rates / sizeof rates[0]; r++) {
        const double fs = rates[r];
        const size_t loud = (size_t)(0.2 * fs), n = loud + (size_t)(1.5 * fs);
        float *x = fxt_alloc(n);
        bm_processor *p = fxt_make("compressor", rates[r], 1);
        BM_REQUIRE(p != NULL);
        fxt_set(p, "threshold", -30);
        fxt_set(p, "ratio", 10);
        fxt_set(p, "knee", 0);
        fxt_set(p, "attack", attack_ms);
        fxt_set(p, "release", release_ms);
        p->vt->reset(p);
        for (size_t i = 0; i < n; i++) x[i] = i < loud ? 0.5f : 0.005f;
        fxt_run_mono(p, x, n, 256);
        /* the reduction, frame by frame */
        double settled = -fxt_db(x[loud - 1] / 0.5);
        size_t up = 0, down = loud;
        while (up < loud && -fxt_db(x[up] / 0.5) < (1.0 - exp(-1.0)) * settled) up++;
        while (down < n && -fxt_db(x[down] / 0.005) > exp(-1.0) * settled) down++;
        double t_up = (double)(up + 1) / fs * 1000.0, t_down = (double)(down - loud + 1) / fs * 1000.0;
        BM_CHECK_NEAR(settled, 0.9 * 24.0, 0.1);
        if (fabs(t_up - attack_ms) > 0.01 * attack_ms + 2000.0 / fs ||
            fabs(t_down - release_ms) > 0.01 * release_ms + 2000.0 / fs)
            BM_FAIL_("%u Hz: attack %.3f ms (want %g), release %.3f ms (want %g)",
                     rates[r], t_up, attack_ms, t_down, release_ms);
        fxt_free(p);
        free(x);
    }
}

/* ---- glue -------------------------------------------------------------------- */

static bm_processor *glue(float thr, int ratio, int attack, int release)
{
    bm_processor *p = fxt_make("glue", RATE, 1);
    if (!p) return NULL;
    fxt_set(p, "threshold", thr);
    fxt_set(p, "ratio", (float)ratio);
    fxt_set(p, "attack", (float)attack);
    fxt_set(p, "release", (float)release);
    p->vt->reset(p);
    return p;
}

BM_TEST(glue_dry_is_the_input_delayed)
{
    const size_t n = RATE / 4;
    float *x = fxt_alloc(n), *y = fxt_alloc(n);
    bm_processor *p = glue(-40, 2, 0, 0);
    BM_REQUIRE(p != NULL);
    fxt_set(p, "mix", 0);
    p->vt->reset(p);
    const uint32_t D = p->vt->latency_frames(p);
    BM_CHECK_EQ_U(D, 5);   /* 0.1 ms at 48 kHz */
    fxt_noise(x, n, 1.0, 9);
    memcpy(y, x, n * sizeof(float));
    fxt_run_mono(p, y, n, 100);
    bool same = true;
    for (size_t i = 0; i < n; i++) same = same && y[i] == (i < D ? 0.0f : x[i - D]);
    BM_CHECK(same);
    fxt_free(p);
    free(x);
    free(y);
}

BM_TEST(glue_under_the_threshold_is_clean)
{
    bm_processor *p = glue(-10, 1, 5, 6);
    BM_REQUIRE(p != NULL);
    const size_t n = RATE / 2;
    float *x = fxt_alloc(n), *y = fxt_alloc(n);
    fxt_sine(x, n, RATE, 1000, 0.05);   /* -26 dBFS */
    memcpy(y, x, n * sizeof(float));
    fxt_run_mono(p, y, n, 256);
    BM_CHECK_NEAR(fxt_tone(y, n / 2, n, RATE, 1000), 0.05, 1e-5);
    /* the gain cell's colour: second and third harmonics far down */
    BM_CHECK(fxt_tone(y, n / 2, n, RATE, 2000) < 0.05 * 1e-3);
    BM_CHECK(fxt_tone(y, n / 2, n, RATE, 2000) > 0.0);
    fxt_free(p);
    free(x);
    free(y);
}

BM_TEST(glue_reduction_follows_the_ratio)
{
    /* 1 kHz with its peak at -6 dBFS, threshold -26: a feedback design
     * settles where the reduction is (1 - 1 / ratio) x 20 dB */
    static const float ratios[] = { 2, 4, 10 };
    double prev = 0.0;
    for (int r = 0; r < 3; r++) {
        bm_processor *p = glue(-26, r, 1, 5);   /* 0.1 ms attack, 1.2 s release */
        BM_REQUIRE(p != NULL);
        double gr = -fxt_db(tone_out(p, 1000, 0.5012, 2.0) / 0.5012);
        double want = (1.0 - 1.0 / ratios[r]) * 20.0;
        if (fabs(gr - want) > 1.0) BM_FAIL_("ratio %g: %.2f dB of reduction, want %.2f", ratios[r], gr, want);
        BM_CHECK(gr > prev);
        prev = gr;
        fxt_free(p);
    }
}

BM_TEST(glue_range_caps_the_reduction)
{
    bm_processor *p = glue(-40, 2, 1, 5);
    BM_REQUIRE(p != NULL);
    fxt_set(p, "range", 6);
    double gr = -fxt_db(tone_out(p, 1000, 0.5012, 2.0) / 0.5012);
    BM_CHECK(gr <= 6.05);
    BM_CHECK(gr > 5.0);
    fxt_free(p);
}

BM_TEST(glue_makeup_and_mix)
{
    bm_processor *p = glue(-26, 1, 1, 5);
    BM_REQUIRE(p != NULL);
    double gr = -fxt_db(tone_out(p, 1000, 0.5012, 2.0) / 0.5012);
    fxt_set(p, "makeup", 10);
    double up = -fxt_db(tone_out(p, 1000, 0.5012, 2.0) / 0.5012);
    BM_CHECK_NEAR(gr - up, 10.0, 0.1);
    /* half wet: the dry and the compressed copy add in phase */
    fxt_set(p, "makeup", 0);
    fxt_set(p, "mix", 50);
    double half = tone_out(p, 1000, 0.5012, 2.0) / 0.5012;
    BM_CHECK_NEAR(half, 0.5 + 0.5 * pow(10.0, -gr / 20.0), 0.01);
    fxt_free(p);
}

BM_TEST(glue_side_chain_high_pass_ignores_the_bass)
{
    bm_processor *p = glue(-30, 1, 1, 5);
    BM_REQUIRE(p != NULL);
    double full = -fxt_db(tone_out(p, 50, 0.5, 2.0) / 0.5);
    fxt_set(p, "sc_hp", 400);
    double hp = -fxt_db(tone_out(p, 50, 0.5, 2.0) / 0.5);
    BM_CHECK(full > 10.0);
    BM_CHECK(hp < 1.0);
    /* a treble tone is compressed either way */
    double treble = -fxt_db(tone_out(p, 3000, 0.5, 2.0) / 0.5);
    BM_CHECK(treble > 10.0);
    fxt_free(p);
}

BM_TEST(glue_attack_times)
{
    /* reduction 1 .. 2 ms into a burst: 0.1 ms attack has it, 30 ms not yet */
    const size_t n = RATE / 10;
    float *x = fxt_alloc(n);
    double gr[2];
    for (int slow = 0; slow < 2; slow++) {
        bm_processor *p = glue(-30, 1, slow ? 6 : 1, 5);
        BM_REQUIRE(p != NULL);
        fxt_sine(x, n, RATE, 1000, 0.5);
        fxt_run_mono(p, x, n, 256);
        gr[slow] = -fxt_db(fxt_tone(x, 48 + 5, 96 + 5, RATE, 1000) / 0.5);
        fxt_free(p);
    }
    BM_CHECK(gr[0] > 10.0);
    BM_CHECK(gr[1] < 5.0);
    free(x);
}

/* Time after the end of a burst until the gain is back within 3 dB. */
static double glue_recovery(int release, double burst_s)
{
    bm_processor *p = glue(-30, 1, 1, release);
    if (!p) return -1.0;
    const size_t burst = (size_t)(RATE * burst_s), n = burst + RATE * 4;
    float *x = fxt_alloc(n);
    fxt_sine(x, n, RATE, 1000, 0.5);
    for (size_t i = burst; i < n; i++) x[i] *= 0.01f;   /* then 40 dB softer: under the threshold */
    fxt_run_mono(p, x, n, 256);
    const uint32_t D = p->vt->latency_frames(p);
    /* the soft part's level, period by period */
    size_t i = burst + D;
    while (i + 48 <= n && fxt_tone(x, i, i + 48, RATE, 1000) < 0.005 * 0.708) i += 48;
    fxt_free(p);
    free(x);
    return (double)(i - burst - D) / RATE;
}

BM_TEST(glue_release_a_depends_on_the_program)
{
    double fixed_short = glue_recovery(1, 0.05), fixed_long = glue_recovery(1, 3.0);
    double auto_short = glue_recovery(6, 0.05), auto_long = glue_recovery(6, 3.0);
    /* a fixed release recovers alike after a short or a long burst; release
     * A lets a short one go fast and holds after a long one */
    BM_CHECK(fabs(fixed_long - fixed_short) < 0.25 * fixed_long);
    if (!(auto_short < 0.25 && auto_long > 3.0 * auto_short))
        BM_FAIL_("release A: %.3f s after a short burst, %.3f s after a long one", auto_short, auto_long);
}

BM_TEST(glue_soft_clip_bounds_the_output)
{
    const size_t n = RATE / 2;
    float *x = fxt_alloc(n);
    bm_processor *p = glue(0, 0, 5, 6);
    BM_REQUIRE(p != NULL);
    fxt_set(p, "makeup", 20);
    fxt_set(p, "clip", 1);
    p->vt->reset(p);
    fxt_noise(x, n, 1.0, 13);
    fxt_run_mono(p, x, n, 256);
    BM_CHECK(fxt_peak(x, 0, n) <= 0.944 + 1e-6);
    BM_CHECK(fxt_peak(x, 0, n) > 0.9);
    /* under -6 dBFS the clip changes nothing */
    fxt_set(p, "makeup", 0);
    p->vt->reset(p);
    fxt_sine(x, n, RATE, 1000, 0.25);
    fxt_run_mono(p, x, n, 256);
    BM_CHECK_NEAR(fxt_tone(x, n / 2, n, RATE, 1000), 0.25, 1e-3);
    fxt_free(p);
    free(x);
}

/* Compare meter taps and the actual audio against an unmetered twin. */
BM_TEST(metered_processing_keeps_audio_and_reports_the_applied_gain)
{
    const uint32_t rates[] = { 44100, 48000, 96000, 192000 };
    const char *const types[] = { "compressor", "limiter", "glue" };
    for (uint32_t t = 0; t < BM_ARRAY_LEN(types); t++) {
        for (uint32_t r = 0; r < BM_ARRAY_LEN(rates); r++) {
            bm_processor *a = fxt_make(types[t], rates[r], 2);
            bm_processor *b = fxt_make(types[t], rates[r], 2);
            BM_REQUIRE(a && b && a->vt->process_metered);
            if (t == 1) {
                fxt_set(a, "drive", 12); fxt_set(b, "drive", 12);
                fxt_set(a, "ceiling", -2); fxt_set(b, "ceiling", -2);
            }
            a->vt->reset(a);
            b->vt->reset(b);
            const uint32_t latency = a->vt->latency_frames(a);
            float last_gain = 1.0f;
            bool measured = false, released = false;
            for (uint32_t i = 0; i < rates[r] / 2; i++) {
                /* Single-frame transient, then a sustained step, then a quiet
                 * nonzero probe that reveals the gain throughout release. */
                const bool loud = i == 13 || (i >= rates[r] / 50 && i < rates[r] / 5);
                const bool delayed_loud = i >= latency && (i - latency == 13 ||
                     (i - latency >= rates[r] / 50 && i - latency < rates[r] / 5));
                const float amp = loud ? 0.8f : 0.02f;
                float l = t == 0 ? 0.08f : amp, rr = -0.5f * l;
                const float input = l;
                float u = l, v = rr;
                float *const metered[2] = { &l, &rr }, *const plain[2] = { &u, &v };
                const float key[2] = { 0.01f, amp };
                const float *const detector[2] = { key, key + 1 };
                bm_dynamics_meter m;
                a->vt->process_metered(a, metered, 2, t == 0 ? detector : NULL, t == 0 ? 2 : 0, 1, &m);
                if (t == 0) b->vt->process_keyed(b, plain, 2, detector, 2, 1);
                else b->vt->process(b, plain, 2, 1);
                BM_CHECK(l == u && rr == v);
                BM_CHECK(m.input == input && m.output == fabsf(l));
                if (t == 0) {
                    BM_CHECK(m.detector == amp);
                    BM_CHECK_NEAR(m.min_gain, l / input, 2e-7);
                } else if (t == 1) {
                    const float drive = powf(10.0f, 12.0f / 20.0f);
                    BM_CHECK(fabsf(l) <= powf(10.0f, -2.0f / 20.0f) + 1e-6f);
                    if (i >= latency)
                        BM_CHECK_NEAR(m.min_gain, l / (drive * (delayed_loud ? 0.8f : 0.02f)), 2e-6);
                } else {
                    BM_CHECK(isfinite(m.detector) && m.detector > 0.0f);
                }
                if (i == rates[r] / 6) { measured = m.min_gain < 0.8f; last_gain = m.min_gain; }
                if (i == rates[r] / 2 - 1) released = m.min_gain > last_gain;
            }
            BM_CHECK(measured && released);
            fxt_free(a);
            fxt_free(b);
        }
    }
}

/* Only the right key channel carries signal. A full-band ducker, swapped
 * bands, detector trim applied to program, or a key summed into program
 * cannot pass. Compare the metered wet output with a keyed, plain render
 * at a different block size, including a mid-tick boundary. */
BM_TEST(multiband_external_key_is_split_and_metered)
{
    const uint32_t rates[] = { 44100, 48000 };
    const double freqs[] = { 36, 660, 8900 };
    for (unsigned r = 0; r < 2; r++) for (int band = 0; band < 3; band++) {
        const uint32_t n = rates[r] / 2, half = n / 2;
        float *x = fxt_alloc(n), *plain = fxt_alloc(n), *tone = fxt_alloc(n), *zero = fxt_alloc(n);
        fxt_sine(tone, n, rates[r], freqs[band], 0.25);
        fxt_sine(x, half, rates[r], freqs[band], 0.02);
        memcpy(plain, x, n * sizeof *x);
        bm_processor *p = fxt_make("multiband", rates[r], 1), *q = fxt_make("multiband", rates[r], 1);
        BM_REQUIRE(p && q);
        for (unsigned j = 0; j < 2; j++) {
            bm_processor *v = j ? p : q;
            fxt_set(v, "lo_ratio", 4); fxt_set(v, "mid_ratio", 4); fxt_set(v, "hi_ratio", 4);
            fxt_set(v, "detector", 1); fxt_set(v, "amount", 50); fxt_set(v, "sc_gain", 12);
            v->vt->reset(v);
        }
        bm_dynamics_meter m = {0};
        double energy = 0;
        for (uint32_t off = 0; off < n;) {
            const uint32_t len = n-off < 173 ? n-off : 173;
            p->vt->process_metered(p, (float *[]){x+off}, 1,
                                   (const float *[]){zero+off, tone+off}, 2, len, &m);
            if (off > n/4 && off+len < half)
                for (uint32_t k = off; k < off+len; k++) energy += x[k]*x[k];
            off += len;
        }
        for (uint32_t off = 0; off < n;) {
            const uint32_t len = n-off < 256 ? n-off : 256;
            q->vt->process_keyed(q, (float *[]){plain+off}, 1,
                                 (const float *[]){zero+off, tone+off}, 2, len);
            off += len;
        }
        BM_CHECK(memcmp(x, plain, n*sizeof *x) == 0);
        /* RMS of stereo [silence,sine] is half the sine peak, near -6 dB
         * after +12 dB trim. At -24 threshold, 4:1 and 50%: ~6.75 dB. */
        BM_CHECK_NEAR(m.band_gr_db[band], 6.75, 0.55);
        BM_CHECK_NEAR(-20*log10(m.min_gain), m.band_gr_db[band], 0.01);
        BM_CHECK_NEAR(m.detector, 0.5, 0.065);
        for (int b = 0; b < 3; b++) if (b != band) BM_CHECK(m.band_gr_db[b] < 0.01);
        BM_CHECK(energy > 0.035 * n/4 * 0.02*0.02 && energy < 0.15 * n/4 * 0.02*0.02);
        BM_CHECK(m.output == 0);  /* crossover tail gone; key is still loud */
        fxt_free(p); fxt_free(q);
        free(x); free(plain); free(tone); free(zero);
    }
}

BM_TEST_MAIN("fx_dynamics",
    BM_CASE(multiband_bands_add_up_flat),
    BM_CASE(multiband_each_band_is_keyed_by_itself),
    BM_CASE(multiband_static_curve),
    BM_CASE(multiband_external_key_is_split_and_metered),
    BM_CASE(multiband_soft_knee_bends_the_curve),
    BM_CASE(multiband_split_moves_a_tone_between_bands),
    BM_CASE(multiband_solo_band_gain_and_switch),
    BM_CASE(multiband_attack_and_release_are_per_band),
    BM_CASE(metered_processing_keeps_audio_and_reports_the_applied_gain),
    BM_CASE(compressor_defaults_are_a_fully_wet_compressor),
    BM_CASE(compressor_static_curve),
    BM_CASE(compressor_makeup_is_a_gain_on_the_compressed_signal),
    BM_CASE(compressor_mix_zero_is_the_input),
    BM_CASE(compressor_mix_adds_dry_and_wet_in_time),
    BM_CASE(compressor_parallel_mix_lifts_quiet_passages_more_than_loud),
    BM_CASE(compressor_stereo_is_linked),
    BM_CASE(compressor_times_are_the_same_at_every_rate),
    BM_CASE(glue_dry_is_the_input_delayed),
    BM_CASE(glue_under_the_threshold_is_clean),
    BM_CASE(glue_reduction_follows_the_ratio),
    BM_CASE(glue_range_caps_the_reduction),
    BM_CASE(glue_makeup_and_mix),
    BM_CASE(glue_side_chain_high_pass_ignores_the_bass),
    BM_CASE(glue_attack_times),
    BM_CASE(glue_release_a_depends_on_the_program),
    BM_CASE(glue_soft_clip_bounds_the_output))
