/*
 * test_fx_sidechain.c - the external side-chain of the compressors
 * ("glue", "compressor"; bm_fx_sidechain, process_keyed in bm_insert.h).
 *
 * Keyed, a compressor's detector reads the key and not its input: the
 * input is turned down by the key's level and nothing of the key is heard.
 * Measured here on the device alone; tests/test_mixer_sidechain.c has the
 * mixer's half, tests/test_app_sidechain.c the whole path.
 */
#include "bm_test.h"
#include "test_fx_util.h"

#include "breadmix/bm_fx.h"

#define RATE 48000u

static const char *const keyed_types[] = { "glue", "compressor" };
#define N_KEYED (sizeof keyed_types / sizeof keyed_types[0])

/* Runs x (ch channels) through p in blocks, keyed by k (kch channels; NULL:
 * not keyed). */
static void run_keyed(bm_processor *p, float *const *x, uint32_t ch, float *const *k,
                      uint32_t kch, size_t frames, uint32_t block)
{
    for (size_t at = 0; at < frames; at += block) {
        const uint32_t n = (uint32_t)(frames - at < block ? frames - at : block);
        float *io[2] = { x[0] + at, ch > 1 ? x[1] + at : NULL };
        if (!k) {
            p->vt->process(p, io, ch, n);
            continue;
        }
        const float *key[2] = { k[0] + at, kch > 1 ? k[1] + at : NULL };
        p->vt->process_keyed(p, io, ch, key, kch, n);
    }
}

static double rms_db(const float *x, size_t from, size_t to)
{
    double s = 0.0;
    for (size_t i = from; i < to; i++) s += (double)x[i] * x[i];
    return 10.0 * log10(s / (double)(to - from) + 1e-30);
}

static void sine(float *x, size_t n, double hz, double amp, double phase)
{
    for (size_t i = 0; i < n; i++)
        x[i] = (float)(amp * sin(2.0 * FXT_PI * hz * (double)i / RATE + phase));
}

/* A compressor set to duck: glue 4:1 at -20 dB, fastest times but one;
 * the Compressor 10:1 at -30 dB, fast, all wet, no make-up. */
static bm_processor *make_ducker(const char *type, uint32_t ch)
{
    bm_processor *p = fxt_make(type, RATE, ch);
    if (!p) return NULL;
    if (strcmp(type, "glue") == 0) {
        fxt_set(p, "threshold", -20.0f);
        fxt_set(p, "ratio", 1.0f);            /* 4:1 */
        fxt_set(p, "attack", 1.0f);           /* 0.1 ms */
        fxt_set(p, "release", 0.0f);          /* 0.1 s */
    } else {
        fxt_set(p, "threshold", -30.0f);
        fxt_set(p, "ratio", 10.0f);
        fxt_set(p, "attack", 0.1f);
        fxt_set(p, "release", 50.0f);
        fxt_set(p, "makeup", 0.0f);
        fxt_set(p, "mix", 100.0f);
    }
    p->vt->reset(p);
    return p;
}

BM_TEST(which_devices_take_a_key)
{
    for (unsigned i = 0; i < bm_fx_count(); i++) {
        const bm_fx_desc *d = bm_fx_at(i);
        bm_processor *p = bm_fx_create(d->type);
        BM_REQUIRE(p);
        const bool keyed = strcmp(d->type, "multiband") == 0 || strcmp(d->type, "glue") == 0 || strcmp(d->type, "compressor") == 0;
        BM_CHECK(bm_fx_sidechain(d) == keyed);
        BM_CHECK((p->vt->process_keyed != NULL) == keyed);
        fxt_free(p);
    }
    BM_CHECK(!bm_fx_sidechain(NULL));
}

/* The contract: keyed by a copy of its own input, a device gives what it
 * gives unkeyed, bit for bit. */
