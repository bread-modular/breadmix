/*
 * Bus widths and direct outs through the controller (bm_app.h,
 * docs/ARCHITECTURE.md 5.4): bm_app_bus_configure and bm_app_bus_change,
 * their errors, undo and redo, refused while recording, the insert effects
 * of a bus that changes its width; several outputs of a bus and of the
 * master, a bus as send bus or mix bus; and what is heard on which output
 * of the dummy backend.
 */
#include "bm_test.h"
#include "bm_test_util.h"
#include "test_insert_util.h"

#include "breadmix/bm_app.h"
#include "breadmix/bm_audio_dummy.h"

#include <stdlib.h>

#define RATE    48000u
#define BLOCK   256u
#define CAPTURE 1000000u
#define AMP     0.5f
#define OUTS    6u
#define SQ      0.70710678118654752440f

typedef struct bfix {
    char              root[512];
    bm_audio_backend *audio;
    bm_app           *app;
    bm_model         *model;
    ti_counts         c;
    uint32_t          track, bus;   /* a mono track on input 0; the first bus */
    uint64_t          blocks;       /* stepped so far */
    int               n_state;
} bfix;

static void poll(bfix *f)
{
    bm_app_event ev[64];
    int n;
    while ((n = bm_app_poll(f->app, ev, 64)) > 0)
        for (int i = 0; i < n; i++)
            if (ev[i].type == BM_APP_EVT_STATE) f->n_state++;
}

/* One mono track on input 0 at the centre, sending to the first bus at
 * 0 dB and not to the master itself; a dummy card with OUTS outputs. */
static bool bfix_open(bfix *f, bool session, bool engine)
{
    memset(f, 0, sizeof *f);
    ti_counts_init(&f->c);
    bm_log_set_level((bm_log_level)-1);
    if (!bm_test_tmpdir(f->root, sizeof f->root, "appbus")) return false;
    bm_dummy_options opt = { 0 };
    opt.pace = BM_DUMMY_PACE_MANUAL;
    opt.signal = BM_DUMMY_SIG_SINE;
    opt.amplitude = AMP;
    opt.out_channels = OUTS;
    opt.capture_frames = CAPTURE;
    f->audio = bm_audio_dummy_create(&opt);
    bm_app_config cfg = { f->audio, NULL, f->root, NULL };
    f->app = f->audio ? bm_app_create(&cfg) : NULL;
    f->model = malloc(sizeof *f->model);
    if (!f->app || !f->model) return false;
    bm_app_get_model(f->app, f->model);
    f->model->settings.n_devices = 1;
    bm_strlcpy(f->model->settings.devices[0].id, "dummy:0", sizeof f->model->settings.devices[0].id);
    bm_strlcpy(f->model->settings.clock_master, "dummy:0", sizeof f->model->settings.clock_master);
    if (bm_app_set_settings(f->app, &f->model->settings) != BM_OK) return false;
    bm_app_set_fx_factory(f->app, ti_create, &f->c);
    if (session && bm_app_session_new(f->app, "s", RATE, 24) != BM_OK) return false;
    bm_input_ref in = { "dummy:0", 0 };
    if (bm_app_track_add(f->app, NULL, 1, &in, &f->track) != BM_OK) return false;
    bm_app_get_model(f->app, f->model);
    f->bus = f->model->buses[0].id;
    bm_app_set_param(f->app, BM_STRIP_TRACK, f->track, BM_PARAM_TO_MASTER, 0, 0.0f, BM_ORIGIN_UI, 0);
    bm_app_set_param(f->app, BM_STRIP_TRACK, f->track, BM_PARAM_SEND, f->bus, 0.0f, BM_ORIGIN_UI, 0);
    if (engine && bm_app_engine_start(f->app) != BM_OK) return false;
    poll(f);
    f->n_state = 0;
    return true;
}

static void bfix_close(bfix *f)
{
    bm_app_destroy(f->app);
    if (f->audio) f->audio->vt->destroy(f->audio);
    free(f->model);
    bm_test_rmtree(f->root);
    bm_log_set_level(BM_LOG_INFO);
}

static const bm_bus_model *bus(bfix *f, uint32_t id)
{
    bm_app_get_model(f->app, f->model);
    const int i = bm_model_find_bus(f->model, id);
    return i >= 0 ? &f->model->buses[i] : NULL;
}

static bm_output_ref out_ref(const char *device, uint16_t channel)
{
    bm_output_ref o;
    BM_CHECK(bm_output_ref_set(&o, device, channel));
    return o;
}

static int set_out(bfix *f, uint32_t id, const char *device, uint16_t channel)
{
    const bm_output_ref o = out_ref(device, channel);
    return bm_app_bus_configure(f->app, id, NULL, 0, &o);
}

static bm_output_ref lr(const char *device, uint16_t left, uint16_t right)
{
    bm_output_ref o;
    BM_CHECK(bm_output_ref_set_lr(&o, device, left, right));
    return o;
}

static int set_outs(bfix *f, uint32_t id, const bm_output_ref *outs, uint32_t n)
{
    bm_bus_change c;
    memset(&c, 0, sizeof c);
    c.role = BM_BUS_ROLE_KEEP;
    c.set_outputs = true;
    c.outputs = outs;
    c.n_outputs = n;
    return bm_app_bus_change(f->app, id, &c);
}

static int set_role(bfix *f, uint32_t id, int8_t role)
{
    bm_bus_change c;
    memset(&c, 0, sizeof c);
    c.role = role;
    return bm_app_bus_change(f->app, id, &c);
}

