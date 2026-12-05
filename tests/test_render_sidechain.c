/*
 * test_render_sidechain.c - external side-chains in an offline render
 * (bm_render.h): the model's keyed compressors on the master and on a bus
 * hear their track at the very frame the render mixes, whatever the reads
 * and the range; a track that is not there keys silence; stems are not
 * touched.
 *
 * For the exact checks the processors come through bm_render_spec.
 * fx_create wrapped by test_insert_util.h in TI_DUCK mode: keyed, a frame
 * is multiplied by 1 - |key| of the same frame; unkeyed, nothing changes.
 * So a keyed render must be the dry render times that, bit for bit.
 */
#include "bm_test.h"
#include "bm_test_util.h"
#include "test_insert_util.h"
#include "test_render_util.h"

#define LEN 60000u

static void model_flat(bm_model *m)
{
    for (uint32_t t = 0; t < m->n_tracks; t++) {
        bm_track_model *tm = &m->tracks[t];
        tm->gain_db = 0.0f;
        tm->pan = 0.0f;
        tm->mute = tm->solo = false;
        tm->to_master = true;
        for (uint32_t k = 0; k < BM_MAX_BUSES; k++) {
            tm->sends[k].level_db = BM_GAIN_MIN_DB;
            tm->sends[k].pre_fader = false;
        }
        memset(tm->inserts, 0, sizeof tm->inserts);
    }
    for (uint32_t b = 0; b < m->n_buses; b++) {
        m->buses[b].gain_db = 0.0f;
        m->buses[b].pan = 0.0f;
        m->buses[b].mute = m->buses[b].solo = false;
        memset(m->buses[b].inserts, 0, sizeof m->buses[b].inserts);
    }
    m->master.gain_db = 0.0f;
    m->master.mute = false;
    memset(m->master.inserts, 0, sizeof m->master.inserts);
}

static bm_render_spec spec_of(rt_fixture *f, ti_counts *c, uint8_t target, uint32_t track,
                              bm_frames_t from)
{
    bm_render_spec s = rt_spec(f, target, track, from, BM_FRAME_NOW);
    s.fx_create = ti_create;
    s.fx_user = c;
    return s;
}

static void key(bm_fx_slot_model *s, const char *type, bool on, uint32_t track)
{
    bm_model_insert_init(s, bm_fx_find(type));
    s->sidechain = on;
    s->key_track = track;
}

static uint64_t count_diff(const float *a, const float *b, size_t n)
{
    uint64_t d = 0;
    for (size_t i = 0; i < n; i++) d += memcmp(&a[i], &b[i], sizeof *a) != 0;
    return d;
}

/* Tracks: 0 the music (mono), 1 muted (mono), 2 the kick (stereo), muted
 * and not to the master: heard by nobody, keying the master. */
static void setup(rt_fixture *f)
{
    model_flat(f->model);
    f->model->tracks[1].mute = true;
    f->model->tracks[2].mute = true;
    f->model->tracks[2].to_master = false;
}