BM_TEST(keyed_by_its_own_input_is_unkeyed)
{
    const size_t n = RATE / 2;
    float *a[2] = { fxt_alloc(n), fxt_alloc(n) }, *b[2] = { fxt_alloc(n), fxt_alloc(n) };
    float *k[2] = { fxt_alloc(n), fxt_alloc(n) };
    for (unsigned t = 0; t < N_KEYED; t++) {
        for (uint32_t ch = 1; ch <= 2; ch++) {
            for (uint32_t c = 0; c < 2; c++) {
                sine(a[c], n, 110.0 + 50.0 * c, 0.9, 0.3 * c);
                for (size_t i = 0; i < n; i++) a[c][i] *= (float)((i / 2000) % 3) * 0.4f;
                memcpy(b[c], a[c], n * sizeof(float));
                memcpy(k[c], a[c], n * sizeof(float));
            }
            bm_processor *p = make_ducker(keyed_types[t], ch);
            bm_processor *q = make_ducker(keyed_types[t], ch);
            BM_REQUIRE(p && q);
            fxt_set(p, strcmp(keyed_types[t], "glue") == 0 ? "sc_hp" : "release", 120.0f);
            fxt_set(q, strcmp(keyed_types[t], "glue") == 0 ? "sc_hp" : "release", 120.0f);
            run_keyed(p, a, ch, NULL, 0, n, 256);
            run_keyed(q, b, ch, k, ch, n, 256);
            BM_CHECK(memcmp(a[0], b[0], n * sizeof(float)) == 0);
            if (ch == 2) BM_CHECK(memcmp(a[1], b[1], n * sizeof(float)) == 0);
            fxt_free(p);
            fxt_free(q);
        }
    }
    for (int c = 0; c < 2; c++) {
        free(a[c]);
        free(b[c]);
        free(k[c]);
    }
}

/*
 * The workflow measured: a quiet pad, under the threshold, is left alone
 * until a loud key comes; then it is turned down by what the curve says;
 * when the key stops it comes back.  The key itself is in none of it.
 */
BM_TEST(a_loud_key_ducks_a_quiet_input_by_the_curve)
{
    const size_t n = RATE * 3;
    float *x[2] = { fxt_alloc(n), fxt_alloc(n) }, *ref[2] = { fxt_alloc(n), fxt_alloc(n) };
    float *k[1] = { fxt_alloc(n) };
    /* expected steady reduction for a key at -6.02 dBFS (0.5 DC) */
    const double want_db[N_KEYED] = {
        -(-6.0206 + 20.0) * (1.0 - 1.0 / 4.0),       /* glue: feedback, (r - 1) / r x over */
        -(-6.0206 + 30.0) * (1.0 - 1.0 / 10.0),      /* compressor: feed-forward */
    };
    for (unsigned t = 0; t < N_KEYED; t++) {
        for (uint32_t c = 0; c < 2; c++) {
            sine(x[c], n, 330.0, 0.01, 0.5 * c);     /* -40 dBFS peak: under both thresholds */
            memcpy(ref[c], x[c], n * sizeof(float));
        }
        /* key: silent for 0.5 s, 0.5 for 1 s, silent again */
        for (size_t i = 0; i < n; i++) k[0][i] = (i >= RATE / 2 && i < RATE * 3 / 2) ? 0.5f : 0.0f;
        bm_processor *p = make_ducker(keyed_types[t], 2);
        bm_processor *q = make_ducker(keyed_types[t], 2);
        BM_REQUIRE(p && q);
        run_keyed(p, x, 2, k, 1, n, 256);
        run_keyed(q, ref, 2, NULL, 0, n, 256);    /* the same, unkeyed: no reduction */
        const uint32_t lat = p->vt->latency_frames(p);

        /* before the key: as unkeyed, which is the input (delayed) */
        const double before = rms_db(x[0], RATE / 4 + lat, RATE / 2 - 100);
        const double plain = rms_db(ref[0], RATE / 4 + lat, RATE / 2 - 100);
        BM_CHECK(fabs(before - plain) < 0.01);
        /* during: down by the curve */
        const double during = rms_db(x[0], RATE + lat, RATE * 3 / 2 - 100);
        const double during_ref = rms_db(ref[0], RATE + lat, RATE * 3 / 2 - 100);
        const double got = during - during_ref;
        BM_CHECK(fabs(got - want_db[t]) < 0.5);
        /* after: back (0.1 s / 50 ms release; 0.8 s is 8 of them) */
        const double after = rms_db(x[0], RATE * 3 / 2 + RATE * 4 / 5, n);
        const double after_ref = rms_db(ref[0], RATE * 3 / 2 + RATE * 4 / 5, n);
        BM_CHECK(fabs(after - after_ref) < 0.02);
        /* unkeyed, the quiet pad is not compressed at all */
        BM_CHECK(fabs(during_ref - plain) < 0.05);
        fprintf(stderr, "    %-8s keyed reduction %.2f dB (curve %.2f)\n", keyed_types[t], got,
                want_db[t]);
        fxt_free(p);
        fxt_free(q);
    }
    for (int c = 0; c < 2; c++) {
        free(x[c]);
        free(ref[c]);
    }
    free(k[0]);
}

