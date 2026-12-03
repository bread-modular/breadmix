/*
 * bm_util.h - logging and small helpers shared by the portable code.
 *
 * SHARED, FROZEN (phase 1).  Implemented in src/core/util.c on top of
 * bm_platform.h.  Nothing here is RT-safe.
 */
#ifndef BREADMIX_BM_UTIL_H
#define BREADMIX_BM_UTIL_H

#include "bm_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum bm_log_level {
    BM_LOG_ERROR = 0,
    BM_LOG_WARN  = 1,
    BM_LOG_INFO  = 2,
    BM_LOG_DEBUG = 3
} bm_log_level;

/* Messages above this level are dropped.  Default BM_LOG_INFO. */
void bm_log_set_level(bm_log_level level);

/*
 * Writes one line to stderr: "breadmix: <level>: <message>".  Thread-safe
 * (one fprintf per line).  NEVER call it on the realtime audio thread: count
 * the event in an atomic and let another thread report it.
 */
void bm_log(bm_log_level level, const char *fmt, ...) BM_PRINTF(2, 3);

/*
 * Makes every page of p[0 .. len) exist in memory, content unchanged.  For
 * everything a realtime thread will read or write: malloc and calloc hand
 * out address space, and the OS maps a page only when it is first touched,
 * which would then happen on the audio thread.  A memset to zero does not
 * do it: compilers turn malloc + memset(0) into calloc, which touches
 * nothing.  Call it before the realtime thread can see the memory, never
 * while another thread writes there.
 */
void bm_mem_touch(void *p, size_t len);

/*
 * Copies src into dst (size dstlen), always 0-terminated, cut if too long.
 * Returns true when it fit.
 */
bool bm_strlcpy(char *dst, const char *src, size_t dstlen);

/* Joins a directory and a name with exactly one '/'.  False if it does not
 * fit in `out`. */
bool bm_path_join(char *out, size_t outlen, const char *dir, const char *name);

/*
 * Writes a whole file so that after a crash the path holds either the old
 * content or the new, never a mix: write to "<path>.tmp", sync, rename over
 * the path, sync the directory.  For session.json and other small files.
 */
int bm_fs_write_atomic(const char *path, const void *data, size_t len);

/*
 * Reads a whole file into a malloc'ed buffer with a 0 byte after the end
 * (not counted in *len).  BM_ERR_INVALID when it is larger than max_len.
 * The caller frees *data.
 */
int bm_fs_read_all(const char *path, char **data, size_t *len, size_t max_len);

#ifdef __cplusplus
}
#endif

#endif /* BREADMIX_BM_UTIL_H */
