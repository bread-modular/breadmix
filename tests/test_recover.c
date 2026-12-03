/*
 * test_recover.c - the recovery pass (bm_recover_take, bm_recover_session;
 * docs/SESSION_FORMAT.md section 8), deterministically.
 *
 * Unfinished takes are built by hand in exactly the state a crash leaves
 * them in: files of different lengths, cut in the middle of a frame,
 * headers that are behind, no pad byte, a torn automation log.  The pass is
 * then run on them, also with the disk dying at every single operation it
 * makes, and run again.
 *
 * (tests/os/posix/test_recover_crash.c does the same with a real recorder
 * process that is killed with SIGKILL.)
 */
#include "bm_test.h"
#include "bm_test_util.h"
#include "test_recorder_util.h"

#include "breadmix/bm_recorder.h"
#include "breadmix/bm_rf64.h"

#include <stdatomic.h>

#define RATE 48000u

static char g_root[BM_PATH_LEN];
static unsigned g_take_no;

static const uint8_t UUID[16] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 };

/* ---- building a take that "crashed" -------------------------------------- */

typedef struct crashed_track {
    uint32_t id;
    uint16_t channels;
    uint64_t frames;        /* whole frames in the file */
    uint32_t torn_bytes;    /* plus this much of the next frame */
    uint64_t header_frames; /* what the stale header claims */
} crashed_track;

static void write_file(const char *dir, const char *name, const void *data, size_t len)
{
    char path[BM_PATH_LEN];
    bm_file *f = NULL;
    BM_REQUIRE(bm_path_join(path, sizeof path, dir, name));
    BM_REQUIRE(bm_file_open(&f, path, BM_FILE_WRITE | BM_FILE_CREATE | BM_FILE_TRUNC) == BM_OK);
    BM_CHECK_EQ_I(bm_file_write(f, data, len), BM_OK);
    bm_file_close(f);
}

/* Track files carry counter(first channel = `ch0`, frame).  Returns the
 * next free counter channel. */
static uint32_t make_crashed_track(const char *dir, const crashed_track *t, uint32_t ch0)
{
    char path[BM_PATH_LEN];
    track_path(path, sizeof path, dir, t->id);
    bm_wav_format fmt = { RATE, t->channels, 24 };
    bm_wav_ident id = { t->id, { 0 }, 1796259301000ll };
    memcpy(id.take_uuid, UUID, 16);
    const uint32_t ba = 3u * t->channels;

    bm_rf64_writer *w = NULL;
    if (bm_rf64_create(&w, path, &fmt, &id) != BM_OK) {
        BM_FAIL_("cannot create %u", (unsigned)t->id);
        return ch0 + t->channels;
    }
    enum { N = 4096 };
    static bm_sample_t a[N], b[N];
    const bm_sample_t *chans[2] = { a, b };
    const uint64_t total = t->frames + (t->torn_bytes ? 1 : 0);
    for (uint64_t pos = 0; pos < total; pos += N) {
        const uint32_t n = total - pos < N ? (uint32_t)(total - pos) : (uint32_t)N;
        for (uint32_t i = 0; i < n; i++) {
            a[i] = counter_float(ch0, pos + i);
            b[i] = counter_float(ch0 + 1, pos + i);
        }
        BM_CHECK_EQ_I(bm_rf64_write(w, chans, n), BM_OK);
    }
    BM_CHECK_EQ_I(bm_rf64_close(w), BM_OK);

    /* Now undo the clean ending: the length a crash would have left, and
     * the header of some earlier flush. */
    bm_file *f = NULL;
    if (bm_file_open(&f, path, BM_FILE_READ | BM_FILE_WRITE) != BM_OK) {
        BM_FAIL_("cannot reopen %u", (unsigned)t->id);
        return ch0 + t->channels;
    }
    BM_CHECK_EQ_I(bm_file_truncate(f, 128 + t->frames * ba + t->torn_bytes), BM_OK);
    uint8_t hdr[128];
    bm_rf64_build_header(hdr, &fmt, &id, t->header_frames, false);
    BM_CHECK_EQ_I(bm_file_pwrite(f, hdr, 128, 0), BM_OK);
    bm_file_close(f);
    return ch0 + t->channels;
}

static void new_take_dir(char *dir, size_t dirlen)
{
    take_path(dir, dirlen, g_root, ++g_take_no);
    BM_CHECK_EQ_I(bm_fs_mkdir_p(dir), BM_OK);
}

static void make_crashed_take(const char *dir, const crashed_track *tracks, size_t n)
{
    write_file(dir, "RECORDING", "breadmix recording\n", 19);
    write_file(dir, "take.json", "{\"format\": 1}\n", 14);
    uint32_t ch = 0;
    for (size_t i = 0; i < n; i++) ch = make_crashed_track(dir, &tracks[i], ch);
}

static bool exists(const char *dir, const char *name)
{
    char path[BM_PATH_LEN];
    return bm_path_join(path, sizeof path, dir, name) && bm_fs_stat(path, NULL) == BM_OK;
}

