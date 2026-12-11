/*
 * test_server_sidechain.c - external side-chains over the protocol and in
 * session.json (docs/PROTOCOL.md 5.9, SESSION_FORMAT.md 3): which effects
 * have one in `hello`, insert_sidechain and what it checks, the slot's
 * "sidechain" in `state` for every client, the track's id kept when the
 * track goes and through a save and an open, and session files with
 * side-chains that are wrong.
 */
#include <math.h>

#include "bm_test.h"
#include "bm_test_util.h"
#include "bm_test_ws.h"

#include "breadmix/bm_app.h"
#include "breadmix/bm_audio_dummy.h"
#include "breadmix/bm_fx.h"
#include "breadmix/bm_platform.h"
#include "breadmix/bm_server.h"
#include "breadmix/bm_session.h"

typedef struct fixture {
    char              dir[512];
    char              sdir[600];
    bm_audio_backend *audio;
    bm_midi_backend  *midi;
    bm_app           *app;
    bm_server        *server;
    uint16_t          port;
    uint32_t          kick, music;
    uint32_t          bus;
} fixture;

static bool setup(fixture *f)
{
    memset(f, 0, sizeof *f);
    bm_platform_init();
    bm_log_set_level(BM_LOG_ERROR);
    if (!bm_test_tmpdir(f->dir, sizeof f->dir, "server-sidechain")) return false;
    if (!bm_path_join(f->sdir, sizeof f->sdir, f->dir, "sc")) return false;
    bm_dummy_options d;
    memset(&d, 0, sizeof d);
    d.n_devices = 1;
    d.in_channels[0] = 2;
    f->audio = bm_audio_dummy_create(&d);
    f->midi = bm_midi_backend_create("dummy");
    bm_app_config ac = { f->audio, f->midi, f->dir, NULL };
    f->app = bm_app_create(&ac);
    if (!f->app) return false;
    bm_settings set = { .sample_rate = BM_DEFAULT_SAMPLE_RATE, .bit_depth = BM_DEFAULT_BIT_DEPTH,
                        .block_frames = BM_DEFAULT_BLOCK_FRAMES, .n_devices = 1,
                        .devices = { { .id = "dummy:0" } }, .clock_master = "dummy:0" };
    if (bm_app_set_settings(f->app, &set) != BM_OK) return false;
    bm_input_ref k = { "dummy:0", 0 }, m = { "dummy:0", 1 };
    if (bm_app_track_add(f->app, "Kick", 1, &k, &f->kick) != BM_OK ||
        bm_app_track_add(f->app, "Music", 1, &m, &f->music) != BM_OK)
        return false;
    bm_model *mm = calloc(1, sizeof *mm);
    if (!mm) return false;
    bm_app_get_model(f->app, mm);
    f->bus = mm->buses[0].id;
    free(mm);
    if (bm_app_session_new(f->app, f->sdir, 0, 0) != BM_OK) return false;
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
    if (f->midi) f->midi->vt->destroy(f->midi);
    if (f->audio) f->audio->vt->destroy(f->audio);
    bm_test_rmtree(f->dir);
    bm_log_set_level(BM_LOG_INFO);
}

/* The latest `state` after a ping's pong (free it). */
static bm_json *latest_state(tc_ws *w)
{
    char ping[64];
    int t = ++w->seq;
    bm_json *last = NULL;
    snprintf(ping, sizeof ping, "{\"op\":\"ping\",\"t\":%d}", t);
    if (!tc_ws_text(w, ping)) return NULL;
    for (;;) {
        bm_json *m = tc_next(w, 5000);
        if (!m) return last;
        if (!strcmp(tc_op(m), "state")) {
            bm_json_free(last);
            last = m;
            continue;
        }
        const bool done = !strcmp(tc_op(m), "pong") && tc_num(m, "t") == t;
        bm_json_free(m);
        if (done) return last;
    }
}

static const char *cmd(tc_ws *w, const char *fmt, unsigned a, unsigned b)
{
    char body[512];
    snprintf(body, sizeof body, fmt, a, b);
    return tc_result(w, body);
}