static int set_param(bfix *f, bm_strip_kind kind, uint32_t id, bm_param p, uint32_t bus_id, float v)
{
    return bm_app_set_param(f->app, kind, id, p, bus_id, v, BM_ORIGIN_UI, 0);
}

/* Steps `n` blocks, then says how far the last block of output `ch` is
 * from the track's input times `gain`. */
static double heard(bfix *f, uint32_t n, uint32_t ch, float gain)
{
    for (uint32_t i = 0; i < n; i++) {
        bm_audio_dummy_step(f->audio, 1);
        poll(f);
    }
    f->blocks += n;
    uint32_t got = 0;
    const bm_sample_t *out = bm_audio_dummy_captured(f->audio, ch, &got);
    const bm_frames_t end = f->blocks * BLOCK;
    if (!out || got < end) return 1e9;
    double worst = 0.0;
    for (bm_frames_t p = end - BLOCK; p < end; p++) {
        const double want = (double)bm_dummy_sample(BM_DUMMY_SIG_SINE, AMP, RATE, 0, p) * gain;
        const double d = fabs((double)out[p] - want);
        if (d > worst) worst = d;
    }
    return worst;
}

/* ------------------------------------------------------------------------
 * The operation
 * --------------------------------------------------------------------- */

BM_TEST(a_bus_is_stereo_on_the_master_until_it_is_configured)
{
    bfix f;
    BM_REQUIRE(bfix_open(&f, false, false));
    BM_REQUIRE(bus(&f, f.bus) != NULL);
    BM_CHECK_EQ_U(bus(&f, f.bus)->channels, 2);
    BM_CHECK(!!bm_bus_to_master(bus(&f, f.bus)));
    uint32_t added = 0, group = 0;
    BM_REQUIRE(bm_app_bus_add(f.app, NULL, &added) == BM_OK);
    BM_REQUIRE(bm_app_group_create(f.app, NULL, NULL, 0, &group) == BM_OK);
    BM_CHECK_EQ_U(bus(&f, added)->channels, 2);
    BM_CHECK_EQ_U(bus(&f, group)->channels, 2);
    BM_CHECK(!!bm_bus_to_master(bus(&f, group)));
    poll(&f);
    f.n_state = 0;
    const uint32_t rev = f.model->revision;

    /* each of the three alone, and together; a group is a bus */
    BM_CHECK_EQ_I(bm_app_bus_configure(f.app, f.bus, NULL, 1, NULL), BM_OK);
    BM_CHECK_EQ_U(bus(&f, f.bus)->channels, 1);
    BM_CHECK_STR(bus(&f, f.bus)->name, "Bus 1");
    BM_CHECK(!!bm_bus_to_master(bus(&f, f.bus)));
    BM_CHECK_EQ_I(set_out(&f, f.bus, "dummy:0", 3), BM_OK);
    BM_CHECK_EQ_U(bus(&f, f.bus)->channels, 1);
    BM_CHECK(!bm_bus_to_master(bus(&f, f.bus)));
    BM_CHECK_STR(bus(&f, f.bus)->outputs[0].device, "dummy:0");
    BM_CHECK_EQ_U(bus(&f, f.bus)->outputs[0].left, 3);
    BM_CHECK_EQ_I(bm_app_bus_configure(f.app, f.bus, "Cue", 0, NULL), BM_OK);
    BM_CHECK_STR(bus(&f, f.bus)->name, "Cue");
    BM_CHECK_EQ_U(bus(&f, f.bus)->outputs[0].left, 3);
    const bm_output_ref wide = out_ref("dummy:0", 4);
    BM_CHECK_EQ_I(bm_app_bus_configure(f.app, group, "Drums", 1, &wide), BM_OK);
    BM_CHECK_STR(bus(&f, group)->name, "Drums");
    BM_CHECK_EQ_U(bus(&f, group)->channels, 1);
    BM_CHECK_EQ_U(bus(&f, group)->outputs[0].left, 4);
    BM_CHECK_EQ_U(bus(&f, group)->role, BM_BUS_ROLE_GROUP);
    poll(&f);
    BM_CHECK_EQ_I(f.n_state, 4);
    BM_CHECK(bus(&f, f.bus) && f.model->revision >= rev + 4);

    /* back to the master: the channel of a direct out that is no more is 0 */
    BM_CHECK_EQ_I(set_out(&f, f.bus, "", 9), BM_OK);
    BM_CHECK(!!bm_bus_to_master(bus(&f, f.bus)));
    BM_CHECK_EQ_U(bus(&f, f.bus)->outputs[0].left, 0);
    /* a card that is not there is kept, as a track's input is */
    BM_CHECK_EQ_I(set_out(&f, added, "alsa:Gone:0", 12), BM_OK);
    BM_CHECK_STR(bus(&f, added)->outputs[0].device, "alsa:Gone:0");

    /* errors change nothing */
    BM_CHECK_EQ_I(bm_app_bus_configure(f.app, f.bus, NULL, 3, NULL), BM_ERR_INVALID);
    BM_CHECK_EQ_I(bm_app_bus_configure(f.app, 999, NULL, 1, NULL), BM_ERR_NOT_FOUND);
    BM_CHECK_EQ_I(bm_app_bus_configure(f.app, f.track, NULL, 1, NULL), BM_ERR_NOT_FOUND);
    BM_CHECK_EQ_U(bus(&f, f.bus)->channels, 1);
    bfix_close(&f);
}

