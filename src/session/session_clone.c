/* session_clone.c - make an independent session snapshot, optionally with takes. */
#include "breadmix/bm_session.h"
#include "breadmix/bm_platform.h"
#include "breadmix/bm_util.h"
#include "session_private.h"

#include <stdlib.h>
#include <string.h>

#define COPY_BYTES (256u * 1024u)

typedef struct made_take {
    char name[16];
    struct made_take *next;
} made_take;

typedef struct copy {
    const char *from, *to;
    void *buf;
    int rc;                      /* directory visitors stop on the first error */
    made_take *made;
} copy;

/* Copy the session format's data, not disposable caches, backups, or tmp files. */
static bool take_file(const char *name)
{
    if (!strcmp(name, "take.json") || !strcmp(name, "automation.bmal") ||
        !strcmp(name, "automation.mid") || !strcmp(name, "edits.json") ||
        !strcmp(name, "mix.json") || !strcmp(name, BM_TAKE_NAME_FILE) || !strcmp(name, "RECORDING") ||
        !strcmp(name, "RECOVERED")) return true;
    if (strncmp(name, "track-", 6) != 0) return false;
    const char *p = name + 6;
    while (*p >= '0' && *p <= '9') p++;
    return p != name + 6 && strcmp(p, ".wav") == 0;
}

static int unexpected_entry(const char *path, const char *type)
{
    bm_log(BM_LOG_ERROR, "%s: cloning takes expected a %s, not a link or other entry", path, type);
    return BM_ERR_FORMAT;
}

static int copy_file(const char *from, const char *to, void *buf)
{
    bm_fs_info info;
    int rc = bm_fs_lstat(from, &info);
    if (rc != BM_OK) return rc;
    if (!info.is_file) return unexpected_entry(from, "regular file");
    bm_file *in = NULL, *out = NULL;
    rc = bm_file_open(&in, from, BM_FILE_READ | BM_FILE_REGULAR);
    if (rc == BM_OK) rc = bm_file_open(&out, to, BM_FILE_WRITE | BM_FILE_CREATE | BM_FILE_EXCL);
    while (rc == BM_OK) {
        const int64_t n = bm_file_read(in, buf, COPY_BYTES);
        if (n <= 0) { rc = n < 0 ? (int)n : bm_file_sync(out); break; }
        rc = bm_file_write(out, buf, (size_t)n);
    }
    bm_file_close(out);
    bm_file_close(in);
    return rc;
}

static bool copy_take_file(void *user, const char *name, bool is_dir)
{
    copy *c = user;
    (void)is_dir;
    if (!take_file(name)) return true;
    char from[BM_PATH_LEN], to[BM_PATH_LEN];
    c->rc = bm_path_join(from, sizeof from, c->from, name) &&
            bm_path_join(to, sizeof to, c->to, name) ? copy_file(from, to, c->buf) : BM_ERR_INVALID;
    return c->rc == BM_OK;
}

static bool copy_take(void *user, const char *name, bool is_dir)
{
    copy *c = user;
    (void)is_dir;
    if (!bm_session_take_number(name)) return true;
    char from[BM_PATH_LEN], to[BM_PATH_LEN];
    if (!bm_path_join(from, sizeof from, c->from, name) || !bm_path_join(to, sizeof to, c->to, name)) {
        c->rc = BM_ERR_INVALID;
        return false;
    }
    bm_fs_info info;
    c->rc = bm_fs_lstat(from, &info);
    if (c->rc == BM_OK && !info.is_dir) c->rc = unexpected_entry(from, "directory");
    if (c->rc != BM_OK) return false;

    made_take *t = malloc(sizeof *t);
    if (!t) { c->rc = BM_ERR_NOMEM; return false; }
    c->rc = bm_fs_mkdir(to);
    if (c->rc != BM_OK) { free(t); return false; }
    bm_strlcpy(t->name, name, sizeof t->name);
    t->next = c->made;
    c->made = t;
    copy files = { from, to, c->buf, BM_OK, NULL };
    c->rc = bm_fs_list(from, copy_take_file, &files);
    if (c->rc == BM_OK) c->rc = files.rc;
    if (c->rc == BM_OK) c->rc = bm_fs_sync_dir(to);
    return c->rc == BM_OK;
}

int bm_session_clone(const char *root, const char *name, const char *source_dir,
                     const bm_model *snapshot, bool include_takes)
{
    if (!root || !name || !*name || strchr(name, '/') || !strcmp(name, ".") ||
        !strcmp(name, "..") || !source_dir || !*source_dir || !snapshot) return BM_ERR_INVALID;
    char parent[BM_PATH_LEN], source[BM_PATH_LEN], from[BM_PATH_LEN];
    char dest[BM_PATH_LEN], to[BM_PATH_LEN], file[BM_PATH_LEN];
    int rc = bm_fs_realpath(root, parent, sizeof parent);
    if (rc == BM_OK) rc = bm_fs_realpath(source_dir, source, sizeof source);
    if (rc != BM_OK) return rc;
    if (!bm_path_join(from, sizeof from, source, "takes") ||
        !bm_path_join(dest, sizeof dest, parent, name) ||
        !bm_path_join(to, sizeof to, dest, "takes") ||
        !bm_path_join(file, sizeof file, dest, BM_SESSION_FILE)) return BM_ERR_INVALID;
    /* Never put a session in the source's take tree, even via an alias. */
    const size_t n = strlen(from);
    if (!strncmp(dest, from, n) && (dest[n] == '\0' || dest[n] == '/')) return BM_ERR_INVALID;

    rc = bm_fs_mkdir(dest);                     /* exclusive: we own only what we made */
    if (rc != BM_OK) return rc;
    rc = bm_fs_mkdir(to);
    const bool made_takes = rc == BM_OK;
    copy c = { from, to, NULL, BM_OK, NULL };
    if (rc == BM_OK && include_takes) {
        bm_fs_info info;
        rc = bm_fs_lstat(from, &info);
        if (rc == BM_ERR_NOT_FOUND) rc = BM_OK;  /* old/handmade sessions may have no takes/ */
        else if (rc == BM_OK && !info.is_dir) rc = unexpected_entry(from, "directory");
        else if (rc == BM_OK) {
            c.buf = malloc(COPY_BYTES);
            rc = c.buf ? bm_fs_list(from, copy_take, &c) : BM_ERR_NOMEM;
            if (rc == BM_OK) rc = c.rc;
        }
    }
    free(c.buf);
    if (rc == BM_OK) rc = bm_fs_sync_dir(to);
    if (rc == BM_OK) rc = bm_fs_sync_dir(parent);
    /* No valid new session is visible until its independent take files exist. */
    if (rc == BM_OK) rc = bm_session_save(dest, snapshot);
    if (rc != BM_OK) (void)bm_fs_remove(file);   /* save can fail after the rename, on dir sync */
    while (c.made) {
        made_take *t = c.made;
        c.made = t->next;
        char path[BM_PATH_LEN];
        if (rc != BM_OK && bm_path_join(path, sizeof path, to, t->name))
            (void)bm_session_trash_remove(path);
        free(t);
    }
    if (rc != BM_OK) {
        if (made_takes) (void)bm_fs_remove(to);
        (void)bm_fs_remove(dest);
        (void)bm_fs_sync_dir(parent);
    }
    return rc;
}
