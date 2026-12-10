/*
 * Bus widths and direct outs in the offline renderer (bm_render.h), which
 * the export uses: a mono group as the live mixer mixes it; a group on a
 * direct out is not in the master, so not in its render; a member's stem
 * is its own output whatever its group is.
 */
#include "bm_test.h"
#include "bm_test_util.h"
#include "test_render_util.h"

#define RATE RT_RATE
#define TAIL (BM_PLAYBACK_TAIL_MS * RATE / 1000u)
#define LEN  (2u * RATE)
#define SQ   0.70710678118654752440f

/* Three tracks at 0 dB: 0 and 1 mono and hard left, 2 (stereo) muted; no
 * sends; the master at 0 dB.  A group at -6 dB holds track 0. */
static uint32_t setup(rt_fixture *f, const char *tag)
{
    if (!rt_fixture_make(f, tag, 3, LEN)) return 0;
    bm_model *m = f->model;
    for (uint32_t t = 0; t < m->n_tracks; t++) {
        bm_track_model *tm = &m->tracks[t];
        tm->gain_db = 0.0f;
        tm->pan = -1.0f;
        tm->mute = t == 2;
        for (uint32_t k = 0; k < BM_MAX_BUSES; k++) tm->sends[k].level_db = BM_GAIN_MIN_DB;
    }
    m->master.gain_db = 0.0f;
    const int g = bm_model_add_group(m, "Drums");
    if (g < 0) return 0;
    m->buses[g].gain_db = -6.0f;
    if (bm_model_set_group(m, m->tracks[0].id, m->buses[g].id) != BM_OK) return 0;
    return m->buses[g].id;
}

static float x(const rt_fixture *f, int t, bm_frames_t p)
{
    return pbt_sample(1, f->tracks[t].id, 0, p);
}

/* Frames [from, to): left against x1 * l1 + x0 * l0, right against
 * x0 * r0 (track 1 is hard left).  Returns the samples that differ. */
static uint64_t mismatches(const float *out, bm_frames_t from, bm_frames_t to,
                           const rt_fixture *f, float l0, float r0, float l1)
{
    uint64_t bad = 0;
    for (bm_frames_t p = from; p < to; p++) {
        bad += fabsf(out[2 * p] - (x(f, 1, p) * l1 + x(f, 0, p) * l0)) > 1e-6f;
        bad += fabsf(out[2 * p + 1] - x(f, 0, p) * r0) > 1e-6f;
    }
    return bad;
}

BM_TEST(a_mono_group_is_rendered_as_it_is_heard)
{
    static rt_fixture f;
    const uint32_t gid = setup(&f, "render-buses-mono");
    BM_REQUIRE(gid != 0);
    const int gi = bm_model_find_bus(f.model, gid);
    const float g6 = bm_db_to_gain(-6.0f);
    int rc;
    bm_render_spec spec = rt_spec(&f, BM_RENDER_MASTER, 0, 0, BM_FRAME_NOW);

    /* stereo: the member's pan (hard left) goes through the group */
    float *out = rt_render(&spec, 4096, NULL, &rc);
    BM_REQUIRE(out != NULL);
    BM_CHECK_EQ_U(mismatches(out, 0, LEN - TAIL, &f, g6, 0.0f, 1.0f), 0);
    free(out);

    /* mono: the member before its pan, the group at its centre */
    f.model->buses[gi].channels = 1;
    out = rt_render(&spec, 4096, NULL, &rc);
    BM_REQUIRE(out != NULL);
    BM_CHECK_EQ_U(mismatches(out, 0, LEN - TAIL, &f, g6 * SQ, g6 * SQ, 1.0f), 0);
    free(out);

    /* and panned */
    f.model->buses[gi].pan = 1.0f;
    out = rt_render(&spec, 4096, NULL, &rc);
    BM_REQUIRE(out != NULL);
    BM_CHECK_EQ_U(mismatches(out, 0, LEN - TAIL, &f, 0.0f, g6, 1.0f), 0);
    free(out);
    rt_fixture_free(&f);
}

BM_TEST(a_group_on_a_direct_out_is_not_in_the_master)
{
    static rt_fixture f;
    const uint32_t gid = setup(&f, "render-buses-direct");
    BM_REQUIRE(gid != 0);
    const int gi = bm_model_find_bus(f.model, gid);
    BM_REQUIRE(bm_output_ref_set(&f.model->buses[gi].outputs[0], "alsa:USB:0", 2));
    int rc;
    bm_render_spec spec = rt_spec(&f, BM_RENDER_MASTER, 0, 0, BM_FRAME_NOW);
    float *out = rt_render(&spec, 4096, NULL, &rc);
    BM_REQUIRE(out != NULL);
    BM_CHECK_EQ_U(mismatches(out, 0, LEN - TAIL, &f, 0.0f, 0.0f, 1.0f), 0);   /* track 1 alone */
    free(out);

    /* a bus's sends too: on a direct out they do not come back */
    bm_model *m = f.model;
    m->tracks[1].sends[m->buses[0].slot].level_db = 0.0f;
    m->buses[0].gain_db = 0.0f;
    out = rt_render(&spec, 4096, NULL, &rc);
    BM_REQUIRE(out != NULL);
    BM_CHECK_EQ_U(mismatches(out, 0, LEN - TAIL, &f, 0.0f, 0.0f, 2.0f), 0);   /* direct + through bus 1 */
    free(out);
    BM_REQUIRE(bm_output_ref_set(&m->buses[0].outputs[0], "alsa:USB:0", 4));
    out = rt_render(&spec, 4096, NULL, &rc);
    BM_REQUIRE(out != NULL);
    BM_CHECK_EQ_U(mismatches(out, 0, LEN - TAIL, &f, 0.0f, 0.0f, 1.0f), 0);
    free(out);
    rt_fixture_free(&f);
}

