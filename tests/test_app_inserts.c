/*
 * The insert effects through the controller (bm_app_insert_*, section 12
 * of ARCHITECTURE.md): the calls and their checks, the model, and the life
 * of every processor while the engine starts, runs, is changed, stops and
 * starts again; strips that are removed or change their channel count;
 * effects that cannot be made; undo and redo; many threads at once.
 *
 * The processors are the build's real effects (bm_fx.h), wrapped by
 * test_insert_util.h so that each one is counted and every call is checked
 * against bm_insert.h's rules (prepared first, on its own channel count,
 * blocks no longer than it was prepared for, destroyed once).
 */
#include "bm_test.h"
#include "bm_test_util.h"
#include "test_insert_util.h"

#include "breadmix/bm_app.h"
#include "breadmix/bm_audio_dummy.h"
#include "breadmix/bm_platform.h"
#include "breadmix/bm_util.h"

#include <stdlib.h>

typedef struct fixture {
    bm_audio_backend *audio;
    bm_app           *app;
    bm_model         *model;
    ti_counts         c;
    uint32_t          track[4];
    uint32_t          bus;
    char              dir[BM_PATH_LEN];
} fixture;

static bool fixture_open(fixture *f, bm_dummy_pace pace)
{
    memset(f, 0, sizeof *f);
    ti_counts_init(&f->c);
    bm_dummy_options opt = { 0 };
    opt.pace = pace;
    opt.signal = BM_DUMMY_SIG_SINE;
    f->audio = bm_audio_dummy_create(&opt);
    bm_app_config cfg = { f->audio, NULL, "/nonexistent/breadmix-sessions", NULL };
    f->app = f->audio ? bm_app_create(&cfg) : NULL;
    f->model = malloc(sizeof *f->model);
    if (!f->app || !f->model) return false;
    bm_app_get_model(f->app, f->model);
    f->model->settings.n_devices = 1;
    bm_strlcpy(f->model->settings.devices[0].id, "dummy:0", sizeof f->model->settings.devices[0].id);
    bm_strlcpy(f->model->settings.clock_master, "dummy:0", sizeof f->model->settings.clock_master);
    if (bm_app_set_settings(f->app, &f->model->settings) != BM_OK) return false;
    bm_app_set_fx_factory(f->app, ti_create, &f->c);
    return true;
}

static void fixture_close(fixture *f)
{
    bm_app_destroy(f->app);
    if (f->audio) f->audio->vt->destroy(f->audio);
    free(f->model);
    if (f->dir[0]) bm_test_rmtree(f->dir);
}

/* Track 0 and 2 mono, 1 and 3 stereo, all on inputs of dummy:0. */
static bool add_tracks(fixture *f)
{
    for (int i = 0; i < 4; i++) {
        bm_input_ref in = { "dummy:0", (uint16_t)(2 * i) };
        if (bm_app_track_add(f->app, NULL, (uint8_t)(1 + (i & 1)), &in, &f->track[i]) != BM_OK)
            return false;
    }
    bm_app_get_model(f->app, f->model);
    f->bus = f->model->buses[0].id;
    return true;
}

static int count_events(fixture *f, bm_app_event_type type)
{
    bm_app_event ev[64];
    int n, count = 0;
    while ((n = bm_app_poll(f->app, ev, 64)) > 0)
        for (int i = 0; i < n; i++) count += ev[i].type == type;
    return count;
}

/* Blocks run, then what the audio thread gave back is collected. */
static void run(fixture *f, uint32_t blocks)
{
    BM_CHECK_EQ_I(bm_audio_dummy_step(f->audio, blocks), (int)blocks);
    count_events(f, BM_APP_EVT_NOTICE);
}

static const bm_fx_slot_model *slot_of(fixture *f, bm_strip_kind kind, uint32_t index,
                                       uint32_t ins)
{
    bm_app_get_model(f->app, f->model);
    static const bm_fx_slot_model empty;
    const bm_fx_slot_model *s = bm_model_insert_at(f->model, kind, index, ins);
    return s ? s : &empty;
}

/* A value of parameter i of d other than its default. */
static float other_value(const bm_fx_desc *d, uint32_t i)
{
    return d->params[i].def != d->params[i].min ? d->params[i].min : d->params[i].max;
}

static const char *type_of(unsigned i)
{
    const bm_fx_desc *d = ti_type(i);
    return d ? d->type : "";
}

