/*
 * test_render_inserts.c - the model's insert effects in an offline render
 * (bm_render.h): where they act in the mix and in a stem, bypassed ones
 * left out, ranges and reads that change nothing, effects that cannot be
 * made, and every processor destroyed with the renderer.
 *
 * The processors come through bm_render_spec.fx_create wrapped by
 * test_insert_util.h: counted, checked, and for the exact checks replaced
 * by something with a known output (silence, the sign turned).
 */
#include "bm_test.h"
#include "bm_test_util.h"
#include "test_insert_util.h"
#include "test_render_util.h"

#define RATE RT_RATE

static void model_flat(bm_model *m)
{
    for (uint32_t t = 0; t < m->n_tracks; t++) {
        bm_track_model *tm = &m->tracks[t];
        tm->gain_db = 0.0f;
        tm->pan = 0.0f;
        tm->mute = false;
        tm->solo = false;
        tm->to_master = true;
        for (uint32_t k = 0; k < BM_MAX_BUSES; k++) {
            tm->sends[k].level_db = BM_GAIN_MIN_DB;
            tm->sends[k].pre_fader = false;
        }
        memset(tm->inserts, 0, sizeof tm->inserts);
    }
    for (uint32_t b = 0; b < m->n_buses; b++) {
        m->buses[b].gain_db = 0.0f;
        m->buses[b].mute = false;
        m->buses[b].solo = false;
        memset(m->buses[b].inserts, 0, sizeof m->buses[b].inserts);
    }
    m->master.gain_db = 0.0f;
    m->master.mute = false;
    memset(m->master.inserts, 0, sizeof m->master.inserts);
}

static void put(bm_fx_slot_model *s, unsigned type, bool bypass)
{
    bm_model_insert_init(s, ti_type(type));
    s->bypass = bypass;
}

static bm_render_spec spec_of(rt_fixture *f, ti_counts *c, uint8_t target, uint32_t track,
                              bm_frames_t from, bm_frames_t to)
{
    bm_render_spec s = rt_spec(f, target, track, from, to);
    s.fx_create = ti_create;
    s.fx_user = c;
    return s;
}

static uint64_t count_diff(const float *a, const float *b, size_t n)
{
    uint64_t d = 0;
    for (size_t i = 0; i < n; i++) d += memcmp(&a[i], &b[i], sizeof *a) != 0;
    return d;
}

