/*
 * Groups through the controller (bm_app.h): create, assign, ungroup,
 * errors, undo and redo, refused while recording; and what is heard, live
 * and from a take, on the dummy backend.
 */
#include "bm_test.h"
#include "bm_test_util.h"
#include "test_playback_util.h"

#include "breadmix/bm_app.h"
#include "breadmix/bm_audio_dummy.h"
#include "breadmix/bm_source_fade.h"

#include <stdlib.h>

#define RATE    48000u
#define BLOCK   256u
#define CAPTURE 2000000u
#define FADE    480u            /* bm_source_fade_frames(RATE) */
#define AMP     0.5f

typedef struct gfix {
    char              root[512], session[BM_PATH_LEN];
    bm_audio_backend *audio;
    bm_app           *app;
    bm_model         *model;
    uint32_t          id[4];
    uint64_t          blocks;     /* stepped so far */
    int               n_state;
} gfix;

static void poll(gfix *f)
{
    bm_app_event ev[64];
    int n;
    while ((n = bm_app_poll(f->app, ev, 64)) > 0)
        for (int i = 0; i < n; i++)
            if (ev[i].type == BM_APP_EVT_STATE) f->n_state++;
}

/* Four mono tracks on inputs 0..3, hard left; a session when `session`,
 * the engine (manual pace, a sine on every input) when `engine`. */
static bool gfix_open(gfix *f, bool session, bool engine)
{
    memset(f, 0, sizeof *f);
    bm_log_set_level((bm_log_level)-1);
    if (!bm_test_tmpdir(f->root, sizeof f->root, "appgrp")) return false;
    bm_dummy_options opt = { 0 };
    opt.pace = BM_DUMMY_PACE_MANUAL;
    opt.signal = BM_DUMMY_SIG_SINE;
    opt.amplitude = AMP;
    opt.capture_frames = CAPTURE;
    f->audio = bm_audio_dummy_create(&opt);
    bm_app_config cfg = { f->audio, NULL, f->root, NULL };
    f->app = bm_app_create(&cfg);
    f->model = malloc(sizeof *f->model);
    if (!f->audio || !f->app || !f->model) return false;
    bm_app_get_model(f->app, f->model);
    f->model->settings.n_devices = 1;
    bm_strlcpy(f->model->settings.devices[0].id, "dummy:0", sizeof f->model->settings.devices[0].id);
    bm_strlcpy(f->model->settings.clock_master, "dummy:0", sizeof f->model->settings.clock_master);
    if (bm_app_set_settings(f->app, &f->model->settings) != BM_OK) return false;
    if (session) {
        if (bm_app_session_new(f->app, "s", RATE, 24) != BM_OK) return false;
        if (!bm_path_join(f->session, sizeof f->session, f->root, "s")) return false;
    }
    for (int i = 0; i < 4; i++) {
        bm_input_ref in = { "dummy:0", (uint16_t)i };
        if (bm_app_track_add(f->app, NULL, 1, &in, &f->id[i]) != BM_OK) return false;
        bm_app_set_param(f->app, BM_STRIP_TRACK, f->id[i], BM_PARAM_PAN, 0, -1.0f, BM_ORIGIN_UI, 0);
    }
    if (engine && bm_app_engine_start(f->app) != BM_OK) return false;
    poll(f);
    f->n_state = 0;
    return true;
}

static void gfix_close(gfix *f)
{
    bm_app_destroy(f->app);
    if (f->audio) f->audio->vt->destroy(f->audio);
    free(f->model);
    bm_test_rmtree(f->root);
    bm_log_set_level(BM_LOG_INFO);
}

static bm_model *model(gfix *f)
{
    bm_app_get_model(f->app, f->model);
    return f->model;
}

static const bm_track_model *track(gfix *f, uint32_t id)
{
    bm_model *m = model(f);
    const int i = bm_model_find_track(m, id);
    return i >= 0 ? &m->tracks[i] : NULL;
}

static const bm_bus_model *bus(gfix *f, uint32_t id)
{
    bm_model *m = model(f);
    const int i = bm_model_find_bus(m, id);
    return i >= 0 ? &m->buses[i] : NULL;
}

static uint32_t group_of(gfix *f, uint32_t track_id)
{
    const bm_track_model *t = track(f, track_id);
    return t ? t->group_id : 0xFFFFFFFFu;
}