BM_TEST(insert_calls_check_their_arguments)
{
    fixture f;
    BM_REQUIRE(fixture_open(&f, BM_DUMMY_PACE_MANUAL));
    BM_REQUIRE(add_tracks(&f));
    const bm_fx_desc *d = ti_type(0);
    BM_REQUIRE(d != NULL && d->n_params > 0);
    const uint32_t rev = f.model->revision;
    count_events(&f, BM_APP_EVT_STATE);

    BM_CHECK_EQ_I(bm_app_insert_set(f.app, BM_STRIP_TRACK, 999, 0, d->type), BM_ERR_NOT_FOUND);
    BM_CHECK_EQ_I(bm_app_insert_set(f.app, BM_STRIP_BUS, 999, 0, d->type), BM_ERR_NOT_FOUND);
    BM_CHECK_EQ_I(bm_app_insert_set(f.app, BM_STRIP_TRACK, f.track[0], BM_MAX_INSERTS, d->type),
                  BM_ERR_INVALID);
    BM_CHECK_EQ_I(bm_app_insert_set(f.app, (bm_strip_kind)7, 0, 0, d->type), BM_ERR_INVALID);
    BM_CHECK_EQ_I(bm_app_insert_set(f.app, BM_STRIP_TRACK, f.track[0], 0, "no-such-effect"),
                  BM_ERR_INVALID);
    char longname[BM_ID_LEN + 8];
    memset(longname, 'x', sizeof longname - 1);
    longname[sizeof longname - 1] = '\0';
    BM_CHECK_EQ_I(bm_app_insert_set(f.app, BM_STRIP_TRACK, f.track[0], 0, longname),
                  BM_ERR_INVALID);
    BM_CHECK_EQ_I(bm_app_insert_bypass(f.app, BM_STRIP_TRACK, f.track[0], 0, true), BM_ERR_INVALID);
    BM_CHECK_EQ_I(bm_app_insert_param(f.app, BM_STRIP_TRACK, f.track[0], 0, 0, 1.0f),
                  BM_ERR_INVALID);
    BM_CHECK_EQ_I(bm_app_insert_set(f.app, BM_STRIP_TRACK, f.track[0], 0, ""), BM_OK);  /* empty: so be it */
    BM_CHECK_EQ_I(bm_app_insert_set(f.app, BM_STRIP_TRACK, f.track[0], 0, NULL), BM_OK);

    /* A new effect: its defaults, not bypassed. */
    BM_CHECK_EQ_I(bm_app_insert_set(f.app, BM_STRIP_TRACK, f.track[1], 2, d->type), BM_OK);
    const bm_fx_slot_model *s = slot_of(&f, BM_STRIP_TRACK, 1, 2);
    BM_CHECK_STR(s->type, d->type);
    BM_CHECK(!s->bypass);
    for (unsigned i = 0; i < d->n_params; i++)
        BM_CHECK(s->params[i] == bm_model_insert_clamp(d, i, d->params[i].def));
    for (unsigned i = d->n_params; i < BM_FX_MAX_PARAMS; i++) BM_CHECK(s->params[i] == 0.0f);

    /* Parameters: their own range, NaN is the default, whole numbers for
     * switches and choices; one the effect does not have is refused. */
    const uint32_t last = d->n_params - 1;
    BM_CHECK_EQ_I(bm_app_insert_param(f.app, BM_STRIP_TRACK, f.track[1], 2, d->n_params, 0.0f),
                  BM_ERR_INVALID);
    BM_CHECK_EQ_I(bm_app_insert_param(f.app, BM_STRIP_TRACK, f.track[1], 2, last, 1e30f), BM_OK);
    BM_CHECK(slot_of(&f, BM_STRIP_TRACK, 1, 2)->params[last] == d->params[last].max);
    BM_CHECK_EQ_I(bm_app_insert_param(f.app, BM_STRIP_TRACK, f.track[1], 2, last, -1e30f), BM_OK);
    BM_CHECK(slot_of(&f, BM_STRIP_TRACK, 1, 2)->params[last] == d->params[last].min);
    BM_CHECK_EQ_I(bm_app_insert_param(f.app, BM_STRIP_TRACK, f.track[1], 2, last, nanf("")), BM_OK);
    BM_CHECK(slot_of(&f, BM_STRIP_TRACK, 1, 2)->params[last] ==
             bm_model_insert_clamp(d, last, d->params[last].def));
    for (unsigned t = 0; t < bm_fx_count(); t++) {
        const bm_fx_desc *e = bm_fx_at(t);
        for (unsigned i = 0; i < e->n_params; i++) {
            if (strcmp(e->params[i].kind, "bool") != 0 && strcmp(e->params[i].kind, "enum") != 0)
                continue;
            const float v = bm_model_insert_clamp(e, i, e->params[i].min + 0.6f);
            BM_CHECK(v == roundf(v));
        }
    }

    /* The same effect again changes nothing; another one starts afresh. */
    BM_CHECK_EQ_I(bm_app_insert_param(f.app, BM_STRIP_TRACK, f.track[1], 2, last,
                                      d->params[last].max), BM_OK);
    BM_CHECK_EQ_I(bm_app_insert_bypass(f.app, BM_STRIP_TRACK, f.track[1], 2, true), BM_OK);
    BM_CHECK_EQ_I(bm_app_insert_set(f.app, BM_STRIP_TRACK, f.track[1], 2, d->type), BM_OK);
    s = slot_of(&f, BM_STRIP_TRACK, 1, 2);
    BM_CHECK(s->bypass);
    BM_CHECK(s->params[last] == d->params[last].max);
    const bm_fx_desc *d2 = ti_type(1);
    BM_CHECK_EQ_I(bm_app_insert_set(f.app, BM_STRIP_TRACK, f.track[1], 2, d2->type), BM_OK);
    s = slot_of(&f, BM_STRIP_TRACK, 1, 2);
    BM_CHECK_STR(s->type, d2->type);
    BM_CHECK(!s->bypass);

    /* Buses and the master (whose id does not matter). */
    BM_CHECK_EQ_I(bm_app_insert_set(f.app, BM_STRIP_BUS, f.bus, 3, d->type), BM_OK);
    BM_CHECK_EQ_I(bm_app_insert_set(f.app, BM_STRIP_MASTER, 12345, 0, d->type), BM_OK);
    BM_CHECK_STR(slot_of(&f, BM_STRIP_BUS, 0, 3)->type, d->type);
    BM_CHECK_STR(slot_of(&f, BM_STRIP_MASTER, 0, 0)->type, d->type);

    /* Emptied: all zero again. */
    BM_CHECK_EQ_I(bm_app_insert_set(f.app, BM_STRIP_TRACK, f.track[1], 2, ""), BM_OK);
    bm_fx_slot_model zero;
    memset(&zero, 0, sizeof zero);
    BM_CHECK(memcmp(slot_of(&f, BM_STRIP_TRACK, 1, 2), &zero, sizeof zero) == 0);

    /* Not running: only the model.  No revision, no event: the caller tells. */
    BM_CHECK_EQ_U(atomic_load(&f.c.created), 0);
    bm_app_get_model(f.app, f.model);
    BM_CHECK_EQ_U(f.model->revision, rev);
    BM_CHECK_EQ_I(count_events(&f, BM_APP_EVT_STATE), 0);
    fixture_close(&f);
}

