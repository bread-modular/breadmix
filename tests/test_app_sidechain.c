/*
 * test_app_sidechain.c - external side-chains through the controller
 * (bm_app_insert_sidechain): a compressor on the master or on a bus keyed
 * by a track, heard through the dummy card.
 *
 * The dummy card's inputs are sines of (110 + 55 c) Hz at 0.5.  The kick
 * is a track on input 0 that nobody hears (muted, not to the master); the
 * music is a track on input 2 turned down to -40 dB, far under the
 * compressor's threshold, so that unkeyed nothing is compressed and keyed
 * by the loud kick the music is turned down by what the curve says.
 */
#include "bm_test.h"
#include "bm_test_util.h"
#include "test_insert_util.h"

#include "breadmix/bm_app.h"
#include "breadmix/bm_audio_dummy.h"
#include "breadmix/bm_fx.h"
#include "breadmix/bm_platform.h"
#include "breadmix/bm_util.h"

#include <math.h>
#include <stdlib.h>

#define CAPTURE (48000u * 40u)

typedef struct fixture {
    bm_audio_backend *audio;
    bm_app           *app;
    bm_model         *model;
    uint32_t          kick, music, other;
    uint32_t          bus;
    uint32_t          block;
    uint64_t          frames;          /* delivered since the stream started */
} fixture;

static bool fixture_open(fixture *f)
{
    memset(f, 0, sizeof *f);
    bm_dummy_options opt = { 0 };
    opt.pace = BM_DUMMY_PACE_MANUAL;
    opt.signal = BM_DUMMY_SIG_SINE;
    opt.capture_frames = CAPTURE;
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
    bm_input_ref k = { "dummy:0", 0 }, m = { "dummy:0", 2 }, o = { "dummy:0", 4 };
    if (bm_app_track_add(f->app, "Kick", 1, &k, &f->kick) != BM_OK) return false;
    if (bm_app_track_add(f->app, "Music", 1, &m, &f->music) != BM_OK) return false;
    if (bm_app_track_add(f->app, "Other", 1, &o, &f->other) != BM_OK) return false;
    bm_app_get_model(f->app, f->model);
    f->bus = f->model->buses[0].id;
    /* the kick is not heard, the music is quiet, the other track is off */
    bm_app_set_param(f->app, BM_STRIP_TRACK, f->kick, BM_PARAM_MUTE, 0, 1.0f, BM_ORIGIN_UI, 0);
    bm_app_set_param(f->app, BM_STRIP_TRACK, f->kick, BM_PARAM_TO_MASTER, 0, 0.0f, BM_ORIGIN_UI, 0);
    bm_app_set_param(f->app, BM_STRIP_TRACK, f->music, BM_PARAM_GAIN, 0, -40.0f, BM_ORIGIN_UI, 0);
    bm_app_set_param(f->app, BM_STRIP_TRACK, f->other, BM_PARAM_MUTE, 0, 1.0f, BM_ORIGIN_UI, 0);
    return true;
}

static void fixture_close(fixture *f)
{
    bm_app_destroy(f->app);
    if (f->audio) f->audio->vt->destroy(f->audio);
    free(f->model);
}

static void drain(fixture *f)
{
    bm_app_event ev[64];
    while (bm_app_poll(f->app, ev, 64) > 0) {
    }
}

static bool start(fixture *f)
{
    if (bm_app_engine_start(f->app) != BM_OK) return false;
    bm_app_get_model(f->app, f->model);
    f->block = f->model->settings.block_frames;
    f->frames = 0;
    return f->block > 0;
}

/* Runs about `ms` of blocks; returns the frame it started at. */
static uint64_t run_ms(fixture *f, uint32_t ms)
{
    const uint64_t at = f->frames;
    const uint32_t blocks = (uint32_t)((48000ull * ms / 1000 + f->block - 1) / f->block);
    BM_CHECK_EQ_I(bm_audio_dummy_step(f->audio, blocks), (int)blocks);
    f->frames += (uint64_t)blocks * f->block;
    drain(f);
    return at;
}

