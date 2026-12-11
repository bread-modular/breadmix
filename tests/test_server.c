/*
 * test_server.c - the server inside this process, on a free port, with the
 * dummy backend: what needs short timeouts or a hand on bm_app.  The whole
 * daemon is tested from outside in tests/os/posix/test_breadmixd.c.
 */
#include "bm_test.h"
#include "bm_test_util.h"
#include "bm_test_ws.h"

#include "breadmix/bm_app.h"
#include "breadmix/bm_audio_dummy.h"
#include "breadmix/bm_server.h"

#include <stdatomic.h>

#define TRACKS 4

typedef struct fixture {
    char              dir[512];
    bm_audio_backend *audio;
    bm_midi_backend  *midi;
    bm_app           *app;
    bm_server        *server;
    uint16_t          port;
    uint32_t          track[TRACKS];
} fixture;

/* Timeouts of 0 are the real ones. */
static bool setup(fixture *f, uint32_t ping_ms, uint32_t silence_ms, uint32_t request_ms)
{
    memset(f, 0, sizeof *f);
    bm_platform_init();
    bm_log_set_level(BM_LOG_ERROR);
    if (!bm_test_tmpdir(f->dir, sizeof f->dir, "server")) return false;
    bm_dummy_options d;
    memset(&d, 0, sizeof d);
    d.n_devices = 1;
    d.in_channels[0] = TRACKS;
    f->audio = bm_audio_dummy_create(&d);
    f->midi = bm_midi_backend_create("dummy");
    bm_app_config ac = { f->audio, f->midi, f->dir, NULL };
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
    sc.ping_ms = ping_ms;
    sc.silence_ms = silence_ms;
    sc.request_ms = request_ms;
    f->server = bm_server_create(&sc);
    if (!f->server || bm_server_start(f->server) != BM_OK) return false;
    f->port = bm_server_port(f->server);
    return f->port != 0;
}

static void teardown(fixture *f)
{
    bm_server_destroy(f->server);
    bm_app_destroy(f->app);
    if (f->midi) f->midi->vt->destroy(f->midi);
    if (f->audio) f->audio->vt->destroy(f->audio);
    bm_test_rmtree(f->dir);
    bm_log_set_level(BM_LOG_INFO);
}

/* ---- what a page knows --------------------------------------------------- */

/* Gains of the tracks as a page would show them, from `state` and `param`. */
typedef struct view {
    double gain[TRACKS];
    double rev;
    int    states, params;
} view;

static void view_apply(const fixture *f, view *v, const bm_json *m)
{
    if (!strcmp(tc_op(m), "state")) {
        v->states++;
        v->rev = tc_num(m, "rev");
        for (int i = 0; i < TRACKS; i++) {
            char path[32];
            snprintf(path, sizeof path, "tracks.%d.gain", i);
            v->gain[i] = tc_num(m, path);
        }
    } else if (!strcmp(tc_op(m), "param") && !strcmp(tc_str(m, "p"), "gain")) {
        v->params++;
        for (int i = 0; i < TRACKS; i++)
            if (tc_num(m, "id") == (double)f->track[i]) v->gain[i] = tc_num(m, "v");
    }
}

/* Reads everything that has been sent, up to the pong of our own ping. */
static bool view_sync(const fixture *f, tc_ws *w, view *v)
{
    char ping[64];
    int t = ++w->seq;
    snprintf(ping, sizeof ping, "{\"op\":\"ping\",\"t\":%d}", t);
    if (!tc_ws_text(w, ping)) return false;
    for (;;) {
        bm_json *m = tc_next(w, 5000);
        if (!m) return false;
        bool done = !strcmp(tc_op(m), "pong") && tc_num(m, "t") == t;
        view_apply(f, v, m);
        bm_json_free(m);
        if (done) return true;
    }
}

/* ---- tests ---------------------------------------------------------------- */

BM_TEST(create_start_stop)
{
    fixture f;
    BM_REQUIRE(setup(&f, 0, 0, 0));
    BM_CHECK_EQ_I(bm_server_start(f.server), BM_ERR_STATE);

    bm_server_config sc;
    memset(&sc, 0, sizeof sc);
    BM_CHECK(bm_server_create(&sc) == NULL);
    sc.app = f.app;
    sc.bind_ip = "far too long to be an address";
    BM_CHECK(bm_server_create(&sc) == NULL);
    sc.bind_ip = "not an ip";
    bm_server *bad = bm_server_create(&sc);
    BM_REQUIRE(bad);
    BM_CHECK_EQ_I(bm_server_start(bad), BM_ERR_INVALID);
    bm_server_destroy(bad);
    sc.bind_ip = "127.0.0.1";
    sc.port = f.port;
    bm_server *second = bm_server_create(&sc);
    BM_REQUIRE(second);
    BM_CHECK_EQ_I(bm_server_start(second), BM_ERR_BUSY);
    bm_server_stop(second);
    bm_server_destroy(second);

    /* Stopping says goodbye (1001); starting again works. */
    tc_ws *w = tc_client(f.port);
    BM_REQUIRE(w);
    bm_server_stop(f.server);
    /* The goodbye is the last frame, not necessarily the next one: a
     * status message (one a second) or a meter frame may have been on its
     * way when the server was stopped. */
    int op = 0;
    for (int i = 0; i < 16 && (op = tc_ws_recv(w, 1000, false)) > 0 && op != 8; i++) {
    }
    BM_CHECK_EQ_I(op, 8);
    BM_CHECK(w->data_len >= 2 && w->data[0] == 0x03 && w->data[1] == 0xE9);
    tc_ws_free(w);
    BM_CHECK_EQ_I(bm_server_start(f.server), BM_OK);
    w = tc_client(bm_server_port(f.server));
    BM_CHECK(w != NULL);
    tc_ws_free(w);
    teardown(&f);
}