BM_TEST(undo_and_redo_restore_width_and_output)
{
    bfix f;
    BM_REQUIRE(bfix_open(&f, true, true));
    BM_REQUIRE(bm_app_bus_configure(f.app, f.bus, NULL, 1, NULL) == BM_OK);
    BM_REQUIRE(set_out(&f, f.bus, "dummy:0", 2) == BM_OK);
    BM_CHECK(heard(&f, 12, 2, 1.0f) < 1e-6);
    BM_CHECK(heard(&f, 1, 0, 0.0f) < 1e-9);

    BM_REQUIRE(bm_app_session_step(f.app, false) == BM_OK);       /* the output */
    BM_CHECK(!!bm_bus_to_master(bus(&f, f.bus)));
    BM_CHECK_EQ_U(bus(&f, f.bus)->channels, 1);
    BM_CHECK(heard(&f, 12, 0, SQ) < 1e-6);                        /* mono, on the master */
    BM_CHECK(heard(&f, 1, 2, 0.0f) < 1e-9);
    BM_REQUIRE(bm_app_session_step(f.app, false) == BM_OK);       /* the width */
    BM_CHECK_EQ_U(bus(&f, f.bus)->channels, 2);
    BM_CHECK(heard(&f, 12, 0, SQ) < 1e-6);                        /* the track's own pan law */
    BM_REQUIRE(bm_app_session_step(f.app, true) == BM_OK);
    BM_REQUIRE(bm_app_session_step(f.app, true) == BM_OK);
    BM_CHECK_EQ_U(bus(&f, f.bus)->channels, 1);
    BM_CHECK_STR(bus(&f, f.bus)->outputs[0].device, "dummy:0");
    BM_CHECK_EQ_U(bus(&f, f.bus)->outputs[0].left, 2);
    BM_CHECK(heard(&f, 12, 2, 1.0f) < 1e-6);
    BM_CHECK(heard(&f, 1, 0, 0.0f) < 1e-9);
    bfix_close(&f);
}

BM_TEST(a_bus_is_configured_only_while_not_recording)
{
    bfix f;
    BM_REQUIRE(bfix_open(&f, true, true));
    BM_REQUIRE(bm_audio_dummy_step(f.audio, 4) == 4);
    BM_REQUIRE(bm_app_record(f.app) == BM_OK);
    BM_REQUIRE(bm_audio_dummy_step(f.audio, 4) == 4);
    BM_CHECK_EQ_I(bm_app_bus_configure(f.app, f.bus, NULL, 1, NULL), BM_ERR_STATE);
    BM_CHECK_EQ_I(set_out(&f, f.bus, "dummy:0", 2), BM_ERR_STATE);
    BM_CHECK_EQ_I(bm_app_bus_configure(f.app, f.bus, "x", 0, NULL), BM_ERR_STATE);
    BM_CHECK_EQ_U(bus(&f, f.bus)->channels, 2);
    BM_REQUIRE(bm_app_stop(f.app) == BM_OK);
    for (int i = 0; i < 200; i++) {
        bm_transport_info ti;
        bm_audio_dummy_step(f.audio, 1);
        poll(&f);
        bm_app_get_transport(f.app, &ti);
        if (ti.state == BM_TRANSPORT_STOPPED && ti.recording_take == 0) break;
    }
    BM_CHECK_EQ_I(bm_app_bus_configure(f.app, f.bus, NULL, 1, NULL), BM_OK);
    bfix_close(&f);
}

/* ------------------------------------------------------------------------
 * What is heard, and where
 * --------------------------------------------------------------------- */

