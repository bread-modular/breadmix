/*
 * test_server_inserts.c - inserts over the protocol (docs/PROTOCOL.md, 4.1,
 * 4.2 and 5.9): the effects in `hello`, the slots in `state`, insert_set,
 * insert_bypass and insert_param with what they check, the `state` every
 * client gets after each, and inserts kept with the session.  The effects
 * are whatever the registry (bm_fx.h) has, and the Compressor ("compressor",
 * fully wet by default) among them, apart from the Glue compressor.
 */
#include "bm_test.h"
#include "bm_test_util.h"
#include "bm_test_ws.h"

#include "breadmix/bm_app.h"
#include "breadmix/bm_audio_dummy.h"
#include "breadmix/bm_fx.h"
#include "breadmix/bm_server.h"

#define TRACKS 2

typedef struct fixture {
    char              dir[512];
    bm_audio_backend *audio;
    bm_midi_backend  *midi;
    bm_app           *app;
    bm_server        *server;
    uint16_t          port;
    uint32_t          track[TRACKS];
    uint32_t          bus;          /* the first one */
    const bm_fx_desc *fx;           /* the effect with the most parameters */
} fixture;

static bool setup(fixture *f)
{
    memset(f, 0, sizeof *f);
    bm_platform_init();
    bm_log_set_level(BM_LOG_ERROR);
    for (unsigned i = 0; i < bm_fx_count(); i++)
        if (!f->fx || bm_fx_at(i)->n_params > f->fx->n_params) f->fx = bm_fx_at(i);
    if (!f->fx || f->fx->n_params == 0) return false;
    if (!bm_test_tmpdir(f->dir, sizeof f->dir, "server-inserts")) return false;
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
    bm_model *m = calloc(1, sizeof *m);
    if (!m) return false;
    bm_app_get_model(f->app, m);
    f->bus = m->n_buses ? m->buses[0].id : 0;
    free(m);
    if (!f->bus || bm_app_engine_start(f->app) != BM_OK) return false;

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

/* The `state`s that came up to the pong of our own ping; the last one in
 * *last (NULL if none; free it). */
static int states_until_pong(tc_ws *w, bm_json **last)
{
    char ping[64];
    int t = ++w->seq, n = 0;
    *last = NULL;
    snprintf(ping, sizeof ping, "{\"op\":\"ping\",\"t\":%d}", t);
    if (!tc_ws_text(w, ping)) return -1;
    for (;;) {
        bm_json *m = tc_next(w, 5000);
        if (!m) return -1;
        if (!strcmp(tc_op(m), "state")) {
            n++;
            bm_json_free(*last);
            *last = m;
            continue;
        }
        bool done = !strcmp(tc_op(m), "pong") && tc_num(m, "t") == t;
        bm_json_free(m);
        if (done) return n;
    }
}

/* Reads what came before, sends a command with a seq and checks that its
 * ack comes before any `state`; then returns the `state` that follows (free
 * it). */
static bm_json *ack_then_state(tc_ws *w, const char *body)
{
    char msg[1024];
    bm_json *before;
    if (states_until_pong(w, &before) < 0) return NULL;
    bm_json_free(before);
    int seq = ++w->seq;
    snprintf(msg, sizeof msg, "%s,\"seq\":%d}", body, seq);
    if (!tc_ws_text(w, msg)) return NULL;
    for (;;) {
        bm_json *m = tc_next(w, 5000);
        if (!m) return NULL;
        const char *op = tc_op(m);
        if (!strcmp(op, "state") || !strcmp(op, "error")) {
            BM_FAIL_("%s before the ack of %s", op, body);
            bm_json_free(m);
            return NULL;
        }
        bool acked = !strcmp(op, "ack") && tc_num(m, "seq") == seq;
        bm_json_free(m);
        if (acked) break;
    }
    return tc_wait(w, "state", 2000);
}

/* A parameter that takes any value of its range: not a switch or a choice. */
static unsigned continuous(const bm_fx_desc *d)
{
    for (unsigned k = 0; k < d->n_params && k < BM_FX_MAX_PARAMS; k++)
        if (strcmp(d->params[k].kind, "bool") != 0 && strcmp(d->params[k].kind, "enum") != 0)
            return k;
    return 0;
}

static unsigned n_params(const bm_fx_desc *d)
{
    return d->n_params < BM_FX_MAX_PARAMS ? d->n_params : BM_FX_MAX_PARAMS;
}

/* `inserts` of a strip in a state: BM_INLINE_INSERTS entries, all null. */
static bool all_null(const bm_json *list)
{
    if (bm_json_typeof(list) != BM_JSON_ARRAY || bm_json_len(list) != BM_INLINE_INSERTS) return false;
    for (size_t i = 0; i < BM_INLINE_INSERTS; i++)
        if (bm_json_typeof(bm_json_at(list, i)) != BM_JSON_NULL) return false;
    return true;
}

/* `in` with every `token` replaced by `with`. */
static void replace(char *out, size_t len, const char *in, const char *token, const char *with)
{
    size_t at = 0;
    const size_t n = strlen(token);
    while (*in && at + 1 < len) {
        if (strncmp(in, token, n) == 0) {
            at += (size_t)snprintf(out + at, len - at, "%s", with);
            in += n;
        } else {
            out[at++] = *in++;
        }
    }
    out[at < len ? at : len - 1] = '\0';
}

static const char *or_empty(const char *s)
{
    return s ? s : "";
}

/* The Glue compressor, whatever its type is called; NULL if there is none. */
static const bm_fx_desc *glue_compressor(void)
{
    for (unsigned i = 0; i < bm_fx_count(); i++)
        if (strncmp(or_empty(bm_fx_at(i)->label), "Glue", 4) == 0) return bm_fx_at(i);
    return NULL;
}

/* Slot `slot` of a strip's inserts in a state is `d` at its defaults,
 * switched in. */
static void check_defaults(const bm_json *st, const char *strip, int slot, const bm_fx_desc *d)
{
    char path[64];
    snprintf(path, sizeof path, "%s.inserts.%d.type", strip, slot);
    BM_CHECK_STR(tc_str(st, path), d->type);
    snprintf(path, sizeof path, "%s.inserts.%d.bypass", strip, slot);
    BM_CHECK(bm_json_typeof(tc_path(st, path)) == BM_JSON_BOOL);
    BM_CHECK(!bm_json_bool(tc_path(st, path), true));
    snprintf(path, sizeof path, "%s.inserts.%d.params", strip, slot);
    BM_REQUIRE(bm_json_len(tc_path(st, path)) == n_params(d));
    for (unsigned k = 0; k < n_params(d); k++) {
        snprintf(path, sizeof path, "%s.inserts.%d.params.%u", strip, slot, k);
        BM_CHECK((float)tc_num(st, path) == d->params[k].def);
    }
}

/* ---- tests ---------------------------------------------------------------- */

BM_TEST(effects_in_hello_and_slots_in_state)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    tc_ws *w = tc_ws_open(f.port, NULL);
    BM_REQUIRE(w);
    bm_json *hello = tc_next(w, 5000);
    BM_REQUIRE(hello && !strcmp(tc_op(hello), "hello"));
    BM_CHECK_NEAR(tc_num(hello, "limits.inserts"), BM_MAX_INSERTS, 0);
    const bm_json *fx = tc_path(hello, "fx");
    BM_REQUIRE(bm_json_typeof(fx) == BM_JSON_ARRAY);
    BM_CHECK_EQ_U(bm_json_len(fx), bm_fx_count());
    for (unsigned i = 0; i < bm_fx_count() && i < bm_json_len(fx); i++) {
        const bm_fx_desc *d = bm_fx_at(i);
        const bm_json *e = bm_json_at(fx, i);
        BM_CHECK_STR(tc_str(e, "type"), d->type);
        BM_CHECK_STR(tc_str(e, "label"), or_empty(d->label));
        BM_REQUIRE(bm_json_len(tc_path(e, "params")) == n_params(d));
        for (unsigned k = 0; k < n_params(d); k++) {
            const bm_fx_param_desc *p = &d->params[k];
            const bm_json *q = bm_json_at(tc_path(e, "params"), k);
            BM_CHECK_STR(tc_str(q, "id"), or_empty(p->id));
            BM_CHECK_STR(tc_str(q, "label"), or_empty(p->label));
            BM_CHECK_STR(tc_str(q, "unit"), or_empty(p->unit));
            BM_CHECK_STR(tc_str(q, "kind"), or_empty(p->kind));
            BM_CHECK_STR(tc_str(q, "options"), or_empty(p->options));
            /* the same float, through the shortest text that gives it back */
            BM_CHECK((float)tc_num(q, "min") == p->min && (float)tc_num(q, "max") == p->max);
            BM_CHECK((float)tc_num(q, "def") == p->def && (float)tc_num(q, "step") == p->step);
        }
    }
    bm_json_free(hello);

    bm_json *st = tc_next(w, 5000);
    BM_REQUIRE(st && !strcmp(tc_op(st), "state"));
    for (int i = 0; i < TRACKS; i++) {
        char path[32];
        snprintf(path, sizeof path, "tracks.%d.inserts", i);
        BM_CHECK(all_null(tc_path(st, path)));
    }
    BM_CHECK(all_null(tc_path(st, "buses.0.inserts")));
    BM_CHECK(all_null(tc_path(st, "master.inserts")));
    bm_json_free(st);
    tc_ws_free(w);
    teardown(&f);
}

