/*
 * Exports through the server, as a page on another machine uses them
 * (docs/PROTOCOL.md 10): bm_app with a session and a take, the server in
 * this process, a WebSocket client and plain HTTP requests.  export.start
 * and its answers, the `exports` message, the download (headers, bytes),
 * refusals, the session's boundary, cancel and delete.
 *
 * Most cases render with a synthetic source, so they run whether or not the
 * offline renderer (src/render/) is in this build; the last one uses the
 * renderer itself and compares what the page downloads with what the
 * renderer gives for the same request (and says SKIP without it).
 */
#include "bm_test.h"
#include "bm_test_util.h"
#include "bm_test_ws.h"
#include "test_playback_util.h"

#include "breadmix/bm_app.h"
#include "breadmix/bm_audio_dummy.h"
#include "breadmix/bm_export.h"
#include "breadmix/bm_server.h"

#define RATE 48000u
#define TAKE_FRAMES (2u * RATE)

/* ---- a source whose every sample is known ------------------------------------ */

typedef struct src_h {
    uint64_t at, to;
    uint32_t key;
} src_h;

static float known(uint32_t key, uint64_t frame, int ch)
{
    const float v = (float)((frame * 31u + key * 977u) % 4001u) / 4000.0f - 0.5f;
    return ch ? v * 0.25f : v;
}

static int k_open(void *user, const bm_export_request *rq, const bm_export_snapshot *snap,
                  bm_export_target t, void **handle, char *why, size_t why_len)
{
    (void)user, (void)snap, (void)why, (void)why_len;
    src_h *h = calloc(1, sizeof *h);
    if (!h) return BM_ERR_NOMEM;
    h->at = rq->from;
    h->to = rq->to;
    h->key = t.kind ? t.track_id : 0;
    *handle = h;
    return BM_OK;
}

static int64_t k_read(void *handle, float *out, uint32_t max)
{
    src_h *h = handle;
    uint32_t n = 0;
    for (; n < max && h->at < h->to; n++, h->at++) {
        out[2 * n] = known(h->key, h->at, 0);
        out[2 * n + 1] = known(h->key, h->at, 1);
    }
    return n;
}

static void k_close(void *handle) { free(handle); }

static const bm_export_source known_source = { NULL, k_open, k_read, k_close };

/* ---- the fixture ---------------------------------------------------------------- */

typedef struct fixture {
    char              root[BM_PATH_LEN], session[BM_PATH_LEN];
    bm_audio_backend *audio;
    bm_app           *app;
    bm_server        *server;
    uint16_t          port;
    uint32_t          id[2];
} fixture;

static bool setup_bound(fixture *f, const bm_export_source *src, const char *bind)
{
    memset(f, 0, sizeof *f);
    bm_platform_init();
    bm_log_set_level((bm_log_level)-1);
    if (!bm_test_tmpdir(f->root, sizeof f->root, "exsrv")) return false;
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
    pbt_track tracks[2];
    for (int i = 0; i < 2; i++) {
        bm_input_ref in = { "dummy:0", (uint16_t)i };
        if (bm_app_track_add(f->app, i ? "Bass Gtr" : "Kick", 1, &in, &f->id[i]) != BM_OK) return false;
        tracks[i] = (pbt_track){ f->id[i], 1 };
    }
    char dir[BM_PATH_LEN];
    if (!bm_path_join(f->session, sizeof f->session, f->root, "s")) return false;
    if (!bm_path_join(dir, sizeof dir, f->session, "takes/0001") ||
        !pbt_make_take(dir, 1, tracks, 2, TAKE_FRAMES, RATE, 24, 1796259600000ll))
        return false;
    if (bm_app_session_save(f->app) != BM_OK || bm_app_session_open(f->app, f->session) != BM_OK)
        return false;
    if (!bm_app_engine_running(f->app)) return false;

    bm_server_config sc;
    memset(&sc, 0, sizeof sc);
    sc.app = f->app;
    sc.web_root = f->root;
    sc.export_source = src;
    sc.bind_ip = bind;
    f->server = bm_server_create(&sc);
    if (!f->server || bm_server_start(f->server) != BM_OK) return false;
    f->port = bm_server_port(f->server);
    return f->port != 0;
}