BM_TEST(who_may_connect)
{
    fixture f;
    BM_REQUIRE(setup(&f, 0, 0, 0));
    char own[2][64];
    snprintf(own[0], sizeof own[0], "Origin: http://127.0.0.1:%u\r\n", (unsigned)f.port);
    snprintf(own[1], sizeof own[1], "Origin: http://localhost:%u\r\n", (unsigned)f.port);
    for (int i = 0; i < 2; i++) {
        tc_ws *w = tc_ws_open(f.port, own[i]);
        BM_CHECK(w && w->http_status == 101 && !w->bad);
        tc_ws_free(w);
    }
    static const char *const foreign[] = {
        "Origin: http://evil.example\r\n", "Origin: null\r\n", "Origin: http://localhost:1\r\n",
        "Origin: https://127.0.0.1\r\n",
    };
    for (size_t i = 0; i < BM_ARRAY_LEN(foreign); i++) {
        tc_ws *w = tc_ws_open(f.port, foreign[i]);
        BM_CHECK(w && w->http_status == 403);
        tc_ws_free(w);
    }

    /* Eight pages, not nine; a place that becomes free can be taken. */
    tc_ws *w[9];
    for (int i = 0; i < 8; i++) {
        w[i] = tc_client(f.port);
        BM_CHECK(w[i] != NULL);
    }
    w[8] = tc_ws_open(f.port, NULL);
    BM_CHECK(w[8] && w[8]->http_status == 503);
    tc_ws_free(w[8]);
    tc_ws_free(w[0]);
    w[0] = NULL;
    for (int i = 0; i < 100 && !w[0]; i++) {
        w[0] = tc_client(f.port);
        if (!w[0]) bm_sleep_ns(10000000);
    }
    BM_CHECK(w[0] != NULL);
    for (int i = 0; i < 8; i++) tc_ws_free(w[i]);
    teardown(&f);
}

/* Host and Origin of a page opened at an address of the network. */
static int lan_upgrade(uint16_t port, const char *host, const char *origin)
{
    char req[400];
    int n = snprintf(req, sizeof req,
                     "GET /ws HTTP/1.1\r\nHost: %s:%u\r\nOrigin: http://%s:%u\r\n"
                     "Upgrade: websocket\r\nConnection: Upgrade\r\n"
                     "Sec-WebSocket-Version: 8\r\n\r\n",
                     host, (unsigned)port, origin, (unsigned)port);
    tc_response r = tc_http_raw(port, req, (size_t)n);
    int status = r.status;
    tc_response_free(&r);
    return status;
}

BM_TEST(open_to_the_network)
{
    fixture f;
    BM_REQUIRE(setup(&f, 0, 0, 0));
    /* Only this machine: an address of the network is refused. */
    BM_CHECK_EQ_I(lan_upgrade(f.port, "192.0.2.7", "192.0.2.7"), 403);
    bm_server_stop(f.server);

    bm_server_config sc;
    memset(&sc, 0, sizeof sc);
    sc.app = f.app;
    sc.bind_ip = "0.0.0.0";
    bm_server *s = bm_server_create(&sc);
    BM_REQUIRE(s && bm_server_start(s) == BM_OK);
    uint16_t port = bm_server_port(s);
    /* 426: past the checks of Host and Origin, refused for its version. */
    BM_CHECK_EQ_I(lan_upgrade(port, "192.0.2.7", "192.0.2.7"), 426);
    BM_CHECK_EQ_I(lan_upgrade(port, "localhost", "localhost"), 426);
    BM_CHECK_EQ_I(lan_upgrade(port, "192.0.2.7", "192.0.2.8"), 403);
    BM_CHECK_EQ_I(lan_upgrade(port, "evil.example", "evil.example"), 403);
    char ip[1][16];
    if (bm_net_addresses(ip, 1) == 1) {
        bm_socket *c = NULL;
        BM_CHECK_EQ_I(bm_tcp_connect(&c, ip[0], port, 2000), BM_OK);
        bm_socket_close(c);
    }
    bm_server_stop(s);
    bm_server_destroy(s);
    BM_CHECK_EQ_I(bm_server_start(f.server), BM_OK);
    teardown(&f);
}

