/*
 * The transport as two pages see it: bm_app and the server in this process,
 * dummy backend at real-time pace, two WebSocket clients.  Commands,
 * the `transport` and `takes` messages with their timeline members, and the
 * position in the meter frames (docs/PROTOCOL.md 4.4, 4.8, 5.4, 6).
 */
#include "bm_test.h"
#include "bm_test_util.h"
#include "bm_test_ws.h"
#include "test_playback_util.h"

#include "breadmix/bm_app.h"
#include "breadmix/bm_audio_dummy.h"
#include "breadmix/bm_server.h"

#define RATE 48000u

typedef struct fixture {
    char              root[BM_PATH_LEN];
    bm_audio_backend *audio;
    bm_app           *app;
    bm_server        *server;
    uint16_t          port;
    uint32_t          id[4];
} fixture;

static bool setup(fixture *f)
{
    memset(f, 0, sizeof *f);
    bm_platform_init();
    bm_log_set_level((bm_log_level)-1);
    if (!bm_test_tmpdir(f->root, sizeof f->root, "pbsrv")) return false;
    bm_dummy_options d;
    memset(&d, 0, sizeof d);
    d.signal = BM_DUMMY_SIG_SILENCE;
    f->audio = bm_audio_dummy_create(&d);
    bm_app_config ac = { f->audio, NULL, f->root, NULL };
    f->app = bm_app_create(&ac);
    if (!f->audio || !f->app) return false;
    bm_settings set = { .sample_rate = RATE, .bit_depth = 24, .block_frames = BM_DEFAULT_BLOCK_FRAMES,
                        .n_devices = 1, .devices = { { .id = "dummy:0" } }, .clock_master = "dummy:0" };
    if (bm_app_set_settings(f->app, &set) != BM_OK) return false;
    if (bm_app_session_new(f->app, "s", RATE, 24) != BM_OK) return false;
    pbt_track tracks[4];
    for (int i = 0; i < 4; i++) {
        bm_input_ref in = { "dummy:0", (uint16_t)i };
        if (bm_app_track_add(f->app, NULL, 1, &in, &f->id[i]) != BM_OK) return false;
        tracks[i] = (pbt_track){ f->id[i], 1 };
    }
    /* Two takes: 3 s and 2 s.  On the timeline the second follows the first. */
    char dir[BM_PATH_LEN], session[BM_PATH_LEN];
    if (!bm_path_join(session, sizeof session, f->root, "s")) return false;
    if (!bm_path_join(dir, sizeof dir, session, "takes/0001") ||
        !pbt_make_take(dir, 1, tracks, 4, 3 * RATE, RATE, 24, 1796259600000ll))
        return false;
    if (!bm_path_join(dir, sizeof dir, session, "takes/0002") ||
        !pbt_make_take(dir, 2, tracks, 4, 2 * RATE, RATE, 24, 1796259610000ll))
        return false;
    if (bm_app_session_save(f->app) != BM_OK || bm_app_session_open(f->app, session) != BM_OK)
        return false;
    if (!bm_app_engine_running(f->app)) return false;

    bm_server_config sc;
    memset(&sc, 0, sizeof sc);
    sc.app = f->app;
    sc.web_root = f->root;
    f->server = bm_server_create(&sc);
    if (!f->server || bm_server_start(f->server) != BM_OK) return false;
    f->port = bm_server_port(f->server);
    return f->port != 0;
}

static void teardown(fixture *f)
{
    bm_server_destroy(f->server);
    bm_app_destroy(f->app);
    if (f->audio) f->audio->vt->destroy(f->audio);
    bm_test_rmtree(f->root);
    bm_log_set_level(BM_LOG_INFO);
}

