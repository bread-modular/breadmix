/*
 * test_arrange_rig.c - the arrangement view on top of the whole daemon:
 * bm_app, engine, recorder, server.  Two uses:
 *
 *   test_arrange_rig             records a take with moving faders through
 *                                bm_app and checks what /api/arrange says
 *   test_arrange_rig --serve ..  a daemon on the dummy backend for the
 *                                browser tests (tests/web/arrange.mjs)
 *
 * The automation capture is the real one.  On `main` the playback module is
 * still a stub, so no take could be selected: this file brings a STAND-IN for
 * it, as WEAK definitions.  When the real module is there and linked, its
 * functions are used, and the stand-in is to be deleted.
 */
#include "bm_test.h"
#include "bm_test_util.h"
#include "bm_test_ws.h"
#include "test_arrange_util.h"

#include "breadmix/bm_app.h"
#include "breadmix/bm_audio_dummy.h"
#include "breadmix/bm_automation.h"
#include "breadmix/bm_playback.h"
#include "breadmix/bm_rf64.h"
#include "breadmix/bm_server.h"

#include <stdatomic.h>

#define STAND_IN __attribute__((weak))

/* ------------------------------------------------------------------------
 * Playback: a position and an end, no sound
 * --------------------------------------------------------------------- */

struct bm_playback {
    atomic_uint_fast64_t length;
};

STAND_IN bm_playback *bm_playback_create(const bm_playback_config *cfg)
{
    (void)cfg;
    return calloc(1, sizeof(bm_playback));
}

STAND_IN void bm_playback_destroy(bm_playback *pb)
{
    free(pb);
}

static bool first_file(void *user, const char *name, bool is_dir)
{
    char *out = user;
    if (!is_dir && strncmp(name, "track-", 6) == 0 && strstr(name, ".wav")) {
        bm_strlcpy(out, name, 64);
        return false;
    }
    return true;
}

STAND_IN int bm_playback_open(bm_playback *pb, const char *take_dir, const bm_model *model, bm_take_info *info)
{
    char name[64] = "", path[BM_PATH_LEN];
    uint64_t frames = 0;
    bm_wav_format fmt = { 48000, 1, 24 };
    bm_rf64_reader *r = NULL;
    (void)model;
    memset(info, 0, sizeof *info);
    bm_fs_list(take_dir, first_file, name);
    if (!name[0] || !bm_path_join(path, sizeof path, take_dir, name)) return BM_ERR_NOT_FOUND;
    int rc = bm_rf64_open(&r, path, &fmt, NULL, &frames);
    if (rc != BM_OK) return rc;
    bm_rf64_reader_close(r);
    info->sample_rate = fmt.sample_rate;
    info->bit_depth = (uint8_t)fmt.bit_depth;
    info->length = frames;
    atomic_store(&pb->length, frames);
    return BM_OK;
}

STAND_IN void bm_playback_close(bm_playback *pb)
{
    atomic_store(&pb->length, 0);
}

STAND_IN int bm_playback_locate(bm_playback *pb, bm_frames_t take_frame, uint32_t epoch, bool replay)
{
    (void)pb;
    (void)take_frame;
    (void)epoch;
    (void)replay;
    return BM_OK;
}

STAND_IN void bm_playback_rt_read(bm_playback *pb, bm_playback_block *blk)
{
    blk->filled = 0;
    blk->end = blk->take_frame + blk->nframes >= atomic_load(&pb->length);
}

STAND_IN void bm_playback_get_stats(bm_playback *pb, bm_playback_stats *out)
{
    (void)pb;
    memset(out, 0, sizeof *out);
}

/* ------------------------------------------------------------------------
 * The daemon
 * --------------------------------------------------------------------- */

typedef struct daemon {
    bm_audio_backend *audio;
    bm_app           *app;
    bm_server        *server;
    uint32_t          track[BM_MAX_TRACKS];
    uint32_t          bus;
    unsigned          n_tracks;
} daemon;

static bool daemon_open(daemon *d, const char *sessions, const char *web, unsigned n_tracks, uint16_t port)
{
    memset(d, 0, sizeof *d);
    bm_platform_init();
    bm_dummy_options o;
    memset(&o, 0, sizeof o);
    o.n_devices = 1;
    o.in_channels[0] = (uint16_t)(n_tracks + 1);
    d->audio = bm_audio_dummy_create(&o);
    bm_app_config ac = { d->audio, NULL, sessions };
    d->app = bm_app_create(&ac);
    if (!d->app) return false;
    for (unsigned i = 0; i < n_tracks; i++) {
        bm_input_ref in = { "dummy:0", (uint16_t)i };
        if (bm_app_track_add(d->app, NULL, i == 2 ? 2 : 1, &in, &d->track[i]) != BM_OK) return false;
    }
    d->n_tracks = n_tracks;
    bm_model *m = malloc(sizeof *m);
    if (!m) return false;
    bm_app_get_model(d->app, m);
    d->bus = m->buses[0].id;
    free(m);
    bm_server_config sc;
    memset(&sc, 0, sizeof sc);
    sc.app = d->app;
    sc.web_root = web;
    sc.port = port;
    d->server = bm_server_create(&sc);
    return d->server && bm_app_engine_start(d->app) == BM_OK && bm_server_start(d->server) == BM_OK;
}

