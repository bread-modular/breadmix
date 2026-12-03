/*
 * Unit tests for the automation log as playback reads it (bm_replay_log in
 * bm_playback.h): the state at a frame against a brute-force scan of the
 * same events, how much of the log a seek reads, and the events that follow.
 *
 * The logs are made by the test writer of test_playback_util.h from
 * docs/SESSION_FORMAT.md, section 6.
 */
#include "bm_test.h"
#include "bm_test_util.h"
#include "test_playback_util.h"

#define RATE 48000u

typedef struct param_def {
    bm_strip_kind kind;
    uint32_t      id;
    bm_param      param;
    uint32_t      bus_id;
} param_def;

/* The parameters of a session with `tracks` tracks and two buses. */
static int make_params(param_def *out, int max, uint32_t tracks)
{
    int n = 0;
    static const bm_param tp[] = { BM_PARAM_GAIN, BM_PARAM_PAN, BM_PARAM_MUTE, BM_PARAM_SOLO };
    for (uint32_t t = 0; t < tracks; t++) {
        for (int k = 0; k < 4 && n < max; k++) out[n++] = (param_def){ BM_STRIP_TRACK, 10 + t, tp[k], 0 };
        for (uint32_t b = 1; b <= 2 && n < max; b++)
            out[n++] = (param_def){ BM_STRIP_TRACK, 10 + t, BM_PARAM_SEND, b };
    }
    for (uint32_t b = 1; b <= 2; b++)
        for (int k = 0; k < 4 && n < max; k++) out[n++] = (param_def){ BM_STRIP_BUS, b, tp[k], 0 };
    if (n < max) out[n++] = (param_def){ BM_STRIP_MASTER, 0, BM_PARAM_GAIN, 0 };
    if (n < max) out[n++] = (param_def){ BM_STRIP_MASTER, 0, BM_PARAM_MUTE, 0 };
    return n;
}

