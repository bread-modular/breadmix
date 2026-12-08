/*
 * util.c - logging, error texts and small helpers (see bm_util.h).
 */
#include "breadmix/bm_util.h"

#include "breadmix/bm_platform.h"

#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const char *bm_strerror(int err)
{
    switch (err) {
    case BM_OK:                  return "ok";
    case BM_ERR:                 return "failed";
    case BM_ERR_INVALID:         return "invalid argument";
    case BM_ERR_NOMEM:           return "out of memory";
    case BM_ERR_IO:              return "input/output error";
    case BM_ERR_BUSY:            return "busy";
    case BM_ERR_NOT_FOUND:       return "not found";
    case BM_ERR_EXISTS:          return "already exists";
    case BM_ERR_NO_SPACE:        return "no space left on the disk";
    case BM_ERR_ACCESS:          return "permission denied";
    case BM_ERR_WOULD_BLOCK:     return "would block";
    case BM_ERR_CLOSED:          return "connection closed";
    case BM_ERR_TIMEOUT:         return "timed out";
    case BM_ERR_FULL:            return "full";
    case BM_ERR_STATE:           return "not allowed in this state";
    case BM_ERR_STALE_TARGET:    return "the edit target changed";
    case BM_ERR_UNSUPPORTED:     return "not supported here";
    case BM_ERR_NOT_IMPLEMENTED: return "not implemented yet";
    case BM_ERR_FORMAT:          return "malformed data";
    default:                     return "unknown error";
    }
}

const char *bm_err_code(int err)
{
    switch (err) {
    case BM_OK:                  return "ok";
    case BM_ERR_INVALID:         return "invalid";
    case BM_ERR_IO:              return "io";
    case BM_ERR_BUSY:            return "busy";
    case BM_ERR_NOT_FOUND:       return "not_found";
    case BM_ERR_EXISTS:          return "exists";
    case BM_ERR_NO_SPACE:        return "no_space";
    case BM_ERR_ACCESS:          return "access";
    case BM_ERR_FULL:            return "full";
    case BM_ERR_STATE:           return "state";
    case BM_ERR_STALE_TARGET:    return "stale_target";
    case BM_ERR_UNSUPPORTED:     return "unsupported";
    case BM_ERR_NOT_IMPLEMENTED: return "not_implemented";
    case BM_ERR_FORMAT:          return "format";
    default:                     return "internal";
    }
}

static atomic_int g_log_level = BM_LOG_INFO;

void bm_log_set_level(bm_log_level level)
{
    atomic_store(&g_log_level, (int)level);
}

void bm_log(bm_log_level level, const char *fmt, ...)
{
    static const char *const names[] = { "error", "warning", "info", "debug" };
    if ((int)level > atomic_load(&g_log_level)) return;
    if ((int)level < 0 || (size_t)level >= BM_ARRAY_LEN(names)) level = BM_LOG_DEBUG;

    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    fprintf(stderr, "breadmix: %s: %s\n", names[level], line);
}

void bm_mem_touch(void *p, size_t len)
{
    /* Through a volatile pointer, so that the accesses cannot be removed.
     * 1024 is below the page size of every system we run on. */
    volatile unsigned char *b = p;
    if (!p || len == 0) return;
    for (size_t i = 0; i < len; i += 1024) b[i] = b[i];
    b[len - 1] = b[len - 1];
}

bool bm_strlcpy(char *dst, const char *src, size_t dstlen)
{
    if (dstlen == 0) return false;
    size_t n = strlen(src);
    bool fits = n < dstlen;
    if (!fits) n = dstlen - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
    return fits;
}

bool bm_path_join(char *out, size_t outlen, const char *dir, const char *name)
{
    size_t dl = strlen(dir);
    while (dl > 1 && dir[dl - 1] == '/') dl--;
    while (*name == '/') name++;
    int n = snprintf(out, outlen, "%.*s%s%s", (int)dl, dir,
                     (dl == 1 && dir[0] == '/') ? "" : "/", name);
    return n >= 0 && (size_t)n < outlen;
}

int bm_fs_write_atomic(const char *path, const void *data, size_t len)
{
    char tmp[BM_PATH_LEN];
    int n = snprintf(tmp, sizeof tmp, "%s.tmp", path);
    if (n < 0 || (size_t)n >= sizeof tmp) return BM_ERR_INVALID;

    bm_file *f = NULL;
    int rc = bm_file_open(&f, tmp, BM_FILE_WRITE | BM_FILE_CREATE | BM_FILE_TRUNC);
    if (rc != BM_OK) return rc;
    rc = bm_file_write(f, data, len);
    if (rc == BM_OK) rc = bm_file_sync(f);
    bm_file_close(f);
    if (rc == BM_OK) rc = bm_fs_rename(tmp, path);
    if (rc != BM_OK) {
        bm_fs_remove(tmp);
        return rc;
    }

    /* The rename itself must survive a power cut: sync the directory. */
    char dir[BM_PATH_LEN];
    bm_strlcpy(dir, path, sizeof dir);
    char *slash = strrchr(dir, '/');
    if (!slash) bm_strlcpy(dir, ".", sizeof dir);
    else if (slash == dir) dir[1] = '\0';
    else *slash = '\0';
    return bm_fs_sync_dir(dir);
}

int bm_fs_read_all(const char *path, char **data, size_t *len, size_t max_len)
{
    *data = NULL;
    if (len) *len = 0;

    bm_file *f = NULL;
    int rc = bm_file_open(&f, path, BM_FILE_READ);
    if (rc != BM_OK) return rc;

    int64_t size = bm_file_size(f);
    if (size < 0 || (uint64_t)size > max_len) {
        bm_file_close(f);
        return size < 0 ? (int)size : BM_ERR_INVALID;
    }
    char *buf = malloc((size_t)size + 1);
    if (!buf) {
        bm_file_close(f);
        return BM_ERR_NOMEM;
    }
    int64_t got = bm_file_read(f, buf, (size_t)size);
    bm_file_close(f);
    if (got < 0) {
        free(buf);
        return (int)got;
    }
    buf[got] = '\0';
    *data = buf;
    if (len) *len = (size_t)got;
    return BM_OK;
}