BM_TEST(a_direct_out_plays_on_its_outputs_and_not_on_the_master)
{
    bfix f;
    BM_REQUIRE(bfix_open(&f, false, true));
    /* on the master: the mono track at the centre, on both sides */
    BM_CHECK(heard(&f, 12, 0, SQ) < 1e-6);
    BM_CHECK(heard(&f, 1, 1, SQ) < 1e-6);
    BM_CHECK(heard(&f, 1, 2, 0.0f) < 1e-9);

    /* stereo on outputs 3 and 4 */
    BM_REQUIRE(set_out(&f, f.bus, "dummy:0", 2) == BM_OK);
    BM_CHECK(heard(&f, 12, 2, SQ) < 1e-6);
    BM_CHECK(heard(&f, 1, 3, SQ) < 1e-6);
    BM_CHECK(heard(&f, 1, 0, 0.0f) < 1e-9);
    BM_CHECK(heard(&f, 1, 1, 0.0f) < 1e-9);
    BM_CHECK(heard(&f, 1, 4, 0.0f) < 1e-9);

    /* the master's mute and fader do not reach it; the bus's fader does */
    BM_REQUIRE(bm_app_set_param(f.app, BM_STRIP_MASTER, 0, BM_PARAM_MUTE, 0, 1.0f, BM_ORIGIN_UI, 0) == BM_OK);
    BM_REQUIRE(bm_app_set_param(f.app, BM_STRIP_BUS, f.bus, BM_PARAM_GAIN, 0, -6.0206f, BM_ORIGIN_UI, 0) == BM_OK);
    BM_CHECK(heard(&f, 12, 2, 0.5f * SQ) < 1e-5);
    BM_REQUIRE(bm_app_set_param(f.app, BM_STRIP_MASTER, 0, BM_PARAM_MUTE, 0, 0.0f, BM_ORIGIN_UI, 0) == BM_OK);
    BM_REQUIRE(bm_app_set_param(f.app, BM_STRIP_BUS, f.bus, BM_PARAM_GAIN, 0, 0.0f, BM_ORIGIN_UI, 0) == BM_OK);

    /* moved to the last pair, then half off the card: its left side only */
    BM_REQUIRE(set_out(&f, f.bus, "dummy:0", OUTS - 2) == BM_OK);
    BM_CHECK(heard(&f, 12, OUTS - 2, SQ) < 1e-6);
    BM_CHECK(heard(&f, 1, OUTS - 1, SQ) < 1e-6);
    BM_CHECK(heard(&f, 1, 2, 0.0f) < 1e-9);
    BM_REQUIRE(set_out(&f, f.bus, "dummy:0", OUTS - 1) == BM_OK);
    BM_CHECK(heard(&f, 12, OUTS - 1, SQ) < 1e-6);
    BM_CHECK(heard(&f, 1, OUTS - 2, 0.0f) < 1e-9);

    /* a card or a channel that is not there: kept, and silent everywhere */
    BM_REQUIRE(set_out(&f, f.bus, "dummy:0", 40) == BM_OK);
    for (uint32_t c = 0; c < OUTS; c++) BM_CHECK(heard(&f, c ? 1 : 12, c, 0.0f) < 1e-9);
    BM_REQUIRE(set_out(&f, f.bus, "alsa:Gone:0", 0) == BM_OK);
    for (uint32_t c = 0; c < OUTS; c++) BM_CHECK(heard(&f, c ? 1 : 12, c, 0.0f) < 1e-9);
    /* its meter still moves: the bus is there */
    bm_meter_snapshot *sn = malloc(sizeof *sn);
    BM_REQUIRE(sn != NULL);
    bool seen = false;
    const uint16_t slot = bus(&f, f.bus)->slot;
    for (int i = 0; i < 20; i++) {
        bm_audio_dummy_step(f.audio, 1);
        f.blocks++;
        while (bm_app_read_meters(f.app, sn)) seen |= sn->bus_out[slot][0] > 0.3f;
    }
    BM_CHECK(seen);
    free(sn);

    /* back on the master */
    BM_REQUIRE(set_out(&f, f.bus, NULL, 0) == BM_OK);
    BM_CHECK(heard(&f, 12, 0, SQ) < 1e-6);
    BM_CHECK(heard(&f, 1, OUTS - 1, 0.0f) < 1e-9);
    bfix_close(&f);
}

BM_TEST(a_mono_bus_plays_one_channel)
{
    bfix f;
    BM_REQUIRE(bfix_open(&f, false, true));
    BM_REQUIRE(bm_app_set_param(f.app, BM_STRIP_TRACK, f.track, BM_PARAM_PAN, 0, -1.0f, BM_ORIGIN_UI, 0) == BM_OK);
    BM_CHECK(heard(&f, 12, 0, 1.0f) < 1e-6);            /* stereo: the track's pan, left only */
    BM_CHECK(heard(&f, 1, 1, 0.0f) < 1e-9);

    BM_REQUIRE(bm_app_bus_configure(f.app, f.bus, NULL, 1, NULL) == BM_OK);
    BM_CHECK(heard(&f, 12, 0, SQ) < 1e-6);              /* mono: all of it, at the bus's centre */
    BM_CHECK(heard(&f, 1, 1, SQ) < 1e-6);
    BM_REQUIRE(bm_app_set_param(f.app, BM_STRIP_BUS, f.bus, BM_PARAM_PAN, 0, 1.0f, BM_ORIGIN_UI, 0) == BM_OK);
    BM_CHECK(heard(&f, 12, 1, 1.0f) < 1e-6);
    BM_CHECK(heard(&f, 1, 0, 0.0f) < 1e-9);

    /* its direct out is one output, whatever its pan */
    BM_REQUIRE(set_out(&f, f.bus, "dummy:0", 4) == BM_OK);
    BM_CHECK(heard(&f, 12, 4, 1.0f) < 1e-6);
    for (uint32_t c = 0; c < OUTS; c++)
        if (c != 4) BM_CHECK(heard(&f, 1, c, 0.0f) < 1e-9);

    /* stereo again on the same direct out: the next output too */
    BM_REQUIRE(bm_app_bus_configure(f.app, f.bus, NULL, 2, NULL) == BM_OK);
    BM_REQUIRE(bm_app_set_param(f.app, BM_STRIP_BUS, f.bus, BM_PARAM_PAN, 0, 0.0f, BM_ORIGIN_UI, 0) == BM_OK);
    BM_REQUIRE(bm_app_set_param(f.app, BM_STRIP_TRACK, f.track, BM_PARAM_PAN, 0, 0.0f, BM_ORIGIN_UI, 0) == BM_OK);
    BM_CHECK(heard(&f, 12, 4, SQ) < 1e-6);
    BM_CHECK(heard(&f, 1, 5, SQ) < 1e-6);
    bfix_close(&f);
}

/* ------------------------------------------------------------------------
 * Several outputs, any two channels
 * --------------------------------------------------------------------- */

