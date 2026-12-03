/*
 * test_arrange.c - the service behind the arrangement view: following a
 * take that the real recorder is writing, finishing and rebuilding peak
 * caches, what happens when the cache cannot be written, automation.
 */
#include "bm_test.h"
#include "bm_test_util.h"
#include "test_arrange_util.h"
#include "test_recorder_util.h"
#include "test_recorder_engine.h"

#include "breadmix/bm_arrange.h"
#include "breadmix/bm_json.h"

#include "../src/arrange/peaks.h"

#include <stdatomic.h>

/* ---- asking --------------------------------------------------------------- */

static bool ask(bm_arrange *a, bm_arrange_query *q, bm_arrange_reply *r)
{
    static uint64_t tag;
    q->tag = ++tag;
    if (!bm_arrange_submit(a, q)) return false;
    for (int i = 0; i < 50000; i++) {
        if (bm_arrange_collect(a, r)) {
            if (r->tag == q->tag) return true;
            free(r->body);
            continue;
        }
        bm_sleep_ns(200 * 1000);
    }
    return false;
}

static bm_json *layout(bm_arrange *a)
{
    bm_arrange_query *q = calloc(1, sizeof *q);
    bm_arrange_reply r;
    memset(&r, 0, sizeof r);
    bm_json *v = NULL;
    if (q) {
        q->type = BM_ARRANGE_LAYOUT;
        if (ask(a, q, &r) && r.status == 200) v = bm_json_parse((char *)r.body, r.len, NULL, 0);
        free(r.body);
        free(q);
    }
    return v;
}

static const bm_json *take_of(const bm_json *v, uint32_t number)
{
    const bm_json *l = bm_json_get(v, "takes");
    for (size_t i = 0; i < bm_json_len(l); i++)
        if (bm_json_num(bm_json_get(bm_json_at(l, i), "take"), 0) == number) return bm_json_at(l, i);
    return NULL;
}

static const char *track_state(const bm_json *take, uint32_t i)
{
    return bm_json_str(bm_json_get(bm_json_at(bm_json_get(take, "tracks"), i), "peaks"), "?");
}

static double track_frames(const bm_json *take, uint32_t i)
{
    return bm_json_num(bm_json_get(bm_json_at(bm_json_get(take, "tracks"), i), "frames"), -1);
}

static bool settle(bm_arrange *a, int seconds)
{
    for (int i = 0; i < seconds * 100; i++) {
        if (bm_arrange_idle(a)) return true;
        bm_sleep_ns(10 * 1000000ull);
    }
    return false;
}

/* One track's columns; *state as in the reply.  Returns the column count. */
static uint32_t get_peaks(bm_arrange *a, uint32_t take, uint32_t track, uint32_t k, uint64_t first,
                          uint32_t n, int16_t *cols, uint8_t *state, uint64_t *known)
{
    bm_arrange_query *q = calloc(1, sizeof *q);
    bm_arrange_reply r;
    uint32_t got = 0;
    memset(&r, 0, sizeof r);
    *state = 99;
    if (!q) return 0;
    q->type = BM_ARRANGE_PEAKS;
    q->take = take;
    q->k = k;
    q->first = first;
    q->n_cols = n;
    q->n_list = 1;
    q->track[0] = track;
    if (ask(a, q, &r) && r.status == 200 && r.len >= 48) {
        const uint8_t *h = r.body + 24;
        BM_CHECK(memcmp(r.body, "BMPR", 4) == 0);
        BM_CHECK_EQ_U(wavchk_le32(h), track);
        *state = h[5];
        got = wavchk_le32(h + 8);
        *known = wavchk_le64(h + 16);
        BM_CHECK_EQ_U(r.len, 48 + (size_t)got * h[4] * 4);
        for (size_t i = 0; i < (size_t)got * h[4] * 2; i++)
            cols[i] = (int16_t)(uint16_t)(h[24 + 2 * i] | h[25 + 2 * i] << 8);
    }
    free(r.body);
    free(q);
    return got;
}

/* ---- the truth, from the finished track file, with the independent reader --- */