BM_TEST(a_mix_bus_and_several_outputs_are_rendered_as_they_are_heard)
{
    static rt_fixture f;
    const uint32_t gid = setup(&f, "render-buses-mix");
    BM_REQUIRE(gid != 0);
    bm_model *m = f.model;
    /* bus 0 becomes a mix bus at -6 dB that takes track 1; track 0 stays
     * in its group at -6 dB */
    const float g6 = bm_db_to_gain(-6.0f);
    m->tracks[1].sends[m->buses[0].slot].level_db = 0.0f;        /* goes with the role */
    BM_REQUIRE(bm_model_set_bus_role(m, m->buses[0].id, BM_BUS_ROLE_MIX) == BM_OK);
    BM_REQUIRE(bm_model_set_group(m, m->tracks[1].id, m->buses[0].id) == BM_OK);
    m->buses[0].gain_db = -6.0f;
    int rc;
    bm_render_spec spec = rt_spec(&f, BM_RENDER_MASTER, 0, 0, BM_FRAME_NOW);
    float *out = rt_render(&spec, 4096, NULL, &rc);
    BM_REQUIRE(out != NULL);
    BM_CHECK_EQ_U(mismatches(out, 0, LEN - TAIL, &f, g6, 0.0f, g6), 0);   /* once, through the bus */
    free(out);

    /* the master and direct outs: in the render as in the master, once */
    m->buses[0].n_outputs = 3;
    BM_REQUIRE(bm_output_ref_set_lr(&m->buses[0].outputs[1], "alsa:USB:0", 5, 2));
    BM_REQUIRE(bm_output_ref_set(&m->buses[0].outputs[2], "alsa:USB:0", 6));
    out = rt_render(&spec, 4096, NULL, &rc);
    BM_REQUIRE(out != NULL);
    BM_CHECK_EQ_U(mismatches(out, 0, LEN - TAIL, &f, g6, 0.0f, g6), 0);
    free(out);

    /* direct outs alone, or no output at all: not in the master */
    m->buses[0].outputs[0] = m->buses[0].outputs[2];
    m->buses[0].n_outputs = 2;
    out = rt_render(&spec, 4096, NULL, &rc);
    BM_REQUIRE(out != NULL);
    BM_CHECK_EQ_U(mismatches(out, 0, LEN - TAIL, &f, g6, 0.0f, 0.0f), 0);
    free(out);
    m->buses[0].n_outputs = 0;
    out = rt_render(&spec, 4096, NULL, &rc);
    BM_REQUIRE(out != NULL);
    BM_CHECK_EQ_U(mismatches(out, 0, LEN - TAIL, &f, g6, 0.0f, 0.0f), 0);
    free(out);

    /* the master's further outputs change nothing in its file */
    m->buses[0].n_outputs = 1;
    memset(&m->buses[0].outputs[0], 0, sizeof m->buses[0].outputs[0]);
    m->master.n_outputs = 1;
    BM_REQUIRE(bm_output_ref_set(&m->master.outputs[0], "alsa:USB:0", 2));
    out = rt_render(&spec, 4096, NULL, &rc);
    BM_REQUIRE(out != NULL);
    BM_CHECK_EQ_U(mismatches(out, 0, LEN - TAIL, &f, g6, 0.0f, g6), 0);
    free(out);
    rt_fixture_free(&f);
}

BM_TEST(a_members_stem_does_not_depend_on_its_groups_width_or_output)
{
    static rt_fixture f;
    const uint32_t gid = setup(&f, "render-buses-stem");
    BM_REQUIRE(gid != 0);
    const int gi = bm_model_find_bus(f.model, gid);
    int rc;
    bm_render_spec spec = rt_spec(&f, BM_RENDER_TRACK, f.tracks[0].id, 0, BM_FRAME_NOW);
    float *plain = rt_render(&spec, 4096, NULL, &rc);
    BM_REQUIRE(plain != NULL);

    f.model->buses[gi].channels = 1;
    f.model->buses[gi].pan = 0.7f;
    BM_REQUIRE(bm_output_ref_set(&f.model->buses[gi].outputs[0], "alsa:USB:0", 2));
    float *out = rt_render(&spec, 4096, NULL, &rc);
    BM_REQUIRE(out != NULL);
    BM_CHECK(memcmp(out, plain, (size_t)LEN * 2 * sizeof(float)) == 0);
    /* its own output: hard left, at its own level */
    uint64_t bad = 0;
    for (bm_frames_t p = 0; p < LEN - TAIL; p++)
        bad += fabsf(out[2 * p] - x(&f, 0, p)) > 1e-6f || out[2 * p + 1] != 0.0f;
    BM_CHECK_EQ_U(bad, 0);
    free(out);
    free(plain);
    rt_fixture_free(&f);
}

BM_TEST_MAIN("render_buses",
             BM_CASE(a_mono_group_is_rendered_as_it_is_heard),
             BM_CASE(a_group_on_a_direct_out_is_not_in_the_master),
             BM_CASE(a_mix_bus_and_several_outputs_are_rendered_as_they_are_heard),
             BM_CASE(a_members_stem_does_not_depend_on_its_groups_width_or_output))