BM_TEST(a_bus_plays_on_every_one_of_its_outputs)
{
    bfix f;
    BM_REQUIRE(bfix_open(&f, true, true));
    /* hard left: the bus's left side has the track, its right side nothing */
    BM_REQUIRE(set_param(&f, BM_STRIP_TRACK, f.track, BM_PARAM_PAN, 0, -1.0f) == BM_OK);

    /* the master and a direct out whose left is output 6 and right output 3 */
    bm_output_ref outs[BM_STRIP_OUTPUTS + 1];
    outs[0] = lr("", 0, 0);
    outs[1] = lr("dummy:0", 5, 2);
    BM_REQUIRE(set_outs(&f, f.bus, outs, 2) == BM_OK);
    BM_CHECK_EQ_U(bus(&f, f.bus)->n_outputs, 2);
    BM_CHECK(bm_bus_to_master(bus(&f, f.bus)));
    BM_CHECK_EQ_U(bus(&f, f.bus)->outputs[1].left, 5);
    BM_CHECK_EQ_U(bus(&f, f.bus)->outputs[1].right, 2);
    BM_CHECK(heard(&f, 12, 0, 1.0f) < 1e-6);
    BM_CHECK(heard(&f, 1, 5, 1.0f) < 1e-6);
    BM_CHECK(heard(&f, 1, 1, 0.0f) < 1e-9);
    BM_CHECK(heard(&f, 1, 2, 0.0f) < 1e-9);
    BM_REQUIRE(set_param(&f, BM_STRIP_TRACK, f.track, BM_PARAM_PAN, 0, 1.0f) == BM_OK);
    BM_CHECK(heard(&f, 12, 1, 1.0f) < 1e-6);
    BM_CHECK(heard(&f, 1, 2, 1.0f) < 1e-6);
    BM_CHECK(heard(&f, 1, 0, 0.0f) < 1e-9);
    BM_CHECK(heard(&f, 1, 5, 0.0f) < 1e-9);

    /* a third: both sides on one output */
    outs[2] = lr("dummy:0", 4, 4);
    BM_REQUIRE(set_outs(&f, f.bus, outs, 3) == BM_OK);
    BM_CHECK(heard(&f, 12, 4, 1.0f) < 1e-6);
    BM_CHECK(heard(&f, 1, 2, 1.0f) < 1e-6);

    /* The middle one goes.  Those that stay play on untouched, from the
     * very next block: no switch of theirs is thrown. */
    outs[1] = outs[2];
    BM_REQUIRE(set_outs(&f, f.bus, outs, 2) == BM_OK);
    for (int i = 0; i < 8; i++) {
        BM_CHECK(heard(&f, 1, 4, 1.0f) < 1e-6);
        BM_CHECK(heard(&f, 0, 1, 1.0f) < 1e-6);
    }
    BM_CHECK(heard(&f, 12, 2, 0.0f) < 1e-9);
    /* the same list again changes nothing that is heard */
    BM_REQUIRE(set_outs(&f, f.bus, outs, 2) == BM_OK);
    BM_CHECK(heard(&f, 1, 4, 1.0f) < 1e-6);

    /* A change of channels: heard on the new ones, gone from the old. */
    outs[1] = lr("dummy:0", 3, 5);
    BM_REQUIRE(set_outs(&f, f.bus, outs, 2) == BM_OK);
    BM_CHECK(heard(&f, 12, 5, 1.0f) < 1e-6);
    BM_CHECK(heard(&f, 1, 4, 0.0f) < 1e-9);
    BM_CHECK(heard(&f, 1, 3, 0.0f) < 1e-9);

    /* Without the master among them it is not in the master. */
    BM_REQUIRE(set_outs(&f, f.bus, &outs[1], 1) == BM_OK);
    BM_CHECK(!bm_bus_to_master(bus(&f, f.bus)));
    BM_CHECK(heard(&f, 12, 1, 0.0f) < 1e-9);
    BM_CHECK(heard(&f, 1, 5, 1.0f) < 1e-6);
    /* With none it plays nowhere. */
    BM_REQUIRE(set_outs(&f, f.bus, NULL, 0) == BM_OK);
    BM_CHECK_EQ_U(bus(&f, f.bus)->n_outputs, 0);
    for (uint32_t c = 0; c < OUTS; c++) BM_CHECK(heard(&f, c ? 1 : 12, c, 0.0f) < 1e-9);

    /* Undo and redo go through the lists. */
    BM_REQUIRE(bm_app_session_step(f.app, false) == BM_OK);
    BM_CHECK_EQ_U(bus(&f, f.bus)->n_outputs, 1);
    BM_CHECK(heard(&f, 12, 5, 1.0f) < 1e-6);
    BM_REQUIRE(bm_app_session_step(f.app, false) == BM_OK);
    BM_CHECK_EQ_U(bus(&f, f.bus)->n_outputs, 2);
    BM_CHECK(heard(&f, 12, 1, 1.0f) < 1e-6);
    BM_CHECK(heard(&f, 1, 5, 1.0f) < 1e-6);
    BM_REQUIRE(bm_app_session_step(f.app, true) == BM_OK);
    BM_REQUIRE(bm_app_session_step(f.app, true) == BM_OK);
    BM_CHECK_EQ_U(bus(&f, f.bus)->n_outputs, 0);
    BM_CHECK(heard(&f, 12, 5, 0.0f) < 1e-9);

    /* What is refused changes nothing: too many, the master twice. */
    for (uint32_t i = 0; i <= BM_STRIP_OUTPUTS; i++) outs[i] = lr("dummy:0", (uint16_t)i, 0);
    BM_CHECK_EQ_I(set_outs(&f, f.bus, outs, BM_STRIP_OUTPUTS + 1), BM_ERR_FULL);
    outs[0] = outs[2] = lr("", 0, 0);
    BM_CHECK_EQ_I(set_outs(&f, f.bus, outs, 3), BM_ERR_INVALID);
    BM_CHECK_EQ_U(bus(&f, f.bus)->n_outputs, 0);
    BM_CHECK_EQ_I(set_outs(&f, 7777, outs, 1), BM_ERR_NOT_FOUND);
    /* as many as there are places */
    outs[2] = lr("dummy:0", 2, 3);
    BM_REQUIRE(set_outs(&f, f.bus, outs, BM_STRIP_OUTPUTS) == BM_OK);
    BM_CHECK_EQ_U(bus(&f, f.bus)->n_outputs, BM_STRIP_OUTPUTS);
    BM_CHECK(heard(&f, 12, 3, 1.0f) < 1e-6);
    BM_CHECK(heard(&f, 1, 1, 1.0f) < 1e-6);
    bfix_close(&f);
}