/* ------------------------------------------------------------------------
 * The operations
 * --------------------------------------------------------------------- */

BM_TEST(groups_are_created_changed_and_removed)
{
    gfix f;
    BM_REQUIRE(gfix_open(&f, false, false));
    const uint32_t t0 = f.id[0], t1 = f.id[1], t2 = f.id[2], t3 = f.id[3];
    const uint32_t bus1 = model(&f)->buses[0].id;
    const uint32_t rev0 = model(&f)->revision;

    /* Created with the tracks that were selected. */
    uint32_t g1 = 0, g2 = 0;
    const uint32_t sel[] = { t0, t1 };
    BM_REQUIRE(bm_app_group_create(f.app, NULL, sel, 2, &g1) == BM_OK);
    poll(&f);
    BM_CHECK_EQ_I(f.n_state, 1);
    BM_REQUIRE(bus(&f, g1) != NULL);
    BM_CHECK_EQ_U(bus(&f, g1)->role, BM_BUS_ROLE_GROUP);
    BM_CHECK_STR(bus(&f, g1)->name, "Group 1");
    BM_CHECK_EQ_U(model(&f)->n_buses, 3);
    BM_CHECK(model(&f)->revision > rev0);
    BM_CHECK_EQ_U(group_of(&f, t0), g1);
    BM_CHECK_EQ_U(group_of(&f, t1), g1);
    BM_CHECK_EQ_U(group_of(&f, t2), 0);

    /* One unknown id: nothing happens. */
    const uint32_t bad[] = { t2, 999 };
    BM_CHECK_EQ_I(bm_app_group_create(f.app, "x", bad, 2, NULL), BM_ERR_NOT_FOUND);
    BM_CHECK_EQ_I(bm_app_group_create(f.app, "x", NULL, 1, NULL), BM_ERR_INVALID);
    BM_CHECK_EQ_U(model(&f)->n_buses, 3);
    BM_CHECK_EQ_U(group_of(&f, t2), 0);

    /* A track is in one group: the second takes t1 from the first. */
    const uint32_t keys[] = { t1, t2 };
    BM_REQUIRE(bm_app_group_create(f.app, "Keys", keys, 2, &g2) == BM_OK);
    BM_CHECK(g2 > g1);
    BM_CHECK_STR(bus(&f, g2)->name, "Keys");
    BM_CHECK_EQ_U(group_of(&f, t1), g2);
    BM_CHECK_EQ_U(group_of(&f, t2), g2);
    BM_CHECK_EQ_U(group_of(&f, t0), g1);

    /* Assign: moves, repeats are harmless, 0 is the master. */
    poll(&f);
    f.n_state = 0;
    const uint32_t back[] = { t1, t1 };
    BM_CHECK_EQ_I(bm_app_group_assign(f.app, g1, back, 2), BM_OK);
    BM_CHECK_EQ_U(group_of(&f, t1), g1);
    BM_CHECK_EQ_I(bm_app_group_assign(f.app, g1, back, 1), BM_OK);   /* already there */
    poll(&f);
    BM_CHECK_EQ_I(f.n_state, 1);
    const uint32_t out[] = { t0 };
    BM_CHECK_EQ_I(bm_app_group_assign(f.app, 0, out, 1), BM_OK);
    BM_CHECK_EQ_U(group_of(&f, t0), 0);
    BM_CHECK_EQ_I(bm_app_group_assign(f.app, bus1, out, 1), BM_ERR_INVALID);
    BM_CHECK_EQ_I(bm_app_group_assign(f.app, 999, out, 1), BM_ERR_NOT_FOUND);
    BM_CHECK_EQ_I(bm_app_group_assign(f.app, t3, out, 1), BM_ERR_NOT_FOUND);   /* a track */
    const uint32_t half[] = { t3, 999 };
    BM_CHECK_EQ_I(bm_app_group_assign(f.app, g1, half, 2), BM_ERR_NOT_FOUND);
    BM_CHECK_EQ_U(group_of(&f, t3), 0);

    /* A group's parameters are a bus's; nothing sends to it. */
    BM_CHECK_EQ_I(bm_app_set_param(f.app, BM_STRIP_BUS, g1, BM_PARAM_GAIN, 0, -4.5f, BM_ORIGIN_UI, 0), BM_OK);
    BM_CHECK_EQ_I(bm_app_set_param(f.app, BM_STRIP_BUS, g1, BM_PARAM_SOLO, 0, 1.0f, BM_ORIGIN_UI, 0), BM_OK);
    BM_CHECK_NEAR(bus(&f, g1)->gain_db, -4.5, 0);
    BM_CHECK_EQ_I(bm_app_set_param(f.app, BM_STRIP_TRACK, t0, BM_PARAM_SEND, g1, 0.0f, BM_ORIGIN_UI, 0),
                  BM_ERR_INVALID);
    BM_CHECK_EQ_I(bm_app_set_param(f.app, BM_STRIP_TRACK, t0, BM_PARAM_SEND_PRE, g1, 1.0f, BM_ORIGIN_UI, 0),
                  BM_ERR_INVALID);
    BM_CHECK_EQ_I(bm_app_set_param(f.app, BM_STRIP_TRACK, t1, BM_PARAM_SEND, bus1, -6.0f, BM_ORIGIN_UI, 0),
                  BM_OK);                                          /* a member's sends stay */
    BM_CHECK_EQ_I(bm_app_lane_mute(f.app, BM_STRIP_TRACK, t0, BM_PARAM_SEND, g1, true), BM_ERR_INVALID);
    BM_CHECK_EQ_I(bm_app_lane_mute(f.app, BM_STRIP_BUS, g1, BM_PARAM_GAIN, 0, true), BM_OK);
    BM_CHECK_EQ_I(bm_app_midi_learn(f.app, BM_STRIP_TRACK, t0, BM_PARAM_SEND, g1), BM_ERR_INVALID);
    BM_CHECK_EQ_I(bm_app_bus_rename(f.app, g1, "Drums"), BM_OK);
    BM_CHECK_STR(bus(&f, g1)->name, "Drums");

    /* Ungroup: the group goes, its members and their sends stay. */
    BM_CHECK_EQ_I(bm_app_group_remove(f.app, bus1), BM_ERR_INVALID);
    BM_CHECK_EQ_I(bm_app_group_remove(f.app, 999), BM_ERR_NOT_FOUND);
    BM_CHECK_EQ_I(bm_app_group_remove(f.app, g1), BM_OK);
    BM_CHECK(bus(&f, g1) == NULL);
    BM_CHECK_EQ_U(model(&f)->n_tracks, 4);
    BM_CHECK_EQ_U(group_of(&f, t1), 0);
    BM_CHECK_NEAR(track(&f, t1)->sends[bus(&f, bus1)->slot].level_db, -6.0, 0);
    BM_CHECK_EQ_I(bm_app_group_remove(f.app, g1), BM_ERR_NOT_FOUND);
    /* bus.remove removes a group as well */
    BM_CHECK_EQ_I(bm_app_bus_remove(f.app, g2), BM_OK);
    BM_CHECK_EQ_U(group_of(&f, t2), 0);

    /* Ids are never used again; groups and buses share the slots. */
    uint32_t g3 = 0, id;
    BM_REQUIRE(bm_app_group_create(f.app, NULL, NULL, 0, &g3) == BM_OK);
    BM_CHECK(g3 > g2);
    int made = 0;
    while (bm_app_group_create(f.app, NULL, NULL, 0, &id) == BM_OK) made++;
    BM_CHECK_EQ_I(made, BM_MAX_BUSES - 3);
    BM_CHECK_EQ_I(bm_app_group_create(f.app, NULL, NULL, 0, &id), BM_ERR_FULL);
    BM_CHECK_EQ_I(bm_app_bus_add(f.app, NULL, &id), BM_ERR_FULL);
    gfix_close(&f);
}

