/*
 * test_arrange_server.c - the arrangement view's HTTP routes and WebSocket
 * message (docs/PROTOCOL.md, section 9), from outside, with a session that
 * has a recorded take.
 */
#include "bm_test.h"
#include "bm_test_util.h"
#include "bm_test_ws.h"
#include "test_arrange_util.h"

#include "breadmix/bm_app.h"
#include "breadmix/bm_audio_dummy.h"
#include "breadmix/bm_server.h"

typedef struct fixture {
    char              root[512], session[600];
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
    if (!bm_test_tmpdir(f->root, sizeof f->root, "arrsrv")) return false;
    bm_dummy_options d;
    memset(&d, 0, sizeof d);
    d.n_devices = 1;
    d.in_channels[0] = 2;
    f->audio = bm_audio_dummy_create(&d);
    bm_app_config ac = { f->audio, NULL, f->root, NULL };
    f->app = bm_app_create(&ac);
    if (!f->app || bm_app_session_new(f->app, "s", 48000, 24) != BM_OK) return false;
    snprintf(f->session, sizeof f->session, "%s/s", f->root);

    /* a take with automation, put there by hand */
    char dir[700];
    snprintf(dir, sizeof dir, "%s/takes/0001", f->session);
    if (!alw_make_take(dir, 96000, 4)) return false;
    autolog_writer *w = malloc(sizeof *w);
    if (!w || !alw_open(w, dir, 48000, NULL, 0)) return false;
    for (uint32_t i = 0; i < 100; i++) {
        bm_auto_event e = { i * 900u, 1, BM_STRIP_TRACK, BM_PARAM_SEND, i ? 0 : BM_AUTO_KEYFRAME, 0,
                            -(float)i / 4.0f, 2 };
        alw_put(w, &e);
    }
    alw_close(w);
    free(w);

    bm_server_config sc;
    memset(&sc, 0, sizeof sc);
    sc.app = f->app;
    sc.web_root = f->root;
    f->server = bm_server_create(&sc);
    if (!f->server || bm_server_start(f->server) != BM_OK) return false;
    f->port = bm_server_port(f->server);
    return true;
}

static void teardown(fixture *f)
{
    bm_server_destroy(f->server);
    bm_app_destroy(f->app);
    if (f->audio) f->audio->vt->destroy(f->audio);
    bm_test_rmtree(f->root);
    bm_log_set_level(BM_LOG_INFO);
}

/* Asks for the layout until `want` says it is good (or 10 s). */
static bool ready(const bm_json *v)
{
    const bm_json *t = bm_json_at(bm_json_get(v, "takes"), 0);
    const bm_json *tracks = bm_json_get(t, "tracks");
    bool ok = bm_json_len(tracks) == 2 && !strcmp(bm_json_str(bm_json_get(t, "auto"), ""), "ready");
    for (size_t i = 0; i < bm_json_len(tracks); i++)
        ok = ok && !strcmp(bm_json_str(bm_json_get(bm_json_at(tracks, i), "peaks"), ""), "ready");
    return ok;
}

static bool wait_ready(uint16_t port)
{
    for (int i = 0; i < 500; i++) {
        tc_response r = tc_http(port, "GET", "/api/arrange", NULL);
        bm_json *v = r.body ? bm_json_parse(r.body, r.body_len, NULL, 0) : NULL;
        const bool ok = r.status == 200 && ready(v);
        bm_json_free(v);
        tc_response_free(&r);
        if (ok) return true;
        bm_sleep_ns(20 * 1000000ull);
    }
    return false;
}