BM_TEST(changes_reach_the_others)
{
    fixture f;
    BM_REQUIRE(setup(&f, 0, 0, 0));
    tc_ws *a = tc_client(f.port), *b = tc_client(f.port);
    BM_REQUIRE(a && b);
    char msg[200];
    view va, vb;
    memset(&va, 0, sizeof va);
    memset(&vb, 0, sizeof vb);

    /* A value of A's: B hears it, A does not. */
    snprintf(msg, sizeof msg, "{\"op\":\"param\",\"t\":\"track\",\"id\":%u,\"p\":\"gain\",\"v\":-6.3",
             (unsigned)f.track[1]);
    BM_CHECK_STR(tc_result(a, msg), "ack");
    bm_json *m = tc_wait(b, "param", 2000);
    BM_CHECK_STR(tc_str(m, "t"), "track");
    BM_CHECK_NEAR(tc_num(m, "id"), f.track[1], 0);
    BM_CHECK_STR(tc_str(m, "p"), "gain");
    BM_CHECK_STR(tc_str(m, "src"), "ui");
    BM_CHECK_NEAR(tc_num(m, "v"), -6.3, 0);          /* the same digits */
    BM_CHECK(tc_path(m, "bus") == NULL);
    bm_json_free(m);
    BM_CHECK(view_sync(&f, a, &va));
    BM_CHECK_EQ_I(va.params, 0);

    /* Beyond the range: both hear what it became, also when nothing changed. */
    for (int round = 0; round < 2; round++) {
        memset(&va, 0, sizeof va);
        memset(&vb, 0, sizeof vb);
        snprintf(msg, sizeof msg, "{\"op\":\"param\",\"t\":\"track\",\"id\":%u,\"p\":\"gain\",\"v\":1e99",
                 (unsigned)f.track[1]);
        BM_CHECK_STR(tc_result(a, msg), "ack");
        BM_CHECK(view_sync(&f, a, &va) && view_sync(&f, b, &vb));
        BM_CHECK_EQ_I(va.params, 1);
        BM_CHECK_NEAR(va.gain[1], 12, 0);
        BM_CHECK_EQ_I(vb.params, round == 0 ? 1 : 0);
    }

    /* MIDI: everybody. */
    BM_CHECK_EQ_I(bm_app_set_param(f.app, BM_STRIP_TRACK, f.track[2], BM_PARAM_MUTE, 0, 1.0f,
                                   BM_ORIGIN_MIDI, 0), BM_OK);
    tc_ws *both[2] = { a, b };
    for (int i = 0; i < 2; i++) {
        m = tc_wait(both[i], "param", 2000);
        BM_CHECK_STR(tc_str(m, "src"), "midi");
        BM_CHECK_STR(tc_str(m, "p"), "mute");
        BM_CHECK_NEAR(tc_num(m, "v"), 1, 0);          /* a number, not a boolean */
        bm_json_free(m);
    }

    /* Structure: both get the same `state`, with a new revision, after the
     * ack, and meter frames follow with that revision. */
    m = tc_ask(a, "{\"op\":\"track.add\",\"name\":\"New\"");
    BM_CHECK(tc_num(m, "id") > 0);
    bm_json_free(m);
    bm_json *sa = tc_wait(a, "state", 2000), *sb = tc_wait(b, "state", 2000);
    BM_CHECK(tc_num(sa, "rev") > 0 && tc_num(sa, "rev") == tc_num(sb, "rev"));
    BM_CHECK_STR(tc_str(sa, "tracks.4.name"), "New");
    BM_CHECK(tc_ws_meters(a, 1000) && tc_ws_meters(a, 1000));
    BM_CHECK_EQ_U(a->meter_rev, tc_num(sa, "rev"));
    BM_CHECK_EQ_U(a->data_len, 36 + 8 * 5 + 4 * 2);
    bm_json_free(sa);
    bm_json_free(sb);

    /* Devices: everybody. */
    bm_app_devices_changed(f.app);
    m = tc_wait(b, "devices", 2000);
    BM_CHECK_STR(tc_str(m, "audio.0.id"), "dummy:0");
    BM_CHECK_STR(tc_str(m, "midi.1.id"), "dummy-midi:1");
    bm_json_free(m);

    BM_CHECK(!a->bad && !b->bad);
    tc_ws_free(a);
    tc_ws_free(b);
    teardown(&f);
}

typedef struct flood {
    fixture    *f;
    atomic_bool stop;
    unsigned    n;
} flood;