static int cmp_u64(const void *a, const void *b)
{
    const uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

typedef struct made_log {
    bm_auto_event *ev;       /* every record, in file order */
    uint16_t      *pidx;     /* which parameter each one sets */
    uint64_t       n;
    uint64_t       max_between_keys;   /* most records from one key frame group to the next */
} made_log;

/*
 * Writes a log of `frames` frames: a key frame group at 0 and then every
 * `interval` frames (none when interval is 0, apart from the one at 0 if
 * `key_at_zero`), and between them `events` random changes at random frames.
 * Keeps a copy of every record for the reference.
 */
static bool make_log(const char *dir, made_log *m, uint64_t frames, uint32_t interval,
                     bool key_at_zero, uint64_t events, const param_def *params, int n_params,
                     uint64_t seed)
{
    memset(m, 0, sizeof *m);
    pbt_rng rng = { seed };

    /* the frames of the changes, sorted */
    uint64_t *at = malloc((size_t)(events + 1) * sizeof *at);
    if (!at) return false;
    for (uint64_t i = 0; i < events; i++) at[i] = pbt_below(&rng, frames);
    qsort(at, (size_t)events, sizeof *at, cmp_u64);

    const uint64_t groups = interval ? frames / interval + 1 : (key_at_zero ? 1 : 0);
    const uint64_t cap = events + groups * (uint64_t)n_params + 8;
    m->ev = calloc((size_t)cap, sizeof *m->ev);
    m->pidx = calloc((size_t)cap, sizeof *m->pidx);
    float *cur = calloc((size_t)n_params, sizeof *cur);
    pbt_log log;
    if (!m->ev || !m->pidx || !cur || !pbt_log_create(&log, dir, 1, RATE, interval)) {
        free(at);
        free(cur);
        return false;
    }
    for (int p = 0; p < n_params; p++) cur[p] = -(float)(p % 40);

    uint64_t next_key = key_at_zero || interval ? 0 : UINT64_MAX;
    uint64_t since_key = 0;
    for (uint64_t i = 0; i <= events; i++) {
        const uint64_t frame = i < events ? at[i] : frames;
        /* key frame groups that are due before this change */
        while (next_key != UINT64_MAX && next_key <= frame && next_key < frames) {
            if (since_key > m->max_between_keys) m->max_between_keys = since_key;
            since_key = 0;
            for (int p = 0; p < n_params; p++) {
                m->pidx[m->n] = (uint16_t)p;
                bm_auto_event *e = &m->ev[m->n++];
                e->frame = next_key;
                e->strip_kind = (uint8_t)params[p].kind;
                e->strip_id = params[p].id;
                e->param = (uint8_t)params[p].param;
                e->bus_id = params[p].bus_id;
                e->value = cur[p];
                e->flags = BM_AUTO_VALID | BM_AUTO_KEYFRAME;
                pbt_log_put(&log, e);
                since_key++;
            }
            next_key = interval ? next_key + interval : UINT64_MAX;
        }
        if (i == events) break;
        const int p = (int)pbt_below(&rng, (uint64_t)n_params);
        cur[p] = (float)pbt_below(&rng, 7200) / 100.0f - 60.0f;
        m->pidx[m->n] = (uint16_t)p;
        bm_auto_event *e = &m->ev[m->n++];
        e->frame = frame;
        e->strip_kind = (uint8_t)params[p].kind;
        e->strip_id = params[p].id;
        e->param = (uint8_t)params[p].param;
        e->bus_id = params[p].bus_id;
        e->value = cur[p];
        e->flags = BM_AUTO_VALID;
        pbt_log_put(&log, e);
        since_key++;
    }
    if (since_key > m->max_between_keys) m->max_between_keys = since_key;
    free(at);
    free(cur);
    return pbt_log_close(&log);
}

/* The state at `frame` by reading every record from the first. */
typedef struct ref_state {
    float val[512];
    bool  set[512];
    int   n_set;
} ref_state;

static void brute_state(const made_log *m, bm_frames_t frame, ref_state *s)
{
    memset(s, 0, sizeof *s);
    for (uint64_t i = 0; i < m->n && m->ev[i].frame <= frame; i++) {
        const uint16_t p = m->pidx[i];
        if (!s->set[p]) s->n_set++;
        s->set[p] = true;
        s->val[p] = m->ev[i].value;
    }
}

/* Compares a seek's answer with the reference; returns the differences. */
static int compare_state(const bm_auto_event *got, int n, const ref_state *want,
                         const param_def *params, int np, bm_frames_t frame)
{
    int bad = 0;
    if (n != want->n_set) bad++;
    bool seen[512] = { false };
    for (int i = 0; i < n; i++) {
        int k = -1;
        for (int p = 0; p < np; p++)
            if ((uint8_t)params[p].kind == got[i].strip_kind && params[p].id == got[i].strip_id &&
                (uint8_t)params[p].param == got[i].param && params[p].bus_id == got[i].bus_id)
                k = p;
        if (k < 0 || !want->set[k] || want->val[k] != got[i].value || seen[k]) bad++;
        if (k >= 0) seen[k] = true;                        /* no parameter twice */
        if (got[i].frame != frame || got[i].flags != BM_AUTO_VALID) bad++;
    }
    return bad;
}

/* The events after `frame`, key frames left out, against the log's copy. */
static int compare_following(bm_replay_log *log, const made_log *m, bm_frames_t frame, int limit)
{
    int bad = 0, seen = 0;
    uint64_t i = 0;
    while (i < m->n && m->ev[i].frame <= frame) i++;
    for (; i < m->n && seen < limit; i++) {
        if (m->ev[i].flags & BM_AUTO_KEYFRAME) continue;
        bm_auto_event ev;
        if (bm_replay_log_peek(log, &ev) != BM_OK) return bad + 1;
        if (ev.frame != m->ev[i].frame || ev.value != m->ev[i].value ||
            ev.strip_id != m->ev[i].strip_id || ev.param != m->ev[i].param ||
            ev.bus_id != m->ev[i].bus_id || ev.strip_kind != m->ev[i].strip_kind)
            bad++;
        bm_replay_log_advance(log);
        seen++;
    }
    if (i == m->n && bm_replay_log_peek(log, NULL) != BM_ERR_NOT_FOUND) bad++;
    return bad;
}

static ref_state g_want;
static bm_auto_event g_got[PBT_MAX_PARAMS];

BM_TEST(state_matches_a_scan_from_the_start)
{
    char dir[BM_PATH_LEN];
    BM_REQUIRE(bm_test_tmpdir(dir, sizeof dir, "pblog"));
    param_def params[256];
    const int np = make_params(params, 256, 16);
    BM_CHECK_EQ_I(np, 16 * 6 + 8 + 2);

    /* Twenty minutes with a key frame a minute and 200 000 changes. */
    const uint64_t frames = 20ull * 60 * RATE;
    made_log m;
    BM_REQUIRE(make_log(dir, &m, frames, 60 * RATE, true, 200000, params, np, 11));

    bm_replay_log *log = NULL;
    BM_REQUIRE(bm_replay_log_open(&log, dir) == BM_OK);
    BM_CHECK_EQ_U(bm_replay_log_records(log), m.n);
    BM_CHECK_EQ_U(bm_replay_log_interval(log), 60 * RATE);

    pbt_rng rng = { 5 };
    int bad = 0, bad_next = 0;
    uint64_t worst = 0;
    for (int k = 0; k < 400; k++) {
        bm_frames_t f;
        if (k == 0) f = 0;
        else if (k == 1) f = frames - 1;
        else if (k == 2) f = frames + 12345;          /* beyond the end */
        else if (k < 40) f = (uint64_t)(k / 2) * 60 * RATE - (k & 1);   /* on and before a key frame */
        else if (k < 80) f = m.ev[pbt_below(&rng, m.n)].frame;          /* exactly on an event */
        else f = pbt_below(&rng, frames);
        bm_replay_seek_info info;
        int n = bm_replay_log_seek(log, f, g_got, PBT_MAX_PARAMS, &info);
        brute_state(&m, f, &g_want);
        bad += compare_state(g_got, n, &g_want, params, np, f);
        bad_next += compare_following(log, &m, f, 50);
        if (info.scanned > worst) worst = info.scanned;
        if (!info.from_keyframe) bad++;
    }
    BM_CHECK_EQ_I(bad, 0);
    BM_CHECK_EQ_I(bad_next, 0);
    /* A seek reads the minute before the frame to find its key frame (that
     * can touch three key frame periods) and then from the key frame to the
     * frame to build the state: never the take. */
    BM_CHECK(worst <= 3 * m.max_between_keys + 4);
    BM_CHECK(worst < m.n / 4);

    bm_replay_log_close(log);
    free(m.ev);
    free(m.pidx);
    bm_test_rmtree(dir);
}

BM_TEST(seek_cost_does_not_grow_with_the_take)
{
    char dir[BM_PATH_LEN];
    BM_REQUIRE(bm_test_tmpdir(dir, sizeof dir, "pblog"));
    param_def params[256];
    const int np = make_params(params, 256, 16);

    /* Eight hours, a key frame a minute, 1.5 million changes: 37 MB. */
    const uint64_t frames = 8ull * 3600 * RATE;
    made_log m;
    BM_REQUIRE(make_log(dir, &m, frames, 60 * RATE, true, 1500000, params, np, 23));
    bm_replay_log *log = NULL;
    BM_REQUIRE(bm_replay_log_open(&log, dir) == BM_OK);

    pbt_rng rng = { 9 };
    int bad = 0;
    uint64_t worst = 0, worst_probes = 0;
    const uint64_t t0 = bm_time_ns();
    const int seeks = 300;
    for (int k = 0; k < seeks; k++) {
        const bm_frames_t f = pbt_below(&rng, frames);
        bm_replay_seek_info info;
        int n = bm_replay_log_seek(log, f, g_got, PBT_MAX_PARAMS, &info);
        if (k % 10 == 0) {                 /* the reference is the slow part */
            brute_state(&m, f, &g_want);
            bad += compare_state(g_got, n, &g_want, params, np, f);
        }
        if (info.scanned > worst) worst = info.scanned;
        if (info.probes > worst_probes) worst_probes = info.probes;
    }
    const double us = (double)(bm_time_ns() - t0) / 1000.0 / seeks;
    BM_CHECK_EQ_I(bad, 0);
    BM_CHECK(worst <= 3 * m.max_between_keys + 4);
    BM_CHECK(worst_probes <= 3 * 24);       /* three bisections of 2^21 records */
    printf("   log of %llu records (%.1f MB): a seek reads at most %llu records and %llu probes, "
           "%.0f us on average\n",
           (unsigned long long)m.n, (double)m.n * 24.0 / 1e6, (unsigned long long)worst,
           (unsigned long long)worst_probes, us);

    bm_replay_log_close(log);
    free(m.ev);
    free(m.pidx);
    bm_test_rmtree(dir);
}

BM_TEST(logs_without_their_key_frames)
{
    char dir[BM_PATH_LEN];
    param_def params[64];
    const int np = make_params(params, 64, 4);
    const uint64_t frames = 10ull * 60 * RATE;
    pbt_rng rng = { 3 };

    /* Only the key frame at 0 (the header promises one a minute); none at
     * all; and a header that names no interval. */
    for (int variant = 0; variant < 3; variant++) {
        BM_REQUIRE(bm_test_tmpdir(dir, sizeof dir, "pblog"));
        made_log m;
        BM_REQUIRE(make_log(dir, &m, frames, 0, variant != 1, 20000, params, np, 40 + (uint64_t)variant));
        if (variant < 2) {
            /* say "once a minute" in the header all the same */
            char path[BM_PATH_LEN];
            bm_file *f = NULL;
            uint8_t iv[4];
            pbt_put32(iv, 60 * RATE);
            BM_REQUIRE(bm_path_join(path, sizeof path, dir, "automation.bmal"));
            BM_REQUIRE(bm_file_open(&f, path, BM_FILE_READ | BM_FILE_WRITE) == BM_OK);
            BM_CHECK_EQ_I(bm_file_pwrite(f, iv, 4, 20), BM_OK);
            bm_file_close(f);
        }
        bm_replay_log *log = NULL;
        BM_REQUIRE(bm_replay_log_open(&log, dir) == BM_OK);
        int bad = 0;
        for (int k = 0; k < 60; k++) {
            const bm_frames_t f = k == 0 ? 0 : pbt_below(&rng, frames + 1000);
            bm_replay_seek_info info;
            int n = bm_replay_log_seek(log, f, g_got, PBT_MAX_PARAMS, &info);
            brute_state(&m, f, &g_want);
            bad += compare_state(g_got, n, &g_want, params, np, f);
            bad += compare_following(log, &m, f, 20);
            if (variant == 1 && info.from_keyframe) bad++;
        }
        BM_CHECK_EQ_I(bad, 0);
        bm_replay_log_close(log);
        free(m.ev);
        free(m.pidx);
        bm_test_rmtree(dir);
    }
}

/* A writer that died in the middle of a key frame group: the group is not
 * one (SESSION_FORMAT.md 6.2), the state comes from the one before it. */
BM_TEST(a_last_key_frame_group_cut_short)
{
    char dir[BM_PATH_LEN];
    BM_REQUIRE(bm_test_tmpdir(dir, sizeof dir, "pblog"));
    const uint32_t iv = 60 * RATE;
    enum { NP = 6 };
    pbt_log w;
    BM_REQUIRE(pbt_log_create(&w, dir, 1, RATE, iv));
    float value[NP];
    for (int g = 0; g < 3; g++) {
        /* group g (the third one short), then every fader moves */
        const int members = g == 2 ? 3 : NP;
        for (int i = 0; i < members; i++) {
            if (g == 0) value[i] = -10.0f - (float)i;
            pbt_log_event(&w, (bm_frames_t)g * iv, BM_STRIP_TRACK, (uint32_t)i + 1, BM_PARAM_GAIN, 0,
                          value[i], true);
        }
        if (g == 2) break;
        for (int i = 0; i < NP; i++) {
            value[i] = (float)(g * 10 + i);
            pbt_log_event(&w, (bm_frames_t)g * iv + 1000u * (uint32_t)(i + 1), BM_STRIP_TRACK,
                          (uint32_t)i + 1, BM_PARAM_GAIN, 0, value[i], false);
        }
    }
    BM_REQUIRE(pbt_log_close(&w));

    bm_replay_log *log = NULL;
    BM_REQUIRE(bm_replay_log_open(&log, dir) == BM_OK);
    const bm_frames_t at[] = { 2ull * iv, 2ull * iv + 5, 3ull * iv + 77, 2ull * iv - 1 };
    for (size_t k = 0; k < sizeof at / sizeof at[0]; k++) {
        bm_replay_seek_info info;
        int n = bm_replay_log_seek(log, at[k], g_got, PBT_MAX_PARAMS, &info);
        BM_CHECK_EQ_I(n, NP);
        BM_CHECK(info.from_keyframe);
        int seen = 0;
        for (int i = 0; i < n; i++) {
            const uint32_t id = g_got[i].strip_id;
            if (id >= 1 && id <= NP && g_got[i].value == value[id - 1]) seen++;
        }
        BM_CHECK_EQ_I(seen, NP);
        /* nothing follows: the short group is no change either */
        BM_CHECK_EQ_I(bm_replay_log_peek(log, NULL), BM_ERR_NOT_FOUND);
    }
    bm_replay_log_close(log);
    bm_test_rmtree(dir);
}

BM_TEST(small_and_damaged_logs)
{
    char dir[BM_PATH_LEN], path[BM_PATH_LEN];
    BM_REQUIRE(bm_test_tmpdir(dir, sizeof dir, "pblog"));
    BM_REQUIRE(bm_path_join(path, sizeof path, dir, "automation.bmal"));
    bm_replay_log *log = NULL;

    BM_CHECK_EQ_I(bm_replay_log_open(&log, dir), BM_ERR_NOT_FOUND);
    BM_CHECK(log == NULL);

    /* A header and nothing else. */
    pbt_log w;
    BM_REQUIRE(pbt_log_create(&w, dir, 1, RATE, 60 * RATE));
    BM_REQUIRE(pbt_log_close(&w));
    BM_REQUIRE(bm_replay_log_open(&log, dir) == BM_OK);
    BM_CHECK_EQ_U(bm_replay_log_records(log), 0);
    BM_CHECK_EQ_I(bm_replay_log_seek(log, 1000, g_got, PBT_MAX_PARAMS, NULL), 0);
    BM_CHECK_EQ_I(bm_replay_log_peek(log, NULL), BM_ERR_NOT_FOUND);
    bm_replay_log_close(log);

    /* Records, then a tail that grew but was never written (zeros), then
     * half a record: the log ends before them. */
    BM_REQUIRE(pbt_log_create(&w, dir, 1, RATE, 60 * RATE));
    pbt_log_event(&w, 0, BM_STRIP_TRACK, 3, BM_PARAM_GAIN, 0, -6.0f, true);
    pbt_log_event(&w, 0, BM_STRIP_MASTER, 0, BM_PARAM_GAIN, 0, 0.0f, true);
    pbt_log_event(&w, 100, BM_STRIP_TRACK, 3, BM_PARAM_GAIN, 0, -9.0f, false);
    pbt_log_event(&w, 100, BM_STRIP_TRACK, 3, BM_PARAM_GAIN, 0, -12.0f, false);
    pbt_log_event(&w, 500, BM_STRIP_TRACK, 3, BM_PARAM_SEND, 7, -20.0f, false);
    BM_REQUIRE(pbt_log_close(&w));
    bm_file *f = NULL;
    BM_REQUIRE(bm_file_open(&f, path, BM_FILE_READ | BM_FILE_WRITE) == BM_OK);
    BM_CHECK_EQ_I(bm_file_truncate(f, 64 + 5 * 24 + 3 * 24 + 11), BM_OK);
    bm_file_close(f);
    BM_REQUIRE(bm_replay_log_open(&log, dir) == BM_OK);
    BM_CHECK_EQ_U(bm_replay_log_records(log), 5);

    /* Two changes on one frame: the later one counts.  A parameter that has
     * no record before the frame is not in the state. */
    int n = bm_replay_log_seek(log, 100, g_got, PBT_MAX_PARAMS, NULL);
    BM_REQUIRE(n == 2);
    BM_CHECK_EQ_U(g_got[0].strip_id, 3);
    BM_CHECK_NEAR(g_got[0].value, -12.0, 0);
    BM_CHECK_EQ_U(g_got[1].strip_kind, BM_STRIP_MASTER);
    bm_auto_event ev;
    BM_REQUIRE(bm_replay_log_peek(log, &ev) == BM_OK);
    BM_CHECK_EQ_U(ev.frame, 500);
    BM_CHECK_EQ_U(ev.bus_id, 7);
    BM_CHECK_EQ_I(bm_replay_log_peek(log, &ev), BM_OK);      /* peeking twice: the same */
    BM_CHECK_EQ_U(ev.frame, 500);
    bm_replay_log_advance(log);
    BM_CHECK_EQ_I(bm_replay_log_peek(log, &ev), BM_ERR_NOT_FOUND);

    /* Before the frame of the second change: the key frame's value; `max`
     * limits the answer. */
    n = bm_replay_log_seek(log, 99, g_got, PBT_MAX_PARAMS, NULL);
    BM_REQUIRE(n == 2);
    BM_CHECK_NEAR(g_got[0].value, -6.0, 0);
    BM_CHECK_EQ_I(bm_replay_log_seek(log, 99, g_got, 1, NULL), 1);
    BM_CHECK_EQ_I(bm_replay_log_seek(log, 600, g_got, PBT_MAX_PARAMS, NULL), 3);
    bm_replay_log_close(log);

    /* Not a log; a log of a later format. */
    BM_REQUIRE(bm_fs_write_atomic(path, "RIFFxxxxWAVE", 12) == BM_OK);
    BM_CHECK_EQ_I(bm_replay_log_open(&log, dir), BM_ERR_FORMAT);
    BM_REQUIRE(pbt_log_create(&w, dir, 1, RATE, 60 * RATE));
    pbt_put32(w.buf + 4, 2);
    BM_REQUIRE(pbt_log_close(&w));
    BM_CHECK_EQ_I(bm_replay_log_open(&log, dir), BM_ERR_FORMAT);

    /* A later minor layout with a longer header and longer records is read
     * through the sizes the header gives. */
    BM_REQUIRE(pbt_log_create(&w, dir, 1, RATE, 60 * RATE));
    pbt_put32(w.buf + 8, 80);
    pbt_put32(w.buf + 12, 32);
    BM_REQUIRE(pbt_log_close(&w));
    BM_REQUIRE(bm_file_open(&f, path, BM_FILE_READ | BM_FILE_WRITE) == BM_OK);
    uint8_t rec[32];
    for (int i = 0; i < 3; i++) {
        memset(rec, 0xEE, sizeof rec);
        pbt_put64(rec, (uint64_t)i * 10);
        pbt_put32(rec + 8, 3);
        rec[12] = BM_STRIP_TRACK;
        rec[13] = BM_PARAM_GAIN;
        rec[14] = BM_AUTO_VALID;
        float v = -(float)i;
        uint32_t bits;
        memcpy(&bits, &v, 4);
        pbt_put32(rec + 16, bits);
        pbt_put32(rec + 20, 0);
        BM_CHECK_EQ_I(bm_file_pwrite(f, rec, sizeof rec, 80 + (uint64_t)i * 32), BM_OK);
    }
    bm_file_close(f);
    BM_REQUIRE(bm_replay_log_open(&log, dir) == BM_OK);
    BM_CHECK_EQ_U(bm_replay_log_records(log), 3);
    BM_CHECK_EQ_I(bm_replay_log_seek(log, 10, g_got, PBT_MAX_PARAMS, NULL), 1);
    BM_CHECK_NEAR(g_got[0].value, -1.0, 0);
    bm_replay_log_close(log);

    bm_test_rmtree(dir);
}

BM_TEST_MAIN("pb-log", BM_CASE(state_matches_a_scan_from_the_start),
             BM_CASE(seek_cost_does_not_grow_with_the_take),
             BM_CASE(logs_without_their_key_frames),
             BM_CASE(a_last_key_frame_group_cut_short), BM_CASE(small_and_damaged_logs))
