/*
 * The export module on its own (bm_export.h): a synthetic source stands in
 * for the renderer, so these tests know every sample that must come out.
 * WAV contents to the sample, 16-bit dither, exact ranges, stems, the
 * finished directory and its manifest, cancel, failures of the source and
 * of the disk (nothing half written is left), the free space rule, the
 * queue's limits, and MP3 through LAME when it is installed.
 */
#include "bm_test.h"
#include "bm_test_util.h"

#include "breadmix/bm_export.h"
#include "breadmix/bm_platform.h"
#include "breadmix/bm_rf64.h"
#include "breadmix/bm_util.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#define RATE 48000u

/* ---- the synthetic source --------------------------------------------------- */

typedef struct synth {
    float       gain;            /* 1: within full scale */
    uint64_t    fail_at;         /* a read error at this take frame; 0 = none */
    uint32_t    sleep_ms;        /* per read: a slow renderer */
    int         open_error;      /* open fails with this */
    atomic_int  open_count, close_count;
} synth;

typedef struct synth_h {
    synth   *s;
    uint64_t at, to;
    uint32_t key;                /* 0 master, else track id */
} synth_h;

/* The sample a target has at a take frame: a different saw per target. */
static float synth_value(uint32_t key, uint64_t frame, int ch, float gain)
{
    const uint64_t period = 997u + key * 101u;
    const float v = ((float)(frame % period) / (float)period - 0.5f) * 1.6f * gain;
    return ch ? -v * 0.5f : v;
}

static int synth_open(void *user, const bm_export_request *rq, const bm_export_snapshot *snap,
                      bm_export_target t, void **handle, char *why, size_t why_len)
{
    synth *s = user;
    (void)snap;
    if (s->open_error) {
        snprintf(why, why_len, "synthetic refusal");
        return s->open_error;
    }
    synth_h *h = calloc(1, sizeof *h);
    if (!h) return BM_ERR_NOMEM;
    h->s = s;
    h->at = rq->from;
    h->to = rq->to;
    h->key = t.kind ? t.track_id : 0;
    atomic_fetch_add(&s->open_count, 1);
    *handle = h;
    return BM_OK;
}

static int64_t synth_read(void *handle, float *out, uint32_t max)
{
    synth_h *h = handle;
    if (h->s->sleep_ms) bm_sleep_ns(h->s->sleep_ms * 1000000ull);
    uint32_t n = 0;
    while (n < max && h->at < h->to) {
        if (h->s->fail_at && h->at == h->s->fail_at) return n ? (int64_t)n : BM_ERR_IO;
        out[2 * n] = synth_value(h->key, h->at, 0, h->s->gain);
        out[2 * n + 1] = synth_value(h->key, h->at, 1, h->s->gain);
        n++;
        h->at++;
    }
    return n;
}

static void synth_close(void *handle)
{
    synth_h *h = handle;
    atomic_fetch_add(&h->s->close_count, 1);
    free(h);
}

/* ---- the fixture ---------------------------------------------------------------- */

typedef struct fixture {
    char                root[BM_PATH_LEN];
    char                exports[BM_PATH_LEN];
    synth               syn;
    bm_export_source    src;
    bm_export          *x;
    bm_export_snapshot *snap;
    bm_export_info     *info;     /* scratch for get() */
} fixture;

static bool setup_with(fixture *f, const char *mp3_lib, uint64_t reserve)
{
    memset(f, 0, sizeof *f);
    bm_platform_init();
    bm_log_set_level((bm_log_level)-1);
    if (!bm_test_tmpdir(f->root, sizeof f->root, "export")) return false;
    if (!bm_path_join(f->exports, sizeof f->exports, f->root, "exports")) return false;
    f->syn.gain = 1.0f;
    atomic_init(&f->syn.open_count, 0);
    atomic_init(&f->syn.close_count, 0);
    f->src = (bm_export_source){ &f->syn, synth_open, synth_read, synth_close };
    bm_export_config cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.source = &f->src;
    cfg.mp3_lib = mp3_lib;
    cfg.reserve_bytes = reserve ? reserve : 1u << 20;
    f->x = bm_export_create(&cfg);
    f->snap = calloc(1, sizeof *f->snap);
    f->info = calloc(BM_EXPORT_MAX_JOBS, sizeof *f->info);
    return f->x && f->snap && f->info;
}

