/*
 * test_midi_e2e.c - MIDI and automation through everything: controller
 * bytes into the dummy MIDI backend, a page on the WebSocket, bm_app, the
 * engine on the dummy audio backend stepped by hand, the recorder and the
 * automation log.
 */
#include "bm_test.h"
#include "bm_test_util.h"
#include "bm_test_ws.h"
#include "test_automation_util.h"

#include "breadmix/bm_app.h"
#include "breadmix/bm_session.h"
#include "breadmix/bm_audio_dummy.h"
#include "breadmix/bm_midi.h"
#include "breadmix/bm_server.h"

#include <stdatomic.h>

#define TRACKS 4
#define BLOCK  256u

typedef struct fixture {
    char              dir[512];
    bm_audio_backend *audio;
    bm_midi_backend  *midi;
    bm_app           *app;
    bm_server        *server;
    tc_ws            *w;
    uint32_t          track[TRACKS], bus[2];
} fixture;

static bool setup(fixture *f)
{
    memset(f, 0, sizeof *f);
    bm_platform_init();
    bm_log_set_level(BM_LOG_ERROR);
    if (!bm_test_tmpdir(f->dir, sizeof f->dir, "midi-e2e")) return false;
    bm_dummy_options d;
    memset(&d, 0, sizeof d);
    d.pace = BM_DUMMY_PACE_MANUAL;
    d.signal = BM_DUMMY_SIG_COUNTER;
    d.n_devices = 1;
    d.in_channels[0] = TRACKS;
    f->audio = bm_audio_dummy_create(&d);
    f->midi = bm_midi_dummy_create();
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
    if (bm_app_engine_start(f->app) != BM_OK || bm_audio_dummy_step(f->audio, 4) != 4) return false;
    bm_model *m = malloc(sizeof *m);
    if (!m) return false;
    bm_app_get_model(f->app, m);
    f->bus[0] = m->buses[0].id;
    f->bus[1] = m->buses[1].id;
    free(m);

    bm_server_config sc;
    memset(&sc, 0, sizeof sc);
    sc.app = f->app;
    sc.web_root = f->dir;
    f->server = bm_server_create(&sc);
    if (!f->server || bm_server_start(f->server) != BM_OK) return false;
    f->w = tc_client(bm_server_port(f->server));
    return f->w && !strcmp(tc_result(f->w, "{\"op\":\"session.new\",\"name\":\"e2e\""), "ack");
}

static void teardown(fixture *f)
{
    tc_ws_free(f->w);
    bm_server_destroy(f->server);
    bm_app_destroy(f->app);
    if (f->midi) f->midi->vt->destroy(f->midi);
    if (f->audio) f->audio->vt->destroy(f->audio);
    bm_test_rmtree(f->dir);
    bm_log_set_level(BM_LOG_INFO);
}

static void cc(fixture *f, uint8_t channel, uint8_t number, uint8_t value)
{
    const uint8_t b[] = { (uint8_t)(0xB0 | channel), number, value };
    BM_CHECK_EQ_I(bm_midi_dummy_inject(f->midi, 0, b, 3), BM_OK);
}

/* The next `midi` message; the caller frees it. */
static bm_json *midi_msg(fixture *f)
{
    bm_json *m = tc_wait(f->w, "midi", 5000);
    BM_CHECK(m != NULL);
    return m;
}

static size_t n_mappings(const bm_json *midi)
{
    return bm_json_len(bm_json_get(midi, "mappings"));
}

/* Arms learn for a target ('"t":"track","id":3,"p":"gain"'), moves the
 * controller and leaves the `midi` message that shows the mapping. */
static bm_json *learn(fixture *f, const char *target, uint8_t channel, uint8_t number)
{
    char msg[200];
    snprintf(msg, sizeof msg, "{\"op\":\"midi.learn\",%s", target);
    BM_CHECK_STR(tc_result(f->w, msg), "ack");
    bm_json *m = midi_msg(f);
    BM_CHECK(bm_json_typeof(bm_json_get(m, "learn")) == BM_JSON_OBJECT);
    bm_json_free(m);
    cc(f, channel, number, 64);
    m = midi_msg(f);
    BM_CHECK(bm_json_typeof(bm_json_get(m, "learn")) == BM_JSON_NULL);
    return m;
}

/* Where in the list the controller is, or -1. */
static int mapping_at(const bm_json *midi, uint8_t channel, uint8_t number)
{
    for (size_t i = 0; i < n_mappings(midi); i++) {
        char a[32], b[32];
        snprintf(a, sizeof a, "mappings.%u.cc", (unsigned)i);
        snprintf(b, sizeof b, "mappings.%u.channel", (unsigned)i);
        if (tc_num(midi, a) == number && tc_num(midi, b) == channel) return (int)i;
    }
    return -1;
}