BM_TEST(inserts_act_where_the_mix_has_them)
{
    static rt_fixture f;
    static ti_counts c;
    BM_REQUIRE(bm_fx_count() > 0);
    BM_REQUIRE(rt_fixture_make(&f, "render-fx", 4, 30000));
    ti_counts_init(&c);
    model_flat(f.model);
    bm_render_spec spec = spec_of(&f, &c, BM_RENDER_MASTER, 0, 0, BM_FRAME_NOW);
    bm_render_info info;
    int rc;
    float *dry = rt_render(&spec, 4096, &info, &rc);
    BM_REQUIRE(dry != NULL);
    BM_CHECK_EQ_U(info.n_inserts, 0);
    const size_t n = 2u * 30000u;

    /* Every track's signal with its sign turned: the mix is exactly the
     * dry one turned (the mixer is linear and symmetric). */
    atomic_store(&c.mode, TI_NEGATE);
    for (uint32_t t = 0; t < f.model->n_tracks; t++) put(&f.model->tracks[t].inserts[t % 4], 0, false);
    float *neg = rt_render(&spec, 4096, &info, &rc);
    BM_REQUIRE(neg != NULL);
    BM_CHECK_EQ_U(info.n_inserts, 4);
    uint64_t wrong = 0;
    for (size_t i = 0; i < n; i++) wrong += neg[i] != -dry[i];
    BM_CHECK_EQ_U(wrong, 0);
    BM_CHECK_EQ_U(atomic_load(&c.channels_seen), (1u << 1) | (1u << 2));  /* mono and stereo */
    free(neg);

    /* Twice turned is the dry mix: inserts run in their order on a strip. */
    for (uint32_t t = 0; t < f.model->n_tracks; t++) put(&f.model->tracks[t].inserts[(t + 1) % 4], 0, false);
    float *twice = rt_render(&spec, 1000, &info, &rc);
    BM_REQUIRE(twice != NULL);
    BM_CHECK_EQ_U(count_diff(twice, dry, n), 0);
    free(twice);

    /* Bypassed ones are not even made. */
    model_flat(f.model);
    put(&f.model->master.inserts[2], 0, true);
    put(&f.model->buses[1].inserts[0], 0, true);
    const unsigned made = atomic_load(&c.created);
    float *by = rt_render(&spec, 4096, &info, &rc);
    BM_REQUIRE(by != NULL);
    BM_CHECK_EQ_U(info.n_inserts, 0);
    BM_CHECK_EQ_U(atomic_load(&c.created), made);
    BM_CHECK_EQ_U(count_diff(by, dry, n), 0);
    free(by);

    /* The master's: everything goes through it. */
    atomic_store(&c.mode, TI_ZERO);
    f.model->master.inserts[2].bypass = false;
    float *zero = rt_render(&spec, 4096, &info, &rc);
    BM_REQUIRE(zero != NULL);
    wrong = 0;
    for (size_t i = 0; i < n; i++) wrong += zero[i] != 0.0f;
    BM_CHECK_EQ_U(wrong, 0);
    free(zero);

    /* A bus's: what it gets from the sends. */
    model_flat(f.model);
    f.model->tracks[0].sends[f.model->buses[0].slot].level_db = 0.0f;
    f.model->tracks[0].to_master = false;
    for (uint32_t t = 1; t < f.model->n_tracks; t++) f.model->tracks[t].mute = true;
    float *sent = rt_render(&spec, 4096, &info, &rc);
    BM_REQUIRE(sent != NULL);
    BM_CHECK(sent[2 * 1000] != 0.0f);
    put(&f.model->buses[0].inserts[3], 0, false);
    float *bus0 = rt_render(&spec, 4096, &info, &rc);
    BM_REQUIRE(bus0 != NULL);
    wrong = 0;
    for (size_t i = 0; i < n; i++) wrong += bus0[i] != 0.0f;
    BM_CHECK_EQ_U(wrong, 0);
    free(bus0);
    free(sent);

    free(dry);
    BM_CHECK_EQ_U(ti_alive(&c), 0);
    BM_CHECK_EQ_U(atomic_load(&c.bad), 0);
    BM_CHECK(atomic_load(&c.max_frames) <= BM_RENDER_BLOCK);
    rt_fixture_free(&f);
}

BM_TEST(a_stem_has_its_tracks_inserts_and_not_the_masters)
{
    static rt_fixture f;
    static ti_counts c;
    BM_REQUIRE(rt_fixture_make(&f, "render-fx-stem", 3, 20000));
    ti_counts_init(&c);
    model_flat(f.model);
    const uint32_t id = f.tracks[1].id;
    bm_render_spec spec = spec_of(&f, &c, BM_RENDER_TRACK, id, 0, BM_FRAME_NOW);
    bm_render_info info;
    int rc;
    float *dry = rt_render(&spec, 4096, &info, &rc);
    BM_REQUIRE(dry != NULL);

    atomic_store(&c.mode, TI_ZERO);
    put(&f.model->master.inserts[0], 0, false);
    put(&f.model->buses[0].inserts[0], 0, false);
    put(&f.model->tracks[0].inserts[0], 0, false);           /* another track's */
    float *same = rt_render(&spec, 4096, &info, &rc);
    BM_REQUIRE(same != NULL);
    BM_CHECK_EQ_U(info.n_inserts, 0);
    BM_CHECK_EQ_U(atomic_load(&c.created), 0);
    BM_CHECK_EQ_U(count_diff(same, dry, 2u * 20000u), 0);
    free(same);

    atomic_store(&c.mode, TI_NEGATE);
    put(&f.model->tracks[1].inserts[3], 0, false);
    float *neg = rt_render(&spec, 777, &info, &rc);
    BM_REQUIRE(neg != NULL);
    BM_CHECK_EQ_U(info.n_inserts, 1);
    uint64_t wrong = 0;
    for (size_t i = 0; i < 2u * 20000u; i++) wrong += neg[i] != -dry[i];
    BM_CHECK_EQ_U(wrong, 0);
    free(neg);
    free(dry);
    BM_CHECK_EQ_U(ti_alive(&c), 0);
    BM_CHECK_EQ_U(atomic_load(&c.bad), 0);
    rt_fixture_free(&f);
}