static uint64_t size_of(const char *dir, const char *name)
{
    char path[BM_PATH_LEN];
    bm_fs_info info;
    if (!bm_path_join(path, sizeof path, dir, name) || bm_fs_stat(path, &info) != BM_OK)
        return UINT64_MAX;
    return info.size;
}

/* Every listed track: a valid file of `frames` frames, the counter signal. */
static uint32_t verify_tracks(const char *dir, const crashed_track *tracks, size_t n,
                              uint64_t frames)
{
    uint32_t wrong = 0, ch = 0;
    for (size_t i = 0; i < n; i++) {
        char path[BM_PATH_LEN], msg[256];
        track_path(path, sizeof path, dir, tracks[i].id);
        track_expect x = { tracks[i].channels, { ch, ch + 1 }, 0, frames, NULL, 0 };
        const uint64_t bad = verify_counter_track(path, &x, msg, sizeof msg);
        if (bad) {
            wrong++;
            fprintf(stderr, "    track %u: %s\n", (unsigned)tracks[i].id, msg);
        }
        ch += tracks[i].channels;
    }
    return wrong;
}

/* The RECOVERED file without its last line (the time of the repair). */
static void recovered_text(const char *dir, char *out, size_t outlen)
{
    char path[BM_PATH_LEN];
    size_t len = 0;
    out[0] = '\0';
    if (!bm_path_join(path, sizeof path, dir, "RECOVERED")) return;
    uint8_t *text = slurp(path, &len);
    if (!text) return;
    char *last = strstr((char *)text, "recovered_ms=");
    if (last) *last = '\0';
    bm_strlcpy(out, (const char *)text, outlen);
    free(text);
}

/* ---- the automation log -------------------------------------------------- */

typedef struct auto_rec {
    uint64_t frame;
    uint8_t  flags;      /* 0x80 = valid */
} auto_rec;

static size_t build_autolog(uint8_t *out, const auto_rec *recs, size_t n, size_t torn_bytes)
{
    memset(out, 0, 64 + (n + 1) * 24);
    memcpy(out, "BMAL", 4);
    out[4] = 1;                      /* format */
    out[8] = 64;                     /* header size */
    out[12] = 24;                    /* record size */
    out[16] = 0x80;                  /* 48000 */
    out[17] = 0xbb;
    memcpy(out + 24, UUID, 16);
    for (size_t i = 0; i < n; i++) {
        uint8_t *r = out + 64 + i * 24;
        for (int b = 0; b < 8; b++) r[b] = (uint8_t)(recs[i].frame >> (8 * b));
        r[8] = 3;                    /* strip id */
        r[14] = recs[i].flags;
        r[16] = (uint8_t)i;          /* something in the value */
    }
    memset(out + 64 + n * 24, 0xEE, torn_bytes);
    return 64 + n * 24 + torn_bytes;
}

/* ---- tests ---------------------------------------------------------------- */

BM_TEST(repairs_to_the_common_length)
{
    char dir[BM_PATH_LEN];
    new_take_dir(dir, sizeof dir);
    /* The shortest file decides: 49999 frames.  Its own length is odd and
     * mono, so it needs a pad byte; the others are cut. */
    static const crashed_track tracks[] = {
        { 3, 1, 50000, 0, 40000 },
        { 4, 2, 50311, 5, 40000 },
        { 5, 1, 49999, 2, 40000 },
        { 12345, 2, 52000, 0, 0 },
    };
    make_crashed_take(dir, tracks, 4);
    BM_CHECK_EQ_U(size_of(dir, "track-0005.wav"), 128 + 49999 * 3 + 2);

    bm_recover_report rep;
    BM_CHECK_EQ_I(bm_recover_take(dir, &rep), BM_OK);
    BM_CHECK_EQ_U(rep.takes_scanned, 1);
    BM_CHECK_EQ_U(rep.takes_repaired, 1);
    BM_CHECK_EQ_U(rep.files_repaired, 4);
    BM_CHECK_EQ_U(rep.files_failed, 0);
    BM_CHECK_EQ_U(rep.frames_kept, 49999);

    BM_CHECK(!exists(dir, "RECORDING"));
    BM_CHECK(exists(dir, "RECOVERED"));
    BM_CHECK(!exists(dir, "RECOVERED.tmp"));
    BM_CHECK_EQ_U(size_of(dir, "take.json"), 14);                       /* left alone */
    BM_CHECK_EQ_U(size_of(dir, "track-0003.wav"), 128 + 49999 * 3 + 1); /* pad byte */
    BM_CHECK_EQ_U(size_of(dir, "track-0004.wav"), 128 + 49999 * 6);
    BM_CHECK_EQ_U(verify_tracks(dir, tracks, 4, 49999), 0);

    char text[512];
    recovered_text(dir, text, sizeof text);
    BM_CHECK_STR(text, "breadmix recovery\n"
                       "take_frames=49999\n"
                       "seconds=1.041\n"
                       "files_repaired=4\n"
                       "files_unreadable=0\n"
                       "automation_records=0\n");

    /* A second pass finds a complete take and does not touch it. */
    BM_CHECK_EQ_I(bm_recover_take(dir, &rep), BM_OK);
    BM_CHECK_EQ_U(rep.takes_scanned, 1);
    BM_CHECK_EQ_U(rep.takes_repaired, 0);
    BM_CHECK_EQ_U(rep.files_repaired, 0);
}