static const char *member(const bm_json *midi, int i, const char *name)
{
    static char out[64];
    char path[64];
    snprintf(path, sizeof path, "mappings.%d.%s", i, name);
    const bm_json *v = tc_path(midi, path);
    if (bm_json_typeof(v) == BM_JSON_NUMBER)
        snprintf(out, sizeof out, "%g", bm_json_num(v, 0));
    else
        bm_strlcpy(out, bm_json_str(v, "-"), sizeof out);
    return out;
}

/* ---- learn --------------------------------------------------------------- */

BM_TEST(learn_over_the_protocol)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    char t[200];

    /* A fader, a send, a bus fader, the master, a mute. */
    snprintf(t, sizeof t, "\"t\":\"track\",\"id\":%u,\"p\":\"gain\"", (unsigned)f.track[0]);
    bm_json *m = learn(&f, t, 0, 7);
    BM_CHECK_EQ_U(n_mappings(m), 1);
    BM_CHECK_STR(member(m, 0, "port"), "dummy-midi:0");
    BM_CHECK_STR(member(m, 0, "t"), "track");
    BM_CHECK_STR(member(m, 0, "p"), "gain");
    bm_json_free(m);
    snprintf(t, sizeof t, "\"t\":\"track\",\"id\":%u,\"p\":\"send\",\"bus\":%u", (unsigned)f.track[1],
             (unsigned)f.bus[1]);
    m = learn(&f, t, 0, 20);
    char want[16];
    snprintf(want, sizeof want, "%u", (unsigned)f.bus[1]);
    BM_CHECK_STR(member(m, mapping_at(m, 0, 20), "bus"), want);
    bm_json_free(m);
    snprintf(t, sizeof t, "\"t\":\"bus\",\"id\":%u,\"p\":\"gain\"", (unsigned)f.bus[0]);
    bm_json_free(learn(&f, t, 1, 7));
    bm_json_free(learn(&f, "\"t\":\"master\",\"p\":\"gain\"", 0, 9));
    snprintf(t, sizeof t, "\"t\":\"track\",\"id\":%u,\"p\":\"mute\"", (unsigned)f.track[0]);
    m = learn(&f, t, 0, 40);
    BM_CHECK_EQ_U(n_mappings(m), 5);
    bm_json_free(m);

    /* Moves reach the page, with the value of the taper. */
    static const uint8_t values[] = { 127, 0, 1, 100, 64, 85 };
    for (size_t i = 0; i < sizeof values; i++) {
        cc(&f, 0, 7, values[i]);
        bm_json *p = tc_wait(f.w, "param", 5000);
        BM_REQUIRE(p);
        BM_CHECK_STR(tc_str(p, "src"), "midi");
        BM_CHECK_STR(tc_str(p, "p"), "gain");
        BM_CHECK_EQ_I(tc_num(p, "id"), f.track[0]);
        BM_CHECK_NEAR(tc_num(p, "v"), -60.0 + 72.0 * sqrt(values[i] / 127.0), 1e-3);
        bm_json_free(p);
    }
    cc(&f, 0, 40, 127);
    bm_json *p = tc_wait(f.w, "param", 5000);
    BM_REQUIRE(p);
    BM_CHECK_STR(tc_str(p, "p"), "mute");
    BM_CHECK_EQ_I(tc_num(p, "v"), 1);
    bm_json_free(p);
    teardown(&f);
}

/* ---- the edge cases ------------------------------------------------------ */

/* The mapping state a page would show now. */
static bm_json *midi_now(fixture *f)
{
    BM_CHECK_STR(tc_result(f->w, "{\"op\":\"state.get\""), "ack");
    return midi_msg(f);
}