BM_TEST(hello_says_which_effects_have_one)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    tc_ws *w = tc_ws_open(f.port, NULL);
    BM_REQUIRE(w);
    bm_json *hello = tc_next(w, 5000);
    BM_REQUIRE(hello && !strcmp(tc_op(hello), "hello"));
    const bm_json *fx = tc_path(hello, "fx");
    BM_REQUIRE(bm_json_len(fx) == bm_fx_count());
    unsigned with = 0;
    for (unsigned i = 0; i < bm_fx_count(); i++) {
        const bm_json *e = bm_json_at(fx, i);
        BM_REQUIRE(bm_json_typeof(bm_json_get(e, "sidechain")) == BM_JSON_BOOL);
        const bool sc = bm_json_bool(bm_json_get(e, "sidechain"), false);
        BM_CHECK(sc == bm_fx_sidechain(bm_fx_at(i)));
        with += sc;
    }
    BM_CHECK_EQ_U(with, 3);
    BM_CHECK(bm_fx_sidechain(bm_fx_find("multiband")));
    BM_CHECK(bm_fx_sidechain(bm_fx_find("compressor")) && bm_fx_sidechain(bm_fx_find("glue")));
    bm_json_free(hello);
    tc_ws_free(w);
    teardown(&f);
}

BM_TEST(insert_sidechain_keys_and_every_client_sees_it)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    tc_ws *a = tc_client(f.port), *b = tc_client(f.port);
    BM_REQUIRE(a && b);
    BM_CHECK_STR(tc_result(a, "{\"op\":\"insert_set\",\"strip\":\"master\",\"slot\":1,\"type\":\"compressor\""), "ack");
    BM_CHECK_STR(tc_result(a, "{\"op\":\"insert_set\",\"strip\":\"master\",\"slot\":2,\"type\":\"limiter\""), "ack");
    char body[256];
    snprintf(body, sizeof body, "{\"op\":\"insert_set\",\"strip\":\"bus\",\"id\":%u,\"slot\":0,\"type\":\"glue\"", f.bus);
    BM_CHECK_STR(tc_result(a, body), "ack");
    snprintf(body, sizeof body, "{\"op\":\"insert_set\",\"strip\":\"track\",\"id\":%u,\"slot\":0,\"type\":\"compressor\"", f.music);
    BM_CHECK_STR(tc_result(a, body), "ack");

    /* what is refused, and why */
    BM_CHECK_STR(cmd(a, "{\"op\":\"insert_sidechain\",\"strip\":\"track\",\"id\":%u,\"slot\":0,\"on\":true,\"track\":%u", 4242, f.kick), "not_found");
    BM_CHECK_STR(cmd(a, "{\"op\":\"insert_sidechain\",\"strip\":\"master\",\"slot\":2,\"on\":true,\"track\":%u%.0u", f.kick, 0), "invalid");
    BM_CHECK_STR(cmd(a, "{\"op\":\"insert_sidechain\",\"strip\":\"master\",\"slot\":3,\"on\":true,\"track\":%u%.0u", f.kick, 0), "invalid");
    BM_CHECK_STR(cmd(a, "{\"op\":\"insert_sidechain\",\"strip\":\"master\",\"slot\":1,\"on\":true,\"track\":%u%.0u", 4242, 0), "not_found");
    BM_CHECK_STR(cmd(a, "{\"op\":\"insert_sidechain\",\"strip\":\"bus\",\"id\":%u,\"slot\":0,\"on\":true,\"track\":%u", 4242, f.kick), "not_found");
    BM_CHECK_STR(cmd(a, "{\"op\":\"insert_sidechain\",\"strip\":\"master\",\"slot\":1,\"track\":%u%.0u", f.kick, 0), "bad_request");
    BM_CHECK_STR(cmd(a, "{\"op\":\"insert_sidechain\",\"strip\":\"master\",\"slot\":1,\"on\":1,\"track\":%u%.0u", f.kick, 0), "bad_request");
    BM_CHECK_STR(cmd(a, "{\"op\":\"insert_sidechain\",\"strip\":\"master\",\"slot\":1,\"on\":true,\"track\":-%u%.0u", 1, 0), "invalid");
    bm_json *st = latest_state(b);
    BM_REQUIRE(st);
    BM_CHECK(tc_path(st, "master.inserts.1.sidechain") == NULL);    /* off, none: not written */
    bm_json_free(st);

    /* on, by the kick: both clients see it */
    BM_CHECK_STR(cmd(a, "{\"op\":\"insert_sidechain\",\"strip\":\"master\",\"slot\":1,\"on\":true,\"track\":%u%.0u", f.kick, 0), "ack");
    snprintf(body, sizeof body, "{\"op\":\"insert_sidechain\",\"strip\":\"bus\",\"id\":%u,\"slot\":0,\"on\":true,\"track\":%u", f.bus, f.kick);
    BM_CHECK_STR(tc_result(b, body), "ack");
    BM_CHECK_STR(cmd(a, "{\"op\":\"insert_sidechain\",\"strip\":\"track\",\"id\":%u,\"slot\":0,\"on\":true,\"track\":%u", f.music, f.kick), "ack");
    for (int i = 0; i < 2; i++) {
        st = latest_state(i ? b : a);
        BM_REQUIRE(st);
        BM_CHECK(bm_json_bool(tc_path(st, "master.inserts.1.sidechain.on"), false));
        BM_CHECK_EQ_U((uint32_t)tc_num(st, "master.inserts.1.sidechain.track"), f.kick);
        BM_CHECK(bm_json_bool(tc_path(st, "buses.0.inserts.0.sidechain.on"), false));
        BM_CHECK_EQ_U((uint32_t)tc_num(st, "buses.0.inserts.0.sidechain.track"), f.kick);
        BM_CHECK(bm_json_bool(tc_path(st, "tracks.1.inserts.0.sidechain.on"), false));
        BM_CHECK_EQ_U((uint32_t)tc_num(st, "tracks.1.inserts.0.sidechain.track"), f.kick);
        bm_json_free(st);
    }
    /* off without a track: the track stays */
    BM_CHECK_STR(tc_result(a, "{\"op\":\"insert_sidechain\",\"strip\":\"master\",\"slot\":1,\"on\":false"), "ack");
    st = latest_state(a);
    BM_REQUIRE(st);
    BM_CHECK(!bm_json_bool(tc_path(st, "master.inserts.1.sidechain.on"), true));
    BM_CHECK_EQ_U((uint32_t)tc_num(st, "master.inserts.1.sidechain.track"), f.kick);
    bm_json_free(st);
    BM_CHECK_STR(tc_result(a, "{\"op\":\"insert_sidechain\",\"strip\":\"master\",\"slot\":1,\"on\":true"), "ack");

    /* the kick removed: its id stays with the slots (they key silence) */
    char rm[128];
    snprintf(rm, sizeof rm, "{\"op\":\"track.remove\",\"id\":%u", f.kick);
    BM_CHECK_STR(tc_result(a, rm), "ack");
    st = latest_state(b);
    BM_REQUIRE(st);
    BM_CHECK(bm_json_bool(tc_path(st, "master.inserts.1.sidechain.on"), false));
    BM_CHECK_EQ_U((uint32_t)tc_num(st, "master.inserts.1.sidechain.track"), f.kick);
    bm_json_free(st);
    BM_CHECK_STR(tc_result(a, "{\"op\":\"session.undo\""), "ack");

    /* saved and opened again: the same, by the same ids */
    BM_CHECK_EQ_I(bm_app_session_save(f.app), BM_OK);
    BM_CHECK_EQ_I(bm_app_session_open(f.app, f.sdir), BM_OK);
    st = latest_state(a);
    BM_REQUIRE(st);
    BM_CHECK(bm_json_bool(tc_path(st, "master.inserts.1.sidechain.on"), false));
    BM_CHECK_EQ_U((uint32_t)tc_num(st, "master.inserts.1.sidechain.track"), f.kick);
    BM_CHECK_EQ_U((uint32_t)tc_num(st, "buses.0.inserts.0.sidechain.track"), f.kick);
    BM_CHECK(bm_json_bool(tc_path(st, "tracks.1.inserts.0.sidechain.on"), false));
    BM_CHECK_EQ_U((uint32_t)tc_num(st, "tracks.1.inserts.0.sidechain.track"), f.kick);
    bm_json_free(st);
    bm_model *m = calloc(1, sizeof *m);
    BM_REQUIRE(m);
    bm_app_get_model(f.app, m);
    BM_CHECK(bm_model_find_track(m, f.kick) >= 0);
    BM_CHECK(m->master.inserts[1].sidechain && m->master.inserts[1].key_track == f.kick);
    free(m);

    tc_ws_free(a);
    tc_ws_free(b);
    teardown(&f);
}