static bool compare(bm_arrange *a, const char *dir, uint32_t take, uint32_t track, uint32_t k, uint64_t first,
                    uint32_t n)
{
    static int16_t got[4096 * 4];
    char path[BM_PATH_LEN];
    uint8_t state;
    uint64_t known = 0;
    wavchk w;
    track_path(path, sizeof path, dir, track);
    if (!wavchk_open(&w, path)) return false;
    const uint32_t m = get_peaks(a, take, track, k, first, n, got, &state, &known);
    bool ok = m == n && state == 2 && known == w.frames;
    uint8_t *raw = malloc((size_t)w.block_align << k);
    for (uint32_t c = 0; ok && c < n; c++) {
        const uint64_t from = (first + c) << k;
        uint64_t left = from < w.frames ? w.frames - from : 0;
        if (left > 1ull << k) left = 1ull << k;
        int32_t lo[2] = { INT32_MAX, INT32_MAX }, hi[2] = { INT32_MIN, INT32_MIN };
        if (left && !wavchk_read_raw(&w, from, raw, (size_t)left)) ok = false;
        for (uint64_t f = 0; ok && f < left; f++)
            for (uint32_t ch = 0; ch < w.channels; ch++) {
                const int32_t v = wavchk_sample(&w, raw + f * w.block_align, ch);
                if (v < lo[ch]) lo[ch] = v;
                if (v > hi[ch]) hi[ch] = v;
            }
        for (uint32_t ch = 0; ok && ch < w.channels; ch++) {
            const int16_t *o = got + ((size_t)c * w.channels + ch) * 2;
            if (!left) ok = o[0] == BM_PK_NONE_MIN && o[1] == BM_PK_NONE_MAX;
            else ok = o[0] == bm_pk_floor16(lo[ch], 3) && o[1] == bm_pk_ceil16(hi[ch], 3);
        }
    }
    free(raw);
    wavchk_close(&w);
    return ok;
}

/* ---- a session with a take in progress ------------------------------------------ */

typedef struct rig {
    char root[BM_PATH_LEN], dir[BM_PATH_LEN], cache[BM_PATH_LEN];
    rec_engine *x;
    bm_take_spec *spec;
    bm_arrange *a;
    bm_arrange_state st;
} rig;

static bool rig_open(rig *r, const bm_arrange_config *cfg)
{
    memset(r, 0, sizeof *r);
    bm_log_set_level(BM_LOG_ERROR);
    if (!bm_test_tmpdir(r->root, sizeof r->root, "arrange")) return false;
    take_path(r->dir, sizeof r->dir, r->root, 1);
    bm_path_join(r->cache, sizeof r->cache, r->root, "cache/peaks/0001");
    char takes[BM_PATH_LEN];
    bm_path_join(takes, sizeof takes, r->root, "takes");
    r->x = calloc(1, sizeof *r->x);
    r->spec = calloc(1, sizeof *r->spec);
    bm_strlcpy(r->st.session_dir, r->root, sizeof r->st.session_dir);
    r->st.sample_rate = 48000;
    r->a = bm_arrange_create(cfg);
    return r->x && r->spec && r->a && bm_fs_mkdir_p(takes) == BM_OK;
}

static void rig_close(rig *r)
{
    bm_arrange_destroy(r->a);
    free(r->x);
    free(r->spec);
    bm_test_rmtree(r->root);
}

/* Starts recording 3 tracks (the third stereo) at `flush_ms` intervals. */
static bool rig_record(rig *r, uint32_t flush_ms)
{
    if (!rec_engine_open(r->x, 3, 4, BM_DUMMY_PACE_REALTIME, 0, 0, flush_ms)) return false;
    rec_engine_spec(r->x, r->spec, r->dir, 24);
    if (bm_recorder_start(r->x->rec, r->spec) != BM_OK || r->x->backend->vt->start(r->x->backend) != BM_OK ||
        !rec_engine_transport(r->x, BM_CTL_TRANSPORT_RECORD))
        return false;
    r->st.recording_take = 1;
    bm_arrange_update(r->a, &r->st);
    return true;
}

