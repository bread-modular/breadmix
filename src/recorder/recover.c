/*
 * recover.c - the recovery pass for takes that were cut short by a crash or
 * a power cut (bm_recorder.h; the steps are those of
 * docs/SESSION_FORMAT.md, section 8, in that order).
 *
 * The pass needs nothing but the take directory: no JSON, no state of the
 * daemon.  Every step either has no effect when it is repeated or is
 * completed by repeating it, and the RECORDING marker is the last thing to
 * go, so the pass may itself be interrupted anywhere (or fail on a full
 * disk) and simply runs again the next time.  It never returns BM_OK
 * while the marker of a take it could not finish is gone.
 */
#include "breadmix/bm_recorder.h"

#include "breadmix/bm_platform.h"
#include "breadmix/bm_rf64.h"
#include "breadmix/bm_util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- names in a directory ------------------------------------------------ */

#define NAME_MAX_LEN 64

typedef struct name_list {
    char  (*names)[NAME_MAX_LEN];
    size_t n, cap;
    bool   want_dirs;             /* digits-only directories, else track files */
    bool   nomem;
} name_list;

static bool all_digits(const char *s, size_t n)
{
    if (n == 0) return false;
    for (size_t i = 0; i < n; i++)
        if (s[i] < '0' || s[i] > '9') return false;
    return true;
}

/* "track-<digits>.wav" */
static bool is_track_file(const char *name)
{
    const size_t len = strlen(name);
    return len > 10 && len < NAME_MAX_LEN && memcmp(name, "track-", 6) == 0 &&
           strcmp(name + len - 4, ".wav") == 0 && all_digits(name + 6, len - 10);
}

static bool collect_cb(void *user, const char *name, bool is_dir)
{
    name_list *l = user;
    const size_t len = strlen(name);
    if (l->want_dirs ? !(is_dir && len < NAME_MAX_LEN && all_digits(name, len))
                     : !(!is_dir && is_track_file(name)))
        return true;              /* anything else is ignored and left alone */
    if (l->n == l->cap) {
        const size_t cap = l->cap ? l->cap * 2 : 64;
        void *p = realloc(l->names, cap * sizeof l->names[0]);
        if (!p) {
            l->nomem = true;
            return false;
        }
        l->names = p;
        l->cap = cap;
    }
    memcpy(l->names[l->n++], name, len + 1);
    return true;
}

/* Shorter numbers first, then by digits: numeric order for both kinds of
 * name, so the pass does the same thing in the same order every time. */
static int name_cmp(const void *a, const void *b)
{
    const char *x = a, *y = b;
    const size_t lx = strlen(x), ly = strlen(y);
    if (lx != ly) return lx < ly ? -1 : 1;
    return strcmp(x, y);
}

static int list_names(const char *dir, bool want_dirs, name_list *l)
{
    memset(l, 0, sizeof *l);
    l->want_dirs = want_dirs;
    int rc = bm_fs_list(dir, collect_cb, l);
    if (rc == BM_OK && l->nomem) rc = BM_ERR_NOMEM;
    if (rc != BM_OK) {
        free(l->names);
        l->names = NULL;
        l->n = 0;
        return rc;
    }
    if (l->n > 1) qsort(l->names, l->n, sizeof l->names[0], name_cmp);
    return BM_OK;
}

/* ---- the automation log -------------------------------------------------- */

#define BMAL_HEADER 64u
#define BMAL_RECORD 24u

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t le64(const uint8_t *p)
{
    return (uint64_t)le32(p) | (uint64_t)le32(p + 4) << 32;
}

/*
 * Step 4.  Cuts automation.bmal to whole records, then drops from the end
 * every record that is not valid, lies at or after frame `len`, or goes
 * back in time, and finally everything from the first record on that is not
 * valid or goes back in time.  *records is what remains.  A log with a bad header is
 * renamed out of the way.
 */