BM_TEST(take_without_marker_is_not_touched)
{
    char dir[BM_PATH_LEN], path[BM_PATH_LEN];
    new_take_dir(dir, sizeof dir);
    static const crashed_track tracks[] = { { 3, 1, 1000, 1, 10 }, { 4, 1, 900, 0, 10 } };
    make_crashed_take(dir, tracks, 2);
    bm_path_join(path, sizeof path, dir, "RECORDING");
    BM_CHECK_EQ_I(bm_fs_remove(path), BM_OK);

    bm_recover_report rep;
    BM_CHECK_EQ_I(bm_recover_take(dir, &rep), BM_OK);
    BM_CHECK_EQ_U(rep.takes_scanned, 1);
    BM_CHECK_EQ_U(rep.takes_repaired, 0);
    BM_CHECK_EQ_U(size_of(dir, "track-0003.wav"), 128 + 3001);   /* as it was */
    BM_CHECK_EQ_U(size_of(dir, "track-0004.wav"), 128 + 2700);
    BM_CHECK(!exists(dir, "RECOVERED"));

    BM_CHECK_EQ_I(bm_recover_take(g_root, &rep), BM_OK);         /* a directory, no marker */
    bm_path_join(path, sizeof path, dir, "nothing-here");
    BM_CHECK_EQ_I(bm_recover_take(path, &rep), BM_ERR_NOT_FOUND);
    BM_CHECK_EQ_U(rep.takes_scanned, 0);
}

BM_TEST(unreadable_files_take_no_part)
{
    char dir[BM_PATH_LEN];
    new_take_dir(dir, sizeof dir);
    static const crashed_track tracks[] = { { 3, 2, 7000, 3, 10 }, { 4, 1, 6500, 0, 10 } };
    make_crashed_take(dir, tracks, 2);
    /* What a crash during the take's creation, or damage, can leave: */
    write_file(dir, "track-0005.wav", "", 0);                    /* created, never written */
    uint8_t part[100];
    memset(part, 0, sizeof part);
    memcpy(part, "RIFF", 4);
    write_file(dir, "track-0006.wav", part, sizeof part);        /* less than a header */
    uint8_t junk[5000];
    memset(junk, 0x55, sizeof junk);
    write_file(dir, "track-0007.wav", junk, sizeof junk);        /* not a header */
    /* And things that are none of the pass's business. */
    write_file(dir, "notes.txt", "hello", 5);
    write_file(dir, "track-12.wav.bak", junk, 300);
    write_file(dir, "track-.wav", junk, 300);
    write_file(dir, "track-00x7.wav", junk, 300);

    bm_recover_report rep;
    BM_CHECK_EQ_I(bm_recover_take(dir, &rep), BM_OK);
    BM_CHECK_EQ_U(rep.takes_repaired, 1);
    BM_CHECK_EQ_U(rep.files_repaired, 2);
    BM_CHECK_EQ_U(rep.files_failed, 3);
    BM_CHECK_EQ_U(rep.frames_kept, 6500);
    BM_CHECK_EQ_U(verify_tracks(dir, tracks, 2, 6500), 0);
    BM_CHECK_EQ_U(size_of(dir, "track-0005.wav"), 0);
    BM_CHECK_EQ_U(size_of(dir, "track-0006.wav"), 100);
    BM_CHECK_EQ_U(size_of(dir, "track-0007.wav"), 5000);
    BM_CHECK_EQ_U(size_of(dir, "notes.txt"), 5);
    BM_CHECK_EQ_U(size_of(dir, "track-12.wav.bak"), 300);
    BM_CHECK_EQ_U(size_of(dir, "track-.wav"), 300);
    BM_CHECK_EQ_U(size_of(dir, "track-00x7.wav"), 300);
    BM_CHECK(!exists(dir, "RECORDING") && exists(dir, "RECOVERED"));

    char text[512];
    recovered_text(dir, text, sizeof text);
    BM_CHECK(strstr(text, "files_repaired=2\nfiles_unreadable=3\n") != NULL);
}