static bool rig_stop(rig *r, uint64_t *frames)
{
    bm_ctl_msg ev;
    if (!rec_engine_transport(r->x, BM_CTL_TRANSPORT_STOP) ||
        !rec_engine_wait_transport(r->x, BM_TRANSPORT_STOPPED, &ev, 5000))
        return false;
    *frames = ev.data.u64;
    const int rc = bm_recorder_stop(r->x->rec, ev.data.u64);
    r->x->backend->vt->stop(r->x->backend);
    rec_engine_close(r->x);
    r->st.recording_take = 0;
    bm_arrange_update(r->a, &r->st);
    return rc == BM_OK;
}

BM_TEST(follows_a_recording)
{
    rig r;
    const bm_arrange_config cfg = { .live_ms = 30 };
    BM_REQUIRE(rig_open(&r, &cfg));
    BM_REQUIRE(rig_record(&r, 400));
    double before = 0;
    bool grew = false;
    for (int i = 0; i < 400 && !grew; i++) {
        bm_json *v = layout(r.a);
        const bm_json *t = take_of(v, 1);
        if (t) {
            BM_CHECK(bm_json_bool(bm_json_get(t, "live"), false));
            const double f = track_frames(t, 0);
            if (before > 0 && f > before + 20000) grew = true;
            if (before == 0) before = f;
            if (f > 0) BM_CHECK_STR(track_state(t, 0), "building");
        }
        bm_json_free(v);
        bm_sleep_ns(10 * 1000000ull);
    }
    BM_CHECK(grew);
    /* the waveform so far: every column known is the counter's */
    int16_t cols[200];
    uint8_t state;
    uint64_t known = 0;
    BM_CHECK_EQ_U(get_peaks(r.a, 1, 1, 9, 0, 50, cols, &state, &known), 50);
    BM_CHECK_EQ_I(state, 1);
    BM_CHECK(known > 20000);
    BM_CHECK(cols[0] <= cols[1]);

    uint64_t frames = 0;
    BM_CHECK(rig_stop(&r, &frames));
    BM_CHECK(settle(r.a, 10));
    bm_json *v = layout(r.a);
    const bm_json *t = take_of(v, 1);
    for (uint32_t i = 0; i < 3; i++) {
        BM_CHECK_STR(track_state(t, i), "ready");
        BM_CHECK_NEAR(track_frames(t, i), (double)frames, 0.5);
    }
    BM_CHECK_NEAR(bm_json_num(bm_json_get(t, "length"), 0), (double)frames, 0.5);
    BM_CHECK(!bm_json_bool(bm_json_get(t, "live"), true));
    bm_json_free(v);
    for (uint32_t tr = 1; tr <= 3; tr++) {
        BM_CHECK(compare(r.a, r.dir, 1, tr, 0, 1000, 400));
        BM_CHECK(compare(r.a, r.dir, 1, tr, 6, 0, 900));
        BM_CHECK(compare(r.a, r.dir, 1, tr, 10, 0, 300));
        BM_CHECK(compare(r.a, r.dir, 1, tr, 13, 0, 60));
        BM_CHECK(compare(r.a, r.dir, 1, tr, 17, 0, 8));
    }
    /* the cache files are there and complete */
    char base[BM_PATH_LEN];
    bm_path_join(base, sizeof base, r.cache, "track-0003");
    BM_CHECK(bm_pk_present(base));
    rig_close(&r);
}

/* ---- rebuilt, repaired, deleted ---------------------------------------------------- */

