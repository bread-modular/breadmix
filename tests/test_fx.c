/*
 * test_fx.c - the effects' registry and what every device promises
 * (bm_fx.h): valid descriptors, defaults, prepare, latency, parameters that
 * cannot break it, output that does not depend on the block size, reset,
 * stereo linking, silence, no clicks on edits, speed.  Each device's own
 * sound is tested in test_fx_filter.c, test_fx_limiter.c and
 * test_fx_dynamics.c.
 */
#include "bm_test.h"
#include "test_fx_util.h"

#include "breadmix/bm_fx.h"
#include "breadmix/bm_platform.h"

#include <float.h>

static const char *const types[] = { "filter", "limiter", "multiband", "compressor", "glue", "delayverb", "resonator", "contour" };
#define NTYPES (sizeof types / sizeof types[0])

BM_TEST(registry_lists_the_devices)
{
    BM_CHECK_EQ_U(bm_fx_count(), NTYPES);
    for (unsigned i = 0; i < NTYPES; i++) {
        const bm_fx_desc *d = bm_fx_at(i);
        BM_REQUIRE(d != NULL);
        BM_CHECK_STR(d->type, types[i]);
        BM_CHECK(bm_fx_find(types[i]) == d);
    }
    BM_CHECK(bm_fx_at(NTYPES) == NULL);
    BM_CHECK(bm_fx_at(~0u) == NULL);
    BM_CHECK(bm_fx_find("eq4") == NULL);
    BM_CHECK(bm_fx_find("") == NULL);
    BM_CHECK(bm_fx_find("Filter") == NULL);
    BM_CHECK(bm_fx_find(NULL) == NULL);
    BM_CHECK(bm_fx_create("eq4") == NULL);
    BM_CHECK(bm_fx_create(NULL) == NULL);
}

static bool plain_id(const char *s)
{
    if (!s || !*s) return false;
    for (; *s; s++)
        if (!((*s >= 'a' && *s <= 'z') || (*s >= '0' && *s <= '9') || *s == '_')) return false;
    return true;
}

static bool whole(float v) { return v == floorf(v); }

BM_TEST(descriptors_are_valid)
{
    for (unsigned t = 0; t < bm_fx_count(); t++) {
        const bm_fx_desc *d = bm_fx_at(t);
        BM_CHECK(plain_id(d->type));
        BM_CHECK(d->label && *d->label);
        BM_CHECK(d->n_params >= 1 && d->n_params <= BM_FX_MAX_PARAMS);
        BM_REQUIRE(d->params != NULL);
        for (unsigned i = 0; i < d->n_params; i++) {
            const bm_fx_param_desc *p = &d->params[i];
            BM_REQUIRE(p->id && p->label && p->unit && p->kind && p->options);
            if (!plain_id(p->id) || !*p->label) BM_FAIL_("%s: param %u: id '%s' label '%s'", d->type, i, p->id, p->label);
            for (unsigned j = 0; j < i; j++)
                if (strcmp(d->params[j].id, p->id) == 0) BM_FAIL_("%s: two params named %s", d->type, p->id);
            if (!(p->min < p->max && p->def >= p->min && p->def <= p->max && p->step >= 0.0f))
                BM_FAIL_("%s.%s: range %g..%g def %g step %g", d->type, p->id, p->min, p->max, p->def, p->step);
            if (strcmp(p->kind, "lin") == 0) {
                BM_CHECK(*p->options == '\0');
            } else if (strcmp(p->kind, "log") == 0) {
                BM_CHECK(p->min > 0.0f);
                BM_CHECK(*p->options == '\0');
            } else if (strcmp(p->kind, "bool") == 0) {
                BM_CHECK(p->min == 0.0f && p->max == 1.0f && p->step == 1.0f && whole(p->def));
                BM_CHECK(*p->options == '\0');
                BM_CHECK(*p->unit == '\0');
            } else if (strcmp(p->kind, "enum") == 0) {
                BM_CHECK(p->min == 0.0f && whole(p->max) && whole(p->def) && p->step == 1.0f);
                /* one name per value, none empty */
                unsigned names = 1;
                bool empty = p->options[0] == '\0' || p->options[0] == ',';
                for (const char *s = p->options; *s; s++) {
                    if (*s == ',') {
                        names++;
                        if (s[1] == ',' || s[1] == '\0') empty = true;
                    }
                }
                if (names != (unsigned)p->max + 1 || empty)
                    BM_FAIL_("%s.%s: %u names in '%s' for 0..%g", d->type, p->id, names, p->options, p->max);
            } else {
                BM_FAIL_("%s.%s: kind '%s'", d->type, p->id, p->kind);
            }
        }
    }
}