/* The next `transport` message that says `state` (and take, if not 0). */
static bm_json *wait_transport(tc_ws *w, const char *state, double take)
{
    const uint64_t end = tc_ms() + 5000;
    while (tc_ms() < end) {
        bm_json *m = tc_wait(w, "transport", 5000);
        if (!m) return NULL;
        if (!strcmp(tc_str(m, "state"), state) && (take == 0 || tc_num(m, "take") == take)) return m;
        bm_json_free(m);
    }
    return NULL;
}

typedef struct meter {
    unsigned state;
    uint64_t engine_frame, transport_frame;
} meter;

static bool next_meter(tc_ws *w, meter *out)
{
    if (!tc_ws_meters(w, 3000) || w->data_len < 36) return false;
    const uint8_t *d = w->data;
    out->state = d[2] & 3u;
    out->engine_frame = out->transport_frame = 0;
    for (int i = 7; i >= 0; i--) {
        out->engine_frame = out->engine_frame << 8 | d[16 + i];
        out->transport_frame = out->transport_frame << 8 | d[24 + i];
    }
    return true;
}

BM_TEST(two_pages_drive_the_transport)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    tc_ws *a = tc_client(f.port), *b = tc_client(f.port);
    BM_REQUIRE(a && b);

    /* The takes, with their place on the timeline. */
    BM_REQUIRE(tc_ws_text(a, "{\"op\":\"takes.get\"}"));
    bm_json *m = tc_wait(a, "takes", 5000);
    BM_REQUIRE(m != NULL);
    BM_CHECK_EQ_U(bm_json_len(bm_json_get(m, "takes")), 2);
    BM_CHECK_NEAR(tc_num(m, "takes.0.pos"), 0, 0);
    BM_CHECK_NEAR(tc_num(m, "takes.0.length"), 3 * RATE, 0);
    BM_CHECK_NEAR(tc_num(m, "takes.1.pos"), 3 * RATE, 0);
    bm_json_free(m);

    /* Opening the session selected the newest take; page A chooses take 1
     * and both pages are told, with the timeline members. */
    BM_CHECK_STR(tc_result(a, "{\"op\":\"take.select\",\"take\":1"), "ack");
    m = wait_transport(b, "stopped", 1);
    BM_REQUIRE(m != NULL);
    BM_CHECK_NEAR(tc_num(m, "frame"), 0, 0);
    BM_CHECK_NEAR(tc_num(m, "length"), 3 * RATE, 0);
    BM_CHECK_NEAR(tc_num(m, "take_start"), 0, 0);
    BM_CHECK_NEAR(tc_num(m, "timeline_end"), 5 * RATE, 0);
    bm_json_free(m);
    BM_CHECK_STR(tc_result(a, "{\"op\":\"take.select\",\"take\":99"), "not_found");

    /* A plays; B sees it, and the position in its meter frames moves on
     * with the sample clock. */
    BM_CHECK_STR(tc_result(a, "{\"op\":\"transport.play\""), "ack");
    m = wait_transport(b, "playing", 1);
    BM_REQUIRE(m != NULL);
    bm_json_free(m);
    meter prev = { 0, 0, 0 }, cur;
    int moving = 0;
    for (int i = 0; i < 40 && moving < 8; i++) {
        BM_REQUIRE(next_meter(b, &cur));
        if (cur.state == 2 && prev.state == 2) {
            /* position and sample clock advance by the same number of frames */
            BM_CHECK_EQ_U(cur.transport_frame - prev.transport_frame,
                          cur.engine_frame - prev.engine_frame);
            BM_CHECK(cur.transport_frame > prev.transport_frame);
            moving++;
        }
        prev = cur;
    }
    BM_CHECK_EQ_I(moving, 8);

    /* B seeks by timeline position into take 2 while it plays: both stay
     * "playing", now in take 2; the meter frames continue there. */
    char cmd[128];
    snprintf(cmd, sizeof cmd, "{\"op\":\"transport.seek\",\"timeline\":%u", 3 * RATE + RATE / 2);
    BM_CHECK_STR(tc_result(b, cmd), "ack");
    m = wait_transport(a, "playing", 2);
    BM_REQUIRE(m != NULL);
    BM_CHECK_NEAR(tc_num(m, "take_start"), 3 * RATE, 0);
    BM_CHECK_NEAR(tc_num(m, "length"), 2 * RATE, 0);
    bm_json_free(m);
    bool there = false;
    for (int i = 0; i < 60 && !there; i++) {
        BM_REQUIRE(next_meter(a, &cur));
        /* a frame of the old play never shows up as a position in take 2 */
        if (cur.state == 2) BM_CHECK(cur.transport_frame >= RATE / 2 && cur.transport_frame < 2 * RATE);
        there = cur.state == 2 && cur.transport_frame >= RATE / 2;
    }
    BM_CHECK(there);

    /* What a seek must name; and no recording while it plays. */
    BM_CHECK_STR(tc_result(a, "{\"op\":\"transport.seek\""), "bad_request");
    BM_CHECK_STR(tc_result(a, "{\"op\":\"transport.seek\",\"frame\":5,\"timeline\":5"), "bad_request");
    BM_CHECK_STR(tc_result(a, "{\"op\":\"transport.record\""), "state");
    BM_CHECK_STR(tc_result(a, "{\"op\":\"transport.seek\",\"frame\":4800"), "ack");

    /* Both pages press things at once; the last word is "stop". */
    BM_REQUIRE(tc_ws_text(a, "{\"op\":\"transport.seek\",\"frame\":9600}"));
    BM_REQUIRE(tc_ws_text(b, "{\"op\":\"transport.play\",\"from\":0}"));
    BM_REQUIRE(tc_ws_text(a, "{\"op\":\"take.select\",\"take\":1}"));
    /* (the daemon takes the sockets in no promised order: the stop is sent
     * when the other page's last command has been answered) */
    BM_CHECK_STR(tc_result(b, "{\"op\":\"transport.seek\",\"timeline\":100"), "ack");
    BM_CHECK_STR(tc_result(a, "{\"op\":\"transport.stop\""), "ack");
    m = wait_transport(b, "stopped", 0);
    BM_REQUIRE(m != NULL);
    bm_json_free(m);
    /* ... and it stays stopped: the meter frames say so too. */
    int stopped = 0;
    for (int i = 0; i < 20; i++) {
        BM_REQUIRE(next_meter(b, &cur));
        stopped = cur.state == 0 ? stopped + 1 : 0;
    }
    BM_CHECK(stopped >= 10);
    bm_transport_info ti;
    bm_app_get_transport(f.app, &ti);
    BM_CHECK_EQ_U(ti.state, BM_TRANSPORT_STOPPED);

    /* The status carries playback's counters. */
    m = tc_wait(a, "status", 3000);
    BM_REQUIRE(m != NULL);
    BM_CHECK_NEAR(tc_num(m, "play.underruns"), 0, 0);
    BM_CHECK_NEAR(tc_num(m, "play.read_errors"), 0, 0);
    BM_CHECK(tc_path(m, "play.underrun_frames") != NULL);
    bm_json_free(m);

    BM_CHECK(!a->bad && !b->bad);
    tc_ws_free(a);
    tc_ws_free(b);
    teardown(&f);
}