static bool setup(fixture *f)
{
    return setup_with(f, "", 0);
}

static void teardown(fixture *f)
{
    bm_fs_set_fault_hook(NULL, NULL);
    bm_export_destroy(f->x);
    free(f->snap);
    free(f->info);
    bm_test_rmtree(f->root);
    bm_log_set_level(BM_LOG_INFO);
}

static bm_export_request request(fixture *f, uint8_t what, uint64_t from, uint64_t to)
{
    bm_export_request rq;
    memset(&rq, 0, sizeof rq);
    bm_strlcpy(rq.session_dir, f->root, sizeof rq.session_dir);
    rq.take = 3;
    rq.sample_rate = RATE;
    rq.what = what;
    rq.from = from;
    rq.to = to;
    rq.format = BM_EXPORT_WAV;
    rq.bits = 24;
    rq.kbps = 320;
    rq.n_tracks = 3;
    rq.track_ids[0] = 2;
    rq.track_ids[1] = 5;
    rq.track_ids[2] = 9;
    bm_strlcpy(rq.track_names[0], "Kick In", BM_NAME_LEN);
    bm_strlcpy(rq.track_names[1], "../../etc/passwd", BM_NAME_LEN);
    bm_strlcpy(rq.track_names[2], "", BM_NAME_LEN);
    return rq;
}

/* The export's info (in f->info[0]); false if it is not listed. */
static bool get(fixture *f, uint32_t id)
{
    int n = bm_export_list(f->x, NULL, f->info, (int)BM_EXPORT_MAX_JOBS);
    for (int i = 0; i < n && i < (int)BM_EXPORT_MAX_JOBS; i++)
        if (f->info[i].id == id) {
            if (i) f->info[0] = f->info[i];
            return true;
        }
    return false;
}

/* Waits until the export has ended; its state. */
static int wait_end(fixture *f, uint32_t id, int timeout_ms)
{
    const uint64_t end = bm_time_ns() + (uint64_t)timeout_ms * 1000000u;
    while (bm_time_ns() < end) {
        if (!get(f, id)) return -1;
        if (f->info[0].state >= BM_EXPORT_DONE) return f->info[0].state;
        bm_sleep_ns(2000000);
    }
    return -2;
}

typedef struct names {
    char n[16][128];
    int  count;
} names;

static bool collect(void *user, const char *name, bool is_dir)
{
    names *c = user;
    (void)is_dir;
    if (c->count < 16) bm_strlcpy(c->n[c->count++], name, sizeof c->n[0]);
    return true;
}

static int count_entries(const char *dir)
{
    names c;
    memset(&c, 0, sizeof c);
    if (bm_fs_list(dir, collect, &c) != BM_OK) return -1;
    return c.count;
}

/* Reads a whole WAV the export wrote and compares it with the source. */
static void check_wav(fixture *f, const bm_export_info *x, uint32_t file, uint32_t key, uint64_t from,
                      uint64_t frames, uint8_t bits)
{
    char path[BM_PATH_LEN];
    BM_REQUIRE(bm_path_join(path, sizeof path, x->dir, x->files[file].name));
    bm_rf64_reader *r = NULL;
    bm_wav_format fmt;
    uint64_t got_frames = 0;
    BM_REQUIRE(bm_rf64_open(&r, path, &fmt, NULL, &got_frames) == BM_OK);
    BM_CHECK_EQ_U(fmt.sample_rate, RATE);
    BM_CHECK_EQ_U(fmt.channels, 2);
    BM_CHECK_EQ_U(fmt.bit_depth, bits);
    BM_CHECK_EQ_U(got_frames, frames);
    float *l = malloc(sizeof(float) * frames), *rr = malloc(sizeof(float) * frames);
    BM_REQUIRE(l && rr);
    bm_sample_t *chans[2] = { l, rr };
    BM_CHECK_EQ_I(bm_rf64_read(r, 0, chans, (uint32_t)frames), (int64_t)frames);
    const float lsb = bits == 16 ? 1.0f / BM_S16_SCALE : 1.0f / BM_S24_SCALE;
    /* 24 bit: rounding, half a step; 16 bit: dither of one step peak and
     * the rounding. */
    const float tol = bits == 16 ? 1.51f * lsb : 0.51f * lsb;
    uint64_t bad = 0;
    double noise = 0.0;
    for (uint64_t i = 0; i < frames; i++) {
        const float a = synth_value(key, from + i, 0, f->syn.gain);
        const float b = synth_value(key, from + i, 1, f->syn.gain);
        bad += fabsf(l[i] - a) > tol || fabsf(rr[i] - b) > tol;
        noise += fabs((double)(l[i] - a));
    }
    BM_CHECK_EQ_U(bad, 0);
    if (bits == 16) BM_CHECK(noise / (double)frames > 0.2 * lsb);   /* there is dither */
    free(l);
    free(rr);
    bm_rf64_reader_close(r);
    (void)f;
}