BM_TEST(processors_live_and_die_with_the_engine)
{
    fixture f;
    BM_REQUIRE(fixture_open(&f, BM_DUMMY_PACE_MANUAL));
    BM_REQUIRE(add_tracks(&f));
    const char *a = type_of(0), *b = type_of(1);
    BM_CHECK_EQ_I(bm_app_insert_set(f.app, BM_STRIP_TRACK, f.track[0], 0, a), BM_OK);
    BM_CHECK_EQ_I(bm_app_insert_set(f.app, BM_STRIP_TRACK, f.track[1], 2, b), BM_OK);
    BM_CHECK_EQ_I(bm_app_insert_bypass(f.app, BM_STRIP_TRACK, f.track[1], 2, true), BM_OK);
    BM_CHECK_EQ_I(bm_app_insert_set(f.app, BM_STRIP_BUS, f.bus, 1, a), BM_OK);
    BM_CHECK_EQ_I(bm_app_insert_set(f.app, BM_STRIP_MASTER, 0, 3, b), BM_OK);
    BM_CHECK_EQ_U(atomic_load(&f.c.created), 0);

    /* Start: one each, bypassed ones too (so that bypass is instant). */
    BM_CHECK_EQ_I(bm_app_engine_start(f.app), BM_OK);
    BM_CHECK_EQ_U(atomic_load(&f.c.created), 4);
    BM_CHECK_EQ_U(atomic_load(&f.c.prepared), 4);
    BM_CHECK_EQ_U(ti_alive(&f.c), 4);
    run(&f, 8);
    BM_CHECK(atomic_load(&f.c.process_calls) >= 8 * 3);
    BM_CHECK_EQ_U(atomic_load(&f.c.channels_seen), (1u << 1) | (1u << 2));
    BM_CHECK(atomic_load(&f.c.max_frames) <= 256);

    /* A parameter goes to the running processor, between blocks. */
    const unsigned params = atomic_load(&f.c.params);
    BM_CHECK_EQ_I(bm_app_insert_param(f.app, BM_STRIP_MASTER, 0, 3, 0,
                                      other_value(ti_type(1), 0)), BM_OK);
    BM_CHECK_EQ_U(atomic_load(&f.c.params), params);
    run(&f, 1);
    BM_CHECK_EQ_U(atomic_load(&f.c.params), params + 1);
    /* The same value again: nothing is sent. */
    BM_CHECK_EQ_I(bm_app_insert_param(f.app, BM_STRIP_MASTER, 0, 3, 0,
                                      other_value(ti_type(1), 0)), BM_OK);
    run(&f, 1);
    BM_CHECK_EQ_U(atomic_load(&f.c.params), params + 1);

    /* Another effect: the old one comes back after a block and goes. */
    BM_CHECK_EQ_I(bm_app_insert_set(f.app, BM_STRIP_TRACK, f.track[0], 0, b), BM_OK);
    BM_CHECK_EQ_U(atomic_load(&f.c.created), 5);
    BM_CHECK_EQ_U(atomic_load(&f.c.destroyed), 0);
    run(&f, 1);
    BM_CHECK_EQ_U(atomic_load(&f.c.destroyed), 1);
    BM_CHECK_EQ_I(bm_app_insert_set(f.app, BM_STRIP_BUS, f.bus, 1, ""), BM_OK);
    run(&f, 1);
    BM_CHECK_EQ_U(ti_alive(&f.c), 3);

    /* Bypass is a message, not a new processor. */
    BM_CHECK_EQ_I(bm_app_insert_bypass(f.app, BM_STRIP_TRACK, f.track[1], 2, false), BM_OK);
    const unsigned resets = atomic_load(&f.c.resets);
    run(&f, 1);
    BM_CHECK_EQ_U(atomic_load(&f.c.resets), resets + 1);
    BM_CHECK_EQ_U(atomic_load(&f.c.created), 5);

    /* Stop: everything the realtime side had is destroyed. */
    BM_CHECK_EQ_I(bm_app_engine_stop(f.app), BM_OK);
    BM_CHECK_EQ_U(ti_alive(&f.c), 0);
    /* Changes while stopped reach the next start. */
    BM_CHECK_EQ_I(bm_app_insert_set(f.app, BM_STRIP_TRACK, f.track[3], 1, a), BM_OK);
    BM_CHECK_EQ_U(atomic_load(&f.c.created), 5);
    BM_CHECK_EQ_I(bm_app_engine_start(f.app), BM_OK);
    BM_CHECK_EQ_U(ti_alive(&f.c), 4);
    run(&f, 2);

    /* A restart for new settings makes them again for the new stream. */
    bm_app_get_model(f.app, f.model);
    bm_settings st = f.model->settings;
    st.block_frames = 128;
    BM_CHECK_EQ_I(bm_app_set_settings(f.app, &st), BM_OK);
    BM_CHECK_EQ_U(ti_alive(&f.c), 4);
    run(&f, 2);
    BM_CHECK_EQ_U(atomic_load(&f.c.bad), 0);
    fixture_close(&f);                     /* destroy stops the engine */
    BM_CHECK_EQ_U(ti_alive(&f.c), 0);
    BM_CHECK_EQ_U(atomic_load(&f.c.bad), 0);
}