static int recover_autolog(const char *take_dir, uint64_t len, uint64_t *records)
{
    *records = 0;
    char path[BM_PATH_LEN], damaged[BM_PATH_LEN];
    if (!bm_path_join(path, sizeof path, take_dir, "automation.bmal") ||
        !bm_path_join(damaged, sizeof damaged, take_dir, "automation.bmal.damaged"))
        return BM_ERR_INVALID;

    bm_file *f = NULL;
    int rc = bm_file_open(&f, path, BM_FILE_READ | BM_FILE_WRITE);
    if (rc == BM_ERR_NOT_FOUND) return BM_OK;        /* a take without automation */
    if (rc != BM_OK) return rc;

    uint8_t hdr[BMAL_HEADER];
    const int64_t got = bm_file_pread(f, hdr, sizeof hdr, 0);
    const int64_t size = bm_file_size(f);
    if (got < 0 || size < 0) {
        bm_file_close(f);
        return got < 0 ? (int)got : (int)size;
    }
    if (got < (int64_t)BMAL_HEADER || memcmp(hdr, "BMAL", 4) != 0 || le32(hdr + 4) != 1 ||
        le32(hdr + 8) != BMAL_HEADER || le32(hdr + 12) != BMAL_RECORD) {
        bm_file_close(f);
        bm_log(BM_LOG_WARN, "recovery: %s has no valid header; renamed to automation.bmal.damaged",
               path);
        return bm_fs_rename(path, damaged);
    }

    uint64_t n = ((uint64_t)size - BMAL_HEADER) / BMAL_RECORD;

    /* From the end, a window of records at a time.  Each window also holds
     * the record before its first one, the "predecessor" of that one. */
    enum { WINDOW = 2048 };
    uint8_t *buf = malloc((size_t)(WINDOW + 1) * BMAL_RECORD);
    if (!buf) {
        bm_file_close(f);
        return BM_ERR_NOMEM;
    }
    bool done = false, holes = false;     /* holes: a record was none */
    while (n > 0 && !done) {
        const uint64_t lo = n > WINDOW ? n - WINDOW : 0;
        const uint64_t first = lo > 0 ? lo - 1 : 0;      /* first record loaded */
        const size_t bytes = (size_t)(n - first) * BMAL_RECORD;
        const int64_t rd = bm_file_pread(f, buf, bytes, BMAL_HEADER + first * BMAL_RECORD);
        if (rd != (int64_t)bytes) {
            free(buf);
            bm_file_close(f);
            return rd < 0 ? (int)rd : BM_ERR_IO;
        }
        while (n > lo) {
            const uint8_t *rec = buf + (size_t)(n - 1 - first) * BMAL_RECORD;
            const uint64_t frame = le64(rec);
            bool bad = !(rec[14] & 0x80) || frame >= len;
            holes = holes || !(rec[14] & 0x80);
            if (!bad && n >= 2) bad = frame < le64(rec - BMAL_RECORD);
            if (!bad) {
                done = true;
                break;
            }
            n--;
        }
    }

    /* And from the start: the log ends at the first record that is not one.
     * A power cut can leave a hole of zeros between records that did reach
     * the disk, and what stands behind it must not be read as if nothing
     * were missing. */
    uint64_t before = 0;
    uint64_t group0 = 0;                  /* records of the key frame at frame 0 */
    uint64_t key_at = 0, key_n = 0;       /* the latest run of key frame records */
    for (uint64_t i = 0; i < n;) {
        const uint64_t batch = n - i < WINDOW ? n - i : WINDOW;
        const size_t bytes = (size_t)batch * BMAL_RECORD;
        const int64_t rd = bm_file_pread(f, buf, bytes, BMAL_HEADER + i * BMAL_RECORD);
        if (rd != (int64_t)bytes) {
            free(buf);
            bm_file_close(f);
            return rd < 0 ? (int)rd : BM_ERR_IO;
        }
        for (const uint8_t *rec = buf; rec < buf + bytes; rec += BMAL_RECORD, i++) {
            if (!(rec[14] & 0x80) || le64(rec) < before) {
                holes = true;
                n = i;
                break;
            }
            if (rec[14] & 0x01) {
                if (key_n == 0 || key_at + key_n != i || le64(rec) != before) {
                    key_at = i;
                    key_n = 0;
                }
                key_n++;
                if (le64(rec) == 0 && key_at == 0) group0 = key_n;
            }
            before = le64(rec);
        }
    }
    free(buf);

    /* Pages reach the disk one by one, and every third page boundary cuts a
     * record in two: one whose first 16 bytes were written and whose rest
     * was not looks valid and has the value 0.  It costs one move to be sure. */
    if (n > 0 && holes) {
        uint8_t rec[BMAL_RECORD];
        const uint64_t at = BMAL_HEADER + (n - 1) * BMAL_RECORD;
        const uint64_t page = (at / 4096 + 1) * 4096;
        if (page < at + BMAL_RECORD) {
            const size_t split = (size_t)(page - at);
            if (bm_file_pread(f, rec, sizeof rec, at) != (int64_t)sizeof rec) {
                bm_file_close(f);
                return BM_ERR_IO;
            }
            bool zero = true;
            for (size_t k = split; k < BMAL_RECORD; k++) zero = zero && rec[k] == 0;
            if (zero) {
                n--;
                if (key_n && key_at + key_n > n) key_n--;
            }
        }
    }
    /* A key frame that is not complete would be taken for the whole state. */
    if (key_n && key_at > 0 && key_at + key_n == n && key_n < group0) n = key_at;

    const uint64_t want = BMAL_HEADER + n * BMAL_RECORD;
    if (want != (uint64_t)size) rc = bm_file_truncate(f, want);
    if (rc == BM_OK) rc = bm_file_sync(f);
    bm_file_close(f);
    if (rc == BM_OK) *records = n;
    return rc;
}