/* Silence in, any key: silence out.  Nothing of the key leaks into the
 * audio, whatever the device's colour or clip. */
BM_TEST(the_key_is_never_heard)
{
    const size_t n = RATE;
    float *x[2] = { fxt_alloc(n), fxt_alloc(n) };
    float *k[2] = { fxt_alloc(n), fxt_alloc(n) };
    sine(k[0], n, 60.0, 1.0, 0.0);
    sine(k[1], n, 61.0, 1.0, 1.0);
    for (unsigned t = 0; t < N_KEYED; t++) {
        bm_processor *p = make_ducker(keyed_types[t], 2);
        BM_REQUIRE(p);
        if (strcmp(keyed_types[t], "glue") == 0) {
            fxt_set(p, "makeup", 20.0f);
            fxt_set(p, "clip", 1.0f);
            fxt_set(p, "mix", 50.0f);
        } else {
            fxt_set(p, "makeup", 36.0f);
            fxt_set(p, "mix", 50.0f);
        }
        memset(x[0], 0, n * sizeof(float));
        memset(x[1], 0, n * sizeof(float));
        run_keyed(p, x, 2, k, 2, n, 100);
        float peak = 0.0f;
        for (size_t i = 0; i < n; i++) peak = fmaxf(peak, fmaxf(fabsf(x[0][i]), fabsf(x[1][i])));
        BM_CHECK(peak == 0.0f);
        fxt_free(p);
    }
    free(x[0]);
    free(x[1]);
    free(k[0]);
    free(k[1]);
}

/* A stereo key is linked like a stereo input: its louder side decides. */
BM_TEST(a_stereo_key_is_linked)
{
    const size_t n = RATE;
    float *a[2] = { fxt_alloc(n), fxt_alloc(n) }, *b[2] = { fxt_alloc(n), fxt_alloc(n) };
    float *kl[2] = { fxt_alloc(n), fxt_alloc(n) }, *kr[2] = { fxt_alloc(n), fxt_alloc(n) };
    for (size_t i = 0; i < n; i++) {
        kl[0][i] = kr[1][i] = 0.5f;            /* the same key, once on each side */
        kl[1][i] = kr[0][i] = 0.01f;
    }
    for (unsigned t = 0; t < N_KEYED; t++) {
        for (uint32_t c = 0; c < 2; c++) {
            sine(a[c], n, 220.0, 0.03, 0.0);
            sine(b[c], n, 220.0, 0.03, 0.0);
        }
        bm_processor *p = make_ducker(keyed_types[t], 2), *q = make_ducker(keyed_types[t], 2);
        BM_REQUIRE(p && q);
        run_keyed(p, a, 2, kl, 2, n, 64);
        run_keyed(q, b, 2, kr, 2, n, 64);
        /* both sides of the input go down together, and by the same */
        BM_CHECK(memcmp(a[0], b[0], n * sizeof(float)) == 0);
        BM_CHECK(memcmp(a[0], a[1], n * sizeof(float)) == 0);
        BM_CHECK(rms_db(a[0], n / 2, n) < rms_db(b[0], 0, 100) - 6.0 ||
                 rms_db(a[0], n / 2, n) < -40.0);
        fxt_free(p);
        fxt_free(q);
    }
    for (int c = 0; c < 2; c++) {
        free(a[c]);
        free(b[c]);
        free(kl[c]);
        free(kr[c]);
    }
}

