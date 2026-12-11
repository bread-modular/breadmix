/*
 * Groups over the WebSocket (docs/PROTOCOL.md 5.2.1): group_create,
 * group_assign, group_set, group_remove (and their spellings with a dot); what `state` says of them; the
 * errors a page can get.
 */
#include "bm_test.h"
#include "bm_test_util.h"
#include "bm_test_ws.h"

#include "breadmix/bm_app.h"
#include "breadmix/bm_audio_dummy.h"
#include "breadmix/bm_server.h"

#define TRACKS 4

typedef struct fixture {
    char              dir[512];
    bm_audio_backend *audio;
    bm_app           *app;
    bm_server        *server;
    uint16_t          port;
    uint32_t          track[TRACKS];
} fixture;

static bool setup(fixture *f)
{
    memset(f, 0, sizeof *f);
    bm_platform_init();
    bm_log_set_level(BM_LOG_ERROR);
    if (!bm_test_tmpdir(f->dir, sizeof f->dir, "srvgrp")) return false;
    bm_dummy_options d;
    memset(&d, 0, sizeof d);
    d.n_devices = 1;
    d.in_channels[0] = TRACKS;
    f->audio = bm_audio_dummy_create(&d);
    bm_app_config ac = { f->audio, NULL, f->dir, NULL };
    f->app = bm_app_create(&ac);
    if (!f->app) return false;
    bm_settings set = { .sample_rate = BM_DEFAULT_SAMPLE_RATE, .bit_depth = BM_DEFAULT_BIT_DEPTH,
                        .block_frames = BM_DEFAULT_BLOCK_FRAMES, .n_devices = 1,
                        .devices = { { .id = "dummy:0" } }, .clock_master = "dummy:0" };
    if (bm_app_set_settings(f->app, &set) != BM_OK) return false;
    for (int i = 0; i < TRACKS; i++) {
        bm_input_ref in = { "dummy:0", (uint16_t)i };
        if (bm_app_track_add(f->app, NULL, 1, &in, &f->track[i]) != BM_OK) return false;
    }
    if (bm_app_engine_start(f->app) != BM_OK) return false;
    bm_server_config sc;
    memset(&sc, 0, sizeof sc);
    sc.app = f->app;
    sc.web_root = f->dir;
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
    bm_test_rmtree(f->dir);
    bm_log_set_level(BM_LOG_INFO);
}

/* The entry of `id` in state.buses / state.tracks, or NULL. */
static const bm_json *strip(const bm_json *state, const char *what, double id)
{
    const bm_json *list = bm_json_get(state, what);
    for (size_t i = 0; i < bm_json_len(list); i++)
        if (tc_num(bm_json_at(list, i), "id") == id) return bm_json_at(list, i);
    return NULL;
}

