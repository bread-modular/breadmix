/*
 * dirs.c - the folders of the daemon's disk, for the page's folder picker
 * (`dir.list`, docs/PROTOCOL.md 5.6).  Reads only; names only, no files.
 */
#include "server_private.h"

#include "../json/utf8.h"
#include "breadmix/bm_util.h"

#include <stdlib.h>
#include <string.h>

/* What is listed of one folder at most; `more` says there was more. */
#define DIRS_MAX 2000u

int bm_dirs_normalise(const char *path, char *out, size_t outlen)
{
    if (!path || path[0] != '/' || outlen < 2) return BM_ERR_INVALID;
    size_t n = 0;
    out[n] = '\0';
    for (const char *p = path; *p;) {
        while (*p == '/') p++;
        const size_t len = strcspn(p, "/");
        if (len == 0) break;
        if (len == 1 && p[0] == '.') {
            /* nothing */
        } else if (len == 2 && p[0] == '.' && p[1] == '.') {
            while (n > 0 && out[n - 1] != '/') n--;   /* the last segment */
            if (n > 0) n--;                           /* and its slash */
            out[n] = '\0';
        } else {
            if (n + 1 + len >= outlen) return BM_ERR_INVALID;
            out[n++] = '/';
            memcpy(out + n, p, len);
            n += len;
            out[n] = '\0';
        }
        p += len;
    }
    if (n == 0) bm_strlcpy(out, "/", outlen);
    return BM_OK;
}

typedef struct reader {
    bm_dirs *d;
    size_t   cap;
    bool     nomem;
} reader;

static bool add_dir(void *user, const char *name, bool is_dir)
{
    reader *r = user;
    bm_dirs *d = r->d;
    const size_t len = strlen(name);
    /* Hidden folders are left out, and names a page could not send back
     * as they are. */
    if (!is_dir || name[0] == '.' || len >= sizeof d->e[0].name || !bm_utf8_valid(name, len))
        return true;
    for (const char *p = name; *p; p++)
        if ((unsigned char)*p < 0x20) return true;
    if (d->n == DIRS_MAX) {
        d->more = true;
        return false;
    }
    if (d->n == r->cap) {
        const size_t cap = r->cap ? r->cap * 2 : 64;
        bm_dir_entry *e = realloc(d->e, cap * sizeof *e);
        if (!e) {
            r->nomem = true;
            return false;
        }
        d->e = e;
        r->cap = cap;
    }
    bm_dir_entry *e = &d->e[d->n++];
    memcpy(e->name, name, len + 1);
    e->session = false;
    return true;
}

static int lower(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }

/* By name, upper and lower case alike, as a file manager shows them. */
static int by_name(const void *pa, const void *pb)
{
    const char *a = ((const bm_dir_entry *)pa)->name, *b = ((const bm_dir_entry *)pb)->name;
    for (size_t i = 0;; i++) {
        const int x = lower((unsigned char)a[i]), y = lower((unsigned char)b[i]);
        if (x != y) return x - y;
        if (!x) break;
    }
    return strcmp(a, b);
}

int bm_dirs_read(const char *path, bm_dirs *d)
{
    memset(d, 0, sizeof *d);
    int rc = bm_dirs_normalise(path, d->path, sizeof d->path);
    bm_fs_info info;
    if (rc == BM_OK) rc = bm_fs_stat(d->path, &info);
    if (rc == BM_OK && !info.is_dir) rc = BM_ERR_INVALID;
    reader r = { d, 0, false };
    if (rc == BM_OK) rc = bm_fs_list(d->path, add_dir, &r);
    if (rc == BM_OK && r.nomem) rc = BM_ERR_NOMEM;
    if (rc != BM_OK) {
        bm_dirs_free(d);
        return rc;
    }
    if (d->n > 1) qsort(d->e, d->n, sizeof *d->e, by_name);    /* an empty folder has no array */
    /* Which of them are sessions: they can be opened as they are. */
    for (size_t i = 0; i < d->n; i++) {
        char dir[BM_PATH_LEN], file[BM_PATH_LEN];
        d->e[i].session = bm_path_join(dir, sizeof dir, d->path, d->e[i].name) &&
                          bm_path_join(file, sizeof file, dir, "session.json") &&
                          bm_fs_stat(file, &info) == BM_OK && info.is_file;
    }
    return BM_OK;
}

void bm_dirs_free(bm_dirs *d)
{
    free(d->e);
    d->e = NULL;
    d->n = 0;
}