/* The loop through the protocol: one page sets it, both are told, and the
 * position in the meter frames goes round in it. */
BM_TEST(two_pages_and_a_loop)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    tc_ws *a = tc_client(f.port), *b = tc_client(f.port);
    BM_REQUIRE(a && b);
    BM_CHECK_STR(tc_result(a, "{\"op\":\"take.select\",\"take\":1"), "ack");
    bm_json *m = wait_transport(b, "stopped", 1);
    BM_REQUIRE(m != NULL);
    BM_CHECK(!bm_json_bool(bm_json_get(m, "loop"), true));
    BM_CHECK_NEAR(tc_num(m, "loop_start"), 0, 0);
    BM_CHECK_NEAR(tc_num(m, "loop_end"), 0, 0);
    bm_json_free(m);

    BM_CHECK_STR(tc_result(a, "{\"op\":\"transport.set\""), "bad_request");
    BM_CHECK_STR(tc_result(a, "{\"op\":\"transport.set\",\"loop\":1"), "bad_request");
    BM_CHECK_STR(tc_result(a, "{\"op\":\"transport.set\",\"loop\":true"), "invalid");
    BM_CHECK_STR(tc_result(a, "{\"op\":\"transport.set\",\"loop_start\":-5,\"loop_end\":9"),
                 "invalid");
    BM_CHECK_STR(tc_result(a, "{\"op\":\"transport.set\",\"loop_start\":900,\"loop_end\":800"),
                 "invalid");
    char cmd[160];
    snprintf(cmd, sizeof cmd, "{\"op\":\"transport.set\",\"loop\":true,\"loop_start\":%u,\"loop_end\":%u",
             RATE / 2, RATE);
    BM_CHECK_STR(tc_result(a, cmd), "ack");
    m = wait_transport(b, "stopped", 1);
    BM_REQUIRE(m != NULL);
    BM_CHECK(bm_json_bool(bm_json_get(m, "loop"), false));
    BM_CHECK_NEAR(tc_num(m, "loop_start"), RATE / 2, 0);
    BM_CHECK_NEAR(tc_num(m, "loop_end"), RATE, 0);
    bm_json_free(m);
    /* `automation` alone leaves the loop as it is */
    BM_CHECK_STR(tc_result(a, "{\"op\":\"transport.set\",\"automation\":true"), "ack");

    BM_CHECK_STR(tc_result(b, "{\"op\":\"transport.play\",\"from\":0"), "ack");
    meter cur;
    bool round = false;
    uint64_t prev = 0;
    for (int i = 0; i < 400 && !round; i++) {
        BM_REQUIRE(next_meter(a, &cur));
        if (cur.state != 2) continue;
        BM_CHECK(cur.transport_frame < RATE);
        if (prev > RATE * 3 / 4 && cur.transport_frame < prev) {
            BM_CHECK(cur.transport_frame >= RATE / 2);    /* came round to the loop's start */
            round = true;
        }
        prev = cur.transport_frame;
    }
    BM_CHECK(round);

    /* Switched off by the other page: both are told, the start and end stay. */
    BM_CHECK_STR(tc_result(b, "{\"op\":\"transport.set\",\"loop\":false"), "ack");
    m = wait_transport(a, "playing", 1);
    BM_REQUIRE(m != NULL);
    BM_CHECK(!bm_json_bool(bm_json_get(m, "loop"), true));
    BM_CHECK_NEAR(tc_num(m, "loop_start"), RATE / 2, 0);
    bm_json_free(m);
    BM_CHECK_STR(tc_result(a, "{\"op\":\"transport.stop\""), "ack");

    BM_CHECK(!a->bad && !b->bad);
    tc_ws_free(a);
    tc_ws_free(b);
    teardown(&f);
}

