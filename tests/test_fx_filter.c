/*
 * test_fx_filter.c - "filter" (bm_fx.h): the low and high cut have the
 * Butterworth responses of their slopes at every rate, the resonance is the
 * gain at the cutoff, switches and slopes move without steps, an off filter
 * is transparent.
 */
#include "bm_test.h"
#include "test_fx_util.h"

/* A filter with only the low cut (lc) or the high cut (hc) on. */
static bm_processor *one_cut(uint32_t rate, bool high, float f, float q, int slope)
{
    bm_processor *p = fxt_make("filter", rate, 1);
    if (!p) return NULL;
    fxt_set(p, "lc_on", !high);
    fxt_set(p, "hc_on", high);
    fxt_set(p, high ? "hc_freq" : "lc_freq", f);
    fxt_set(p, high ? "hc_q" : "lc_q", q);
    fxt_set(p, high ? "hc_slope" : "lc_slope", (float)slope);
    p->vt->reset(p);
    return p;
}

/* |H| in dB of a Butterworth high pass (or low pass) of order n made
 * digital by the bilinear transform with the cutoff prewarped: the analog
 * response at the warped frequency. */
static double butterworth_db(double f, double fc, int order, bool lp, double rate)
{
    double w = tan(FXT_PI * f / rate), wc = tan(FXT_PI * fc / rate);
    double r = lp ? w / wc : wc / w;
    return -10.0 * log10(1.0 + pow(r, 2.0 * order));
}

BM_TEST(slopes_are_butterworth_at_every_rate)
{
    static const uint32_t rates[] = { 44100, 48000, 96000, 192000 };
    static const int orders[] = { 2, 4, 8 };
    for (unsigned r = 0; r < sizeof rates / sizeof rates[0]; r++) {
        for (int s = 0; s < 3; s++) {
            for (int high = 0; high < 2; high++) {
                const double fc = high ? 2000.0 : 1000.0;
                static const double at[] = { 0.25, 0.5, 1.0, 2.0, 4.0 };
                bm_processor *p = one_cut(rates[r], high, (float)fc, 0.7071f, s);
                BM_REQUIRE(p != NULL);
                for (unsigned i = 0; i < sizeof at / sizeof at[0]; i++) {
                    double f = fc * at[i];
                    double want = butterworth_db(f, fc, orders[s], high, rates[r]);
                    if (want < -60.0) continue;   /* below what a float sine shows */
                    double got = fxt_sine_gain_db(p, rates[r], f, 0.5, 0.5);
                    if (fabs(got - want) > 0.1)
                        BM_FAIL_("%s %d dB/oct at %u Hz: %g Hz: %.2f dB, want %.2f",
                                 high ? "high cut" : "low cut", 6 * orders[s], rates[r], f, got, want);
                }
                fxt_free(p);
            }
        }
    }
}

BM_TEST(resonance_is_the_gain_at_the_cutoff)
{
    /* the product of a slope's Butterworth Qs is 1/sqrt(2), and the
     * resonance scales the sharpest by sqrt(2) x Q: |H(fc)| = Q at every slope */
    static const float qs[] = { 0.5f, 0.7071f, 2.0f, 4.0f };
    for (int s = 0; s < 3; s++) {
        for (unsigned i = 0; i < sizeof qs / sizeof qs[0]; i++) {
            for (int high = 0; high < 2; high++) {
                bm_processor *p = one_cut(48000, high, 500.0f, qs[i], s);
                BM_REQUIRE(p != NULL);
                double got = fxt_sine_gain_db(p, 48000, 500.0, 0.25, 1.0);
                double want = fxt_db(qs[i]);
                if (fabs(got - want) > 0.15)
                    BM_FAIL_("%s slope %d Q %g: %.2f dB at the cutoff, want %.2f",
                             high ? "high cut" : "low cut", s, qs[i], got, want);
                fxt_free(p);
            }
        }
    }
}

