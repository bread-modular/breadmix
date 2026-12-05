/* Independent Big Modular FX rack v0.1.0 oracle, revision
 * 2f2fe7c4d937274721a5d78047e54ac94ba934e5. 44.1 kHz, 64-frame blocks,
 * 196608 zeros after controls, then a 0.75 impulse, saturated S16 output. */
#include "bm_test.h"
#include "test_fx_util.h"

#define RATE 44100u
#define BLOCK 64u
#define WARMUP 196608u
#define FRAMES 180864u

static void warm_up(bm_processor *p, unsigned frames)
{
    for (unsigned i = 0; i < frames; i += BLOCK) {
        float zeros[BLOCK] = {0};
        fxt_run_mono(p, zeros, BLOCK, BLOCK);
    }
}

static long pcm(float x)
{
    long s = lrintf(x * 32768.0f);
    return s < -32768 ? -32768 : s > 32767 ? 32767 : s;
}

static float cv_ms(unsigned bpm, float cv)
{
    /* The host has no clock. Translate the oracle's CV into the corresponding
     * manual knob position (the target, not the measured echo position). */
    unsigned len = RATE * 30u / bpm;
    return (10.0f + cv * (float)(len - 11u)) / 44.1f;
}

static void check_peaks(const char *type, unsigned rate, float delay, float fb,
                        unsigned first, const long *peaks, unsigned count)
{
    bm_processor *p = fxt_make(type, rate, 1);
    BM_REQUIRE(p != NULL);
    p->vt->set_param(p, 0, delay);
    p->vt->set_param(p, 1, fb);
    warm_up(p, WARMUP);
    unsigned n = (first * count / BLOCK + 1u) * BLOCK;
    float *x = fxt_alloc(n);
    x[0] = 0.75f;
    fxt_run_mono(p, x, n, BLOCK);
    for (unsigned i = 0; i < n; i++) {
        long want = i && i % first == 0 && i / first <= count ? peaks[i / first - 1] : 0;
        if (pcm(x[i]) != want) {
            BM_FAIL_("%s %u Hz frame %u: %ld PCM, want %ld", type, rate, i, pcm(x[i]), want);
            break;
        }
    }
    free(x);
    fxt_free(p);
}

BM_TEST(comb_echoes_match_the_board)
{
    static const long left[] = {24576, 12288, 6144}, right[] = {24576, 18384, 13751, 10286};
    check_peaks("delayverb", RATE, cv_ms(120, 0.5f), 50.0f, 5519, left, 3);
    check_peaks("delayverb", RATE, cv_ms(90, 0.5f), 50.0f, 7356, left, 1);
    float ms = 1.0f + (2204.0f / 44.1f - 1.0f) * (37.0f / 127.0f);
    float fb = 50.0f + 50.0f * (63.0f / 127.0f);
    check_peaks("resonator", RATE, ms, fb, 673, right, 4);
}

BM_TEST(wet_only_startup_has_the_moving_integer_tap)
{
    for (unsigned type = 0; type < 2; type++) {
        const char *name = type ? "resonator" : "delayverb";
        const unsigned cap = type ? 2205u : 88200u;
        bm_processor *p = fxt_make(name, RATE, 1);
        BM_REQUIRE(p != NULL);
        float *x = fxt_alloc(cap);
        x[0] = 0.75f;
        fxt_run_mono(p, x, cap, BLOCK);
        /* A single impulse may even be skipped while the integer read head
         * advances by >1; compare against the stated firmware recurrence. */
        float len = (float)cap;
        for (unsigned i = 0; i < cap; i++) {
            len += (1.0f - len) * 0.0001f;
            float want = i && i == (unsigned)len ? 0.75f : 0.0f;
            if (x[i] != want) {
                BM_FAIL_("%s startup frame %u: %g, want %g", name, i, (double)x[i], (double)want);
                break;
            }
        }
        free(x);
        fxt_free(p);
    }
}

