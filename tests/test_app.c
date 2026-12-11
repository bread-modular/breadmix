/*
 * Unit tests for the controller (bm_app.h) on the dummy backends.
 *
 * Only behaviour that stays true when later phases replace the stubs is
 * asserted here: a test must not expect BM_ERR_NOT_IMPLEMENTED.
 */
#include "bm_test.h"
#include "bm_test_util.h"

#include "breadmix/bm_app.h"
#include "breadmix/bm_audio_dummy.h"
#include "breadmix/bm_platform.h"
#include "breadmix/bm_util.h"

#include <stdatomic.h>
#include <stdlib.h>

typedef struct fixture {
    bm_audio_backend *audio;
    bm_app           *app;
    bm_model         *model;      /* scratch copy for assertions */
    uint32_t          track[4];   /* ids */
} fixture;

static bool fixture_open(fixture *f, bm_dummy_pace pace)
{
    memset(f, 0, sizeof *f);
    bm_dummy_options opt = { 0 };
    opt.pace = pace;
    opt.signal = BM_DUMMY_SIG_COUNTER;
    f->audio = bm_audio_dummy_create(&opt);
    bm_app_config cfg = { f->audio, NULL, "/nonexistent/breadmix-sessions", NULL };
    f->app = bm_app_create(&cfg);
    f->model = malloc(sizeof *f->model);
    if (!f->audio || !f->app || !f->model) return false;
    bm_app_get_model(f->app, f->model);
    f->model->settings.n_devices = 1;
    bm_strlcpy(f->model->settings.devices[0].id, "dummy:0", sizeof f->model->settings.devices[0].id);
    bm_strlcpy(f->model->settings.clock_master, "dummy:0", sizeof f->model->settings.clock_master);
    if (bm_app_set_settings(f->app, &f->model->settings) != BM_OK) return false;
    bm_app_event ev[8];
    while (bm_app_poll(f->app, ev, 8) > 0) {}
    return true;
}

static void fixture_close(fixture *f)
{
    bm_app_destroy(f->app);
    if (f->audio) f->audio->vt->destroy(f->audio);
    free(f->model);
}

static bool add_tracks(fixture *f, int n)
{
    for (int i = 0; i < n; i++) {
        bm_input_ref in = { "dummy:0", (uint16_t)i };
        if (bm_app_track_add(f->app, NULL, 1, &in, &f->track[i]) != BM_OK) return false;
    }
    return true;
}

/* Collects all pending events; returns how many of `type`. */
static int drain(fixture *f, bm_app_event_type type, bm_app_event *last)
{
    bm_app_event ev[64];
    int n, count = 0;
    while ((n = bm_app_poll(f->app, ev, 64)) > 0)
        for (int i = 0; i < n; i++)
            if (ev[i].type == type) {
                count++;
                if (last) *last = ev[i];
            }
    return count;
}

BM_TEST(app_create)
{
    BM_CHECK(bm_app_create(NULL) == NULL);
    bm_app_config none = { NULL, NULL, NULL, NULL };
    BM_CHECK(bm_app_create(&none) == NULL);
    bm_app_destroy(NULL);

    fixture f;
    BM_REQUIRE(fixture_open(&f, BM_DUMMY_PACE_MANUAL));
    char root[BM_PATH_LEN];
    bm_app_get_sessions_root(f.app, root, sizeof root);
    BM_CHECK_STR(root, "/nonexistent/breadmix-sessions");
    BM_CHECK(!bm_app_engine_running(f.app));

    bm_app_get_model(f.app, f.model);
    BM_CHECK_EQ_U(f.model->n_tracks, 0);
    BM_CHECK_EQ_U(f.model->n_buses, BM_DEFAULT_BUSES);

    bm_audio_device_info dev[4];
    BM_CHECK_EQ_I(bm_app_list_audio_devices(f.app, dev, 4), 1);
    BM_CHECK_STR(dev[0].id, "dummy:0");
    bm_midi_port_info ports[4];
    BM_CHECK_EQ_I(bm_app_list_midi_ports(f.app, ports, 4), 0);   /* no MIDI backend given */

    bm_app_event ev;
    BM_CHECK_EQ_I(bm_app_poll(f.app, &ev, 1), 0);
    bm_meter_snapshot sn;
    BM_CHECK(!bm_app_read_meters(f.app, &sn));
    fixture_close(&f);

    /* Default sessions root: under the home directory. */
    bm_audio_backend *audio = bm_audio_dummy_create(NULL);
    bm_app_config dflt = { audio, NULL, NULL, NULL };
    bm_app *app = bm_app_create(&dflt);
    BM_REQUIRE(app != NULL);
    bm_app_get_sessions_root(app, root, sizeof root);
    BM_CHECK(strstr(root, "BreadMix") != NULL);
    bm_app_destroy(app);
    audio->vt->destroy(audio);
}