/* The layout of the arrangement view, once `undo` of take 1 is this. */
static bm_json *layout_with(uint16_t port, double undo)
{
    for (int i = 0; i < 250; i++) {
        tc_response r = tc_http(port, "GET", "/api/arrange", NULL);
        bm_json *v = r.body ? bm_json_parse(r.body, r.body_len, NULL, 0) : NULL;
        tc_response_free(&r);
        if (v && tc_num(v, "takes.0.take") == 1 && tc_num(v, "takes.0.undo") == undo) return v;
        bm_json_free(v);
        bm_sleep_ns(20 * 1000000ull);
    }
    return NULL;
}

BM_TEST(deleting)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    tc_ws *a = tc_client(f.port), *b = tc_client(f.port);
    BM_REQUIRE(a && b);
    char cmd[200];

    BM_CHECK_STR(tc_result(a, "{\"op\":\"take.cut\",\"take\":1,\"from\":0"), "bad_request");
    BM_CHECK_STR(tc_result(a, "{\"op\":\"take.cut\",\"take\":1,\"from\":0,\"to\":0"), "invalid");
    BM_CHECK_STR(tc_result(a, "{\"op\":\"take.cut\",\"take\":1,\"from\":-4,\"to\":9"), "invalid");
    BM_CHECK_STR(tc_result(a, "{\"op\":\"take.cut\",\"take\":1,\"from\":0,\"to\":9,\"tracks\":[]"), "invalid");
    BM_CHECK_STR(tc_result(a, "{\"op\":\"take.cut\",\"take\":1,\"from\":0,\"to\":9,\"tracks\":3"), "bad_request");
    BM_CHECK_STR(tc_result(a, "{\"op\":\"take.cut\",\"take\":1,\"from\":0,\"to\":9,\"tracks\":[\"x\"]"), "bad_request");
    BM_CHECK_STR(tc_result(a, "{\"op\":\"take.cut\",\"take\":1,\"from\":0,\"to\":9,\"tracks\":[999]"), "not_found");
    BM_CHECK_STR(tc_result(a, "{\"op\":\"take.cut\",\"take\":8,\"from\":0,\"to\":9"), "not_found");
    BM_CHECK_STR(tc_result(a, "{\"op\":\"take.undo\",\"take\":1"), "not_found");
    bm_json *v = layout_with(f.port, 0);
    BM_REQUIRE(v != NULL);
    BM_CHECK_EQ_U(bm_json_len(tc_path(v, "takes.0.tracks.0.cuts")), 0);
    BM_CHECK(tc_path(v, "takes.0.tracks.0.cuts") != NULL);
    bm_json_free(v);

    /* Page A deletes; page B is told, and the layout has it. */
    snprintf(cmd, sizeof cmd, "{\"op\":\"take.cut\",\"take\":1,\"from\":1000,\"to\":5000,\"tracks\":[%u,%u]",
             (unsigned)f.id[1], (unsigned)f.id[3]);
    BM_CHECK_STR(tc_result(a, cmd), "ack");
    bm_json *m = tc_wait(b, "arrange", 5000);
    BM_CHECK(m != NULL);
    bm_json_free(m);
    BM_CHECK_STR(tc_result(b, "{\"op\":\"take.cut\",\"take\":1,\"from\":4000,\"to\":99999999"), "ack");
    v = layout_with(f.port, 2);
    BM_REQUIRE(v != NULL);
    BM_CHECK_NEAR(tc_num(v, "takes.0.redo"), 0, 0);
    BM_CHECK_EQ_U(bm_json_len(tc_path(v, "takes.0.tracks.1.cuts")), 1);
    BM_CHECK_NEAR(tc_num(v, "takes.0.tracks.1.cuts.0.0"), 1000, 0);
    BM_CHECK_NEAR(tc_num(v, "takes.0.tracks.1.cuts.0.1"), 3 * RATE, 0);
    BM_CHECK_NEAR(tc_num(v, "takes.0.tracks.0.cuts.0.0"), 4000, 0);
    BM_CHECK_NEAR(tc_num(v, "takes.0.length"), 3 * RATE, 0);
    BM_CHECK_EQ_U(bm_json_len(tc_path(v, "takes.1.tracks.1.cuts")), 0);
    bm_json_free(v);
    BM_CHECK_STR(tc_result(a, "{\"op\":\"take.undo\",\"take\":1"), "ack");
    v = layout_with(f.port, 1);
    BM_REQUIRE(v != NULL);
    BM_CHECK_NEAR(tc_num(v, "takes.0.redo"), 1, 0);
    BM_CHECK_NEAR(tc_num(v, "takes.0.tracks.1.cuts.0.1"), 5000, 0);
    bm_json_free(v);
    BM_CHECK_STR(tc_result(a, "{\"op\":\"take.redo\",\"take\":1"), "ack");
    BM_CHECK_STR(tc_result(a, "{\"op\":\"take.redo\",\"take\":1"), "not_found");

    /* A whole take: not while it plays; then both pages see it go, its
     * files and its waveforms as well. */
    BM_CHECK_STR(tc_result(a, "{\"op\":\"take.select\",\"take\":1"), "ack");
    BM_CHECK_STR(tc_result(a, "{\"op\":\"transport.play\""), "ack");
    BM_CHECK_STR(tc_result(a, "{\"op\":\"take.select\",\"take\":0"), "state");
    BM_CHECK_STR(tc_result(a, "{\"op\":\"take.delete\",\"take\":1"), "state");
    BM_CHECK_STR(tc_result(a, "{\"op\":\"transport.stop\""), "ack");
    char cache[BM_PATH_LEN], take[BM_PATH_LEN];
    BM_REQUIRE(bm_path_join(cache, sizeof cache, f.root, "s/cache/peaks/0001"));
    BM_REQUIRE(bm_path_join(take, sizeof take, f.root, "s/takes/0001"));
    for (int i = 0; i < 250 && bm_fs_stat(cache, NULL) != BM_OK; i++) bm_sleep_ns(20 * 1000000ull);
    BM_CHECK_EQ_I(bm_fs_stat(cache, NULL), BM_OK);
    const char *res = "state";
    for (int i = 0; i < 100 && !strcmp(res, "state"); i++) {      /* the engine fades out first */
        bm_sleep_ns(20 * 1000000ull);
        res = tc_result(a, "{\"op\":\"take.delete\",\"take\":1");
    }
    BM_CHECK_STR(res, "ack");
    BM_CHECK_STR(tc_result(a, "{\"op\":\"take.delete\",\"take\":1"), "not_found");
    BM_CHECK_EQ_I(bm_fs_stat(take, NULL), BM_ERR_NOT_FOUND);
    for (int i = 0; i < 250 && bm_fs_stat(cache, NULL) == BM_OK; i++) bm_sleep_ns(20 * 1000000ull);
    BM_CHECK_EQ_I(bm_fs_stat(cache, NULL), BM_ERR_NOT_FOUND);
    bool gone = false;
    for (int i = 0; i < 20 && !gone && (m = tc_wait(b, "takes", 2000)) != NULL; i++) {
        gone = bm_json_len(bm_json_get(m, "takes")) == 1 && tc_num(m, "takes.0.take") == 2;
        bm_json_free(m);
    }
    BM_CHECK(gone);
    tc_ws_free(a);
    tc_ws_free(b);
    teardown(&f);
}