BM_TEST(undo_and_redo_restore_groups)
{
    gfix f;
    BM_REQUIRE(gfix_open(&f, true, true));
    const uint32_t t0 = f.id[0], t1 = f.id[1], t2 = f.id[2];
    uint32_t g = 0;
    const uint32_t sel[] = { t0, t1 };
    BM_REQUIRE(bm_app_group_create(f.app, "Drums", sel, 2, &g) == BM_OK);
    const uint32_t more[] = { t2 };
    BM_REQUIRE(bm_app_group_assign(f.app, g, more, 1) == BM_OK);
    BM_REQUIRE(bm_app_group_remove(f.app, g) == BM_OK);
    BM_CHECK(bus(&f, g) == NULL);

    /* Undo the ungroup: the same group, the same id, all three members. */
    BM_REQUIRE(bm_app_session_step(f.app, false) == BM_OK);
    BM_REQUIRE(bus(&f, g) != NULL);
    BM_CHECK_EQ_U(bus(&f, g)->role, BM_BUS_ROLE_GROUP);
    BM_CHECK_STR(bus(&f, g)->name, "Drums");
    BM_CHECK_EQ_U(group_of(&f, t2), g);
    BM_REQUIRE(bm_app_session_step(f.app, false) == BM_OK);   /* the assign */
    BM_CHECK_EQ_U(group_of(&f, t2), 0);
    BM_CHECK_EQ_U(group_of(&f, t1), g);
    BM_REQUIRE(bm_app_session_step(f.app, false) == BM_OK);   /* the create */
    BM_CHECK(bus(&f, g) == NULL);
    BM_CHECK_EQ_U(group_of(&f, t0), 0);
    for (int i = 0; i < 3; i++) BM_REQUIRE(bm_app_session_step(f.app, true) == BM_OK);
    BM_CHECK(bus(&f, g) == NULL);
    BM_CHECK_EQ_U(group_of(&f, t2), 0);
    BM_REQUIRE(bm_app_session_step(f.app, false) == BM_OK);
    BM_CHECK_EQ_U(group_of(&f, t2), g);

    /* New ids after an undo are still new. */
    uint32_t h = 0;
    BM_REQUIRE(bm_app_group_create(f.app, NULL, NULL, 0, &h) == BM_OK);
    BM_CHECK(h > g);
    gfix_close(&f);
}

