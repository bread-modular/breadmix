/*
 * Unit tests for the resampler alone (src/resample/resample.c): exact input
 * accounting, ratio accuracy, pass-band response and signal-to-noise ratio
 * on a sine.  The drift corrector is tested in test_resample_drift.c.
 *
 * The reference is analytic: output frame m (counting from 0) is the input
 * signal at position
 *
 *     p(m) = S(m) / 2^48 - latency - 1,     S(m) = sum of inc over frames 0..m
 *
 * where inc = llrint(ratio * 2^48) is the fixed-point step the resampler
 * documents.  So a sine in gives a known sine out and the difference is the
 * resampler's whole error: filter ripple, images, table interpolation and
 * float rounding together.
 */
#include "bm_test.h"

#include "breadmix/bm_platform.h"
#include "breadmix/bm_resample.h"

#include <stdlib.h>

#define TWO_PI 6.28318530717958647692
#define Q48    281474976710656.0   /* 2^48 */

static uint64_t ratio_inc(double ratio)
{
    return (uint64_t)llrint(ratio * Q48);
}

/* The read position S / 2^48 as whole frames and a 48-bit fraction (a
 * plain 64-bit sum would overflow after 65536 frames). */
typedef struct fixpos {
    uint64_t whole, frac;
} fixpos;

static void fixpos_add(fixpos *p, uint64_t inc, uint32_t times)
{
    p->frac += inc * times;           /* times <= 4096: fits */
    p->whole += p->frac >> 48;
    p->frac &= 0xFFFFFFFFFFFFull;
}

/* Small deterministic generator for block sizes and noise. */
static uint32_t lcg(uint32_t *s)
{
    *s = *s * 1664525u + 1013904223u;
    return *s >> 8;
}

typedef struct sine_result {
    double snr_db;       /* signal power over error power */
    double gain_db;      /* level of the output sine against the input's */
    double max_err;      /* largest absolute error */
} sine_result;

/*
 * Runs `total` output frames of a sine of `freq` Hz (at 48 kHz) through a
 * resampler at `ratio`, in blocks of `block` frames, and compares with the
 * analytic output after the filter has filled.
 */
static sine_result run_sine(uint32_t taps, double ratio, double freq, uint32_t total,
                            uint32_t block)
{
    const double w = TWO_PI * freq / 48000.0;
    const double amp = 0.5;
    sine_result r = { 0.0, 0.0, 0.0 };

    bm_resampler *rs = bm_resampler_create(1, taps);
    if (!rs) return r;
    const uint32_t lat = bm_resampler_latency(rs);
    const uint64_t inc = ratio_inc(ratio);

    bm_sample_t *in = malloc((block + block / 50 + 8) * sizeof *in);
    bm_sample_t *out = malloc(block * sizeof *out);
    bm_sample_t *outp[1] = { out };
    uint64_t in_pos = 0;      /* input frames generated so far */
    fixpos s_acc = { 0, 0 };  /* S(m) for the frame being checked */
    double sig = 0.0, err = 0.0, sxx = 0.0, sxy = 0.0;

    for (uint32_t done = 0; done < total; done += block) {
        uint32_t need = bm_resampler_needed(rs, ratio, block);
        for (uint32_t i = 0; i < need; i++)
            in[i] = (bm_sample_t)(amp * sin(w * (double)(in_pos + i)));
        uint32_t used = bm_resampler_process(rs, ratio, in, need, outp, block);
        if (used != need) {
            r.snr_db = -1.0;
            break;
        }
        in_pos += need;
        for (uint32_t i = 0; i < block; i++) {
            fixpos_add(&s_acc, inc, 1);
            if (done + i < 4 * taps + 64) continue;      /* filter filling */
            /* whole frames modulo the sine's period would be more exact
             * still; a double holds these positions exactly anyway */
            const double pos = (double)s_acc.whole - (double)lat - 1.0 +
                               (double)s_acc.frac / Q48;
            const double ref = amp * sin(w * pos);
            const double e = (double)out[i] - ref;
            sig += ref * ref;
            err += e * e;
            sxx += ref * ref;
            sxy += ref * (double)out[i];
            if (fabs(e) > r.max_err) r.max_err = fabs(e);
        }
    }
    if (r.snr_db == 0.0) {
        r.snr_db = err > 0.0 ? 10.0 * log10(sig / err) : 200.0;
        r.gain_db = 20.0 * log10(sxy / sxx);
    }
    free(in);
    free(out);
    bm_resampler_destroy(rs);
    return r;
}