BM_TEST(app_params_and_events)
{
    fixture f;
    BM_REQUIRE(fixture_open(&f, BM_DUMMY_PACE_MANUAL));
    BM_REQUIRE(add_tracks(&f, 2));
    BM_CHECK_EQ_I(drain(&f, BM_APP_EVT_STATE, NULL), 2);

    bm_app_get_model(f.app, f.model);
    uint32_t bus_a = f.model->buses[0].id, bus_b = f.model->buses[1].id;
    uint8_t slot_b = (uint8_t)f.model->buses[1].slot;

    /* A fader move: the model follows and one event names it. */
    bm_app_event ev;
    BM_CHECK_EQ_I(bm_app_set_param(f.app, BM_STRIP_TRACK, f.track[1], BM_PARAM_GAIN, 0, -6.0f,
                                   BM_ORIGIN_UI, 77), BM_OK);
    BM_CHECK_EQ_I(drain(&f, BM_APP_EVT_PARAM, &ev), 1);
    BM_CHECK_EQ_U(ev.strip_kind, BM_STRIP_TRACK);
    BM_CHECK_EQ_U(ev.strip_id, f.track[1]);
    BM_CHECK_EQ_U(ev.param, BM_PARAM_GAIN);
    BM_CHECK_EQ_U(ev.origin, BM_ORIGIN_UI);
    BM_CHECK_EQ_U(ev.client, 77);
    BM_CHECK_NEAR(ev.value, -6.0, 0);
    bm_app_get_model(f.app, f.model);
    BM_CHECK_NEAR(f.model->tracks[1].gain_db, -6.0, 0);
    BM_CHECK_NEAR(f.model->tracks[0].gain_db, 0.0, 0);

    /* The same value again changes nothing and says nothing. */
    BM_CHECK_EQ_I(bm_app_set_param(f.app, BM_STRIP_TRACK, f.track[1], BM_PARAM_GAIN, 0, -6.0f,
                                   BM_ORIGIN_MIDI, 0), BM_OK);
    BM_CHECK_EQ_I(drain(&f, BM_APP_EVT_PARAM, NULL), 0);

    /* Out of range: clamped, and the event carries what was stored. */
    BM_CHECK_EQ_I(bm_app_set_param(f.app, BM_STRIP_TRACK, f.track[0], BM_PARAM_GAIN, 0, 50.0f,
                                   BM_ORIGIN_UI, 0), BM_OK);
    BM_CHECK_EQ_I(drain(&f, BM_APP_EVT_PARAM, &ev), 1);
    BM_CHECK_NEAR(ev.value, BM_GAIN_MAX_DB, 0);

    /* A send is addressed by the bus it feeds. */
    BM_CHECK_EQ_I(bm_app_set_param(f.app, BM_STRIP_TRACK, f.track[0], BM_PARAM_SEND, bus_b,
                                   -12.0f, BM_ORIGIN_MIDI, 0), BM_OK);
    BM_CHECK_EQ_I(drain(&f, BM_APP_EVT_PARAM, &ev), 1);
    BM_CHECK_EQ_U(ev.bus_id, bus_b);
    BM_CHECK_EQ_U(ev.origin, BM_ORIGIN_MIDI);
    bm_app_get_model(f.app, f.model);
    BM_CHECK_NEAR(f.model->tracks[0].sends[slot_b].level_db, -12.0, 0);

    /* Bus and master strips. */
    BM_CHECK_EQ_I(bm_app_set_param(f.app, BM_STRIP_BUS, bus_a, BM_PARAM_MUTE, 0, 1.0f,
                                   BM_ORIGIN_UI, 0), BM_OK);
    BM_CHECK_EQ_I(bm_app_set_param(f.app, BM_STRIP_MASTER, 12345, BM_PARAM_GAIN, 0, -2.0f,
                                   BM_ORIGIN_UI, 0), BM_OK);
    BM_CHECK_EQ_I(drain(&f, BM_APP_EVT_PARAM, &ev), 2);
    BM_CHECK_EQ_U(ev.strip_kind, BM_STRIP_MASTER);
    BM_CHECK_EQ_U(ev.strip_id, 0);                    /* the master has no id */
    bm_app_get_model(f.app, f.model);
    BM_CHECK(f.model->buses[0].mute);
    BM_CHECK_NEAR(f.model->master.gain_db, -2.0, 0);

    /* What cannot be addressed. */
    BM_CHECK_EQ_I(bm_app_set_param(f.app, BM_STRIP_TRACK, 9999, BM_PARAM_GAIN, 0, 0.0f,
                                   BM_ORIGIN_UI, 0), BM_ERR_NOT_FOUND);
    BM_CHECK_EQ_I(bm_app_set_param(f.app, BM_STRIP_TRACK, f.track[0], BM_PARAM_SEND, 9999, 0.0f,
                                   BM_ORIGIN_UI, 0), BM_ERR_NOT_FOUND);
    BM_CHECK_EQ_I(bm_app_set_param(f.app, BM_STRIP_MASTER, 0, BM_PARAM_PAN, 0, 0.0f,
                                   BM_ORIGIN_UI, 0), BM_ERR_INVALID);
    BM_CHECK_EQ_I(bm_app_set_param(f.app, BM_STRIP_BUS, bus_a, BM_PARAM_SEND, bus_b, 0.0f,
                                   BM_ORIGIN_UI, 0), BM_ERR_INVALID);
    BM_CHECK_EQ_I(bm_app_set_param(f.app, (bm_strip_kind)9, 1, BM_PARAM_GAIN, 0, 0.0f,
                                   BM_ORIGIN_UI, 0), BM_ERR_INVALID);
    BM_CHECK_EQ_I(drain(&f, BM_APP_EVT_PARAM, NULL), 0);
    fixture_close(&f);
}

BM_TEST(app_strips)
{
    fixture f;
    BM_REQUIRE(fixture_open(&f, BM_DUMMY_PACE_MANUAL));
    BM_REQUIRE(add_tracks(&f, 3));
    bm_app_get_model(f.app, f.model);
    uint32_t rev = f.model->revision;
    drain(&f, BM_APP_EVT_STATE, NULL);

    /* Rename, make stereo, move the input. */
    bm_input_ref in = { "dummy:0", 6 };
    BM_CHECK_EQ_I(bm_app_track_configure(f.app, f.track[1], "Overheads", 2, &in), BM_OK);
    BM_CHECK_EQ_I(bm_app_track_configure(f.app, 9999, "x", 0, NULL), BM_ERR_NOT_FOUND);
    BM_CHECK_EQ_I(bm_app_track_configure(f.app, f.track[1], NULL, 3, NULL), BM_ERR_INVALID);
    bm_app_get_model(f.app, f.model);
    BM_CHECK_STR(f.model->tracks[1].name, "Overheads");
    BM_CHECK_EQ_U(f.model->tracks[1].channels, 2);
    BM_CHECK_EQ_U(f.model->tracks[1].input.channel, 6);
    BM_CHECK(f.model->revision > rev);
    BM_CHECK_EQ_I(drain(&f, BM_APP_EVT_STATE, NULL), 1);

    /* Display order: third track to the front, then back to the end. */
    BM_CHECK_EQ_I(bm_app_track_move(f.app, f.track[2], 0), BM_OK);
    bm_app_get_model(f.app, f.model);
    BM_CHECK_EQ_U(f.model->tracks[0].id, f.track[2]);
    BM_CHECK_EQ_U(f.model->tracks[1].id, f.track[0]);
    BM_CHECK_EQ_U(f.model->tracks[2].id, f.track[1]);
    BM_CHECK_EQ_I(bm_app_track_move(f.app, f.track[2], 2), BM_OK);
    bm_app_get_model(f.app, f.model);
    BM_CHECK_EQ_U(f.model->tracks[0].id, f.track[0]);
    BM_CHECK_EQ_U(f.model->tracks[2].id, f.track[2]);
    BM_CHECK_EQ_I(bm_app_track_move(f.app, f.track[2], 3), BM_ERR_INVALID);
    BM_CHECK_EQ_I(bm_app_track_move(f.app, 9999, 0), BM_ERR_NOT_FOUND);

    BM_CHECK_EQ_I(bm_app_track_remove(f.app, f.track[0]), BM_OK);
    BM_CHECK_EQ_I(bm_app_track_remove(f.app, f.track[0]), BM_ERR_NOT_FOUND);
    bm_app_get_model(f.app, f.model);
    BM_CHECK_EQ_U(f.model->n_tracks, 2);

    /* Buses: a third one gives every track a third send. */
    uint32_t bus = 0;
    BM_CHECK_EQ_I(bm_app_bus_add(f.app, "Reverb", &bus), BM_OK);
    BM_CHECK_EQ_I(bm_app_bus_rename(f.app, bus, "Plate"), BM_OK);
    BM_CHECK_EQ_I(bm_app_bus_rename(f.app, bus, ""), BM_ERR_INVALID);
    BM_CHECK_EQ_I(bm_app_set_param(f.app, BM_STRIP_TRACK, f.track[1], BM_PARAM_SEND, bus, -9.0f,
                                   BM_ORIGIN_UI, 0), BM_OK);
    bm_app_get_model(f.app, f.model);
    BM_CHECK_EQ_U(f.model->n_buses, 3);
    BM_CHECK_STR(f.model->buses[2].name, "Plate");
    BM_CHECK_EQ_I(bm_app_bus_remove(f.app, bus), BM_OK);
    BM_CHECK_EQ_I(bm_app_bus_remove(f.app, bus), BM_ERR_NOT_FOUND);
    BM_CHECK_EQ_I(bm_app_set_param(f.app, BM_STRIP_TRACK, f.track[1], BM_PARAM_SEND, bus, 0.0f,
                                   BM_ORIGIN_UI, 0), BM_ERR_NOT_FOUND);
    fixture_close(&f);
}