static bool setup(fixture *f, const bm_export_source *src)
{
    return setup_bound(f, src, NULL);
}

static void teardown(fixture *f)
{
    bm_server_destroy(f->server);
    bm_app_destroy(f->app);
    if (f->audio) f->audio->vt->destroy(f->audio);
    bm_test_rmtree(f->root);
    bm_log_set_level(BM_LOG_INFO);
}

/* Sends export.start (members without braces) and returns the id of the ack, 0 if refused. */
static uint32_t start(tc_ws *w, const char *members)
{
    char body[512];
    snprintf(body, sizeof body, "{\"op\":\"export.start\",%s", members);
    bm_json *v = tc_ask(w, body);
    uint32_t id = v && !strcmp(tc_op(v), "ack") ? (uint32_t)tc_num(v, "id") : 0;
    bm_json_free(v);
    return id;
}

static const char *refused(tc_ws *w, const char *members)
{
    char body[512];
    snprintf(body, sizeof body, "{\"op\":\"export.start\",%s", members);
    return tc_result(w, body);
}

/* The export in an `exports` message, or NULL. */
static const bm_json *find_export(const bm_json *m, uint32_t id)
{
    const bm_json *list = bm_json_get(m, "exports");
    for (size_t i = 0; i < bm_json_len(list); i++)
        if (tc_num(bm_json_at(list, i), "id") == (double)id) return bm_json_at(list, i);
    return NULL;
}

/* Waits for an `exports` message in which the export has ended. */
static bm_json *wait_ended(tc_ws *w, uint32_t id)
{
    const uint64_t end = tc_ms() + 20000;
    while (tc_ms() < end) {
        bm_json *m = tc_wait(w, "exports", 20000);
        if (!m) return NULL;
        const bm_json *x = find_export(m, id);
        const char *st = x ? tc_str(x, "state") : "";
        if (!strcmp(st, "done") || !strcmp(st, "failed") || !strcmp(st, "cancelled")) return m;
        bm_json_free(m);
    }
    return NULL;
}

/* Parses the 128-byte header of a downloaded WAV: frames, channels, bits. */
static bool wav_info(const tc_response *r, uint64_t *frames, unsigned *channels, unsigned *bits)
{
    if (!r->body || r->body_len < BM_RF64_HEADER_BYTES || memcmp(r->body, "RIFF", 4) != 0 ||
        memcmp(r->body + 8, "WAVE", 4) != 0)
        return false;
    bm_wav_format fmt;
    if (bm_rf64_parse_header((const uint8_t *)r->body, &fmt, NULL, frames, NULL) != BM_OK) return false;
    *channels = fmt.channels;
    *bits = fmt.bit_depth;
    return true;
}

static float s24_at(const tc_response *r, uint64_t frame, int ch)
{
    const uint8_t *p = (const uint8_t *)r->body + BM_RF64_HEADER_BYTES + (frame * 2u + (uint64_t)ch) * 3u;
    int32_t v = (int32_t)((uint32_t)p[0] << 8 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 24) >> 8;
    return bm_s24_to_float(v);
}

/* ---- the tests ---------------------------------------------------------------------- */

