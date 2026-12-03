/*
 * take_delete.c - deleting a whole take (see bm_session.h).
 *
 * In two steps, so that no crash leaves half a take behind that looks like
 * a damaged one: the directory is renamed to a name that is not a take's,
 * and then its files are removed.  What a crash leaves over goes when the
 * session is opened the next time.
 */
#include "breadmix/bm_session.h"

#include "breadmix/bm_platform.h"
#include "breadmix/bm_util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TRASH_PREFIX ".deleted-"

typedef struct names {
    char   (*name)[256];
    size_t   n, cap;
    bool     trash_only;
} names;

static bool add_name(void *user, const char *name, bool is_dir)
{
    names *l = user;
    if (l->trash_only && (!is_dir || strncmp(name, TRASH_PREFIX, sizeof TRASH_PREFIX - 1) != 0))
        return true;
    if (l->n == l->cap) {
        const size_t cap = l->cap ? l->cap * 2 : 64;
        void *more = realloc(l->name, cap * sizeof *l->name);
        if (!more) return false;
        l->name = more;
        l->cap = cap;
    }
    if (bm_strlcpy(l->name[l->n], name, sizeof l->name[0])) l->n++;
    return true;
}

int bm_session_take_discard(const char *session_dir, uint32_t number, char *trash, size_t trash_len)
{
    char takes[BM_PATH_LEN], dir[BM_PATH_LEN], name[64];
    if (!session_dir || !*session_dir || number == 0) return BM_ERR_INVALID;
    if (!bm_path_join(takes, sizeof takes, session_dir, "takes")) return BM_ERR_INVALID;
    snprintf(name, sizeof name, "%04u", (unsigned)number);
    if (!bm_path_join(dir, sizeof dir, takes, name)) return BM_ERR_INVALID;
    snprintf(name, sizeof name, TRASH_PREFIX "%04u-%lld", (unsigned)number,
             (long long)bm_wallclock_ms());
    if (!bm_path_join(trash, trash_len, takes, name)) return BM_ERR_INVALID;
    int rc = bm_fs_stat(dir, NULL);
    if (rc == BM_OK) rc = bm_fs_rename(dir, trash);
    if (rc != BM_OK) return rc;
    (void)bm_fs_sync_dir(takes);        /* if not, the take may come back: no harm */
    return BM_OK;
}

int bm_session_trash_remove(const char *trash)
{
    /* The names first: a directory is not changed while it is being read.
     * Not into subdirectories: a take has none, so one is somebody else's
     * (or a link to somewhere else).  It stays, and the directory with it. */
    names l = { NULL, 0, 0, false };
    char path[BM_PATH_LEN];
    int rc = bm_fs_list(trash, add_name, &l);
    for (size_t i = 0; i < l.n; i++)
        if (bm_path_join(path, sizeof path, trash, l.name[i])) (void)bm_fs_remove(path);
    free(l.name);
    if (rc == BM_OK) rc = bm_fs_remove(trash);
    if (rc != BM_OK)
        bm_log(BM_LOG_WARN, "a deleted take could not be removed completely: %s: %s", trash,
               bm_strerror(rc));
    return rc;
}

void bm_session_trash_empty(const char *session_dir)
{
    names l = { NULL, 0, 0, true };
    char takes[BM_PATH_LEN], path[BM_PATH_LEN];
    if (!bm_path_join(takes, sizeof takes, session_dir, "takes")) return;
    bm_fs_list(takes, add_name, &l);
    for (size_t i = 0; i < l.n; i++)
        if (bm_path_join(path, sizeof path, takes, l.name[i])) bm_session_trash_remove(path);
    free(l.name);
}
