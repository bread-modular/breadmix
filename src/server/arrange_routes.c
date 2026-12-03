/*
 * arrange_routes.c - the arrangement view's side of the server: the routes
 * /api/arrange, /api/arrange/peaks and /api/arrange/auto, and the `arrange`
 * message (docs/PROTOCOL.md, section 9).
 *
 * The work is done by bm_arrange (its own threads).  A request waits in
 * BM_CONN_WAIT until the answer is there; the server thread is never held
 * up by it.
 */
#include "server_private.h"

#include "breadmix/bm_arrange.h"
#include "breadmix/bm_util.h"

#include <stdlib.h>
#include <string.h>

#define MS 1000000ull

struct bm_arrange_hook {
    bm_arrange *a;
    bool     changed;            /* tell bm_arrange what is going on */
    uint32_t rev;                /* the last one the pages heard of */
    uint64_t rev_ns;             /* when */
    uint64_t next_tag;
};

/* More than this and an answer could not be queued (BM_OUT_MAX). */
#define MAX_PEAK_CELLS  131072u  /* tracks x columns: at most 8 bytes each */
#define MAX_AUTO_CELLS   65536u  /* lanes x columns: 12 bytes each */
#define REV_MS          250u     /* at most this often */

bool bm_server_arrange_create(bm_server *s)
{
    s->arrange = calloc(1, sizeof *s->arrange);
    if (!s->arrange) return false;
    s->arrange->a = bm_arrange_create(NULL);
    s->arrange->changed = true;
    if (!s->arrange->a) {
        bm_server_arrange_destroy(s);
        return false;
    }
    return true;
}

void bm_server_arrange_destroy(bm_server *s)
{
    if (!s->arrange) return;
    bm_arrange_destroy(s->arrange->a);
    free(s->arrange);
    s->arrange = NULL;
}

size_t bm_server_arrange_index_bytes(bm_server *s)
{
    return s && s->arrange ? bm_arrange_index_bytes(s->arrange->a) : 0;
}

void bm_server_arrange_changed(bm_server *s)
{
    if (s->arrange) s->arrange->changed = true;
}

/* ------------------------------------------------------------------------
 * Requests
 * --------------------------------------------------------------------- */

/* The value of `key` in a query string "a=1&b=2".  False if it is not there
 * or given twice. */
static bool param(bm_http_str q, const char *key, bm_http_str *value)
{
    const size_t klen = strlen(key);
    unsigned found = 0;
    const char *p = q.s, *end = q.s + q.len;
    while (p < end) {
        const char *amp = memchr(p, '&', (size_t)(end - p));
        const char *stop = amp ? amp : end;
        const char *eq = memchr(p, '=', (size_t)(stop - p));
        const char *name_end = eq ? eq : stop;
        if ((size_t)(name_end - p) == klen && memcmp(p, key, klen) == 0) {
            if (found++) return false;
            *value = (bm_http_str){ eq ? eq + 1 : stop, eq ? (size_t)(stop - eq - 1) : 0 };
        }
        p = amp ? amp + 1 : end;
    }
    return found == 1;
}

/* A decimal number 0..max, nothing else. */
static bool number(const char *s, size_t len, uint64_t max, uint64_t *out)
{
    uint64_t v = 0;
    if (len == 0 || len > 20) return false;
    for (size_t i = 0; i < len; i++) {
        if (s[i] < '0' || s[i] > '9' || v > (UINT64_MAX - 9) / 10) return false;
        v = v * 10 + (uint64_t)(s[i] - '0');
    }
    *out = v;
    return v <= max;
}

static bool param_number(bm_http_str q, const char *key, uint64_t max, uint64_t *out)
{
    bm_http_str v;
    return param(q, key, &v) && number(v.s, v.len, max, out);
}

/* Splits "a<sep>b<sep>c": the next piece, false at the end. */
static bool next_piece(bm_http_str *rest, char sep, bm_http_str *piece)
{
    if (!rest->s) return false;
    const char *end = rest->s + rest->len;
    const char *cut = memchr(rest->s, sep, rest->len);
    *piece = (bm_http_str){ rest->s, (size_t)((cut ? cut : end) - rest->s) };
    *rest = cut ? (bm_http_str){ cut + 1, (size_t)(end - cut - 1) } : (bm_http_str){ NULL, 0 };
    return true;
}

/* "track:3:send:2", "bus:1:gain", "master:0:mute": the page's own names for
 * parameters. */
static bool lane_name(bm_http_str s, bm_arrange_lane *lane)
{
    static const char *const kinds[] = { "track", "bus", "master" };
    static const struct { const char *name; uint8_t param; } params[] = {
        { "gain", BM_PARAM_GAIN }, { "pan", BM_PARAM_PAN },   { "mute", BM_PARAM_MUTE },
        { "solo", BM_PARAM_SOLO }, { "send", BM_PARAM_SEND },
    };
    bm_http_str piece[5];
    unsigned n = 0;
    uint64_t v;
    while (n < 5 && next_piece(&s, ':', &piece[n])) n++;
    if (n < 3 || n > 4) return false;

    memset(lane, 0, sizeof *lane);
    unsigned kind = 0;
    while (kind < 3 && !bm_http_eq(piece[0], kinds[kind])) kind++;
    if (kind == 3 || !number(piece[1].s, piece[1].len, UINT32_MAX, &v)) return false;
    lane->kind = (uint8_t)kind;
    lane->id = kind == BM_STRIP_MASTER ? 0 : (uint32_t)v;
    for (unsigned i = 0; i < BM_ARRAY_LEN(params); i++)
        if (bm_http_eq(piece[2], params[i].name)) {
            lane->param = params[i].param;
            if (lane->param != BM_PARAM_SEND) return n == 3;
            if (n != 4 || !number(piece[3].s, piece[3].len, UINT32_MAX, &v)) return false;
            lane->bus = (uint32_t)v;
            return true;
        }
    return false;
}