/* ---- the tests ---------------------------------------------------------------------- */

BM_TEST(master_wav_24_is_the_source_to_the_sample)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    bm_export_request rq = request(&f, BM_EXPORT_MASTER, 0, 3 * RATE + 17);
    uint32_t id = 0;
    BM_REQUIRE(bm_export_submit(f.x, &rq, f.snap, &id) == BM_OK);
    BM_CHECK(id != 0);
    BM_REQUIRE(wait_end(&f, id, 10000) == BM_EXPORT_DONE);
    bm_export_info *x = &f.info[0];
    BM_CHECK_EQ_U(x->n_files, 1);
    BM_CHECK_STR(x->files[0].name, "take-0003-master.wav");
    BM_CHECK_EQ_U(x->files[0].clipped, 0);
    BM_CHECK(x->files[0].peak > 0.79f && x->files[0].peak <= 0.8f);
    BM_CHECK_NEAR(x->progress, 1.0, 0.0);
    check_wav(&f, x, 0, 0, 0, 3 * RATE + 17, 24);

    /* The size it says is the file's. */
    char path[BM_PATH_LEN];
    bm_fs_info st;
    BM_REQUIRE(bm_path_join(path, sizeof path, x->dir, x->files[0].name));
    BM_REQUIRE(bm_fs_stat(path, &st) == BM_OK);
    BM_CHECK_EQ_U(st.size, x->files[0].bytes);

    /* A finished directory: the file and export.json, no .part left over;
     * the source was opened and closed once. */
    BM_CHECK(strstr(x->dir, "/exports/take-0003-") != NULL);
    BM_CHECK(strstr(x->dir, "-master") != NULL);
    BM_CHECK_EQ_I(count_entries(x->dir), 2);
    BM_CHECK_EQ_I(count_entries(f.exports), 1);
    char *text = NULL;
    size_t len = 0;
    BM_REQUIRE(bm_path_join(path, sizeof path, x->dir, "export.json"));
    BM_REQUIRE(bm_fs_read_all(path, &text, &len, 1 << 20) == BM_OK);
    BM_CHECK(strstr(text, "\"take\":3") != NULL);
    BM_CHECK(strstr(text, "\"to\":144017") != NULL);
    BM_CHECK(strstr(text, "\"name\":\"take-0003-master.wav\"") != NULL);
    free(text);
    BM_CHECK_EQ_I(atomic_load(&f.syn.open_count), 1);
    BM_CHECK_EQ_I(atomic_load(&f.syn.close_count), 1);

    /* Downloadable by that name only, in that session only. */
    uint8_t format = 9;
    BM_CHECK(bm_export_file_path(f.x, f.root, id, "take-0003-master.wav", path, sizeof path, &format) == BM_OK);
    BM_CHECK_EQ_U(format, BM_EXPORT_WAV);
    BM_CHECK(bm_export_file_path(f.x, f.root, id, "export.json", path, sizeof path, NULL) == BM_ERR_NOT_FOUND);
    BM_CHECK(bm_export_file_path(f.x, f.root, id, "../take-0003-master.wav", path, sizeof path, NULL) == BM_ERR_NOT_FOUND);
    BM_CHECK(bm_export_file_path(f.x, "/elsewhere", id, "take-0003-master.wav", path, sizeof path, NULL) == BM_ERR_NOT_FOUND);
    BM_CHECK(bm_export_file_path(f.x, f.root, id + 1, "take-0003-master.wav", path, sizeof path, NULL) == BM_ERR_NOT_FOUND);
    teardown(&f);
}