BM_TEST(rebuilds_what_is_missing)
{
    rig r;
    char dir2[BM_PATH_LEN], base[BM_PATH_LEN], path[BM_PATH_LEN + 8];
    BM_REQUIRE(rig_open(&r, NULL));
    take_path(dir2, sizeof dir2, r.root, 2);
    BM_REQUIRE(alw_make_take(r.dir, 700000, 5));
    BM_REQUIRE(alw_make_take(dir2, 512 * 1000, 77));
    bm_arrange_update(r.a, &r.st);
    BM_CHECK(settle(r.a, 20));
    bm_json *v = layout(r.a);
    BM_CHECK_STR(track_state(take_of(v, 1), 0), "ready");
    BM_CHECK_STR(track_state(take_of(v, 2), 1), "ready");
    /* take 2 begins where take 1 ends */
    BM_CHECK_NEAR(bm_json_num(bm_json_get(take_of(v, 1), "pos"), -1), 0, 0);
    BM_CHECK_NEAR(bm_json_num(bm_json_get(take_of(v, 2), "pos"), -1), 700000 - 700000 % 256 + 256 * (700000 % 256 != 0), 256.0);
    bm_json_free(v);
    BM_CHECK(compare(r.a, r.dir, 1, 2, 12, 0, 170));
    BM_CHECK(compare(r.a, dir2, 2, 2, 8, 100, 1000));

    /* A new daemon finds the caches good and builds nothing... */
    bm_arrange_destroy(r.a);
    r.a = bm_arrange_create(NULL);
    bm_fs_info before, after;
    bm_path_join(base, sizeof base, r.cache, "track-0002");
    snprintf(path, sizeof path, "%s.p0", base);
    BM_REQUIRE(bm_fs_stat(path, &before) == BM_OK);
    bm_arrange_update(r.a, &r.st);
    BM_CHECK(settle(r.a, 20));
    BM_REQUIRE(bm_fs_stat(path, &after) == BM_OK);
    BM_CHECK_EQ_I(before.mtime_ms, after.mtime_ms);
    BM_CHECK(compare(r.a, r.dir, 1, 2, 12, 0, 170));

    /* ... and one whose cache was deleted while the session is open notices
     * when somebody asks. */
    bm_test_rmtree(r.cache);
    uint8_t state = 0;
    uint64_t known;
    int16_t cols[400];
    BM_CHECK_EQ_U(get_peaks(r.a, 1, 1, 14, 0, 40, cols, &state, &known), 0);
    BM_CHECK_EQ_I(state, 1);
    BM_CHECK(settle(r.a, 20));
    BM_CHECK(compare(r.a, r.dir, 1, 1, 14, 0, 40));
    BM_CHECK(compare(r.a, r.dir, 1, 2, 5, 333, 1000));
    BM_CHECK(bm_pk_present(base));

    /* no such take, no such track */
    bm_arrange_query *q = calloc(1, sizeof *q);
    bm_arrange_reply reply;
    BM_REQUIRE(q != NULL);
    q->type = BM_ARRANGE_PEAKS;
    q->take = 9;
    q->n_cols = 10;
    q->n_list = 1;
    BM_REQUIRE(ask(r.a, q, &reply));
    BM_CHECK_EQ_I(reply.status, 404);
    free(reply.body);
    BM_CHECK_EQ_U(get_peaks(r.a, 1, 55, 14, 0, 40, cols, &state, &known), 0);
    BM_CHECK_EQ_I(state, 0);
    free(q);
    rig_close(&r);
}

/* A take cut short by a crash: nothing to show until it is repaired, then
 * the cache that was half done is replaced. */
/* A session is opened and recording starts before the service has looked at the
 * older takes' caches, which it then does only afterwards: until then they are
 * being worked on, not unreadable. */
BM_TEST(older_takes_wait_for_the_recording)
{
    rig r;
    char dir1[BM_PATH_LEN];
    BM_REQUIRE(rig_open(&r, NULL));
    bm_strlcpy(dir1, r.dir, sizeof dir1);
    BM_REQUIRE(alw_make_take(dir1, 100000, 3));
    take_path(r.dir, sizeof r.dir, r.root, 2);
    BM_REQUIRE(rec_engine_open(r.x, 3, 4, BM_DUMMY_PACE_REALTIME, 0, 0, 400));
    rec_engine_spec(r.x, r.spec, r.dir, 24);
    BM_REQUIRE(bm_recorder_start(r.x->rec, r.spec) == BM_OK);
    BM_REQUIRE(r.x->backend->vt->start(r.x->backend) == BM_OK);
    BM_REQUIRE(rec_engine_transport(r.x, BM_CTL_TRANSPORT_RECORD));
    r.st.recording_take = 2;
    bm_arrange_update(r.a, &r.st);
    const bm_json *t = NULL;
    for (int i = 0; i < 500 && !t; i++) {
        bm_json *v = layout(r.a);
        t = take_of(v, 2) ? take_of(v, 1) : NULL;
        if (t) BM_CHECK_STR(track_state(t, 0), "building");
        bm_json_free(v);
        if (!t) bm_sleep_ns(10 * 1000000ull);
    }
    BM_CHECK(t != NULL);
    uint64_t frames = 0;
    BM_CHECK(rig_stop(&r, &frames));
    BM_CHECK(settle(r.a, 20));
    bm_json *v = layout(r.a);
    BM_CHECK_STR(track_state(take_of(v, 1), 0), "ready");
    BM_CHECK_STR(track_state(take_of(v, 2), 0), "ready");
    bm_json_free(v);
    BM_CHECK(compare(r.a, dir1, 1, 2, 8, 0, 300));
    rig_close(&r);
}