static bool read_query(bm_http_str q, bm_arrange_query *out)
{
    uint64_t v;
    bm_http_str list, piece;
    if (!param_number(q, "take", UINT32_MAX, &v)) return false;
    out->take = (uint32_t)v;
    if (!param_number(q, "k", BM_ARRANGE_MAX_K, &v)) return false;
    out->k = (uint32_t)v;
    if (!param_number(q, "first", 1ull << 40, &out->first)) return false;
    if (!param_number(q, "n", BM_ARRANGE_MAX_COLS, &v) || v == 0) return false;
    out->n_cols = (uint32_t)v;
    const bool peaks = out->type == BM_ARRANGE_PEAKS;
    if (!param(q, peaks ? "tracks" : "lanes", &list)) return false;
    while (next_piece(&list, ',', &piece)) {
        if (out->n_list == BM_ARRANGE_MAX_LIST) return false;
        if (peaks) {
            if (!number(piece.s, piece.len, UINT32_MAX, &v)) return false;
            out->track[out->n_list++] = (uint32_t)v;
        } else if (!lane_name(piece, &out->lane[out->n_list++])) {
            return false;
        }
    }
    return out->n_list > 0 && (uint64_t)out->n_list * out->n_cols <= (peaks ? MAX_PEAK_CELLS : MAX_AUTO_CELLS);
}

bool bm_server_arrange_route(bm_server *s, bm_conn *c, const bm_http_request *req)
{
    static const struct { const char *path; bm_arrange_query_type type; } routes[] = {
        { "/api/arrange", BM_ARRANGE_LAYOUT },
        { "/api/arrange/peaks", BM_ARRANGE_PEAKS },
        { "/api/arrange/auto", BM_ARRANGE_AUTO },
    };
    unsigned i = 0;
    while (i < BM_ARRAY_LEN(routes) && !bm_http_eq(req->path, routes[i].path)) i++;
    if (i == BM_ARRAY_LEN(routes)) return false;
    if (!s->arrange) {
        bm_conn_respond_error(c, 503);
        return true;
    }
    bm_arrange_query *q = calloc(1, sizeof *q);
    if (!q) {
        bm_conn_respond_error(c, 500);
        return true;
    }
    q->type = routes[i].type;
    if (q->type != BM_ARRANGE_LAYOUT && !read_query(req->query, q)) {
        bm_conn_respond_error(c, 400);
    } else {
        q->tag = ++s->arrange->next_tag;
        if (bm_arrange_submit(s->arrange->a, q)) {
            c->tag = q->tag;
            c->mode = BM_CONN_WAIT;
        } else {
            bm_conn_respond_error(c, 503);
        }
    }
    free(q);
    return true;
}

void bm_server_arrange_cancel(bm_server *s, const bm_conn *c)
{
    if (s->arrange) bm_arrange_cancel(s->arrange->a, c->tag);
}

/* ------------------------------------------------------------------------
 * Every round of the server thread
 * --------------------------------------------------------------------- */

void bm_server_arrange_tick(bm_server *s)
{
    struct bm_arrange_hook *h = s->arrange;
    if (!h) return;
    if (h->changed) {
        bm_arrange_state st;
        bm_transport_info t;
        h->changed = false;
        memset(&st, 0, sizeof st);
        bm_app_get_model(s->app, s->model);
        bm_app_get_transport(s->app, &t);
        bm_strlcpy(st.session_dir, s->model->session_dir, sizeof st.session_dir);
        st.sample_rate = s->model->settings.sample_rate;
        st.recording_take = t.recording_take;
        st.playing = t.state == BM_TRANSPORT_PLAYING;
        bm_arrange_update(h->a, &st);
    }

    const uint32_t rev = bm_arrange_revision(h->a);
    if (rev != h->rev && s->now_ns - h->rev_ns >= REV_MS * MS) {
        h->rev = rev;
        h->rev_ns = s->now_ns;
        bm_json_out_clear(s->json);
        bm_json_begin_object(s->json);
        bm_json_key(s->json, "op");
        bm_json_put_str(s->json, "arrange");
        bm_json_key(s->json, "rev");
        bm_json_put_uint(s->json, rev);
        bm_json_end_object(s->json);
        bm_server_broadcast(s, (bm_topic){ BM_TOPIC_ARRANGE, 0, 0, 0, 0 }, NULL);
    }

    bm_arrange_reply r;
    while (bm_arrange_collect(h->a, &r)) {
        for (uint32_t i = 0; i < s->n_conns; i++) {
            bm_conn *c = s->conns[i];
            if (c->dead || c->mode != BM_CONN_WAIT || c->tag != r.tag) continue;
            if (r.status == 200 && r.body) bm_conn_respond_bytes(c, 200, r.content_type, r.body, r.len);
            else bm_conn_respond_error(c, r.status == 200 ? 500 : r.status);
        }
        free(r.body);
    }
}