/* RMS in dB of the left output from frame `from` to the end of what ran,
 * leaving out the first `skip_ms` (the compressor's and the faders' time). */
static double out_db(fixture *f, uint64_t from, uint32_t skip_ms)
{
    uint32_t n = 0;
    const bm_sample_t *x = bm_audio_dummy_captured(f->audio, 0, &n);
    uint64_t a = from + 48000ull * skip_ms / 1000, b = f->frames;
    if (b > n) b = n;
    if (!x || a >= b) return -999.0;
    double s = 0.0;
    for (uint64_t i = a; i < b; i++) s += (double)x[i] * x[i];
    return 10.0 * log10(s / (double)(b - a) + 1e-30);
}

static float out_peak(fixture *f, uint64_t from, uint32_t skip_ms)
{
    uint32_t n = 0;
    const bm_sample_t *x = bm_audio_dummy_captured(f->audio, 0, &n);
    const bm_sample_t *y = bm_audio_dummy_captured(f->audio, 1, &n);
    uint64_t a = from + 48000ull * skip_ms / 1000, b = f->frames;
    if (b > n) b = n;
    float pk = 0.0f;
    for (uint64_t i = a; x && y && i < b; i++) pk = fmaxf(pk, fmaxf(fabsf(x[i]), fabsf(y[i])));
    return pk;
}

static int fx_param(const char *type, const char *id)
{
    const bm_fx_desc *d = bm_fx_find(type);
    for (unsigned i = 0; d && i < d->n_params; i++)
        if (strcmp(d->params[i].id, id) == 0) return (int)i;
    return -1;
}

/* A glue compressor in slot `ins` of the master (strip_id 0) or a bus, set
 * to duck: 4:1 at -20 dB, 0.1 ms attack, 0.1 s release. */
static void put_glue(fixture *f, bm_strip_kind kind, uint32_t id, uint32_t ins)
{
    BM_CHECK_EQ_I(bm_app_insert_set(f->app, kind, id, ins, "glue"), BM_OK);
    BM_CHECK_EQ_I(bm_app_insert_param(f->app, kind, id, ins, (uint32_t)fx_param("glue", "threshold"), -20.0f), BM_OK);
    BM_CHECK_EQ_I(bm_app_insert_param(f->app, kind, id, ins, (uint32_t)fx_param("glue", "ratio"), 1.0f), BM_OK);
    BM_CHECK_EQ_I(bm_app_insert_param(f->app, kind, id, ins, (uint32_t)fx_param("glue", "attack"), 1.0f), BM_OK);
    BM_CHECK_EQ_I(bm_app_insert_param(f->app, kind, id, ins, (uint32_t)fx_param("glue", "release"), 0.0f), BM_OK);
}

static const bm_fx_slot_model *slot(fixture *f, bm_strip_kind kind, uint32_t index, uint32_t ins)
{
    bm_app_get_model(f->app, f->model);
    return &bm_model_inserts_c(f->model, kind, index)[ins];
}