BM_TEST(edge_cases)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    char t0[200], t1[200], msg[1024];
    snprintf(t0, sizeof t0, "\"t\":\"track\",\"id\":%u,\"p\":\"gain\"", (unsigned)f.track[0]);
    snprintf(t1, sizeof t1, "\"t\":\"track\",\"id\":%u,\"p\":\"gain\"", (unsigned)f.track[1]);

    /* The controller moves over to the new parameter. */
    bm_json_free(learn(&f, t0, 0, 7));
    bm_json *m = learn(&f, t1, 0, 7);
    BM_CHECK_EQ_U(n_mappings(m), 1);
    snprintf(msg, sizeof msg, "%u", (unsigned)f.track[1]);
    BM_CHECK_STR(member(m, 0, "id"), msg);
    bm_json_free(m);
    /* The parameter takes the new controller, the old one is free. */
    m = learn(&f, t1, 0, 8);
    BM_CHECK_EQ_U(n_mappings(m), 1);
    BM_CHECK_EQ_I(mapping_at(m, 0, 7), -1);
    bm_json_free(m);

    /* Cancel: the next move maps nothing.  Arming again replaces. */
    snprintf(msg, sizeof msg, "{\"op\":\"midi.learn\",%s", t0);
    BM_CHECK_STR(tc_result(f.w, msg), "ack");
    BM_CHECK_STR(tc_result(f.w, "{\"op\":\"midi.learn.cancel\""), "ack");
    cc(&f, 0, 7, 10);
    m = midi_now(&f);
    BM_CHECK_EQ_U(n_mappings(m), 1);
    BM_CHECK(bm_json_typeof(bm_json_get(m, "learn")) == BM_JSON_NULL);
    bm_json_free(m);

    /* Unmap; twice is an error. */
    snprintf(msg, sizeof msg, "{\"op\":\"midi.unmap\",%s", t1);
    BM_CHECK_STR(tc_result(f.w, msg), "ack");
    BM_CHECK_STR(tc_result(f.w, msg), "not_found");
    cc(&f, 0, 8, 10);

    /* What cannot be learned. */
    snprintf(msg, sizeof msg, "{\"op\":\"midi.learn\",\"t\":\"track\",\"id\":%u,\"p\":\"arm\"",
             (unsigned)f.track[0]);
    BM_CHECK_STR(tc_result(f.w, msg), "invalid");
    BM_CHECK_STR(tc_result(f.w, "{\"op\":\"midi.learn\",\"t\":\"track\",\"id\":999,\"p\":\"gain\""),
                 "not_found");
    BM_CHECK_STR(tc_result(f.w, "{\"op\":\"midi.learn\",\"t\":\"master\",\"p\":\"solo\""), "invalid");

    /* A removed track takes its mapping along, and an armed learn. */
    bm_json_free(learn(&f, t0, 0, 7));
    bm_json_free(learn(&f, t1, 0, 8));
    snprintf(msg, sizeof msg, "{\"op\":\"midi.learn\",\"t\":\"track\",\"id\":%u,\"p\":\"pan\"",
             (unsigned)f.track[1]);
    BM_CHECK_STR(tc_result(f.w, msg), "ack");
    snprintf(msg, sizeof msg, "{\"op\":\"track.remove\",\"id\":%u", (unsigned)f.track[1]);
    BM_CHECK_STR(tc_result(f.w, msg), "ack");
    m = midi_now(&f);
    BM_CHECK_EQ_U(n_mappings(m), 1);
    BM_CHECK_EQ_I(mapping_at(m, 0, 8), -1);
    BM_CHECK(bm_json_typeof(bm_json_get(m, "learn")) == BM_JSON_NULL);
    bm_json_free(m);
    cc(&f, 0, 8, 3);                              /* and nothing happens */
    /* The same for a send whose bus goes. */
    char s[200];
    snprintf(s, sizeof s, "\"t\":\"track\",\"id\":%u,\"p\":\"send\",\"bus\":%u", (unsigned)f.track[0],
             (unsigned)f.bus[1]);
    bm_json_free(learn(&f, s, 0, 30));
    snprintf(msg, sizeof msg, "{\"op\":\"midi.learn\",%s", s);
    BM_CHECK_STR(tc_result(f.w, msg), "ack");
    snprintf(msg, sizeof msg, "{\"op\":\"bus.remove\",\"id\":%u", (unsigned)f.bus[1]);
    BM_CHECK_STR(tc_result(f.w, msg), "ack");
    m = midi_now(&f);
    BM_CHECK_EQ_U(n_mappings(m), 1);
    BM_CHECK(bm_json_typeof(bm_json_get(m, "learn")) == BM_JSON_NULL);
    bm_json_free(m);
    cc(&f, 0, 30, 3);

    /* Mappings are in session.json: undone unmap survives opening again. */
    BM_CHECK_STR(tc_result(f.w, "{\"op\":\"session.save\""), "ack");
    snprintf(msg, sizeof msg, "{\"op\":\"midi.unmap\",%s", t0);
    BM_CHECK_STR(tc_result(f.w, msg), "ack");
    BM_CHECK_STR(tc_result(f.w, "{\"op\":\"session.undo\""), "ack");
    snprintf(msg, sizeof msg, "{\"op\":\"midi.learn\",%s", t0);
    BM_CHECK_STR(tc_result(f.w, msg), "ack");
    snprintf(msg, sizeof msg, "{\"op\":\"session.open\",\"dir\":\"%s/e2e\"", f.dir);
    BM_CHECK_STR(tc_result(f.w, msg), "ack");
    m = midi_now(&f);
    BM_CHECK_EQ_U(n_mappings(m), 1);
    BM_CHECK_EQ_I(mapping_at(m, 0, 7), 0);
    BM_CHECK(bm_json_typeof(bm_json_get(m, "learn")) == BM_JSON_NULL);   /* of the old session */
    bm_json_free(m);
    cc(&f, 0, 7, 127);
    bm_json *p = tc_wait(f.w, "param", 5000);
    BM_REQUIRE(p);
    BM_CHECK_NEAR(tc_num(p, "v"), 12.0, 0);
    bm_json_free(p);
    teardown(&f);
}