BM_TEST(every_client_hears_of_a_change)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    const bm_fx_desc *d = f.fx;
    const unsigned n = n_params(d);
    tc_ws *a = tc_client(f.port), *b = tc_client(f.port);
    BM_REQUIRE(a && b);
    char msg[512], path[64];
    bm_json *st, *last;

    /* An effect into slot 2 of track 1: defaults, not bypassed. */
    snprintf(msg, sizeof msg, "{\"op\":\"insert_set\",\"strip\":\"track\",\"id\":%u,\"slot\":2,"
             "\"type\":\"%s\"", (unsigned)f.track[1], d->type);
    st = ack_then_state(a, msg);
    BM_REQUIRE(st);
    BM_CHECK(all_null(tc_path(st, "tracks.0.inserts")));
    BM_CHECK(bm_json_typeof(tc_path(st, "tracks.1.inserts.1")) == BM_JSON_NULL);
    BM_CHECK_STR(tc_str(st, "tracks.1.inserts.2.type"), d->type);
    BM_CHECK(bm_json_typeof(tc_path(st, "tracks.1.inserts.2.bypass")) == BM_JSON_BOOL);
    BM_CHECK(!bm_json_bool(tc_path(st, "tracks.1.inserts.2.bypass"), true));
    BM_REQUIRE(bm_json_len(tc_path(st, "tracks.1.inserts.2.params")) == n);
    for (unsigned k = 0; k < n; k++) {
        snprintf(path, sizeof path, "tracks.1.inserts.2.params.%u", k);
        BM_CHECK((float)tc_num(st, path) == d->params[k].def);
    }
    bm_json_free(st);
    BM_CHECK_EQ_I(states_until_pong(b, &last), 1);
    BM_CHECK_STR(tc_str(last, "tracks.1.inserts.2.type"), d->type);
    bm_json_free(last);

    /* A value beyond the range is limited, and the sender hears so too;
     * the same again still brings a state to everyone. */
    for (int round = 0; round < 2; round++) {
        snprintf(msg, sizeof msg, "{\"op\":\"insert_param\",\"strip\":\"track\",\"id\":%u,"
                 "\"slot\":2,\"param\":%u,\"value\":1e300", (unsigned)f.track[1], n - 1);
        st = ack_then_state(a, msg);
        BM_REQUIRE(st);
        snprintf(path, sizeof path, "tracks.1.inserts.2.params.%u", n - 1);
        BM_CHECK((float)tc_num(st, path) == d->params[n - 1].max);
        bm_json_free(st);
        BM_CHECK_EQ_I(states_until_pong(b, &last), 1);
        BM_CHECK((float)tc_num(last, path) == d->params[n - 1].max);
        bm_json_free(last);
    }
    /* Into range: exactly what was sent. */
    const unsigned c = continuous(d);
    const bm_fx_param_desc *pc = &d->params[c];
    const float mid = pc->min + (pc->max - pc->min) / 3.0f;
    char mid_path[64];
    snprintf(mid_path, sizeof mid_path, "tracks.1.inserts.2.params.%u", c);
    snprintf(msg, sizeof msg, "{\"op\":\"insert_param\",\"strip\":\"track\",\"id\":%u,"
             "\"slot\":2,\"param\":%u,\"value\":%.9g", (unsigned)f.track[1], c, (double)mid);
    st = ack_then_state(b, msg);
    BM_REQUIRE(st);
    BM_CHECK((float)tc_num(st, mid_path) == mid);
    bm_json_free(st);
    BM_CHECK_EQ_I(states_until_pong(a, &last), 1);
    bm_json_free(last);

    /* Bypass. */
    snprintf(msg, sizeof msg, "{\"op\":\"insert_bypass\",\"strip\":\"track\",\"id\":%u,"
             "\"slot\":2,\"bypass\":true", (unsigned)f.track[1]);
    st = ack_then_state(a, msg);
    BM_REQUIRE(st);
    BM_CHECK(bm_json_bool(tc_path(st, "tracks.1.inserts.2.bypass"), false));
    BM_CHECK((float)tc_num(st, mid_path) == mid);
    bm_json_free(st);

    /* A command without seq is carried out as well, silently but for the
     * state. */
    snprintf(msg, sizeof msg, "{\"op\":\"insert_bypass\",\"strip\":\"track\",\"id\":%u,"
             "\"slot\":2,\"bypass\":false}", (unsigned)f.track[1]);
    BM_CHECK(tc_ws_text(a, msg));
    BM_CHECK_EQ_I(states_until_pong(a, &last), 1);
    BM_CHECK(!bm_json_bool(tc_path(last, "tracks.1.inserts.2.bypass"), true));
    bm_json_free(last);
    BM_CHECK_EQ_I(states_until_pong(b, &last), 2);
    BM_CHECK(!bm_json_bool(tc_path(last, "tracks.1.inserts.2.bypass"), true));
    bm_json_free(last);

    /* The master, with its id 0 or without; a bus. */
    snprintf(msg, sizeof msg, "{\"op\":\"insert_set\",\"strip\":\"master\",\"slot\":0,"
             "\"type\":\"%s\"", d->type);
    st = ack_then_state(a, msg);
    BM_CHECK_STR(tc_str(st, "master.inserts.0.type"), d->type);
    bm_json_free(st);
    snprintf(msg, sizeof msg, "{\"op\":\"insert_set\",\"strip\":\"master\",\"id\":0,"
             "\"slot\":%d,\"type\":\"%s\"", BM_MAX_INSERTS - 1, d->type);
    st = ack_then_state(a, msg);
    snprintf(path, sizeof path, "master.inserts.%d.type", BM_MAX_INSERTS - 1);
    BM_CHECK_STR(tc_str(st, path), d->type);
    bm_json_free(st);
    snprintf(msg, sizeof msg, "{\"op\":\"insert_bypass\",\"strip\":\"master\",\"id\":0,"
             "\"slot\":0,\"bypass\":true");
    st = ack_then_state(a, msg);
    BM_CHECK(bm_json_bool(tc_path(st, "master.inserts.0.bypass"), false));
    bm_json_free(st);
    snprintf(msg, sizeof msg, "{\"op\":\"insert_set\",\"strip\":\"bus\",\"id\":%u,\"slot\":1,"
             "\"type\":\"%s\"", (unsigned)f.bus, d->type);
    st = ack_then_state(b, msg);
    BM_CHECK_STR(tc_str(st, "buses.0.inserts.1.type"), d->type);
    BM_CHECK(bm_json_typeof(tc_path(st, "buses.0.inserts.0")) == BM_JSON_NULL);
    bm_json_free(st);

    /* "" empties a slot, also one that is empty already. */
    snprintf(msg, sizeof msg, "{\"op\":\"insert_set\",\"strip\":\"track\",\"id\":%u,\"slot\":2,"
             "\"type\":\"\"", (unsigned)f.track[1]);
    for (int round = 0; round < 2; round++) {
        st = ack_then_state(a, msg);
        BM_REQUIRE(st);
        BM_CHECK(all_null(tc_path(st, "tracks.1.inserts")));
        BM_CHECK_STR(tc_str(st, "master.inserts.0.type"), d->type);
        bm_json_free(st);
    }

    BM_CHECK(!a->bad && !b->bad);
    tc_ws_free(a);
    tc_ws_free(b);
    teardown(&f);
}

