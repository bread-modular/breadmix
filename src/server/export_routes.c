/*
 * export_routes.c - the export's side of the server (docs/PROTOCOL.md,
 * section 10): the commands export.start / .cancel / .delete (called by
 * commands.c), the routes /api/exports and /api/exports/<id>/<file>, and
 * the `exports` message.
 *
 * The work is done by bm_export on its own thread.  What the server thread
 * does here is small: check a request against the session's takes, copy
 * the mix (model, take mix, muted lanes) for it, and answer a download by
 * opening one file whose name the export made.
 */
#include "server_private.h"

#include "breadmix/bm_export.h"
#include "breadmix/bm_session.h"
#include "breadmix/bm_util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MS 1000000ull
#define REV_MS 250u    /* `exports` at most this often */

struct bm_export_hook {
    bm_export          *x;
    uint32_t            rev;        /* the last the pages heard of */
    uint64_t            rev_ns;
    bm_export_snapshot *snap;       /* scratch for export.start */
    bm_export_request  *rq;         /* the same */
    bm_export_info     *list;       /* BM_EXPORT_MAX_JOBS, for a message */
    char                session[BM_PATH_LEN];   /* whose list the pages have */
};

bool bm_server_export_create(bm_server *s, const char *mp3_lib, const bm_export_source *source)
{
    struct bm_export_hook *h = calloc(1, sizeof *h);
    s->export = h;
    if (!h) return false;
    bm_export_config cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.mp3_lib = mp3_lib;
    cfg.source = source;
    h->snap = malloc(sizeof *h->snap);
    h->rq = malloc(sizeof *h->rq);
    h->list = calloc(BM_EXPORT_MAX_JOBS, sizeof *h->list);
    h->x = h->snap && h->rq && h->list ? bm_export_create(&cfg) : NULL;
    if (!h->x) {
        bm_server_export_destroy(s);
        return false;
    }
    h->rev = bm_export_revision(h->x);
    return true;
}

void bm_server_export_destroy(bm_server *s)
{
    struct bm_export_hook *h = s->export;
    if (!h) return;
    bm_export_destroy(h->x);
    free(h->snap);
    free(h->rq);
    free(h->list);
    free(h);
    s->export = NULL;
}

bm_export *bm_server_exporter(bm_server *s)
{
    return s && s->export ? s->export->x : NULL;
}

/* ------------------------------------------------------------------------
 * export.start
 * --------------------------------------------------------------------- */