BM_TEST(empty_takes_stay_in_place_and_valid)
{
    bm_recover_report rep;
    char dir[BM_PATH_LEN];

    /* Killed right after the marker was written. */
    new_take_dir(dir, sizeof dir);
    write_file(dir, "RECORDING", "x", 1);
    BM_CHECK_EQ_I(bm_recover_take(dir, &rep), BM_OK);
    BM_CHECK(rep.takes_repaired == 1 && rep.files_repaired == 0 && rep.frames_kept == 0);
    BM_CHECK(!exists(dir, "RECORDING") && exists(dir, "RECOVERED"));
    char text[512];
    recovered_text(dir, text, sizeof text);
    BM_CHECK(strstr(text, "take_frames=0\nseconds=0.000\nfiles_repaired=0\n") != NULL);

    /* Killed before the first audio: headers only, and one file shorter
     * than a frame. */
    new_take_dir(dir, sizeof dir);
    static const crashed_track tracks[] = { { 3, 1, 0, 0, 0 }, { 4, 2, 0, 5, 0 }, { 5, 1, 300, 0, 0 } };
    make_crashed_take(dir, tracks, 3);
    BM_CHECK_EQ_I(bm_recover_take(dir, &rep), BM_OK);
    BM_CHECK(rep.takes_repaired == 1 && rep.files_repaired == 3 && rep.frames_kept == 0);
    BM_CHECK_EQ_U(verify_tracks(dir, tracks, 3, 0), 0);
    BM_CHECK_EQ_U(size_of(dir, "track-0005.wav"), 128);

    /* Only unreadable files. */
    new_take_dir(dir, sizeof dir);
    write_file(dir, "RECORDING", "x", 1);
    write_file(dir, "track-0003.wav", "", 0);
    BM_CHECK_EQ_I(bm_recover_take(dir, &rep), BM_OK);
    BM_CHECK(rep.takes_repaired == 1 && rep.files_repaired == 0 && rep.files_failed == 1 &&
             rep.frames_kept == 0);
    BM_CHECK(!exists(dir, "RECORDING"));
}

BM_TEST(automation_log_is_cut_to_the_take)
{
    static const crashed_track tracks[] = { { 3, 1, 1000, 0, 0 }, { 4, 1, 1200, 1, 0 } };
    static uint8_t log[64 + 20001 * 24];
    bm_recover_report rep;
    char dir[BM_PATH_LEN], text[512];

    /* Take length 1000.  Records: fine up to frame 999; then, from the
     * end: a torn record, a record without the valid flag, one that goes
     * back in time, and two at or past the end of the audio. */
    static const auto_rec recs[] = {
        { 0, 0x81 },   { 0, 0x81 },   { 10, 0x80 },  { 10, 0x80 },  { 998, 0x80 },
        { 999, 0x80 }, { 1000, 0x80 }, { 1100, 0x80 }, { 500, 0x80 }, { 1199, 0x00 },
    };
    new_take_dir(dir, sizeof dir);
    make_crashed_take(dir, tracks, 2);
    size_t len = build_autolog(log, recs, BM_ARRAY_LEN(recs), 17);
    write_file(dir, "automation.bmal", log, len);
    BM_CHECK_EQ_I(bm_recover_take(dir, &rep), BM_OK);
    BM_CHECK_EQ_U(rep.frames_kept, 1000);
    BM_CHECK_EQ_U(size_of(dir, "automation.bmal"), 64 + 6 * 24);
    recovered_text(dir, text, sizeof text);
    BM_CHECK(strstr(text, "automation_records=6\n") != NULL);
    {
        /* What is left is the untouched beginning of the log. */
        char path[BM_PATH_LEN];
        size_t got = 0;
        bm_path_join(path, sizeof path, dir, "automation.bmal");
        uint8_t *kept = slurp(path, &got);
        BM_REQUIRE(kept != NULL);
        BM_CHECK(got == 64 + 6 * 24 && memcmp(kept, log, got) == 0);
        free(kept);
    }

    /* A log that is entirely fine is not changed. */
    static const auto_rec fine[] = { { 0, 0x81 }, { 5, 0x80 }, { 5, 0x80 }, { 999, 0x80 } };
    new_take_dir(dir, sizeof dir);
    make_crashed_take(dir, tracks, 2);
    len = build_autolog(log, fine, BM_ARRAY_LEN(fine), 0);
    write_file(dir, "automation.bmal", log, len);
    BM_CHECK_EQ_I(bm_recover_take(dir, &rep), BM_OK);
    BM_CHECK_EQ_U(size_of(dir, "automation.bmal"), 64 + 4 * 24);

    /* Header only; header and half a record. */
    new_take_dir(dir, sizeof dir);
    make_crashed_take(dir, tracks, 2);
    len = build_autolog(log, fine, 0, 11);
    write_file(dir, "automation.bmal", log, len);
    BM_CHECK_EQ_I(bm_recover_take(dir, &rep), BM_OK);
    BM_CHECK_EQ_U(size_of(dir, "automation.bmal"), 64);

    /* A long log (many read windows) of which the last third lies past the
     * end of the audio: 20000 records, frame = index / 20, take 700 frames
     * long, so 14000 remain. */
    static auto_rec many[20000];
    for (size_t i = 0; i < 20000; i++) {
        many[i].frame = i / 20;
        many[i].flags = 0x80;
    }
    static const crashed_track t700[] = { { 3, 1, 700, 0, 0 }, { 4, 2, 800, 1, 0 } };
    new_take_dir(dir, sizeof dir);
    make_crashed_take(dir, t700, 2);
    len = build_autolog(log, many, 20000, 23);
    write_file(dir, "automation.bmal", log, len);
    BM_CHECK_EQ_I(bm_recover_take(dir, &rep), BM_OK);
    BM_CHECK_EQ_U(rep.frames_kept, 700);
    BM_CHECK_EQ_U(size_of(dir, "automation.bmal"), 64 + 14000 * 24);
    recovered_text(dir, text, sizeof text);
    BM_CHECK(strstr(text, "automation_records=14000\n") != NULL);

    /* An empty take keeps no automation at all. */
    static const crashed_track t0[] = { { 3, 1, 0, 2, 0 } };
    new_take_dir(dir, sizeof dir);
    make_crashed_take(dir, t0, 1);
    write_file(dir, "automation.bmal", log, len);
    BM_CHECK_EQ_I(bm_recover_take(dir, &rep), BM_OK);
    BM_CHECK_EQ_U(size_of(dir, "automation.bmal"), 64);

    /* A log whose header is not a header: moved out of the way, the take
     * has no automation, the audio is repaired all the same. */
    static const struct {
        size_t offset;
        uint8_t value;
        size_t  len;
    } damage[] = {
        { 0, 'X', 64 + 96 }, { 4, 2, 64 + 96 }, { 8, 60, 64 + 96 }, { 12, 32, 64 + 96 },
        { 0, 'B', 40 },      /* shorter than a header */
        { 0, 'B', 0 },
    };
    for (size_t k = 0; k < BM_ARRAY_LEN(damage); k++) {
        new_take_dir(dir, sizeof dir);
        make_crashed_take(dir, tracks, 2);
        build_autolog(log, fine, 4, 0);
        log[damage[k].offset] = damage[k].value;
        write_file(dir, "automation.bmal", log, damage[k].len);
        BM_CHECK_EQ_I(bm_recover_take(dir, &rep), BM_OK);
        BM_CHECK(!exists(dir, "automation.bmal"));
        BM_CHECK_EQ_U(size_of(dir, "automation.bmal.damaged"), damage[k].len);
        BM_CHECK_EQ_U(verify_tracks(dir, tracks, 2, 1000), 0);
        recovered_text(dir, text, sizeof text);
        BM_CHECK(strstr(text, "automation_records=0\n") != NULL);
    }
}