/* ---- a take -------------------------------------------------------------- */

static uint32_t rnd(uint64_t *s)
{
    *s ^= *s << 13;
    *s ^= *s >> 7;
    *s ^= *s << 17;
    return (uint32_t)(*s >> 32);
}

typedef struct expected {
    bm_frames_t frame;
    uint32_t    strip_id, bus_id;
    uint8_t     kind, param;
    float       value;
} expected;

/* Waits until a `transport` message says so. */
static bool transport_is(fixture *f, const char *state)
{
    for (int i = 0; i < 100; i++) {
        bm_json *t = tc_wait(f->w, "transport", 5000);
        const bool ok = t && !strcmp(tc_str(t, "state"), state);
        bm_json_free(t);
        if (ok) return true;
        if (!t) return false;
    }
    return false;
}

BM_TEST(a_take_logs_every_move)
{
    enum { MOVES = 20000 };
    fixture f;
    BM_REQUIRE(setup(&f));
    char t[200], msg[1024];

    /* Ten mapped parameters: faders, sends, a bus, the master, a mute. */
    static struct { uint8_t cc, kind, param; uint32_t strip, bus; } map[10];
    for (int i = 0; i < 4; i++) {
        map[i].cc = (uint8_t)(1 + i), map[i].kind = BM_STRIP_TRACK, map[i].param = BM_PARAM_GAIN;
        map[i].strip = f.track[i];
    }
    for (int i = 4; i < 7; i++) {
        map[i].cc = (uint8_t)(20 + i), map[i].kind = BM_STRIP_TRACK, map[i].param = BM_PARAM_SEND;
        map[i].strip = f.track[i - 4], map[i].bus = f.bus[i & 1];
    }
    map[7].cc = 50, map[7].kind = BM_STRIP_BUS, map[7].param = BM_PARAM_GAIN, map[7].strip = f.bus[0];
    map[8].cc = 51, map[8].kind = BM_STRIP_MASTER, map[8].param = BM_PARAM_GAIN;
    map[9].cc = 52, map[9].kind = BM_STRIP_TRACK, map[9].param = BM_PARAM_MUTE, map[9].strip = f.track[2];
    static const char *const kinds[] = { "track", "bus", "master" };
    for (int i = 0; i < 10; i++) {
        int n = snprintf(t, sizeof t, "\"t\":\"%s\",\"id\":%u,\"p\":\"%s\"", kinds[map[i].kind],
                         (unsigned)map[i].strip, map[i].param == BM_PARAM_GAIN ? "gain"
                                                 : map[i].param == BM_PARAM_SEND ? "send" : "mute");
        if (map[i].bus) snprintf(t + n, sizeof t - (size_t)n, ",\"bus\":%u", (unsigned)map[i].bus);
        bm_json_free(learn(&f, t, 0, map[i].cc));
    }
    cc(&f, 0, 1, 100);                                  /* a value that is not the default */
    BM_CHECK_EQ_I(bm_audio_dummy_step(f.audio, 2), 2);

    BM_CHECK_STR(tc_result(f.w, "{\"op\":\"transport.record\""), "ack");
    /* Between the order and the first block: part of the state at frame 0. */
    cc(&f, 0, 2, 33);
    BM_CHECK_EQ_I(bm_audio_dummy_step(f.audio, 1), 1);
    BM_CHECK(transport_is(&f, "recording"));

    static expected ex[MOVES + 100];
    uint32_t n = 0;
    uint64_t seed = 7;
    float now[10], pan = 0.0f;        /* values as they are: a repeat is no event */
    for (int i = 0; i < 10; i++) now[i] = map[i].param == BM_PARAM_SEND ? BM_GAIN_MIN_DB : 0.0f;
    now[0] = bm_cc_to_db(100);
    /* The first block was applied with CC 2 in it, at take frame 0. */
    ex[n++] = (expected){ 0, f.track[1], 0, BM_STRIP_TRACK, BM_PARAM_GAIN, bm_cc_to_db(33) };
    now[1] = bm_cc_to_db(33);
    uint64_t block = 1;
    while (n < MOVES) {
        const uint32_t k = rnd(&seed) % 6;
        for (uint32_t i = 0; i < k; i++) {
            const uint32_t at = rnd(&seed) % 10;
            const uint8_t v = rnd(&seed) & 0x7F;
            const float value = bm_midi_cc_to_value((bm_param)map[at].param, v);
            cc(&f, 0, map[at].cc, v);
            if (value == now[at]) continue;
            ex[n++] = (expected){ block * BLOCK, map[at].strip, map[at].bus, map[at].kind,
                                  map[at].param, value };
            now[at] = value;
        }
        /* And one from the page. */
        if (rnd(&seed) % 50 == 0) {
            const float v = -(float)(rnd(&seed) % 500) / 512.0f;
            BM_CHECK_EQ_I(bm_app_set_param(f.app, BM_STRIP_TRACK, f.track[3], BM_PARAM_PAN, 0, v,
                                           BM_ORIGIN_UI, 1), BM_OK);
            if (v != pan)
                ex[n++] = (expected){ block * BLOCK, f.track[3], 0, BM_STRIP_TRACK, BM_PARAM_PAN, v };
            pan = v;
        }
        const int blocks = 1 + (int)(rnd(&seed) % 3);
        BM_CHECK_EQ_I(bm_audio_dummy_step(f.audio, (uint32_t)blocks), blocks);
        block += (uint64_t)blocks;
    }
    BM_CHECK_STR(tc_result(f.w, "{\"op\":\"transport.stop\""), "ack");
    BM_CHECK_EQ_I(bm_audio_dummy_step(f.audio, 1), 1);
    BM_CHECK(transport_is(&f, "stopped"));

    char take[600];
    snprintf(take, sizeof take, "%s/e2e/takes/0001", f.dir);
    at_log l;
    BM_REQUIRE(at_log_read(&l, take));
    BM_CHECK_EQ_U(l.bad, 0);
    uint64_t e = 0, wrong = 0;
    for (uint64_t i = 0; i < l.n; i++) {
        const bm_auto_event *v = &l.ev[i];
        if (v->flags & BM_AUTO_KEYFRAME) {
            /* The state at frame 0: CC 1 was moved before. */
            if (v->frame == 0 && v->strip_kind == BM_STRIP_TRACK && v->strip_id == f.track[0] &&
                v->param == BM_PARAM_GAIN)
                BM_CHECK_NEAR(v->value, bm_cc_to_db(100), 0);
            continue;
        }
        if (e >= n || v->frame != ex[e].frame || v->strip_id != ex[e].strip_id ||
            v->bus_id != ex[e].bus_id || v->strip_kind != ex[e].kind || v->param != ex[e].param ||
            v->value != ex[e].value) {
            if (wrong++ < 5)
                fprintf(stderr, "    event %llu: frame %llu value %g, expected %llu %g\n",
                        (unsigned long long)e, (unsigned long long)v->frame, (double)v->value,
                        (unsigned long long)(e < n ? ex[e].frame : 0), (double)(e < n ? ex[e].value : 0));
        }
        e++;
    }
    BM_CHECK_EQ_U(wrong, 0);
    BM_CHECK_EQ_U(e, n);
    printf("   %llu moves logged, all at the sample, strip and value expected\n",
           (unsigned long long)e);

    /* The export is there, and over HTTP; again on demand. */
    mid_file mf;
    snprintf(msg, sizeof msg, "%s/automation.mid", take);
    BM_CHECK(mid_read(&mf, msg));
    BM_CHECK(mf.n > 1000);
    mid_free(&mf);
    tc_response r = tc_http(bm_server_port(f.server), "GET", "/api/takes/1/automation.mid", NULL);
    BM_CHECK_EQ_I(r.status, 200);
    tc_response_free(&r);
    bm_fs_remove(msg);
    BM_CHECK_STR(tc_result(f.w, "{\"op\":\"take.export_midi\",\"take\":1"), "ack");
    BM_CHECK_EQ_I(bm_fs_stat(msg, NULL), BM_OK);
    BM_CHECK_STR(tc_result(f.w, "{\"op\":\"take.export_midi\",\"take\":2"), "not_found");
    BM_CHECK_STR(tc_result(f.w, "{\"op\":\"take.export_midi\""), "bad_request");
    at_log_free(&l);
    teardown(&f);
}