BM_TEST(a_page_exports_the_master_and_downloads_it)
{
    fixture f;
    BM_REQUIRE(setup(&f, &known_source));
    tc_ws *a = tc_client(f.port), *b = tc_client(f.port);
    BM_REQUIRE(a && b);

    /* what can be asked for */
    tc_response r = tc_http(f.port, "GET", "/api/exports", NULL);
    BM_CHECK_EQ_I(r.status, 200);
    bm_json *v = r.body ? bm_json_parse(r.body, r.body_len, NULL, 0) : NULL;
    BM_REQUIRE(v != NULL);
    BM_CHECK_STR(tc_str(v, "op"), "exports");
    BM_CHECK(bm_json_bool(tc_path(v, "renderer"), false));
    BM_CHECK(bm_json_bool(tc_path(v, "formats.wav.available"), false));
    BM_CHECK(bm_json_bool(tc_path(v, "formats.mp3.available"), false));
    BM_CHECK_STR(tc_str(v, "formats.mp3.encoder"), "LAME 3.100");
    BM_CHECK_EQ_U(bm_json_len(bm_json_get(v, "exports")), 0);
    bm_json_free(v);
    tc_response_free(&r);

    /* A range of the master, 24 bit (the default). */
    const uint32_t id = start(a, "\"take\":1,\"what\":\"master\",\"from\":1000,\"to\":49000");
    BM_REQUIRE(id != 0);
    bm_json *m = wait_ended(b, id);   /* the other page hears of it too */
    BM_REQUIRE(m != NULL);
    const bm_json *x = find_export(m, id);
    BM_CHECK_STR(tc_str(x, "state"), "done");
    BM_CHECK_STR(tc_str(x, "what"), "master");
    BM_CHECK_STR(tc_str(x, "format"), "wav");
    BM_CHECK_NEAR(tc_num(x, "bits"), 24, 0);
    BM_CHECK_NEAR(tc_num(x, "from"), 1000, 0);
    BM_CHECK_NEAR(tc_num(x, "to"), 49000, 0);
    BM_CHECK_NEAR(tc_num(x, "progress"), 1, 0);
    BM_CHECK_STR(tc_str(x, "files.0.name"), "take-0001-master.wav");
    char url[200];
    snprintf(url, sizeof url, "/api/exports/%u/take-0001-master.wav", (unsigned)id);
    BM_CHECK_STR(tc_str(x, "files.0.url"), url);
    const double bytes = tc_num(x, "files.0.bytes");
    bm_json_free(m);

    /* The download: the whole file, as an attachment. */
    r = tc_http(f.port, "GET", url, NULL);
    BM_CHECK_EQ_I(r.status, 200);
    BM_CHECK(tc_has_line(&r, "Content-Type: audio/wav"));
    BM_CHECK(tc_has_line(&r, "Content-Disposition: attachment; filename=\"take-0001-master.wav\""));
    BM_CHECK(tc_has_line(&r, "X-Content-Type-Options: nosniff"));
    BM_CHECK_EQ_U(r.body_len, (uint64_t)bytes);
    uint64_t frames = 0;
    unsigned ch = 0, bits = 0;
    BM_REQUIRE(wav_info(&r, &frames, &ch, &bits));
    BM_CHECK_EQ_U(frames, 48000);
    BM_CHECK_EQ_U(ch, 2);
    BM_CHECK_EQ_U(bits, 24);
    unsigned bad = 0;
    for (uint64_t i = 0; i < frames; i += 97)
        bad += fabsf(s24_at(&r, i, 0) - known(0, 1000 + i, 0)) > 1e-6f ||
               fabsf(s24_at(&r, i, 1) - known(0, 1000 + i, 1)) > 1e-6f;
    BM_CHECK_EQ_U(bad, 0);
    tc_response_free(&r);

    /* The list says the same over HTTP. */
    r = tc_http(f.port, "GET", "/api/exports", NULL);
    v = r.body ? bm_json_parse(r.body, r.body_len, NULL, 0) : NULL;
    BM_REQUIRE(v != NULL);
    BM_CHECK_STR(tc_str(find_export(v, id), "state"), "done");
    bm_json_free(v);
    tc_response_free(&r);

    tc_ws_free(a);
    tc_ws_free(b);
    teardown(&f);
}