BM_TEST(an_exact_range_and_16_bit_dither_made_twice_are_the_same)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    bm_export_request rq = request(&f, BM_EXPORT_TRACK, 12345, 12345 + RATE);
    rq.bits = 16;
    rq.track_id = 5;
    uint32_t a = 0, b = 0;
    BM_REQUIRE(bm_export_submit(f.x, &rq, f.snap, &a) == BM_OK);
    BM_REQUIRE(bm_export_submit(f.x, &rq, f.snap, &b) == BM_OK);
    BM_REQUIRE(wait_end(&f, a, 10000) == BM_EXPORT_DONE);
    bm_export_info first = f.info[0];
    BM_REQUIRE(wait_end(&f, b, 10000) == BM_EXPORT_DONE);
    BM_CHECK_EQ_U(first.n_files, 1);
    /* the track's name, made safe for a file name */
    BM_CHECK_STR(first.files[0].name, "take-0003-track-05-etc-passwd.wav");
    BM_CHECK(strcmp(first.dir, f.info[0].dir) != 0);   /* two directories */
    check_wav(&f, &first, 0, 5, 12345, RATE, 16);

    char pa[BM_PATH_LEN], pb[BM_PATH_LEN];
    char *da = NULL, *db = NULL;
    size_t la = 0, lb = 0;
    BM_REQUIRE(bm_path_join(pa, sizeof pa, first.dir, first.files[0].name));
    BM_REQUIRE(bm_path_join(pb, sizeof pb, f.info[0].dir, f.info[0].files[0].name));
    BM_REQUIRE(bm_fs_read_all(pa, &da, &la, 1 << 24) == BM_OK);
    BM_REQUIRE(bm_fs_read_all(pb, &db, &lb, 1 << 24) == BM_OK);
    BM_CHECK(la == lb && memcmp(da, db, la) == 0);
    free(da);
    free(db);
    teardown(&f);
}

BM_TEST(stems_give_a_file_per_track_and_the_master_if_asked)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    bm_export_request rq = request(&f, BM_EXPORT_STEMS, 1000, 1000 + RATE / 2);
    rq.with_master = true;
    f.syn.gain = 1.5f;   /* beyond full scale: counted, clipped */
    uint32_t id = 0;
    BM_REQUIRE(bm_export_submit(f.x, &rq, f.snap, &id) == BM_OK);
    BM_REQUIRE(wait_end(&f, id, 10000) == BM_EXPORT_DONE);
    bm_export_info *x = &f.info[0];
    BM_REQUIRE(x->n_files == 4);
    BM_CHECK_STR(x->files[0].name, "take-0003-master.wav");
    BM_CHECK_STR(x->files[1].name, "take-0003-track-02-Kick-In.wav");
    BM_CHECK_STR(x->files[2].name, "take-0003-track-05-etc-passwd.wav");
    BM_CHECK_STR(x->files[3].name, "take-0003-track-09.wav");
    BM_CHECK_EQ_U(x->files[3].track_id, 9);
    BM_CHECK_EQ_U(x->files[3].kind, 1);
    BM_CHECK(x->files[0].clipped > 0);
    BM_CHECK(x->files[0].peak > 1.0f);
    BM_CHECK_EQ_I(count_entries(x->dir), 5);
    BM_CHECK_EQ_I(atomic_load(&f.syn.open_count), 4);
    BM_CHECK_EQ_I(atomic_load(&f.syn.close_count), 4);

    /* Within full scale a stem is the source to the sample. */
    f.syn.gain = 1.0f;
    rq.with_master = false;
    BM_REQUIRE(bm_export_submit(f.x, &rq, f.snap, &id) == BM_OK);
    BM_REQUIRE(wait_end(&f, id, 10000) == BM_EXPORT_DONE);
    BM_REQUIRE(f.info[0].n_files == 3);
    check_wav(&f, &f.info[0], 2, 9, 1000, RATE / 2, 24);
    teardown(&f);
}