BM_TEST(strips_take_their_effects_along)
{
    fixture f;
    BM_REQUIRE(fixture_open(&f, BM_DUMMY_PACE_MANUAL));
    BM_REQUIRE(add_tracks(&f));
    BM_CHECK_EQ_I(bm_app_engine_start(f.app), BM_OK);
    run(&f, 1);
    const char *a = type_of(0), *b = type_of(1);
    for (uint32_t i = 0; i < 6; i++) {
        BM_CHECK_EQ_I(bm_app_insert_set(f.app, BM_STRIP_TRACK, f.track[0], i, i & 1 ? a : b), BM_OK);
        BM_CHECK_EQ_I(bm_app_insert_set(f.app, BM_STRIP_BUS, f.bus, i, a), BM_OK);
    }
    BM_CHECK_EQ_I(bm_app_insert_set(f.app, BM_STRIP_TRACK, f.track[2], 1, a), BM_OK);
    run(&f, 2);
    BM_CHECK_EQ_U(ti_alive(&f.c), 13);

    /* Mono -> stereo: made again for two channels; the mono ones go. */
    BM_CHECK_EQ_I(bm_app_track_configure(f.app, f.track[0], NULL, 2, NULL), BM_OK);
    BM_CHECK_EQ_U(atomic_load(&f.c.created), 19);
    run(&f, 3);
    BM_CHECK_EQ_U(ti_alive(&f.c), 13);
    BM_CHECK(atomic_load(&f.c.channels_seen) & (1u << 2));
    /* A new name, or the same count again, keeps them. */
    BM_CHECK_EQ_I(bm_app_track_configure(f.app, f.track[0], "Renamed", 2, NULL), BM_OK);
    BM_CHECK_EQ_U(atomic_load(&f.c.created), 19);
    BM_CHECK_STR(slot_of(&f, BM_STRIP_TRACK, 0, 0)->type, b);

    /* Removed strips give theirs back. */
    BM_CHECK_EQ_I(bm_app_track_remove(f.app, f.track[0]), BM_OK);
    run(&f, 1);
    BM_CHECK_EQ_U(ti_alive(&f.c), 7);
    BM_CHECK_EQ_I(bm_app_bus_remove(f.app, f.bus), BM_OK);
    run(&f, 1);
    BM_CHECK_EQ_U(ti_alive(&f.c), 1);

    /* A new strip in the freed slot starts empty and gets its own. */
    uint32_t id = 0;
    bm_input_ref in = { "dummy:0", 0 };
    BM_CHECK_EQ_I(bm_app_track_add(f.app, "New", 1, &in, &id), BM_OK);
    BM_CHECK_EQ_I(bm_app_insert_set(f.app, BM_STRIP_TRACK, id, 0, a), BM_OK);
    run(&f, 2);
    BM_CHECK_EQ_U(ti_alive(&f.c), 2);
    BM_CHECK_EQ_U(atomic_load(&f.c.bad), 0);
    BM_CHECK_EQ_I(bm_app_engine_stop(f.app), BM_OK);
    BM_CHECK_EQ_U(ti_alive(&f.c), 0);
    fixture_close(&f);
}