BM_TEST(the_master_plays_on_its_further_outputs)
{
    bfix f;
    BM_REQUIRE(bfix_open(&f, true, false));
    bm_output_ref outs[BM_STRIP_OUTPUTS + 1];
    outs[0] = lr("dummy:0", 0, 1);
    outs[1] = lr("dummy:0", 2, 3);
    outs[2] = lr("dummy:0", 5, 4);
    /* set while the engine is stopped: there when it starts */
    BM_REQUIRE(bm_app_master_set_outputs(f.app, outs, 2) == BM_OK);
    BM_REQUIRE(bm_app_engine_start(f.app) == BM_OK);
    BM_REQUIRE(set_param(&f, BM_STRIP_TRACK, f.track, BM_PARAM_PAN, 0, -1.0f) == BM_OK);
    BM_CHECK(heard(&f, 12, 0, 1.0f) < 1e-6);
    BM_CHECK(heard(&f, 1, 2, 1.0f) < 1e-6);
    BM_CHECK(heard(&f, 1, 1, 0.0f) < 1e-9);
    BM_CHECK(heard(&f, 1, 3, 0.0f) < 1e-9);

    /* a third one, its sides crossed; the master's fader is in all */
    BM_REQUIRE(bm_app_master_set_outputs(f.app, outs, 3) == BM_OK);
    bm_app_get_model(f.app, f.model);
    BM_CHECK_EQ_U(f.model->master.n_outputs, 3);
    BM_CHECK_EQ_U(f.model->master.outputs[2].left, 5);
    BM_REQUIRE(set_param(&f, BM_STRIP_MASTER, 0, BM_PARAM_GAIN, 0, -6.0206f) == BM_OK);
    BM_CHECK(heard(&f, 12, 5, 0.5f) < 1e-5);
    BM_CHECK(heard(&f, 1, 2, 0.5f) < 1e-5);
    BM_CHECK(heard(&f, 1, 0, 0.5f) < 1e-5);
    BM_CHECK(heard(&f, 1, 4, 0.0f) < 1e-9);
    BM_REQUIRE(set_param(&f, BM_STRIP_MASTER, 0, BM_PARAM_GAIN, 0, 0.0f) == BM_OK);
    heard(&f, 12, 0, 1.0f);

    /* the second goes: the first and third do not move */
    bm_output_ref keep2[2] = { outs[0], outs[2] };
    BM_REQUIRE(bm_app_master_set_outputs(f.app, keep2, 2) == BM_OK);
    for (int i = 0; i < 8; i++) {
        BM_CHECK(heard(&f, 1, 5, 1.0f) < 1e-6);
        BM_CHECK(heard(&f, 0, 0, 1.0f) < 1e-6);
    }
    BM_CHECK(heard(&f, 12, 2, 0.0f) < 1e-9);

    /* a bus on a direct out is not in them: they are the master */
    BM_REQUIRE(set_out(&f, f.bus, "dummy:0", 2) == BM_OK);
    BM_CHECK(heard(&f, 12, 5, 0.0f) < 1e-9);
    BM_CHECK(heard(&f, 1, 2, 1.0f) < 1e-6);
    BM_REQUIRE(set_out(&f, f.bus, NULL, 0) == BM_OK);

    /* undo, redo */
    BM_REQUIRE(bm_app_session_step(f.app, false) == BM_OK);     /* the bus on the master */
    BM_REQUIRE(bm_app_session_step(f.app, false) == BM_OK);     /* the bus on its direct out */
    BM_REQUIRE(bm_app_session_step(f.app, false) == BM_OK);     /* two outputs -> back to three */
    bm_app_get_model(f.app, f.model);
    BM_CHECK_EQ_U(f.model->master.n_outputs, 3);
    BM_CHECK(heard(&f, 12, 2, 1.0f) < 1e-6);
    BM_CHECK(heard(&f, 1, 5, 1.0f) < 1e-6);
    BM_REQUIRE(bm_app_session_step(f.app, true) == BM_OK);
    BM_CHECK(heard(&f, 12, 2, 0.0f) < 1e-9);

    /* refused: no device, too many (> BM_STRIP_OUTPUTS) */
    bm_output_ref bad[BM_STRIP_OUTPUTS + 1];
    bad[0] = lr("", 0, 0);
    BM_CHECK_EQ_I(bm_app_master_set_outputs(f.app, bad, 1), BM_ERR_INVALID);
    for (uint32_t i = 0; i <= BM_STRIP_OUTPUTS; i++) bad[i] = lr("dummy:0", (uint16_t)i, 0);
    BM_CHECK_EQ_I(bm_app_master_set_outputs(f.app, bad, BM_STRIP_OUTPUTS + 1), BM_ERR_FULL);
    /* exactly BM_STRIP_OUTPUTS (4) is allowed */
    BM_CHECK_EQ_I(bm_app_master_set_outputs(f.app, bad, BM_STRIP_OUTPUTS), BM_OK);
    bm_app_get_model(f.app, f.model);
    BM_CHECK_EQ_U(f.model->master.n_outputs, BM_STRIP_OUTPUTS);
    /* none again: master plays nowhere */
    BM_REQUIRE(bm_app_master_set_outputs(f.app, NULL, 0) == BM_OK);
    BM_CHECK(heard(&f, 12, 5, 0.0f) < 1e-9);
    BM_CHECK(heard(&f, 1, 0, 0.0f) < 1e-9);
    bfix_close(&f);
}