BM_TEST(create_gives_an_unprepared_device)
{
    for (unsigned t = 0; t < NTYPES; t++) {
        bm_processor *p = bm_fx_create(types[t]);
        BM_REQUIRE(p != NULL);
        const bm_processor_vtbl *vt = p->vt;
        BM_CHECK_STR(vt->type, types[t]);
        BM_CHECK(vt->prepare && vt->reset && vt->process && vt->set_param && vt->latency_frames && vt->destroy);
        BM_CHECK_EQ_U(vt->latency_frames(p), 0);
        /* before prepare: the audio passes as it is, calls are harmless */
        float l[64], r[64], l0[64];
        fxt_noise(l, 64, 0.9, 7);
        memcpy(r, l, sizeof r);
        memcpy(l0, l, sizeof l);
        float *io[2] = { l, r };
        vt->set_param(p, 0, 1.0f);
        vt->reset(p);
        vt->process(p, io, 2, 64);
        BM_CHECK(memcmp(l, l0, sizeof l) == 0 && memcmp(r, l0, sizeof r) == 0);
        vt->destroy(p);
    }
}

BM_TEST(prepare_checks_the_setup)
{
    static const bm_proc_setup bad[] = {
        { 0, 256, 2 }, { 7999, 256, 2 }, { 768001, 256, 2 }, { 48000, 256, 0 }, { 48000, 256, 3 },
    };
    for (unsigned t = 0; t < NTYPES; t++) {
        bm_processor *p = bm_fx_create(types[t]);
        BM_REQUIRE(p != NULL);
        for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; i++)
            BM_CHECK_EQ_I(p->vt->prepare(p, &bad[i]), BM_ERR_INVALID);
        BM_CHECK_EQ_I(p->vt->prepare(p, NULL), BM_ERR_INVALID);
        /* a failed prepare leaves it unprepared: audio passes */
        float x[8] = { 0.5f, -0.5f, 0.25f, 1, 0, 0, 0, 0 }, x0[8];
        memcpy(x0, x, sizeof x);
        float *io[1] = { x };
        p->vt->process(p, io, 1, 8);
        BM_CHECK(memcmp(x, x0, sizeof x) == 0);
        /* prepared, then prepared again for another rate */
        bm_proc_setup s = { 44100, 64, 1 };
        BM_CHECK_EQ_I(p->vt->prepare(p, &s), BM_OK);
        uint32_t lat44 = p->vt->latency_frames(p);
        s.sample_rate = 96000;
        s.channels = 2;
        BM_CHECK_EQ_I(p->vt->prepare(p, &s), BM_OK);
        uint32_t lat96 = p->vt->latency_frames(p);
        BM_CHECK(lat96 >= lat44);
        if (lat44) BM_CHECK(lat96 > lat44);
        p->vt->destroy(p);
    }
}

static uint32_t expected_latency(const char *type, uint32_t rate)
{
    if (strcmp(type, "limiter") == 0) return (uint32_t)lround(0.005 * rate);
    if (strcmp(type, "glue") == 0) return (uint32_t)lround(0.0001 * rate);
    return 0;
}

BM_TEST(latency_is_constant_after_prepare)
{
    static const uint32_t rates[] = { 8000, 44100, 48000, 88200, 96000, 192000, 768000 };
    for (unsigned t = 0; t < NTYPES; t++) {
        for (unsigned r = 0; r < sizeof rates / sizeof rates[0]; r++) {
            bm_processor *p = fxt_make(types[t], rates[r], 2);
            BM_REQUIRE(p != NULL);
            uint32_t want = expected_latency(types[t], rates[r]);
            if (p->vt->latency_frames(p) != want)
                BM_FAIL_("%s at %u Hz: latency %u, want %u", types[t], rates[r], p->vt->latency_frames(p), want);
            /* every parameter to both ends, processed: the latency stays */
            const bm_fx_desc *d = bm_fx_find(types[t]);
            float l[512], rr[512];
            fxt_noise(l, 512, 0.5, 3);
            memcpy(rr, l, sizeof rr);
            float *io[2] = { l, rr };
            for (int end = 0; end < 2; end++) {
                for (unsigned i = 0; i < d->n_params; i++)
                    p->vt->set_param(p, i, end ? d->params[i].max : d->params[i].min);
                p->vt->process(p, io, 2, 512);
                BM_CHECK_EQ_U(p->vt->latency_frames(p), want);
            }
            fxt_free(p);
        }
    }
}