int bm_server_export_start(bm_server *s, const bm_export_start *in, uint32_t *id, char *why,
                           size_t why_len)
{
    struct bm_export_hook *h = s->export;
    if (!h) return snprintf(why, why_len, "exports are not available (out of memory)"), BM_ERR_NOMEM;
    bm_app_get_model(s->app, s->model);
    const char *dir = s->model->session_dir;
    if (!dir[0]) return snprintf(why, why_len, "no session is open"), BM_ERR_STATE;

    /* the take */
    bm_transport_info t;
    bm_app_get_transport(s->app, &t);
    int n = bm_session_list_takes(dir, NULL, 0);
    bm_take_entry *takes = n > 0 ? calloc((size_t)n, sizeof *takes) : NULL;
    int got = takes ? bm_session_list_takes(dir, takes, n) : 0;
    if (got > n) got = n;
    const bm_take_entry *take = NULL;
    for (int i = 0; i < got && !take; i++)
        if (takes[i].number == in->take) take = &takes[i];
    int rc = BM_OK;
    if (!take) {
        rc = BM_ERR_NOT_FOUND;
        snprintf(why, why_len, "there is no take %u", (unsigned)in->take);
    } else if (take->recording || t.recording_take == in->take) {
        rc = BM_ERR_STATE;
        snprintf(why, why_len, "take %u is being recorded or not finished", (unsigned)in->take);
    } else if (take->length == 0 || take->sample_rate == 0) {
        rc = BM_ERR_FORMAT;
        snprintf(why, why_len, "the length of take %u cannot be read", (unsigned)in->take);
    }

    bm_export_request *rq = h->rq;
    if (rc == BM_OK) {
        memset(rq, 0, sizeof *rq);
        bm_strlcpy(rq->session_dir, dir, sizeof rq->session_dir);
        rq->take = in->take;
        rq->sample_rate = take->sample_rate;
        rq->what = in->what;
        rq->with_master = in->with_master;
        rq->track_id = in->track_id;
        rq->from = in->has_from ? in->from : 0;
        rq->to = in->has_to ? in->to : take->length;
        rq->format = in->format;
        rq->bits = in->bits;
        rq->kbps = in->kbps;
        if (rq->to > take->length || rq->from >= rq->to) {
            rc = BM_ERR_INVALID;
            snprintf(why, why_len, "the range must lie within the take's %llu frames and not be empty",
                     (unsigned long long)take->length);
        }
    }
    if (rc == BM_OK) {
        uint32_t ids[BM_MAX_TRACKS];
        int nt = bm_session_take_tracks(take->dir, ids, BM_MAX_TRACKS);
        if (nt < 0) {
            rc = nt;
            snprintf(why, why_len, "take.json of take %u cannot be read", (unsigned)in->take);
        } else {
            /* Playback plays the take's files of tracks that are in the
             * mixer; a track removed since has no stem. */
            if (nt > BM_MAX_TRACKS) nt = BM_MAX_TRACKS;
            rq->n_tracks = 0;
            for (int i = 0; i < nt; i++)
                for (uint32_t m = 0; m < s->model->n_tracks; m++)
                    if (s->model->tracks[m].id == ids[i]) {
                        rq->track_ids[rq->n_tracks] = ids[i];
                        bm_strlcpy(rq->track_names[rq->n_tracks], s->model->tracks[m].name, BM_NAME_LEN);
                        rq->n_tracks++;
                        break;
                    }
        }
    }
    free(takes);
    if (rc != BM_OK) return rc;

    /* the mix as playback would hear it now */
    bm_export_snapshot *snap = h->snap;
    snap->model = *s->model;
    bm_app_get_take_mix(s->app, &snap->take_mix);
    int muted = bm_app_get_muted_lanes(s->app, snap->muted, (int)BM_LANES_MAX);
    snap->n_muted = muted > 0 ? (uint32_t)(muted < (int)BM_LANES_MAX ? muted : (int)BM_LANES_MAX) : 0;
    snap->automation = t.automation_replay;

    rc = bm_export_submit(h->x, rq, snap, id);
    switch (rc) {
    case BM_OK: break;
    case BM_ERR_NOT_FOUND:
        snprintf(why, why_len, "take %u has no track %u in the mixer", (unsigned)in->take,
                 (unsigned)in->track_id);
        break;
    case BM_ERR_UNSUPPORTED: {
        bm_export_caps caps;
        bm_export_get_caps(h->x, &caps);
        snprintf(why, why_len, "%s", !caps.renderer ? "this build cannot render takes (no src/render/)"
                                                    : "MP3 needs LAME (libmp3lame), which is not installed");
        break;
    }
    case BM_ERR_FULL:
        snprintf(why, why_len, "%u exports are waiting already", BM_EXPORT_MAX_QUEUED);
        break;
    case BM_ERR_INVALID:
        snprintf(why, why_len, "%s", in->what == BM_EXPORT_STEMS ? "the take has no track that is in the mixer"
                                                                 : "invalid export");
        break;
    default: break;
    }
    return rc;
}

/* ------------------------------------------------------------------------
 * The list: `exports` and /api/exports
 * --------------------------------------------------------------------- */

static void put_formats(bm_server *s, bm_json_out *o)
{
    bm_export_caps caps;
    bm_export_get_caps(s->export->x, &caps);
    bm_json_key(o, "renderer");
    bm_json_put_bool(o, caps.renderer);
    bm_json_key(o, "formats");
    bm_json_begin_object(o);
    bm_json_key(o, "wav");
    bm_json_begin_object(o);
    bm_json_key(o, "available");
    bm_json_put_bool(o, true);
    bm_json_key(o, "bits");
    bm_json_begin_array(o);
    bm_json_put_uint(o, 16);
    bm_json_put_uint(o, 24);
    bm_json_end_array(o);
    bm_json_end_object(o);
    bm_json_key(o, "mp3");
    bm_json_begin_object(o);
    bm_json_key(o, "available");
    bm_json_put_bool(o, caps.mp3);
    bm_json_key(o, "kbps");
    bm_json_begin_array(o);
    static const unsigned kbps[] = { 128, 160, 192, 256, 320 };
    for (size_t i = 0; i < BM_ARRAY_LEN(kbps); i++) bm_json_put_uint(o, kbps[i]);
    bm_json_end_array(o);
    bm_json_key(o, "encoder");
    if (caps.mp3) {
        char v[48];
        snprintf(v, sizeof v, "LAME %s", caps.mp3_version);
        bm_json_put_str(o, v);
    } else {
        bm_json_put_null(o);
    }
    bm_json_end_object(o);
    bm_json_end_object(o);
}