BM_TEST(what_an_insert_does_is_heard)
{
    fixture f;
    BM_REQUIRE(fixture_open(&f, BM_DUMMY_PACE_MANUAL));
    BM_REQUIRE(add_tracks(&f));
    atomic_store(&f.c.mode, TI_ZERO);
    BM_CHECK_EQ_I(bm_app_insert_set(f.app, BM_STRIP_MASTER, 0, 2, type_of(0)), BM_OK);
    BM_CHECK_EQ_I(bm_app_engine_start(f.app), BM_OK);
    run(&f, 40);
    BM_CHECK(bm_audio_dummy_output_peak(f.audio, 0) == 0.0f);
    BM_CHECK(bm_audio_dummy_output_peak(f.audio, 1) == 0.0f);
    BM_CHECK_EQ_I(bm_app_insert_bypass(f.app, BM_STRIP_MASTER, 0, 2, true), BM_OK);
    run(&f, 40);
    BM_CHECK(bm_audio_dummy_output_peak(f.audio, 0) > 0.01f);
    BM_CHECK(bm_audio_dummy_output_peak(f.audio, 1) > 0.01f);

    /* On a track: before its fader, so the take is not changed (the
     * recorder taps before), and the master still hears the others. */
    BM_CHECK_EQ_I(bm_app_engine_stop(f.app), BM_OK);
    BM_CHECK_EQ_I(bm_app_insert_set(f.app, BM_STRIP_MASTER, 0, 2, ""), BM_OK);
    for (int i = 0; i < 4; i++)
        BM_CHECK_EQ_I(bm_app_insert_set(f.app, BM_STRIP_TRACK, f.track[i], 3, type_of(0)), BM_OK);
    BM_CHECK_EQ_I(bm_app_engine_start(f.app), BM_OK);
    run(&f, 40);
    BM_CHECK(bm_audio_dummy_output_peak(f.audio, 0) == 0.0f);
    bm_meter_snapshot snap;
    bool in_heard = false;
    while (bm_app_read_meters(f.app, &snap))
        if (snap.track_in[0][0] > 0.01f) in_heard = true;   /* the input meter is before */
    BM_CHECK(in_heard);
    BM_CHECK_EQ_U(atomic_load(&f.c.bad), 0);
    fixture_close(&f);
}

BM_TEST(fx_rack_live_edits_survive_session_reopen)
{
    fixture f;
    BM_REQUIRE(fixture_open(&f, BM_DUMMY_PACE_MANUAL));
    bm_app_set_fx_factory(f.app, NULL, NULL);
    BM_REQUIRE(bm_test_tmpdir(f.dir, sizeof f.dir, "rack-live"));
    char dir[BM_PATH_LEN];
    BM_REQUIRE(bm_path_join(dir, sizeof dir, f.dir, "session"));
    BM_REQUIRE(add_tracks(&f));
    BM_REQUIRE(bm_app_session_new(f.app, dir, 0, 0) == BM_OK);
    BM_REQUIRE(bm_app_engine_start(f.app) == BM_OK);
    BM_REQUIRE(bm_app_insert_set(f.app, BM_STRIP_TRACK, f.track[1], 7, "resonator") == BM_OK);
    BM_REQUIRE(bm_app_insert_set(f.app, BM_STRIP_MASTER, 0, 6, "delayverb") == BM_OK);
    run(&f, 1);
    BM_CHECK(bm_audio_dummy_output_peak(f.audio, 0) == 0.0f); /* no dry tap */
    BM_REQUIRE(bm_app_insert_param(f.app, BM_STRIP_TRACK, f.track[1], 7, 0, 13.5f) == BM_OK);
    BM_REQUIRE(bm_app_insert_param(f.app, BM_STRIP_TRACK, f.track[1], 7, 1, 73.0f) == BM_OK);
    BM_REQUIRE(bm_app_insert_param(f.app, BM_STRIP_MASTER, 0, 6, 2, 6.25f) == BM_OK);
    BM_REQUIRE(bm_app_insert_param(f.app, BM_STRIP_MASTER, 0, 6, 3, 64.0f) == BM_OK);
    run(&f, 180);
    BM_CHECK(bm_audio_dummy_output_peak(f.audio, 0) > 0.01f);
    BM_REQUIRE(bm_app_session_save(f.app) == BM_OK);
    BM_REQUIRE(bm_app_engine_stop(f.app) == BM_OK);
    BM_REQUIRE(bm_app_session_close(f.app) == BM_OK);
    BM_REQUIRE(bm_app_session_open(f.app, dir) == BM_OK);
    const bm_fx_slot_model *r = slot_of(&f, BM_STRIP_TRACK, 1, 7);
    BM_CHECK_STR(r->type, "resonator");
    BM_CHECK(r->params[0] == 13.5f && r->params[1] == 73.0f);
    const bm_fx_slot_model *d = slot_of(&f, BM_STRIP_MASTER, 0, 6);
    BM_CHECK_STR(d->type, "delayverb");
    BM_CHECK(d->params[0] == 0.0f && d->params[1] == 0.0f && d->params[2] == 6.25f && d->params[3] == 64.0f);
    BM_REQUIRE(bm_app_engine_running(f.app));
    run(&f, 180);
    BM_CHECK(bm_audio_dummy_output_peak(f.audio, 0) > 0.01f);
    fixture_close(&f);
}