BM_TEST(commands_check_their_members)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    const bm_fx_desc *d = f.fx;
    tc_ws *a = tc_client(f.port), *b = tc_client(f.port);
    BM_REQUIRE(a && b);
    char msg[512], what[512];
    const unsigned t = f.track[0];
    snprintf(msg, sizeof msg, "{\"op\":\"insert_set\",\"strip\":\"track\",\"id\":%u,\"slot\":0,"
             "\"type\":\"%s\"", t, d->type);
    BM_CHECK_STR(tc_result(a, msg), "ack");
    bm_json *last;
    BM_CHECK_EQ_I(states_until_pong(b, &last), 1);
    bm_json_free(last);

    /* %u is track 0's id, %s an effect.  Each with what it must get. */
    static const struct {
        const char *body, *code;
    } cases[] = {
        { "\"op\":\"insert_set\",\"id\":%u,\"slot\":0,\"type\":\"%s\"", "bad_request" },
        { "\"op\":\"insert_set\",\"strip\":1,\"id\":%u,\"slot\":0,\"type\":\"%s\"", "bad_request" },
        { "\"op\":\"insert_set\",\"strip\":\"track\",\"slot\":0,\"type\":\"%s\"", "bad_request" },
        { "\"op\":\"insert_set\",\"strip\":\"track\",\"id\":\"%u\",\"slot\":0,\"type\":\"%s\"", "bad_request" },
        { "\"op\":\"insert_set\",\"strip\":\"track\",\"id\":%u,\"type\":\"%s\"", "bad_request" },
        { "\"op\":\"insert_set\",\"strip\":\"track\",\"id\":%u,\"slot\":0.5,\"type\":\"%s\"", "bad_request" },
        { "\"op\":\"insert_set\",\"strip\":\"track\",\"id\":%u,\"slot\":\"0\",\"type\":\"%s\"", "bad_request" },
        { "\"op\":\"insert_set\",\"strip\":\"track\",\"id\":%u,\"slot\":0", "bad_request" },
        { "\"op\":\"insert_set\",\"strip\":\"track\",\"id\":%u,\"slot\":0,\"type\":null", "bad_request" },
        { "\"op\":\"insert_set\",\"strip\":\"tape\",\"id\":%u,\"slot\":0,\"type\":\"%s\"", "invalid" },
        { "\"op\":\"insert_set\",\"strip\":\"track\",\"id\":%u,\"slot\":-1,\"type\":\"%s\"", "invalid" },
        { "\"op\":\"insert_set\",\"strip\":\"track\",\"id\":%u,\"slot\":32,\"type\":\"%s\"", "invalid" },
        { "\"op\":\"insert_set\",\"strip\":\"track\",\"id\":%u,\"slot\":1e30,\"type\":\"%s\"", "invalid" },
        { "\"op\":\"insert_set\",\"strip\":\"track\",\"id\":%u,\"slot\":0,\"type\":\"%s?\"", "invalid" },
        { "\"op\":\"insert_set\",\"strip\":\"track\",\"id\":%u,\"slot\":0,\"type\":\"%s\\u0000\"", "invalid" },
        { "\"op\":\"insert_set\",\"strip\":\"track\",\"id\":%u,\"slot\":0,\"type\":"
          "\"%s0123456789012345678901234567890123456789012345678901234567890123456789\"", "invalid" },
        { "\"op\":\"insert_set\",\"strip\":\"track\",\"id\":9%u,\"slot\":0,\"type\":\"%s\"", "not_found" },
        { "\"op\":\"insert_set\",\"strip\":\"track\",\"id\":-%u,\"slot\":0,\"type\":\"%s\"", "not_found" },
        { "\"op\":\"insert_set\",\"strip\":\"bus\",\"id\":%u,\"slot\":0,\"type\":\"%s\"", "not_found" },
        { "\"op\":\"insert_set\",\"strip\":\"master\",\"id\":%u,\"slot\":0,\"type\":\"%s\"", "not_found" },
        { "\"op\":\"insert_set\",\"strip\":\"track\",\"id\":4294967296%u,\"slot\":0,\"type\":\"%s\"", "not_found" },

        { "\"op\":\"insert_bypass\",\"strip\":\"track\",\"id\":%u,\"slot\":0", "bad_request" },
        { "\"op\":\"insert_bypass\",\"strip\":\"track\",\"id\":%u,\"slot\":0,\"bypass\":1", "bad_request" },
        { "\"op\":\"insert_bypass\",\"strip\":\"track\",\"id\":%u,\"slot\":0,\"bypass\":\"true\"", "bad_request" },
        { "\"op\":\"insert_bypass\",\"strip\":\"track\",\"id\":%u,\"slot\":1,\"bypass\":true", "invalid" },
        { "\"op\":\"insert_bypass\",\"strip\":\"track\",\"id\":%u,\"slot\":9,\"bypass\":true", "invalid" },
        { "\"op\":\"insert_bypass\",\"strip\":\"track\",\"id\":9%u,\"slot\":0,\"bypass\":true", "not_found" },

        { "\"op\":\"insert_param\",\"strip\":\"track\",\"id\":%u,\"slot\":0,\"value\":1", "bad_request" },
        { "\"op\":\"insert_param\",\"strip\":\"track\",\"id\":%u,\"slot\":0,\"param\":0", "bad_request" },
        { "\"op\":\"insert_param\",\"strip\":\"track\",\"id\":%u,\"slot\":0,\"param\":\"0\",\"value\":1", "bad_request" },
        { "\"op\":\"insert_param\",\"strip\":\"track\",\"id\":%u,\"slot\":0,\"param\":0.5,\"value\":1", "bad_request" },
        { "\"op\":\"insert_param\",\"strip\":\"track\",\"id\":%u,\"slot\":0,\"param\":0,\"value\":\"1\"", "bad_request" },
        { "\"op\":\"insert_param\",\"strip\":\"track\",\"id\":%u,\"slot\":0,\"param\":0,\"value\":true", "bad_request" },
        { "\"op\":\"insert_param\",\"strip\":\"track\",\"id\":%u,\"slot\":0,\"param\":0,\"value\":null", "bad_request" },
        { "\"op\":\"insert_param\",\"strip\":\"track\",\"id\":%u,\"slot\":0,\"param\":-1,\"value\":1", "invalid" },
        { "\"op\":\"insert_param\",\"strip\":\"track\",\"id\":%u,\"slot\":0,\"param\":32,\"value\":1", "invalid" },
        { "\"op\":\"insert_param\",\"strip\":\"track\",\"id\":%u,\"slot\":0,\"param\":4294967296,\"value\":1", "invalid" },
        { "\"op\":\"insert_param\",\"strip\":\"track\",\"id\":%u,\"slot\":1,\"param\":0,\"value\":1", "invalid" },
        { "\"op\":\"insert_param\",\"strip\":\"track\",\"id\":%u,\"slot\":4,\"param\":0,\"value\":1", "invalid" },
        { "\"op\":\"insert_param\",\"strip\":\"track\",\"id\":9%u,\"slot\":0,\"param\":0,\"value\":1", "not_found" },
    };
    char ids[16];
    snprintf(ids, sizeof ids, "%u", t);
    for (size_t i = 0; i < BM_ARRAY_LEN(cases); i++) {
        char half[512];
        what[0] = '{';
        replace(half, sizeof half, cases[i].body, "%u", ids);
        replace(what + 1, sizeof what - 1, half, "%s", d->type);
        const char *got = tc_result(a, what);
        bm_test_checks_++;
        if (strcmp(got, cases[i].code) != 0) BM_FAIL_("%s -> %s, not %s", what, got, cases[i].code);
    }

    /* A parameter number beyond the effect's is refused and says why. */
    snprintf(msg, sizeof msg, "{\"op\":\"insert_param\",\"strip\":\"track\",\"id\":%u,\"slot\":0,"
             "\"param\":%u,\"value\":0", t, d->n_params);
    bm_json *e = tc_ask(a, msg);
    BM_CHECK_STR(tc_str(e, "code"), "invalid");
    BM_CHECK(strstr(tc_str(e, "msg"), d->type) != NULL);
    bm_json_free(e);
    snprintf(msg, sizeof msg, "{\"op\":\"insert_bypass\",\"strip\":\"track\",\"id\":%u,\"slot\":3,"
             "\"bypass\":true", t);
    e = tc_ask(a, msg);
    BM_CHECK(strstr(tc_str(e, "msg"), "empty") != NULL);
    bm_json_free(e);

    /* Without seq a failure is still told. */
    BM_CHECK(tc_ws_text(a, "{\"op\":\"insert_set\",\"strip\":\"track\",\"id\":0,\"slot\":0,"
                           "\"type\":\"\"}"));
    e = tc_wait(a, "error", 2000);
    BM_CHECK(bm_json_typeof(tc_path(e, "seq")) == BM_JSON_NULL);
    BM_CHECK_STR(tc_str(e, "code"), "not_found");
    bm_json_free(e);

    /* None of it changed anything, so nobody heard of it. */
    BM_CHECK_EQ_I(states_until_pong(b, &last), 0);
    BM_CHECK_EQ_I(states_until_pong(a, &last), 0);
    BM_CHECK(!a->bad && !b->bad);
    tc_ws_free(a);
    tc_ws_free(b);
    teardown(&f);
}