BM_TEST(routes)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    BM_CHECK(wait_ready(f.port));

    tc_response r = tc_http(f.port, "GET", "/api/arrange", NULL);
    BM_CHECK_EQ_I(r.status, 200);
    BM_CHECK(tc_has_line(&r, "Content-Type: application/json"));
    BM_CHECK(tc_has_line(&r, "Cache-Control: no-cache"));
    bm_json *v = bm_json_parse(r.body, r.body_len, NULL, 0);
    const bm_json *t = bm_json_at(bm_json_get(v, "takes"), 0);
    BM_CHECK_NEAR(bm_json_num(bm_json_get(v, "sample_rate"), 0), 48000, 0);
    BM_CHECK_NEAR(bm_json_num(bm_json_get(t, "length"), 0), 96000, 0);
    BM_CHECK_STR(tc_str(t, "tracks.1.name"), "Stereo");
    BM_CHECK_NEAR(tc_num(t, "tracks.1.channels"), 2, 0);
    BM_CHECK_STR(tc_str(t, "lanes.0.p"), "send");
    BM_CHECK_NEAR(tc_num(t, "lanes.0.bus"), 2, 0);
    BM_CHECK_NEAR(tc_num(t, "lanes.0.n"), 99, 0);
    bm_json_free(v);
    tc_response_free(&r);

    r = tc_http(f.port, "GET", "/api/arrange/peaks?take=1&k=10&first=0&n=100&tracks=2,1", NULL);
    BM_CHECK_EQ_I(r.status, 200);
    BM_CHECK(tc_has_line(&r, "Content-Type: application/octet-stream"));
    /* two tracks, the first stereo: 24 + 24 + 100*8 + 24 + 100*4 */
    BM_CHECK_EQ_U(r.body_len, 24 + 24 + 800 + 24 + 400);
    BM_CHECK(r.body_len > 60 && memcmp(r.body, "BMPR", 4) == 0);
    BM_CHECK(r.body_len > 60 && (uint8_t)r.body[24] == 2 && r.body[28] == 2 && r.body[29] == 2);
    tc_response_free(&r);

    r = tc_http(f.port, "GET", "/api/arrange/auto?take=1&k=6&first=0&n=100&lanes=track:1:send:2,master:0:gain,bus:3:mute", NULL);
    BM_CHECK_EQ_I(r.status, 200);
    BM_CHECK(r.body_len > 100 && memcmp(r.body, "BMAR", 4) == 0);
    BM_CHECK(r.body_len > 100 && (uint8_t)r.body[32] == 1);                 /* events */
    BM_CHECK(r.body_len > 100 && (uint8_t)r.body[32 + 16 + 16 * (uint8_t)r.body[36]] == 0);   /* no such lane */
    tc_response_free(&r);

    /* An image is drawn from many of them at once. */
    for (int i = 0; i < 20; i++) BM_CHECK_EQ_I(tc_status(f.port, "GET", "/api/arrange/peaks?take=1&k=3&first=50&n=4096&tracks=1", NULL), 200);

    static const char *const bad[] = {
        "/api/arrange/peaks", "/api/arrange/peaks?take=1", "/api/arrange/peaks?take=1&k=31&first=0&n=1&tracks=1",
        "/api/arrange/peaks?take=1&k=0&first=0&n=0&tracks=1", "/api/arrange/peaks?take=1&k=0&first=0&n=4097&tracks=1",
        "/api/arrange/peaks?take=1&k=0&first=0&n=1&tracks=", "/api/arrange/peaks?take=1&k=0&first=0&n=1&tracks=1,x",
        "/api/arrange/peaks?take=1&k=0&first=0&n=1&tracks=1&tracks=2", "/api/arrange/peaks?take=1&k=-1&first=0&n=1&tracks=1",
        "/api/arrange/peaks?take=1&k=0&first=99999999999999999999999&n=1&tracks=1",
        "/api/arrange/auto?take=1&k=0&first=0&n=1&lanes=track:1", "/api/arrange/auto?take=1&k=0&first=0&n=1&lanes=x:1:gain",
        "/api/arrange/auto?take=1&k=0&first=0&n=1&lanes=track:1:gain:3", "/api/arrange/auto?take=1&k=0&first=0&n=1&lanes=track:1:send",
        "/api/arrange/auto?take=1&k=0&first=0&n=1&lanes=track:1:arm",
    };
    for (size_t i = 0; i < BM_ARRAY_LEN(bad); i++) BM_CHECK_EQ_I(tc_status(f.port, "GET", bad[i], NULL), 400);
    /* more than an answer may hold */
    char big[1400] = "/api/arrange/auto?take=1&k=0&first=0&n=4096&lanes=track:1:gain";
    for (int i = 0; i < 20; i++) strcat(big, ",track:1:gain");
    BM_CHECK_EQ_I(tc_status(f.port, "GET", big, NULL), 400);
    BM_CHECK_EQ_I(tc_status(f.port, "GET", "/api/arrange/peaks?take=2&k=0&first=0&n=1&tracks=1", NULL), 404);
    BM_CHECK_EQ_I(tc_status(f.port, "GET", "/api/arrange/other", NULL), 404);
    BM_CHECK_EQ_I(tc_status(f.port, "POST", "/api/arrange", NULL), 405);
    BM_CHECK_EQ_I(tc_status(f.port, "GET", "/api/arrange/peaks?take=1&k=0&first=0&n=1&tracks=1", "Host: evil.example\r\n"), 403);
    teardown(&f);
}