BM_TEST(an_effect_that_cannot_be_made)
{
    fixture f;
    BM_REQUIRE(fixture_open(&f, BM_DUMMY_PACE_MANUAL));
    BM_REQUIRE(add_tracks(&f));
    const char *a = type_of(0);
    BM_CHECK_EQ_I(bm_app_insert_set(f.app, BM_STRIP_TRACK, f.track[0], 0, a), BM_OK);
    BM_CHECK_EQ_I(bm_app_insert_set(f.app, BM_STRIP_BUS, f.bus, 1, a), BM_OK);
    count_events(&f, BM_APP_EVT_NOTICE);

    /* At the start: the engine runs, the user is told, the model keeps it,
     * its slot is empty on the realtime side. */
    atomic_store(&f.c.fail_prepare, 1);
    BM_CHECK_EQ_I(bm_app_engine_start(f.app), BM_OK);
    BM_CHECK_EQ_I(count_events(&f, BM_APP_EVT_NOTICE), 1);
    BM_CHECK_EQ_U(ti_alive(&f.c), 1);
    BM_CHECK_EQ_U(atomic_load(&f.c.created), 2);
    BM_CHECK_STR(slot_of(&f, BM_STRIP_TRACK, 0, 0)->type, a);
    BM_CHECK_STR(slot_of(&f, BM_STRIP_BUS, 0, 1)->type, a);
    run(&f, 2);
    /* Its values and bypass can still be set (the model only). */
    BM_CHECK_EQ_I(bm_app_insert_param(f.app, BM_STRIP_TRACK, f.track[0], 0, 0,
                                      other_value(ti_type(0), 0)), BM_OK);
    BM_CHECK_EQ_I(bm_app_insert_bypass(f.app, BM_STRIP_TRACK, f.track[0], 0, true), BM_OK);
    run(&f, 1);

    /* While running, a call that cannot make its effect fails and changes
     * nothing. */
    atomic_store(&f.c.fail_prepare, 1);
    BM_CHECK_EQ_I(bm_app_insert_set(f.app, BM_STRIP_TRACK, f.track[2], 0, a), BM_ERR_NOMEM);
    BM_CHECK_EQ_U(slot_of(&f, BM_STRIP_TRACK, 2, 0)->type[0], '\0');
    atomic_store(&f.c.fail_create, 1);
    BM_CHECK_EQ_I(bm_app_insert_set(f.app, BM_STRIP_BUS, f.bus, 1, type_of(1)), BM_ERR_NOMEM);
    BM_CHECK_STR(slot_of(&f, BM_STRIP_BUS, 0, 1)->type, a);
    run(&f, 1);
    BM_CHECK_EQ_U(ti_alive(&f.c), 1);

    /* Emptied and set again, it runs. */
    BM_CHECK_EQ_I(bm_app_insert_set(f.app, BM_STRIP_TRACK, f.track[0], 0, ""), BM_OK);
    BM_CHECK_EQ_I(bm_app_insert_set(f.app, BM_STRIP_TRACK, f.track[0], 0, a), BM_OK);
    run(&f, 1);
    BM_CHECK_EQ_U(ti_alive(&f.c), 2);
    /* The next start tries again for everything in the model. */
    BM_CHECK_EQ_I(bm_app_engine_stop(f.app), BM_OK);
    BM_CHECK_EQ_U(ti_alive(&f.c), 0);
    BM_CHECK_EQ_I(bm_app_engine_start(f.app), BM_OK);
    BM_CHECK_EQ_U(ti_alive(&f.c), 2);
    BM_CHECK_EQ_I(count_events(&f, BM_APP_EVT_NOTICE), 0);
    BM_CHECK_EQ_U(atomic_load(&f.c.bad), 0);
    fixture_close(&f);
    BM_CHECK_EQ_U(ti_alive(&f.c), 0);
}