/* ---- one take ------------------------------------------------------------ */

int bm_recover_take(const char *take_dir, bm_recover_report *report)
{
    bm_recover_report rep;
    memset(&rep, 0, sizeof rep);
    if (report) *report = rep;
    if (!take_dir) return BM_ERR_INVALID;

    char marker[BM_PATH_LEN], recovered[BM_PATH_LEN], path[BM_PATH_LEN];
    if (!bm_path_join(marker, sizeof marker, take_dir, "RECORDING") ||
        !bm_path_join(recovered, sizeof recovered, take_dir, "RECOVERED"))
        return BM_ERR_INVALID;

    bm_fs_info info;
    int rc = bm_fs_stat(take_dir, &info);
    if (rc != BM_OK) return rc;
    if (!info.is_dir) return BM_ERR_INVALID;
    rep.takes_scanned = 1;
    if (report) *report = rep;

    rc = bm_fs_stat(marker, NULL);
    if (rc == BM_ERR_NOT_FOUND) return BM_OK;        /* complete: not touched */
    if (rc != BM_OK) return rc;

    name_list files;
    rc = list_names(take_dir, false, &files);
    if (rc != BM_OK) return rc;
    bool *readable = calloc(files.n ? files.n : 1, sizeof *readable);
    if (!readable) {
        free(files.names);
        return BM_ERR_NOMEM;
    }

    /* Steps 1 and 2: the length of every readable file, from its size, and
     * the smallest of them. */
    uint64_t common = UINT64_MAX;
    uint32_t sample_rate = 0, n_readable = 0;
    for (size_t i = 0; rc == BM_OK && i < files.n; i++) {
        bm_wav_format fmt;
        uint64_t frames = 0;
        if (!bm_path_join(path, sizeof path, take_dir, files.names[i])) {
            rc = BM_ERR_INVALID;
            break;
        }
        int prc = bm_rf64_probe(path, &fmt, NULL, &frames);
        if (prc == BM_OK) {
            readable[i] = true;
            n_readable++;
            if (frames < common) common = frames;
            if (sample_rate == 0) sample_rate = fmt.sample_rate;
        } else if (prc == BM_ERR_FORMAT) {
            /* Not a header of ours (a file the crash caught before its
             * first write, or damage): it takes no further part. */
            rep.files_failed++;
            bm_log(BM_LOG_WARN, "recovery: %s is unreadable and was left as it is", path);
        } else {
            rc = prc;        /* the disk does not answer: try again later */
        }
    }
    if (n_readable == 0) common = 0;

    /* Step 3: every readable file to that length, pad byte, header, sync. */
    for (size_t i = 0; rc == BM_OK && i < files.n; i++) {
        if (!readable[i]) continue;
        if (!bm_path_join(path, sizeof path, take_dir, files.names[i])) {
            rc = BM_ERR_INVALID;
            break;
        }
        uint64_t keep = common;
        rc = bm_rf64_repair(path, &keep);
        if (rc == BM_OK && keep != common) rc = BM_ERR_IO;   /* it shrank under us */
        if (rc == BM_OK) rep.files_repaired++;
        else bm_log(BM_LOG_ERROR, "recovery: repairing %s failed: %s", path, bm_strerror(rc));
    }
    free(readable);
    free(files.names);
    if (report) *report = rep;
    if (rc != BM_OK) return rc;

    /* Step 4. */
    uint64_t auto_records = 0;
    rc = recover_autolog(take_dir, common, &auto_records);
    if (rc != BM_OK) return rc;

    /* Step 5: RECOVERED, for people. */
    char text[320];
    const uint64_t ms = sample_rate ? (common % sample_rate) * 1000u / sample_rate : 0;
    int n = snprintf(text, sizeof text,
                     "breadmix recovery\n"
                     "take_frames=%llu\n"
                     "seconds=%llu.%03u\n"
                     "files_repaired=%u\n"
                     "files_unreadable=%u\n"
                     "automation_records=%llu\n"
                     "recovered_ms=%lld\n",
                     (unsigned long long)common,
                     (unsigned long long)(sample_rate ? common / sample_rate : 0), (unsigned)ms,
                     (unsigned)rep.files_repaired, (unsigned)rep.files_failed,
                     (unsigned long long)auto_records, (long long)bm_wallclock_ms());
    if (n < 0 || (size_t)n >= sizeof text) return BM_ERR;
    rc = bm_fs_write_atomic(recovered, text, (size_t)n);

    /* Step 6: only now, with everything above on the disk, the marker. */
    if (rc == BM_OK) rc = bm_fs_sync_dir(take_dir);
    if (rc == BM_OK) rc = bm_fs_remove(marker);
    if (rc == BM_OK) rc = bm_fs_sync_dir(take_dir);
    if (rc != BM_OK) return rc;

    rep.takes_repaired = 1;
    rep.frames_kept = common;
    if (report) *report = rep;
    bm_log(BM_LOG_WARN,
           "recovery: %s repaired: %llu frames kept in %u file(s), %u unreadable%s", take_dir,
           (unsigned long long)common, (unsigned)rep.files_repaired, (unsigned)rep.files_failed,
           common == 0 ? " (the take is empty)" : "");
    return BM_OK;
}