/* session.json written by hand: what is kept, what is left out, what is
 * damaged. */
static int load(const char *dir, const char *master_inserts, bm_model *m)
{
    char path[700], text[4096];
    snprintf(path, sizeof path, "%s/session.json", dir);
    snprintf(text, sizeof text,
             "{\"format\":1,\"name\":\"x\",\"next_id\":5,"
             "\"tracks\":[{\"id\":1,\"slot\":0,\"name\":\"Kick\",\"channels\":1,"
             "\"inserts\":[{\"type\":\"compressor\",\"sidechain\":{\"on\":true,\"track\":1}}]}],"
             "\"buses\":[{\"id\":3,\"slot\":0,\"name\":\"Group\"}],"
             "\"master\":{\"gain\":0,\"inserts\":%s}}", master_inserts);
    FILE *fp = fopen(path, "w");
    if (!fp) return BM_ERR_IO;
    fputs(text, fp);
    fclose(fp);
    return bm_session_load(dir, m);
}

BM_TEST(session_files_with_side_chains)
{
    char dir[512];
    BM_REQUIRE(bm_test_tmpdir(dir, sizeof dir, "session-sidechain"));
    bm_log_set_level(BM_LOG_ERROR);
    bm_model *m = calloc(1, sizeof *m), *back = calloc(1, sizeof *back);
    BM_REQUIRE(m && back);

    /* Last pre-key layout: solo and the last band gain keep their indexes. */
    BM_CHECK_EQ_I(load(dir, "[{\"type\":\"multiband\",\"params\":[150,3000,1,0,80,2,2,"
                            "1,-24,3,1,120,0,1,-24,1.5,3,100,0,1,-24,1,5,80,-7]}]", m), BM_OK);
    BM_CHECK(!m->master.inserts[0].sidechain && !m->master.inserts[0].key_track);
    BM_CHECK(m->master.inserts[0].params[6] == 2 && m->master.inserts[0].params[24] == -7);
    BM_CHECK(m->master.inserts[0].params[25] == 0);

    BM_CHECK_EQ_I(load(dir, "[{\"type\":\"glue\",\"sidechain\":{\"on\":true,\"track\":1}},"
                            "{\"type\":\"compressor\",\"sidechain\":{\"track\":9}},"
                            "{\"type\":\"limiter\",\"sidechain\":{\"on\":true,\"track\":1}},"
                            "{\"type\":\"compressor\"}]", m), BM_OK);
    BM_CHECK(m->master.inserts[0].sidechain && m->master.inserts[0].key_track == 1);
    BM_CHECK(!m->master.inserts[1].sidechain && m->master.inserts[1].key_track == 9);
    BM_CHECK(!m->master.inserts[2].sidechain && m->master.inserts[2].key_track == 0);
    BM_CHECK(!m->master.inserts[3].sidechain && m->master.inserts[3].key_track == 0);
    BM_CHECK(m->tracks[0].inserts[0].sidechain && m->tracks[0].inserts[0].key_track == 1);
    BM_CHECK(m->next_id > 9);                  /* 9 is never given to a new strip */

    /* written and read back: the same */
    BM_CHECK_EQ_I(bm_session_save(dir, m), BM_OK);
    BM_CHECK_EQ_I(bm_session_load(dir, back), BM_OK);
    for (int i = 0; i < BM_INLINE_INSERTS; i++) {
        BM_CHECK(back->master.inserts[i].sidechain == m->master.inserts[i].sidechain);
        BM_CHECK_EQ_U(back->master.inserts[i].key_track, m->master.inserts[i].key_track);
    }

    /* malformed: damaged */
    BM_CHECK_EQ_I(load(dir, "[{\"type\":\"glue\",\"sidechain\":true}]", m), BM_ERR_FORMAT);
    BM_CHECK_EQ_I(load(dir, "[{\"type\":\"glue\",\"sidechain\":{\"on\":1}}]", m), BM_ERR_FORMAT);
    BM_CHECK_EQ_I(load(dir, "[{\"type\":\"glue\",\"sidechain\":{\"track\":-1}}]", m), BM_ERR_FORMAT);
    BM_CHECK_EQ_I(load(dir, "[{\"type\":\"glue\",\"sidechain\":{\"track\":\"1\"}}]", m), BM_ERR_FORMAT);
    free(m);
    free(back);
    bm_test_rmtree(dir);
    bm_log_set_level(BM_LOG_INFO);
}