BM_TEST(resampler_create_limits)
{
    BM_CHECK(bm_resampler_create(0, 0) == NULL);

    bm_resampler *rs = bm_resampler_create(2, 0);
    BM_REQUIRE(rs != NULL);
    BM_CHECK_EQ_U(bm_resampler_latency(rs), BM_RESAMPLE_DEFAULT_TAPS / 2);
    BM_CHECK_NEAR(bm_resampler_phase(rs), 0.0, 0.0);
    bm_resampler_destroy(rs);

    rs = bm_resampler_create(1, 1);          /* below the minimum */
    BM_REQUIRE(rs != NULL);
    BM_CHECK_EQ_U(bm_resampler_latency(rs), BM_RESAMPLE_MIN_TAPS / 2);
    bm_resampler_destroy(rs);

    rs = bm_resampler_create(1, 33);         /* rounded up to a multiple of 8 */
    BM_REQUIRE(rs != NULL);
    BM_CHECK_EQ_U(bm_resampler_latency(rs), 20);
    bm_resampler_destroy(rs);

    rs = bm_resampler_create(1, 100000);     /* above the maximum */
    BM_REQUIRE(rs != NULL);
    BM_CHECK_EQ_U(bm_resampler_latency(rs), BM_RESAMPLE_MAX_TAPS / 2);
    bm_resampler_destroy(rs);

    bm_resampler_destroy(NULL);
}

/* At a ratio of exactly 1 the resampler is a pure delay, bit for bit. */
BM_TEST(resampler_unity_is_exact_delay)
{
    bm_resampler *rs = bm_resampler_create(2, 0);
    BM_REQUIRE(rs != NULL);
    const uint32_t lat = bm_resampler_latency(rs);
    enum { N = 4000, B = 250 };
    static bm_sample_t in[N * 2], o0[N], o1[N];
    uint32_t seed = 7;
    for (uint32_t i = 0; i < N * 2; i++)
        in[i] = (bm_sample_t)((double)lcg(&seed) / 8388608.0 - 1.0) * 1e-3f;

    for (uint32_t done = 0; done < N; done += B) {
        bm_sample_t *outp[2] = { o0 + done, o1 + done };
        BM_CHECK_EQ_U(bm_resampler_needed(rs, 1.0, B), B);
        BM_CHECK_EQ_U(bm_resampler_process(rs, 1.0, in + 2 * done, B, outp, B), B);
    }
    uint32_t bad = 0;
    for (uint32_t i = 0; i < N; i++) {
        /* output i takes input i in and is the frame `lat` before it */
        bm_sample_t e0 = i >= lat ? in[2 * (i - lat)] : 0.0f;
        bm_sample_t e1 = i >= lat ? in[2 * (i - lat) + 1] : 0.0f;
        if (o0[i] != e0 || o1[i] != e1) bad++;
    }
    BM_CHECK_EQ_U(bad, 0);
    BM_CHECK_NEAR(bm_resampler_phase(rs), 0.0, 0.0);
    bm_resampler_destroy(rs);
}

/* The number of input frames used is what bm_resampler_needed said, and
 * over a long run it is the ratio, to within one frame. */
BM_TEST(resampler_input_accounting_is_exact)
{
    static const double ratios[] = { 0.99, 0.9997, 0.999999, 1.0, 1.000001, 1.00025, 1.01 };
    static bm_sample_t in[5000], out[4096];
    bm_sample_t *outp[1] = { out };
    memset(in, 0, sizeof in);
    uint32_t seed = 99;

    for (size_t r = 0; r < BM_ARRAY_LEN(ratios); r++) {
        bm_resampler *rs = bm_resampler_create(1, 16);
        BM_REQUIRE(rs != NULL);
        const uint64_t inc = ratio_inc(ratios[r]);
        uint64_t used_total = 0, out_total = 0;
        fixpos pos = { 0, 0 };
        uint32_t mismatches = 0;
        for (int it = 0; it < 3000; it++) {
            uint32_t n = 1 + lcg(&seed) % 4096;
            uint32_t need = bm_resampler_needed(rs, ratios[r], n);
            uint32_t used = bm_resampler_process(rs, ratios[r], in, need, outp, n);
            if (used != need) mismatches++;
            used_total += used;
            out_total += n;
            /* exactly the fixed-point position */
            fixpos_add(&pos, inc, n);
            if (used_total != pos.whole) mismatches++;
        }
        BM_CHECK_EQ_U(mismatches, 0);
        BM_CHECK_NEAR((double)used_total, (double)out_total * ratios[r], 1.0);
        BM_CHECK_NEAR(bm_resampler_phase(rs), (double)pos.frac / Q48, 1e-12);
        bm_resampler_destroy(rs);
    }

    /* out of range: clamped, not misbehaving */
    bm_resampler *rs = bm_resampler_create(1, 16);
    BM_REQUIRE(rs != NULL);
    BM_CHECK_NEAR(bm_resampler_needed(rs, 5.0, 1000), 1010, 1);
    BM_CHECK_NEAR(bm_resampler_needed(rs, 0.0, 1000), 990, 1);
    BM_CHECK_NEAR(bm_resampler_needed(rs, NAN, 1000), 990, 1);
    bm_resampler_destroy(rs);
}