/* ---- the path of a move does not go through the rest ----------------------- */

/* The hook is set before the daemon's threads start and removed when they have
 * ended (bm_platform.h): one of the server's writes the waveform caches.  It
 * does nothing while g_slow is 0. */
static atomic_int g_slow;

static int slow_hook(void *user, bm_fs_fault *fault)
{
    (void)user;
    if (fault->op == BM_FS_OP_SYNC && atomic_load(&g_slow) > 0) {
        atomic_fetch_sub(&g_slow, 1);
        bm_sleep_ns(400000000);                       /* a disk that has fallen asleep */
    }
    return BM_OK;
}

typedef struct ask_job {
    fixture *f;
    const char *msg;
    atomic_bool done;
} ask_job;

static void ask_thread(void *arg)
{
    ask_job *j = arg;
    (void)tc_result(j->f->w, j->msg);
    atomic_store(&j->done, true);
}

BM_TEST(a_move_waits_for_nothing)
{
    fixture f;
    bm_fs_set_fault_hook(slow_hook, NULL);
    BM_REQUIRE(setup(&f));
    char t[200];
    snprintf(t, sizeof t, "\"t\":\"track\",\"id\":%u,\"p\":\"gain\"", (unsigned)f.track[0]);
    bm_json_free(learn(&f, t, 0, 7));

    /* Starting a take syncs six files; each takes 0.4 s here.  Moves during
     * that must return at once, and the engine must see them. */
    atomic_store(&g_slow, 100);
    ask_job j = { .f = &f, .msg = "{\"op\":\"transport.record\"" };
    atomic_init(&j.done, false);
    bm_thread *th = bm_thread_create("ask", BM_PRIO_NORMAL, ask_thread, &j);
    BM_REQUIRE(th);
    uint64_t worst = 0;
    int moves = 0;
    for (int i = 0; !atomic_load(&j.done); i++) {
        const uint64_t t0 = bm_time_ns();
        cc(&f, 0, 7, (uint8_t)(i & 0x7F));
        const uint64_t dt = bm_time_ns() - t0;
        if (dt > worst) worst = dt;
        moves++;
        bm_sleep_ns(3000000);
    }
    bm_thread_join(th);
    atomic_store(&g_slow, 0);
    printf("   %d moves while a take was being started on a slow disk: the slowest took %.2f ms\n",
           moves, (double)worst / 1e6);
    BM_CHECK(moves > 20);
    BM_CHECK(worst < 100000000ull);

    /* What was moved before the take began is the state at frame 0. */
    BM_CHECK_EQ_I(bm_audio_dummy_step(f.audio, 20), 20);
    BM_CHECK_STR(tc_result(f.w, "{\"op\":\"transport.stop\""), "ack");
    BM_CHECK_EQ_I(bm_audio_dummy_step(f.audio, 2), 2);
    BM_CHECK(transport_is(&f, "stopped"));
    static bm_model m;
    bm_app_get_model(f.app, &m);
    char take[600];
    snprintf(take, sizeof take, "%s/e2e/takes/0001", f.dir);
    bm_autolog *log;
    static bm_auto_event st[BM_AUTOLOG_MAX_STATE];
    BM_REQUIRE(bm_autolog_open(&log, take) == BM_OK);
    const int ns = bm_autolog_seek(log, 0, st, BM_AUTOLOG_MAX_STATE);
    int found = 0;
    for (int i = 0; i < ns; i++)
        if (st[i].strip_id == f.track[0] && st[i].param == BM_PARAM_GAIN) {
            BM_CHECK_NEAR(st[i].value, m.tracks[0].gain_db, 0);
            found++;
        }
    BM_CHECK_EQ_I(found, 1);
    bm_autolog_close(log);
    teardown(&f);
    bm_fs_set_fault_hook(NULL, NULL);
}