/* Runs `frames` of a stereo test signal through a new `type` processor in
 * blocks of `block`, cut also at every scripted parameter change. */
#define CHANGES 12
static void scripted_run(const char *type, uint32_t rate, uint32_t block, float *l, float *r, size_t frames)
{
    const bm_fx_desc *d = bm_fx_find(type);
    bm_processor *p = fxt_make(type, rate, 2);
    if (!p) abort();
    fxt_noise(l, frames, 0.3, 11);
    fxt_add_sine(l, frames, rate, 110.0, 0.5);
    fxt_noise(r, frames, 0.3, 12);
    fxt_add_sine(r, frames, rate, 3000.0, 0.4);
    size_t at = 0;
    for (int c = 0; c <= CHANGES; c++) {
        size_t until = c < CHANGES ? (size_t)(c + 1) * frames / (CHANGES + 1) + (size_t)c * 37 : frames;
        if (c > 0) {
            /* parameter c-1 (cycling), to a fraction of its range */
            unsigned i = (unsigned)(c - 1) % d->n_params;
            const bm_fx_param_desc *q = &d->params[i];
            float frac = (float)((c * 7) % 10) / 9.0f;
            p->vt->set_param(p, i, q->min + (q->max - q->min) * frac);
        }
        while (at < until) {
            uint32_t n = (uint32_t)(until - at < block ? until - at : block);
            float *io[2] = { l + at, r + at };
            p->vt->process(p, io, 2, n);
            at += n;
        }
    }
    fxt_free(p);
}

BM_TEST(output_does_not_depend_on_the_block_size)
{
    static const uint32_t blocks[] = { 1, 7, 31, 32, 100, 256, 4096 };
    const size_t frames = 48000;
    float *l0 = fxt_alloc(frames), *r0 = fxt_alloc(frames);
    float *l = fxt_alloc(frames), *r = fxt_alloc(frames);
    for (unsigned t = 0; t < NTYPES; t++) {
        scripted_run(types[t], 48000, 64, l0, r0, frames);
        BM_CHECK(fxt_finite(l0, frames) && fxt_finite(r0, frames));
        for (unsigned b = 0; b < sizeof blocks / sizeof blocks[0]; b++) {
            scripted_run(types[t], 48000, blocks[b], l, r, frames);
            if (memcmp(l, l0, frames * sizeof(float)) != 0 || memcmp(r, r0, frames * sizeof(float)) != 0)
                BM_FAIL_("%s: blocks of %u differ from blocks of 64", types[t], blocks[b]);
        }
    }
    free(l0); free(r0); free(l); free(r);
}

BM_TEST(reset_forgets_the_history)
{
    const size_t frames = 24000;
    float *a = fxt_alloc(frames), *b = fxt_alloc(frames), *x = fxt_alloc(frames);
    for (unsigned t = 0; t < NTYPES; t++) {
        const bm_fx_desc *d = bm_fx_find(types[t]);
        bm_processor *used = fxt_make(types[t], 48000, 1);
        bm_processor *fresh = fxt_make(types[t], 48000, 1);
        BM_REQUIRE(used && fresh);
        /* a loud past, and parameters moved in the middle of it */
        fxt_noise(x, frames, 1.5, 5);
        fxt_run_mono(used, x, frames / 2, 128);
        for (unsigned i = 0; i < d->n_params; i += 2) {
            float v = d->params[i].min + 0.3f * (d->params[i].max - d->params[i].min);
            used->vt->set_param(used, i, v);
            fresh->vt->set_param(fresh, i, v);
        }
        fxt_run_mono(used, x + frames / 2, frames / 2, 128);
        used->vt->reset(used);
        fresh->vt->reset(fresh);
        fxt_sine(a, frames, 48000, 440, 0.7);
        fxt_add_sine(a, frames, 48000, 60, 0.4);
        memcpy(b, a, frames * sizeof(float));
        fxt_run_mono(used, a, frames, 128);
        fxt_run_mono(fresh, b, frames, 128);
        if (memcmp(a, b, frames * sizeof(float)) != 0) BM_FAIL_("%s: reset leaves history", types[t]);
        fxt_free(used);
        fxt_free(fresh);
    }
    free(a); free(b); free(x);
}

