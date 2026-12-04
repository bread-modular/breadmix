/*
 * bm_test_util.h - helpers for tests that touch the disk.  Header only;
 * include it after bm_test.h.  Built on bm_platform.h, so it is portable.
 */
#ifndef BM_TEST_UTIL_H
#define BM_TEST_UTIL_H

#include "breadmix/bm_platform.h"
#include "breadmix/bm_util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * 1 when the test is built with AddressSanitizer or ThreadSanitizer.  What
 * a test measures of the machine (page faults, resident memory, whether
 * mlock did anything: the sanitizers ignore it) is then the sanitizer's
 * and not the code's; such a check is left out there, the code still runs.
 */
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define BM_TEST_SANITIZED 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define BM_TEST_SANITIZED 1
#endif
#endif
#ifndef BM_TEST_SANITIZED
#define BM_TEST_SANITIZED 0
#endif

/*
 * Creates a fresh empty directory "<tmp>/breadmix-test-<tag>-<unique>" and
 * writes its path to buf.  <tmp> is $BM_TEST_TMPDIR, else $TMPDIR, else
 * /tmp.  Point BM_TEST_TMPDIR at a real disk for tests that write
 * gigabytes (/tmp is often RAM).  Returns false on failure.
 */
static inline bool bm_test_tmpdir(char *buf, size_t buflen, const char *tag)
{
    const char *base = getenv("BM_TEST_TMPDIR");
    if (!base || !*base) base = getenv("TMPDIR");
    if (!base || !*base) base = "/tmp";
    const char *sep = base[strlen(base) - 1] == '/' ? "" : "/";

    for (int attempt = 0; attempt < 100; attempt++) {
        unsigned long long unique = (unsigned long long)bm_time_ns() + (unsigned)attempt;
        int n = snprintf(buf, buflen, "%s%sbreadmix-test-%s-%llx", base, sep, tag, unique);
        if (n < 0 || (size_t)n >= buflen) return false;
        if (bm_fs_stat(buf, NULL) == BM_ERR_NOT_FOUND) return bm_fs_mkdir_p(buf) == BM_OK;
    }
    return false;
}

typedef struct bm_test_rm_ctx_ {
    const char *dir;
    char        names[64][256];
    bool        is_dir[64];
    int         n;
} bm_test_rm_ctx_;

static inline bool bm_test_rm_collect_(void *user, const char *name, bool is_dir)
{
    bm_test_rm_ctx_ *c = user;
    if (c->n >= 64) return false;
    bm_strlcpy(c->names[c->n], name, sizeof c->names[c->n]);
    c->is_dir[c->n] = is_dir;
    c->n++;
    return true;
}

/* Removes a directory and everything in it (what a test created). */
static inline void bm_test_rmtree(const char *dir)
{
    bm_test_rm_ctx_ *c = malloc(sizeof *c);
    if (!c) return;
    for (;;) {
        c->dir = dir;
        c->n = 0;
        if (bm_fs_list(dir, bm_test_rm_collect_, c) != BM_OK || c->n == 0) break;
        for (int i = 0; i < c->n; i++) {
            char path[BM_PATH_LEN];
            if (!bm_path_join(path, sizeof path, dir, c->names[i])) continue;
            if (c->is_dir[i]) bm_test_rmtree(path);
            else bm_fs_remove(path);
        }
    }
    free(c);
    bm_fs_remove(dir);
}

#endif /* BM_TEST_UTIL_H */