/* A fader that never stops while the server cannot read must not push out the
 * events that say what happened; the moves give way. */
BM_TEST(moves_do_not_push_out_other_events)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    char t[200];
    snprintf(t, sizeof t, "\"t\":\"track\",\"id\":%u,\"p\":\"gain\"", (unsigned)f.track[0]);
    bm_json_free(learn(&f, t, 0, 7));
    tc_ws_free(f.w);
    f.w = NULL;
    bm_server_destroy(f.server);          /* nobody polls now but this test */
    f.server = NULL;
    static bm_app_event ev[1024];
    while (bm_app_poll(f.app, ev, 1024) > 0) {
    }
    for (int i = 0; i < 2000; i++) {
        cc(&f, 0, 7, (uint8_t)(i % 127));
        if (i == 1000) bm_app_devices_changed(f.app);
        if (i % 500 == 0) BM_CHECK_EQ_I(bm_audio_dummy_step(f.audio, 1), 1);
    }
    bm_app_devices_changed(f.app);
    const int n = bm_app_poll(f.app, ev, 1024);
    int devices = 0, states = 0, params = 0;
    for (int i = 0; i < n; i++) {
        devices += ev[i].type == BM_APP_EVT_DEVICES;
        states += ev[i].type == BM_APP_EVT_STATE;
        params += ev[i].type == BM_APP_EVT_PARAM;
    }
    BM_CHECK_EQ_I(devices, 2);
    BM_CHECK_EQ_I(states, 1);
    BM_CHECK_EQ_I(params, 0);
    teardown(&f);
}

