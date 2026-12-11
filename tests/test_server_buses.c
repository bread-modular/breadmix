/*
 * Bus widths and direct outs over the WebSocket (docs/PROTOCOL.md 5.2):
 * bus.set and group_set with "channels", "output", "outputs" and "role",
 * master.set with "outputs"; what `state` says of a bus, of the master and
 * of the outputs a direct out can play on; the errors a page can get.
 */
#include "bm_test.h"
#include "bm_test_util.h"
#include "bm_test_ws.h"

#include "breadmix/bm_app.h"
#include "breadmix/bm_audio_dummy.h"
#include "breadmix/bm_server.h"

#define OUTS 6

typedef struct fixture {
    char              dir[512];
    bm_audio_backend *audio;
    bm_app           *app;
    bm_server        *server;
    uint16_t          port;
} fixture;

static bool setup(fixture *f)
{
    memset(f, 0, sizeof *f);
    bm_platform_init();
    bm_log_set_level(BM_LOG_ERROR);
    if (!bm_test_tmpdir(f->dir, sizeof f->dir, "srvbus")) return false;
    bm_dummy_options d;
    memset(&d, 0, sizeof d);
    d.n_devices = 1;
    d.in_channels[0] = 2;
    d.out_channels = OUTS;
    f->audio = bm_audio_dummy_create(&d);
    bm_app_config ac = { f->audio, NULL, f->dir, NULL };
    f->app = bm_app_create(&ac);
    if (!f->app) return false;
    bm_settings set = { .sample_rate = BM_DEFAULT_SAMPLE_RATE, .bit_depth = BM_DEFAULT_BIT_DEPTH,
                        .block_frames = BM_DEFAULT_BLOCK_FRAMES, .n_devices = 1,
                        .devices = { { .id = "dummy:0" } }, .clock_master = "dummy:0" };
    if (bm_app_set_settings(f->app, &set) != BM_OK) return false;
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

static const bm_json *bus_of(const bm_json *state, double id)
{
    const bm_json *list = bm_json_get(state, "buses");
    for (size_t i = 0; i < bm_json_len(list); i++)
        if (tc_num(bm_json_at(list, i), "id") == id) return bm_json_at(list, i);
    return NULL;
}

/* The state after a command that was acknowledged. */
static bm_json *state_after(tc_ws *w, const char *msg)
{
    const char *r = tc_result(w, msg);
    if (strcmp(r, "ack") != 0) {
        BM_CHECK_STR(r, "ack");
        return NULL;
    }
    return tc_wait(w, "state", 2000);
}

BM_TEST(width_and_output_over_the_websocket)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    tc_ws *a = tc_client(f.port), *b = tc_client(f.port);
    BM_REQUIRE(a && b);
    char msg[512];

    /* A fresh state: stereo buses on the master, and where a direct out
     * could play: the card the engine plays on, with all its outputs. */
    BM_CHECK_STR(tc_result(a, "{\"op\":\"state.get\""), "ack");
    bm_json *st = tc_wait(a, "state", 2000);
    BM_REQUIRE(st != NULL);
    BM_CHECK_EQ_I((int)tc_num(st, "buses.0.channels"), 2);
    BM_CHECK_STR(tc_str(st, "buses.0.outputs.0.device"), "");
    BM_CHECK_EQ_I((int)tc_num(st, "buses.0.outputs.0.left"), 0);
    BM_CHECK_EQ_U(bm_json_len(tc_path(st, "engine.outs")), 1);
    BM_CHECK_STR(tc_str(st, "engine.outs.0.device"), "dummy:0");
    BM_CHECK_EQ_I((int)tc_num(st, "engine.outs.0.channels"), OUTS);
    BM_CHECK(tc_str(st, "engine.outs.0.name")[0] != '\0');
    BM_CHECK_EQ_I((int)tc_num(st, "engine.outputs"), OUTS);
    const double bus1 = tc_num(st, "buses.0.id"), bus2 = tc_num(st, "buses.1.id");
    bm_json_free(st);

    /* bus.set: the width alone; every page hears of it. */
    snprintf(msg, sizeof msg, "{\"op\":\"bus.set\",\"id\":%u,\"channels\":1", (unsigned)bus1);
    st = state_after(a, msg);
    BM_REQUIRE(st != NULL);
    BM_CHECK_EQ_I((int)tc_num(bus_of(st, bus1), "channels"), 1);
    BM_CHECK_EQ_I((int)tc_num(bus_of(st, bus2), "channels"), 2);
    BM_CHECK_STR(tc_str(bus_of(st, bus1), "name"), "Bus 1");
    bm_json_free(st);
    st = tc_wait(b, "state", 2000);
    BM_CHECK(st && tc_num(bus_of(st, bus1), "channels") == 1);
    bm_json_free(st);

    /* the output alone, then all three at once */
    snprintf(msg, sizeof msg,
             "{\"op\":\"bus.set\",\"id\":%u,\"output\":{\"device\":\"dummy:0\",\"channel\":3}", (unsigned)bus1);
    st = state_after(a, msg);
    BM_REQUIRE(st != NULL);
    BM_CHECK_STR(tc_str(bus_of(st, bus1), "outputs.0.device"), "dummy:0");
    BM_CHECK_EQ_I((int)tc_num(bus_of(st, bus1), "outputs.0.left"), 3);
    BM_CHECK_EQ_I((int)tc_num(bus_of(st, bus1), "channels"), 1);
    bm_json_free(st);
    snprintf(msg, sizeof msg,
             "{\"op\":\"bus.set\",\"id\":%u,\"name\":\"Cue\",\"channels\":2,"
             "\"output\":{\"device\":\"dummy:0\",\"channel\":4}", (unsigned)bus2);
    st = state_after(a, msg);
    BM_REQUIRE(st != NULL);
    BM_CHECK_STR(tc_str(bus_of(st, bus2), "name"), "Cue");
    BM_CHECK_EQ_I((int)tc_num(bus_of(st, bus2), "outputs.0.left"), 4);
    bm_json_free(st);

    /* back to the master: an empty device, or null */
    snprintf(msg, sizeof msg, "{\"op\":\"bus.set\",\"id\":%u,\"output\":{\"device\":\"\"}", (unsigned)bus1);
    st = state_after(a, msg);
    BM_REQUIRE(st != NULL);
    BM_CHECK_STR(tc_str(bus_of(st, bus1), "outputs.0.device"), "");
    BM_CHECK_EQ_I((int)tc_num(bus_of(st, bus1), "outputs.0.left"), 0);
    bm_json_free(st);
    snprintf(msg, sizeof msg, "{\"op\":\"bus.set\",\"id\":%u,\"output\":null", (unsigned)bus2);
    st = state_after(a, msg);
    BM_CHECK(st && !strcmp(tc_str(bus_of(st, bus2), "outputs.0.device"), ""));
    bm_json_free(st);

    /* a card that is not open is kept (and silent), as a track's input is */
    snprintf(msg, sizeof msg,
             "{\"op\":\"bus.set\",\"id\":%u,\"output\":{\"device\":\"alsa:Gone:0\",\"channel\":0}", (unsigned)bus2);
    st = state_after(a, msg);
    BM_CHECK(st && !strcmp(tc_str(bus_of(st, bus2), "outputs.0.device"), "alsa:Gone:0"));
    bm_json_free(st);

    /* a name alone still renames, as before */
    snprintf(msg, sizeof msg, "{\"op\":\"bus.set\",\"id\":%u,\"name\":\"Verb\"", (unsigned)bus1);
    st = state_after(a, msg);
    BM_CHECK(st && !strcmp(tc_str(bus_of(st, bus1), "name"), "Verb") &&
             tc_num(bus_of(st, bus1), "channels") == 1);
    bm_json_free(st);

    /* a group is a bus: group_set takes the same, bus.set too */
    bm_json *ack = tc_ask(a, "{\"op\":\"group_create\",\"name\":\"Drums\"");
    BM_REQUIRE(ack && !strcmp(tc_op(ack), "ack"));
    const double g = tc_num(ack, "id");
    bm_json_free(ack);
    st = tc_wait(a, "state", 2000);
    BM_CHECK(st && tc_num(bus_of(st, g), "channels") == 2);
    bm_json_free(st);
    snprintf(msg, sizeof msg,
             "{\"op\":\"group_set\",\"id\":%u,\"channels\":1,\"output\":{\"device\":\"dummy:0\",\"channel\":5}",
             (unsigned)g);
    st = state_after(a, msg);
    BM_REQUIRE(st != NULL);
    BM_CHECK_EQ_I((int)tc_num(bus_of(st, g), "channels"), 1);
    BM_CHECK_EQ_I((int)tc_num(bus_of(st, g), "outputs.0.left"), 5);
    BM_CHECK_STR(tc_str(bus_of(st, g), "name"), "Drums");
    BM_CHECK_STR(tc_str(bus_of(st, g), "role"), "group");
    bm_json_free(st);

    /* Errors. */
    snprintf(msg, sizeof msg, "{\"op\":\"bus.set\",\"id\":%u", (unsigned)bus1);
    BM_CHECK_STR(tc_result(a, msg), "bad_request");                       /* nothing to set */
    snprintf(msg, sizeof msg, "{\"op\":\"bus.set\",\"id\":%u,\"name\":\"\"", (unsigned)bus1);
    BM_CHECK_STR(tc_result(a, msg), "invalid");
    static const char *const bad[] = {
        "\"channels\":0", "\"channels\":3", "\"channels\":\"mono\"", "\"channels\":1.5",
        "\"output\":\"master\"", "\"output\":7", "\"output\":{\"channel\":2}",
        "\"output\":{\"device\":5}", "\"output\":{\"device\":\"dummy:0\"}",
        "\"output\":{\"device\":\"dummy:0\",\"channel\":-1}",
        "\"output\":{\"device\":\"dummy:0\",\"channel\":70000}",
    };
    for (size_t i = 0; i < BM_ARRAY_LEN(bad); i++) {
        snprintf(msg, sizeof msg, "{\"op\":\"bus.set\",\"id\":%u,%s", (unsigned)bus1, bad[i]);
        const char *r = tc_result(a, msg);
        if (strcmp(r, "bad_request") != 0 && strcmp(r, "invalid") != 0) {
            BM_CHECK_STR(r, "bad_request");
            fprintf(stderr, "      for: %s\n", bad[i]);
        }
    }
    BM_CHECK_STR(tc_result(a, "{\"op\":\"bus.set\",\"id\":777,\"channels\":1"), "not_found");
    snprintf(msg, sizeof msg, "{\"op\":\"group_set\",\"id\":%u,\"channels\":1", (unsigned)bus1);
    BM_CHECK_STR(tc_result(a, msg), "invalid");                           /* a bus is no group */
    snprintf(msg, sizeof msg, "{\"op\":\"group_set\",\"id\":%u", (unsigned)g);
    BM_CHECK_STR(tc_result(a, msg), "bad_request");
    BM_CHECK_STR(tc_result(a, "{\"op\":\"group_set\",\"id\":777,\"channels\":1"), "not_found");
    /* nothing of that changed anything */
    BM_CHECK_STR(tc_result(a, "{\"op\":\"state.get\""), "ack");
    st = tc_wait(a, "state", 2000);
    BM_REQUIRE(st != NULL);
    BM_CHECK_EQ_I((int)tc_num(bus_of(st, bus1), "channels"), 1);
    BM_CHECK_STR(tc_str(bus_of(st, bus1), "name"), "Verb");
    BM_CHECK_STR(tc_str(bus_of(st, bus1), "outputs.0.device"), "");
    bm_json_free(st);

    /* With the engine stopped there is nothing a direct out could play on. */
    BM_CHECK_STR(tc_result(a, "{\"op\":\"engine.stop\""), "ack");
    BM_CHECK_STR(tc_result(a, "{\"op\":\"state.get\""), "ack");
    st = tc_wait(a, "state", 2000);
    while (st && tc_path(st, "engine.running") && bm_json_bool(tc_path(st, "engine.running"), true)) {
        bm_json_free(st);
        st = tc_wait(a, "state", 2000);
    }
    BM_REQUIRE(st != NULL);
    BM_CHECK_EQ_U(bm_json_len(tc_path(st, "engine.outs")), 0);
    BM_CHECK_STR(tc_str(bus_of(st, g), "outputs.0.device"), "dummy:0");      /* the model keeps it */
    bm_json_free(st);
    tc_ws_free(a);
    tc_ws_free(b);
    teardown(&f);
}