BM_TEST(bad_requests_are_refused)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    uint32_t id = 0;
    bm_export_request rq = request(&f, BM_EXPORT_MASTER, 10, 10);
    BM_CHECK_EQ_I(bm_export_submit(f.x, &rq, f.snap, &id), BM_ERR_INVALID);   /* empty */
    rq = request(&f, BM_EXPORT_MASTER, 0, 10);
    rq.bits = 32;
    BM_CHECK_EQ_I(bm_export_submit(f.x, &rq, f.snap, &id), BM_ERR_INVALID);
    rq = request(&f, BM_EXPORT_TRACK, 0, 10);
    rq.track_id = 77;
    BM_CHECK_EQ_I(bm_export_submit(f.x, &rq, f.snap, &id), BM_ERR_NOT_FOUND);
    rq = request(&f, BM_EXPORT_MASTER, 0, 10);
    rq.format = BM_EXPORT_MP3;
    rq.kbps = 100;
    BM_CHECK_EQ_I(bm_export_submit(f.x, &rq, f.snap, &id), BM_ERR_INVALID);
    rq.kbps = 192;   /* "" was given for the library: no MP3 */
    BM_CHECK_EQ_I(bm_export_submit(f.x, &rq, f.snap, &id), BM_ERR_UNSUPPORTED);
    bm_export_caps caps;
    bm_export_get_caps(f.x, &caps);
    BM_CHECK(!caps.mp3);
    BM_CHECK(caps.renderer);   /* a source was given */
    BM_CHECK_EQ_I(bm_export_list(f.x, NULL, f.info, 4), 0);
    BM_CHECK_EQ_I(bm_export_cancel(f.x, 1), BM_ERR_NOT_FOUND);
    BM_CHECK_EQ_I(bm_export_delete(f.x, 1), BM_ERR_NOT_FOUND);
    teardown(&f);
}

BM_TEST(cancel_and_delete_leave_nothing_behind)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    f.syn.sleep_ms = 5;
    bm_export_request rq = request(&f, BM_EXPORT_STEMS, 0, 60 * RATE);
    uint32_t running = 0, queued = 0;
    BM_REQUIRE(bm_export_submit(f.x, &rq, f.snap, &running) == BM_OK);
    BM_REQUIRE(bm_export_submit(f.x, &rq, f.snap, &queued) == BM_OK);
    /* the first runs */
    const uint64_t end = bm_time_ns() + 5000000000ull;
    while (bm_time_ns() < end && (!get(&f, running) || f.info[0].state != BM_EXPORT_RUNNING ||
                                  f.info[0].progress <= 0.0))
        bm_sleep_ns(1000000);
    BM_REQUIRE(f.info[0].state == BM_EXPORT_RUNNING);
    BM_CHECK_EQ_I(count_entries(f.exports), 1);   /* its .part directory */

    /* the queued one ends at once, the running one at its next chunk */
    BM_CHECK_EQ_I(bm_export_cancel(f.x, queued), BM_OK);
    BM_REQUIRE(get(&f, queued));
    BM_CHECK_EQ_U(f.info[0].state, BM_EXPORT_CANCELLED);
    BM_CHECK_EQ_I(bm_export_cancel(f.x, running), BM_OK);
    BM_CHECK_EQ_I(wait_end(&f, running, 5000), BM_EXPORT_CANCELLED);
    BM_CHECK_EQ_I(bm_export_cancel(f.x, running), BM_ERR_STATE);
    BM_CHECK_EQ_I(count_entries(f.exports), 0);
    BM_CHECK_EQ_I(atomic_load(&f.syn.open_count), atomic_load(&f.syn.close_count));

    /* A finished export that is deleted goes from the list and the disk. */
    f.syn.sleep_ms = 0;
    rq = request(&f, BM_EXPORT_MASTER, 0, RATE);
    uint32_t done = 0;
    BM_REQUIRE(bm_export_submit(f.x, &rq, f.snap, &done) == BM_OK);
    BM_REQUIRE(wait_end(&f, done, 10000) == BM_EXPORT_DONE);
    BM_CHECK_EQ_I(count_entries(f.exports), 1);
    BM_CHECK_EQ_I(bm_export_delete(f.x, done), BM_OK);
    BM_CHECK(!get(&f, done));
    const uint64_t end2 = bm_time_ns() + 5000000000ull;
    while (bm_time_ns() < end2 && count_entries(f.exports) != 0) bm_sleep_ns(2000000);
    BM_CHECK_EQ_I(count_entries(f.exports), 0);

    /* Deleting a running export cancels it and forgets it. */
    f.syn.sleep_ms = 5;
    rq = request(&f, BM_EXPORT_MASTER, 0, 60 * RATE);
    BM_REQUIRE(bm_export_submit(f.x, &rq, f.snap, &running) == BM_OK);
    while (get(&f, running) && f.info[0].state != BM_EXPORT_RUNNING) bm_sleep_ns(1000000);
    BM_CHECK_EQ_I(bm_export_delete(f.x, running), BM_OK);
    BM_CHECK(!get(&f, running));
    const uint64_t end3 = bm_time_ns() + 5000000000ull;
    while (bm_time_ns() < end3 && count_entries(f.exports) != 0) bm_sleep_ns(2000000);
    BM_CHECK_EQ_I(count_entries(f.exports), 0);
    teardown(&f);
}

