/*
 * session_list.c - which sessions and takes there are (see bm_session.h).
 */
#include "breadmix/bm_session.h"

#include "breadmix/bm_json.h"
#include "breadmix/bm_platform.h"
#include "breadmix/bm_rf64.h"
#include "breadmix/bm_util.h"
#include "model_json.h"
#include "session_private.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* A growing array of entries of one size. */
typedef struct list {
    const char *dir;       /* the directory being listed */
    char       *items;
    size_t      size, n, cap;
    bool        nomem;
} list;

static void *list_add(list *l)
{
    if (l->n == l->cap) {
        size_t cap = l->cap ? l->cap * 2 : 16;
        char *items = realloc(l->items, cap * l->size);
        if (!items) {
            l->nomem = true;
            return NULL;
        }
        l->items = items;
        l->cap = cap;
    }
    void *e = l->items + l->n++ * l->size;
    memset(e, 0, l->size);
    return e;
}

/* Copies what fits, frees the list and returns the count or an error. */
static int list_finish(list *l, int rc, void *out, int max)
{
    if (rc == BM_OK && l->nomem) rc = BM_ERR_NOMEM;
    if (rc == BM_OK && out && max > 0 && l->n)
        memcpy(out, l->items, (l->n < (size_t)max ? l->n : (size_t)max) * l->size);
    if (rc == BM_OK) rc = (int)l->n;
    free(l->items);
    /* A directory that is not there yet has nothing in it. */
    return rc == BM_ERR_NOT_FOUND ? 0 : rc;
}

/* NULL when the file is missing, too large or not a JSON object. */
static bm_json *read_json(const char *dir, const char *name)
{
    char path[BM_PATH_LEN];
    char *text = NULL;
    size_t len;
    if (!bm_path_join(path, sizeof path, dir, name) ||
        bm_fs_read_all(path, &text, &len, BM_SESSION_MAX_BYTES) != BM_OK)
        return NULL;
    bm_json *v = bm_json_parse(text, len, NULL, 0);
    free(text);
    if (bm_json_typeof(v) == BM_JSON_OBJECT) return v;
    bm_json_free(v);
    return NULL;
}

/* ------------------------------------------------------------------------
 * Sessions
 * --------------------------------------------------------------------- */

static bool add_session(void *user, const char *name, bool is_dir)
{
    list *l = user;
    char dir[BM_PATH_LEN], file[BM_PATH_LEN];
    bm_fs_info info;
    if (!is_dir || !bm_path_join(dir, sizeof dir, l->dir, name) ||
        !bm_path_join(file, sizeof file, dir, BM_SESSION_FILE) ||
        bm_fs_stat(file, &info) != BM_OK || info.is_dir)
        return true;

    bm_session_entry *e = list_add(l);
    if (!e) return false;
    bm_strlcpy(e->dir, dir, sizeof e->dir);
    e->mtime_ms = info.mtime_ms;
    /* A damaged session is listed too, under its directory's name: opening
     * it gives the error. */
    bm_json *v = read_json(dir, BM_SESSION_FILE);
    const char *shown = bm_json_str(bm_json_get(v, "name"), "");
    if (*shown) bm_utf8_copy(e->name, shown, sizeof e->name);
    else bm_session_base_name(dir, e->name);
    bm_json_free(v);
    return true;
}

static int newest_first(const void *pa, const void *pb)
{
    const bm_session_entry *a = pa, *b = pb;
    if (a->mtime_ms != b->mtime_ms) return a->mtime_ms > b->mtime_ms ? -1 : 1;
    return strcmp(a->dir, b->dir);
}

int bm_session_list(const char *root, bm_session_entry *out, int max)
{
    if (!root || !*root) return BM_ERR_INVALID;
    list l = { root, NULL, sizeof(bm_session_entry), 0, 0, false };
    int rc = bm_fs_list(root, add_session, &l);
    if (rc == BM_OK && l.n) qsort(l.items, l.n, l.size, newest_first);
    return list_finish(&l, rc, out, max);
}

/* ------------------------------------------------------------------------
 * Takes
 * --------------------------------------------------------------------- */

static bool has_file(const char *dir, const char *name)
{
    char path[BM_PATH_LEN];
    return bm_path_join(path, sizeof path, dir, name) && bm_fs_stat(path, NULL) == BM_OK;
}

uint32_t bm_session_take_number(const char *name)
{
    uint32_t number = 0;
    for (const char *p = name; *p; p++) {
        if (*p < '0' || *p > '9' || number > 100000000u) return 0;
        number = number * 10 + (uint32_t)(*p - '0');
    }
    /* Only the spelling bm_app uses ("0004", not "4"). */
    char canonical[16];
    snprintf(canonical, sizeof canonical, "%04u", (unsigned)number);
    return strcmp(name, canonical) == 0 ? number : 0;
}

/* Names are labels, not path components. Keep them to one line. */
static bool take_name_valid(const char *name)
{
    if (!name || strlen(name) >= BM_NAME_LEN) return false;
    bool nonblank = false;
    for (const unsigned char *p = (const unsigned char *)name; *p; p++) {
        if (*p < ' ' || *p == 0x7f) return false;
        if (*p != ' ') nonblank = true;
    }
    return nonblank;
}