static void put_export(bm_json_out *o, const bm_export_info *x)
{
    const bm_export_request *rq = &x->rq;
    bm_json_begin_object(o);
    bm_json_key(o, "id");
    bm_json_put_uint(o, x->id);
    bm_json_key(o, "state");
    bm_json_put_str(o, bm_export_state_name(x->state));
    bm_json_key(o, "progress");
    bm_json_put_num(o, (double)(int)(x->progress * 1000.0) / 1000.0);
    bm_json_key(o, "take");
    bm_json_put_uint(o, rq->take);
    bm_json_key(o, "what");
    bm_json_put_str(o, bm_export_what_name(rq->what));
    if (rq->what == BM_EXPORT_TRACK) {
        bm_json_key(o, "track");
        bm_json_put_uint(o, rq->track_id);
    }
    if (rq->what == BM_EXPORT_STEMS) {
        bm_json_key(o, "master");
        bm_json_put_bool(o, rq->with_master);
    }
    bm_json_key(o, "from");
    bm_json_put_uint(o, rq->from);
    bm_json_key(o, "to");
    bm_json_put_uint(o, rq->to);
    bm_json_key(o, "format");
    bm_json_put_str(o, bm_export_format_name(rq->format));
    if (rq->format == BM_EXPORT_WAV) {
        bm_json_key(o, "bits");
        bm_json_put_uint(o, rq->bits);
    } else {
        bm_json_key(o, "kbps");
        bm_json_put_uint(o, rq->kbps);
    }
    bm_json_key(o, "take_sample_rate");
    bm_json_put_uint(o, rq->sample_rate);
    bm_json_key(o, "created_ms");
    bm_json_put_int(o, x->created_ms);
    if (x->state == BM_EXPORT_FAILED) {
        bm_json_key(o, "code");
        bm_json_put_str(o, bm_err_code(x->err));
        bm_json_key(o, "error");
        bm_json_put_str(o, x->error);
    }
    bm_json_key(o, "files");
    bm_json_begin_array(o);
    for (uint32_t i = 0; i < x->n_files; i++) {
        const bm_export_file_info *f = &x->files[i];
        bm_json_begin_object(o);
        bm_json_key(o, "name");
        bm_json_put_str(o, f->name);
        bm_json_key(o, "kind");
        bm_json_put_str(o, f->kind ? "track" : "master");
        if (f->kind) {
            bm_json_key(o, "track");
            bm_json_put_uint(o, f->track_id);
        }
        if (x->state == BM_EXPORT_DONE) {
            char url[160];
            snprintf(url, sizeof url, "/api/exports/%u/%s", (unsigned)x->id, f->name);
            bm_json_key(o, "url");
            bm_json_put_str(o, url);
            bm_json_key(o, "bytes");
            bm_json_put_uint(o, f->bytes);
        }
        if (x->state == BM_EXPORT_DONE || x->state == BM_EXPORT_RUNNING) {
            bm_json_key(o, "peak");
            bm_json_put_float(o, f->peak);
            bm_json_key(o, "clipped");
            bm_json_put_uint(o, f->clipped);
        }
        bm_json_end_object(o);
    }
    bm_json_end_array(o);
    bm_json_end_object(o);
}

/* The `exports` message of the open session, in s->json. */
static void msg_exports(bm_server *s, uint32_t rev)
{
    struct bm_export_hook *h = s->export;
    bm_json_out *o = s->json;
    bm_app_get_model(s->app, s->model);
    int n = s->model->session_dir[0]
                ? bm_export_list(h->x, s->model->session_dir, h->list, (int)BM_EXPORT_MAX_JOBS)
                : 0;
    if (n > (int)BM_EXPORT_MAX_JOBS) n = (int)BM_EXPORT_MAX_JOBS;
    bm_json_out_clear(o);
    bm_json_begin_object(o);
    bm_json_key(o, "op");
    bm_json_put_str(o, "exports");
    bm_json_key(o, "rev");
    bm_json_put_uint(o, rev);
    put_formats(s, o);
    bm_json_key(o, "exports");
    bm_json_begin_array(o);
    for (int i = 0; i < n; i++) put_export(o, &h->list[i]);
    bm_json_end_array(o);
    bm_json_end_object(o);
}