BM_TEST(stereo_of_one_signal_is_mono)
{
    const size_t frames = 48000;
    float *m = fxt_alloc(frames), *l = fxt_alloc(frames), *r = fxt_alloc(frames);
    for (unsigned t = 0; t < NTYPES; t++) {
        bm_processor *pm = fxt_make(types[t], 48000, 1), *ps = fxt_make(types[t], 48000, 2);
        BM_REQUIRE(pm && ps);
        fxt_noise(m, frames, 0.8, 9);
        fxt_add_sine(m, frames, 48000, 80, 0.8);
        memcpy(l, m, frames * sizeof(float));
        memcpy(r, m, frames * sizeof(float));
        fxt_run_mono(pm, m, frames, 256);
        float *io[2] = { l, r };
        fxt_run(ps, io, 2, frames, 256);
        BM_CHECK(memcmp(l, m, frames * sizeof(float)) == 0);
        BM_CHECK(memcmp(r, m, frames * sizeof(float)) == 0);
        fxt_free(pm);
        fxt_free(ps);
    }
    free(m); free(l); free(r);
}

BM_TEST(a_silent_channel_stays_silent)
{
    const size_t frames = 24000;
    float *l = fxt_alloc(frames), *r = fxt_alloc(frames);
    for (unsigned t = 0; t < NTYPES; t++) {
        bm_processor *p = fxt_make(types[t], 48000, 2);
        BM_REQUIRE(p != NULL);
        fxt_noise(l, frames, 1.0, 4);
        memset(r, 0, frames * sizeof(float));
        float *io[2] = { l, r };
        fxt_run(p, io, 2, frames, 100);
        BM_CHECK(fxt_peak(r, 0, frames) == 0.0);
        BM_CHECK(fxt_peak(l, 0, frames) > 0.01);
        fxt_free(p);
    }
    free(l); free(r);
}

BM_TEST(silence_after_sound_ends_in_zeros_without_denormals)
{
    const size_t frames = 48000 * 4;
    float *x = fxt_alloc(frames);
    for (unsigned t = 0; t < NTYPES; t++) {
        bm_processor *p = fxt_make(types[t], 48000, 1);
        BM_REQUIRE(p != NULL);
        fxt_noise(x, 48000, 1.0, 8);
        memset(x + 48000, 0, (frames - 48000) * sizeof(float));
        fxt_run_mono(p, x, frames, 256);
        bool denormal = false;
        for (size_t i = 0; i < frames; i++)
            if (x[i] != 0.0f && fabsf(x[i]) < FLT_MIN) denormal = true;
        BM_CHECK(!denormal);
        if (fxt_peak(x, frames - 48000, frames) != 0.0)
            BM_FAIL_("%s: no silence 3 s after the sound (%g)", types[t], fxt_peak(x, frames - 48000, frames));
        fxt_free(p);
    }
    free(x);
}