/* A knob dragged as a page does it, 30 times a second: the state follows
 * each move and the meters go on. */
BM_TEST(a_dragged_knob_leaves_the_meters_alone)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    const unsigned c = continuous(f.fx);
    const bm_fx_param_desc *p = &f.fx->params[c];
    char path[64];
    snprintf(path, sizeof path, "master.inserts.1.params.%u", c);
    tc_ws *a = tc_client(f.port), *b = tc_client(f.port);
    BM_REQUIRE(a && b);
    char msg[256];
    snprintf(msg, sizeof msg, "{\"op\":\"insert_set\",\"strip\":\"master\",\"slot\":1,"
             "\"type\":\"%s\"", f.fx->type);
    BM_CHECK_STR(tc_result(a, msg), "ack");
    BM_CHECK(tc_ws_meters(b, 2000));

    const unsigned before = b->meters;
    const uint64_t start = tc_ms();
    int moves = 0, states = 0;
    float v = 0.0f;
    bm_json *last = NULL;
    while (tc_ms() - start < 1000) {
        v = p->min + (p->max - p->min) * (float)(moves % 30) / 30.0f;
        snprintf(msg, sizeof msg, "{\"op\":\"insert_param\",\"strip\":\"master\",\"slot\":1,"
                 "\"param\":%u,\"value\":%.9g}", c, (double)v);
        BM_REQUIRE(tc_ws_text(a, msg));
        moves++;
        /* What the other page gets meanwhile; a reads its own as it goes. */
        const uint64_t until = tc_ms() + 33;
        for (uint64_t now = tc_ms(); now < until; now = tc_ms()) {
            bm_json *m = tc_next(b, (int)(until - now));
            if (!m) break;
            if (strcmp(tc_op(m), "state") != 0) {
                bm_json_free(m);
                continue;
            }
            states++;
            bm_json_free(last);
            last = m;
        }
        while (tc_ws_recv(a, 0, false) == 1) {}
    }
    bm_json *tail;
    const int more = states_until_pong(b, &tail);
    BM_CHECK(more >= 0);
    if (tail) {
        bm_json_free(last);
        last = tail;
    }
    /* Every move brought a state, and the last one has the last value. */
    BM_CHECK_EQ_I(states + more, moves);
    BM_CHECK((float)tc_num(last, path) == v);
    bm_json_free(last);
    /* About 30 frames in that second; far fewer would mean the states
     * crowd them out. */
    BM_CHECK(b->meters - before >= 15);
    BM_CHECK(!a->bad && !b->bad);
    tc_ws_free(a);
    tc_ws_free(b);
    teardown(&f);
}