BM_TEST(the_call_checks_its_arguments)
{
    fixture f;
    BM_REQUIRE(fixture_open(&f));
    /* nothing in the slot yet */
    BM_CHECK_EQ_I(bm_app_insert_sidechain(f.app, BM_STRIP_MASTER, 0, 0, true, f.kick), BM_ERR_INVALID);
    put_glue(&f, BM_STRIP_MASTER, 0, 0);
    BM_CHECK_EQ_I(bm_app_insert_set(f.app, BM_STRIP_MASTER, 0, 1, "limiter"), BM_OK);
    BM_CHECK_EQ_I(bm_app_insert_set(f.app, BM_STRIP_TRACK, f.music, 0, "glue"), BM_OK);
    /* Tracks can be keyed; a limiter has no side-chain input. */
    BM_CHECK_EQ_I(bm_app_insert_sidechain(f.app, BM_STRIP_TRACK, f.music, 0, true, f.kick), BM_OK);
    BM_CHECK_EQ_I(bm_app_insert_sidechain(f.app, BM_STRIP_MASTER, 0, 1, true, f.kick), BM_ERR_INVALID);
    BM_CHECK_EQ_I(bm_app_insert_sidechain(f.app, BM_STRIP_MASTER, 0, BM_MAX_INSERTS, true, f.kick), BM_ERR_INVALID);
    BM_CHECK_EQ_I(bm_app_insert_sidechain(f.app, (bm_strip_kind)9, 0, 0, true, f.kick), BM_ERR_INVALID);
    BM_CHECK_EQ_I(bm_app_insert_sidechain(f.app, BM_STRIP_BUS, 999, 0, true, f.kick), BM_ERR_NOT_FOUND);
    BM_CHECK_EQ_I(bm_app_insert_sidechain(f.app, BM_STRIP_MASTER, 0, 0, true, 999), BM_ERR_NOT_FOUND);
    BM_CHECK_EQ_I(bm_app_insert_sidechain(f.app, BM_STRIP_MASTER, 0, 0, true, f.bus), BM_ERR_NOT_FOUND);
    const bm_fx_slot_model *s = slot(&f, BM_STRIP_MASTER, 0, 0);
    BM_CHECK(!s->sidechain && s->key_track == 0);

    /* on, by the kick; off keeps the kick; on with none */
    BM_CHECK_EQ_I(bm_app_insert_sidechain(f.app, BM_STRIP_MASTER, 0, 0, true, f.kick), BM_OK);
    s = slot(&f, BM_STRIP_MASTER, 0, 0);
    BM_CHECK(s->sidechain && s->key_track == f.kick);
    BM_CHECK_EQ_I(bm_app_insert_sidechain(f.app, BM_STRIP_MASTER, 0, 0, false, f.kick), BM_OK);
    s = slot(&f, BM_STRIP_MASTER, 0, 0);
    BM_CHECK(!s->sidechain && s->key_track == f.kick);
    BM_CHECK_EQ_I(bm_app_insert_sidechain(f.app, BM_STRIP_MASTER, 0, 0, true, 0), BM_OK);
    s = slot(&f, BM_STRIP_MASTER, 0, 0);
    BM_CHECK(s->sidechain && s->key_track == 0);
    /* another effect in the slot starts unkeyed */
    BM_CHECK_EQ_I(bm_app_insert_sidechain(f.app, BM_STRIP_MASTER, 0, 0, true, f.kick), BM_OK);
    BM_CHECK_EQ_I(bm_app_insert_set(f.app, BM_STRIP_MASTER, 0, 0, "compressor"), BM_OK);
    s = slot(&f, BM_STRIP_MASTER, 0, 0);
    BM_CHECK(!s->sidechain && s->key_track == 0);
    BM_CHECK_EQ_I(bm_app_insert_sidechain(f.app, BM_STRIP_MASTER, 0, 0, true, f.kick), BM_OK);
    fixture_close(&f);
}

/*
 * The request, measured: the master's compressor ducks the music by the
 * kick that is not heard; off, it listens to the quiet music and does
 * nothing; the kick never reaches the output.
 */