BM_TEST(app_engine_lifecycle)
{
    fixture f;
    BM_REQUIRE(fixture_open(&f, BM_DUMMY_PACE_MANUAL));
    BM_REQUIRE(add_tracks(&f, 4));
    drain(&f, BM_APP_EVT_STATE, NULL);

    bm_status st;
    bm_app_get_status(f.app, &st);
    BM_CHECK(!st.engine_running);
    BM_CHECK_STR(st.backend, "dummy");
    BM_CHECK_EQ_U(st.armed_channels, 4);
    BM_CHECK(!st.disk_known);                         /* no session open */
    BM_CHECK(st.disk_seconds_left < 0.0);

    BM_CHECK_EQ_I(bm_app_engine_start(f.app), BM_OK);
    BM_CHECK_EQ_I(bm_app_engine_start(f.app), BM_ERR_STATE);
    BM_CHECK(bm_app_engine_running(f.app));
    BM_CHECK_EQ_I(drain(&f, BM_APP_EVT_STATE, NULL), 1);

    bm_audio_stream_info info;
    bm_app_get_stream_info(f.app, &info);
    BM_CHECK_EQ_U(info.sample_rate, 48000);
    BM_CHECK_EQ_U(info.block_frames, 256);
    BM_CHECK_EQ_U(info.n_in, 8);

    /* The whole model went to the realtime side and was taken in the first
     * block; later changes follow one by one. */
    BM_CHECK_EQ_I(bm_audio_dummy_step(f.audio, 1), 1);
    BM_CHECK_EQ_I(bm_app_set_param(f.app, BM_STRIP_TRACK, f.track[2], BM_PARAM_MUTE, 0, 1.0f,
                                   BM_ORIGIN_UI, 0), BM_OK);
    uint32_t added = 0;
    bm_input_ref in = { "dummy:0", 7 };
    BM_CHECK_EQ_I(bm_app_track_add(f.app, "Late", 1, &in, &added), BM_OK);
    BM_CHECK_EQ_I(bm_app_track_remove(f.app, f.track[0]), BM_OK);
    BM_CHECK_EQ_I(bm_audio_dummy_step(f.audio, 30), 30);

    bm_app_get_status(f.app, &st);
    BM_CHECK(st.engine_running);
    BM_CHECK_EQ_U(st.sample_rate, 48000);
    BM_CHECK_EQ_U(st.engine.frames, 31 * 256);
    BM_CHECK_EQ_U(st.engine.ctl_dropped, 0);
    BM_CHECK_EQ_U(st.engine.evt_dropped, 0);
    BM_CHECK_EQ_U(st.engine.transport_state, BM_TRANSPORT_STOPPED);
    BM_CHECK_EQ_U(st.audio.frames, 31 * 256);
    BM_CHECK_EQ_U(st.audio.n_devices, 1);

    /* Meter snapshots flow to whoever asks (30 a second: every 7th block). */
    bm_meter_snapshot sn;
    int snaps = 0;
    while (bm_app_read_meters(f.app, &sn)) snaps++;
    BM_CHECK(snaps >= 3);

    BM_CHECK_EQ_I(bm_app_engine_stop(f.app), BM_OK);
    BM_CHECK_EQ_I(bm_app_engine_stop(f.app), BM_OK);  /* harmless twice */
    BM_CHECK(!bm_app_engine_running(f.app));
    BM_CHECK(!bm_app_read_meters(f.app, &sn));
    BM_CHECK_EQ_I(bm_audio_dummy_step(f.audio, 1), BM_ERR_STATE);

    /* And up again with the same model. */
    BM_CHECK_EQ_I(bm_app_engine_start(f.app), BM_OK);
    BM_CHECK_EQ_I(bm_audio_dummy_step(f.audio, 2), 2);
    bm_app_get_status(f.app, &st);
    BM_CHECK_EQ_U(st.engine.frames, 2 * 256);
    fixture_close(&f);                                /* destroy stops the engine */
}

/* Meter snapshots come BM_METER_RATE_HZ times a second also when the block
 * size does not divide the interval (1600 frames at 48 kHz, blocks of 256). */
BM_TEST(app_meter_rate)
{
    fixture f;
    BM_REQUIRE(fixture_open(&f, BM_DUMMY_PACE_MANUAL));
    BM_REQUIRE(add_tracks(&f, 2));
    BM_CHECK_EQ_I(bm_app_engine_start(f.app), BM_OK);

    bm_meter_snapshot sn;
    int snaps = 0;
    for (int blk = 0; blk < 750; blk++) {             /* 750 * 256 = 4 s */
        BM_CHECK_EQ_I(bm_audio_dummy_step(f.audio, 1), 1);
        while (bm_app_read_meters(f.app, &sn)) snaps++;
    }
    BM_CHECK_EQ_I(snaps, 4 * (int)BM_METER_RATE_HZ);

    /* A device change is passed on to whoever polls. */
    drain(&f, BM_APP_EVT_DEVICES, NULL);
    bm_app_devices_changed(f.app);
    BM_CHECK_EQ_I(drain(&f, BM_APP_EVT_DEVICES, NULL), 1);
    fixture_close(&f);
}