BM_TEST(odd_parameter_values_are_clamped_or_ignored)
{
    const size_t frames = 12000;
    float *ref = fxt_alloc(frames), *x = fxt_alloc(frames);
    for (unsigned t = 0; t < NTYPES; t++) {
        const bm_fx_desc *d = bm_fx_find(types[t]);
        /* what = 0: NaN and indexes past the end (ignored), compared with
         * nothing set; 1: +inf and 1e30, compared with max; 2: -inf, min;
         * 3: switches and lists 0.4 above / below a value, the value */
        for (int what = 0; what < 4; what++) {
            bm_processor *a = fxt_make(types[t], 48000, 1), *b = fxt_make(types[t], 48000, 1);
            BM_REQUIRE(a && b);
            for (unsigned i = 0; i < d->n_params; i++) {
                const bm_fx_param_desc *q = &d->params[i];
                bool whole_kind = q->kind[0] == 'b' || q->kind[0] == 'e';
                switch (what) {
                case 0:
                    a->vt->set_param(a, i, NAN);
                    break;
                case 1:
                    a->vt->set_param(a, i, i % 2 ? INFINITY : 1e30f);
                    b->vt->set_param(b, i, q->max);
                    break;
                case 2:
                    a->vt->set_param(a, i, i % 2 ? -INFINITY : -1e30f);
                    b->vt->set_param(b, i, q->min);
                    break;
                default:
                    if (whole_kind) {
                        float v = q->max;
                        a->vt->set_param(a, i, v - (i % 2 ? 0.4f : -0.4f));
                        b->vt->set_param(b, i, v);
                    }
                    break;
                }
            }
            if (what == 0) {
                a->vt->set_param(a, d->n_params, -100.0f);
                a->vt->set_param(a, BM_FX_MAX_PARAMS, -100.0f);
                a->vt->set_param(a, ~0u, -100.0f);
            }
            fxt_noise(ref, frames, 0.9, 21);
            fxt_add_sine(ref, frames, 48000, 100, 0.5);
            memcpy(x, ref, frames * sizeof(float));
            fxt_run_mono(a, x, frames, 256);
            fxt_run_mono(b, ref, frames, 256);
            BM_CHECK(fxt_finite(x, frames));
            if (memcmp(x, ref, frames * sizeof(float)) != 0) BM_FAIL_("%s: case %d differs", types[t], what);
            fxt_free(a);
            fxt_free(b);
        }
    }
    free(ref); free(x);
}

BM_TEST(every_rate_and_every_extreme_stays_finite)
{
    static const uint32_t rates[] = { 8000, 44100, 96000, 192000, 768000 };
    for (unsigned t = 0; t < NTYPES; t++) {
        const bm_fx_desc *d = bm_fx_find(types[t]);
        for (unsigned r = 0; r < sizeof rates / sizeof rates[0]; r++) {
            size_t frames = rates[r] / 4;
            float *l = fxt_alloc(frames), *rr = fxt_alloc(frames);
            bm_processor *p = fxt_make(types[t], rates[r], 2);
            BM_REQUIRE(p != NULL);
            /* settings jump every 101 frames among min, max and default,
             * on a signal far above full scale */
            fxt_noise(l, frames, 4.0, 1 + r);
            fxt_noise(rr, frames, 4.0, 2 + r);
            uint32_t seed = 99;
            for (size_t at = 0; at < frames; at += 101) {
                for (unsigned i = 0; i < d->n_params; i++) {
                    seed = seed * 1664525u + 1013904223u;
                    unsigned pick = (seed >> 16) % 3;
                    const bm_fx_param_desc *q = &d->params[i];
                    p->vt->set_param(p, i, pick == 0 ? q->min : pick == 1 ? q->max : q->def);
                }
                uint32_t n = (uint32_t)(frames - at < 101 ? frames - at : 101);
                float *io[2] = { l + at, rr + at };
                p->vt->process(p, io, 2, n);
            }
            if (!fxt_finite(l, frames) || !fxt_finite(rr, frames))
                BM_FAIL_("%s at %u Hz: not finite", types[t], rates[r]);
            double pk = fxt_peak(l, 0, frames);
            if (!(pk < 1000.0)) BM_FAIL_("%s at %u Hz: peak %g", types[t], rates[r], pk);
            fxt_free(p);
            free(l);
            free(rr);
        }
    }
}

/*
 * Every parameter moved from its default to the far end of its range while
 * a tone plays: the sharpest corner of the output around the move must be
 * no sharper than the sound has anyway before and after it (an abrupt
 * change would be a step).
 */