BM_TEST(a_page_exports_and_downloads_an_mp3)
{
    fixture f;
    BM_REQUIRE(setup(&f, &known_source));
    tc_ws *a = tc_client(f.port);
    BM_REQUIRE(a);
    const uint32_t id = start(a, "\"take\":1,\"what\":\"master\",\"format\":\"mp3\","
                                 "\"kbps\":192,\"from\":1000,\"to\":49000");
    BM_REQUIRE(id != 0);
    bm_json *m = wait_ended(a, id);
    BM_REQUIRE(m);
    const bm_json *x = find_export(m, id);
    BM_CHECK_STR(tc_str(x, "state"), "done");
    BM_CHECK_STR(tc_str(x, "format"), "mp3");
    BM_CHECK_NEAR(tc_num(x, "kbps"), 192, 0);
    const char *url = tc_str(x, "files.0.url");
    BM_REQUIRE(url && url[0]);
    tc_response r = tc_http(f.port, "GET", url, NULL);
    BM_CHECK_EQ_I(r.status, 200);
    BM_CHECK(tc_has_line(&r, "Content-Type: audio/mpeg"));
    BM_CHECK(tc_has_line(&r, "Content-Disposition: attachment; filename=\"take-0001-master.mp3\""));
    BM_CHECK_EQ_U(r.body_len, (uint64_t)tc_num(x, "files.0.bytes"));
    BM_REQUIRE(r.body && r.body_len >= 40);
    BM_CHECK_EQ_U((unsigned char)r.body[0], 0xff);
    BM_CHECK(memcmp(r.body + 36, "Info", 4) == 0);
    tc_response_free(&r);
    bm_json_free(m);
    tc_ws_free(a);
    teardown(&f);
}

BM_TEST(stems_and_one_track_in_16_bit)
{
    fixture f;
    BM_REQUIRE(setup(&f, &known_source));
    tc_ws *a = tc_client(f.port);
    BM_REQUIRE(a);
    uint32_t id = start(a, "\"take\":1,\"what\":\"stems\",\"master\":true,\"bits\":16");
    BM_REQUIRE(id != 0);
    bm_json *m = wait_ended(a, id);
    BM_REQUIRE(m != NULL);
    const bm_json *x = find_export(m, id);
    BM_CHECK_STR(tc_str(x, "state"), "done");
    BM_CHECK_EQ_U(bm_json_len(bm_json_get(x, "files")), 3);
    BM_CHECK_STR(tc_str(x, "files.0.kind"), "master");
    char name[96];
    snprintf(name, sizeof name, "take-0001-track-%02u-Kick.wav", (unsigned)f.id[0]);
    BM_CHECK_STR(tc_str(x, "files.1.name"), name);
    snprintf(name, sizeof name, "take-0001-track-%02u-Bass-Gtr.wav", (unsigned)f.id[1]);
    BM_CHECK_STR(tc_str(x, "files.2.name"), name);
    BM_CHECK_NEAR(tc_num(x, "files.2.track"), f.id[1], 0);
    BM_CHECK_NEAR(tc_num(x, "to"), TAKE_FRAMES, 0);   /* the whole take */
    char url[200];
    snprintf(url, sizeof url, "%s", tc_str(x, "files.2.url"));
    bm_json_free(m);
    tc_response r = tc_http(f.port, "GET", url, NULL);
    uint64_t frames = 0;
    unsigned ch = 0, bits = 0;
    BM_CHECK_EQ_I(r.status, 200);
    BM_REQUIRE(wav_info(&r, &frames, &ch, &bits));
    BM_CHECK_EQ_U(frames, TAKE_FRAMES);
    BM_CHECK_EQ_U(bits, 16);
    BM_CHECK_EQ_U(r.body_len, BM_RF64_HEADER_BYTES + TAKE_FRAMES * 4u);
    tc_response_free(&r);

    char members[128];
    snprintf(members, sizeof members, "\"take\":1,\"what\":\"track\",\"track\":%u,\"to\":480", (unsigned)f.id[0]);
    id = start(a, members);
    BM_REQUIRE(id != 0);
    m = wait_ended(a, id);
    BM_REQUIRE(m != NULL);
    x = find_export(m, id);
    BM_CHECK_STR(tc_str(x, "state"), "done");
    BM_CHECK_NEAR(tc_num(x, "track"), f.id[0], 0);
    BM_CHECK_EQ_U(bm_json_len(bm_json_get(x, "files")), 1);
    bm_json_free(m);
    tc_ws_free(a);
    teardown(&f);
}