BM_TEST(the_offline_key_is_the_frame_being_mixed)
{
    static rt_fixture f;
    static ti_counts c;
    BM_REQUIRE(rt_fixture_make(&f, "render-sc", 3, LEN));
    ti_counts_init(&c);
    atomic_store(&c.mode, TI_DUCK);
    setup(&f);
    const uint32_t kick = f.model->tracks[2].id;
    const size_t n = 2u * LEN;
    bm_render_info info;
    int rc;

    bm_render_spec spec = spec_of(&f, &c, BM_RENDER_MASTER, 0, 0);
    float *dry = rt_render(&spec, 4096, &info, &rc);
    BM_REQUIRE(dry);

    /* the kick itself: its stem, unmuted, at 0 dB and centre (unity both
     * sides for a stereo track) */
    f.model->tracks[2].mute = false;
    bm_render_spec stem = spec_of(&f, &c, BM_RENDER_TRACK, kick, 0);
    float *k = rt_render(&stem, 4096, &info, &rc);
    BM_REQUIRE(k);
    f.model->tracks[2].mute = true;
    BM_CHECK(k[2 * 1000] != 0.0f && k[2 * 1000 + 1] != 0.0f);

    /* keyed by the kick: the dry mix times 1 - |kick| of the same frame */
    bm_fx_slot_model in;
    key(&in, "glue", true, kick);
    BM_CHECK_EQ_I(bm_model_insert_store(f.model, BM_STRIP_MASTER, 0, 8, &in), BM_OK);
    float *keyed = rt_render(&spec, 4096, &info, &rc);
    BM_REQUIRE(keyed);
    BM_CHECK_EQ_U(info.n_inserts, 1);
    uint64_t wrong = 0;
    for (size_t i = 0; i < LEN; i++) {
        const float a = fabsf(k[2 * i]), b = fabsf(k[2 * i + 1]);
        const float lvl = a > b ? a : b;
        const float g = lvl >= 1.0f ? 0.0f : 1.0f - lvl;
        wrong += keyed[2 * i] != dry[2 * i] * g;
        wrong += keyed[2 * i + 1] != dry[2 * i + 1] * g;
    }
    BM_CHECK_EQ_U(wrong, 0);
    BM_CHECK(count_diff(keyed, dry, n) > n / 2);        /* it did something */

    /* the same in other reads, and a range is its slice */
    float *other = rt_render(&spec, 999, &info, &rc);
    BM_REQUIRE(other);
    BM_CHECK_EQ_U(count_diff(other, keyed, n), 0);
    free(other);
    bm_render_spec part = spec_of(&f, &c, BM_RENDER_MASTER, 0, 21111);
    float *slice = rt_render(&part, 4096, &info, &rc);
    BM_REQUIRE(slice);
    BM_CHECK(info.exact_start);
    BM_CHECK_EQ_U(count_diff(slice, keyed + 2u * 21111u, 2u * (LEN - 21111u)), 0);
    free(slice);

    /* off, a track that is not there, an effect with no side-chain input:
     * nothing is keyed (TI_DUCK leaves it alone) */
    key(&in, "glue", false, kick);
    BM_CHECK_EQ_I(bm_model_insert_store(f.model, BM_STRIP_MASTER, 0, 8, &in), BM_OK);
    float *off = rt_render(&spec, 4096, &info, &rc);
    key(&in, "glue", true, 9999);
    BM_CHECK_EQ_I(bm_model_insert_store(f.model, BM_STRIP_MASTER, 0, 8, &in), BM_OK);
    float *gone = rt_render(&spec, 4096, &info, &rc);
    key(&in, "limiter", true, kick);
    BM_CHECK_EQ_I(bm_model_insert_store(f.model, BM_STRIP_MASTER, 0, 8, &in), BM_OK);
    float *lim = rt_render(&spec, 4096, &info, &rc);
    BM_REQUIRE(off && gone && lim);
    BM_CHECK_EQ_U(count_diff(off, dry, n), 0);
    BM_CHECK_EQ_U(count_diff(gone, dry, n), 0);
    BM_CHECK_EQ_U(count_diff(lim, dry, n), 0);
    free(off);
    free(gone);
    free(lim);

    /* a bus keyed: the music through bus 2 only */
    BM_CHECK_EQ_I(bm_model_insert_store(f.model, BM_STRIP_MASTER, 0, 8, NULL), BM_OK);
    f.model->tracks[0].to_master = false;
    f.model->tracks[0].sends[f.model->buses[1].slot].level_db = 0.0f;
    float *bus_dry = rt_render(&spec, 4096, &info, &rc);
    key(&in, "compressor", true, kick);
    BM_CHECK_EQ_I(bm_model_insert_store(f.model, BM_STRIP_BUS, 1, 4, &in), BM_OK);
    float *bus_keyed = rt_render(&spec, 4096, &info, &rc);
    BM_REQUIRE(bus_dry && bus_keyed);
    wrong = 0;
    for (size_t i = 0; i < LEN; i++) {
        const float a = fabsf(k[2 * i]), b = fabsf(k[2 * i + 1]);
        const float lvl = a > b ? a : b;
        const float g = lvl >= 1.0f ? 0.0f : 1.0f - lvl;
        wrong += bus_keyed[2 * i] != bus_dry[2 * i] * g;
        wrong += bus_keyed[2 * i + 1] != bus_dry[2 * i + 1] * g;
    }
    BM_CHECK_EQ_U(wrong, 0);
    /* the music's stem does not have the bus's compressor */
    bm_render_spec mstem = spec_of(&f, &c, BM_RENDER_TRACK, f.model->tracks[0].id, 0);
    const unsigned keyed_before = atomic_load(&c.keyed_calls);
    float *ms = rt_render(&mstem, 4096, &info, &rc);
    BM_REQUIRE(ms);
    BM_CHECK_EQ_U(info.n_inserts, 0);
    BM_CHECK_EQ_U(atomic_load(&c.keyed_calls), keyed_before);
    free(ms);

    free(bus_dry);
    free(bus_keyed);
    free(keyed);
    free(k);
    free(dry);
    BM_CHECK_EQ_U(ti_alive(&c), 0);
    BM_CHECK_EQ_U(atomic_load(&c.bad), 0);
    rt_fixture_free(&f);
}