BM_TEST(both_cuts_make_a_band_pass)
{
    bm_processor *p = fxt_make("filter", 48000, 1);
    BM_REQUIRE(p != NULL);
    fxt_set(p, "lc_on", 1);
    fxt_set(p, "lc_freq", 200);
    fxt_set(p, "lc_slope", 1);
    fxt_set(p, "hc_on", 1);
    fxt_set(p, "hc_freq", 5000);
    fxt_set(p, "hc_slope", 2);
    BM_CHECK_NEAR(fxt_sine_gain_db(p, 48000, 1000, 0.5, 0.5), 0.0, 0.05);
    BM_CHECK_NEAR(fxt_sine_gain_db(p, 48000, 50, 0.5, 1.0), butterworth_db(50, 200, 4, false, 48000), 0.1);
    BM_CHECK_NEAR(fxt_sine_gain_db(p, 48000, 10000, 0.5, 0.5), butterworth_db(10000, 5000, 8, true, 48000), 0.1);
    fxt_free(p);
}

BM_TEST(an_off_filter_is_transparent)
{
    const size_t n = 9600;
    float *x = fxt_alloc(n), *y = fxt_alloc(n);
    for (int ch = 1; ch <= 2; ch++) {
        bm_processor *p = fxt_make("filter", 48000, (uint32_t)ch);
        BM_REQUIRE(p != NULL);
        fxt_set(p, "lc_on", 0);
        fxt_set(p, "hc_on", 0);
        p->vt->reset(p);
        fxt_noise(x, n, 1.0, 77);
        memcpy(y, x, n * sizeof(float));
        float *io[2] = { y, y };
        if (ch == 1) fxt_run_mono(p, y, n, 64);
        else {
            float *r = fxt_alloc(n);
            memcpy(r, x, n * sizeof(float));
            io[1] = r;
            fxt_run(p, io, 2, n, 64);
            BM_CHECK(memcmp(r, x, n * sizeof(float)) == 0);
            free(r);
        }
        BM_CHECK(memcmp(y, x, n * sizeof(float)) == 0);
        fxt_free(p);
    }
    free(x);
    free(y);
}

BM_TEST(the_defaults_cut_lows_only)
{
    bm_processor *p = fxt_make("filter", 48000, 1);
    BM_REQUIRE(p != NULL);
    /* low cut at 30 Hz, 12 dB/oct; high cut off */
    BM_CHECK_NEAR(fxt_sine_gain_db(p, 48000, 30, 0.5, 2.0), -3.01, 0.15);
    BM_CHECK_NEAR(fxt_sine_gain_db(p, 48000, 15, 0.5, 2.0), butterworth_db(15, 30, 2, false, 48000), 0.1);
    BM_CHECK_NEAR(fxt_sine_gain_db(p, 48000, 1000, 0.5, 0.5), 0.0, 0.02);
    BM_CHECK_NEAR(fxt_sine_gain_db(p, 48000, 18000, 0.5, 0.5), 0.0, 0.02);
    fxt_free(p);
}

BM_TEST(cutoffs_above_nyquist_stay_safe)
{
    static const uint32_t rates[] = { 8000, 44100 };
    for (unsigned r = 0; r < 2; r++) {
        bm_processor *p = one_cut(rates[r], true, 20000.0f, 6.0f, 2);
        BM_REQUIRE(p != NULL);
        size_t n = rates[r];
        float *x = fxt_alloc(n);
        fxt_noise(x, n, 1.0, 5);
        fxt_run_mono(p, x, n, 256);
        BM_CHECK(fxt_finite(x, n));
        BM_CHECK(fxt_peak(x, 0, n) < 50.0);
        fxt_free(p);
        free(x);
    }
}

/* After a slope or switch change has ramped, the response is that of a
 * filter set that way from the start. */