BM_TEST(after_a_crash)
{
    rig r;
    char marker[BM_PATH_LEN], base[BM_PATH_LEN];
    BM_REQUIRE(rig_open(&r, NULL));
    BM_REQUIRE(alw_make_take(r.dir, 600000, 9));
    /* what the crash left: a marker, and a cache that says "incomplete" */
    bm_path_join(marker, sizeof marker, r.dir, "RECORDING");
    BM_CHECK_EQ_I(bm_fs_write_atomic(marker, "x\n", 2), BM_OK);
    bm_path_join(base, sizeof base, r.cache, "track-0001");
    char audio[BM_PATH_LEN];
    track_path(audio, sizeof audio, r.dir, 1);
    BM_CHECK_EQ_I(bm_fs_mkdir_p(r.cache), BM_OK);
    bm_pk_builder *b;
    BM_REQUIRE(bm_pk_begin(&b, audio, base) == BM_OK);
    BM_CHECK(bm_pk_feed(b, 400000, SIZE_MAX) > 0);
    bm_pk_end(b);

    bm_arrange_update(r.a, &r.st);
    BM_CHECK(settle(r.a, 10));
    bm_json *v = layout(r.a);
    BM_CHECK_STR(track_state(take_of(v, 1), 0), "none");
    bm_json_free(v);

    bm_recover_report rep;
    memset(&rep, 0, sizeof rep);
    BM_CHECK_EQ_I(bm_recover_session(r.root, &rep), BM_OK);
    BM_CHECK_EQ_U(rep.takes_repaired, 1);
    bm_arrange_update(r.a, &r.st);
    BM_CHECK(settle(r.a, 20));
    v = layout(r.a);
    BM_CHECK_STR(track_state(take_of(v, 1), 0), "ready");
    BM_CHECK(bm_json_bool(bm_json_get(take_of(v, 1), "recovered"), false));
    bm_json_free(v);
    BM_CHECK(compare(r.a, r.dir, 1, 1, 11, 0, 290));
    BM_CHECK(compare(r.a, r.dir, 1, 2, 0, 12345, 2000));
    rig_close(&r);
}

/* ---- when the cache cannot be written ------------------------------------------------ */

typedef struct fault {
    int         after;       /* this many writes to the cache still succeed */
    atomic_int  seen;
} fault;

static int no_cache(void *user, bm_fs_fault *f)
{
    fault *x = user;
    if (!strstr(f->path, "/cache/")) return BM_OK;
    if (f->op != BM_FS_OP_WRITE && f->op != BM_FS_OP_OPEN && f->op != BM_FS_OP_MKDIR) return BM_OK;
    if (atomic_fetch_add(&x->seen, 1) < x->after) return BM_OK;
    return BM_ERR_NO_SPACE;
}