/* The real compressor, offline: keyed by the kick the music comes down and
 * none of the kick is in the mix. */
static void real_keyed_render(const char *type, bm_strip_kind strip)
{
    static rt_fixture f;
    BM_REQUIRE(rt_fixture_make(&f, "render-sc-real", 3, LEN));
    setup(&f);
    f.model->tracks[0].gain_db = -40.0f;
    if (strip == BM_STRIP_TRACK) f.model->tracks[0].trim_db = -24.0f; /* before its compressor */
    const uint32_t kick = f.model->tracks[2].id;
    bm_render_spec spec = rt_spec(&f, BM_RENDER_MASTER, 0, 0, BM_FRAME_NOW);
    bm_render_info info;
    int rc;
    bm_fx_slot_model *s = strip == BM_STRIP_TRACK ? &f.model->tracks[0].inserts[0] : &f.model->master.inserts[0];
    const bm_fx_desc *d = bm_fx_find(type);
    bm_model_insert_init(s, d);
    for (uint32_t i = 0; i < d->n_params; i++) {
        if (strstr(d->params[i].id, "_thr")) s->params[i] = -44.0f;
        if (strstr(d->params[i].id, "_ratio")) s->params[i] = 10.0f;
        if (!strcmp(d->params[i].id, "threshold")) s->params[i] = -40.0f;
        if (!strcmp(d->params[i].id, "ratio")) s->params[i] = 10.0f;
        if (!strcmp(d->params[i].id, "makeup")) s->params[i] = 0.0f;
        if (!strcmp(d->params[i].id, "mix")) s->params[i] = 100.0f;
    }
    float *self = rt_render(&spec, 4096, &info, &rc);
    s->sidechain = true;
    s->key_track = kick;
    float *keyed = rt_render(&spec, 4096, &info, &rc);
    f.model->tracks[0].mute = true;
    float *silent = rt_render(&spec, 4096, &info, &rc);
    BM_REQUIRE(self && keyed && silent);
    double es = 0.0, ek = 0.0;
    float peak = 0.0f;
    for (size_t i = 2u * 4800u; i < 2u * LEN; i++) {
        es += (double)self[i] * self[i];
        ek += (double)keyed[i] * keyed[i];
    }
    for (size_t i = 0; i < 2u * LEN; i++) peak = fmaxf(peak, fabsf(silent[i]));
    const double db = 10.0 * log10(ek / es);
    fprintf(stderr, "    offline %s: keyed by the kick %.2f dB against itself\n", type, db);
    BM_CHECK(db < -6.0);
    BM_CHECK(peak == 0.0f);
    free(self);
    free(keyed);
    free(silent);
    rt_fixture_free(&f);
}

BM_TEST(the_real_compressor_ducks_offline) { real_keyed_render("compressor", BM_STRIP_MASTER); real_keyed_render("compressor", BM_STRIP_TRACK); }
BM_TEST(the_real_multiband_ducks_offline) { real_keyed_render("multiband", BM_STRIP_MASTER); real_keyed_render("multiband", BM_STRIP_TRACK); }

BM_TEST_MAIN("render_sidechain",
             BM_CASE(the_real_multiband_ducks_offline),
             BM_CASE(the_offline_key_is_the_frame_being_mixed),
             BM_CASE(the_real_compressor_ducks_offline))