/* The pages hear that there is something new, and only then. */
BM_TEST(the_message)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    tc_ws *w = tc_client(f.port);
    BM_REQUIRE(w != NULL);
    /* the take that is there when the server starts */
    bm_json *m = tc_wait(w, "arrange", 5000);
    BM_CHECK(m != NULL);
    const double first = m ? tc_num(m, "rev") : 0;
    bm_json_free(m);
    BM_CHECK(wait_ready(f.port));
    /* something happens to the takes: a new revision */
    char dir[700];
    snprintf(dir, sizeof dir, "%s/takes/0002", f.session);
    BM_REQUIRE(alw_make_take(dir, 30000, 8));
    BM_CHECK_STR(tc_result(w, "{\"op\":\"session.close\""), "ack");
    char open_msg[800];
    snprintf(open_msg, sizeof open_msg, "{\"op\":\"session.open\",\"dir\":\"%s\"", f.session);
    BM_CHECK_STR(tc_result(w, open_msg), "ack");
    double rev = first;
    for (int i = 0; i < 50 && rev <= first + 1; i++) {
        m = tc_wait(w, "arrange", 2000);
        if (!m) break;
        rev = tc_num(m, "rev");
        bm_json_free(m);
    }
    BM_CHECK(rev > first);
    /* both takes are in the layout, one after the other */
    for (int i = 0; i < 300; i++) {
        tc_response r = tc_http(f.port, "GET", "/api/arrange", NULL);
        bm_json *v = r.body ? bm_json_parse(r.body, r.body_len, NULL, 0) : NULL;
        const bool both = bm_json_len(bm_json_get(v, "takes")) == 2 && ready(v);
        if (both) BM_CHECK_NEAR(tc_num(v, "takes.1.pos"), 96000, 0);
        bm_json_free(v);
        tc_response_free(&r);
        if (both) break;
        BM_CHECK(i < 299);
        bm_sleep_ns(20 * 1000000ull);
    }
    /* quiet when nothing happens */
    while ((m = tc_wait(w, "arrange", 600)) != NULL) bm_json_free(m);
    BM_CHECK(tc_wait(w, "arrange", 1200) == NULL);
    tc_ws_free(w);
    teardown(&f);
}

/* Clients that go away while their answer is being made. */
BM_TEST(gone_while_waiting)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    BM_CHECK(wait_ready(f.port));
    for (int i = 0; i < 60; i++) {
        bm_socket *s = NULL;
        char req[300];
        int n = snprintf(req, sizeof req, "GET /api/arrange/peaks?take=1&k=2&first=0&n=4096&tracks=1,2 HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n\r\n",
                         (unsigned)f.port);
        BM_REQUIRE(bm_tcp_connect(&s, "127.0.0.1", f.port, 2000) == BM_OK);
        BM_CHECK(tc_send_all(s, req, (size_t)n));
        if (i % 3 == 0) bm_sleep_ns(200 * 1000);
        bm_socket_close(s);
    }
    BM_CHECK_EQ_I(tc_status(f.port, "GET", "/api/arrange", NULL), 200);
    teardown(&f);
}

BM_TEST_MAIN("arr-server", BM_CASE(routes), BM_CASE(the_message), BM_CASE(gone_while_waiting))