/* The client gets its own selection, and never the retired processor's data. */
static bm_json *await_meter(tc_ws *w, int seq, bool active)
{
    const uint64_t end = tc_ms() + 3000;
    while (tc_ms() < end) {
        bm_json *m = tc_next(w, 500);
        if (!m) continue;
        if (!strcmp(tc_op(m), "insert.meter") && tc_num(m, "seq") == seq &&
            bm_json_typeof(bm_json_get(m, "active")) == BM_JSON_BOOL &&
            bm_json_bool(bm_json_get(m, "active"), false) == active) return m;
        bm_json_free(m);
    }
    return NULL;
}

BM_TEST(dynamics_watch_follows_key_and_insert_lifecycle)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    tc_ws *a = tc_ws_open(f.port, NULL);
    BM_REQUIRE(a);
    bm_json *m = tc_next(a, 3000);
    BM_REQUIRE(m && !strcmp(tc_op(m), "hello"));
    BM_CHECK(tc_num(m, "insert_meter") == 1);
    bm_json_free(m);
    tc_ws *b = tc_client(f.port);
    BM_REQUIRE(b);
    const uint32_t slot = BM_MAX_INSERTS - 1;
    BM_REQUIRE(bm_app_set_param(f.app, BM_STRIP_TRACK, f.kick, BM_PARAM_MUTE, 0, 1, BM_ORIGIN_UI, 0) == BM_OK);
    BM_REQUIRE(bm_app_insert_set(f.app, BM_STRIP_MASTER, 0, slot, "compressor") == BM_OK);
    BM_REQUIRE(bm_app_insert_sidechain(f.app, BM_STRIP_MASTER, 0, slot, true, f.kick) == BM_OK);
    char body[128];
    snprintf(body, sizeof body, "{\"op\":\"insert.watch\",\"strip\":\"master\",\"slot\":%u", slot);
    BM_CHECK_STR(tc_result(a, body), "ack");
    m = await_meter(a, a->seq, true);
    BM_REQUIRE(m);
    const double first = tc_num(m, "stream");
    BM_CHECK_STR(bm_json_str(bm_json_get(m, "type"), ""), "compressor");
    BM_CHECK(tc_num(m, "slot") == slot);
    BM_CHECK(tc_num(m, "rate") > 0 && tc_num(m, "frame") > 0);
    BM_CHECK_NEAR(tc_num(m, "detector_db"), -6.0206, 0.05);
    BM_CHECK(tc_num(m, "gr_db") > 0.0);
    bm_json_free(m);

    /* Key track vanishes: detector becomes silence, no fallback to self. */
    BM_REQUIRE(bm_app_track_remove(f.app, f.kick) == BM_OK);
    m = await_meter(a, a->seq, true);
    for (unsigned i = 0; m && tc_num(m, "stream") == first && i < 10; i++) {
        bm_json_free(m);
        m = await_meter(a, a->seq, true);
    }
    BM_REQUIRE(m);
    const double keyed_silence = tc_num(m, "stream");
    BM_CHECK(keyed_silence != first);
    BM_CHECK(tc_num(m, "detector_db") == -120);
    BM_CHECK(tc_num(m, "input_db") > -25);
    bm_json_free(m);

    BM_REQUIRE(bm_app_insert_bypass(f.app, BM_STRIP_MASTER, 0, slot, true) == BM_OK);
    m = await_meter(a, a->seq, false);
    BM_REQUIRE(m);
    BM_CHECK(!bm_json_get(m, "gr_db"));
    bm_json_free(m);
    BM_REQUIRE(bm_app_insert_bypass(f.app, BM_STRIP_MASTER, 0, slot, false) == BM_OK);
    m = await_meter(a, a->seq, true);
    BM_REQUIRE(m);
    BM_CHECK(tc_num(m, "stream") != keyed_silence);
    bm_json_free(m);
    BM_REQUIRE(bm_app_insert_set(f.app, BM_STRIP_MASTER, 0, slot, "") == BM_OK);
    m = await_meter(a, a->seq, false);
    BM_REQUIRE(m);
    bm_json_free(m);
    BM_REQUIRE(bm_app_insert_set(f.app, BM_STRIP_MASTER, 0, slot, "limiter") == BM_OK);
    m = await_meter(a, a->seq, true);
    BM_REQUIRE(m);
    BM_CHECK_STR(bm_json_str(bm_json_get(m, "type"), ""), "limiter");
    bm_json_free(m);

    /* b had not selected anything. Its new watch does not displace a's. */
    BM_CHECK_STR(tc_result(b, "{\"op\":\"insert.watch\",\"strip\":\"master\",\"slot\":0"), "ack");
    m = await_meter(b, b->seq, false);
    BM_REQUIRE(m);
    bm_json_free(m);
    tc_ws_free(a);
    BM_CHECK_STR(tc_result(b, body), "ack");
    m = await_meter(b, b->seq, true);
    BM_REQUIRE(m);
    BM_CHECK(tc_num(m, "slot") == slot);
    bm_json_free(m);
    BM_CHECK_STR(tc_result(b, "{\"op\":\"insert.watch\",\"strip\":null"), "ack");
    tc_ws_free(b);
    teardown(&f);
}