BM_TEST(app_settings)
{
    fixture f;
    BM_REQUIRE(fixture_open(&f, BM_DUMMY_PACE_MANUAL));
    BM_REQUIRE(add_tracks(&f, 2));
    bm_app_get_model(f.app, f.model);
    bm_settings s = f.model->settings;

    /* Stopped: the settings are just stored. */
    s.block_frames = 128;
    s.sample_rate = 96000;
    BM_CHECK_EQ_I(bm_app_set_settings(f.app, &s), BM_OK);
    BM_CHECK_EQ_I(bm_app_engine_start(f.app), BM_OK);
    bm_audio_stream_info info;
    bm_app_get_stream_info(f.app, &info);
    BM_CHECK_EQ_U(info.block_frames, 128);
    BM_CHECK_EQ_U(info.sample_rate, 96000);

    /* Running: the engine restarts with them. */
    s.block_frames = 512;
    s.sample_rate = 48000;
    BM_CHECK_EQ_I(bm_app_set_settings(f.app, &s), BM_OK);
    BM_CHECK(bm_app_engine_running(f.app));
    bm_app_get_stream_info(f.app, &info);
    BM_CHECK_EQ_U(info.block_frames, 512);
    BM_CHECK_EQ_I(bm_audio_dummy_step(f.audio, 3), 3);

    /* An unsupported sample rate on a present card: the error comes back and
     * the engine runs on with the old settings. */
    bm_settings bad = s;
    bad.sample_rate = 12345;
    BM_CHECK_EQ_I(bm_app_set_settings(f.app, &bad), BM_ERR_UNSUPPORTED);
    BM_CHECK(bm_app_engine_running(f.app));
    bm_app_get_model(f.app, f.model);
    BM_CHECK_EQ_U(f.model->settings.n_devices, 1);
    BM_CHECK_STR(f.model->settings.devices[0].id, "dummy:0");
    BM_CHECK_EQ_U(f.model->settings.block_frames, 512);
    BM_CHECK_EQ_I(bm_audio_dummy_step(f.audio, 3), 3);

    /* A busy card: BM_ERR_BUSY and rollback. */
    bm_audio_dummy_set_flags(f.audio, 0, BM_AUDIO_DEV_BUSY);
    bad = s;
    bad.block_frames = 256;
    BM_CHECK_EQ_I(bm_app_set_settings(f.app, &bad), BM_ERR_BUSY);
    bm_audio_dummy_set_flags(f.audio, 0, 0);
    BM_CHECK_EQ_I(bm_app_engine_start(f.app), BM_OK);
    BM_CHECK(bm_app_engine_running(f.app));

    /* Invalid clock_master not in devices[], duplicate device, empty device id. */
    bad = s;
    bm_strlcpy(bad.clock_master, "dummy:9", sizeof bad.clock_master);
    BM_CHECK_EQ_I(bm_app_set_settings(f.app, &bad), BM_ERR_INVALID);
    bad = s;
    bad.n_devices = 2;
    bad.devices[1] = bad.devices[0];
    BM_CHECK_EQ_I(bm_app_set_settings(f.app, &bad), BM_ERR_INVALID);
    bad = s;
    bad.devices[0].id[0] = '\0';
    BM_CHECK_EQ_I(bm_app_set_settings(f.app, &bad), BM_ERR_INVALID);

    bad = s;
    bad.bit_depth = 20;
    BM_CHECK_EQ_I(bm_app_set_settings(f.app, &bad), BM_ERR_INVALID);
    BM_CHECK_EQ_I(bm_app_set_settings(f.app, NULL), BM_ERR_INVALID);
    fixture_close(&f);
}

/* The preconditions of transport, sessions and MIDI: the answers that do
 * not depend on which modules are implemented yet. */
BM_TEST(app_transport_preconditions)
{
    fixture f;
    BM_REQUIRE(fixture_open(&f, BM_DUMMY_PACE_MANUAL));
    BM_REQUIRE(add_tracks(&f, 2));

    bm_transport_info ti;
    bm_app_get_transport(f.app, &ti);
    BM_CHECK_EQ_U(ti.state, BM_TRANSPORT_STOPPED);
    BM_CHECK_EQ_U(ti.take, 0);
    BM_CHECK_EQ_U(ti.recording_take, 0);
    BM_CHECK_EQ_U(ti.sample_rate, 48000);
    BM_CHECK(ti.automation_replay);

    /* Engine stopped: nothing can roll. */
    BM_CHECK_EQ_I(bm_app_record(f.app), BM_ERR_STATE);
    BM_CHECK_EQ_I(bm_app_play(f.app, 0), BM_ERR_STATE);
    BM_CHECK_EQ_I(bm_app_seek(f.app, 0), BM_ERR_STATE);
    BM_CHECK_EQ_I(bm_app_take_select(f.app, 1), BM_ERR_NOT_FOUND);   /* no session, no takes */
    BM_CHECK_EQ_I(bm_app_take_delete(f.app, 1), BM_ERR_NOT_FOUND);
    BM_CHECK_EQ_I(bm_app_take_cut(f.app, 1, 0, 1, NULL, 0), BM_ERR_NOT_FOUND);
    BM_CHECK_EQ_I(bm_app_stop(f.app), BM_OK);         /* stopping is always fine */

    BM_REQUIRE(bm_app_engine_start(f.app) == BM_OK);
    BM_CHECK_EQ_I(bm_app_record(f.app), BM_ERR_STATE);       /* no session open */
    BM_CHECK_EQ_I(bm_app_play(f.app, 0), BM_ERR_NOT_FOUND);  /* no take selected */
    BM_CHECK_EQ_I(bm_app_seek(f.app, 100), BM_ERR_NOT_FOUND);
    BM_CHECK_EQ_I(bm_app_take_select(f.app, 0), BM_OK);      /* LIVE, as it was */
    drain(&f, BM_APP_EVT_TRANSPORT, NULL);
    BM_CHECK_EQ_I(bm_app_stop(f.app), BM_OK);
    BM_CHECK_EQ_I(bm_audio_dummy_step(f.audio, 2), 2);
    bm_app_get_transport(f.app, &ti);
    BM_CHECK_EQ_U(ti.state, BM_TRANSPORT_STOPPED);

    BM_CHECK_EQ_I(bm_app_set_automation_replay(f.app, false), BM_OK);
    bm_app_get_transport(f.app, &ti);
    BM_CHECK(!ti.automation_replay);
    BM_CHECK_EQ_I(drain(&f, BM_APP_EVT_TRANSPORT, NULL), 1);

    /* Sessions. */
    BM_CHECK_EQ_I(bm_app_session_save(f.app), BM_ERR_STATE);     /* none open */
    BM_CHECK_EQ_I(bm_app_session_close(f.app), BM_OK);
    BM_CHECK_EQ_I(bm_app_session_new(f.app, "", 0, 0), BM_ERR_INVALID);
    BM_CHECK_EQ_I(bm_app_session_new(f.app, "a/b", 0, 0), BM_ERR_INVALID);
    BM_CHECK_EQ_I(bm_app_session_new(f.app, "x", 48000, 20), BM_ERR_INVALID);
    BM_CHECK_EQ_I(bm_app_session_open(f.app, ""), BM_ERR_INVALID);
    BM_CHECK(bm_app_session_open(f.app, "/nonexistent/breadmix-sessions/nope") != BM_OK);
    bm_app_get_model(f.app, f.model);
    BM_CHECK(f.model->session_dir[0] == '\0');
    BM_CHECK_EQ_U(f.model->n_tracks, 2);              /* a failed open changes nothing */
    BM_CHECK(bm_app_engine_running(f.app));

    /* MIDI: this app was created without a MIDI backend. */
    BM_CHECK_EQ_I(bm_app_midi_learn(f.app, BM_STRIP_TRACK, f.track[0], BM_PARAM_GAIN, 0),
                  BM_ERR_UNSUPPORTED);
    BM_CHECK_EQ_I(bm_app_midi_learn(f.app, BM_STRIP_TRACK, 9999, BM_PARAM_GAIN, 0),
                  BM_ERR_NOT_FOUND);
    BM_CHECK_EQ_I(bm_app_midi_learn(f.app, BM_STRIP_MASTER, 0, BM_PARAM_SOLO, 0),
                  BM_ERR_INVALID);
    BM_CHECK_EQ_I(bm_app_midi_learn_cancel(f.app), BM_ERR_UNSUPPORTED);
    BM_CHECK_EQ_I(bm_app_midi_unmap(f.app, BM_STRIP_TRACK, f.track[0], BM_PARAM_GAIN, 0),
                  BM_ERR_NOT_FOUND);
    bm_midi_mapping target;
    BM_CHECK(!bm_app_midi_learning(f.app, &target));
    fixture_close(&f);
}

