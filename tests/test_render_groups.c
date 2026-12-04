/*
 * Groups in the offline renderer (bm_render.h), which the export uses: the
 * master of a take mixed through today's groups as the live mixer mixes
 * it, a group's recorded automation replayed, and the stem of a member
 * (its own output, before the group).
 */
#include "bm_test.h"
#include "bm_test_util.h"
#include "test_render_util.h"

#define RATE RT_RATE
#define TAIL (BM_PLAYBACK_TAIL_MS * RATE / 1000u)
#define LEN  (2u * RATE)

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

/* Frames [from, to) of the left side against want(p); the right side must
 * be silent.  Returns the samples that differ by more than 1e-6. */
static uint64_t mismatches(const float *out, bm_frames_t from, bm_frames_t to,
                           const rt_fixture *f, float g0, float g1)
{
    uint64_t bad = 0;
    for (bm_frames_t p = from; p < to; p++) {
        const float want = x(f, 1, p) * g1 + x(f, 0, p) * g0;
        bad += fabsf(out[2 * p] - want) > 1e-6f;
        bad += out[2 * p + 1] != 0.0f;
    }
    return bad;
}

BM_TEST(the_master_is_mixed_through_the_groups)
{
    static rt_fixture f;
    const uint32_t gid = setup(&f, "render-groups");
    BM_REQUIRE(gid != 0);
    const int gi = bm_model_find_bus(f.model, gid);
    const float g6 = bm_db_to_gain(-6.0f);
    int rc;
    bm_render_spec spec = rt_spec(&f, BM_RENDER_MASTER, 0, 0, BM_FRAME_NOW);
    float *out = rt_render(&spec, 4096, NULL, &rc);
    BM_REQUIRE(out != NULL);
    BM_CHECK_EQ_U(mismatches(out, 0, LEN - TAIL, &f, g6, 1.0f), 0);
    free(out);

    /* Its mute and its solo, as live. */
    f.model->buses[gi].mute = true;
    out = rt_render(&spec, 4096, NULL, &rc);
    BM_REQUIRE(out != NULL);
    BM_CHECK_EQ_U(mismatches(out, 0, LEN - TAIL, &f, 0.0f, 1.0f), 0);
    free(out);
    f.model->buses[gi].mute = false;
    f.model->buses[gi].solo = true;
    out = rt_render(&spec, 4096, NULL, &rc);
    BM_REQUIRE(out != NULL);
    BM_CHECK_EQ_U(mismatches(out, 0, LEN - TAIL, &f, g6, 0.0f), 0);
    free(out);
    f.model->buses[gi].solo = false;

    /* Ungrouped, track 0 is on the master again at its own level. */
    f.model->tracks[0].group_id = 0;
    out = rt_render(&spec, 4096, NULL, &rc);
    BM_REQUIRE(out != NULL);
    BM_CHECK_EQ_U(mismatches(out, 0, LEN - TAIL, &f, 1.0f, 1.0f), 0);
    free(out);
    rt_fixture_free(&f);
}