/* ---- interrupted and rerun ------------------------------------------------ */

typedef struct snap_file {
    char     name[64];
    uint8_t *data;
    size_t   len;
} snap_file;

typedef struct snapshot {
    snap_file files[32];
    int       n;
    char      dir[BM_PATH_LEN];
} snapshot;

static bool snap_cb(void *user, const char *name, bool is_dir)
{
    snapshot *s = user;
    if (is_dir || s->n >= 32) return true;
    char path[BM_PATH_LEN];
    bm_strlcpy(s->files[s->n].name, name, sizeof s->files[s->n].name);
    if (bm_path_join(path, sizeof path, s->dir, name))
        s->files[s->n].data = slurp(path, &s->files[s->n].len);
    s->n++;
    return true;
}

static int snap_cmp(const void *a, const void *b)
{
    return strcmp(((const snap_file *)a)->name, ((const snap_file *)b)->name);
}

static void snap_take(snapshot *s, const char *dir)
{
    memset(s, 0, sizeof *s);
    bm_strlcpy(s->dir, dir, sizeof s->dir);
    bm_fs_list(dir, snap_cb, s);
    qsort(s->files, (size_t)s->n, sizeof s->files[0], snap_cmp);
}

static void snap_free(snapshot *s)
{
    for (int i = 0; i < s->n; i++) free(s->files[i].data);
    s->n = 0;
}

typedef struct wipe_ctx {
    const char *dir;
} wipe_ctx;

static bool wipe_cb(void *user, const char *name, bool is_dir)
{
    char path[BM_PATH_LEN];
    if (!is_dir && bm_path_join(path, sizeof path, ((wipe_ctx *)user)->dir, name))
        bm_fs_remove(path);
    return true;
}

/* Puts the directory back exactly as it was when the snapshot was taken. */
static void snap_restore(const snapshot *s)
{
    wipe_ctx w = { s->dir };
    bm_fs_list(s->dir, wipe_cb, &w);
    bm_fs_list(s->dir, wipe_cb, &w);
    for (int i = 0; i < s->n; i++) write_file(s->dir, s->files[i].name, s->files[i].data, s->files[i].len);
}

/* Same files with the same content; RECOVERED up to its time stamp. */
static bool snap_equal(const snapshot *a, const snapshot *b)
{
    if (a->n != b->n) return false;
    for (int i = 0; i < a->n; i++) {
        if (strcmp(a->files[i].name, b->files[i].name) != 0) return false;
        size_t la = a->files[i].len, lb = b->files[i].len;
        if (strcmp(a->files[i].name, "RECOVERED") == 0) {
            const char *ta = strstr((const char *)a->files[i].data, "recovered_ms=");
            const char *tb = strstr((const char *)b->files[i].data, "recovered_ms=");
            if (!ta || !tb) return false;
            la = (size_t)(ta - (const char *)a->files[i].data);
            lb = (size_t)(tb - (const char *)b->files[i].data);
        }
        if (la != lb || memcmp(a->files[i].data, b->files[i].data, la) != 0) return false;
    }
    return true;
}

typedef struct dying_disk {
    atomic_int ops;
    int        die_at;       /* the n-th operation fails ... */
    bool       stay_dead;    /* ... and every one after it (a crash) or only that one */
    int        error;
} dying_disk;