BM_TEST(what_cannot_be_exported_is_refused)
{
    fixture f;
    BM_REQUIRE(setup(&f, &known_source));
    tc_ws *a = tc_client(f.port);
    BM_REQUIRE(a);
    BM_CHECK_STR(refused(a, "\"what\":\"master\""), "bad_request");             /* no take */
    BM_CHECK_STR(refused(a, "\"take\":1"), "bad_request");                      /* no what */
    BM_CHECK_STR(refused(a, "\"take\":1,\"what\":\"song\""), "invalid");
    BM_CHECK_STR(refused(a, "\"take\":9,\"what\":\"master\""), "not_found");
    BM_CHECK_STR(refused(a, "\"take\":1,\"what\":\"track\""), "bad_request");   /* no track */
    BM_CHECK_STR(refused(a, "\"take\":1,\"what\":\"track\",\"track\":77"), "not_found");
    BM_CHECK_STR(refused(a, "\"take\":1,\"what\":\"master\",\"to\":96001"), "invalid");
    BM_CHECK_STR(refused(a, "\"take\":1,\"what\":\"master\",\"from\":500,\"to\":500"), "invalid");
    BM_CHECK_STR(refused(a, "\"take\":1,\"what\":\"master\",\"from\":-1"), "invalid");
    BM_CHECK_STR(refused(a, "\"take\":1,\"what\":\"master\",\"from\":1.5"), "bad_request");
    BM_CHECK_STR(refused(a, "\"take\":1,\"what\":\"master\",\"format\":\"flac\""), "invalid");
    BM_CHECK_STR(refused(a, "\"take\":1,\"what\":\"master\",\"bits\":32"), "invalid");
    BM_CHECK_STR(refused(a, "\"take\":1,\"what\":\"master\",\"format\":\"mp3\",\"kbps\":100"), "invalid");
    BM_CHECK_STR(refused(a, "\"take\":1,\"what\":\"stems\",\"master\":1"), "bad_request");
    BM_CHECK_STR(tc_result(a, "{\"op\":\"export.cancel\",\"id\":5"), "not_found");
    BM_CHECK_STR(tc_result(a, "{\"op\":\"export.delete\",\"id\":5"), "not_found");

    /* Downloads: only names the export made, nothing else on the disk. */
    BM_CHECK_EQ_I(tc_status(f.port, "GET", "/api/exports/1/take-0001-master.wav", NULL), 404);
    BM_CHECK_EQ_I(tc_status(f.port, "GET", "/api/exports/1/../../s/session.json", NULL), 404);
    BM_CHECK_EQ_I(tc_status(f.port, "GET", "/api/exports/x/a.wav", NULL), 404);
    BM_CHECK_EQ_I(tc_status(f.port, "GET", "/api/exports/1", NULL), 404);
    BM_CHECK_EQ_I(tc_status(f.port, "GET", "/api/exports/99999999999/a.wav", NULL), 404);
    BM_CHECK_EQ_I(tc_status(f.port, "POST", "/api/exports", NULL), 405);

    /* Not a session: nothing to export. */
    BM_CHECK_STR(tc_result(a, "{\"op\":\"session.close\""), "ack");
    BM_CHECK_STR(refused(a, "\"take\":1,\"what\":\"master\""), "state");
    tc_ws_free(a);
    teardown(&f);
}

