/*
 * take_edits.c - the list of cuts in a take (see bm_edits.h).
 */
#include "breadmix/bm_edits.h"

#include "breadmix/bm_json.h"
#include "breadmix/bm_platform.h"
#include "breadmix/bm_util.h"

#include <stdlib.h>
#include <string.h>

#define EDITS_FORMAT    1
#define EDITS_MAX_BYTES (8u << 20)      /* BM_EDITS_MAX cuts of 64 tracks fit */

void bm_edits_init(bm_edits *e)
{
    memset(e, 0, sizeof *e);
}

void bm_edits_free(bm_edits *e)
{
    free(e->cut);
    memset(e, 0, sizeof *e);
}

bool bm_edits_copy(bm_edits *dst, const bm_edits *src)
{
    memset(dst, 0, sizeof *dst);
    if (src->n == 0) return true;
    dst->cut = malloc(src->n * sizeof *dst->cut);
    if (!dst->cut) return false;
    memcpy(dst->cut, src->cut, src->n * sizeof *dst->cut);
    dst->n = src->n;
    dst->applied = src->applied;
    return true;
}

static bool cut_equal(const bm_cut *a, const bm_cut *b)
{
    return a->span.from == b->span.from && a->span.to == b->span.to &&
           a->n_tracks == b->n_tracks &&
           memcmp(a->track, b->track, a->n_tracks * sizeof a->track[0]) == 0;
}

bool bm_edits_equal(const bm_edits *a, const bm_edits *b)
{
    if (a->n != b->n || a->applied != b->applied) return false;
    for (uint32_t i = 0; i < a->n; i++)
        if (!cut_equal(&a->cut[i], &b->cut[i])) return false;
    return true;
}

/* ------------------------------------------------------------------------
 * The file
 * --------------------------------------------------------------------- */

static bool parse_cut(const bm_json *v, bm_cut *c)
{
    int64_t from, to, id;
    memset(c, 0, sizeof *c);
    if (!bm_json_int(bm_json_get(v, "from"), 0, INT64_MAX, &from) ||
        !bm_json_int(bm_json_get(v, "to"), 0, INT64_MAX, &to) || to <= from)
        return false;
    c->span = (bm_span){ (bm_frames_t)from, (bm_frames_t)to };
    const bm_json *tracks = bm_json_get(v, "tracks");
    const size_t n = bm_json_typeof(tracks) == BM_JSON_ARRAY ? bm_json_len(tracks) : 0;
    if (n == 0 || n > BM_MAX_TRACKS) return false;
    for (size_t i = 0; i < n; i++) {
        if (!bm_json_int(bm_json_at(tracks, i), 1, UINT32_MAX, &id)) return false;
        c->track[c->n_tracks++] = (uint32_t)id;
    }
    return true;
}

static int parse(const bm_json *v, bm_edits *out)
{
    int64_t format, applied;
    const bm_json *cuts = bm_json_get(v, "cuts");
    if (!bm_json_int(bm_json_get(v, "format"), 1, EDITS_FORMAT, &format) ||
        bm_json_typeof(cuts) != BM_JSON_ARRAY || bm_json_len(cuts) > BM_EDITS_MAX)
        return BM_ERR_FORMAT;
    const uint32_t n = (uint32_t)bm_json_len(cuts);
    if (!bm_json_int(bm_json_get(v, "applied"), 0, n, &applied)) return BM_ERR_FORMAT;
    if (n == 0) return BM_OK;
    out->cut = malloc(n * sizeof *out->cut);
    if (!out->cut) return BM_ERR_NOMEM;
    for (uint32_t i = 0; i < n; i++)
        if (!parse_cut(bm_json_at(cuts, i), &out->cut[i])) return BM_ERR_FORMAT;
    out->n = n;
    out->applied = (uint32_t)applied;
    return BM_OK;
}

int bm_edits_load(const char *take_dir, bm_edits *out)
{
    char path[BM_PATH_LEN];
    char *text = NULL;
    size_t len = 0;
    memset(out, 0, sizeof *out);
    if (!bm_path_join(path, sizeof path, take_dir, BM_EDITS_FILE)) return BM_ERR_INVALID;
    int rc = bm_fs_read_all(path, &text, &len, EDITS_MAX_BYTES);
    if (rc == BM_ERR_NOT_FOUND) return BM_OK;
    if (rc != BM_OK) return rc;
    bm_json *v = bm_json_parse(text, len, NULL, 0);
    free(text);
    rc = parse(v, out);
    bm_json_free(v);
    if (rc != BM_OK) bm_edits_free(out);
    return rc;
}