void bm_server_export_tick(bm_server *s)
{
    struct bm_export_hook *h = s->export;
    if (!h) return;
    const uint32_t rev = bm_export_revision(h->x);
    if (rev == h->rev || s->now_ns - h->rev_ns < REV_MS * MS) return;
    h->rev = rev;
    h->rev_ns = s->now_ns;
    msg_exports(s, rev);
    bm_server_broadcast(s, (bm_topic){ BM_TOPIC_EXPORTS, 0, 0, 0, 0 }, NULL);
}

void bm_server_export_changed(bm_server *s)
{
    struct bm_export_hook *h = s->export;
    if (!h) return;
    bm_transport_info t;
    bm_app_get_transport(s->app, &t);
    bm_export_set_recording(h->x, t.recording_take != 0);
    /* another session has another list: the pages hear of it at the next
     * tick */
    bm_app_get_model(s->app, s->model);
    if (strcmp(h->session, s->model->session_dir) != 0) {
        bm_strlcpy(h->session, s->model->session_dir, sizeof h->session);
        h->rev = 0;
    }
}

/* ------------------------------------------------------------------------
 * HTTP
 * --------------------------------------------------------------------- */

static bool starts_with(bm_http_str s, const char *text)
{
    size_t n = strlen(text);
    return s.len >= n && memcmp(s.s, text, n) == 0;
}

/* A file name the export could have made: [A-Za-z0-9._-], no leading dot. */
static bool file_name_ok(const char *s, size_t len)
{
    if (len == 0 || len >= BM_EXPORT_NAME_LEN || s[0] == '.') return false;
    for (size_t i = 0; i < len; i++) {
        const char c = s[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
              c == '.' || c == '_' || c == '-'))
            return false;
    }
    return true;
}

bool bm_server_export_route(bm_server *s, bm_conn *c, const bm_http_request *req)
{
    struct bm_export_hook *h = s->export;
    const bm_http_str p = req->path;
    if (bm_http_eq(p, "/api/exports")) {
        if (!h) {
            bm_conn_respond_error(c, 503);
            return true;
        }
        msg_exports(s, bm_export_revision(h->x));
        size_t len;
        const char *text = bm_json_out_text(s->json, &len);
        if (text) bm_conn_respond_bytes(c, 200, "application/json", text, len);
        else bm_conn_respond_error(c, 500);
        return true;
    }
    if (!starts_with(p, "/api/exports/")) return false;
    if (!h) {
        bm_conn_respond_error(c, 404);
        return true;
    }

    /* /api/exports/<id>/<name> */
    const char *q = p.s + strlen("/api/exports/"), *end = p.s + p.len;
    uint32_t id = 0;
    size_t digits = 0;
    while (q < end && *q >= '0' && *q <= '9' && digits < 10) {
        id = id * 10u + (uint32_t)(*q - '0');
        q++;
        digits++;
    }
    char name[BM_EXPORT_NAME_LEN], path[BM_PATH_LEN], extra[200];
    uint8_t format = 0;
    const bool ok = digits > 0 && digits < 10 && id > 0 && q < end && *q == '/' &&
                    file_name_ok(q + 1, (size_t)(end - q - 1));
    if (ok) snprintf(name, sizeof name, "%.*s", (int)(end - q - 1), q + 1);
    bm_app_get_model(s->app, s->model);
    if (!ok || !s->model->session_dir[0] ||
        bm_export_file_path(h->x, s->model->session_dir, id, name, path, sizeof path, &format) != BM_OK) {
        bm_conn_respond_error(c, 404);
        return true;
    }
    snprintf(extra, sizeof extra, "Content-Disposition: attachment; filename=\"%s\"\r\n", name);
    bm_conn_respond_file(c, path, format == BM_EXPORT_MP3 ? "audio/mpeg" : "audio/wav", extra);
    return true;
}