BM_TEST(cancel_delete_and_the_session_boundary)
{
    fixture f;
    BM_REQUIRE(setup(&f, &known_source));
    tc_ws *a = tc_client(f.port);
    BM_REQUIRE(a);
    const uint32_t id = start(a, "\"take\":1,\"what\":\"stems\"");
    BM_REQUIRE(id != 0);
    bm_json *m = wait_ended(a, id);
    BM_REQUIRE(m != NULL);
    char url[200];
    snprintf(url, sizeof url, "%s", tc_str(find_export(m, id), "files.0.url"));
    bm_json_free(m);
    BM_CHECK_EQ_I(tc_status(f.port, "GET", url, NULL), 200);
    BM_CHECK_STR(tc_result(a, "{\"op\":\"export.cancel\",\"id\":1"), "state");   /* ended */

    /* Another session: its own list, and the other's files are not served. */
    BM_CHECK_STR(tc_result(a, "{\"op\":\"session.new\",\"name\":\"t\""), "ack");
    m = tc_wait(a, "exports", 5000);
    BM_REQUIRE(m != NULL);
    BM_CHECK_EQ_U(bm_json_len(bm_json_get(m, "exports")), 0);
    bm_json_free(m);
    BM_CHECK_EQ_I(tc_status(f.port, "GET", url, NULL), 404);
    char body[BM_PATH_LEN + 64];
    snprintf(body, sizeof body, "{\"op\":\"session.open\",\"dir\":\"%s\"", f.session);
    BM_CHECK_STR(tc_result(a, body), "ack");
    BM_CHECK_EQ_I(tc_status(f.port, "GET", url, NULL), 200);

    /* Deleted: gone from the list, the URL and the disk. */
    char dir[BM_PATH_LEN];
    BM_REQUIRE(bm_path_join(dir, sizeof dir, f.session, "exports"));
    snprintf(body, sizeof body, "{\"op\":\"export.delete\",\"id\":%u", (unsigned)id);
    BM_CHECK_STR(tc_result(a, body), "ack");
    BM_CHECK_EQ_I(tc_status(f.port, "GET", url, NULL), 404);
    bool empty = false;
    for (int i = 0; i < 500 && !empty; i++) {
        int n = 0;
        bm_test_rm_ctx_ c;
        memset(&c, 0, sizeof c);
        if (bm_fs_list(dir, bm_test_rm_collect_, &c) == BM_OK) n = c.n;
        empty = n == 0;
        if (!empty) bm_sleep_ns(10000000);
    }
    BM_CHECK(empty);
    tc_ws_free(a);
    teardown(&f);
}

BM_TEST(stems_leave_out_a_track_no_longer_in_the_mixer)
{
    fixture f;
    BM_REQUIRE(setup(&f, &known_source));
    tc_ws *a = tc_client(f.port);
    BM_REQUIRE(a);
    BM_REQUIRE(bm_app_track_remove(f.app, f.id[1]) == BM_OK);
    const uint32_t id = start(a, "\"take\":1,\"what\":\"stems\"");
    BM_REQUIRE(id != 0);
    bm_json *m = wait_ended(a, id);
    BM_REQUIRE(m != NULL);
    const bm_json *x = find_export(m, id);
    BM_CHECK_STR(tc_str(x, "state"), "done");
    BM_CHECK_EQ_U(bm_json_len(bm_json_get(x, "files")), 1);
    BM_CHECK_NEAR(tc_num(x, "files.0.track"), f.id[0], 0);
    bm_json_free(m);
    char members[96];
    snprintf(members, sizeof members, "\"take\":1,\"what\":\"track\",\"track\":%u", (unsigned)f.id[1]);
    BM_CHECK_STR(refused(a, members), "not_found");
    tc_ws_free(a);
    teardown(&f);
}

BM_TEST(a_page_on_another_computer_downloads_the_file)
{
    fixture f;
    BM_REQUIRE(setup_bound(&f, &known_source, "0.0.0.0"));
    char host[64], req[512];
    snprintf(host, sizeof host, "192.168.1.20:%u", (unsigned)f.port);
    tc_ws *a = tc_client(f.port);
    BM_REQUIRE(a);
    const uint32_t id = start(a, "\"take\":1,\"what\":\"master\",\"to\":4800");
    BM_REQUIRE(id != 0);
    bm_json *m = wait_ended(a, id);
    BM_REQUIRE(m != NULL);
    char url[200];
    snprintf(url, sizeof url, "%s", tc_str(find_export(m, id), "files.0.url"));
    bm_json_free(m);

    /* The URL is relative: the browser asks the address it has the page from. */
    BM_CHECK(url[0] == '/');
    snprintf(req, sizeof req, "GET %s HTTP/1.1\r\nHost: %s\r\n\r\n", url, host);
    tc_response r = tc_http_raw(f.port, req, strlen(req));
    BM_CHECK_EQ_I(r.status, 200);
    BM_CHECK_EQ_U(r.body_len, BM_RF64_HEADER_BYTES + 4800u * 6u);
    tc_response_free(&r);
    /* a name that is not the machine's: refused, as every request */
    snprintf(req, sizeof req, "GET %s HTTP/1.1\r\nHost: evil.example:%u\r\n\r\n", url, (unsigned)f.port);
    r = tc_http_raw(f.port, req, strlen(req));
    BM_CHECK_EQ_I(r.status, 403);
    tc_response_free(&r);
    tc_ws_free(a);
    teardown(&f);
}