/* Saved with the session, read again with it; an earlier session without
 * inserts has none. */
BM_TEST(inserts_are_kept_with_the_session)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    const bm_fx_desc *d = f.fx;
    const unsigned n = n_params(d);
    tc_ws *a = tc_client(f.port);
    BM_REQUIRE(a);
    char msg[BM_PATH_LEN + 128], path[BM_PATH_LEN];
    BM_CHECK_STR(tc_result(a, "{\"op\":\"session.new\",\"name\":\"fx\""), "ack");
    snprintf(msg, sizeof msg, "{\"op\":\"insert_set\",\"strip\":\"track\",\"id\":%u,\"slot\":3,"
             "\"type\":\"%s\"", (unsigned)f.track[0], d->type);
    BM_CHECK_STR(tc_result(a, msg), "ack");
    snprintf(msg, sizeof msg, "{\"op\":\"insert_param\",\"strip\":\"track\",\"id\":%u,\"slot\":3,"
             "\"param\":%u,\"value\":-1e30", (unsigned)f.track[0], n - 1);
    BM_CHECK_STR(tc_result(a, msg), "ack");
    snprintf(msg, sizeof msg, "{\"op\":\"insert_bypass\",\"strip\":\"track\",\"id\":%u,\"slot\":3,"
             "\"bypass\":true", (unsigned)f.track[0]);
    BM_CHECK_STR(tc_result(a, msg), "ack");
    snprintf(msg, sizeof msg, "{\"op\":\"insert_set\",\"strip\":\"bus\",\"id\":%u,\"slot\":0,"
             "\"type\":\"%s\"", (unsigned)f.bus, d->type);
    BM_CHECK_STR(tc_result(a, msg), "ack");
    snprintf(msg, sizeof msg, "{\"op\":\"insert_set\",\"strip\":\"master\",\"slot\":2,"
             "\"type\":\"%s\"", d->type);
    BM_CHECK_STR(tc_result(a, msg), "ack");
    BM_CHECK_STR(tc_result(a, "{\"op\":\"session.save\""), "ack");

    /* On the disk as in `state`. */
    BM_REQUIRE(bm_path_join(path, sizeof path, f.dir, "fx/session.json"));
    char *text = NULL;
    size_t len;
    BM_REQUIRE(bm_fs_read_all(path, &text, &len, 1 << 20) == BM_OK);
    bm_json *file = bm_json_parse(text, len, NULL, 0);
    free(text);
    BM_REQUIRE(file);
    BM_CHECK_STR(tc_str(file, "tracks.0.inserts.3.type"), d->type);
    BM_CHECK(bm_json_bool(tc_path(file, "tracks.0.inserts.3.bypass"), false));
    snprintf(path, sizeof path, "tracks.0.inserts.3.params.%u", n - 1);
    BM_CHECK((float)tc_num(file, path) == d->params[n - 1].min);
    BM_CHECK_STR(tc_str(file, "buses.0.inserts.0.type"), d->type);
    BM_CHECK_STR(tc_str(file, "master.inserts.2.type"), d->type);
    BM_CHECK(all_null(tc_path(file, "tracks.1.inserts")));
    bm_json_free(file);

    /* Closed: the default mixer, no effects.  Opened: all of them back. */
    BM_CHECK_STR(tc_result(a, "{\"op\":\"session.close\""), "ack");
    bm_json *st = tc_wait(a, "state", 2000);
    BM_REQUIRE(st);
    BM_CHECK(all_null(tc_path(st, "master.inserts")));
    bm_json_free(st);
    BM_REQUIRE(bm_path_join(path, sizeof path, f.dir, "fx"));
    snprintf(msg, sizeof msg, "{\"op\":\"session.open\",\"dir\":\"%s\"", path);
    BM_CHECK_STR(tc_result(a, msg), "ack");
    st = tc_wait(a, "state", 2000);
    BM_REQUIRE(st);
    BM_CHECK_STR(tc_str(st, "session.name"), "fx");
    BM_CHECK_STR(tc_str(st, "tracks.0.inserts.3.type"), d->type);
    BM_CHECK(bm_json_bool(tc_path(st, "tracks.0.inserts.3.bypass"), false));
    snprintf(path, sizeof path, "tracks.0.inserts.3.params.%u", n - 1);
    BM_CHECK((float)tc_num(st, path) == d->params[n - 1].min);
    BM_CHECK_STR(tc_str(st, "buses.0.inserts.0.type"), d->type);
    BM_CHECK_STR(tc_str(st, "master.inserts.2.type"), d->type);
    bm_json_free(st);

    /* A session of an earlier BreadMix, written without inserts. */
    BM_REQUIRE(bm_path_join(path, sizeof path, f.dir, "old/takes"));
    BM_REQUIRE(bm_fs_mkdir_p(path) == BM_OK);
    BM_REQUIRE(bm_path_join(path, sizeof path, f.dir, "old/session.json"));
    static const char old[] = "{\"format\":1,\"name\":\"old\",\"next_id\":4,"
                              "\"buses\":[{\"id\":1,\"name\":\"Bus 1\"}],"
                              "\"tracks\":[{\"id\":3,\"name\":\"Kick\"}],\"master\":{\"gain\":0}}";
    BM_REQUIRE(bm_fs_write_atomic(path, old, sizeof old - 1) == BM_OK);
    BM_REQUIRE(bm_path_join(path, sizeof path, f.dir, "old"));
    snprintf(msg, sizeof msg, "{\"op\":\"session.open\",\"dir\":\"%s\"", path);
    BM_CHECK_STR(tc_result(a, msg), "ack");
    st = tc_wait(a, "state", 2000);
    BM_REQUIRE(st);
    BM_CHECK_STR(tc_str(st, "tracks.0.name"), "Kick");
    BM_CHECK(all_null(tc_path(st, "tracks.0.inserts")));
    BM_CHECK(all_null(tc_path(st, "buses.0.inserts")));
    BM_CHECK(all_null(tc_path(st, "master.inserts")));
    bm_json_free(st);

    BM_CHECK(!a->bad);
    tc_ws_free(a);
    teardown(&f);
}