static int dying_cb(void *user, bm_fs_fault *ft)
{
    dying_disk *d = user;
    if (ft->op == BM_FS_OP_FREE_BYTES) return BM_OK;
    const int nr = atomic_fetch_add(&d->ops, 1) + 1;
    if (d->die_at && (nr == d->die_at || (d->stay_dead && nr > d->die_at))) {
        if (ft->op == BM_FS_OP_WRITE) ft->size /= 2;    /* a torn write */
        return d->error;
    }
    return BM_OK;
}

/*
 * The pass is interrupted at every operation it makes on the disk, in three
 * ways: the disk is gone from that operation on (what a crash or power cut
 * amounts to), one operation fails with an I/O error, one fails with "disk
 * full".  Each time the pass must report failure and keep the marker; run
 * again, it must arrive at exactly the result of an undisturbed pass.
 */
BM_TEST(interrupted_at_any_point_and_rerun)
{
    char dir[BM_PATH_LEN];
    new_take_dir(dir, sizeof dir);
    static const crashed_track tracks[] = {
        { 3, 1, 3001, 2, 1000 }, { 4, 2, 2999, 4, 1000 }, { 5, 1, 2777, 1, 1000 },
        { 6, 2, 3100, 0, 1000 },
    };
    make_crashed_take(dir, tracks, 4);
    static const auto_rec recs[] = { { 0, 0x81 }, { 100, 0x80 }, { 2776, 0x80 }, { 2777, 0x80 },
                                     { 3000, 0x80 } };
    static uint8_t log[64 + 6 * 24];
    const size_t len = build_autolog(log, recs, 5, 9);
    write_file(dir, "automation.bmal", log, len);
    write_file(dir, "track-0009.wav", "", 0);            /* an unreadable one, too */

    snapshot crashed, reference;
    snap_take(&crashed, dir);

    /* The undisturbed pass, counting its operations. */
    dying_disk disk;
    memset(&disk, 0, sizeof disk);
    bm_fs_set_fault_hook(dying_cb, &disk);
    bm_recover_report rep;
    BM_CHECK_EQ_I(bm_recover_take(dir, &rep), BM_OK);
    bm_fs_set_fault_hook(NULL, NULL);
    const int total_ops = atomic_load(&disk.ops);
    BM_CHECK(total_ops >= 4 * 4 + 6);    /* per file: 2 cuts, header, sync; log; RECOVERED; marker */
    BM_CHECK_EQ_U(rep.frames_kept, 2777);
    BM_CHECK_EQ_U(verify_tracks(dir, tracks, 4, 2777), 0);
    BM_CHECK_EQ_U(size_of(dir, "automation.bmal"), 64 + 3 * 24);
    snap_take(&reference, dir);

    static const struct {
        bool stay_dead;
        int  error;
    } modes[] = { { true, BM_ERR_IO }, { false, BM_ERR_IO }, { false, BM_ERR_NO_SPACE } };
    int interrupted = 0;
    for (size_t m = 0; m < BM_ARRAY_LEN(modes); m++) {
        for (int k = 1; k <= total_ops; k++) {
            snap_restore(&crashed);
            memset(&disk, 0, sizeof disk);
            disk.die_at = k;
            disk.stay_dead = modes[m].stay_dead;
            disk.error = modes[m].error;
            bm_fs_set_fault_hook(dying_cb, &disk);
            const int rc = bm_recover_take(dir, &rep);
            bm_fs_set_fault_hook(NULL, NULL);

            /* It did not get through and says so.  The take is still marked
             * as unfinished, unless it was the very last operation that
             * failed: the sync after the marker's removal, when everything
             * had been done. */
            BM_CHECK_EQ_I(rc, modes[m].error);
            BM_CHECK_EQ_U(rep.takes_repaired, 0);
            const bool marked = exists(dir, "RECORDING");
            BM_CHECK(marked || k == total_ops);
            interrupted++;

            /* Twice interrupted, for good measure. */
            if (marked && modes[m].stay_dead && (k % 3) == 0) {
                memset(&disk, 0, sizeof disk);
                disk.die_at = k / 2 + 1;
                disk.stay_dead = true;
                disk.error = BM_ERR_IO;
                bm_fs_set_fault_hook(dying_cb, &disk);
                BM_CHECK_EQ_I(bm_recover_take(dir, &rep), BM_ERR_IO);
                bm_fs_set_fault_hook(NULL, NULL);
                BM_CHECK(exists(dir, "RECORDING"));
            }

            /* The disk is back.  Run it again. */
            BM_CHECK_EQ_I(bm_recover_take(dir, &rep), BM_OK);
            BM_CHECK_EQ_U(rep.takes_repaired, marked ? 1 : 0);
            if (marked) BM_CHECK_EQ_U(rep.frames_kept, 2777);
            BM_CHECK(!exists(dir, "RECORDING"));
            snapshot now;
            snap_take(&now, dir);
            if (!snap_equal(&now, &reference))
                BM_FAIL_("mode %zu, interrupted at operation %d of %d: the rerun did not "
                         "reach the reference state", m, k, total_ops);
            snap_free(&now);
        }
    }
    BM_CHECK_EQ_I(interrupted, 3 * total_ops);
    printf("   recovery interrupted at each of its %d disk operations, 3 ways, and rerun\n",
           total_ops);
    snap_free(&crashed);
    snap_free(&reference);
}