BM_TEST(a_pending_learn_is_flushed_before_replacement)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    tc_ws_free(f.w);
    f.w = NULL;
    bm_server_destroy(f.server);     /* no poll can harvest the catch now */
    f.server = NULL;
    BM_REQUIRE(bm_app_midi_learn(f.app, BM_STRIP_TRACK, f.track[0], BM_PARAM_GAIN, 0) == BM_OK);
    cc(&f, 0, 7, 65);
    BM_REQUIRE(bm_app_session_new(f.app, "next", 0, 0) == BM_OK);
    char dir[BM_PATH_LEN];
    BM_REQUIRE(bm_path_join(dir, sizeof dir, f.dir, "e2e"));
    bm_model *m = malloc(sizeof *m);
    BM_REQUIRE(m);
    BM_REQUIRE(bm_session_load(dir, m) == BM_OK);
    BM_REQUIRE(m->n_mappings == 1);
    BM_CHECK_EQ_U(m->mappings[0].cc, 7);
    BM_CHECK_EQ_U(m->mappings[0].strip_id, f.track[0]);
    free(m);
    teardown(&f);
}

/* A controller caught while session.open is under way (learn was armed in the
 * old session) is not mapped in the new one, and the MIDI thread did not
 * wait for the opening. */
BM_TEST(a_catch_does_not_cross_into_another_session)
{
    fixture f;
    bm_fs_set_fault_hook(slow_hook, NULL);
    BM_REQUIRE(setup(&f));
    BM_CHECK_STR(tc_result(f.w, "{\"op\":\"session.save\""), "ack");
    char t[200], msg[700], dir[700];
    snprintf(dir, sizeof dir, "%s/e2e/takes/0001", f.dir);
    BM_CHECK_STR(tc_result(f.w, "{\"op\":\"transport.record\""), "ack");
    BM_CHECK_EQ_I(bm_audio_dummy_step(f.audio, 20), 20);
    BM_CHECK_STR(tc_result(f.w, "{\"op\":\"transport.stop\""), "ack");
    BM_CHECK_EQ_I(bm_audio_dummy_step(f.audio, 2), 2);
    BM_CHECK(transport_is(&f, "stopped"));
    char marker[800];
    snprintf(marker, sizeof marker, "%s/RECORDING", dir);
    BM_CHECK_EQ_I(bm_fs_write_atomic(marker, "x", 1), BM_OK);   /* the open has to repair it */

    snprintf(t, sizeof t, "{\"op\":\"midi.learn\",\"t\":\"track\",\"id\":%u,\"p\":\"gain\"",
             (unsigned)f.track[0]);
    BM_CHECK_STR(tc_result(f.w, t), "ack");
    atomic_store(&g_slow, 100);
    snprintf(msg, sizeof msg, "{\"op\":\"session.open\",\"dir\":\"%s/e2e\"", f.dir);
    ask_job j = { .f = &f, .msg = msg };
    atomic_init(&j.done, false);
    bm_thread *th = bm_thread_create("ask", BM_PRIO_NORMAL, ask_thread, &j);
    BM_REQUIRE(th);
    bm_sleep_ns(150000000);                                     /* inside the repair */
    BM_CHECK(!atomic_load(&j.done));
    const uint64_t t0 = bm_time_ns();
    cc(&f, 0, 7, 5);
    BM_CHECK(bm_time_ns() - t0 < 100000000ull);
    atomic_store(&g_slow, 0);
    bm_thread_join(th);
    bm_json *m = midi_now(&f);
    BM_CHECK_EQ_U(n_mappings(m), 0);
    BM_CHECK(bm_json_typeof(bm_json_get(m, "learn")) == BM_JSON_NULL);
    bm_json_free(m);
    teardown(&f);
    bm_fs_set_fault_hook(NULL, NULL);
}