/* "compressor" is the Compressor: the one that is fully wet by default
 * (its defaults are the registry's), listed once and not to be mistaken for
 * the Glue compressor.  The two sit side by side with their own settings,
 * and one in the other's place starts again from its own defaults. */
BM_TEST(the_compressor_is_not_the_glue_compressor)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    const bm_fx_desc *c = bm_fx_find("compressor"), *g = glue_compressor();
    BM_REQUIRE(c);
    BM_CHECK_STR(c->label, "Compressor");
    BM_CHECK(c != g);
    BM_REQUIRE(c->n_params >= 1);

    tc_ws *w = tc_ws_open(f.port, NULL);
    BM_REQUIRE(w);
    bm_json *hello = tc_next(w, 5000);
    BM_REQUIRE(hello && !strcmp(tc_op(hello), "hello"));
    const bm_json *fx = tc_path(hello, "fx");
    unsigned named = 0, labelled = 0;
    for (size_t i = 0; i < bm_json_len(fx); i++) {
        const bool is_c = !strcmp(tc_str(bm_json_at(fx, i), "type"), "compressor");
        named += is_c;
        labelled += !strcmp(tc_str(bm_json_at(fx, i), "label"), "Compressor");
        if (is_c) BM_CHECK_STR(tc_str(bm_json_at(fx, i), "label"), "Compressor");
        if (g && !strcmp(tc_str(bm_json_at(fx, i), "type"), g->type))
            BM_CHECK(strcmp(tc_str(bm_json_at(fx, i), "label"), "Compressor") != 0);
    }
    BM_CHECK_EQ_U(named, 1);
    BM_CHECK_EQ_U(labelled, 1);
    bm_json_free(hello);
    tc_ws_free(w);

    tc_ws *a = tc_client(f.port), *b = tc_client(f.port);
    BM_REQUIRE(a && b);
    char msg[512], path[64];
    bm_json *st, *last;

    /* On the bus: switched in, at its defaults, and every client hears so. */
    snprintf(msg, sizeof msg, "{\"op\":\"insert_set\",\"strip\":\"bus\",\"id\":%u,\"slot\":0,"
             "\"type\":\"compressor\"", (unsigned)f.bus);
    st = ack_then_state(a, msg);
    BM_REQUIRE(st);
    check_defaults(st, "buses.0", 0, c);
    bm_json_free(st);
    BM_CHECK_EQ_I(states_until_pong(b, &last), 1);
    check_defaults(last, "buses.0", 0, c);
    bm_json_free(last);

    /* The Glue compressor beside it: another effect, its own defaults. */
    if (g) {
        snprintf(msg, sizeof msg, "{\"op\":\"insert_set\",\"strip\":\"bus\",\"id\":%u,"
                 "\"slot\":1,\"type\":\"%s\"", (unsigned)f.bus, g->type);
        st = ack_then_state(a, msg);
        BM_REQUIRE(st);
        check_defaults(st, "buses.0", 0, c);
        check_defaults(st, "buses.0", 1, g);
        bm_json_free(st);
    }

    /* A setting of the Compressor, then the same type again: kept. */
    const unsigned k = continuous(c);
    const bm_fx_param_desc *p = &c->params[k];
    const float v = p->min + (p->max - p->min) / 7.0f;
    snprintf(path, sizeof path, "buses.0.inserts.0.params.%u", k);
    snprintf(msg, sizeof msg, "{\"op\":\"insert_param\",\"strip\":\"bus\",\"id\":%u,"
             "\"slot\":0,\"param\":%u,\"value\":%.9g", (unsigned)f.bus, k, (double)v);
    st = ack_then_state(b, msg);
    BM_REQUIRE(st);
    BM_CHECK((float)tc_num(st, path) == v);
    bm_json_free(st);
    snprintf(msg, sizeof msg, "{\"op\":\"insert_set\",\"strip\":\"bus\",\"id\":%u,\"slot\":0,"
             "\"type\":\"compressor\"", (unsigned)f.bus);
    st = ack_then_state(a, msg);
    BM_REQUIRE(st);
    BM_CHECK_STR(tc_str(st, "buses.0.inserts.0.type"), "compressor");
    BM_CHECK((float)tc_num(st, path) == v);
    bm_json_free(st);

    /* The Glue compressor in its place, and the Compressor back: each
     * starts from its own defaults. */
    if (g) {
        snprintf(msg, sizeof msg, "{\"op\":\"insert_set\",\"strip\":\"bus\",\"id\":%u,"
                 "\"slot\":0,\"type\":\"%s\"", (unsigned)f.bus, g->type);
        st = ack_then_state(a, msg);
        BM_REQUIRE(st);
        check_defaults(st, "buses.0", 0, g);
        bm_json_free(st);
        snprintf(msg, sizeof msg, "{\"op\":\"insert_set\",\"strip\":\"bus\",\"id\":%u,"
                 "\"slot\":0,\"type\":\"compressor\"", (unsigned)f.bus);
        st = ack_then_state(a, msg);
        BM_REQUIRE(st);
        check_defaults(st, "buses.0", 0, c);
        check_defaults(st, "buses.0", 1, g);
        bm_json_free(st);
    }

    /* The label is not a type. */
    snprintf(msg, sizeof msg, "{\"op\":\"insert_set\",\"strip\":\"master\",\"slot\":0,"
             "\"type\":\"Compressor\"");
    BM_CHECK_STR(tc_result(a, msg), "invalid");

    BM_CHECK(!a->bad && !b->bad);
    tc_ws_free(a);
    tc_ws_free(b);
    teardown(&f);
}