BM_TEST(a_failing_source_fails_the_export_and_removes_its_files)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    f.syn.fail_at = RATE / 2;
    bm_export_request rq = request(&f, BM_EXPORT_STEMS, 0, RATE);
    uint32_t id = 0;
    BM_REQUIRE(bm_export_submit(f.x, &rq, f.snap, &id) == BM_OK);
    BM_REQUIRE(wait_end(&f, id, 10000) == BM_EXPORT_FAILED);
    BM_CHECK_EQ_I(f.info[0].err, BM_ERR_IO);
    BM_CHECK(strstr(f.info[0].error, "rendering take-0003-track-02-Kick-In.wav failed") != NULL);
    BM_CHECK_STR(f.info[0].dir, "");
    BM_CHECK_EQ_I(count_entries(f.exports), 0);
    BM_CHECK_EQ_I(atomic_load(&f.syn.open_count), atomic_load(&f.syn.close_count));

    /* one that cannot even open says why */
    f.syn.fail_at = 0;
    f.syn.open_error = BM_ERR_FORMAT;
    BM_REQUIRE(bm_export_submit(f.x, &rq, f.snap, &id) == BM_OK);
    BM_REQUIRE(wait_end(&f, id, 10000) == BM_EXPORT_FAILED);
    BM_CHECK_EQ_I(f.info[0].err, BM_ERR_FORMAT);
    BM_CHECK(strstr(f.info[0].error, "track 2 cannot be rendered: synthetic refusal") != NULL);
    BM_CHECK_EQ_I(count_entries(f.exports), 0);
    teardown(&f);
}

/* A disk that fills up after `left` bytes of audio. */
static atomic_llong disk_left;
static int full_disk(void *user, bm_fs_fault *fault)
{
    (void)user;
    if (fault->op != BM_FS_OP_WRITE || !strstr(fault->path, ".part/")) return BM_OK;
    long long left = atomic_load(&disk_left);
    if ((long long)fault->size <= left) {
        atomic_fetch_sub(&disk_left, (long long)fault->size);
        return BM_OK;
    }
    fault->size = left > 0 ? (uint64_t)left : 0;
    atomic_store(&disk_left, 0);
    return BM_ERR_NO_SPACE;
}

/* A disk that says it has `free_now` bytes. */
static atomic_ullong free_now;
static int small_disk(void *user, bm_fs_fault *fault)
{
    (void)user;
    if (fault->op == BM_FS_OP_FREE_BYTES) fault->size = atomic_load(&free_now);
    return BM_OK;
}

BM_TEST(a_full_disk_fails_the_export_cleanly)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    atomic_store(&disk_left, 3ll << 20);
    bm_fs_set_fault_hook(full_disk, NULL);
    bm_export_request rq = request(&f, BM_EXPORT_STEMS, 0, 20 * RATE);   /* 3 x 5.5 MiB */
    uint32_t id = 0;
    BM_REQUIRE(bm_export_submit(f.x, &rq, f.snap, &id) == BM_OK);
    BM_REQUIRE(wait_end(&f, id, 10000) == BM_EXPORT_FAILED);
    bm_fs_set_fault_hook(NULL, NULL);
    BM_CHECK_EQ_I(f.info[0].err, BM_ERR_NO_SPACE);
    BM_CHECK(strstr(f.info[0].error, "disk is full") != NULL);
    BM_CHECK_EQ_I(count_entries(f.exports), 0);

    /* Before it starts: what it needs and the reserve must be free. */
    atomic_store(&free_now, (unsigned long long)(4u << 20));
    bm_fs_set_fault_hook(small_disk, NULL);
    BM_REQUIRE(bm_export_submit(f.x, &rq, f.snap, &id) == BM_OK);
    BM_REQUIRE(wait_end(&f, id, 10000) == BM_EXPORT_FAILED);
    bm_fs_set_fault_hook(NULL, NULL);
    BM_CHECK_EQ_I(f.info[0].err, BM_ERR_NO_SPACE);
    BM_CHECK(strstr(f.info[0].error, "not enough disk space") != NULL);
    BM_CHECK_EQ_I(count_entries(f.exports), 0);
    teardown(&f);
}