/* A MIDI controller gone wild, with structure changes in between. */
static void flood_thread(void *arg)
{
    flood *fl = arg;
    while (!atomic_load(&fl->stop)) {
        unsigned n = fl->n++;
        bm_app_set_param(fl->f->app, BM_STRIP_TRACK, fl->f->track[n % TRACKS], BM_PARAM_GAIN, 0,
                         -(float)(n % 590) / 10.0f, BM_ORIGIN_MIDI, 0);
        if (n % 64 == 63) bm_app_track_move(fl->f->app, fl->f->track[0], 0);   /* no change */
        if (n % 1000 == 999) {
            char name[32];
            snprintf(name, sizeof name, "T%u", n);
            bm_app_track_configure(fl->f->app, fl->f->track[0], name, 0, NULL);
        }
        if (n % 50 == 49) bm_sleep_ns(1000000);
    }
}

/* Changes from two threads at once, structure among them: every page ends
 * with the true values. */
BM_TEST(pages_converge_under_load)
{
    fixture f;
    BM_REQUIRE(setup(&f, 0, 0, 0));
    tc_ws *w[3];
    view v[3];
    memset(v, 0, sizeof v);
    for (int i = 0; i < 3; i++) {
        w[i] = tc_client(f.port);
        BM_REQUIRE(w[i]);
    }
    flood fl;
    memset(&fl, 0, sizeof fl);
    fl.f = &f;
    atomic_init(&fl.stop, false);
    bm_thread *t = bm_thread_create("flood", BM_PRIO_NORMAL, flood_thread, &fl);
    BM_REQUIRE(t);
    for (int round = 0; round < 30; round++) {
        for (int i = 0; i < 3; i++) BM_CHECK(view_sync(&f, w[i], &v[i]));
        /* two bursts on top */
        if (round == 10 || round == 20)
            for (int k = 0; k < 3000; k++)
                bm_app_set_param(f.app, BM_STRIP_TRACK, f.track[k % TRACKS], BM_PARAM_GAIN, 0,
                                 -(float)((k * 7) % 590) / 10.0f, BM_ORIGIN_MIDI, 0);
    }
    atomic_store(&fl.stop, true);
    bm_thread_join(t);
    bm_sleep_ns(100000000);

    bm_model *m = malloc(sizeof *m);
    BM_REQUIRE(m);
    bm_app_get_model(f.app, m);
    for (int i = 0; i < 3; i++) {
        BM_CHECK(view_sync(&f, w[i], &v[i]));
        BM_CHECK(v[i].params > 0 && v[i].states > 0);
        BM_CHECK_NEAR(v[i].rev, m->revision, 0);
        for (int k = 0; k < TRACKS; k++) BM_CHECK_NEAR(v[i].gain[k], m->tracks[k].gain_db, 1e-5);
        BM_CHECK(!w[i]->bad);
        tc_ws_free(w[i]);
    }
    free(m);
    teardown(&f);
}

/*
 * Lost events: with the engine stopped nothing slows bm_app_set_param down,
 * and 2000 changes overrun its queue of 512 long before the server looks
 * again.  The STATE that takes their place has an old revision; it must
 * reach a page that is connected all the same.
 */
BM_TEST(lost_events_are_made_good)
{
    fixture f;
    BM_REQUIRE(setup(&f, 0, 0, 0));
    bm_model *m = malloc(sizeof *m);
    tc_ws *w = tc_client(f.port);
    BM_REQUIRE(m && w);
    view v;
    memset(&v, 0, sizeof v);
    BM_CHECK_STR(tc_result(w, "{\"op\":\"engine.stop\""), "ack");
    BM_CHECK(view_sync(&f, w, &v));
    const int rounds = 20, burst = 2000;
    for (int r = 0; r < rounds; r++) {
        /* Ends on values that no round before ended on. */
        for (int k = 0; k < burst; k++)
            bm_app_set_param(f.app, BM_STRIP_TRACK, f.track[k % TRACKS], BM_PARAM_GAIN, 0,
                             -(float)((k + 13 * r) % 590) / 10.0f, BM_ORIGIN_MIDI, 0);
        bm_sleep_ns(30000000);
        BM_CHECK(view_sync(&f, w, &v));
        bm_app_get_model(f.app, m);
        for (int k = 0; k < TRACKS; k++) BM_CHECK_NEAR(v.gain[k], m->tracks[k].gain_db, 1e-5);
    }
    BM_CHECK(v.params < rounds * burst);   /* some were lost, or this tests nothing */
    BM_CHECK(v.states > 1);
    free(m);
    tc_ws_free(w);
    teardown(&f);
}

BM_TEST(silent_clients_are_dropped)
{
    fixture f;
    BM_REQUIRE(setup(&f, 100, 600, 0));
    tc_ws *good = tc_client(f.port), *mute = tc_client(f.port);
    BM_REQUIRE(good && mute);
    mute->no_pong = true;
    uint64_t t0 = tc_ms(), gone = 0;
    while (tc_ms() - t0 < 2000) {
        tc_ws_recv(good, 5, false);
        if (!gone && tc_ws_recv(mute, 5, false) == -1) gone = tc_ms() - t0;
    }
    BM_CHECK(gone >= 400 && gone <= 1500);
    BM_CHECK(mute->pings >= 3);
    BM_CHECK(good->pings >= 10 && good->pings <= 25);
    BM_CHECK_STR(tc_result(good, "{\"op\":\"ping\",\"t\":1"), "ack");
    tc_ws_free(good);
    tc_ws_free(mute);
    teardown(&f);
}