/* The real DSP meter follows the stable position, not a node or its ordinal
 * in the chain. Keep the same subscription while deleting an earlier insert
 * and bypassing/re-enabling the watched one. */
static bm_json *wait_fx_sample(tc_ws *a, int seq, bool active, double previous_stream)
{
    const uint64_t deadline = tc_ms() + 2500;
    while (tc_ms() < deadline) {
        bm_json *m = tc_wait(a, "insert.meter", 300);
        if (!m) continue;
        if (tc_num(m, "seq") == seq && bm_json_bool(tc_path(m, "active"), false) == active &&
            (!active || (tc_num(m, "stream") > previous_stream && tc_num(m, "gr_db") > 1.0)))
            return m;
        bm_json_free(m);
    }
    return NULL;
}

BM_TEST(real_dynamics_meter_on_slot_six)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    tc_ws *a = tc_client(f.port);
    BM_REQUIRE(a);
    BM_REQUIRE(bm_app_insert_set(f.app, BM_STRIP_MASTER, 0, 4, "filter") == BM_OK);
    BM_REQUIRE(bm_app_insert_set(f.app, BM_STRIP_MASTER, 0, 5, "compressor") == BM_OK);
    BM_REQUIRE(bm_app_insert_param(f.app, BM_STRIP_MASTER, 0, 5, 0, -40.0f) == BM_OK);
    BM_REQUIRE(bm_app_insert_sidechain(f.app, BM_STRIP_MASTER, 0, 5, true, f.track[0]) == BM_OK);
    BM_CHECK_STR(tc_result(a, "{\"op\":\"insert.watch\",\"strip\":\"master\",\"slot\":5"), "ack");
    const int seq = a->seq;
    bm_json *m = wait_fx_sample(a, seq, true, 0);
    BM_REQUIRE(m);
    BM_CHECK_EQ_I((int)tc_num(m, "slot"), 5);
    BM_CHECK_STR(tc_str(m, "type"), "compressor");
    BM_CHECK(tc_num(m, "frame") > 0 && tc_num(m, "detector_db") > -20.0);
    double stream = tc_num(m, "stream");
    bm_json_free(m);

    BM_REQUIRE(bm_app_insert_set(f.app, BM_STRIP_MASTER, 0, 4, "") == BM_OK);
    m = wait_fx_sample(a, seq, true, stream);
    BM_REQUIRE(m);
    BM_CHECK_EQ_I((int)tc_num(m, "slot"), 5);
    stream = tc_num(m, "stream");
    bm_json_free(m);

    BM_REQUIRE(bm_app_insert_bypass(f.app, BM_STRIP_MASTER, 0, 5, true) == BM_OK);
    m = wait_fx_sample(a, seq, false, 0);
    BM_REQUIRE(m);
    BM_CHECK_EQ_I((int)tc_num(m, "slot"), 5);
    bm_json_free(m);
    BM_REQUIRE(bm_app_insert_bypass(f.app, BM_STRIP_MASTER, 0, 5, false) == BM_OK);
    m = wait_fx_sample(a, seq, true, stream);
    BM_REQUIRE(m);
    BM_CHECK_EQ_I((int)tc_num(m, "slot"), 5);
    bm_json_free(m);
    tc_ws_free(a);
    teardown(&f);
}