BM_TEST(app_with_midi_backend)
{
    bm_audio_backend *audio = bm_audio_dummy_create(NULL);
    bm_midi_backend *midi = bm_midi_backend_create("dummy");
    BM_REQUIRE(audio && midi);
    bm_app_config cfg = { audio, midi, "/nonexistent/breadmix-sessions", NULL };
    bm_app *app = bm_app_create(&cfg);
    BM_REQUIRE(app != NULL);

    bm_midi_port_info ports[4];
    BM_CHECK_EQ_I(bm_app_list_midi_ports(app, ports, 4), 2);
    BM_CHECK_STR(ports[0].id, "dummy-midi:0");
    /* Targets are checked before anything else, with or without MIDI. */
    BM_CHECK_EQ_I(bm_app_midi_learn(app, BM_STRIP_BUS, 9999, BM_PARAM_GAIN, 0), BM_ERR_NOT_FOUND);

    bm_app_destroy(app);                              /* stops MIDI before it goes */
    midi->vt->destroy(midi);
    audio->vt->destroy(audio);
}

BM_TEST(app_event_overflow)
{
    fixture f;
    BM_REQUIRE(fixture_open(&f, BM_DUMMY_PACE_MANUAL));
    BM_REQUIRE(add_tracks(&f, 1));
    drain(&f, BM_APP_EVT_STATE, NULL);

    /* A consumer that sleeps through 2000 fader moves... */
    for (int i = 0; i < 2000; i++)
        BM_CHECK_EQ_I(bm_app_set_param(f.app, BM_STRIP_TRACK, f.track[0], BM_PARAM_PAN, 0,
                                       (float)(i % 200) / 100.0f - 1.0f, BM_ORIGIN_UI, 0), BM_OK);
    /* ...is told once to read everything again. */
    bm_app_event ev[8];
    BM_CHECK_EQ_I(bm_app_poll(f.app, ev, 8), 1);
    BM_CHECK_EQ_U(ev[0].type, BM_APP_EVT_STATE);
    BM_CHECK_EQ_I(bm_app_poll(f.app, ev, 8), 0);

    /* Afterwards events flow again. */
    BM_CHECK_EQ_I(bm_app_set_param(f.app, BM_STRIP_TRACK, f.track[0], BM_PARAM_PAN, 0, 0.5f,
                                   BM_ORIGIN_UI, 0), BM_OK);
    BM_CHECK_EQ_I(bm_app_poll(f.app, ev, 8), 1);
    BM_CHECK_EQ_U(ev[0].type, BM_APP_EVT_PARAM);
    fixture_close(&f);
}

/* ---- several control threads against a running stream ------------------ */

typedef struct mover {
    bm_app  *app;
    uint32_t track;
    int      moves;
    int      failed;
    bm_origin origin;
} mover;

static void mover_thread(void *arg)
{
    mover *m = arg;
    for (int i = 0; i < m->moves; i++) {
        float db = -(float)(i % 600) / 10.0f;
        if (bm_app_set_param(m->app, BM_STRIP_TRACK, m->track, BM_PARAM_GAIN, 0, db,
                             m->origin, 0) != BM_OK)
            m->failed++;
    }
}

BM_TEST(app_many_threads)
{
    fixture f;
    BM_REQUIRE(fixture_open(&f, BM_DUMMY_PACE_FAST));
    BM_REQUIRE(add_tracks(&f, 4));
    BM_REQUIRE(bm_app_engine_start(f.app) == BM_OK);

    /* A "server" thread and a "MIDI" thread move faders while this thread
     * plays the poller, with the audio thread free-running underneath. */
    mover ui = { f.app, f.track[0], 20000, 0, BM_ORIGIN_UI };
    mover midi = { f.app, f.track[1], 20000, 0, BM_ORIGIN_MIDI };
    bm_thread *t1 = bm_thread_create("ui", BM_PRIO_NORMAL, mover_thread, &ui);
    bm_thread *t2 = bm_thread_create("midi", BM_PRIO_NORMAL, mover_thread, &midi);
    BM_REQUIRE(t1 && t2);

    bm_app_event ev[64];
    bm_meter_snapshot sn;
    bm_status st;
    bm_transport_info ti;
    int polled = 0;
    for (int i = 0; i < 200; i++) {
        polled += bm_app_poll(f.app, ev, 64);
        while (bm_app_read_meters(f.app, &sn)) {
        }
        bm_app_get_status(f.app, &st);
        bm_app_get_transport(f.app, &ti);
        bm_sleep_ns(200 * 1000);
    }
    bm_thread_join(t1);
    bm_thread_join(t2);
    while (bm_app_poll(f.app, ev, 64) > 0) polled++;

    BM_CHECK_EQ_I(ui.failed, 0);
    BM_CHECK_EQ_I(midi.failed, 0);
    BM_CHECK(polled > 0);

    /* Let the audio thread take what is still queued, then look. */
    for (int i = 0; i < 2000; i++) {
        bm_app_get_status(f.app, &st);
        if (st.engine.blocks > 100) break;
        bm_sleep_ns(1000 * 1000);
    }
    bm_app_get_status(f.app, &st);
    BM_CHECK_EQ_U(st.engine.ctl_dropped, 0);
    BM_CHECK_EQ_U(st.engine.evt_dropped, 0);
    bm_app_get_model(f.app, f.model);
    BM_CHECK_NEAR(f.model->tracks[0].gain_db, -(float)((20000 - 1) % 600) / 10.0f, 1e-4);
    BM_CHECK_NEAR(f.model->tracks[1].gain_db, -(float)((20000 - 1) % 600) / 10.0f, 1e-4);
    fixture_close(&f);
}