/* With the build's real effects: reads of any size, and a range that
 * starts within BM_RENDER_FX_PREROLL_MS, are the whole render's bits. */
BM_TEST(a_range_with_effects_is_the_slice_of_the_whole)
{
    static rt_fixture f;
    static ti_counts c;
    const bm_frames_t len = (BM_RENDER_FX_PREROLL_MS + 1500u) * RATE / 1000u;
    BM_REQUIRE(rt_fixture_make(&f, "render-fx-range", 3, len));
    ti_counts_init(&c);
    model_flat(f.model);
    for (unsigned t = 0; t < f.model->n_tracks; t++) put(&f.model->tracks[t].inserts[0], t, false);
    put(&f.model->buses[0].inserts[1], 1, false);
    put(&f.model->master.inserts[3], 0, false);
    f.model->tracks[0].sends[f.model->buses[0].slot].level_db = -6.0f;
    /* Some values off their defaults, as a user leaves them. */
    for (unsigned t = 0; t < f.model->n_tracks; t++) {
        bm_fx_slot_model *s = &f.model->tracks[t].inserts[0];
        const bm_fx_desc *d = bm_fx_find(s->type);
        for (unsigned i = 0; i < d->n_params; i += 2)
            s->params[i] = bm_model_insert_clamp(d, i, d->params[i].min +
                                                 (d->params[i].max - d->params[i].min) * 0.3f);
    }

    bm_render_spec spec = spec_of(&f, &c, BM_RENDER_MASTER, 0, 0, BM_FRAME_NOW);
    bm_render_info info;
    int rc;
    float *whole = rt_render(&spec, 4096, &info, &rc);
    BM_REQUIRE(whole != NULL);
    BM_CHECK(info.exact_start);
    BM_CHECK_EQ_U(info.n_inserts, 5);
    float *small = rt_render(&spec, 61, &info, &rc);
    BM_REQUIRE(small != NULL);
    BM_CHECK_EQ_U(count_diff(small, whole, 2u * (size_t)len), 0);
    free(small);

    /* Within the effects' pre-roll from the start: exact. */
    const bm_frames_t from = 3u * RATE, to = from + 20000u;
    spec = spec_of(&f, &c, BM_RENDER_MASTER, 0, from, to);
    float *part = rt_render(&spec, 1500, &info, &rc);
    BM_REQUIRE(part != NULL);
    BM_CHECK(info.exact_start);
    BM_CHECK_EQ_U(info.preroll_frames, from);
    BM_CHECK_EQ_U(count_diff(part, whole + 2u * from, 2u * 20000u), 0);
    free(part);

    /* Further in: the effects hear the pre-roll, which is not all of it. */
    const bm_frames_t late = len - 10000u;
    spec = spec_of(&f, &c, BM_RENDER_MASTER, 0, late, BM_FRAME_NOW);
    float *end = rt_render(&spec, 4096, &info, &rc);
    BM_REQUIRE(end != NULL);
    BM_CHECK(!info.exact_start);
    BM_CHECK_EQ_U(info.preroll_frames, (bm_frames_t)BM_RENDER_FX_PREROLL_MS * RATE / 1000u);
    BM_CHECK_EQ_U(info.frames, 10000u);
    free(end);

    free(whole);
    BM_CHECK_EQ_U(ti_alive(&c), 0);
    BM_CHECK_EQ_U(atomic_load(&c.bad), 0);
    BM_CHECK_EQ_U(atomic_load(&c.channels_seen) & ~((1u << 1) | (1u << 2)), 0);
    rt_fixture_free(&f);
}