/* The renderer itself: what the page downloads is what it renders. */
static void compare_with_renderer(fixture *f, tc_ws *a, const char *members, uint8_t what,
                                  uint32_t track, uint64_t from, uint64_t to)
{
    const uint32_t id = start(a, members);
    BM_REQUIRE(id != 0);
    bm_json *m = wait_ended(a, id);
    BM_REQUIRE(m != NULL);
    const bm_json *x = find_export(m, id);
    if (strcmp(tc_str(x, "state"), "done") != 0) {
        fprintf(stderr, "    export failed: %s\n", tc_str(x, "error"));
        BM_CHECK(false);
        bm_json_free(m);
        return;
    }
    char url[200];
    snprintf(url, sizeof url, "%s", tc_str(x, "files.0.url"));
    bm_json_free(m);
    tc_response r = tc_http(f->port, "GET", url, NULL);
    uint64_t frames = 0;
    unsigned ch = 0, bits = 0;
    BM_REQUIRE(wav_info(&r, &frames, &ch, &bits));
    BM_CHECK_EQ_U(frames, to - from);

    /* the same request, straight to the renderer */
    bm_export_request *rq = calloc(1, sizeof *rq);
    bm_export_snapshot *snap = calloc(1, sizeof *snap);
    float *buf = malloc(sizeof(float) * 2u * 4096u);
    BM_REQUIRE(rq && snap && buf);
    bm_app_get_model(f->app, &snap->model);
    bm_app_get_take_mix(f->app, &snap->take_mix);
    int muted = bm_app_get_muted_lanes(f->app, snap->muted, (int)BM_LANES_MAX);
    snap->n_muted = muted > 0 ? (uint32_t)muted : 0;
    bm_transport_info t;
    bm_app_get_transport(f->app, &t);
    snap->automation = t.automation_replay;
    bm_strlcpy(rq->session_dir, f->session, sizeof rq->session_dir);
    rq->take = 1;
    rq->sample_rate = RATE;
    rq->what = what;
    rq->track_id = track;
    rq->from = from;
    rq->to = to;
    const bm_export_source *src = bm_export_render_source();
    void *h = NULL;
    char why[120] = "";
    bm_export_target target = { (uint8_t)(what == BM_EXPORT_TRACK), track };
    BM_REQUIRE(src->open(src->user, rq, snap, target, &h, why, sizeof why) == BM_OK);
    uint64_t at = 0, bad = 0;
    double energy = 0.0;
    while (at < frames) {
        int64_t n = src->read(h, buf, 4096);
        if (n <= 0) break;
        for (int64_t i = 0; i < n; i++, at++)
            for (int c = 0; c < 2; c++) {
                const float want = bm_s24_to_float(bm_float_to_s24(buf[2 * i + c]));
                bad += s24_at(&r, at, c) != want;
                energy += (double)want * want;
            }
    }
    BM_CHECK_EQ_U(at, frames);
    BM_CHECK_EQ_U(bad, 0);
    BM_CHECK(energy > 0.0);   /* not a comparison of two silences */
    src->close(h);
    free(rq);
    free(snap);
    free(buf);
    tc_response_free(&r);
}