/* One client stops reading while another changes everything all the time:
 * the second one must not notice, and the first is dropped. */
BM_TEST(a_stuck_client_holds_up_nobody)
{
    fixture f;
    BM_REQUIRE(setup(&f, 200, 1500, 0));
    for (int i = TRACKS; i < BM_MAX_TRACKS; i++) bm_app_track_add(f.app, NULL, 2, NULL, NULL);
    tc_ws *good = tc_client(f.port), *stuck = tc_client(f.port);
    BM_REQUIRE(good && stuck);
    char msg[160];
    uint64_t t0 = tc_ms(), worst = 0;
    unsigned rounds = 0;
    const unsigned meters_before = good->meters;
    while (tc_ms() - t0 < 2500) {
        /* 25 KB of `state` for everyone, ... */
        snprintf(msg, sizeof msg, "{\"op\":\"track.set\",\"id\":%u,\"name\":\"n%u\"",
                 (unsigned)f.track[0], rounds);
        uint64_t t = tc_ms();
        BM_CHECK_STR(tc_result(good, msg), "ack");
        /* ... and the answer takes no longer for it. */
        if (tc_ms() - t > worst) worst = tc_ms() - t;
        if (++rounds % 50 == 0) bm_sleep_ns(1000000);
    }
    BM_CHECK(rounds > 100);
    BM_CHECK(worst < 500);
    BM_CHECK(good->meters - meters_before > 30);
    /* The stuck one: what was in the pipes, then the end. */
    int op;
    stuck->no_pong = true;
    do op = tc_ws_recv(stuck, 1000, false);
    while (op > 0);
    BM_CHECK_EQ_I(op, -1);
    BM_CHECK(!stuck->bad && !good->bad);
    tc_ws_free(good);
    tc_ws_free(stuck);
    teardown(&f);
}

/* Sends raw bytes after a good handshake and wants a close with `status`. */
static void expect_close(uint16_t port, const void *raw, size_t n, unsigned status)
{
    tc_ws *w = tc_client(port);
    BM_REQUIRE(w);
    tc_send_all(w->sock, raw, n);
    int op;
    while ((op = tc_ws_recv(w, 3000, false)) == 1) {}
    BM_CHECK_EQ_I(op, 8);
    if (op == 8 && w->data_len >= 2) BM_CHECK_EQ_U((unsigned)w->data[0] << 8 | w->data[1], status);
    BM_CHECK_EQ_I(tc_ws_recv(w, 3000, false), -1);   /* and the connection ends */
    tc_ws_free(w);
}

BM_TEST(protocol_violations_close_the_connection)
{
    fixture f;
    BM_REQUIRE(setup(&f, 0, 0, 0));
    expect_close(f.port, "\x81\x02{}", 4, 1002);                          /* not masked */
    expect_close(f.port, "\xC1\x80\0\0\0\0", 6, 1002);                    /* reserved bit */
    expect_close(f.port, "\x83\x80\0\0\0\0", 6, 1002);                    /* opcode 3 */
    expect_close(f.port, "\x82\x81\0\0\0\0x", 7, 1003);                   /* binary */
    expect_close(f.port, "\x81\x81\0\0\0\0\xff", 7, 1007);                /* not UTF-8 */
    expect_close(f.port, "\x81\xff\0\0\0\0\0\1\0\1\0\0\0\0", 14, 1009);   /* 65537 bytes */
    expect_close(f.port, "\x88\x82\0\0\0\0\x03\xe8", 8, 1000);            /* a good close */

    /* 64 KiB exactly is allowed: a large ping comes back whole. */
    tc_ws *w = tc_client(f.port);
    BM_REQUIRE(w);
    size_t cap = 65537;
    char *big = malloc(cap);
    BM_REQUIRE(big);
    int n = snprintf(big, cap, "{\"op\":\"ping\",\"t\":\"");
    memset(big + n, 'x', 65536 - (size_t)n);
    memcpy(big + 65534, "\"}", 3);
    BM_CHECK(tc_ws_frame(w, 0x81, big, 65536));
    bm_json *m = tc_wait(w, "pong", 3000);
    BM_CHECK_EQ_U(strlen(tc_str(m, "t")), 65536 - 2 - (size_t)n);
    bm_json_free(m);
    free(big);

    /* Fragments, a ping between them, an empty one at the end. */
    tc_ws_frame(w, 0x01, "{\"op\":\"pi", 9);
    tc_ws_frame(w, 0x89, "hi", 2);
    tc_ws_frame(w, 0x00, "ng\",\"t\":[1,{}]}", 15);
    tc_ws_frame(w, 0x80, "", 0);
    m = tc_wait(w, "pong", 3000);
    BM_CHECK_EQ_U(bm_json_len(tc_path(m, "t")), 2);
    bm_json_free(m);
    tc_ws_free(w);
    teardown(&f);
}