BM_TEST(the_master_ducks_by_the_kick)
{
    fixture f;
    BM_REQUIRE(fixture_open(&f));
    put_glue(&f, BM_STRIP_MASTER, 0, 0);
    BM_REQUIRE(start(&f));

    uint64_t at = run_ms(&f, 500);
    const double plain = out_db(&f, at, 200);
    /* the music alone: 0.5 x -40 dB x -3 dB (centre), a sine: -55 dB RMS */
    BM_CHECK(fabs(plain - (20.0 * log10(0.5 * 0.01 * 0.70710678 / sqrt(2.0)))) < 0.2);

    BM_CHECK_EQ_I(bm_app_insert_sidechain(f.app, BM_STRIP_MASTER, 0, 0, true, f.kick), BM_OK);
    at = run_ms(&f, 1000);
    const double ducked = out_db(&f, at, 300);
    fprintf(stderr, "    music %.2f dB, keyed by the kick %.2f dB (%.2f)\n", plain, ducked, ducked - plain);
    /* the kick, a sine at 0.5 (-6 dBFS peak), 14 dB over at 4:1: up to
     * 10.5 dB less on its peaks; less between them */
    BM_CHECK(ducked < plain - 4.0);
    BM_CHECK(ducked > plain - 11.0);

    /* nothing of the kick is heard: the music muted, the output is silent */
    bm_app_set_param(f.app, BM_STRIP_TRACK, f.music, BM_PARAM_MUTE, 0, 1.0f, BM_ORIGIN_UI, 0);
    at = run_ms(&f, 300);
    BM_CHECK(out_peak(&f, at, 50) == 0.0f);
    bm_app_set_param(f.app, BM_STRIP_TRACK, f.music, BM_PARAM_MUTE, 0, 0.0f, BM_ORIGIN_UI, 0);

    /* the switch off: the music as it was */
    BM_CHECK_EQ_I(bm_app_insert_sidechain(f.app, BM_STRIP_MASTER, 0, 0, false, f.kick), BM_OK);
    at = run_ms(&f, 800);
    BM_CHECK(fabs(out_db(&f, at, 500) - plain) < 0.05);

    /* the kick's fader does not matter, its inserts do (they come before) */
    BM_CHECK_EQ_I(bm_app_insert_sidechain(f.app, BM_STRIP_MASTER, 0, 0, true, f.kick), BM_OK);
    bm_app_set_param(f.app, BM_STRIP_TRACK, f.kick, BM_PARAM_GAIN, 0, BM_GAIN_MIN_DB, BM_ORIGIN_UI, 0);
    at = run_ms(&f, 800);
    BM_CHECK(fabs(out_db(&f, at, 300) - ducked) < 0.2);
    BM_CHECK_EQ_I(bm_app_insert_set(f.app, BM_STRIP_TRACK, f.kick, 0, "filter"), BM_OK);
    BM_CHECK_EQ_I(bm_app_insert_param(f.app, BM_STRIP_TRACK, f.kick, 0, (uint32_t)fx_param("filter", "lc_on"), 1.0f), BM_OK);
    BM_CHECK_EQ_I(bm_app_insert_param(f.app, BM_STRIP_TRACK, f.kick, 0, (uint32_t)fx_param("filter", "lc_freq"), 2000.0f), BM_OK);
    at = run_ms(&f, 800);
    BM_CHECK(out_db(&f, at, 400) > ducked + 3.0);          /* the 110 Hz kick filtered away */
    fixture_close(&f);
}

/* The kick removed: its key is silence (no compression, rather than the
 * music compressing itself); undone, it keys again.  A new track never
 * takes its place.  The engine restarted: the key is sent again. */