/* The mix of the take as two pages see it (PROTOCOL.md 4.11, 5.4). */
BM_TEST(two_pages_edit_the_take)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    tc_ws *a = tc_client(f.port), *b = tc_client(f.port);
    BM_REQUIRE(a && b);
    char cmd[160];

    BM_CHECK_STR(tc_result(a, "{\"op\":\"take.select\",\"take\":1"), "ack");
    bm_json *m = tc_wait(b, "take_mix", 3000);
    BM_REQUIRE(m != NULL);
    BM_CHECK_NEAR(tc_num(m, "take"), 1, 0);
    bm_json_free(m);

    /* An edit: the other page hears of it, the live strip stays. */
    snprintf(cmd, sizeof cmd, "{\"op\":\"take.param\",\"t\":\"track\",\"id\":%u,\"p\":\"mute\",\"v\":true",
             (unsigned)f.id[1]);
    BM_CHECK_STR(tc_result(a, cmd), "ack");
    m = tc_wait(b, "take_param", 3000);
    BM_REQUIRE(m != NULL);
    BM_CHECK_STR(tc_str(m, "t"), "track");
    BM_CHECK_NEAR(tc_num(m, "id"), f.id[1], 0);
    BM_CHECK_STR(tc_str(m, "p"), "mute");
    BM_CHECK_NEAR(tc_num(m, "v"), 1, 0);
    BM_CHECK(bm_json_bool(tc_path(m, "edited"), false));
    bm_json_free(m);
    BM_REQUIRE(tc_ws_text(b, "{\"op\":\"state.get\"}"));
    m = tc_wait(b, "state", 3000);
    BM_REQUIRE(m != NULL);
    BM_CHECK(!bm_json_bool(tc_path(m, "tracks.1.mute"), true));
    bm_json_free(m);
    m = tc_wait(b, "take_mix", 3000);
    BM_REQUIRE(m != NULL);
    BM_CHECK_EQ_U(bm_json_len(tc_path(m, "values")), 1);
    BM_CHECK_STR(tc_str(m, "values.0.p"), "mute");
    BM_CHECK(bm_json_bool(tc_path(m, "values.0.edited"), false));
    bm_json_free(m);

    /* A clamped value comes back to the sender, also the second time. */
    for (int i = 0; i < 2; i++) {
        BM_CHECK_STR(tc_result(a, "{\"op\":\"take.param\",\"t\":\"master\",\"p\":\"gain\",\"v\":99"), "ack");
        m = tc_wait(a, "take_param", 3000);
        BM_REQUIRE(m != NULL);
        BM_CHECK_STR(tc_str(m, "t"), "master");
        BM_CHECK_NEAR(tc_num(m, "v"), 12, 0);
        bm_json_free(m);
    }

    /* Taken back: one by one (everyone hears it, v is null: the take of
     * this test has no automation), and all. */
    snprintf(cmd, sizeof cmd, "{\"op\":\"take.reset\",\"t\":\"track\",\"id\":%u,\"p\":\"mute\"",
             (unsigned)f.id[1]);
    BM_CHECK_STR(tc_result(b, cmd), "ack");
    m = tc_wait(a, "take_param", 3000);
    BM_REQUIRE(m != NULL);
    BM_CHECK(tc_path(m, "v") && bm_json_typeof(tc_path(m, "v")) == BM_JSON_NULL);
    BM_CHECK(!bm_json_bool(tc_path(m, "edited"), true));
    bm_json_free(m);
    BM_CHECK_STR(tc_result(b, cmd), "not_found");
    BM_CHECK_STR(tc_result(b, "{\"op\":\"take.reset\""), "ack");
    m = tc_wait(a, "take_mix", 3000);
    BM_REQUIRE(m != NULL);
    BM_CHECK_EQ_U(bm_json_len(tc_path(m, "values")), 0);
    bm_json_free(m);

    BM_CHECK_STR(tc_result(a, "{\"op\":\"take.param\",\"t\":\"track\",\"id\":999,\"p\":\"mute\",\"v\":1"), "not_found");
    BM_CHECK_STR(tc_result(a, "{\"op\":\"take.param\",\"t\":\"master\",\"p\":\"gain\""), "bad_request");
    BM_CHECK_STR(tc_result(a, "{\"op\":\"take.param\",\"t\":\"master\",\"p\":\"solo\",\"v\":1"), "invalid");
    snprintf(cmd, sizeof cmd, "{\"op\":\"take.param\",\"t\":\"track\",\"id\":%u,\"p\":\"arm\",\"v\":1",
             (unsigned)f.id[1]);
    BM_CHECK_STR(tc_result(a, cmd), "invalid");

    BM_CHECK(!a->bad && !b->bad);
    tc_ws_free(a);
    tc_ws_free(b);
    teardown(&f);
}

BM_TEST_MAIN("pb-server", BM_CASE(two_pages_drive_the_transport), BM_CASE(two_pages_and_a_loop), BM_CASE(deleting),
             BM_CASE(two_pages_edit_the_take))