BM_TEST(a_crash_leftover_is_removed_and_the_queue_is_bounded)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    /* what a crash in the middle of an export leaves */
    char part[BM_PATH_LEN], file[BM_PATH_LEN];
    BM_REQUIRE(bm_path_join(part, sizeof part, f.exports, ".take-0001-20260101-000000-master.part"));
    BM_REQUIRE(bm_fs_mkdir_p(part) == BM_OK);
    BM_REQUIRE(bm_path_join(file, sizeof file, part, "take-0001-master.wav"));
    BM_REQUIRE(bm_fs_write_atomic(file, "x", 1) == BM_OK);

    f.syn.sleep_ms = 20;
    bm_export_request rq = request(&f, BM_EXPORT_MASTER, 0, 5 * RATE);
    uint32_t ids[BM_EXPORT_MAX_QUEUED + 2];
    int ok = 0, full = 0;
    for (unsigned i = 0; i < BM_EXPORT_MAX_QUEUED + 2; i++) {
        int rc = bm_export_submit(f.x, &rq, f.snap, &ids[i]);
        ok += rc == BM_OK;
        full += rc == BM_ERR_FULL;
    }
    /* one may already run; the rest wait, up to the limit */
    BM_CHECK(ok == (int)BM_EXPORT_MAX_QUEUED || ok == (int)BM_EXPORT_MAX_QUEUED + 1);
    BM_CHECK_EQ_I(ok + full, (int)BM_EXPORT_MAX_QUEUED + 2);
    const uint64_t end = bm_time_ns() + 5000000000ull;
    while (bm_time_ns() < end && get(&f, ids[0]) &&
           (f.info[0].state != BM_EXPORT_RUNNING || f.info[0].progress <= 0.0))
        bm_sleep_ns(1000000);
    BM_CHECK(bm_fs_stat(part, NULL) == BM_ERR_NOT_FOUND);   /* gone */
    for (int i = 0; i < ok; i++) bm_export_cancel(f.x, ids[i]);
    BM_CHECK_EQ_I(wait_end(&f, ids[0], 5000), BM_EXPORT_CANCELLED);
    teardown(&f);
}

BM_TEST(writing_slows_down_while_a_take_is_recorded)
{
    fixture f;
    memset(&f, 0, sizeof f);
    BM_REQUIRE(setup(&f));
    bm_export_destroy(f.x);
    bm_export_config cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.source = &f.src;
    cfg.mp3_lib = "";
    cfg.reserve_bytes = 1u << 20;
    cfg.recording_rate = 2u << 20;   /* 2 MiB/s */
    f.x = bm_export_create(&cfg);
    BM_REQUIRE(f.x != NULL);
    bm_export_set_recording(f.x, true);
    bm_export_request rq = request(&f, BM_EXPORT_MASTER, 0, 4 * RATE);   /* 1.1 MiB */
    uint32_t id = 0;
    const uint64_t t0 = bm_time_ns();
    BM_REQUIRE(bm_export_submit(f.x, &rq, f.snap, &id) == BM_OK);
    BM_REQUIRE(wait_end(&f, id, 10000) == BM_EXPORT_DONE);
    const double s = (double)(bm_time_ns() - t0) / 1e9;
    BM_CHECK(s > 0.4);
    bm_export_set_recording(f.x, false);
    const uint64_t t1 = bm_time_ns();
    BM_REQUIRE(bm_export_submit(f.x, &rq, f.snap, &id) == BM_OK);
    BM_REQUIRE(wait_end(&f, id, 10000) == BM_EXPORT_DONE);
    BM_CHECK((double)(bm_time_ns() - t1) / 1e9 < s);
    teardown(&f);
}

/* ---- MP3 ----------------------------------------------------------------------------- */

/* Bit rates of MPEG-1 layer III, kbps; sample rates of MPEG-1. */
static const int mp3_kbps[16] = { 0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0 };
static const int mp3_rates[4] = { 44100, 48000, 32000, 0 };