BM_TEST(half_open_connections)
{
    fixture f;
    BM_REQUIRE(setup(&f, 0, 0, 300));

    /* A request that never ends is answered with 408 ... */
    tc_response r = tc_http_raw(f.port, "GET / HTTP/1.1\r\nHost:", 21);
    BM_CHECK_EQ_I(r.status, 408);
    BM_CHECK(r.closed);
    tc_response_free(&r);
    /* ... a connection without one is closed. */
    uint64_t t0 = tc_ms();
    r = tc_http_raw(f.port, "", 0);
    BM_CHECK(r.status == 0 && r.closed && tc_ms() - t0 < 2000);
    tc_response_free(&r);

    /* A hundred idle connections keep nobody out. */
    bm_socket *idle[100];
    for (int i = 0; i < 100; i++) {
        idle[i] = NULL;
        bm_tcp_connect(&idle[i], "127.0.0.1", f.port, 1000);
        if (i % 3 == 0 && idle[i]) bm_socket_send(idle[i], "GET ", 4);
    }
    tc_ws *w = tc_client(f.port);
    BM_CHECK(w != NULL);
    BM_CHECK_EQ_I(tc_status(f.port, "GET", "/api/version", NULL), 200);
    for (int i = 0; i < 100; i++) bm_socket_close(idle[i]);
    BM_CHECK(w && strcmp(tc_result(w, "{\"op\":\"ping\",\"t\":1"), "ack") == 0);
    tc_ws_free(w);

    /* A peer that ends its side right after the request gets its answer. */
    bm_socket *s = NULL;
    char req[100];
    int n = snprintf(req, sizeof req, "GET /api/version HTTP/1.1\r\nHost: localhost:%u\r\n\r\n",
                     (unsigned)f.port);
    BM_REQUIRE(bm_tcp_connect(&s, "127.0.0.1", f.port, 1000) == BM_OK);
    bm_socket_send(s, req, (size_t)n);
    bm_socket_shutdown_write(s);
    bool closed;
    char *all = tc_read_to_end(s, 3000, NULL, &closed);
    BM_CHECK(all && strstr(all, "\"proto\":1") && closed);
    free(all);
    bm_socket_close(s);
    teardown(&f);
}

/* Connections that end at every possible moment. */
BM_TEST(abrupt_disconnects)
{
    fixture f;
    BM_REQUIRE(setup(&f, 0, 0, 0));
    tc_ws *watch = tc_client(f.port);
    BM_REQUIRE(watch);
    for (int i = 0; i < 300; i++) {
        bm_socket *s = NULL;
        tc_ws *w;
        switch (i % 6) {
        case 0:   /* nothing said */
            if (bm_tcp_connect(&s, "127.0.0.1", f.port, 1000) == BM_OK) bm_socket_close(s);
            break;
        case 1:   /* half a request */
            if (bm_tcp_connect(&s, "127.0.0.1", f.port, 1000) == BM_OK) {
                bm_socket_send(s, "GET / HTTP", 10);
                bm_socket_close(s);
            }
            break;
        case 2:   /* asked, but did not wait */
            if (bm_tcp_connect(&s, "127.0.0.1", f.port, 1000) == BM_OK) {
                char req[100];
                int n = snprintf(req, sizeof req, "GET /api/state HTTP/1.1\r\nHost: localhost:%u\r\n\r\n",
                                 (unsigned)f.port);
                bm_socket_send(s, req, (size_t)n);
                bm_socket_close(s);
            }
            break;
        case 3:   /* upgraded, greeting unread */
            tc_ws_free(tc_ws_open(f.port, NULL));
            break;
        case 4:   /* in the middle of a frame */
            w = tc_ws_open(f.port, NULL);
            if (w && w->sock) tc_send_all(w->sock, "\x81\xfe\x10\x00zzzz{", 9);
            tc_ws_free(w);
            break;
        default:  /* commands, answers unread */
            w = tc_client(f.port);
            for (int k = 0; w && k < 20; k++) tc_ws_text(w, "{\"op\":\"state.get\",\"seq\":1}");
            tc_ws_free(w);
            break;
        }
    }
    BM_CHECK_STR(tc_result(watch, "{\"op\":\"ping\",\"t\":1"), "ack");
    BM_CHECK(!watch->bad);
    tc_ws_free(watch);
    teardown(&f);
}