/* How the output is cut into calls does not change a bit of it. */
BM_TEST(resampler_block_size_does_not_matter)
{
    enum { N = 6000 };
    static bm_sample_t in[N + 200], a[N], b[N];
    for (uint32_t i = 0; i < N + 200; i++)
        in[i] = (bm_sample_t)(0.4 * sin(0.37 * i) + 0.3 * sin(0.011 * i));
    const double ratio = 1.00037;

    bm_resampler *rs = bm_resampler_create(1, 0);
    BM_REQUIRE(rs != NULL);
    bm_sample_t *pa[1] = { a };
    uint32_t used_a = bm_resampler_process(rs, ratio, in, N + 200, pa, N);
    bm_resampler_reset(rs);

    uint32_t seed = 3, used_b = 0;
    for (uint32_t done = 0; done < N;) {
        uint32_t n = 1 + lcg(&seed) % 700;
        if (n > N - done) n = N - done;
        bm_sample_t *pb[1] = { b + done };
        used_b += bm_resampler_process(rs, ratio, in + used_b, N + 200 - used_b, pb, n);
        done += n;
    }
    BM_CHECK_EQ_U(used_a, used_b);
    BM_CHECK(memcmp(a, b, sizeof a) == 0);
    bm_resampler_destroy(rs);
}

/* Channels are independent and interleaved input is read correctly. */
BM_TEST(resampler_channels_are_independent)
{
    enum { N = 2048, CH = 5 };
    static bm_sample_t in[(N + 64) * CH], mono_in[N + 64];
    static bm_sample_t out[CH][N], mono_out[N];
    for (uint32_t i = 0; i < N + 64; i++)
        for (uint32_t c = 0; c < CH; c++)
            in[i * CH + c] = (bm_sample_t)(0.5 * sin(0.01 * (c + 1) * i + c));
    const double ratio = 0.99963;

    bm_resampler *rs = bm_resampler_create(CH, 32);
    bm_resampler *mono = bm_resampler_create(1, 32);
    BM_REQUIRE(rs != NULL && mono != NULL);
    bm_sample_t *outp[CH];
    for (uint32_t c = 0; c < CH; c++) outp[c] = out[c];
    uint32_t used = bm_resampler_process(rs, ratio, in, N + 64, outp, N);

    for (uint32_t c = 0; c < CH; c++) {
        for (uint32_t i = 0; i < N + 64; i++) mono_in[i] = in[i * CH + c];
        bm_resampler_reset(mono);
        bm_sample_t *mp[1] = { mono_out };
        BM_CHECK_EQ_U(bm_resampler_process(mono, ratio, mono_in, N + 64, mp, N), used);
        BM_CHECK(memcmp(mono_out, out[c], sizeof mono_out) == 0);
    }
    bm_resampler_destroy(rs);
    bm_resampler_destroy(mono);
}

/* A steady level comes out as the same level: every filter phase has unity
 * gain at 0 Hz. */
BM_TEST(resampler_dc_is_exact)
{
    enum { N = 20000 };
    static bm_sample_t in[N + 400], out[N];
    for (uint32_t i = 0; i < N + 400; i++) in[i] = 0.75f;
    bm_resampler *rs = bm_resampler_create(1, 0);
    BM_REQUIRE(rs != NULL);
    bm_sample_t *outp[1] = { out };
    bm_resampler_process(rs, 1.00731, in, N + 400, outp, N);
    double worst = 0.0;
    for (uint32_t i = 200; i < N; i++)
        if (fabs((double)out[i] - 0.75) > worst) worst = fabs((double)out[i] - 0.75);
    BM_CHECK(worst < 5e-7);
    bm_resampler_destroy(rs);
}