static void cache_fails(int after)
{
    rig r;
    fault x;
    x.after = after;
    atomic_init(&x.seen, 0);
    const bm_arrange_config cfg = { .live_ms = 20 };
    /* The hook is set before any thread that uses files exists. */
    bm_fs_set_fault_hook(no_cache, &x);
    BM_REQUIRE(rig_open(&r, &cfg));
    BM_REQUIRE(rig_record(&r, 300));
    bm_sleep_ns(1200 * 1000000ull);
    bm_json *v = layout(r.a);
    const char *state = track_state(take_of(v, 1), 0);
    BM_CHECK_STR(state, "failed");
    bm_json_free(v);
    uint8_t st;
    uint64_t known;
    int16_t cols[100];
    BM_CHECK_EQ_U(get_peaks(r.a, 1, 1, 10, 0, 20, cols, &st, &known), 0);
    BM_CHECK_EQ_I(st, 3);
    bm_recorder_stats rs;
    bm_recorder_get_stats(r.x->rec, &rs);
    BM_CHECK_EQ_I(rs.error, BM_OK);
    BM_CHECK_EQ_U(rs.dropped_blocks, 0);

    /* the take itself is complete and exact; what the engine counted */
    uint64_t frames = 0;
    BM_CHECK(rig_stop(&r, &frames));
    BM_CHECK(settle(r.a, 10));
    BM_CHECK(frames > 40000);
    char path[BM_PATH_LEN];
    for (uint32_t t = 0; t < 3; t++) {
        wavchk w;
        track_path(path, sizeof path, r.dir, t + 1);
        BM_CHECK(wavchk_open(&w, path));
        BM_CHECK_EQ_U(w.frames, frames);
        wavchk_close(&w);
    }
    v = layout(r.a);
    BM_CHECK_STR(track_state(take_of(v, 1), 0), "failed");
    bm_json_free(v);
    bm_arrange_destroy(r.a);
    r.a = NULL;
    bm_fs_set_fault_hook(NULL, NULL);

    /* With room again, the next daemon builds it. */
    r.a = bm_arrange_create(NULL);
    bm_arrange_update(r.a, &r.st);
    BM_CHECK(settle(r.a, 20));
    BM_CHECK(compare(r.a, r.dir, 1, 3, 10, 0, 40));
    rig_close(&r);
}

BM_TEST(cache_cannot_be_created)
{
    cache_fails(0);
}

BM_TEST(cache_fails_half_way)
{
    cache_fails(12);
}

BM_TEST(nearly_full_disk)
{
    rig r;
    /* more free space asked for than any disk has */
    const bm_arrange_config cfg = { .live_ms = 20, .min_free_bytes = UINT64_MAX };
    BM_REQUIRE(rig_open(&r, &cfg));
    BM_REQUIRE(alw_make_take(r.dir, 100000, 3));
    bm_arrange_update(r.a, &r.st);
    BM_CHECK(settle(r.a, 10));
    bm_json *v = layout(r.a);
    BM_CHECK_STR(track_state(take_of(v, 1), 0), "failed");
    bm_json_free(v);
    BM_CHECK(bm_fs_stat(r.cache, NULL) == BM_ERR_NOT_FOUND);
    rig_close(&r);
}

/* ---- automation ----------------------------------------------------------------------- */