/* The folder picker's listing and the sessions folder it chooses. */
BM_TEST(folders_and_the_sessions_root)
{
    fixture f;
    BM_REQUIRE(setup(&f, 0, 0, 0));
    tc_ws *a = tc_client(f.port), *b = tc_client(f.port);
    BM_REQUIRE(a && b);
    char path[BM_PATH_LEN], msg[BM_PATH_LEN + 64];
    static const char *const made[] = { "sessions", "Zeta", "alpha", ".hidden", "Beta/session.json" };
    for (size_t i = 0; i < BM_ARRAY_LEN(made); i++) {
        BM_REQUIRE(bm_path_join(path, sizeof path, f.dir, made[i]));
        BM_REQUIRE(bm_fs_mkdir_p(path) == BM_OK);
    }
    /* Beta holds a session.json that is a file, as a session does. */
    BM_REQUIRE(bm_path_join(path, sizeof path, f.dir, "Beta/session.json"));
    BM_REQUIRE(bm_fs_remove(path) == BM_OK && bm_fs_write_atomic(path, "{}", 2) == BM_OK);
    BM_REQUIRE(bm_path_join(path, sizeof path, f.dir, "file.txt"));
    BM_REQUIRE(bm_fs_write_atomic(path, "x", 1) == BM_OK);

    /* Without "path": the sessions root, here the test's directory.  Only
     * the visible folders, by name. */
    BM_CHECK_STR(tc_result(a, "{\"op\":\"dir.list\""), "ack");
    bm_json *m = tc_wait(a, "dirs", 2000);
    BM_CHECK_STR(tc_str(m, "path"), f.dir);
    BM_CHECK_STR(tc_str(m, "root"), f.dir);
    BM_CHECK_EQ_U(bm_json_len(tc_path(m, "dirs")), 4);
    BM_CHECK_STR(tc_str(m, "dirs.0.name"), "alpha");
    BM_CHECK_STR(tc_str(m, "dirs.1.name"), "Beta");
    BM_CHECK(bm_json_bool(tc_path(m, "dirs.1.session"), false));
    BM_CHECK(!bm_json_bool(tc_path(m, "dirs.0.session"), true));
    BM_CHECK_STR(tc_str(m, "dirs.2.name"), "sessions");
    BM_CHECK_STR(tc_str(m, "dirs.3.name"), "Zeta");
    BM_CHECK(!bm_json_bool(tc_path(m, "more"), true));
    char parent[BM_PATH_LEN];
    bm_strlcpy(parent, f.dir, sizeof parent);
    *strrchr(parent, '/') = '\0';
    BM_CHECK_STR(tc_str(m, "parent"), parent[0] ? parent : "/");
    bm_json_free(m);

    /* Up and down by the text of the path; the top has no parent. */
    snprintf(msg, sizeof msg, "{\"op\":\"dir.list\",\"path\":\"%s/./alpha/../sessions/\"", f.dir);
    BM_CHECK_STR(tc_result(a, msg), "ack");
    m = tc_wait(a, "dirs", 2000);
    BM_REQUIRE(bm_path_join(path, sizeof path, f.dir, "sessions"));
    BM_CHECK_STR(tc_str(m, "path"), path);
    BM_CHECK_STR(tc_str(m, "parent"), f.dir);
    BM_CHECK_EQ_U(bm_json_len(tc_path(m, "dirs")), 0);
    bm_json_free(m);
    BM_CHECK_STR(tc_result(a, "{\"op\":\"dir.list\",\"path\":\"/../..\""), "ack");
    m = tc_wait(a, "dirs", 2000);
    BM_CHECK_STR(tc_str(m, "path"), "/");
    BM_CHECK(bm_json_typeof(tc_path(m, "parent")) == BM_JSON_NULL);
    bm_json_free(m);

    snprintf(msg, sizeof msg, "{\"op\":\"dir.list\",\"path\":\"%s/nothing\"", f.dir);
    BM_CHECK_STR(tc_result(a, msg), "not_found");
    snprintf(msg, sizeof msg, "{\"op\":\"dir.list\",\"path\":\"%s/file.txt\"", f.dir);
    BM_CHECK_STR(tc_result(a, msg), "invalid");
    BM_CHECK_STR(tc_result(a, "{\"op\":\"dir.list\",\"path\":\"tmp\""), "invalid");
    BM_CHECK_STR(tc_result(a, "{\"op\":\"dir.list\",\"path\":7"), "bad_request");

    /* Another sessions folder: everybody's state says so, and the lists and
     * session.new by name go there. */
    BM_CHECK_STR(tc_result(a, "{\"op\":\"session.root\",\"dir\":\"tmp\""), "invalid");
    snprintf(msg, sizeof msg, "{\"op\":\"session.root\",\"dir\":\"%s/nothing\"", f.dir);
    BM_CHECK_STR(tc_result(a, msg), "not_found");
    snprintf(msg, sizeof msg, "{\"op\":\"session.root\",\"dir\":\"%s\"", path);
    BM_CHECK_STR(tc_result(a, msg), "ack");
    tc_ws *both[2] = { a, b };
    for (int i = 0; i < 2; i++) {
        m = tc_wait(both[i], "state", 2000);
        BM_CHECK_STR(tc_str(m, "session.root"), path);
        bm_json_free(m);
    }
    BM_CHECK_STR(tc_result(b, "{\"op\":\"session.new\",\"name\":\"here\""), "ack");
    BM_CHECK_STR(tc_result(b, "{\"op\":\"session.list\""), "ack");
    m = tc_wait(b, "sessions", 2000);
    BM_CHECK_STR(tc_str(m, "root"), path);
    BM_CHECK_STR(tc_str(m, "sessions.0.name"), "here");
    bm_json_free(m);
    tc_ws *c = tc_ws_open(f.port, NULL);
    BM_REQUIRE(c);
    m = tc_wait(c, "hello", 2000);
    BM_CHECK_STR(tc_str(m, "sessions_root"), path);
    bm_json_free(m);

    tc_ws_free(c);
    tc_ws_free(a);
    tc_ws_free(b);
    teardown(&f);
}