/* Too little input: silence for the rest, everything given is used, and the
 * resampler goes on afterwards. */
BM_TEST(resampler_underrun_gives_silence)
{
    enum { N = 512 };
    static bm_sample_t in[N], out[N];
    for (uint32_t i = 0; i < N; i++) in[i] = 0.5f;
    bm_resampler *rs = bm_resampler_create(1, 16);
    BM_REQUIRE(rs != NULL);
    bm_sample_t *outp[1] = { out };

    BM_CHECK_EQ_U(bm_resampler_process(rs, 1.0, in, 100, outp, N), 100);
    BM_CHECK(out[50] != 0.0f);
    uint32_t nonzero = 0;
    for (uint32_t i = 100; i < N; i++) nonzero += out[i] != 0.0f;
    BM_CHECK_EQ_U(nonzero, 0);
    BM_CHECK_NEAR(bm_resampler_phase(rs), 0.0, 0.0);

    /* no input at all */
    BM_CHECK_EQ_U(bm_resampler_process(rs, 1.0, in, 0, outp, 64), 0);
    for (uint32_t i = 0; i < 64; i++) nonzero += out[i] != 0.0f;
    BM_CHECK_EQ_U(nonzero, 0);

    /* and on it goes */
    BM_CHECK_EQ_U(bm_resampler_process(rs, 1.0, in, N, outp, N), N);
    BM_CHECK_NEAR(out[N - 1], 0.5, 1e-6);

    /* reset clears the history */
    bm_resampler_reset(rs);
    memset(in, 0, sizeof in);
    bm_resampler_process(rs, 1.0, in, N, outp, N);
    for (uint32_t i = 0; i < N; i++) nonzero += out[i] != 0.0f;
    BM_CHECK_EQ_U(nonzero, 0);
    bm_resampler_destroy(rs);
}

/* Ratio accuracy and noise: a 1 kHz sine against the analytic output. */
BM_TEST(resampler_sine_snr)
{
    static const double ratios[] = { 0.99, 0.9997, 0.99999, 1.00001, 1.0003, 1.001, 1.01 };
    double worst = 1e9;
    for (size_t i = 0; i < BM_ARRAY_LEN(ratios); i++) {
        sine_result r = run_sine(0, ratios[i], 1000.0, 1u << 17, 256);
        if (r.snr_db < worst) worst = r.snr_db;
        BM_CHECK(r.snr_db > 110.0);
        BM_CHECK_NEAR(r.gain_db, 0.0, 0.001);
    }
    printf("   resampler: 48 taps, 1 kHz sine, ratios 0.99..1.01: SNR >= %.1f dB\n", worst);

    /* the cheaper and the longer filter */
    sine_result r16 = run_sine(16, 1.0003, 1000.0, 1u << 16, 256);
    sine_result r32 = run_sine(32, 1.0003, 1000.0, 1u << 16, 256);
    sine_result r64 = run_sine(64, 1.0003, 1000.0, 1u << 16, 256);
    printf("   resampler: 1 kHz SNR with 16 / 32 / 64 taps: %.1f / %.1f / %.1f dB\n",
           r16.snr_db, r32.snr_db, r64.snr_db);
    BM_CHECK(r16.snr_db > 50.0);
    BM_CHECK(r32.snr_db > 80.0);
    BM_CHECK(r64.snr_db > 120.0);
}

/* Pass band: flat to 20 kHz, and clean to 20 kHz. */
BM_TEST(resampler_passband)
{
    static const double freqs[] = { 20.0, 100.0, 440.0, 1000.0, 5000.0, 10000.0,
                                    15000.0, 18000.0, 19000.0, 20000.0 };
    double worst_gain = 0.0, worst_snr = 1e9;
    for (size_t i = 0; i < BM_ARRAY_LEN(freqs); i++) {
        sine_result r = run_sine(0, 1.0003, freqs[i], 1u << 16, 256);
        if (fabs(r.gain_db) > worst_gain) worst_gain = fabs(r.gain_db);
        if (r.snr_db < worst_snr) worst_snr = r.snr_db;
        BM_CHECK_NEAR(r.gain_db, 0.0, 0.005);
        BM_CHECK(r.snr_db > 95.0);
    }
    printf("   resampler: 20 Hz..20 kHz at +300 ppm: gain within %.5f dB, SNR >= %.1f dB\n",
           worst_gain, worst_snr);

    /* beyond the audio band the filter rolls off but stays well behaved */
    sine_result r22 = run_sine(0, 1.0003, 22000.0, 1u << 16, 256);
    BM_CHECK(r22.gain_db < 0.01 && r22.gain_db > -3.0);
}