static void removed_key_restored(bm_strip_kind kind)
{
    fixture f;
    BM_REQUIRE(fixture_open(&f));
    char dir[BM_PATH_LEN], sdir[BM_PATH_LEN];
    BM_REQUIRE(bm_test_tmpdir(dir, sizeof dir, "app_sidechain"));
    BM_REQUIRE(bm_path_join(sdir, sizeof sdir, dir, "sc"));
    BM_REQUIRE(bm_app_session_new(f.app, sdir, 0, 0) == BM_OK);
    const uint32_t target = kind == BM_STRIP_TRACK ? f.music : 0;
    if (kind == BM_STRIP_TRACK)
        bm_app_set_param(f.app, kind, target, BM_PARAM_TRIM, 0, -24.0f, BM_ORIGIN_UI, 0);
    put_glue(&f, kind, target, 2);
    BM_CHECK_EQ_I(bm_app_insert_sidechain(f.app, kind, target, 2, true, f.kick), BM_OK);
    BM_REQUIRE(start(&f));
    uint64_t at = run_ms(&f, 600);
    const double ducked = out_db(&f, at, 300);

    BM_CHECK_EQ_I(bm_app_track_remove(f.app, f.kick), BM_OK);
    at = run_ms(&f, 800);
    const double gone = out_db(&f, at, 500);
    BM_CHECK(gone > ducked + 4.0);
    bm_app_get_model(f.app, f.model);
    const int index = kind == BM_STRIP_TRACK ? bm_model_find_track(f.model, target) : 0;
    BM_REQUIRE(index >= 0);
    const bm_fx_slot_model *s = slot(&f, kind, (uint32_t)index, 2);
    BM_CHECK(s->sidechain && s->key_track == f.kick);        /* kept */
    /* the switch still works with the track gone: off and on, by its id */
    BM_CHECK_EQ_I(bm_app_insert_sidechain(f.app, kind, target, 2, false, f.kick), BM_OK);
    BM_CHECK_EQ_I(bm_app_insert_sidechain(f.app, kind, target, 2, true, f.kick), BM_OK);
    BM_CHECK_EQ_I(bm_app_insert_sidechain(f.app, kind, target, 2, true, f.kick + 100), BM_ERR_NOT_FOUND);
    for (int i = 0; i < 2; i++) BM_CHECK_EQ_I(bm_app_session_step(f.app, false), BM_OK);   /* those two */

    /* a new track in the kick's slot is not the kick */
    uint32_t fresh = 0;
    bm_input_ref in = { "dummy:0", 0 };
    BM_CHECK_EQ_I(bm_app_track_add(f.app, "New", 1, &in, &fresh), BM_OK);
    BM_CHECK(fresh != f.kick);
    bm_app_set_param(f.app, BM_STRIP_TRACK, fresh, BM_PARAM_MUTE, 0, 1.0f, BM_ORIGIN_UI, 0);
    at = run_ms(&f, 600);
    BM_CHECK(fabs(out_db(&f, at, 300) - gone) < 0.1);
    BM_CHECK_EQ_I(bm_app_track_remove(f.app, fresh), BM_OK);

    /* undo, step by step, until the kick is back (the new track's removal,
     * its mute, its addition, the kick's removal) */
    int steps = 0;
    for (; steps < 8; steps++) {
        bm_app_get_model(f.app, f.model);
        if (bm_model_find_track(f.model, f.kick) >= 0) break;
        BM_CHECK_EQ_I(bm_app_session_step(f.app, false), BM_OK);
    }
    BM_CHECK(steps >= 2 && steps < 8);
    bm_app_get_model(f.app, f.model);
    BM_CHECK(bm_model_find_track(f.model, f.kick) >= 0);
    at = run_ms(&f, 800);
    BM_CHECK(fabs(out_db(&f, at, 300) - ducked) < 0.3);

    /* undo of the switch itself, and redo */
    BM_CHECK_EQ_I(bm_app_insert_sidechain(f.app, kind, target, 2, false, f.kick), BM_OK);
    at = run_ms(&f, 800);
    const double off = out_db(&f, at, 500);
    BM_CHECK(off > ducked + 4.0);
    BM_CHECK_EQ_I(bm_app_session_step(f.app, false), BM_OK);      /* undo: on again */
    at = run_ms(&f, 800);
    BM_CHECK(fabs(out_db(&f, at, 300) - ducked) < 0.3);
    BM_CHECK_EQ_I(bm_app_session_step(f.app, true), BM_OK);       /* redo: off */
    at = run_ms(&f, 800);
    BM_CHECK(fabs(out_db(&f, at, 500) - off) < 0.05);
    BM_CHECK_EQ_I(bm_app_session_step(f.app, false), BM_OK);

    /* stop and start: made again, keyed again */
    BM_CHECK_EQ_I(bm_app_engine_stop(f.app), BM_OK);
    BM_REQUIRE(start(&f));
    at = run_ms(&f, 800);
    BM_CHECK(fabs(out_db(&f, at, 300) - ducked) < 0.3);
    fixture_close(&f);
    bm_test_rmtree(dir);
}

BM_TEST(a_removed_key_is_silence_and_undo_brings_it_back) { removed_key_restored(BM_STRIP_MASTER); }
BM_TEST(ungrouped_track_key_survives_removal_and_restart) { removed_key_restored(BM_STRIP_TRACK); }