BM_TEST(groups_change_only_while_not_recording)
{
    gfix f;
    BM_REQUIRE(gfix_open(&f, true, true));
    uint32_t g = 0;
    const uint32_t sel[] = { f.id[0] };
    BM_REQUIRE(bm_app_group_create(f.app, NULL, sel, 1, &g) == BM_OK);
    BM_REQUIRE(bm_audio_dummy_step(f.audio, 4) == 4);
    BM_REQUIRE(bm_app_record(f.app) == BM_OK);
    BM_REQUIRE(bm_audio_dummy_step(f.audio, 4) == 4);
    const uint32_t two[] = { f.id[1] };
    BM_CHECK_EQ_I(bm_app_group_create(f.app, NULL, two, 1, NULL), BM_ERR_STATE);
    BM_CHECK_EQ_I(bm_app_group_assign(f.app, g, two, 1), BM_ERR_STATE);
    BM_CHECK_EQ_I(bm_app_group_remove(f.app, g), BM_ERR_STATE);
    /* its fader moves like any (and is recorded like a bus's) */
    BM_CHECK_EQ_I(bm_app_set_param(f.app, BM_STRIP_BUS, g, BM_PARAM_GAIN, 0, -2.0f, BM_ORIGIN_UI, 0), BM_OK);
    BM_REQUIRE(bm_app_stop(f.app) == BM_OK);
    for (int i = 0; i < 200; i++) {
        bm_transport_info ti;
        bm_audio_dummy_step(f.audio, 1);
        poll(&f);
        bm_app_get_transport(f.app, &ti);
        if (ti.state == BM_TRANSPORT_STOPPED && ti.recording_take == 0) break;
    }
    BM_CHECK_EQ_I(bm_app_group_assign(f.app, g, two, 1), BM_OK);
    gfix_close(&f);
}

/* ------------------------------------------------------------------------
 * What is heard
 * --------------------------------------------------------------------- */

static float input(uint32_t channel, bm_frames_t frame)
{
    return bm_dummy_sample(BM_DUMMY_SIG_SINE, AMP, RATE, channel, frame);
}

/* Steps `n` blocks; then compares the last block's left output with
 * want(frame) and returns the largest difference. */