BM_TEST(undo_and_redo_bring_effects_back)
{
    fixture f;
    BM_REQUIRE(fixture_open(&f, BM_DUMMY_PACE_MANUAL));
    BM_REQUIRE(bm_test_tmpdir(f.dir, sizeof f.dir, "app-inserts"));
    char sdir[BM_PATH_LEN];
    BM_REQUIRE(bm_path_join(sdir, sizeof sdir, f.dir, "session"));
    BM_REQUIRE(add_tracks(&f));
    BM_REQUIRE(bm_app_session_new(f.app, sdir, 0, 0) == BM_OK);
    BM_CHECK_EQ_I(bm_app_engine_start(f.app), BM_OK);
    run(&f, 1);
    const bm_fx_desc *d = ti_type(0);
    bool undo, redo;

    BM_CHECK_EQ_I(bm_app_insert_set(f.app, BM_STRIP_TRACK, f.track[1], 7, d->type), BM_OK);
    bm_app_session_history(f.app, &undo, &redo);
    BM_CHECK(undo && !redo);
    run(&f, 1);
    BM_CHECK_EQ_U(ti_alive(&f.c), 1);

    /* A knob turned in one go is one step: a continuous one that is not
     * at its maximum. */
    uint32_t k = 0;
    while (k < d->n_params && (strcmp(d->params[k].kind, "bool") == 0 ||
                               strcmp(d->params[k].kind, "enum") == 0 ||
                               d->params[k].def >= d->params[k].max))
        k++;
    BM_REQUIRE(k < d->n_params);
    const float def = slot_of(&f, BM_STRIP_TRACK, 1, 7)->params[k];
    const float lo = d->params[k].min, hi = d->params[k].max;
    for (int i = 1; i <= 10; i++)
        BM_CHECK_EQ_I(bm_app_insert_param(f.app, BM_STRIP_TRACK, f.track[1], 7, k,
                                          lo + (hi - lo) * (float)i / 10.0f), BM_OK);
    BM_CHECK(slot_of(&f, BM_STRIP_TRACK, 1, 7)->params[k] == hi);
    BM_CHECK_EQ_I(bm_app_session_step(f.app, false), BM_OK);
    BM_CHECK(slot_of(&f, BM_STRIP_TRACK, 1, 7)->params[k] == def);
    BM_CHECK_EQ_I(bm_app_session_step(f.app, true), BM_OK);
    BM_CHECK(slot_of(&f, BM_STRIP_TRACK, 1, 7)->params[k] == hi);
    BM_CHECK_EQ_I(bm_app_insert_bypass(f.app, BM_STRIP_TRACK, f.track[1], 7, true), BM_OK);
    run(&f, 1);

    /* Back to before the effect: the processor goes. */
    BM_CHECK_EQ_I(bm_app_session_step(f.app, false), BM_OK);      /* bypass */
    BM_CHECK(!slot_of(&f, BM_STRIP_TRACK, 1, 7)->bypass);
    BM_CHECK_EQ_I(bm_app_session_step(f.app, false), BM_OK);      /* the knob */
    BM_CHECK_EQ_I(bm_app_session_step(f.app, false), BM_OK);      /* the effect */
    BM_CHECK_EQ_U(slot_of(&f, BM_STRIP_TRACK, 1, 7)->type[0], '\0');
    run(&f, 1);
    BM_CHECK_EQ_U(ti_alive(&f.c), 0);
    /* And forward again: a new one with the values it had. */
    BM_CHECK_EQ_I(bm_app_session_step(f.app, true), BM_OK);
    BM_CHECK_EQ_I(bm_app_session_step(f.app, true), BM_OK);
    BM_CHECK_EQ_I(bm_app_session_step(f.app, true), BM_OK);
    const bm_fx_slot_model *s = slot_of(&f, BM_STRIP_TRACK, 1, 7);
    BM_CHECK_STR(s->type, d->type);
    BM_CHECK(s->params[k] == hi);
    BM_CHECK(s->bypass);
    run(&f, 1);
    BM_CHECK_EQ_U(ti_alive(&f.c), 1);

    /* Undoing a track's removal brings its effects back as well. */
    BM_CHECK_EQ_I(bm_app_track_remove(f.app, f.track[1]), BM_OK);
    run(&f, 1);
    BM_CHECK_EQ_U(ti_alive(&f.c), 0);
    BM_CHECK_EQ_I(bm_app_session_step(f.app, false), BM_OK);
    run(&f, 1);
    BM_CHECK_EQ_U(ti_alive(&f.c), 1);
    BM_CHECK_STR(slot_of(&f, BM_STRIP_TRACK, 1, 7)->type, d->type);  /* back at its place */

    BM_CHECK_EQ_U(atomic_load(&f.c.bad), 0);
    BM_CHECK_EQ_I(bm_app_engine_stop(f.app), BM_OK);
    BM_CHECK_EQ_U(ti_alive(&f.c), 0);
    fixture_close(&f);
}

/* ---- many threads: the realtime pace, changes from everywhere ------------ */