BM_TEST(track_compressor_keeps_its_key_when_channels_change)
{
    fixture f;
    BM_REQUIRE(fixture_open(&f));
    const bm_strip_kind kind = BM_STRIP_TRACK;
    bm_app_set_param(f.app, kind, f.music, BM_PARAM_TRIM, 0, -30.0f, BM_ORIGIN_UI, 0);
    BM_CHECK_EQ_I(bm_app_insert_set(f.app, kind, f.music, 0, "compressor"), BM_OK);
    BM_CHECK_EQ_I(bm_app_insert_param(f.app, kind, f.music, 0, (uint32_t)fx_param("compressor", "threshold"), -23.0f), BM_OK);
    BM_CHECK_EQ_I(bm_app_insert_sidechain(f.app, kind, f.music, 0, true, f.kick), BM_OK);
    BM_REQUIRE(start(&f));
    for (uint8_t channels = 2; channels >= 1; channels--) {
        BM_CHECK_EQ_I(bm_app_track_configure(f.app, f.music, NULL, channels, NULL), BM_OK);
        uint64_t at = run_ms(&f, 800);
        const double ducked = out_db(&f, at, 500);
        BM_CHECK_EQ_I(bm_app_insert_sidechain(f.app, kind, f.music, 0, false, f.kick), BM_OK);
        at = run_ms(&f, 800);
        BM_CHECK(out_db(&f, at, 500) > ducked + 4.0);
        BM_CHECK_EQ_I(bm_app_insert_sidechain(f.app, kind, f.music, 0, true, f.kick), BM_OK);
    }
    fixture_close(&f);
}

/*
 * A group: the music reaches the master only through bus 1 (a post-fader
 * send), the bus's compressor is keyed by the kick.  Unkeyed the master
 * has the music exactly once (not twice: no second way); keyed it is
 * ducked; the kick is in none of it.
 */
BM_TEST(a_bus_ducks_by_the_kick_and_is_heard_once)
{
    fixture f;
    BM_REQUIRE(fixture_open(&f));
    bm_app_set_param(f.app, BM_STRIP_TRACK, f.music, BM_PARAM_TO_MASTER, 0, 0.0f, BM_ORIGIN_UI, 0);
    bm_app_set_param(f.app, BM_STRIP_TRACK, f.music, BM_PARAM_SEND, f.bus, 0.0f, BM_ORIGIN_UI, 0);
    put_glue(&f, BM_STRIP_BUS, f.bus, 1);
    BM_REQUIRE(start(&f));
    uint64_t at = run_ms(&f, 500);
    const double once = out_db(&f, at, 200);
    BM_CHECK(fabs(once - (20.0 * log10(0.5 * 0.01 * 0.70710678 / sqrt(2.0)))) < 0.2);

    BM_CHECK_EQ_I(bm_app_insert_sidechain(f.app, BM_STRIP_BUS, f.bus, 1, true, f.kick), BM_OK);
    at = run_ms(&f, 1000);
    const double ducked = out_db(&f, at, 300);
    BM_CHECK(ducked < once - 4.0);
    bm_app_set_param(f.app, BM_STRIP_TRACK, f.music, BM_PARAM_MUTE, 0, 1.0f, BM_ORIGIN_UI, 0);
    at = run_ms(&f, 300);
    BM_CHECK(out_peak(&f, at, 50) == 0.0f);

    /* the bus removed: its compressor goes with it, nothing breaks */
    BM_CHECK_EQ_I(bm_app_bus_remove(f.app, f.bus), BM_OK);
    run_ms(&f, 100);
    fixture_close(&f);
}

/*
 * Live, the key is the frame being mixed: with a processor that multiplies
 * each frame by 1 - |key| (TI_DUCK), the output is the music times that
 * for the kick's sample at the very same frame, bit for bit, at any block
 * size the card has.
 */