static double step_and_compare(gfix *f, uint32_t n, float (*want)(bm_frames_t, const float *),
                               const float *g)
{
    for (uint32_t i = 0; i < n; i++) {
        bm_audio_dummy_step(f->audio, 1);
        poll(f);
    }
    f->blocks += n;
    uint32_t got_n = 0;
    const bm_sample_t *out = bm_audio_dummy_captured(f->audio, 0, &got_n);
    const bm_frames_t end = f->blocks * BLOCK;
    if (!out || got_n < end) return 1e9;
    double worst = 0.0;
    for (bm_frames_t p = end - BLOCK; p < end; p++) {
        const double d = fabs((double)out[p] - (double)want(p, g));
        if (d > worst) worst = d;
    }
    return worst;
}

/* Tracks 0 and 1 heard, 2 and 3 muted; g[0] the gain of track 0's way,
 * g[1] of track 1's. */
static float two_tracks(bm_frames_t p, const float *g)
{
    return input(0, p) * g[0] + input(1, p) * g[1];
}

BM_TEST(the_live_mix_goes_through_the_group)
{
    gfix f;
    BM_REQUIRE(gfix_open(&f, false, true));
    for (int i = 2; i < 4; i++)
        BM_REQUIRE(bm_app_set_param(f.app, BM_STRIP_TRACK, f.id[i], BM_PARAM_MUTE, 0, 1.0f, BM_ORIGIN_UI, 0) == BM_OK);
    const float g6 = bm_db_to_gain(-6.0f);
    float g[2] = { 1.0f, 1.0f };
    BM_CHECK(step_and_compare(&f, 12, two_tracks, g) < 1e-6);

    uint32_t grp = 0;
    const uint32_t sel[] = { f.id[0] };
    BM_REQUIRE(bm_app_group_create(f.app, NULL, sel, 1, &grp) == BM_OK);
    BM_REQUIRE(bm_app_set_param(f.app, BM_STRIP_BUS, grp, BM_PARAM_GAIN, 0, -6.0f, BM_ORIGIN_UI, 0) == BM_OK);
    g[0] = g6;
    BM_CHECK(step_and_compare(&f, 8, two_tracks, g) < 1e-6);   /* once, through the group */

    /* The group's meter. */
    bm_meter_snapshot *sn = malloc(sizeof *sn);
    BM_REQUIRE(sn != NULL);
    bool seen = false;
    const uint16_t slot = bus(&f, grp)->slot;
    for (int i = 0; i < 20; i++) {
        bm_audio_dummy_step(f.audio, 1);
        f.blocks++;
        while (bm_app_read_meters(f.app, sn)) seen |= sn->bus_out[slot][0] > 0.4f * g6;
    }
    BM_CHECK(seen);
    free(sn);

    /* Mute and solo of the group. */
    BM_REQUIRE(bm_app_set_param(f.app, BM_STRIP_BUS, grp, BM_PARAM_MUTE, 0, 1.0f, BM_ORIGIN_UI, 0) == BM_OK);
    g[0] = 0.0f;
    BM_CHECK(step_and_compare(&f, 8, two_tracks, g) < 1e-6);
    BM_REQUIRE(bm_app_set_param(f.app, BM_STRIP_BUS, grp, BM_PARAM_MUTE, 0, 0.0f, BM_ORIGIN_UI, 0) == BM_OK);
    BM_REQUIRE(bm_app_set_param(f.app, BM_STRIP_BUS, grp, BM_PARAM_SOLO, 0, 1.0f, BM_ORIGIN_UI, 0) == BM_OK);
    g[0] = g6;
    g[1] = 0.0f;
    BM_CHECK(step_and_compare(&f, 8, two_tracks, g) < 1e-6);   /* track 1 is not in it */

    /* Track 1 joins: soloed with it. */
    const uint32_t join[] = { f.id[1] };
    BM_REQUIRE(bm_app_group_assign(f.app, grp, join, 1) == BM_OK);
    g[1] = g6;
    BM_CHECK(step_and_compare(&f, 8, two_tracks, g) < 1e-6);

    /* Ungroup: both back on the master, at their own level, nothing lost
     * and nothing doubled. */
    BM_REQUIRE(bm_app_group_remove(f.app, grp) == BM_OK);
    g[0] = g[1] = 1.0f;
    BM_CHECK(step_and_compare(&f, 8, two_tracks, g) < 1e-6);
    gfix_close(&f);
}