typedef struct worker {
    fixture *f;
    unsigned seed;
    int      errors;
} worker;

static void worker_main(void *arg)
{
    worker *w = arg;
    unsigned s = w->seed;
    const unsigned n = bm_fx_count();
    for (int i = 0; i < 300; i++) {
        s = s * 1103515245u + 12345u;
        const uint32_t ins = (s >> 8) % BM_MAX_INSERTS;
        const bm_strip_kind kind = (s >> 12) % 3 == 0 ? BM_STRIP_MASTER
                                 : (s >> 12) % 3 == 1 ? BM_STRIP_BUS : BM_STRIP_TRACK;
        const uint32_t id = kind == BM_STRIP_BUS ? w->f->bus : w->f->track[(s >> 16) % 4];
        int rc;
        switch ((s >> 20) % 4) {
        case 0:
            rc = bm_app_insert_set(w->f->app, kind, id, ins, (s >> 24) % 5 ? bm_fx_at((s >> 24) % n)->type : "");
            break;
        case 1:
            rc = bm_app_insert_bypass(w->f->app, kind, id, ins, (s >> 24) & 1);
            break;
        case 2:
            rc = bm_app_insert_param(w->f->app, kind, id, ins, (s >> 24) % 3, (float)(s >> 26));
            break;
        default:
            rc = bm_app_set_param(w->f->app, kind, id, BM_PARAM_GAIN, 0, -(float)((s >> 24) % 20),
                                  BM_ORIGIN_UI, 0);
            break;
        }
        if (rc != BM_OK && rc != BM_ERR_INVALID) w->errors++;
        if (i % 50 == 0) {
            bm_app_event ev[16];
            while (bm_app_poll(w->f->app, ev, 16) > 0) {
            }
        }
    }
}

BM_TEST(many_threads_and_a_running_stream)
{
    fixture f;
    BM_REQUIRE(fixture_open(&f, BM_DUMMY_PACE_REALTIME));
    BM_REQUIRE(add_tracks(&f));
    BM_CHECK_EQ_I(bm_app_engine_start(f.app), BM_OK);
    worker w[4];
    bm_thread *th[4];
    for (int i = 0; i < 4; i++) {
        w[i] = (worker){ &f, 0x9e3779b9u * (unsigned)(i + 1), 0 };
        th[i] = bm_thread_create("bm-test", BM_PRIO_NORMAL, worker_main, &w[i]);
        BM_REQUIRE(th[i] != NULL);
    }
    /* A restart in the middle of it. */
    bm_sleep_ns(20 * 1000 * 1000);
    BM_CHECK_EQ_I(bm_app_engine_stop(f.app), BM_OK);
    BM_CHECK_EQ_U(ti_alive(&f.c), 0);
    BM_CHECK_EQ_I(bm_app_engine_start(f.app), BM_OK);
    for (int i = 0; i < 4; i++) {
        bm_thread_join(th[i]);
        BM_CHECK_EQ_I(w[i].errors, 0);
    }
    bm_sleep_ns(20 * 1000 * 1000);
    count_events(&f, BM_APP_EVT_NOTICE);

    /* What runs is what the model says, one processor per occupied slot. */
    bm_app_get_model(f.app, f.model);
    unsigned occupied = 0;
    for (uint32_t i = 0; i < f.model->n_tracks; i++)
        for (uint32_t k = 0; k < BM_MAX_INSERTS; k++) occupied += bm_model_insert_at(f.model, BM_STRIP_TRACK, i, k) != NULL;
    for (uint32_t i = 0; i < f.model->n_buses; i++)
        for (uint32_t k = 0; k < BM_MAX_INSERTS; k++) occupied += bm_model_insert_at(f.model, BM_STRIP_BUS, i, k) != NULL;
    for (uint32_t k = 0; k < BM_MAX_INSERTS; k++) occupied += bm_model_insert_at(f.model, BM_STRIP_MASTER, 0, k) != NULL;
    BM_CHECK_EQ_U(ti_alive(&f.c), occupied);

    BM_CHECK_EQ_I(bm_app_engine_stop(f.app), BM_OK);
    BM_CHECK_EQ_U(ti_alive(&f.c), 0);
    BM_CHECK_EQ_U(atomic_load(&f.c.bad), 0);
    bm_status st;
    bm_app_get_status(f.app, &st);
    BM_CHECK_EQ_U(st.engine.ctl_dropped, 0);
    fixture_close(&f);
}

BM_TEST_MAIN("app-inserts",
             BM_CASE(insert_calls_check_their_arguments),
             BM_CASE(processors_live_and_die_with_the_engine),
             BM_CASE(strips_take_their_effects_along),
             BM_CASE(what_an_insert_does_is_heard),
             BM_CASE(fx_rack_live_edits_survive_session_reopen),
             BM_CASE(an_effect_that_cannot_be_made),
             BM_CASE(undo_and_redo_bring_effects_back),
             BM_CASE(many_threads_and_a_running_stream))