/* The sessions folder chosen at run time: checked, announced, remembered
 * in root_file and found there by the next start, unless one is given. */
BM_TEST(app_sessions_root)
{
    char dir[512], a[BM_PATH_LEN], b[BM_PATH_LEN], file[BM_PATH_LEN], root[BM_PATH_LEN];
    BM_REQUIRE(bm_test_tmpdir(dir, sizeof dir, "approot"));
    BM_REQUIRE(bm_path_join(a, sizeof a, dir, "a") && bm_path_join(b, sizeof b, dir, "b"));
    BM_REQUIRE(bm_path_join(file, sizeof file, dir, "config/breadmix/sessions-root"));
    BM_REQUIRE(bm_fs_mkdir_p(a) == BM_OK && bm_fs_mkdir_p(b) == BM_OK);

    bm_audio_backend *audio = bm_audio_dummy_create(NULL);
    bm_app_config cfg = { audio, NULL, a, file };
    bm_app *app = bm_app_create(&cfg);
    BM_REQUIRE(app != NULL);
    bm_app_event ev[8];
    while (bm_app_poll(app, ev, 8) > 0) {}

    BM_CHECK_EQ_I(bm_app_set_sessions_root(app, "relative"), BM_ERR_INVALID);
    BM_CHECK_EQ_I(bm_app_set_sessions_root(app, NULL), BM_ERR_INVALID);
    char missing[BM_PATH_LEN];
    BM_REQUIRE(bm_path_join(missing, sizeof missing, dir, "missing"));
    BM_CHECK_EQ_I(bm_app_set_sessions_root(app, missing), BM_ERR_NOT_FOUND);
    bm_app_get_sessions_root(app, root, sizeof root);
    BM_CHECK_STR(root, a);
    BM_CHECK_EQ_I(bm_app_poll(app, ev, 8), 0);

    char slashed[BM_PATH_LEN + 2];
    snprintf(slashed, sizeof slashed, "%s//", b);
    BM_CHECK_EQ_I(bm_app_set_sessions_root(app, slashed), BM_OK);
    bm_app_get_sessions_root(app, root, sizeof root);
    BM_CHECK_STR(root, b);
    BM_CHECK_EQ_I(bm_app_poll(app, ev, 8), 1);
    BM_CHECK_EQ_I(ev[0].type, BM_APP_EVT_STATE);

    /* A bare name goes there now. */
    BM_CHECK_EQ_I(bm_app_session_new(app, "s", 0, 0), BM_OK);
    char made[BM_PATH_LEN];
    bm_fs_info info;
    BM_REQUIRE(bm_path_join(made, sizeof made, b, "s/session.json"));
    BM_CHECK_EQ_I(bm_fs_stat(made, &info), BM_OK);
    bm_app_destroy(app);

    /* Without --sessions the next start takes the remembered one ... */
    cfg.sessions_root = NULL;
    app = bm_app_create(&cfg);
    BM_REQUIRE(app != NULL);
    bm_app_get_sessions_root(app, root, sizeof root);
    BM_CHECK_STR(root, b);
    bm_app_destroy(app);
    /* ... and with it, the one given. */
    cfg.sessions_root = a;
    app = bm_app_create(&cfg);
    BM_REQUIRE(app != NULL);
    bm_app_get_sessions_root(app, root, sizeof root);
    BM_CHECK_STR(root, a);

    /* A root_file that cannot be written: a notice, and the root changes. */
    bm_app_destroy(app);
    char blocked[BM_PATH_LEN];
    BM_REQUIRE(bm_path_join(blocked, sizeof blocked, made, "x"));   /* under a file */
    cfg.root_file = blocked;
    app = bm_app_create(&cfg);
    BM_REQUIRE(app != NULL);
    while (bm_app_poll(app, ev, 8) > 0) {}
    bm_log_set_level(BM_LOG_ERROR);
    BM_CHECK_EQ_I(bm_app_set_sessions_root(app, b), BM_OK);
    bm_log_set_level(BM_LOG_INFO);
    int n = bm_app_poll(app, ev, 8), notices = 0;
    for (int i = 0; i < n; i++) notices += ev[i].type == BM_APP_EVT_NOTICE;
    BM_CHECK_EQ_I(notices, 1);
    bm_app_get_sessions_root(app, root, sizeof root);
    BM_CHECK_STR(root, b);
    bm_app_destroy(app);
    audio->vt->destroy(audio);
    bm_test_rmtree(dir);
}

/* Engine running with no audio cards selected, selecting cards live, opening
 * a session enables the engine by default (or notices on missing cards), and
 * closing a session clears selected cards while keeping the engine running. */