/* ---- a session ----------------------------------------------------------- */

int bm_recover_session(const char *session_dir, bm_recover_report *report)
{
    bm_recover_report total;
    memset(&total, 0, sizeof total);
    if (report) *report = total;
    if (!session_dir) return BM_ERR_INVALID;

    bm_fs_info info;
    int rc = bm_fs_stat(session_dir, &info);
    if (rc != BM_OK) return rc;
    if (!info.is_dir) return BM_ERR_INVALID;

    char takes[BM_PATH_LEN];
    if (!bm_path_join(takes, sizeof takes, session_dir, "takes")) return BM_ERR_INVALID;
    name_list dirs;
    rc = list_names(takes, true, &dirs);
    if (rc == BM_ERR_NOT_FOUND) return BM_OK;        /* a session without takes */
    if (rc != BM_OK) return rc;

    /* One take that cannot be repaired now (its marker stays) does not keep
     * the others from being repaired; the first error is what is returned. */
    int first_err = BM_OK;
    for (size_t i = 0; i < dirs.n; i++) {
        char dir[BM_PATH_LEN];
        if (!bm_path_join(dir, sizeof dir, takes, dirs.names[i])) continue;
        bm_recover_report one;
        rc = bm_recover_take(dir, &one);
        total.takes_scanned += one.takes_scanned;
        total.takes_repaired += one.takes_repaired;
        total.files_repaired += one.files_repaired;
        total.files_failed += one.files_failed;
        if (one.takes_repaired) total.frames_kept = one.frames_kept;
        if (rc != BM_OK) {
            bm_log(BM_LOG_ERROR, "recovery: take %s could not be repaired: %s", dir,
                   bm_strerror(rc));
            if (first_err == BM_OK) first_err = rc;
        }
    }
    free(dirs.names);
    if (report) *report = total;
    return first_err;
}