BM_TEST(mp3_through_lame_when_it_is_installed)
{
    fixture f;
    BM_REQUIRE(setup_with(&f, NULL, 0));
    bm_export_caps caps;
    bm_export_get_caps(f.x, &caps);
    if (!caps.mp3) {
        printf("    SKIP: no LAME (libmp3lame) on this machine: MP3 not tested\n");
        teardown(&f);
        return;
    }
    BM_CHECK(caps.mp3_version[0] != '\0');
    bm_export_request rq = request(&f, BM_EXPORT_MASTER, 0, 10 * RATE);
    rq.format = BM_EXPORT_MP3;
    rq.kbps = 192;
    uint32_t id = 0;
    BM_REQUIRE(bm_export_submit(f.x, &rq, f.snap, &id) == BM_OK);
    const int st = wait_end(&f, id, 20000);
    if (st != BM_EXPORT_DONE) fprintf(stderr, "    state %d: %s\n", st, f.info[0].error);
    BM_REQUIRE(st == BM_EXPORT_DONE);
    BM_CHECK_STR(f.info[0].files[0].name, "take-0003-master.mp3");
    char path[BM_PATH_LEN];
    uint8_t format = 9;
    BM_REQUIRE(bm_export_file_path(f.x, f.root, id, "take-0003-master.mp3", path, sizeof path, &format) == BM_OK);
    BM_CHECK_EQ_U(format, BM_EXPORT_MP3);
    unsigned char *d = NULL;
    size_t len = 0;
    BM_REQUIRE(bm_fs_read_all(path, (char **)&d, &len, 1 << 24) == BM_OK);
    BM_CHECK_EQ_U(len, f.info[0].files[0].bytes);
    /* 10 s at 192 kbps */
    BM_CHECK(len > 230000 && len < 250000);

    /* Walk the frames: all MPEG-1 layer III, 48 kHz, 192 kbps, end to end. */
    size_t at = 0, frames = 0;
    bool ok = true;
    while (ok && at + 4 <= len) {
        const unsigned char *h = d + at;
        ok = h[0] == 0xFF && (h[1] & 0xFE) == 0xFA;   /* sync, MPEG-1, layer III */
        if (!ok) break;
        const int kbps = mp3_kbps[h[2] >> 4], rate = mp3_rates[(h[2] >> 2) & 3];
        const int pad = (h[2] >> 1) & 1;
        ok = kbps == 192 && rate == 48000;
        at += (size_t)(144 * kbps * 1000 / rate + pad);
        frames++;
    }
    BM_CHECK(ok);
    BM_CHECK_EQ_U(at, len);
    /* The first frame is LAME's Info tag (CBR), with the true count of the
     * frames after it, and the encoder delay and padding. */
    const unsigned char *info = d + 4 + 32;   /* MPEG-1 stereo: 32 bytes of side info */
    BM_REQUIRE(memcmp(info, "Info", 4) == 0);
    BM_REQUIRE(info[7] & 1);   /* frame count present */
    const uint32_t counted = (uint32_t)info[8] << 24 | (uint32_t)info[9] << 16 | (uint32_t)info[10] << 8 | info[11];
    BM_CHECK_EQ_U(counted, frames - 1);
    const unsigned char *lame = info + 120;   /* the LAME extension: after flags, frames, bytes, TOC, quality */
    BM_CHECK(memcmp(lame, "LAME", 4) == 0 || memcmp(lame, "Lavc", 4) == 0 || memcmp(lame, "L3.9", 4) == 0);
    const unsigned delay = (unsigned)lame[21] << 4 | lame[22] >> 4;
    const unsigned padding = ((unsigned)lame[22] & 15u) << 8 | lame[23];
    /* frames x 1152 = delay + the samples + padding: exactly the range */
    BM_CHECK_EQ_U((uint64_t)(frames - 1) * 1152u - delay - padding, 10u * RATE);
    free(d);
    teardown(&f);
}

BM_TEST_MAIN("export",
             BM_CASE(master_wav_24_is_the_source_to_the_sample),
             BM_CASE(an_exact_range_and_16_bit_dither_made_twice_are_the_same),
             BM_CASE(stems_give_a_file_per_track_and_the_master_if_asked),
             BM_CASE(bad_requests_are_refused),
             BM_CASE(cancel_and_delete_leave_nothing_behind),
             BM_CASE(a_failing_source_fails_the_export_and_removes_its_files),
             BM_CASE(a_full_disk_fails_the_export_cleanly),
             BM_CASE(a_crash_leftover_is_removed_and_the_queue_is_bounded),
             BM_CASE(writing_slows_down_while_a_take_is_recorded),
             BM_CASE(mp3_through_lame_when_it_is_installed))