BM_TEST(the_download_is_what_the_renderer_renders)
{
    if (!bm_export_have_renderer()) {
        printf("    SKIP: this build has no offline renderer (src/render/)\n");
        return;
    }
    fixture f;
    BM_REQUIRE(setup(&f, NULL));
    BM_CHECK_EQ_I(bm_app_insert_set(f.app, BM_STRIP_TRACK, f.id[1], 4, "filter"), BM_OK);
    BM_CHECK_EQ_I(bm_app_insert_param(f.app, BM_STRIP_TRACK, f.id[1], 4, 1, 900.0f), BM_OK);
    BM_CHECK_EQ_I(bm_app_insert_set(f.app, BM_STRIP_MASTER, 0, 9, "compressor"), BM_OK);
    BM_CHECK_EQ_I(bm_app_insert_sidechain(f.app, BM_STRIP_MASTER, 0, 9, true, f.id[0]), BM_OK);
    tc_ws *a = tc_client(f.port);
    BM_REQUIRE(a);
    compare_with_renderer(&f, a, "\"take\":1,\"what\":\"master\"", BM_EXPORT_MASTER, 0, 0, TAKE_FRAMES);
    char members[160];
    snprintf(members, sizeof members, "\"take\":1,\"what\":\"track\",\"track\":%u,\"from\":12345,\"to\":60000",
             (unsigned)f.id[1]);
    compare_with_renderer(&f, a, members, BM_EXPORT_TRACK, f.id[1], 12345, 60000);
    tc_ws_free(a);
    teardown(&f);
}

BM_TEST(a_damaged_take_fails_and_says_why)
{
    if (!bm_export_have_renderer()) {
        printf("    SKIP: this build has no offline renderer (src/render/)\n");
        return;
    }
    fixture f;
    BM_REQUIRE(setup(&f, NULL));
    char path[BM_PATH_LEN];
    BM_REQUIRE(bm_path_join(path, sizeof path, f.session, "takes/0001/edits.json"));
    BM_REQUIRE(bm_fs_write_atomic(path, "{not json", 9) == BM_OK);
    tc_ws *a = tc_client(f.port);
    BM_REQUIRE(a);
    const uint32_t id = start(a, "\"take\":1,\"what\":\"master\"");
    BM_REQUIRE(id != 0);
    bm_json *m = wait_ended(a, id);
    BM_REQUIRE(m != NULL);
    const bm_json *x = find_export(m, id);
    BM_CHECK_STR(tc_str(x, "state"), "failed");
    BM_CHECK_STR(tc_str(x, "code"), "format");
    BM_CHECK(strstr(tc_str(x, "error"), "edits.json") != NULL);
    BM_CHECK_EQ_U(bm_json_len(bm_json_get(x, "files.0.url")), 0);
    bm_json_free(m);
    char dir[BM_PATH_LEN];
    bm_test_rm_ctx_ c;
    memset(&c, 0, sizeof c);
    BM_REQUIRE(bm_path_join(dir, sizeof dir, f.session, "exports"));
    if (bm_fs_list(dir, bm_test_rm_collect_, &c) == BM_OK) BM_CHECK_EQ_I(c.n, 0);
    tc_ws_free(a);
    teardown(&f);
}

BM_TEST(without_a_renderer_an_export_is_unsupported)
{
    if (bm_export_have_renderer()) {
        printf("    SKIP: this build has the offline renderer\n");
        return;
    }
    fixture f;
    BM_REQUIRE(setup(&f, NULL));
    tc_ws *a = tc_client(f.port);
    BM_REQUIRE(a);
    BM_CHECK_STR(refused(a, "\"take\":1,\"what\":\"master\""), "unsupported");
    tc_response r = tc_http(f.port, "GET", "/api/exports", NULL);
    bm_json *v = r.body ? bm_json_parse(r.body, r.body_len, NULL, 0) : NULL;
    BM_REQUIRE(v != NULL);
    BM_CHECK(!bm_json_bool(tc_path(v, "renderer"), true));
    bm_json_free(v);
    tc_response_free(&r);
    tc_ws_free(a);
    teardown(&f);
}

BM_TEST_MAIN("export_server",
             BM_CASE(a_page_exports_the_master_and_downloads_it),
             BM_CASE(a_page_exports_and_downloads_an_mp3),
             BM_CASE(stems_and_one_track_in_16_bit),
             BM_CASE(what_cannot_be_exported_is_refused),
             BM_CASE(cancel_delete_and_the_session_boundary),
             BM_CASE(stems_leave_out_a_track_no_longer_in_the_mixer),
             BM_CASE(a_page_on_another_computer_downloads_the_file),
             BM_CASE(the_download_is_what_the_renderer_renders),
             BM_CASE(a_damaged_take_fails_and_says_why),
             BM_CASE(without_a_renderer_an_export_is_unsupported))