BM_TEST(automation_while_recording_and_after)
{
    rig r;
    BM_REQUIRE(rig_open(&r, NULL));
    BM_REQUIRE(alw_make_take(r.dir, 48000 * 4, 1));
    /* the take is complete in the files, but still has its marker */
    char marker[BM_PATH_LEN];
    bm_path_join(marker, sizeof marker, r.dir, "RECORDING");
    BM_CHECK_EQ_I(bm_fs_write_atomic(marker, "x\n", 2), BM_OK);
    autolog_writer *w = malloc(sizeof *w);
    BM_REQUIRE(w && alw_open(w, r.dir, 48000, NULL, 0));
    bm_auto_event e = { 0, 2, BM_STRIP_TRACK, BM_PARAM_GAIN, BM_AUTO_KEYFRAME, 0, -10.0f, 0 };
    alw_put(w, &e);
    e = (bm_auto_event){ 0, 0, BM_STRIP_MASTER, BM_PARAM_MUTE, BM_AUTO_KEYFRAME, 0, 0.0f, 0 };
    alw_put(w, &e);
    alw_flush(w);
    r.st.recording_take = 1;
    bm_arrange_update(r.a, &r.st);
    bm_sleep_ns(300 * 1000000ull);

    bm_arrange_query *q = calloc(1, sizeof *q);
    BM_REQUIRE(q != NULL);
    q->type = BM_ARRANGE_AUTO;
    q->take = 1;
    q->k = 8;
    q->n_cols = 200;
    q->n_list = 2;
    q->lane[0] = (bm_arrange_lane){ BM_STRIP_TRACK, BM_PARAM_GAIN, 2, 0 };
    q->lane[1] = (bm_arrange_lane){ BM_STRIP_BUS, BM_PARAM_GAIN, 1, 0 };
    bm_arrange_reply rep;
    bool live_seen = false;
    for (uint32_t n = 1; n <= 5; n++) {
        for (uint32_t i = 0; i < 40; i++) {
            e = (bm_auto_event){ (n * 40 + i) * 100, 2, BM_STRIP_TRACK, BM_PARAM_GAIN, 0, 0, -(float)i / 2.0f, 0 };
            alw_put(w, &e);
        }
        alw_flush(w);
        for (int tries = 0; tries < 200; tries++) {
            uint32_t events = 0;
            BM_REQUIRE(ask(r.a, q, &rep));
            BM_CHECK_EQ_I(rep.status, 200);
            if (rep.status == 200 && rep.len >= 48) {
                BM_CHECK(memcmp(rep.body, "BMAR", 4) == 0);
                events = wavchk_le32(rep.body + 32 + 4);
                BM_CHECK_EQ_I(rep.body[32 + 16 + events * 16], 0);   /* the second lane: none */
            }
            free(rep.body);
            if (events == n * 40) {
                live_seen = true;
                break;
            }
            BM_CHECK(events < n * 40);
            bm_sleep_ns(10 * 1000000ull);
        }
    }
    BM_CHECK(live_seen);
    /* the take ends; the log's last change is at its last event */
    BM_CHECK(alw_close(w));
    free(w);
    BM_CHECK_EQ_I(bm_fs_remove(marker), BM_OK);
    r.st.recording_take = 0;
    bm_arrange_update(r.a, &r.st);
    BM_CHECK(settle(r.a, 20));
    bm_json *v = layout(r.a);
    const bm_json *t = take_of(v, 1);
    BM_CHECK_STR(bm_json_str(bm_json_get(t, "auto"), "?"), "ready");
    const bm_json *lanes = bm_json_get(t, "lanes");
    BM_CHECK_EQ_U(bm_json_len(lanes), 2);
    BM_CHECK_STR(bm_json_str(bm_json_get(bm_json_at(lanes, 0), "p"), "?"), "gain");
    BM_CHECK_NEAR(bm_json_num(bm_json_get(bm_json_at(lanes, 0), "n"), 0), 200, 0);
    BM_CHECK_STR(bm_json_str(bm_json_get(bm_json_at(lanes, 1), "t"), "?"), "master");
    bm_json_free(v);
    free(q);
    rig_close(&r);
}

BM_TEST(life_cycle)
{
    bm_arrange *a = bm_arrange_create(NULL);
    BM_REQUIRE(a != NULL);
    BM_CHECK_EQ_U(bm_arrange_revision(a), 1);
    bm_json *v = layout(a);
    BM_CHECK_EQ_U(bm_json_len(bm_json_get(v, "takes")), 0);
    bm_json_free(v);
    bm_arrange_state st = { .session_dir = "/nonexistent/breadmix", .sample_rate = 48000 };
    bm_arrange_update(a, &st);
    bm_arrange_update(a, &st);
    BM_CHECK(settle(a, 5));
    /* a query queue that nobody empties is bounded; destroying with answers
     * waiting is fine */
    bm_arrange_query *q = calloc(1, sizeof *q);
    BM_REQUIRE(q != NULL);
    q->type = BM_ARRANGE_LAYOUT;
    for (int i = 0; i < 1000; i++) bm_arrange_submit(a, q);
    free(q);
    bm_arrange_destroy(a);
    bm_arrange_destroy(NULL);
}

BM_TEST_MAIN("arrange", BM_CASE(life_cycle), BM_CASE(follows_a_recording), BM_CASE(rebuilds_what_is_missing),
             BM_CASE(older_takes_wait_for_the_recording), BM_CASE(after_a_crash),
             BM_CASE(cache_cannot_be_created), BM_CASE(cache_fails_half_way),
             BM_CASE(nearly_full_disk), BM_CASE(automation_while_recording_and_after))