BM_TEST(app_no_cards_and_session_engine_lifecycle)
{
    char dir[BM_PATH_LEN], s_ok[BM_PATH_LEN], s_bad[BM_PATH_LEN];
    BM_REQUIRE(bm_test_tmpdir(dir, sizeof dir, "app-nocards"));
    BM_REQUIRE(bm_path_join(s_ok, sizeof s_ok, dir, "ok"));
    BM_REQUIRE(bm_path_join(s_bad, sizeof s_bad, dir, "missing"));

    bm_dummy_options opt = { 0 };
    opt.pace = BM_DUMMY_PACE_MANUAL;
    opt.signal = BM_DUMMY_SIG_SINE;
    bm_audio_backend *audio = bm_audio_dummy_create(&opt);
    BM_REQUIRE(audio != NULL);
    bm_app_config cfg = { audio, NULL, dir, NULL };
    bm_app *app = bm_app_create(&cfg);
    bm_model *model = malloc(sizeof *model);
    BM_REQUIRE(app && model);

    /* Fresh app has no audio cards selected and runs on the idle clock. */
    bm_app_get_model(app, model);
    BM_CHECK_EQ_U(model->settings.n_devices, 0);
    BM_CHECK_STR(model->settings.clock_master, "");
    BM_CHECK_EQ_U(model->master.n_outputs, 0);
    BM_CHECK_EQ_I(bm_app_engine_start(app), BM_OK);
    BM_CHECK(bm_app_engine_running(app));
    bm_audio_stream_info info;
    bm_app_get_stream_info(app, &info);
    BM_CHECK_EQ_U(info.n_devices, 0);
    BM_CHECK_EQ_U(info.n_in, 0);
    BM_CHECK_EQ_U(info.n_out, 0);
    /* Dummy backend was not opened while no cards are selected. */
    BM_CHECK_EQ_I(bm_audio_dummy_step(audio, 1), BM_ERR_STATE);

    /* clock_master without any devices is invalid. */
    bm_settings bad_cm = model->settings;
    bm_strlcpy(bad_cm.clock_master, "dummy:0", sizeof bad_cm.clock_master);
    BM_CHECK_EQ_I(bm_app_set_settings(app, &bad_cm), BM_ERR_INVALID);
    BM_CHECK(bm_app_engine_running(app));

    /* Selecting an audio card switches the running engine onto it immediately
     * and auto-populates Master's default output. */
    bm_settings with_card = model->settings;
    with_card.n_devices = 1;
    bm_strlcpy(with_card.devices[0].id, "dummy:0", sizeof with_card.devices[0].id);
    bm_strlcpy(with_card.clock_master, "dummy:0", sizeof with_card.clock_master);
    BM_CHECK_EQ_I(bm_app_set_settings(app, &with_card), BM_OK);
    BM_CHECK(bm_app_engine_running(app));
    bm_app_get_stream_info(app, &info);
    BM_CHECK_EQ_U(info.n_devices, 1);
    BM_CHECK_STR(info.device_ids[0], "dummy:0");
    bm_app_get_model(app, model);
    BM_CHECK_EQ_U(model->master.n_outputs, 1);
    BM_CHECK_STR(model->master.outputs[0].device, "dummy:0");
    BM_CHECK_EQ_I(bm_audio_dummy_step(audio, 2), 2);

    /* Save a session with dummy:0, then close: closing clears selected cards
     * and leaves the engine running on the idle clock. */
    BM_REQUIRE(bm_app_session_new(app, s_ok, 48000, 24) == BM_OK);
    BM_REQUIRE(bm_app_session_close(app) == BM_OK);
    bm_app_get_model(app, model);
    BM_CHECK_STR(model->session_dir, "");
    BM_CHECK_EQ_U(model->settings.n_devices, 0);
    BM_CHECK_STR(model->settings.clock_master, "");
    BM_CHECK_EQ_U(model->master.n_outputs, 0);
    BM_CHECK(bm_app_engine_running(app));
    bm_app_get_stream_info(app, &info);
    BM_CHECK_EQ_U(info.n_devices, 0);

    /* Save a session pointing at an offline card. */
    BM_REQUIRE(bm_app_engine_stop(app) == BM_OK);
    bm_settings missing = model->settings;
    missing.n_devices = 1;
    bm_strlcpy(missing.devices[0].id, "dummy:9", sizeof missing.devices[0].id);
    bm_strlcpy(missing.clock_master, "dummy:9", sizeof missing.clock_master);
    BM_REQUIRE(bm_app_set_settings(app, &missing) == BM_OK);
    BM_REQUIRE(bm_app_session_new(app, s_bad, 48000, 24) == BM_OK);
    BM_REQUIRE(bm_app_session_close(app) == BM_OK);

    /* Opening a session whose configured card is offline falls back to the
     * software idle clock with a warning notice and marks the card offline. */
    bm_app_event ev[32];
    while (bm_app_poll(app, ev, 32) > 0) {}
    BM_REQUIRE(bm_app_session_open(app, s_bad) == BM_OK);
    BM_CHECK(bm_app_engine_running(app));
    bm_app_get_stream_info(app, &info);
    BM_CHECK_EQ_U(info.n_devices, 0);
    bm_app_engine_state es;
    bm_app_get_engine_state(app, &es);
    BM_CHECK_EQ_U(es.n_devices, 1);
    BM_CHECK_EQ_U(es.devices[0].status, BM_DEV_OFFLINE);
    BM_CHECK_STR(es.active_clock_master, "");
    int n = bm_app_poll(app, ev, 32), warn_notices = 0;
    for (int i = 0; i < n; i++)
        if (ev[i].type == BM_APP_EVT_NOTICE && ev[i].level == BM_LOG_WARN) warn_notices++;
    BM_CHECK(warn_notices >= 1);

    /* Opening s_ok opens dummy:0. */
    BM_REQUIRE(bm_app_session_open(app, s_ok) == BM_OK);
    BM_CHECK(bm_app_engine_running(app));
    bm_app_get_stream_info(app, &info);
    BM_CHECK_EQ_U(info.n_devices, 1);
    BM_CHECK_STR(info.device_ids[0], "dummy:0");
    BM_CHECK_EQ_I(bm_audio_dummy_step(audio, 2), 2);

    /* Stopping explicitly, then opening s_ok again also enables it by default. */
    BM_REQUIRE(bm_app_engine_stop(app) == BM_OK);
    BM_CHECK(!bm_app_engine_running(app));
    BM_REQUIRE(bm_app_session_open(app, s_ok) == BM_OK);
    BM_CHECK(bm_app_engine_running(app));

    /* Deselecting all cards keeps the engine running with 0 devices. */
    bm_settings empty = with_card;
    empty.n_devices = 0;
    empty.clock_master[0] = '\0';
    BM_CHECK_EQ_I(bm_app_set_settings(app, &empty), BM_OK);
    BM_CHECK(bm_app_engine_running(app));
    bm_app_get_stream_info(app, &info);
    BM_CHECK_EQ_U(info.n_devices, 0);

    bm_app_destroy(app);
    audio->vt->destroy(audio);
    free(model);
    bm_test_rmtree(dir);
}

/* Eurorack (preferred master, inputs + outputs) + Headphone DAC (outputs only):
 * multi-card outputs, fallback clock master when Eurorack powers off, playback
 * through Headphones while offline, deferred reconnect while playing, and
 * automatic reconnect once transport stops. */