int bm_edits_save(const char *take_dir, const bm_edits *e)
{
    char path[BM_PATH_LEN];
    if (!bm_path_join(path, sizeof path, take_dir, BM_EDITS_FILE)) return BM_ERR_INVALID;
    bm_json_out *o = bm_json_out_create();
    if (!o) return BM_ERR_NOMEM;
    bm_json_out_indent(o, 2);
    bm_json_begin_object(o);
    bm_json_key(o, "format");
    bm_json_put_int(o, EDITS_FORMAT);
    bm_json_key(o, "applied");
    bm_json_put_uint(o, e->applied);
    bm_json_key(o, "cuts");
    bm_json_begin_array(o);
    for (uint32_t i = 0; i < e->n; i++) {
        const bm_cut *c = &e->cut[i];
        bm_json_begin_object(o);
        bm_json_key(o, "from");
        bm_json_put_uint(o, c->span.from);
        bm_json_key(o, "to");
        bm_json_put_uint(o, c->span.to);
        bm_json_key(o, "tracks");
        bm_json_begin_array(o);
        for (uint32_t k = 0; k < c->n_tracks; k++) bm_json_put_uint(o, c->track[k]);
        bm_json_end_array(o);
        bm_json_end_object(o);
    }
    bm_json_end_array(o);
    bm_json_end_object(o);
    size_t len = 0;
    const char *text = bm_json_out_text(o, &len);
    int rc = text ? bm_fs_write_atomic(path, text, len) : BM_ERR_NOMEM;
    bm_json_out_destroy(o);
    return rc;
}

/* ------------------------------------------------------------------------
 * Editing
 * --------------------------------------------------------------------- */

static bool has_track(const bm_cut *c, uint32_t id)
{
    for (uint32_t i = 0; i < c->n_tracks; i++)
        if (c->track[i] == id) return true;
    return false;
}

static int by_start(const void *pa, const void *pb)
{
    const bm_span *a = pa, *b = pb;
    return a->from < b->from ? -1 : a->from > b->from;
}

int bm_edits_spans(const bm_edits *e, uint32_t track_id, bm_span **out)
{
    uint32_t n = 0, kept = 0;
    *out = NULL;
    for (uint32_t i = 0; i < e->applied; i++)
        if (has_track(&e->cut[i], track_id)) n++;
    if (n == 0) return 0;
    bm_span *s = malloc(n * sizeof *s);
    if (!s) return BM_ERR_NOMEM;
    n = 0;
    for (uint32_t i = 0; i < e->applied; i++)
        if (has_track(&e->cut[i], track_id)) s[n++] = e->cut[i].span;
    qsort(s, n, sizeof *s, by_start);
    for (uint32_t i = 1; i < n; i++) {
        if (s[i].from > s[kept].to) s[++kept] = s[i];
        else if (s[i].to > s[kept].to) s[kept].to = s[i].to;
    }
    *out = s;
    return (int)(kept + 1);
}

int bm_edits_cut(bm_edits *e, bm_span span, const uint32_t *tracks, uint32_t n, bool *changed)
{
    *changed = false;
    if (span.to <= span.from || n == 0 || n > BM_MAX_TRACKS) return BM_ERR_INVALID;

    /* Is there anything left to cut? */
    bool news = false;
    for (uint32_t i = 0; i < n && !news; i++) {
        bm_span *s;
        const int k = bm_edits_spans(e, tracks[i], &s);
        if (k < 0) return k;
        news = true;
        for (int j = 0; j < k; j++)
            if (s[j].from <= span.from && s[j].to >= span.to) news = false;
        free(s);
    }
    if (!news) return BM_OK;
    if (e->applied >= BM_EDITS_MAX) return BM_ERR_FULL;

    bm_cut *more = realloc(e->cut, (e->applied + 1u) * sizeof *more);
    if (!more) return BM_ERR_NOMEM;
    e->cut = more;
    bm_cut *c = &e->cut[e->applied];
    memset(c, 0, sizeof *c);
    c->span = span;
    for (uint32_t i = 0; i < n; i++)
        if (!has_track(c, tracks[i])) c->track[c->n_tracks++] = tracks[i];
    e->n = ++e->applied;            /* what was undone is gone */
    *changed = true;
    return BM_OK;
}

bool bm_edits_undo(bm_edits *e)
{
    if (e->applied == 0) return false;
    e->applied--;
    return true;
}

bool bm_edits_redo(bm_edits *e)
{
    if (e->applied == e->n) return false;
    e->applied++;
    return true;
}