/* The take of two tracks plays through the group of today. */
static void wait_for_reader(gfix *f)
{
    for (int i = 0; i < 50000; i++) {
        bm_status st;
        bm_app_get_status(f->app, &st);
        if (st.engine.transport_state != BM_TRANSPORT_PLAYING || !st.play.open) return;
        if (st.play.queued_frames >= BLOCK) return;
        bm_transport_info ti;
        bm_app_get_transport(f->app, &ti);
        if (st.play.read_pos >= ti.take_length) return;
        bm_sleep_ns(50 * 1000);
    }
}

static void advance(gfix *f, uint32_t blocks)
{
    for (uint32_t i = 0; i < blocks; i++) {
        wait_for_reader(f);
        bm_audio_dummy_step(f->audio, 1);
        f->blocks++;
        poll(f);
    }
}

BM_TEST(a_take_plays_through_todays_groups)
{
    gfix f;
    BM_REQUIRE(gfix_open(&f, true, true));
    char dir[BM_PATH_LEN];
    BM_REQUIRE(bm_path_join(dir, sizeof dir, f.session, "takes/0001"));
    const pbt_track tr[] = { { f.id[0], 1 }, { f.id[1], 1 }, { f.id[2], 1 }, { f.id[3], 1 } };
    const bm_frames_t len = 96000;
    BM_REQUIRE(pbt_make_take(dir, 1, tr, 4, len, RATE, 24, 1000));
    for (int i = 2; i < 4; i++)
        BM_REQUIRE(bm_app_set_param(f.app, BM_STRIP_TRACK, f.id[i], BM_PARAM_MUTE, 0, 1.0f, BM_ORIGIN_UI, 0) == BM_OK);
    uint32_t grp = 0;
    const uint32_t sel[] = { f.id[0] };
    BM_REQUIRE(bm_app_group_create(f.app, NULL, sel, 1, &grp) == BM_OK);
    BM_REQUIRE(bm_app_set_param(f.app, BM_STRIP_BUS, grp, BM_PARAM_GAIN, 0, -6.0f, BM_ORIGIN_UI, 0) == BM_OK);
    BM_REQUIRE(bm_app_take_select(f.app, 1) == BM_OK);
    advance(&f, 10);
    BM_REQUIRE(bm_app_play(f.app, 0) == BM_OK);

    /* Until it plays; then the engine frame of take frame 0. */
    int64_t off = -1;
    for (int i = 0; i < 4000 && off < 0; i++) {
        bm_status st;
        bm_app_get_status(f.app, &st);
        if (st.engine.transport_state == BM_TRANSPORT_PLAYING && st.engine.transport_frame > 0 &&
            st.engine.transport_frame < 64 * BLOCK)
            off = (int64_t)st.engine.frames - (int64_t)st.engine.transport_frame;
        else advance(&f, 1);
    }
    BM_REQUIRE(off >= 0);
    advance(&f, 40);
    bm_status st;
    bm_app_get_status(f.app, &st);
    const bm_frames_t upto = st.engine.transport_frame;
    uint32_t n = 0;
    const bm_sample_t *out = bm_audio_dummy_captured(f.audio, 0, &n);
    BM_REQUIRE(out != NULL);
    const float g6 = bm_db_to_gain(-6.0f);
    uint32_t bad = 0;
    for (bm_frames_t p = FADE; p < upto; p++) {
        const float want = pbt_sample(1, f.id[1], 0, p) + pbt_sample(1, f.id[0], 0, p) * g6;
        if (off + (int64_t)p >= (int64_t)n || fabsf(out[off + (int64_t)p] - want) > 1e-6f) bad++;
    }
    BM_CHECK(upto > FADE + 20 * BLOCK);
    BM_CHECK_EQ_U(bad, 0);
    BM_CHECK_EQ_I(bm_app_stop(f.app), BM_OK);
    advance(&f, 10);
    gfix_close(&f);
}

BM_TEST_MAIN("app_groups",
             BM_CASE(groups_are_created_changed_and_removed),
             BM_CASE(undo_and_redo_restore_groups),
             BM_CASE(groups_change_only_while_not_recording),
             BM_CASE(the_live_mix_goes_through_the_group),
             BM_CASE(a_take_plays_through_todays_groups))