BM_TEST(rack_uses_the_builtin_factory_in_export)
{
    static rt_fixture f;
    BM_REQUIRE(rt_fixture_make(&f, "render-fx-rack", 3, 30000));
    model_flat(f.model);
    bm_render_spec spec = rt_spec(&f, BM_RENDER_MASTER, 0, 0, BM_FRAME_NOW);
    bm_render_info info;
    int rc;
    float *dry = rt_render(&spec, 4096, &info, &rc);
    BM_REQUIRE(dry != NULL);
    bm_fx_slot_model *r = &f.model->tracks[1].inserts[0];
    bm_model_insert_init(r, bm_fx_find("resonator"));
    r->params[0] = 8.0f;
    r->params[1] = 72.0f;
    bm_fx_slot_model *d = &f.model->master.inserts[0];
    bm_model_insert_init(d, bm_fx_find("delayverb"));
    d->params[0] = 70.0f;
    d->params[3] = 100.0f;
    float *wet = rt_render(&spec, 4096, &info, &rc);
    BM_REQUIRE(wet != NULL);
    BM_CHECK_EQ_U(info.n_inserts, 2);
    BM_CHECK(count_diff(wet, dry, 60000) > 30000);
    /* The wet output of the actual FX is audible after its initial silence. */
    float peak = 0;
    for (unsigned i = 0; i < 60000; i++) peak = fmaxf(peak, fabsf(wet[i]));
    BM_CHECK(peak > 0.01f && peak <= 1.0f);
    float *small = rt_render(&spec, 61, &info, &rc);
    BM_REQUIRE(small != NULL);
    BM_CHECK_EQ_U(count_diff(wet, small, 60000), 0);
    free(small); free(wet); free(dry);
    rt_fixture_free(&f);
}

BM_TEST(an_effect_that_cannot_be_made_fails_the_render)
{
    static rt_fixture f;
    static ti_counts c;
    BM_REQUIRE(rt_fixture_make(&f, "render-fx-fail", 2, 10000));
    ti_counts_init(&c);
    model_flat(f.model);
    put(&f.model->tracks[0].inserts[0], 0, false);
    put(&f.model->tracks[1].inserts[2], 1, false);
    put(&f.model->master.inserts[1], 0, false);
    bm_render_spec spec = spec_of(&f, &c, BM_RENDER_MASTER, 0, 0, BM_FRAME_NOW);
    bm_render *r = NULL;
    bm_render_info info;

    atomic_store(&c.fail_prepare, 1);
    BM_CHECK_EQ_I(bm_render_open(&r, &spec, &info), BM_ERR_NOMEM);
    BM_CHECK(r == NULL);
    BM_CHECK(strstr(info.problem, "insert 1 of track") != NULL);
    BM_CHECK_EQ_U(ti_alive(&c), 0);

    atomic_store(&c.fail_create, 2);
    BM_CHECK_EQ_I(bm_render_open(&r, &spec, &info), BM_ERR_NOMEM);
    BM_CHECK_EQ_U(ti_alive(&c), 0);

    /* One the build does not have (a session from a newer version). */
    atomic_store(&c.fail_create, 0);
    bm_strlcpy(f.model->master.inserts[1].type, "from-the-future", BM_ID_LEN);
    BM_CHECK_EQ_I(bm_render_open(&r, &spec, &info), BM_ERR_UNSUPPORTED);
    BM_CHECK(strstr(info.problem, "the master") != NULL);
    BM_CHECK_EQ_U(ti_alive(&c), 0);

    /* Closed before the end: everything goes too. */
    f.model->master.inserts[1].type[0] = '\0';
    BM_CHECK_EQ_I(bm_render_open(&r, &spec, &info), BM_OK);
    BM_CHECK_EQ_U(ti_alive(&c), 2);
    float buf[2 * 100];
    BM_CHECK_EQ_I((int)bm_render_read(r, buf, 100), 100);
    bm_render_close(r);
    BM_CHECK_EQ_U(ti_alive(&c), 0);
    BM_CHECK_EQ_U(atomic_load(&c.bad), 0);
    rt_fixture_free(&f);
}

BM_TEST_MAIN("render-inserts",
             BM_CASE(inserts_act_where_the_mix_has_them),
             BM_CASE(a_stem_has_its_tracks_inserts_and_not_the_masters),
             BM_CASE(a_range_with_effects_is_the_slice_of_the_whole),
             BM_CASE(rack_uses_the_builtin_factory_in_export),
             BM_CASE(an_effect_that_cannot_be_made_fails_the_render))