static const bm_json *track0(const bm_json *state)
{
    return bm_json_at(bm_json_get(state, "tracks"), 0);
}

BM_TEST(output_lists_roles_and_the_masters_outputs_over_the_websocket)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    tc_ws *a = tc_client(f.port), *b = tc_client(f.port);
    BM_REQUIRE(a && b);
    char msg[640];
    bm_json *ack = tc_ask(a, "{\"op\":\"track.add\",\"name\":\"Kick\"");
    BM_REQUIRE(ack && !strcmp(tc_op(ack), "ack"));
    const double track = tc_num(ack, "id");
    bm_json_free(ack);
    bm_json *st = tc_wait(a, "state", 2000);
    BM_REQUIRE(st != NULL);
    const double bus1 = tc_num(st, "buses.0.id"), bus2 = tc_num(st, "buses.1.id");
    /* a fresh bus: a send bus with one output, the master; the master has
     * its auto-populated default output on dummy:0 */
    BM_CHECK_STR(tc_str(st, "buses.0.role"), "return");
    BM_CHECK_EQ_U(bm_json_len(tc_path(st, "buses.0.outputs")), 1);
    BM_CHECK(bm_json_typeof(tc_path(st, "master.outputs")) == BM_JSON_ARRAY);
    BM_CHECK_EQ_U(bm_json_len(tc_path(st, "master.outputs")), 1);
    BM_CHECK_STR(tc_str(st, "master.outputs.0.device"), "dummy:0");
    BM_CHECK_EQ_U(bm_json_len(bm_json_get(track0(st), "sends")), 2);
    bm_json_free(st);

    /* Several outputs, each with any two channels; every page hears of it. */
    snprintf(msg, sizeof msg,
             "{\"op\":\"bus.set\",\"id\":%u,\"outputs\":[{\"device\":\"\"},"
             "{\"device\":\"dummy:0\",\"left\":4,\"right\":2},null,"
             "{\"device\":\"dummy:0\",\"channel\":3}]", (unsigned)bus1);
    BM_CHECK_STR(tc_result(a, msg), "invalid");                           /* the master twice */
    snprintf(msg, sizeof msg,
             "{\"op\":\"bus.set\",\"id\":%u,\"outputs\":[{\"device\":\"\"},"
             "{\"device\":\"dummy:0\",\"left\":4,\"right\":2},"
             "{\"device\":\"dummy:0\",\"channel\":3}]", (unsigned)bus1);
    st = state_after(a, msg);
    BM_REQUIRE(st != NULL);
    const bm_json *outs = bm_json_get(bus_of(st, bus1), "outputs");
    BM_CHECK_EQ_U(bm_json_len(outs), 3);
    BM_CHECK_STR(tc_str(bm_json_at(outs, 0), "device"), "");
    BM_CHECK_STR(tc_str(bm_json_at(outs, 1), "device"), "dummy:0");
    BM_CHECK_EQ_I((int)tc_num(bm_json_at(outs, 1), "left"), 4);
    BM_CHECK_EQ_I((int)tc_num(bm_json_at(outs, 1), "right"), 2);
    BM_CHECK_EQ_I((int)tc_num(bm_json_at(outs, 2), "left"), 3);           /* "channel": a pair */
    BM_CHECK_EQ_I((int)tc_num(bm_json_at(outs, 2), "right"), 4);
    BM_CHECK(bm_json_get(bus_of(st, bus1), "output") == NULL);
    bm_json_free(st);
    st = tc_wait(b, "state", 2000);
    while (st && bm_json_len(bm_json_get(bus_of(st, bus1), "outputs")) != 3) {
        bm_json_free(st);
        st = tc_wait(b, "state", 2000);
    }
    BM_CHECK(st != NULL);
    bm_json_free(st);
    /* none: it plays nowhere */
    snprintf(msg, sizeof msg, "{\"op\":\"bus.set\",\"id\":%u,\"outputs\":[]", (unsigned)bus1);
    st = state_after(a, msg);
    BM_CHECK(st && bm_json_len(bm_json_get(bus_of(st, bus1), "outputs")) == 0);
    bm_json_free(st);
    /* "outputs" counts when "output" is there too */
    snprintf(msg, sizeof msg,
             "{\"op\":\"bus.set\",\"id\":%u,\"output\":{\"device\":\"dummy:0\",\"channel\":0},"
             "\"outputs\":[null]", (unsigned)bus1);
    st = state_after(a, msg);
    BM_CHECK(st && bm_json_len(bm_json_get(bus_of(st, bus1), "outputs")) == 1 &&
             !strcmp(tc_str(bus_of(st, bus1), "outputs.0.device"), ""));
    bm_json_free(st);

    /* A mix bus: no send into it any more; tracks are routed to it. */
    snprintf(msg, sizeof msg, "{\"op\":\"bus.set\",\"id\":%u,\"role\":\"mix\"", (unsigned)bus1);
    st = state_after(a, msg);
    BM_REQUIRE(st != NULL);
    BM_CHECK_STR(tc_str(bus_of(st, bus1), "role"), "mix");
    BM_CHECK_EQ_U(bm_json_len(bm_json_get(track0(st), "sends")), 1);
    BM_CHECK_EQ_I((int)tc_num(track0(st), "sends.0.bus"), (int)bus2);
    BM_CHECK_EQ_I((int)tc_num(track0(st), "group_id"), 0);                /* the master, as before */
    bm_json_free(st);
    snprintf(msg, sizeof msg, "{\"op\":\"param\",\"t\":\"track\",\"id\":%u,\"p\":\"send\",\"bus\":%u,\"v\":-3",
             (unsigned)track, (unsigned)bus1);
    BM_CHECK_STR(tc_result(a, msg), "invalid");
    snprintf(msg, sizeof msg, "{\"op\":\"group_assign\",\"group_id\":%u,\"tracks\":[%u]", (unsigned)bus1,
             (unsigned)track);
    st = state_after(a, msg);
    BM_CHECK(st && tc_num(track0(st), "group_id") == bus1);
    bm_json_free(st);
    /* a send bus takes no track */
    snprintf(msg, sizeof msg, "{\"op\":\"group_assign\",\"group_id\":%u,\"tracks\":[%u]", (unsigned)bus2,
             (unsigned)track);
    BM_CHECK_STR(tc_result(a, msg), "invalid");
    /* a send bus again ("send" says the same as "return"): the track is
     * back on the master and has its send again, off */
    snprintf(msg, sizeof msg, "{\"op\":\"bus.set\",\"id\":%u,\"role\":\"send\",\"name\":\"Verb\"", (unsigned)bus1);
    st = state_after(a, msg);
    BM_REQUIRE(st != NULL);
    BM_CHECK_STR(tc_str(bus_of(st, bus1), "role"), "return");
    BM_CHECK_STR(tc_str(bus_of(st, bus1), "name"), "Verb");
    BM_CHECK_EQ_I((int)tc_num(track0(st), "group_id"), 0);
    BM_CHECK_EQ_U(bm_json_len(bm_json_get(track0(st), "sends")), 2);
    bm_json_free(st);

    /* The master's outputs (live, no engine restart). */
    st = state_after(a, "{\"op\":\"master.set\",\"outputs\":[{\"device\":\"dummy:0\",\"left\":2,\"right\":3},"
                        "{\"device\":\"dummy:0\",\"left\":5,\"right\":5}]");
    BM_REQUIRE(st != NULL);
    BM_CHECK_EQ_U(bm_json_len(tc_path(st, "master.outputs")), 2);
    BM_CHECK_STR(tc_str(st, "master.outputs.0.device"), "dummy:0");
    BM_CHECK_EQ_I((int)tc_num(st, "master.outputs.0.left"), 2);
    BM_CHECK_EQ_I((int)tc_num(st, "master.outputs.1.right"), 5);
    BM_CHECK(bm_json_bool(tc_path(st, "engine.running"), false));          /* no restart */
    bm_json_free(st);
    st = tc_wait(b, "state", 2000);
    while (st && bm_json_len(tc_path(st, "master.outputs")) != 2) {
        bm_json_free(st);
        st = tc_wait(b, "state", 2000);
    }
    BM_CHECK(st != NULL);
    bm_json_free(st);
    st = state_after(a, "{\"op\":\"master.set\",\"outputs\":[]");
    BM_CHECK(st && bm_json_len(tc_path(st, "master.outputs")) == 0);
    bm_json_free(st);

    /* Errors. */
    static const char *const bad_bus[][2] = {
        { "\"outputs\":{}", "bad_request" }, { "\"outputs\":7", "bad_request" },
        { "\"outputs\":[7]", "bad_request" }, { "\"outputs\":[\"master\"]", "bad_request" },
        { "\"outputs\":[{\"device\":\"dummy:0\"}]", "bad_request" },
        { "\"outputs\":[{\"device\":\"dummy:0\",\"left\":1}]", "bad_request" },
        { "\"outputs\":[{\"device\":\"dummy:0\",\"right\":1}]", "bad_request" },
        { "\"outputs\":[{\"device\":\"dummy:0\",\"left\":1.5,\"right\":1}]", "bad_request" },
        { "\"outputs\":[{\"device\":\"dummy:0\",\"left\":1,\"right\":70000}]", "invalid" },
        { "\"outputs\":[null,null]", "invalid" },
        { "\"outputs\":[null,{\"device\":\"dummy:0\",\"channel\":0},{\"device\":\"dummy:0\",\"channel\":0},"
          "{\"device\":\"dummy:0\",\"channel\":0},{\"device\":\"dummy:0\",\"channel\":0}]", "full" },
        { "\"role\":\"group\"", "invalid" }, { "\"role\":\"aux\"", "invalid" },
        { "\"role\":2", "bad_request" },
    };
    for (size_t i = 0; i < BM_ARRAY_LEN(bad_bus); i++) {
        snprintf(msg, sizeof msg, "{\"op\":\"bus.set\",\"id\":%u,%s", (unsigned)bus2, bad_bus[i][0]);
        const char *r = tc_result(a, msg);
        if (strcmp(r, bad_bus[i][1]) != 0) {
            BM_CHECK_STR(r, bad_bus[i][1]);
            fprintf(stderr, "      for: %s\n", bad_bus[i][0]);
        }
    }
    static const char *const bad_master[][2] = {
        { "\"name\":\"x\"", "bad_request" }, { "\"outputs\":null", "bad_request" },
        { "\"outputs\":[null]", "invalid" }, { "\"outputs\":[{\"device\":\"\"}]", "invalid" },
        { "\"outputs\":[{\"device\":\"dummy:0\"}]", "bad_request" },
        { "\"outputs\":[{\"device\":\"dummy:0\",\"channel\":0},{\"device\":\"dummy:0\",\"channel\":0},"
          "{\"device\":\"dummy:0\",\"channel\":0},{\"device\":\"dummy:0\",\"channel\":0},{\"device\":\"dummy:0\",\"channel\":0}]", "full" },
    };
    for (size_t i = 0; i < BM_ARRAY_LEN(bad_master); i++) {
        snprintf(msg, sizeof msg, "{\"op\":\"master.set\",%s", bad_master[i][0]);
        const char *r = tc_result(a, msg);
        if (strcmp(r, bad_master[i][1]) != 0) {
            BM_CHECK_STR(r, bad_master[i][1]);
            fprintf(stderr, "      for: %s\n", bad_master[i][0]);
        }
    }
    /* a group has no role to change, by either message */
    ack = tc_ask(a, "{\"op\":\"group_create\",\"name\":\"Drums\"");
    BM_REQUIRE(ack && !strcmp(tc_op(ack), "ack"));
    const double g = tc_num(ack, "id");
    bm_json_free(ack);
    snprintf(msg, sizeof msg, "{\"op\":\"group_set\",\"id\":%u,\"role\":\"mix\"", (unsigned)g);
    BM_CHECK_STR(tc_result(a, msg), "invalid");
    snprintf(msg, sizeof msg, "{\"op\":\"bus.set\",\"id\":%u,\"role\":\"return\",\"name\":\"x\"", (unsigned)g);
    BM_CHECK_STR(tc_result(a, msg), "invalid");
    /* but outputs like any bus */
    snprintf(msg, sizeof msg,
             "{\"op\":\"group_set\",\"id\":%u,\"outputs\":[null,{\"device\":\"dummy:0\",\"left\":1,\"right\":0}]",
             (unsigned)g);
    BM_CHECK_STR(tc_result(a, msg), "ack");
    /* nothing of the errors changed anything */
    BM_CHECK_STR(tc_result(a, "{\"op\":\"state.get\""), "ack");
    st = tc_wait(a, "state", 2000);
    while (st && bm_json_len(bm_json_get(bus_of(st, g), "outputs")) != 2) {
        bm_json_free(st);
        st = tc_wait(a, "state", 2000);
    }
    BM_REQUIRE(st != NULL);
    BM_CHECK_STR(tc_str(bus_of(st, g), "role"), "group");
    BM_CHECK_STR(tc_str(bus_of(st, g), "name"), "Drums");
    BM_CHECK_STR(tc_str(bus_of(st, bus2), "role"), "return");
    BM_CHECK_EQ_U(bm_json_len(bm_json_get(bus_of(st, bus2), "outputs")), 1);
    BM_CHECK_EQ_U(bm_json_len(tc_path(st, "master.outputs")), 0);
    bm_json_free(st);
    tc_ws_free(a);
    tc_ws_free(b);
    teardown(&f);
}

BM_TEST_MAIN("server_buses",
             BM_CASE(width_and_output_over_the_websocket),
             BM_CASE(output_lists_roles_and_the_masters_outputs_over_the_websocket))