BM_TEST(history_is_shared_without_a_session)
{
    fixture f;
    BM_REQUIRE(setup(&f, 0, 0, 0));
    tc_ws *a = tc_client(f.port), *b = tc_client(f.port);
    BM_REQUIRE(a && b);
    BM_CHECK_STR(tc_result(a, "{\"op\":\"state.get\""), "ack");
    bm_json *m = tc_wait(a, "state", 2000);
    BM_REQUIRE(m);
    BM_CHECK(!bm_json_bool(tc_path(m, "session.open"), true));
    BM_CHECK(bm_json_bool(tc_path(m, "session.undo"), false));
    bm_json_free(m);

    /* Same token + target across a different connection is a separate step. */
    char msg[190];
    for (int i = 1; i <= 4; i++) {
        snprintf(msg, sizeof msg, "{\"op\":\"param\",\"t\":\"track\",\"id\":%u,"
                 "\"p\":\"gain\",\"v\":%d,\"gesture\":\"fader-1\"", (unsigned)f.track[0], -i);
        BM_CHECK_STR(tc_result(i == 3 ? b : a, msg), "ack");
    }
    view discard = { 0 };
    BM_REQUIRE(view_sync(&f, a, &discard) && view_sync(&f, b, &discard));
    for (int i = 0; i < 3; i++) {
        BM_CHECK_STR(tc_result(i == 1 ? a : b, "{\"op\":\"session.undo\""), "ack");
        view va = { 0 }, vb = { 0 };
        BM_REQUIRE(view_sync(&f, a, &va) && view_sync(&f, b, &vb));
        const float want[] = { -3.0f, -2.0f, 0.0f };
        BM_CHECK_EQ_I(va.params, 1);
        BM_CHECK_EQ_I(vb.params, 1);
        BM_CHECK_NEAR(va.gain[0], want[i], 0);
        BM_CHECK_NEAR(vb.gain[0], want[i], 0);
    }
    BM_CHECK_STR(tc_result(a, "{\"op\":\"session.redo\""), "ack");
    snprintf(msg, sizeof msg, "{\"op\":\"param\",\"t\":\"track\",\"id\":%u,"
             "\"p\":\"gain\",\"v\":-9,\"gesture\":true", (unsigned)f.track[0]);
    BM_CHECK_STR(tc_result(a, msg), "bad_request");
    /* A rejected edit and a no-op leave the redo branch intact. */
    snprintf(msg, sizeof msg, "{\"op\":\"param\",\"t\":\"track\",\"id\":%u,"
             "\"p\":\"gain\",\"v\":-2", (unsigned)f.track[0]);
    BM_CHECK_STR(tc_result(a, msg), "ack");
    BM_CHECK_STR(tc_result(b, "{\"op\":\"session.redo\""), "ack");
    snprintf(msg, sizeof msg, "{\"op\":\"param\",\"t\":\"track\",\"id\":%u,"
             "\"p\":\"gain\",\"v\":-9", (unsigned)f.track[0]);
    BM_CHECK_STR(tc_result(a, msg), "ack");
    BM_CHECK_STR(tc_result(b, "{\"op\":\"session.redo\""), "state");
    tc_ws_free(a);
    tc_ws_free(b);
    teardown(&f);
}

BM_TEST_MAIN("server", BM_CASE(create_start_stop), BM_CASE(who_may_connect), BM_CASE(open_to_the_network),
             BM_CASE(changes_reach_the_others), BM_CASE(history_is_shared_without_a_session), BM_CASE(folders_and_the_sessions_root), BM_CASE(pages_converge_under_load),
             BM_CASE(lost_events_are_made_good), BM_CASE(silent_clients_are_dropped),
             BM_CASE(a_stuck_client_holds_up_nobody),
             BM_CASE(protocol_violations_close_the_connection), BM_CASE(half_open_connections),
             BM_CASE(abrupt_disconnects))