/* Two files of a take past 4 GiB (sparse): the pass cuts both to the
 * shorter and both are RF64. */
BM_TEST(repairs_files_past_4gib)
{
    char dir[BM_PATH_LEN];
    new_take_dir(dir, sizeof dir);
    write_file(dir, "RECORDING", "x", 1);

    const uint64_t frames[2] = { 1500000000ull, 1470000000ull };   /* 4.5 and 4.41 GB, mono */
    for (int t = 0; t < 2; t++) {
        char path[BM_PATH_LEN];
        track_path(path, sizeof path, dir, (uint32_t)t + 1);
        bm_wav_format fmt = { RATE, 1, 24 };
        bm_wav_ident id = { (uint32_t)t + 1, { 0 }, 0 };
        bm_rf64_writer *w = NULL;
        BM_REQUIRE(bm_rf64_create(&w, path, &fmt, &id) == BM_OK);
        BM_REQUIRE(bm_rf64_write_silence(w, frames[t] - 1000) == BM_OK);
        static bm_sample_t a[1000];
        for (int i = 0; i < 1000; i++) a[i] = counter_float((uint32_t)t, frames[t] - 1000 + (uint64_t)i);
        const bm_sample_t *chans[1] = { a };
        BM_REQUIRE(bm_rf64_write(w, chans, 1000) == BM_OK);
        BM_REQUIRE(bm_rf64_close(w) == BM_OK);
        /* crash state: a plain header from long ago, one torn frame */
        bm_file *f = NULL;
        BM_REQUIRE(bm_file_open(&f, path, BM_FILE_READ | BM_FILE_WRITE) == BM_OK);
        uint8_t hdr[128];
        bm_rf64_build_header(hdr, &fmt, &id, 48000, false);
        BM_CHECK_EQ_I(bm_file_pwrite(f, hdr, 128, 0), BM_OK);
        BM_CHECK_EQ_I(bm_file_truncate(f, 128 + frames[t] * 3 + 2), BM_OK);
        bm_file_close(f);
    }

    bm_recover_report rep;
    BM_CHECK_EQ_I(bm_recover_take(dir, &rep), BM_OK);
    BM_CHECK_EQ_U(rep.frames_kept, frames[1]);
    BM_CHECK_EQ_U(rep.files_repaired, 2);
    for (int t = 0; t < 2; t++) {
        char path[BM_PATH_LEN];
        track_path(path, sizeof path, dir, (uint32_t)t + 1);
        wavchk c;
        BM_REQUIRE(wavchk_open(&c, path));
        BM_CHECK(c.rf64);
        BM_CHECK_EQ_U(c.frames, frames[1]);
        if (t == 1) {
            /* its last frames are still its last frames */
            uint8_t raw[3];
            BM_CHECK(wavchk_read_raw(&c, frames[1] - 1, raw, 1));
            BM_CHECK_EQ_I(wavchk_sample(&c, raw, 0), counter_s24(1, frames[1] - 1));
        }
        wavchk_close(&c);
    }
    char text[512];
    recovered_text(dir, text, sizeof text);
    BM_CHECK(strstr(text, "take_frames=1470000000\nseconds=30625.000\n") != NULL);
    bm_test_rmtree(dir);
}