/* Keyed output does not depend on how the frames are cut into blocks. */
BM_TEST(keyed_output_does_not_depend_on_the_blocks)
{
    const size_t n = RATE;
    float *x[2] = { fxt_alloc(n), fxt_alloc(n) }, *y[2] = { fxt_alloc(n), fxt_alloc(n) };
    float *k[1] = { fxt_alloc(n) };
    for (size_t i = 0; i < n; i++) k[0][i] = (i % 4800) < 400 ? 0.8f * sinf((float)i * 0.01f) : 0.0f;
    const uint32_t blocks[] = { 1, 31, 32, 33, 480, 4096 };
    for (unsigned t = 0; t < N_KEYED; t++) {
        sine(x[0], n, 440.0, 0.2, 0.0);
        sine(x[1], n, 550.0, 0.2, 0.0);
        bm_processor *p = make_ducker(keyed_types[t], 2);
        BM_REQUIRE(p);
        run_keyed(p, x, 2, k, 1, n, 256);
        fxt_free(p);
        for (size_t b = 0; b < sizeof blocks / sizeof blocks[0]; b++) {
            sine(y[0], n, 440.0, 0.2, 0.0);
            sine(y[1], n, 550.0, 0.2, 0.0);
            bm_processor *q = make_ducker(keyed_types[t], 2);
            BM_REQUIRE(q);
            run_keyed(q, y, 2, k, 1, n, blocks[b]);
            BM_CHECK(memcmp(x[0], y[0], n * sizeof(float)) == 0);
            BM_CHECK(memcmp(x[1], y[1], n * sizeof(float)) == 0);
            fxt_free(q);
        }
    }
    for (int c = 0; c < 2; c++) {
        free(x[c]);
        free(y[c]);
    }
    free(k[0]);
}

/* Switching between keyed and not is no reset and no click: the gain moves
 * on from where it is. */
BM_TEST(switching_the_key_moves_smoothly)
{
    const size_t n = RATE * 2;
    float *x[2] = { fxt_alloc(n), fxt_alloc(n) };
    float *k[1] = { fxt_alloc(n) };
    for (size_t i = 0; i < n; i++) k[0][i] = 0.5f;
    for (unsigned t = 0; t < N_KEYED; t++) {
        for (uint32_t c = 0; c < 2; c++)
            for (size_t i = 0; i < n; i++) x[c][i] = 0.01f;   /* DC: the gain is the output */
        bm_processor *p = make_ducker(keyed_types[t], 2);
        BM_REQUIRE(p);
        run_keyed(p, x, 2, k, 1, n / 2, 128);                         /* ducked */
        float *rest[2] = { x[0] + n / 2, x[1] + n / 2 };
        run_keyed(p, rest, 2, NULL, 0, n / 2, 128);                    /* self: recovers */
        float jump = 0.0f;
        const uint32_t lat = p->vt->latency_frames(p);
        for (size_t i = n / 4; i + 1 < n; i++) jump = fmaxf(jump, fabsf(x[0][i + 1] - x[0][i]));
        BM_CHECK(x[0][n / 2 - 1] < 0.01f * 0.5f);                    /* it was ducked */
        BM_CHECK(x[0][n / 2 + lat + 1] < 0.01f * 0.5f);              /* still, right after */
        BM_CHECK(x[0][n - 1] > 0.01f * 0.999f);                      /* and came back */
        BM_CHECK(jump < 0.0002f);                                      /* no step */
        fxt_free(p);
    }
    free(x[0]);
    free(x[1]);
    free(k[0]);
}

BM_TEST_MAIN("fx_sidechain",
             BM_CASE(which_devices_take_a_key),
             BM_CASE(keyed_by_its_own_input_is_unkeyed),
             BM_CASE(a_loud_key_ducks_a_quiet_input_by_the_curve),
             BM_CASE(the_key_is_never_heard),
             BM_CASE(a_stereo_key_is_linked),
             BM_CASE(keyed_output_does_not_depend_on_the_blocks),
             BM_CASE(switching_the_key_moves_smoothly))