BM_TEST(changes_end_where_a_fresh_filter_is)
{
    const uint32_t rate = 48000;
    const size_t n = rate;
    float *x = fxt_alloc(n), *a = fxt_alloc(n), *b = fxt_alloc(n);
    fxt_sine(x, n, rate, 300, 0.5);
    fxt_add_sine(x, n, rate, 90, 0.5);

    bm_processor *moved = one_cut(rate, false, 100, 0.7071f, 0);
    bm_processor *fresh = one_cut(rate, false, 400, 2.0f, 2);
    BM_REQUIRE(moved && fresh);
    memcpy(a, x, n * sizeof(float));
    memcpy(b, x, n * sizeof(float));
    fxt_run_mono(moved, a, n / 4, 128);
    fxt_set(moved, "lc_slope", 2);
    fxt_set(moved, "lc_freq", 400);
    fxt_set(moved, "lc_q", 2.0f);
    fxt_run_mono(moved, a + n / 4, n - n / 4, 128);
    fxt_run_mono(fresh, b, n, 128);
    /* the states differ by what the ramp left; the tones agree once it has decayed */
    BM_CHECK_NEAR(fxt_tone(a, n / 2, n, rate, 90), fxt_tone(b, n / 2, n, rate, 90), 1e-4);
    BM_CHECK_NEAR(fxt_tone(a, n / 2, n, rate, 300), fxt_tone(b, n / 2, n, rate, 300), 1e-4);
    BM_CHECK(fxt_tone(a, n / 2, n, rate, 90) < 0.5 * 0.001);   /* 90 Hz far under 400 Hz at 48 dB/oct */

    /* off and on again: back to the same response */
    fxt_set(moved, "lc_on", 0);
    memcpy(a, x, n * sizeof(float));
    fxt_run_mono(moved, a, n / 4, 128);
    BM_CHECK_NEAR(fxt_tone(a, n / 4 - 4800, n / 4, rate, 90), 0.5, 1e-3);   /* off: the tone passes */
    fxt_set(moved, "lc_on", 1);
    fxt_run_mono(moved, a + n / 4, n - n / 4, 128);
    BM_CHECK_NEAR(fxt_tone(a, n / 2, n, rate, 300), fxt_tone(b, n / 2, n, rate, 300), 1e-4);
    fxt_free(moved);
    fxt_free(fresh);
    free(x); free(a); free(b);
}

/* The cutoff swept by automation, a change every block: no corner sharper
 * than the tone's own. */
BM_TEST(a_swept_cutoff_is_smooth)
{
    const uint32_t rate = 48000;
    const size_t n = rate;
    float *x = fxt_alloc(n);
    for (int high = 0; high < 2; high++) {
        bm_processor *p = one_cut(rate, high, high ? 18000.0f : 20.0f, 3.0f, 1);
        BM_REQUIRE(p != NULL);
        fxt_sine(x, n, rate, 1000, 0.5);
        for (size_t at = 0; at < n; at += 64) {
            /* from one end to the other and back within the second */
            double ph = (double)at / (double)n;
            double oct = (ph < 0.5 ? ph : 1.0 - ph) * 2.0 * 9.8;       /* 0 .. 9.8 octaves */
            float f = high ? (float)(18000.0 / pow(2.0, oct)) : (float)(20.0 * pow(2.0, oct));
            fxt_set(p, high ? "hc_freq" : "lc_freq", f);
            fxt_run_mono(p, x + at, 64, 64);
        }
        /* a 1 kHz sine of up to Q = 3 times 0.5 has a corner of 0.026
         * (from 50 ms: the sine's start rings the resonance) */
        double c = fxt_corner(x, rate / 20, n);
        if (c > 0.04) BM_FAIL_("%s sweep: corner %.4f", high ? "high cut" : "low cut", c);
        BM_CHECK(fxt_finite(x, n));
        fxt_free(p);
    }
    free(x);
}

BM_TEST_MAIN("fx_filter",
    BM_CASE(slopes_are_butterworth_at_every_rate),
    BM_CASE(resonance_is_the_gain_at_the_cutoff),
    BM_CASE(both_cuts_make_a_band_pass),
    BM_CASE(an_off_filter_is_transparent),
    BM_CASE(the_defaults_cut_lows_only),
    BM_CASE(cutoffs_above_nyquist_stay_safe),
    BM_CASE(changes_end_where_a_fresh_filter_is),
    BM_CASE(a_swept_cutoff_is_smooth))