BM_TEST(session_pass_repairs_every_unfinished_take)
{
    char session[BM_PATH_LEN], dir[BM_PATH_LEN], path[BM_PATH_LEN];
    bm_path_join(session, sizeof session, g_root, "session-a");
    bm_recover_report rep;

    BM_CHECK_EQ_I(bm_recover_session(session, &rep), BM_ERR_NOT_FOUND);
    BM_CHECK_EQ_I(bm_fs_mkdir_p(session), BM_OK);
    BM_CHECK_EQ_I(bm_recover_session(session, &rep), BM_OK);       /* no takes/ yet */
    BM_CHECK_EQ_U(rep.takes_scanned, 0);

    static const crashed_track a[] = { { 3, 1, 500, 0, 0 }, { 4, 1, 400, 2, 0 } };
    static const crashed_track b[] = { { 3, 2, 90, 0, 0 }, { 4, 1, 100, 0, 0 }, { 5, 1, 95, 0, 0 } };
    static const char *const names[] = { "0001", "0002", "0003", "10000" };
    for (int i = 0; i < 4; i++) {
        bm_path_join(path, sizeof path, session, "takes");
        bm_path_join(dir, sizeof dir, path, names[i]);
        BM_CHECK_EQ_I(bm_fs_mkdir_p(dir), BM_OK);
        if (i == 1) make_crashed_take(dir, a, 2);
        else if (i == 3) make_crashed_take(dir, b, 3);
        else {
            /* complete takes: no marker */
            make_crashed_take(dir, a, 2);
            bm_path_join(path, sizeof path, dir, "RECORDING");
            bm_fs_remove(path);
        }
    }
    /* Not takes: left alone, not even looked into. */
    bm_path_join(path, sizeof path, session, "takes/old stuff");
    BM_CHECK_EQ_I(bm_fs_mkdir_p(path), BM_OK);
    write_file(path, "RECORDING", "x", 1);
    bm_path_join(path, sizeof path, session, "takes");
    write_file(path, "0007", "a file, not a directory", 23);

    BM_CHECK_EQ_I(bm_recover_session(session, &rep), BM_OK);
    BM_CHECK_EQ_U(rep.takes_scanned, 4);
    BM_CHECK_EQ_U(rep.takes_repaired, 2);
    BM_CHECK_EQ_U(rep.files_repaired, 5);
    BM_CHECK_EQ_U(rep.files_failed, 0);
    BM_CHECK_EQ_U(rep.frames_kept, 90);                  /* of the last one repaired */

    bm_path_join(dir, sizeof dir, session, "takes/0002");
    BM_CHECK_EQ_U(verify_tracks(dir, a, 2, 400), 0);
    BM_CHECK(!exists(dir, "RECORDING") && exists(dir, "RECOVERED"));
    bm_path_join(dir, sizeof dir, session, "takes/10000");
    BM_CHECK_EQ_U(verify_tracks(dir, b, 3, 90), 0);
    bm_path_join(dir, sizeof dir, session, "takes/0001");
    BM_CHECK(!exists(dir, "RECOVERED"));
    BM_CHECK_EQ_U(size_of(dir, "track-0004.wav"), 128 + 1202);
    bm_path_join(dir, sizeof dir, session, "takes/old stuff");
    BM_CHECK(exists(dir, "RECORDING"));

    /* Opening the session again finds nothing to do. */
    BM_CHECK_EQ_I(bm_recover_session(session, &rep), BM_OK);
    BM_CHECK_EQ_U(rep.takes_scanned, 4);
    BM_CHECK_EQ_U(rep.takes_repaired, 0);

    /* One take that cannot be repaired right now does not stop the pass
     * from repairing the next one, and the error is reported. */
    bm_path_join(dir, sizeof dir, session, "takes/0001");
    write_file(dir, "RECORDING", "x", 1);
    bm_path_join(dir, sizeof dir, session, "takes/0003");
    write_file(dir, "RECORDING", "x", 1);
    dying_disk disk;
    memset(&disk, 0, sizeof disk);
    disk.die_at = 2;                                     /* inside take 0001 */
    disk.error = BM_ERR_IO;
    bm_fs_set_fault_hook(dying_cb, &disk);
    BM_CHECK_EQ_I(bm_recover_session(session, &rep), BM_ERR_IO);
    bm_fs_set_fault_hook(NULL, NULL);
    BM_CHECK_EQ_U(rep.takes_repaired, 1);
    BM_CHECK(!exists(dir, "RECORDING"));                 /* 0003 was repaired */
    bm_path_join(dir, sizeof dir, session, "takes/0001");
    BM_CHECK(exists(dir, "RECORDING"));                  /* 0001 waits for the next pass */
    BM_CHECK_EQ_I(bm_recover_session(session, &rep), BM_OK);
    BM_CHECK_EQ_U(rep.takes_repaired, 1);
    BM_CHECK_EQ_U(verify_tracks(dir, a, 2, 400), 0);
}

static void rm_all(const char *dir);

typedef struct rm_ctx {
    const char *dir;
} rm_ctx;

static bool rm_cb(void *user, const char *name, bool is_dir)
{
    char path[BM_PATH_LEN];
    if (!bm_path_join(path, sizeof path, ((rm_ctx *)user)->dir, name)) return true;
    if (is_dir) rm_all(path);
    else bm_fs_remove(path);
    return true;
}

/* bm_test_rmtree handles 64 entries per directory; this one any number. */
static void rm_all(const char *dir)
{
    rm_ctx c = { dir };
    bm_fs_list(dir, rm_cb, &c);
    bm_fs_remove(dir);
}

int main(int argc, char **argv)
{
    static const bm_test_case cases[] = {
        BM_CASE(repairs_to_the_common_length),
        BM_CASE(take_without_marker_is_not_touched),
        BM_CASE(unreadable_files_take_no_part),
        BM_CASE(empty_takes_stay_in_place_and_valid),
        BM_CASE(automation_log_is_cut_to_the_take),
        BM_CASE(interrupted_at_any_point_and_rerun),
        BM_CASE(repairs_files_past_4gib),
        BM_CASE(session_pass_repairs_every_unfinished_take),
    };
    if (!bm_test_tmpdir(g_root, sizeof g_root, "recover")) {
        fprintf(stderr, "cannot create a temporary directory\n");
        return 1;
    }
    bm_log_set_level((bm_log_level)-1);   /* the repairs are checked, not read */
    int rc = bm_test_run("recover", cases, BM_ARRAY_LEN(cases), argc, argv);
    bm_fs_set_fault_hook(NULL, NULL);
    rm_all(g_root);
    if (bm_fs_stat(g_root, NULL) != BM_ERR_NOT_FOUND) {
        fprintf(stderr, "test output was not removed: %s\n", g_root);
        rc = 1;
    }
    return rc;
}