BM_TEST(knob_time_stays_in_seconds_at_other_rates)
{
    static const unsigned rates[] = {8000u, 48000u, 96000u};
    const char *const effects[] = {"delayverb", "resonator"};
    for (unsigned t = 0; t < 2; t++) for (unsigned r = 0; r < 3; r++) {
        unsigned rate = rates[r], n = rate / 40u;
        bm_processor *p = fxt_make(effects[t], rate, 1);
        BM_REQUIRE(p != NULL);
        p->vt->set_param(p, 0, 10.0f);
        warm_up(p, (unsigned)((uint64_t)WARMUP * rate / RATE));
        float *x = fxt_alloc(n);
        x[0] = 0.75f;
        fxt_run_mono(p, x, n, BLOCK);
        unsigned first = 0, count = 0;
        for (unsigned i = 0; i < n; i++) if (x[i] != 0) { first = i; count++; }
        BM_CHECK_EQ_U(count, 1);
        BM_CHECK(x[first] == 0.75f);
        if (labs((long)first - (long)(rate / 100u)) > 1)
            BM_FAIL_("%s %u Hz first %u, expected about %u", effects[t], rate, first, rate / 100u);
        free(x);
        fxt_free(p);
    }
}

BM_TEST(hall_and_delay_blend_match_the_board)
{
    static const unsigned ix[] = {1097, 1750, 2000, 4410, 5519, 11038, 16557, 44100, 88200, 132300};
    static const long point[][10] = {
        {68, 265, -131, 241, -158, 92, 96, 6, -1, 0},
        {35, 134, -66, 93, 12134, 6149, 3118, 9, -7, 2},
    };
    static const unsigned start[] = {4410, 22050, 44100, 88200, 132300, 176400};
    static const double rms[][6] = {
        {146.596, 34.0662, 9.60080, .856349, 0, 0},
        {192.591, 35.4207, 16.2248, 5.98647, 2.38699, .905012},
    };
    for (unsigned mixed = 0; mixed < 2; mixed++) {
        bm_processor *p = fxt_make("delayverb", RATE, 1);
        BM_REQUIRE(p != NULL);
        p->vt->set_param(p, 0, cv_ms(120, mixed ? 0.5f : 0.0f));
        p->vt->set_param(p, 1, mixed ? 50.0f : 0.0f);
        p->vt->set_param(p, 2, mixed ? 8.18973446f : 3.0f);
        p->vt->set_param(p, 3, mixed ? 100.0f * (64.0f / 127.0f) : 100.0f);
        warm_up(p, WARMUP);
        float *x = fxt_alloc(FRAMES);
        x[0] = 0.75f;
        fxt_run_mono(p, x, FRAMES, BLOCK);
        long max_point_error = 0;
        double max_rms_error = 0.0;
        for (unsigned i = 0; i < sizeof ix / sizeof ix[0]; i++) {
            long v = pcm(x[ix[i]]);
            long error = labs(v - point[mixed][i]);
            if (error > max_point_error) max_point_error = error;
            if (error > 2)
                BM_FAIL_("hall mix %u at %u: %ld PCM, oracle %ld", mixed, ix[i], v, point[mixed][i]);
        }
        for (unsigned i = 0; i < sizeof start / sizeof start[0]; i++) {
            double sum = 0.0;
            for (unsigned j = start[i]; j < start[i] + 4410; j++) {
                double v = (double)pcm(x[j]);
                sum += v * v;
            }
            double v = sqrt(sum / 4410.0), want = rms[mixed][i];
            double error = fabs(v - want);
            if (error > max_rms_error) max_rms_error = error;
            if (error > 0.08 + 0.007 * want)
                BM_FAIL_("hall mix %u window at %u: %.6f RMS PCM, oracle %.6f", mixed, start[i], v, want);
        }
        printf("    %s: max error %ld PCM (checkpoints), %.6f PCM (RMS windows)\n",
               mixed ? "Delay/reverb blend" : "Hall only", max_point_error, max_rms_error);
        free(x);
        fxt_free(p);
    }
}

BM_TEST_MAIN("fx rack", BM_CASE(comb_echoes_match_the_board), BM_CASE(wet_only_startup_has_the_moving_integer_tap),
             BM_CASE(knob_time_stays_in_seconds_at_other_rates), BM_CASE(hall_and_delay_blend_match_the_board))