/* The ratio may change from block to block (that is what the drift loop
 * does); the output stays the analytic one. */
BM_TEST(resampler_ratio_changes_are_seamless)
{
    const double w = TWO_PI * 3000.0 / 48000.0;
    bm_resampler *rs = bm_resampler_create(1, 0);
    BM_REQUIRE(rs != NULL);
    const uint32_t lat = bm_resampler_latency(rs);
    enum { B = 128, BLOCKS = 600 };
    static bm_sample_t in[B + 16], out[B];
    bm_sample_t *outp[1] = { out };
    uint64_t in_pos = 0;
    fixpos s_acc = { 0, 0 };
    double sig = 0.0, err = 0.0;

    for (uint32_t blk = 0; blk < BLOCKS; blk++) {
        /* a slow sweep between -800 and +800 ppm with steps on top */
        const double ratio = 1.0 + 8e-4 * sin(0.05 * blk) + ((blk & 7u) == 0 ? 5e-5 : 0.0);
        const uint64_t inc = ratio_inc(ratio);
        uint32_t need = bm_resampler_needed(rs, ratio, B);
        for (uint32_t i = 0; i < need; i++)
            in[i] = (bm_sample_t)(0.5 * sin(w * (double)(in_pos + i)));
        BM_CHECK_EQ_U(bm_resampler_process(rs, ratio, in, need, outp, B), need);
        in_pos += need;
        for (uint32_t i = 0; i < B; i++) {
            fixpos_add(&s_acc, inc, 1);
            if (blk < 4) continue;
            const double pos = (double)s_acc.whole - (double)lat - 1.0 +
                               (double)s_acc.frac / Q48;
            const double ref = 0.5 * sin(w * pos);
            sig += ref * ref;
            err += ((double)out[i] - ref) * ((double)out[i] - ref);
        }
    }
    const double snr = 10.0 * log10(sig / err);
    printf("   resampler: ratio changing every block, 3 kHz: SNR %.1f dB\n", snr);
    BM_CHECK(snr > 105.0);
    bm_resampler_destroy(rs);
}

/* Not a pass/fail matter, but worth a line: how much CPU a card costs. */
BM_TEST(resampler_speed)
{
    enum { CH = 8, B = 256, BLOCKS = 2000 };
    static bm_sample_t in[(B + 8) * CH], out[CH][B];
    for (uint32_t i = 0; i < (B + 8) * CH; i++) in[i] = (bm_sample_t)sin(0.01 * i);
    bm_resampler *rs = bm_resampler_create(CH, 0);
    BM_REQUIRE(rs != NULL);
    bm_sample_t *outp[CH];
    for (uint32_t c = 0; c < CH; c++) outp[c] = out[c];

    const uint64_t t0 = bm_time_ns();
    for (uint32_t blk = 0; blk < BLOCKS; blk++) {
        uint32_t need = bm_resampler_needed(rs, 1.0002, B);
        bm_resampler_process(rs, 1.0002, in, need, outp, B);
    }
    const double secs = (double)(bm_time_ns() - t0) / 1e9;
    const double audio = (double)B * BLOCKS / 48000.0;
    printf("   resampler: 8 channels, 48 taps: %.0fx real time at 48 kHz (%.2f %% of one CPU)\n",
           audio / secs, 100.0 * secs / audio);
    BM_CHECK(secs > 0.0);
    bm_resampler_destroy(rs);
}

BM_TEST_MAIN("resample",
             BM_CASE(resampler_create_limits),
             BM_CASE(resampler_unity_is_exact_delay),
             BM_CASE(resampler_input_accounting_is_exact),
             BM_CASE(resampler_block_size_does_not_matter),
             BM_CASE(resampler_channels_are_independent),
             BM_CASE(resampler_dc_is_exact),
             BM_CASE(resampler_underrun_gives_silence),
             BM_CASE(resampler_sine_snr),
             BM_CASE(resampler_passband),
             BM_CASE(resampler_ratio_changes_are_seamless),
             BM_CASE(resampler_speed))