BM_TEST(groups_over_the_websocket)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    tc_ws *a = tc_client(f.port), *b = tc_client(f.port);
    BM_REQUIRE(a && b);
    char msg[512];
    const double t0 = f.track[0], t1 = f.track[1], t2 = f.track[2];

    /* A fresh state says what every strip is. */
    BM_CHECK_STR(tc_result(a, "{\"op\":\"state.get\""), "ack");
    bm_json *st = tc_wait(a, "state", 2000);
    BM_REQUIRE(st != NULL);
    BM_CHECK_STR(tc_str(st, "buses.0.role"), "return");
    BM_CHECK_EQ_I((int)tc_num(st, "tracks.0.group_id"), 0);
    BM_CHECK_EQ_U(bm_json_len(tc_path(st, "tracks.0.sends")), 2);
    const double bus1 = tc_num(st, "buses.0.id");
    bm_json_free(st);

    /* group_create with the selected tracks: the id in the ack, a state to
     * every page. */
    snprintf(msg, sizeof msg, "{\"op\":\"group_create\",\"name\":\"Drums\",\"tracks\":[%u,%u]",
             (unsigned)t0, (unsigned)t1);
    bm_json *ack = tc_ask(a, msg);
    BM_REQUIRE(ack && !strcmp(tc_op(ack), "ack"));
    const double g = tc_num(ack, "id");
    BM_CHECK(g > 0);
    bm_json_free(ack);
    st = tc_wait(b, "state", 2000);
    BM_REQUIRE(st != NULL);
    const bm_json *gs = strip(st, "buses", g);
    BM_REQUIRE(gs != NULL);
    BM_CHECK_STR(tc_str(gs, "role"), "group");
    BM_CHECK_STR(tc_str(gs, "name"), "Drums");
    BM_CHECK(tc_num(gs, "gain") == 0.0);
    BM_CHECK(tc_num(strip(st, "tracks", t0), "group_id") == g);
    BM_CHECK(tc_num(strip(st, "tracks", t1), "group_id") == g);
    BM_CHECK(tc_num(strip(st, "tracks", t2), "group_id") == 0);
    /* a send per bus that takes sends: not to the group */
    const bm_json *sends = tc_path(strip(st, "tracks", t0), "sends");
    BM_CHECK_EQ_U(bm_json_len(sends), 2);
    for (size_t i = 0; i < bm_json_len(sends); i++) BM_CHECK(tc_num(bm_json_at(sends, i), "bus") != g);
    bm_json_free(st);

    /* A group's fader is a bus's parameter; a send to it is refused. */
    snprintf(msg, sizeof msg, "{\"op\":\"param\",\"t\":\"bus\",\"id\":%u,\"p\":\"gain\",\"v\":-3",
             (unsigned)g);
    BM_CHECK_STR(tc_result(a, msg), "ack");
    bm_json *p = tc_wait(b, "param", 2000);
    BM_CHECK(p && !strcmp(tc_str(p, "t"), "bus") && tc_num(p, "id") == g && tc_num(p, "v") == -3.0);
    bm_json_free(p);
    snprintf(msg, sizeof msg,
             "{\"op\":\"param\",\"t\":\"track\",\"id\":%u,\"p\":\"send\",\"bus\":%u,\"v\":0",
             (unsigned)t0, (unsigned)g);
    BM_CHECK_STR(tc_result(a, msg), "invalid");

    /* group_assign: in, moved, out. */
    snprintf(msg, sizeof msg, "{\"op\":\"group_assign\",\"group_id\":%u,\"tracks\":[%u]", (unsigned)g,
             (unsigned)t2);
    BM_CHECK_STR(tc_result(a, msg), "ack");
    snprintf(msg, sizeof msg, "{\"op\":\"group_assign\",\"group_id\":0,\"tracks\":[%u]", (unsigned)t0);
    BM_CHECK_STR(tc_result(a, msg), "ack");
    /* null is the master too; the spelling with a dot does the same. */
    snprintf(msg, sizeof msg, "{\"op\":\"group_assign\",\"group_id\":null,\"tracks\":[%u]", (unsigned)t1);
    BM_CHECK_STR(tc_result(a, msg), "ack");
    BM_CHECK_STR(tc_result(a, "{\"op\":\"state.get\""), "ack");
    st = tc_wait(a, "state", 2000);
    BM_REQUIRE(st != NULL);
    BM_CHECK(tc_num(strip(st, "tracks", t1), "group_id") == 0);
    bm_json_free(st);
    snprintf(msg, sizeof msg, "{\"op\":\"group.assign\",\"group_id\":%u,\"tracks\":[%u]", (unsigned)g,
             (unsigned)t1);
    BM_CHECK_STR(tc_result(a, msg), "ack");
    BM_CHECK_STR(tc_result(a, "{\"op\":\"state.get\""), "ack");
    st = tc_wait(a, "state", 2000);
    BM_REQUIRE(st != NULL);
    BM_CHECK(tc_num(strip(st, "tracks", t0), "group_id") == 0);
    BM_CHECK(tc_num(strip(st, "tracks", t1), "group_id") == g);
    BM_CHECK(tc_num(strip(st, "tracks", t2), "group_id") == g);
    bm_json_free(st);

    /* group_set renames. */
    snprintf(msg, sizeof msg, "{\"op\":\"group_set\",\"id\":%u,\"name\":\"Kit\"", (unsigned)g);
    BM_CHECK_STR(tc_result(a, msg), "ack");
    st = tc_wait(a, "state", 2000);
    BM_CHECK(st && !strcmp(tc_str(strip(st, "buses", g), "name"), "Kit"));
    bm_json_free(st);

    /* Errors. */
    BM_CHECK_STR(tc_result(a, "{\"op\":\"group_create\",\"tracks\":\"all\""), "bad_request");
    BM_CHECK_STR(tc_result(a, "{\"op\":\"group_create\",\"tracks\":[1.5]"), "bad_request");
    BM_CHECK_STR(tc_result(a, "{\"op\":\"group_create\",\"tracks\":[999]"), "not_found");
    BM_CHECK_STR(tc_result(a, "{\"op\":\"group_create\",\"tracks\":[-4]"), "not_found");
    snprintf(msg, sizeof msg, "{\"op\":\"group_assign\",\"group_id\":%u", (unsigned)g);
    BM_CHECK_STR(tc_result(a, msg), "bad_request");                       /* no tracks */
    snprintf(msg, sizeof msg, "{\"op\":\"group_assign\",\"tracks\":[%u]", (unsigned)t0);
    BM_CHECK_STR(tc_result(a, msg), "bad_request");                       /* no group_id */
    snprintf(msg, sizeof msg, "{\"op\":\"group_assign\",\"group_id\":%u,\"tracks\":[%u]",
             (unsigned)bus1, (unsigned)t0);
    BM_CHECK_STR(tc_result(a, msg), "invalid");                           /* a bus */
    snprintf(msg, sizeof msg, "{\"op\":\"group_assign\",\"group_id\":777,\"tracks\":[%u]", (unsigned)t0);
    BM_CHECK_STR(tc_result(a, msg), "not_found");
    snprintf(msg, sizeof msg, "{\"op\":\"group_set\",\"id\":%u,\"name\":\"x\"", (unsigned)bus1);
    BM_CHECK_STR(tc_result(a, msg), "invalid");
    snprintf(msg, sizeof msg, "{\"op\":\"group_set\",\"id\":%u,\"name\":\"\"", (unsigned)g);
    BM_CHECK_STR(tc_result(a, msg), "invalid");
    snprintf(msg, sizeof msg, "{\"op\":\"group_remove\",\"id\":%u", (unsigned)bus1);
    BM_CHECK_STR(tc_result(a, msg), "invalid");
    BM_CHECK_STR(tc_result(a, "{\"op\":\"group_remove\",\"id\":777"), "not_found");

    /* group_remove: the strip goes, its members are on the master. */
    snprintf(msg, sizeof msg, "{\"op\":\"group_remove\",\"id\":%u", (unsigned)g);
    BM_CHECK_STR(tc_result(a, msg), "ack");
    st = tc_wait(b, "state", 2000);
    while (st && strip(st, "buses", g)) {               /* the states of the steps before */
        bm_json_free(st);
        st = tc_wait(b, "state", 2000);
    }
    BM_REQUIRE(st != NULL);
    BM_CHECK_EQ_U(bm_json_len(bm_json_get(st, "tracks")), TRACKS);
    for (int i = 0; i < TRACKS; i++) {
        char path[32];
        snprintf(path, sizeof path, "tracks.%d.group_id", i);
        BM_CHECK(tc_num(st, path) == 0);
    }
    bm_json_free(st);

    /* An empty group, and the limit shared with the buses. */
    ack = tc_ask(a, "{\"op\":\"group_create\"");
    BM_CHECK(ack && !strcmp(tc_op(ack), "ack") && tc_num(ack, "id") > g);
    bm_json_free(ack);
    for (int i = 0; i < BM_MAX_BUSES - 3; i++) BM_CHECK_STR(tc_result(a, "{\"op\":\"group_create\""), "ack");
    BM_CHECK_STR(tc_result(a, "{\"op\":\"group_create\""), "full");
    BM_CHECK_STR(tc_result(a, "{\"op\":\"bus.add\""), "full");
    tc_ws_free(a);
    tc_ws_free(b);
    teardown(&f);
}

BM_TEST_MAIN("server_groups", BM_CASE(groups_over_the_websocket))