BM_TEST(master_filter_and_multiband_meter_wire)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    tc_ws *w = tc_client(f.port);
    BM_REQUIRE(w);
    BM_REQUIRE(bm_app_set_param(f.app, BM_STRIP_TRACK, f.kick, BM_PARAM_MUTE, 0, 1, BM_ORIGIN_UI, 0) == BM_OK);
    BM_REQUIRE(bm_app_insert_set(f.app, BM_STRIP_MASTER, 0, 1, "multiband") == BM_OK);
    BM_REQUIRE(bm_app_insert_sidechain(f.app, BM_STRIP_MASTER, 0, 1, true, f.kick) == BM_OK);
    BM_CHECK_STR(tc_result(w, "{\"op\":\"insert.watch\",\"strip\":\"master\",\"slot\":1"), "ack");
    bm_json *m = await_meter(w, w->seq, true);
    BM_REQUIRE(m);
    BM_CHECK_STR(tc_str(m, "type"), "multiband");
    BM_CHECK(bm_json_get(m, "gr_mid") && bm_json_get(m, "gr_hi") && bm_json_get(m, "gr_lo"));
    double max_gr = fmax(tc_num(m, "gr_lo"), tc_num(m, "gr_mid")); /* high ratio defaults to 1 */
    BM_CHECK(max_gr > 1 && tc_num(m, "gr_hi") == 0);
    BM_CHECK_NEAR(tc_num(m, "gr_db"), max_gr, 0.01);
    bm_json_free(m);
    BM_REQUIRE(bm_app_insert_set(f.app, BM_STRIP_MASTER, 0, 0, "filter") == BM_OK);
    BM_CHECK_STR(tc_result(w, "{\"op\":\"insert.watch\",\"strip\":\"master\",\"slot\":0"), "ack");
    m = await_meter(w, w->seq, true);
    BM_REQUIRE(m);
    BM_CHECK_STR(tc_str(m, "type"), "filter");
    BM_CHECK(tc_num(m, "input_db") > -25 && bm_json_get(m, "output_db"));
    BM_CHECK(!bm_json_get(m, "gr_db") && !bm_json_get(m, "detector_db") && !bm_json_get(m, "gr_lo"));
    bm_json_free(m);
    tc_ws_free(w);
    teardown(&f);
}

BM_TEST_MAIN("server_sidechain",
             BM_CASE(master_filter_and_multiband_meter_wire),
             BM_CASE(hello_says_which_effects_have_one),
             BM_CASE(insert_sidechain_keys_and_every_client_sees_it),
             BM_CASE(session_files_with_side_chains),
             BM_CASE(dynamics_watch_follows_key_and_insert_lifecycle))