static void daemon_close(daemon *d)
{
    bm_server_destroy(d->server);
    bm_app_destroy(d->app);
    if (d->audio) d->audio->vt->destroy(d->audio);
}

BM_TEST(records_with_automation)
{
    char dir[BM_PATH_LEN];
    daemon d;
    bm_log_set_level(BM_LOG_ERROR);
    BM_REQUIRE(bm_test_tmpdir(dir, sizeof dir, "arrrig"));
    BM_REQUIRE(daemon_open(&d, dir, dir, 4, 0));
    const uint16_t port = bm_server_port(d.server);
    BM_CHECK_EQ_I(bm_app_session_new(d.app, "s", 48000, 24), BM_OK);
    BM_CHECK_EQ_I(bm_app_record(d.app), BM_OK);
    bool live = false, live_lane = false, live_audio = false;
    for (int i = 0; i < 150; i++) {
        bm_app_set_param(d.app, BM_STRIP_TRACK, d.track[0], BM_PARAM_GAIN, 0, -(float)(i % 50) / 2.0f, BM_ORIGIN_UI, 0);
        bm_app_set_param(d.app, BM_STRIP_TRACK, d.track[1], BM_PARAM_SEND, d.bus, -(float)(i % 30), BM_ORIGIN_MIDI, 0);
        if (i == 40) bm_app_set_param(d.app, BM_STRIP_TRACK, d.track[2], BM_PARAM_MUTE, 0, 1, BM_ORIGIN_UI, 0);
        bm_sleep_ns(20 * 1000000ull);
        if (i % 10) continue;
        tc_response r = tc_http(port, "GET", "/api/arrange", NULL);
        bm_json *v = r.body ? bm_json_parse(r.body, r.body_len, NULL, 0) : NULL;
        const bm_json *t = bm_json_at(bm_json_get(v, "takes"), 0);
        live = live || bm_json_bool(bm_json_get(t, "live"), false);
        live_audio = live_audio || bm_json_num(bm_json_get(bm_json_at(bm_json_get(t, "tracks"), 0), "frames"), 0) > 10000;
        const bm_json *l = bm_json_get(t, "lanes");
        for (size_t k = 0; k < bm_json_len(l); k++)
            live_lane = live_lane || bm_json_num(bm_json_get(bm_json_at(l, k), "n"), 0) > 5;
        bm_json_free(v);
        tc_response_free(&r);
    }
    BM_CHECK(live);
    BM_CHECK(live_audio);
    BM_CHECK(live_lane);
    BM_CHECK_EQ_I(bm_app_stop(d.app), BM_OK);
    bool done = false;
    for (int i = 0; i < 300 && !done; i++) {
        bm_sleep_ns(20 * 1000000ull);
        tc_response r = tc_http(port, "GET", "/api/arrange", NULL);
        bm_json *v = r.body ? bm_json_parse(r.body, r.body_len, NULL, 0) : NULL;
        const bm_json *t = bm_json_at(bm_json_get(v, "takes"), 0);
        const bm_json *tr = bm_json_get(t, "tracks");
        done = bm_json_len(tr) == 4 && !bm_json_bool(bm_json_get(t, "live"), true) &&
               !strcmp(bm_json_str(bm_json_get(t, "auto"), ""), "ready");
        for (size_t k = 0; k < bm_json_len(tr); k++)
            done = done && !strcmp(bm_json_str(bm_json_get(bm_json_at(tr, k), "peaks"), ""), "ready") &&
                   bm_json_num(bm_json_get(bm_json_at(tr, k), "frames"), 0) == bm_json_num(bm_json_get(t, "length"), 1);
        bm_json_free(v);
        tc_response_free(&r);
    }
    BM_CHECK(done);
    daemon_close(&d);
    bm_test_rmtree(dir);
    bm_log_set_level(BM_LOG_INFO);
}

/* --serve <port> <sessions dir> <web dir> <tracks> [session to open] */
static int serve(int argc, char **argv)
{
    daemon d;
    if (argc < 6) return 2;
    bm_platform_install_stop_handler();
    if (!daemon_open(&d, argv[3], argv[4], (unsigned)atoi(argv[5]), (uint16_t)atoi(argv[2]))) {
        fprintf(stderr, "rig: cannot start\n");
        return 1;
    }
    if (argc > 6 && bm_app_session_open(d.app, argv[6]) != BM_OK) fprintf(stderr, "rig: cannot open %s\n", argv[6]);
    printf("ready %u\n", (unsigned)bm_server_port(d.server));
    fflush(stdout);
    while (!bm_platform_stop_requested()) bm_sleep_ns(50 * 1000000ull);
    daemon_close(&d);
    return 0;
}

int main(int argc, char **argv)
{
    static const bm_test_case cases[] = { BM_CASE(records_with_automation) };
    if (argc > 1 && strcmp(argv[1], "--serve") == 0) return serve(argc, argv);
    return bm_test_run("arr-rig", cases, BM_ARRAY_LEN(cases), argc, argv);
}