int bm_session_take_rename(const char *take_dir, const char *name)
{
    char path[BM_PATH_LEN];
    bm_fs_info info;
    if (!take_dir || !*take_dir || !take_name_valid(name)) return BM_ERR_INVALID;
    int rc = bm_fs_lstat(take_dir, &info);
    if (rc != BM_OK) return rc;
    if (!info.is_dir) return BM_ERR_NOT_FOUND;
    if (!bm_path_join(path, sizeof path, take_dir, "RECORDING")) return BM_ERR_INVALID;
    rc = bm_fs_lstat(path, NULL);
    if (rc != BM_ERR_NOT_FOUND) return rc == BM_OK ? BM_ERR_STATE : rc;
    if (!bm_path_join(path, sizeof path, take_dir, BM_TAKE_NAME_FILE)) return BM_ERR_INVALID;

    bm_json_out *o = bm_json_out_create();
    if (!o) return BM_ERR_NOMEM;
    bm_json_begin_object(o);
    bm_json_key(o, "name");
    bm_json_put_str(o, name);
    bm_json_end_object(o);
    size_t len = 0;
    const char *text = bm_json_out_text(o, &len);
    rc = text ? bm_fs_write_atomic(path, text, len) : BM_ERR_NOMEM;
    bm_json_out_destroy(o);
    return rc;
}

static bool add_take(void *user, const char *name, bool is_dir)
{
    list *l = user;
    const uint32_t number = is_dir ? bm_session_take_number(name) : 0;
    char dir[BM_PATH_LEN];
    if (number == 0 || !bm_path_join(dir, sizeof dir, l->dir, name)) return true;

    bm_take_entry *e = list_add(l);
    if (!e) return false;
    e->number = number;
    bm_strlcpy(e->dir, dir, sizeof e->dir);
    e->recording = has_file(dir, "RECORDING");
    e->recovered = has_file(dir, "RECOVERED");
    bm_json *named = read_json(dir, BM_TAKE_NAME_FILE);
    const char *shown = bm_json_str(bm_json_get(named, "name"), NULL);
    if (take_name_valid(shown)) bm_strlcpy(e->name, shown, sizeof e->name);
    bm_json_free(named);

    /* A damaged take.json leaves zeros; the take is listed all the same. */
    bm_json *v = read_json(dir, "take.json");
    int64_t i;
    if (bm_json_int(bm_json_get(v, "start_ms"), INT64_MIN, INT64_MAX, &i)) e->start_unix_ms = i;
    if (bm_json_int(bm_json_get(v, "sample_rate"), 0, UINT32_MAX, &i)) e->sample_rate = (uint32_t)i;
    const bm_json *tracks = bm_json_get(v, "tracks");
    if (bm_json_typeof(tracks) == BM_JSON_ARRAY) e->n_tracks = (uint32_t)bm_json_len(tracks);

    /* The length is in the track files, which all have the same. */
    const char *file = bm_json_str(bm_json_get(bm_json_at(tracks, 0), "file"), "");
    char path[BM_PATH_LEN];
    if (*file && !strchr(file, '/') && bm_path_join(path, sizeof path, dir, file)) {
        bm_rf64_reader *r = NULL;
        uint64_t frames = 0;
        if (bm_rf64_open(&r, path, NULL, NULL, &frames) == BM_OK) {
            e->length = frames;
            bm_rf64_reader_close(r);
        }
    }
    bm_json_free(v);
    return true;
}

static int by_number(const void *pa, const void *pb)
{
    const bm_take_entry *a = pa, *b = pb;
    return a->number < b->number ? -1 : a->number > b->number;
}

int bm_session_list_takes(const char *session_dir, bm_take_entry *out, int max)
{
    char takes[BM_PATH_LEN];
    if (!session_dir || !*session_dir) return BM_ERR_INVALID;
    if (!bm_path_join(takes, sizeof takes, session_dir, "takes")) return BM_ERR_INVALID;
    list l = { takes, NULL, sizeof(bm_take_entry), 0, 0, false };
    int rc = bm_fs_list(takes, add_take, &l);
    if (rc == BM_OK && l.n) qsort(l.items, l.n, l.size, by_number);
    return list_finish(&l, rc, out, max);
}

bool bm_session_take_uuid(const char *take_dir, char out[33])
{
    bm_json *v = read_json(take_dir, "take.json");
    const char *id = bm_json_str(bm_json_get(v, "uuid"), "");
    const bool ok = strlen(id) == 32 && strspn(id, "0123456789abcdefABCDEF") == 32;
    if (ok) memcpy(out, id, 33);
    else out[0] = '\0';
    bm_json_free(v);
    return ok;
}

int bm_session_take_tracks(const char *take_dir, uint32_t *ids, int max)
{
    bm_json *v = read_json(take_dir, "take.json");
    const bm_json *tracks = bm_json_get(v, "tracks");
    int n = 0;
    int64_t id;
    if (bm_json_typeof(tracks) != BM_JSON_ARRAY) {
        bm_json_free(v);
        return BM_ERR_FORMAT;
    }
    for (size_t i = 0; i < bm_json_len(tracks); i++) {
        if (!bm_json_int(bm_json_get(bm_json_at(tracks, i), "id"), 1, UINT32_MAX, &id)) continue;
        if (n < max) ids[n] = (uint32_t)id;
        n++;
    }
    bm_json_free(v);
    return n;
}