BM_TEST(edits_do_not_click)
{
    const uint32_t rate = 48000;
    const size_t half = rate / 2, frames = 2 * half;
    float *l = fxt_alloc(frames), *r = fxt_alloc(frames);
    /* the measure itself: the tone 3 dB softer from one sample to the next,
     * or 6 dB softer within 8 samples, at a crest, is a click */
    for (int ramp = 1; ramp <= 8; ramp += 7) {
        const size_t at = half + 55;     /* a quarter of 220 Hz after the zero crossing */
        const double to = ramp == 1 ? 0.7071 : 0.5;
        fxt_sine(l, frames, rate, 220, 0.25);
        fxt_add_sine(l, frames, rate, 3100, 0.01);
        for (size_t i = at; i < frames; i++) {
            double g = i - at >= (size_t)ramp ? to : 1.0 - (1.0 - to) * (double)(i - at + 1) / ramp;
            l[i] = (float)(l[i] * g);
        }
        double before = fxt_corner(l, half / 2, half), after = fxt_corner(l, frames - half / 2, frames);
        BM_CHECK(fxt_corner(l, half - 64, half + rate / 10) > 1.5 * (before > after ? before : after) + 1e-3);
    }
    for (unsigned t = 0; t < NTYPES; t++) {
        /* The rack intentionally moves integer taps, not crossfaded read heads. */
        if (strcmp(types[t], "delayverb") == 0 || strcmp(types[t], "resonator") == 0) continue;
        const bm_fx_desc *d = bm_fx_find(types[t]);
        for (unsigned i = 0; i < d->n_params; i++) {
            const bm_fx_param_desc *q = &d->params[i];
            float to = q->def - q->min > q->max - q->def ? q->min : q->max;
            bm_processor *p = fxt_make(types[t], rate, 2);
            BM_REQUIRE(p != NULL);
            fxt_sine(l, frames, rate, 220, 0.25);
            fxt_add_sine(l, frames, rate, 3100, 0.01);
            fxt_sine(r, frames, rate, 330, 0.25);
            float *io[2] = { l, r };
            fxt_run(p, io, 2, half, 128);
            p->vt->set_param(p, i, to);
            float *io2[2] = { l + half, r + half };
            fxt_run(p, io2, 2, half, 128);
            /* before: the settled sound; after: the settled new sound */
            double before = fxt_corner(l, half / 2, half), after = fxt_corner(l, frames - half / 2, frames);
            double around = fxt_corner(l, half - 64, half + rate / 10);
            double bound = 1.5 * (before > after ? before : after) + 1e-3;
            if (around > bound)
                BM_FAIL_("%s.%s -> %g: corner %.5f, settled %.5f / %.5f", types[t], q->id, to, around, before, after);
            fxt_free(p);
        }
    }
    free(l); free(r);
}

BM_TEST(devices_run_faster_than_realtime)
{
    const uint32_t rate = 48000;
    const size_t frames = rate;      /* one second, stereo */
    float *l = fxt_alloc(frames), *r = fxt_alloc(frames);
    for (unsigned t = 0; t < NTYPES; t++) {
        bm_processor *p = fxt_make(types[t], rate, 2);
        BM_REQUIRE(p != NULL);
        fxt_noise(l, frames, 0.9, 1);
        fxt_noise(r, frames, 0.9, 2);
        float *io[2] = { l, r };
        uint64_t t0 = bm_time_ns();
        fxt_run(p, io, 2, frames, 256);
        double s = (double)(bm_time_ns() - t0) * 1e-9;
        printf("    %-10s %7.1f x realtime (stereo, 48 kHz)\n", types[t], s > 0 ? 1.0 / s : 1e9);
        /* loose: also under the sanitizers and a loaded machine */
        BM_CHECK(s < 1.0);
        fxt_free(p);
    }
    free(l); free(r);
}

BM_TEST_MAIN("fx",
    BM_CASE(registry_lists_the_devices),
    BM_CASE(descriptors_are_valid),
    BM_CASE(create_gives_an_unprepared_device),
    BM_CASE(prepare_checks_the_setup),
    BM_CASE(latency_is_constant_after_prepare),
    BM_CASE(output_does_not_depend_on_the_block_size),
    BM_CASE(reset_forgets_the_history),
    BM_CASE(stereo_of_one_signal_is_mono),
    BM_CASE(a_silent_channel_stays_silent),
    BM_CASE(silence_after_sound_ends_in_zeros_without_denormals),
    BM_CASE(odd_parameter_values_are_clamped_or_ignored),
    BM_CASE(every_rate_and_every_extreme_stays_finite),
    BM_CASE(edits_do_not_click),
    BM_CASE(devices_run_faster_than_realtime))