BM_TEST(app_resilient_clock_and_reconnect)
{
    char dir[BM_PATH_LEN];
    BM_REQUIRE(bm_test_tmpdir(dir, sizeof dir, "app-resilient"));

    bm_dummy_options opt = { 0 };
    opt.pace = BM_DUMMY_PACE_MANUAL;
    opt.signal = BM_DUMMY_SIG_SINE;
    opt.n_devices = 2;
    opt.in_channels[0] = 4;       /* dummy:0 = Eurorack (4 in, 2 out) */
    opt.dev_out_channels[0] = 2;
    opt.in_channels[1] = 0;       /* dummy:1 = Headphones DAC (0 in, 2 out) */
    opt.dev_out_channels[1] = 2;
    opt.capture_frames = 4096;
    bm_audio_backend *audio = bm_audio_dummy_create(&opt);
    BM_REQUIRE(audio != NULL);

    bm_app_config cfg = { audio, NULL, dir, NULL };
    bm_app *app = bm_app_create(&cfg);
    bm_model *model = malloc(sizeof *model);
    BM_REQUIRE(app && model);

    /* Configure both interfaces with Eurorack as preferred clock master. */
    bm_app_get_model(app, model);
    bm_settings set = model->settings;
    set.n_devices = 2;
    bm_strlcpy(set.devices[0].id, "dummy:0", sizeof set.devices[0].id);
    bm_strlcpy(set.devices[1].id, "dummy:1", sizeof set.devices[1].id);
    bm_strlcpy(set.clock_master, "dummy:0", sizeof set.clock_master);
    BM_REQUIRE(bm_app_set_settings(app, &set) == BM_OK);

    /* Route Master to Headphones DAC (dummy:1) outputs 0+1. */
    bm_output_ref hp = { 0 };
    BM_REQUIRE(bm_output_ref_set_lr(&hp, "dummy:1", 0, 1));
    BM_REQUIRE(bm_app_master_set_outputs(app, &hp, 1) == BM_OK);

    /* Add a track on Eurorack input 0, create a session, and start the engine. */
    bm_input_ref in = { "dummy:0", 0 };
    uint32_t track_id = 0;
    BM_REQUIRE(bm_app_track_add(app, "Modular", 1, &in, &track_id) == BM_OK);
    BM_REQUIRE(bm_app_session_new(app, "jam", 48000, 24) == BM_OK);
    BM_REQUIRE(bm_app_engine_start(app) == BM_OK);

    bm_audio_stream_info info;
    bm_app_engine_state es;
    bm_app_get_stream_info(app, &info);
    bm_app_get_engine_state(app, &es);
    BM_CHECK_EQ_U(info.n_devices, 2);
    BM_CHECK_EQ_U(info.n_out, 4);
    BM_CHECK_STR(es.active_clock_master, "dummy:0");
    BM_CHECK_EQ_U(es.devices[0].status, BM_DEV_ACTIVE);
    BM_CHECK_EQ_U(es.devices[0].role, BM_DEV_ROLE_MASTER);
    BM_CHECK_EQ_U(es.devices[1].status, BM_DEV_ACTIVE);
    BM_CHECK_EQ_U(es.devices[1].role, BM_DEV_ROLE_EXTRA);
    BM_CHECK_EQ_U(es.devices[1].open_out, 2);

    /* Live audio from Eurorack plays through Headphones DAC (flat channels 2+3). */
    BM_CHECK_EQ_I(bm_audio_dummy_step(audio, 16), 16);
    BM_CHECK(bm_audio_dummy_output_peak(audio, 0) == 0.0f);
    BM_CHECK(bm_audio_dummy_output_peak(audio, 2) > 0.1f);
    BM_CHECK(bm_audio_dummy_output_peak(audio, 3) > 0.1f);

    /* Record a short take on Eurorack, then stop. */
    BM_REQUIRE(bm_app_record(app) == BM_OK);
    bm_app_event ev[32];
    for (int i = 0; i < 16; i++) {
        BM_CHECK_EQ_I(bm_audio_dummy_step(audio, 1), 1);
        bm_app_poll(app, ev, 32);
    }
    BM_REQUIRE(bm_app_stop(app) == BM_OK);
    for (int i = 0; i < 16; i++) {
        BM_CHECK_EQ_I(bm_audio_dummy_step(audio, 1), 1);
        bm_app_poll(app, ev, 32);
    }
    bm_transport_info tp;
    bm_app_get_transport(app, &tp);
    BM_REQUIRE(tp.state == BM_TRANSPORT_STOPPED && tp.take == 1 && tp.take_length > 0);

    /* Eurorack powers OFF while stopped -> Headphones DAC is promoted to fallback master! */
    bm_audio_dummy_set_present(audio, 0, false);
    bm_app_devices_changed(app);
    /* Wait 110ms so watch_devices_locked polls get_stats and sees master gone. */
    bm_sleep_ns(110ull * 1000000u);
    bm_app_poll(app, ev, 32);

    bm_app_get_stream_info(app, &info);
    bm_app_get_engine_state(app, &es);
    BM_CHECK_EQ_U(info.n_devices, 1);
    BM_CHECK_STR(info.device_ids[0], "dummy:1");
    BM_CHECK_STR(es.active_clock_master, "dummy:1");
    BM_CHECK_EQ_U(es.devices[0].status, BM_DEV_OFFLINE);
    BM_CHECK_EQ_U(es.devices[1].status, BM_DEV_ACTIVE);
    BM_CHECK_EQ_U(es.devices[1].role, BM_DEV_ROLE_FALLBACK_MASTER);

    /* Play back the recorded take while Eurorack is OFF -> heard on Headphones (channels 0+1 now)! */
    BM_REQUIRE(bm_app_play(app, 0) == BM_OK);
    for (int i = 0; i < 200; i++) {
        bm_app_poll(app, ev, 32);
        bm_app_get_transport(app, &tp);
        if (tp.state == BM_TRANSPORT_PLAYING) break;
        BM_CHECK_EQ_I(bm_audio_dummy_step(audio, 1), 1);
        bm_sleep_ns(1000000u);
    }
    BM_REQUIRE(tp.state == BM_TRANSPORT_PLAYING);
    BM_CHECK_EQ_I(bm_audio_dummy_step(audio, 10), 10);
    BM_CHECK(bm_audio_dummy_output_peak(audio, 0) > 0.1f);

    /* Eurorack turns back ON while playing -> playback is NOT interrupted; reconnect is pending! */
    bm_audio_dummy_set_present(audio, 0, true);
    bm_app_devices_changed(app);
    bm_app_poll(app, ev, 32);
    bm_app_get_engine_state(app, &es);
    BM_CHECK(es.reconnect_pending);
    BM_CHECK_STR(es.active_clock_master, "dummy:1");

    /* Stop playback -> next poll automatically reconnects Eurorack as clock master! */
    BM_REQUIRE(bm_app_stop(app) == BM_OK);
    for (int i = 0; i < 32; i++) {
        bm_app_poll(app, ev, 32);
        bm_app_get_engine_state(app, &es);
        if (!strcmp(es.active_clock_master, "dummy:0")) break;
        if (bm_audio_dummy_step(audio, 1) < 0) break;
    }
    bm_app_get_engine_state(app, &es);
    BM_CHECK(!es.reconnect_pending);
    BM_CHECK_STR(es.active_clock_master, "dummy:0");
    BM_CHECK_EQ_U(es.devices[0].status, BM_DEV_ACTIVE);
    BM_CHECK_EQ_U(es.devices[0].role, BM_DEV_ROLE_MASTER);
    BM_CHECK_EQ_U(es.devices[1].status, BM_DEV_ACTIVE);
    BM_CHECK_EQ_U(es.devices[1].role, BM_DEV_ROLE_EXTRA);

    bm_app_destroy(app);
    audio->vt->destroy(audio);
    free(model);
    bm_test_rmtree(dir);
}

BM_TEST_MAIN("app",
             BM_CASE(app_create),
             BM_CASE(app_sessions_root),
             BM_CASE(app_params_and_events),
             BM_CASE(app_strips),
             BM_CASE(app_engine_lifecycle),
             BM_CASE(app_meter_rate),
             BM_CASE(app_settings),
             BM_CASE(app_no_cards_and_session_engine_lifecycle),
             BM_CASE(app_resilient_clock_and_reconnect),
             BM_CASE(app_transport_preconditions),
             BM_CASE(app_with_midi_backend),
             BM_CASE(app_event_overflow),
             BM_CASE(app_many_threads))