/* ------------------------------------------------------------------------
 * Send bus or mix bus
 * --------------------------------------------------------------------- */

static const bm_track_model *track(bfix *f)
{
    bm_app_get_model(f->app, f->model);
    const int i = bm_model_find_track(f->model, f->track);
    return i >= 0 ? &f->model->tracks[i] : NULL;
}

BM_TEST(a_mix_bus_takes_main_outputs_and_no_sends)
{
    bfix f;
    BM_REQUIRE(bfix_open(&f, true, true));
    const uint16_t slot = bus(&f, f.bus)->slot;
    BM_CHECK_EQ_U(bus(&f, f.bus)->role, BM_BUS_ROLE_BUS);
    BM_CHECK(heard(&f, 12, 0, SQ) < 1e-6);                 /* through its send */

    /* A mix bus: the send into it is gone, and cannot be set. */
    BM_REQUIRE(set_role(&f, f.bus, BM_BUS_ROLE_MIX) == BM_OK);
    BM_CHECK_EQ_U(bus(&f, f.bus)->role, BM_BUS_ROLE_MIX);
    BM_CHECK(track(&f)->sends[slot].level_db == BM_GAIN_MIN_DB);
    BM_CHECK_EQ_I(set_param(&f, BM_STRIP_TRACK, f.track, BM_PARAM_SEND, f.bus, 0.0f), BM_ERR_INVALID);
    BM_CHECK(heard(&f, 12, 0, 0.0f) < 1e-9);
    BM_CHECK_EQ_I(set_role(&f, f.bus, BM_BUS_ROLE_MIX), BM_OK);          /* again: nothing */

    /* The track's main output goes to the master until it is sent there. */
    BM_REQUIRE(set_param(&f, BM_STRIP_TRACK, f.track, BM_PARAM_TO_MASTER, 0, 1.0f) == BM_OK);
    BM_REQUIRE(set_param(&f, BM_STRIP_BUS, f.bus, BM_PARAM_GAIN, 0, -6.0206f) == BM_OK);
    BM_CHECK_EQ_U(track(&f)->group_id, 0);
    BM_CHECK(heard(&f, 12, 0, SQ) < 1e-6);
    BM_REQUIRE(bm_app_group_assign(f.app, f.bus, &f.track, 1) == BM_OK);
    BM_CHECK_EQ_U(track(&f)->group_id, f.bus);
    BM_CHECK(heard(&f, 12, 0, 0.5f * SQ) < 1e-5);          /* through the bus's fader */
    /* ... wherever the bus plays */
    BM_REQUIRE(set_out(&f, f.bus, "dummy:0", 2) == BM_OK);
    BM_CHECK(heard(&f, 12, 2, 0.5f * SQ) < 1e-5);
    BM_CHECK(heard(&f, 1, 0, 0.0f) < 1e-9);

    /* A send bus again: its tracks are back on the master, nothing sends. */
    BM_REQUIRE(set_role(&f, f.bus, BM_BUS_ROLE_BUS) == BM_OK);
    BM_CHECK_EQ_U(bus(&f, f.bus)->role, BM_BUS_ROLE_BUS);
    BM_CHECK_EQ_U(track(&f)->group_id, 0);
    BM_CHECK(heard(&f, 12, 0, SQ) < 1e-6);
    BM_CHECK(heard(&f, 1, 2, 0.0f) < 1e-9);
    BM_CHECK_EQ_I(bm_app_group_assign(f.app, f.bus, &f.track, 1), BM_ERR_INVALID);
    BM_CHECK_EQ_I(set_param(&f, BM_STRIP_TRACK, f.track, BM_PARAM_SEND, f.bus, -6.0206f), BM_OK);
    BM_CHECK(heard(&f, 12, 2, 0.25f * SQ) < 1e-5);         /* send -6 dB, bus -6 dB */

    /* Undo: the send off, then the mix bus with its track; redo. */
    BM_REQUIRE(bm_app_session_step(f.app, false) == BM_OK);
    BM_REQUIRE(bm_app_session_step(f.app, false) == BM_OK);
    BM_CHECK_EQ_U(bus(&f, f.bus)->role, BM_BUS_ROLE_MIX);
    BM_CHECK_EQ_U(track(&f)->group_id, f.bus);
    BM_CHECK(heard(&f, 12, 2, 0.5f * SQ) < 1e-5);
    BM_CHECK(heard(&f, 1, 0, 0.0f) < 1e-9);
    BM_REQUIRE(bm_app_session_step(f.app, true) == BM_OK);
    BM_CHECK_EQ_U(bus(&f, f.bus)->role, BM_BUS_ROLE_BUS);
    BM_CHECK(heard(&f, 12, 0, SQ) < 1e-6);
    BM_CHECK(heard(&f, 1, 2, 0.0f) < 1e-9);

    /* A group stays a group; other roles are none. */
    uint32_t group = 0;
    BM_REQUIRE(bm_app_group_create(f.app, NULL, NULL, 0, &group) == BM_OK);
    BM_CHECK_EQ_I(set_role(&f, group, BM_BUS_ROLE_MIX), BM_ERR_INVALID);
    BM_CHECK_EQ_I(set_role(&f, group, BM_BUS_ROLE_BUS), BM_ERR_INVALID);
    BM_CHECK_EQ_U(bus(&f, group)->role, BM_BUS_ROLE_GROUP);
    BM_CHECK_EQ_I(set_role(&f, f.bus, BM_BUS_ROLE_GROUP), BM_ERR_INVALID);
    BM_CHECK_EQ_I(set_role(&f, 7777, BM_BUS_ROLE_MIX), BM_ERR_NOT_FOUND);
    /* a name and a role in one call: both or neither */
    bm_bus_change c;
    memset(&c, 0, sizeof c);
    c.name = "Nope";
    c.role = BM_BUS_ROLE_MIX;
    BM_CHECK_EQ_I(bm_app_bus_change(f.app, group, &c), BM_ERR_INVALID);
    BM_CHECK(strcmp(bus(&f, group)->name, "Nope") != 0);
    BM_CHECK_EQ_I(bm_app_bus_change(f.app, f.bus, &c), BM_OK);
    BM_CHECK_STR(bus(&f, f.bus)->name, "Nope");
    BM_CHECK_EQ_U(bus(&f, f.bus)->role, BM_BUS_ROLE_MIX);
    bfix_close(&f);
}