BM_TEST(the_live_key_is_the_frame_being_mixed)
{
    fixture f;
    BM_REQUIRE(fixture_open(&f));
    static ti_counts c;
    ti_counts_init(&c);
    atomic_store(&c.mode, TI_DUCK);
    bm_app_set_fx_factory(f.app, ti_create, &c);
    BM_CHECK_EQ_I(bm_app_insert_set(f.app, BM_STRIP_MASTER, 0, 7, "glue"), BM_OK);
    BM_CHECK_EQ_I(bm_app_insert_sidechain(f.app, BM_STRIP_MASTER, 0, 7, true, f.kick), BM_OK);
    BM_REQUIRE(start(&f));
    run_ms(&f, 1500);
    uint32_t n = 0;
    const bm_sample_t *out = bm_audio_dummy_captured(f.audio, 0, &n);
    BM_REQUIRE(out && n >= f.frames);
    const float d = bm_db_to_gain(-40.0f) * 0.70710678118654752440f;
    uint64_t wrong = 0, first = 0;
    for (uint64_t i = 24000; i < f.frames; i++) {
        const float k = fabsf(bm_dummy_sample(BM_DUMMY_SIG_SINE, 0.5f, 48000, 0, i));
        const float g = k >= 1.0f ? 0.0f : 1.0f - k;
        const float want = bm_dummy_sample(BM_DUMMY_SIG_SINE, 0.5f, 48000, 2, i) * d * g;
        if (out[i] != want && !wrong++) first = i;
    }
    BM_CHECK_EQ_U(wrong, 0);
    if (wrong) fprintf(stderr, "    first wrong frame %llu (block %u)\n", (unsigned long long)first, f.block);
    BM_CHECK(atomic_load(&c.keyed_calls) > 0);
    BM_CHECK_EQ_U(atomic_load(&c.bad), 0);
    fixture_close(&f);
}

/*
 * A group track (a bus with the group role) whose compressor is keyed by
 * the kick: the music, a member of the group, reaches the master once,
 * through the group, and ducks; the kick is in no group and not heard.
 * Ungrouped (the group removed), the music goes to the master again,
 * unducked, and nothing breaks.
 */
BM_TEST(a_group_track_ducks_by_the_kick)
{
    fixture f;
    BM_REQUIRE(fixture_open(&f));
    uint32_t group = 0;
    BM_REQUIRE(bm_app_group_create(f.app, "Music", &f.music, 1, &group) == BM_OK);
    put_glue(&f, BM_STRIP_BUS, group, 0);
    BM_REQUIRE(start(&f));
    uint64_t at = run_ms(&f, 500);
    const double once = out_db(&f, at, 200);
    /* once, not twice: the member's own level, through the group at 0 dB */
    BM_CHECK(fabs(once - (20.0 * log10(0.5 * 0.01 * 0.70710678 / sqrt(2.0)))) < 0.2);

    BM_CHECK_EQ_I(bm_app_insert_sidechain(f.app, BM_STRIP_BUS, group, 0, true, f.kick), BM_OK);
    at = run_ms(&f, 1000);
    const double ducked = out_db(&f, at, 300);
    fprintf(stderr, "    group: %.2f dB, keyed by the kick %.2f dB\n", once, ducked);
    BM_CHECK(ducked < once - 4.0);

    /* the kick made a member too: still the key (before its fader), and
     * now heard once through the group as well */
    BM_CHECK_EQ_I(bm_app_group_assign(f.app, group, &f.kick, 1), BM_OK);
    bm_app_get_model(f.app, f.model);
    BM_CHECK(f.model->tracks[bm_model_find_track(f.model, f.kick)].group_id == group);

    BM_CHECK_EQ_I(bm_app_group_remove(f.app, group), BM_OK);
    bm_app_set_param(f.app, BM_STRIP_TRACK, f.kick, BM_PARAM_MUTE, 0, 1.0f, BM_ORIGIN_UI, 0);
    at = run_ms(&f, 800);
    BM_CHECK(fabs(out_db(&f, at, 400) - once) < 0.1);
    fixture_close(&f);
}

BM_TEST_MAIN("app_sidechain",
             BM_CASE(the_live_key_is_the_frame_being_mixed),
             BM_CASE(the_call_checks_its_arguments),
             BM_CASE(the_master_ducks_by_the_kick),
             BM_CASE(a_removed_key_is_silence_and_undo_brings_it_back),
             BM_CASE(ungrouped_track_key_survives_removal_and_restart),
             BM_CASE(track_compressor_keeps_its_key_when_channels_change),
             BM_CASE(a_bus_ducks_by_the_kick_and_is_heard_once),
             BM_CASE(a_group_track_ducks_by_the_kick))