BM_TEST(real_contour_spectrum_over_websocket)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    tc_ws *a = tc_client(f.port);
    BM_REQUIRE(a);
    BM_REQUIRE(bm_app_insert_set(f.app, BM_STRIP_TRACK, f.track[0], 0, "contour") == BM_OK);
    /* Low pass at 20 Hz, below the first dummy input tone. */
    BM_REQUIRE(bm_app_insert_param(f.app, BM_STRIP_TRACK, f.track[0], 0, 2, 20) == BM_OK);
    BM_REQUIRE(bm_app_insert_param(f.app, BM_STRIP_TRACK, f.track[0], 0, 0, 5) == BM_OK);
    char watch[128];
    snprintf(watch, sizeof watch, "{\"op\":\"insert.watch\",\"strip\":\"track\",\"id\":%u,\"slot\":0", f.track[0]);
    BM_CHECK_STR(tc_result(a, watch), "ack");
    const uint64_t until = tc_ms() + 2500;
    bool measured = false;
    while (tc_ms() < until && !measured) {
        bm_json *m = tc_wait(a, "insert.meter", 300);
        if (!m) continue;
        const bm_json *pre = tc_path(m, "pre_db"), *post = tc_path(m, "post_db");
        if (bm_json_len(pre) == BM_SPECTRUM_BINS && bm_json_len(post) == BM_SPECTRUM_BINS) {
            double source = -96, filtered = -96;
            for (unsigned i = 0; i < BM_SPECTRUM_BINS; i++) {
                source = fmax(source, bm_json_num(bm_json_at(pre, i), -96));
                filtered = fmax(filtered, bm_json_num(bm_json_at(post, i), -96));
            }
            measured = source > -50 && filtered < source - 10;
        }
        bm_json_free(m);
    }
    BM_CHECK(measured);
    tc_ws_free(a);
    teardown(&f);
}

BM_TEST_MAIN("server_inserts",
             BM_CASE(real_contour_spectrum_over_websocket), BM_CASE(real_dynamics_meter_on_slot_six), BM_CASE(effects_in_hello_and_slots_in_state),
             BM_CASE(every_client_hears_of_a_change), BM_CASE(commands_check_their_members),
             BM_CASE(a_dragged_knob_leaves_the_meters_alone),
             BM_CASE(inserts_are_kept_with_the_session),
             BM_CASE(the_compressor_is_not_the_glue_compressor))