BM_TEST(a_restart_of_the_engine_keeps_width_and_direct_out)
{
    bfix f;
    BM_REQUIRE(bfix_open(&f, false, false));
    BM_REQUIRE(bm_app_bus_configure(f.app, f.bus, NULL, 1, NULL) == BM_OK);
    BM_REQUIRE(set_out(&f, f.bus, "dummy:0", 5) == BM_OK);
    BM_REQUIRE(bm_app_engine_start(f.app) == BM_OK);
    BM_CHECK(heard(&f, 12, 5, 1.0f) < 1e-6);
    BM_CHECK(heard(&f, 1, 0, 0.0f) < 1e-9);
    bfix_close(&f);
}

BM_TEST(a_bus_that_changes_its_width_gets_its_effects_made_again)
{
    bfix f;
    BM_REQUIRE(bfix_open(&f, false, true));
    const bm_fx_desc *d = ti_type(0);
    BM_REQUIRE(d != NULL);
    BM_REQUIRE(bm_app_insert_set(f.app, BM_STRIP_BUS, f.bus, 0, d->type) == BM_OK);
    BM_REQUIRE(bm_app_insert_set(f.app, BM_STRIP_BUS, f.bus, 1, d->type) == BM_OK);
    heard(&f, 4, 0, 0.0f);
    BM_CHECK_EQ_U(atomic_load(&f.c.created), 2);
    BM_CHECK_EQ_U(atomic_load(&f.c.channels_seen), 1u << 2);

    BM_REQUIRE(bm_app_bus_configure(f.app, f.bus, NULL, 1, NULL) == BM_OK);
    BM_CHECK_EQ_U(atomic_load(&f.c.created), 4);
    heard(&f, 4, 0, 0.0f);
    BM_CHECK_EQ_U(ti_alive(&f.c), 2);                    /* the stereo ones are gone */
    BM_CHECK_EQ_U(atomic_load(&f.c.channels_seen), (1u << 1) | (1u << 2));
    /* a new one on the mono bus is made for one channel */
    BM_REQUIRE(bm_app_insert_set(f.app, BM_STRIP_BUS, f.bus, 2, d->type) == BM_OK);
    heard(&f, 4, 0, 0.0f);
    BM_CHECK_EQ_U(ti_alive(&f.c), 3);

    /* the same width again, a name or an output keep them */
    BM_REQUIRE(bm_app_bus_configure(f.app, f.bus, "Verb", 1, NULL) == BM_OK);
    BM_REQUIRE(set_out(&f, f.bus, "dummy:0", 2) == BM_OK);
    BM_CHECK_EQ_U(atomic_load(&f.c.created), 5);
    heard(&f, 4, 0, 0.0f);

    BM_REQUIRE(bm_app_bus_configure(f.app, f.bus, NULL, 2, NULL) == BM_OK);
    BM_CHECK_EQ_U(atomic_load(&f.c.created), 8);
    heard(&f, 4, 0, 0.0f);
    BM_CHECK_EQ_U(ti_alive(&f.c), 3);
    BM_CHECK_EQ_U(atomic_load(&f.c.bad), 0);             /* never run on the wrong channel count */
    bfix_close(&f);
    BM_CHECK_EQ_U(ti_alive(&f.c), 0);
    BM_CHECK_EQ_U(atomic_load(&f.c.bad), 0);
}

BM_TEST_MAIN("app_buses",
             BM_CASE(a_bus_is_stereo_on_the_master_until_it_is_configured),
             BM_CASE(undo_and_redo_restore_width_and_output),
             BM_CASE(a_bus_is_configured_only_while_not_recording),
             BM_CASE(a_direct_out_plays_on_its_outputs_and_not_on_the_master),
             BM_CASE(a_mono_bus_plays_one_channel),
             BM_CASE(a_bus_plays_on_every_one_of_its_outputs),
             BM_CASE(the_master_plays_on_its_further_outputs),
             BM_CASE(a_mix_bus_takes_main_outputs_and_no_sends),
             BM_CASE(a_restart_of_the_engine_keeps_width_and_direct_out),
             BM_CASE(a_bus_that_changes_its_width_gets_its_effects_made_again))