BM_TEST(a_groups_automation_is_replayed)
{
    static rt_fixture f;
    const uint32_t gid = setup(&f, "render-groups-auto");
    BM_REQUIRE(gid != 0);
    /* The log has the model's values at its start (so nothing else moves)
     * and the group's fader going from -6 to -12 dB at frame 30000. */
    const bm_model *m = f.model;
    for (int p = 0; p < f.n_params; p++) {
        const rt_param *pp = &f.params[p];
        if (pp->kind == BM_STRIP_TRACK) {
            const bm_track_model *t = &m->tracks[bm_model_find_track(m, pp->id)];
            f.initial[p] = pp->param == BM_PARAM_GAIN ? t->gain_db : pp->param == BM_PARAM_PAN ? t->pan
                         : pp->param == BM_PARAM_MUTE ? (t->mute ? 1.0f : 0.0f)
                         : pp->param == BM_PARAM_SOLO ? 0.0f : BM_GAIN_MIN_DB;
        } else {
            f.initial[p] = 0.0f;         /* the buses, the master: 0 dB, centre, on */
        }
    }
    const int pg = rt_param_add(&f, BM_STRIP_BUS, gid, BM_PARAM_GAIN, 0, -6.0f);
    f.ev[f.n_ev++] = (rt_ev){ 30000, pg, -12.0f };
    BM_REQUIRE(rt_write_log(&f, f.take_dir, NULL));
    /* the control stands elsewhere: the take's values are heard */
    f.model->buses[bm_model_find_bus(f.model, gid)].gain_db = 0.0f;

    int rc;
    bm_render_spec spec = rt_spec(&f, BM_RENDER_MASTER, 0, 0, BM_FRAME_NOW);
    float *out = rt_render(&spec, 1000, NULL, &rc);
    BM_REQUIRE(out != NULL);
    const uint32_t ramp = BM_MIX_RAMP_MS * RATE / 1000u;
    BM_CHECK_EQ_U(mismatches(out, 0, 30000, &f, bm_db_to_gain(-6.0f), 1.0f), 0);
    BM_CHECK_EQ_U(mismatches(out, 30000 + ramp, LEN - TAIL, &f, bm_db_to_gain(-12.0f), 1.0f), 0);
    free(out);

    /* Without automation, the control's value. */
    spec.automation = false;
    out = rt_render(&spec, 1000, NULL, &rc);
    BM_REQUIRE(out != NULL);
    BM_CHECK_EQ_U(mismatches(out, 0, LEN - TAIL, &f, 1.0f, 1.0f), 0);
    free(out);
    rt_fixture_free(&f);
}

BM_TEST(a_members_stem_is_its_own_output)
{
    static rt_fixture f;
    const uint32_t gid = setup(&f, "render-groups-stem");
    BM_REQUIRE(gid != 0);
    const int gi = bm_model_find_bus(f.model, gid);
    f.model->buses[gi].pan = 0.7f;
    f.model->buses[gi].mute = true;          /* the group's own: not in the stem */
    int rc;
    bm_render_spec spec = rt_spec(&f, BM_RENDER_TRACK, f.tracks[0].id, 0, BM_FRAME_NOW);
    float *stem = rt_render(&spec, 4096, NULL, &rc);
    BM_REQUIRE(stem != NULL);
    BM_CHECK_EQ_U(mismatches(stem, 0, LEN - TAIL, &f, 1.0f, 0.0f), 0);
    free(stem);

    /* The other track's stem has nothing of the group. */
    spec.track_id = f.tracks[1].id;
    stem = rt_render(&spec, 4096, NULL, &rc);
    BM_REQUIRE(stem != NULL);
    BM_CHECK_EQ_U(mismatches(stem, 0, LEN - TAIL, &f, 0.0f, 1.0f), 0);
    free(stem);

    /* The group soloed: its member's stem is heard, the other's is not. */
    f.model->buses[gi].solo = true;
    stem = rt_render(&spec, 4096, NULL, &rc);
    BM_REQUIRE(stem != NULL);
    BM_CHECK_EQ_U(mismatches(stem, 0, LEN - TAIL, &f, 0.0f, 0.0f), 0);
    free(stem);
    spec.track_id = f.tracks[0].id;
    stem = rt_render(&spec, 4096, NULL, &rc);
    BM_REQUIRE(stem != NULL);
    BM_CHECK_EQ_U(mismatches(stem, 0, LEN - TAIL, &f, 1.0f, 0.0f), 0);
    free(stem);

    /* Another track soloed: the member's stem is silent. */
    f.model->buses[gi].solo = false;
    f.model->tracks[1].solo = true;
    stem = rt_render(&spec, 4096, NULL, &rc);
    BM_REQUIRE(stem != NULL);
    BM_CHECK_EQ_U(mismatches(stem, 0, LEN - TAIL, &f, 0.0f, 0.0f), 0);
    free(stem);
    rt_fixture_free(&f);
}

BM_TEST_MAIN("render_groups",
             BM_CASE(the_master_is_mixed_through_the_groups),
             BM_CASE(a_groups_automation_is_replayed),
             BM_CASE(a_members_stem_is_its_own_output))