/* ---- AUTOMATION and the lanes -------------------------------------------- */

/* AUTOMATION off while LIVE: a controller moves nothing (learn still
 * works).  On again, it does.  The muted lanes are in `transport`. */
BM_TEST(automation_off_keeps_controllers_out_of_live)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    char t[200];
    snprintf(t, sizeof t, "\"t\":\"track\",\"id\":%u,\"p\":\"gain\"", (unsigned)f.track[0]);
    bm_json_free(learn(&f, t, 0, 7));

    BM_CHECK_STR(tc_result(f.w, "{\"op\":\"transport.set\",\"automation\":false"), "ack");
    bm_json *m = tc_wait(f.w, "transport", 5000);
    BM_REQUIRE(m);
    BM_CHECK(bm_json_typeof(bm_json_get(m, "automation")) == BM_JSON_BOOL &&
             !bm_json_bool(bm_json_get(m, "automation"), true));
    bm_json_free(m);
    cc(&f, 0, 7, 127);
    m = tc_wait(f.w, "param", 300);
    BM_CHECK(m == NULL);
    bm_json_free(m);
    bm_model *model = malloc(sizeof *model);
    BM_REQUIRE(model);
    bm_app_get_model(f.app, model);
    BM_CHECK_NEAR(model->tracks[0].gain_db, 0.0, 0);

    /* Learn is not a move: it works. */
    snprintf(t, sizeof t, "\"t\":\"track\",\"id\":%u,\"p\":\"gain\"", (unsigned)f.track[1]);
    m = learn(&f, t, 0, 8);
    BM_CHECK_EQ_U(n_mappings(m), 2);
    bm_json_free(m);

    BM_CHECK_STR(tc_result(f.w, "{\"op\":\"transport.set\",\"automation\":true"), "ack");
    cc(&f, 0, 7, 127);
    m = tc_wait(f.w, "param", 5000);
    BM_REQUIRE(m);
    BM_CHECK_STR(tc_str(m, "src"), "midi");
    BM_CHECK_NEAR(tc_num(m, "v"), 12.0, 1e-3);
    bm_json_free(m);

    /* Muted lanes. */
    snprintf(t, sizeof t, "{\"op\":\"lane.mute\",\"t\":\"track\",\"id\":%u,\"p\":\"send\",\"bus\":%u,\"v\":true",
             (unsigned)f.track[2], (unsigned)f.bus[1]);
    BM_CHECK_STR(tc_result(f.w, t), "ack");
    m = tc_wait(f.w, "transport", 5000);
    BM_REQUIRE(m);
    BM_CHECK_EQ_U(bm_json_len(bm_json_get(m, "muted_lanes")), 1);
    BM_CHECK_STR(tc_str(m, "muted_lanes.0.p"), "send");
    BM_CHECK_EQ_I(tc_num(m, "muted_lanes.0.id"), f.track[2]);
    BM_CHECK_EQ_I(tc_num(m, "muted_lanes.0.bus"), f.bus[1]);
    bm_json_free(m);
    snprintf(t, sizeof t, "{\"op\":\"lane.mute\",\"t\":\"track\",\"id\":%u,\"p\":\"arm\",\"v\":true", (unsigned)f.track[2]);
    BM_CHECK_STR(tc_result(f.w, t), "invalid");
    BM_CHECK_STR(tc_result(f.w, "{\"op\":\"lane.mute\",\"t\":\"track\",\"id\":9999,\"p\":\"gain\",\"v\":true"), "not_found");
    snprintf(t, sizeof t, "{\"op\":\"lane.mute\",\"t\":\"track\",\"id\":%u,\"p\":\"gain\"", (unsigned)f.track[2]);
    BM_CHECK_STR(tc_result(f.w, t), "bad_request");
    BM_CHECK_STR(tc_result(f.w, "{\"op\":\"lanes.unmute\""), "ack");
    m = tc_wait(f.w, "transport", 5000);
    BM_REQUIRE(m);
    BM_CHECK_EQ_U(bm_json_len(bm_json_get(m, "muted_lanes")), 0);
    bm_json_free(m);
    free(model);
    teardown(&f);
}

BM_TEST_MAIN("midi e2e",
             BM_CASE(learn_over_the_protocol),
             BM_CASE(edge_cases),
             BM_CASE(a_take_logs_every_move),
             BM_CASE(a_move_waits_for_nothing),
             BM_CASE(moves_do_not_push_out_other_events),
             BM_CASE(a_pending_learn_is_flushed_before_replacement),
             BM_CASE(a_catch_does_not_cross_into_another_session),
             BM_CASE(automation_off_keeps_controllers_out_of_live))
