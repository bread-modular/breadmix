/*
 * test_arrange_auto.c - range queries on automation logs against a
 * brute-force walk over the same events: finished logs, growing logs (with
 * a half-written record at the end), damaged ones, and a reader and a
 * writer at the same time.
 */
#include "bm_test.h"
#include "bm_test_util.h"
#include "test_arrange_util.h"

#include "../src/arrange/autoindex.h"

#include <stdatomic.h>

#define RATE  48000u
#define KEY   (60u * RATE)

static uint32_t rnd_state = 99;
static uint32_t rnd(void)
{
    rnd_state ^= rnd_state << 13;
    rnd_state ^= rnd_state >> 17;
    rnd_state ^= rnd_state << 5;
    return rnd_state;
}

/* What the log of one test holds, also kept here. */
typedef struct script {
    bm_auto_event *ev;
    uint32_t n;
    bm_ai_lane lanes[16];
    float      now[16];
    uint32_t   n_lanes;
} script;

static bm_auto_event event_of(const bm_ai_lane *l, uint64_t frame, float v, uint8_t flags)
{
    bm_auto_event e = { frame, l->id, l->kind, l->param, flags, 0, v, l->bus };
    return e;
}

/*
 * 12 lanes: some sweep all the time, some move now and then, some never
 * (key frames only).  `frames` long, in blocks of 256.
 */
static void make_script(script *s, uint64_t frames, uint32_t max_events)
{
    static const bm_ai_lane L[12] = {
        { BM_STRIP_TRACK, BM_PARAM_GAIN, 3, 0 },  { BM_STRIP_TRACK, BM_PARAM_SEND, 3, 1 },
        { BM_STRIP_TRACK, BM_PARAM_SEND, 3, 2 },  { BM_STRIP_TRACK, BM_PARAM_MUTE, 3, 0 },
        { BM_STRIP_TRACK, BM_PARAM_GAIN, 4, 0 },  { BM_STRIP_TRACK, BM_PARAM_PAN, 4, 0 },
        { BM_STRIP_TRACK, BM_PARAM_SOLO, 9, 0 },  { BM_STRIP_BUS, BM_PARAM_GAIN, 1, 0 },
        { BM_STRIP_BUS, BM_PARAM_MUTE, 2, 0 },    { BM_STRIP_MASTER, BM_PARAM_GAIN, 0, 0 },
        { BM_STRIP_MASTER, BM_PARAM_MUTE, 0, 0 }, { BM_STRIP_TRACK, BM_PARAM_GAIN, 12, 0 },
    };
    memset(s, 0, sizeof *s);
    s->ev = malloc(max_events * sizeof *s->ev);
    s->n_lanes = 12;
    memcpy(s->lanes, L, sizeof L);
    for (uint32_t i = 0; i < s->n_lanes; i++) s->now[i] = -12.0f + (float)i;
    uint64_t next_key = 0;
    for (uint64_t f = 0; f < frames && s->n + 64 < max_events; f += 256) {
        while (f >= next_key) {
            for (uint32_t i = 0; i < s->n_lanes; i++)
                s->ev[s->n++] = event_of(&s->lanes[i], next_key, s->now[i], BM_AUTO_KEYFRAME);
            next_key += KEY;
        }
        for (uint32_t i = 0; i < s->n_lanes; i++) {
            /* lanes 0,1: every block or so; 2,4: now and then; 11 in one burst */
            const uint32_t odds = i < 2 ? 2 : i == 4 ? 40 : i == 11 ? (f > frames / 3 && f < frames / 2 ? 1 : 0)
                                                                    : i < 8 ? 3000 : 0;
            if (!odds || rnd() % odds) continue;
            float v = L[i].param == BM_PARAM_MUTE || L[i].param == BM_PARAM_SOLO
                          ? (float)(rnd() & 1u) : -60.0f + (float)(rnd() % 720) / 10.0f;
            s->now[i] = v;
            s->ev[s->n++] = event_of(&s->lanes[i], f, v, 0);
            if (rnd() % 50 == 0)                           /* twice in a block */
                s->ev[s->n++] = event_of(&s->lanes[i], f, s->now[i] = v + 0.5f, 0);
        }
    }
}

static int32_t lane_at(const script *s, const bm_auto_event *e)
{
    for (uint32_t i = 0; i < s->n_lanes; i++)
        if (s->lanes[i].kind == e->strip_kind && s->lanes[i].param == e->param &&
            s->lanes[i].id == e->strip_id && s->lanes[i].bus == e->bus_id)
            return (int32_t)i;
    return -1;
}

static bool same_float(float a, float b)
{
    return a == b || (isnan(a) && isnan(b));
}

/* One lane, one range, by walking over every event there is. */
static bool check_lane(const script *s, uint32_t n_events, uint32_t lane, uint32_t k, uint64_t first,
                       uint32_t n_cols, const bm_ai_result *r)
{
    const uint64_t start = first << k, end = (first + n_cols) << k;
    static bm_ai_col want[BM_AI_MAX_COLS];
    float value = NAN, before = NAN;
    uint64_t changes = 0;
    uint32_t at = 0;
    bool open = false;
    for (uint32_t i = 0; i < n_cols; i++) want[i] = (bm_ai_col){ NAN, NAN, NAN };
    for (uint32_t i = 0; i < n_events; i++) {
        const bm_auto_event *e = &s->ev[i];
        if (lane_at(s, e) != (int32_t)lane) continue;
        if (e->frame >= end) break;
        if (e->frame < start) {
            value = e->value;
            continue;
        }
        if (!open) {
            before = value;
            open = true;
            if (n_cols && !isnan(value)) want[0] = (bm_ai_col){ value, value, value };
            else want[0] = (bm_ai_col){ NAN, NAN, NAN };
        }
        const uint32_t c = (uint32_t)((e->frame >> k) - first);
        for (; at < c; at++) want[at + 1] = (bm_ai_col){ value, value, value };
        if (isnan(want[c].min) || e->value < want[c].min) want[c].min = e->value;
        if (isnan(want[c].max) || e->value > want[c].max) want[c].max = e->value;
        want[c].last = e->value;
        value = e->value;
        if (!(e->flags & BM_AUTO_KEYFRAME)) changes++;
    }
    if (!open) {
        before = value;
        if (n_cols) want[0] = (bm_ai_col){ value, value, value };
    }
    for (; at + 1 < n_cols; at++) want[at + 1] = (bm_ai_col){ value, value, value };

    if (r->mode == BM_AI_COLUMNS) {
        if (r->n != n_cols || !same_float(r->start, before)) return false;
        for (uint32_t i = 0; i < n_cols; i++)
            if (!same_float(want[i].min, r->cols[i].min) || !same_float(want[i].max, r->cols[i].max) ||
                !same_float(want[i].last, r->cols[i].last))
                return false;
        return true;
    }
    if (r->mode != BM_AI_EVENTS || changes > BM_AI_MAX_EVENTS) return r->mode == BM_AI_NONE && n_events == 0;
    /* The events must draw the same curve: replay them into columns. */
    static bm_ai_col got[BM_AI_MAX_COLS];
    float v = r->start;
    uint32_t c = 0;
    for (uint32_t i = 0; i < n_cols; i++) got[i] = (bm_ai_col){ NAN, NAN, NAN };
    got[0] = (bm_ai_col){ v, v, v };
    for (uint32_t i = 0; i < r->n; i++) {
        if (r->events[i].frame < start || r->events[i].frame >= end) return false;
        if (i && r->events[i].frame < r->events[i - 1].frame) return false;
        const uint32_t to = (uint32_t)((r->events[i].frame >> k) - first);
        for (; c < to; c++) got[c + 1] = (bm_ai_col){ v, v, v };
        v = r->events[i].value;
        if (isnan(got[c].min) || v < got[c].min) got[c].min = v;
        if (isnan(got[c].max) || v > got[c].max) got[c].max = v;
        got[c].last = v;
    }
    for (; c + 1 < n_cols; c++) got[c + 1] = (bm_ai_col){ v, v, v };
    for (uint32_t i = 0; i < n_cols; i++)
        if (!same_float(want[i].min, got[i].min) || !same_float(want[i].max, got[i].max) ||
            !same_float(want[i].last, got[i].last))
            return false;
    return true;
}

static void check_queries(const script *s, bm_ai *ai, uint32_t n_events, uint64_t frames, uint32_t rounds,
                          const char *what)
{
    static const uint32_t ks[] = { 0, 4, 8, 11, 14, 17, 20, 24 };
    for (uint32_t round = 0; round < rounds; round++) {
        const uint32_t k = ks[rnd() % BM_ARRAY_LEN(ks)];
        const uint64_t cols = (frames >> k) + 2;
        const uint32_t n = 1 + rnd() % (rnd() % 4 ? 900 : 4096);
        const uint64_t first = rnd() % 3 ? rnd() % cols : 0;
        bm_ai_lane req[16];
        bm_ai_result res[16];
        uint32_t nr = 0;
        uint32_t which[16];
        for (uint32_t i = 0; i < s->n_lanes; i++)
            if (rnd() % 3) {
                which[nr] = i;
                req[nr++] = s->lanes[i];
            }
        if (!nr) continue;
        int rc = bm_ai_query(ai, req, nr, k, first, n, res);
        BM_CHECK_EQ_I(rc, BM_OK);
        if (rc != BM_OK) return;
        for (uint32_t i = 0; i < nr; i++) {
            bm_test_checks_++;
            if (!check_lane(s, n_events, which[i], k, first, n, &res[i])) {
                BM_FAIL_("%s: lane %u (mode %d), k %u, columns %llu + %u, of %u events", what,
                         (unsigned)which[i], (int)res[i].mode, (unsigned)k, (unsigned long long)first,
                         (unsigned)n, (unsigned)n_events);
                bm_ai_result_free(res, nr);
                return;
            }
        }
        bm_ai_result_free(res, nr);
    }
}

static bool write_events(autolog_writer *w, const bm_auto_event *ev, uint32_t from, uint32_t to)
{
    for (uint32_t i = from; i < to; i++)
        if (!alw_put(w, &ev[i])) return false;
    return alw_flush(w);
}

/* ---- the tests ------------------------------------------------------------------ */

BM_TEST(finished_log)
{
    char dir[BM_PATH_LEN];
    script s;
    autolog_writer *w = malloc(sizeof *w);
    BM_REQUIRE(w && bm_test_tmpdir(dir, sizeof dir, "auto"));
    const uint64_t frames = 20ull * 60 * RATE;
    make_script(&s, frames, 400000);
    BM_REQUIRE(alw_open(w, dir, RATE, NULL, 0));
    BM_CHECK(write_events(w, s.ev, 0, s.n));
    BM_CHECK(alw_close(w));
    char path[BM_PATH_LEN];
    bm_path_join(path, sizeof path, dir, "automation.bmal");
    bm_ai *ai;
    BM_REQUIRE(bm_ai_open(&ai, path) == BM_OK);
    while (bm_ai_update(ai, 1 << 20) > 0) {
    }
    BM_CHECK_EQ_U(bm_ai_records(ai), s.n);
    check_queries(&s, ai, s.n, frames, 600, "finished");

    /* what the list says */
    bm_ai_lane_info info[32];
    uint32_t n = bm_ai_lanes(ai, info, 32);
    BM_CHECK_EQ_U(n, s.n_lanes);
    for (uint32_t i = 0; i < n; i++) {
        uint64_t changes = 0;
        for (uint32_t e = 0; e < s.n; e++)
            if (lane_at(&s, &s.ev[e]) == lane_at(&s, &(bm_auto_event){ 0, info[i].lane.id, info[i].lane.kind,
                                                                       info[i].lane.param, 0, 0, 0,
                                                                       info[i].lane.bus }) &&
                !(s.ev[e].flags & BM_AUTO_KEYFRAME))
                changes++;
        BM_CHECK_EQ_U(info[i].changes, changes);
    }
    /* a parameter that is not there */
    const bm_ai_lane none = { BM_STRIP_TRACK, BM_PARAM_GAIN, 777, 0 };
    bm_ai_result r;
    BM_CHECK_EQ_I(bm_ai_query(ai, &none, 1, 10, 0, 10, &r), BM_OK);
    BM_CHECK_EQ_I(r.mode, BM_AI_NONE);
    bm_ai_result_free(&r, 1);
    bm_ai_close(ai);
    free(s.ev);
    free(w);
    bm_test_rmtree(dir);
}

BM_TEST(growing_log)
{
    char dir[BM_PATH_LEN], path[BM_PATH_LEN];
    script s;
    autolog_writer *w = malloc(sizeof *w);
    BM_REQUIRE(w && bm_test_tmpdir(dir, sizeof dir, "auto"));
    const uint64_t frames = 4ull * 60 * RATE;
    make_script(&s, frames, 200000);
    BM_REQUIRE(alw_open(w, dir, RATE, NULL, 0));
    bm_path_join(path, sizeof path, dir, "automation.bmal");
    bm_ai *ai;
    BM_REQUIRE(bm_ai_open(&ai, path) == BM_OK);
    uint32_t done = 0;
    uint32_t queries = 0;
    while (done < s.n) {
        uint32_t to = done + rnd() % 3000;
        if (to > s.n) to = s.n;
        BM_CHECK(write_events(w, s.ev, done, to));
        done = to;
        /* a record of which only a part has reached the file */
        if (rnd() % 3 == 0 && done < s.n) {
            uint8_t half[24] = { 0 };
            alw_encode(half, &s.ev[done]);
            BM_CHECK_EQ_I(bm_file_write(w->f, half, 11), BM_OK);
            while (bm_ai_update(ai, SIZE_MAX) > 0) {
            }
            BM_CHECK_EQ_U(bm_ai_records(ai), done);
            BM_CHECK_EQ_I(bm_file_write(w->f, half + 11, 13), BM_OK);
            done++;
        }
        while (bm_ai_update(ai, rnd() % 2 ? SIZE_MAX : 50000) > 0) {
        }
        BM_CHECK_EQ_U(bm_ai_records(ai), done);
        if (++queries % 4 == 0) check_queries(&s, ai, done, frames, 4, "growing");
    }
    BM_CHECK(alw_close(w));
    check_queries(&s, ai, done, frames, 100, "grown");
    bm_ai_close(ai);
    free(s.ev);
    free(w);
    bm_test_rmtree(dir);
}

BM_TEST(bad_logs)
{
    char dir[BM_PATH_LEN], path[BM_PATH_LEN];
    BM_REQUIRE(bm_test_tmpdir(dir, sizeof dir, "auto"));
    bm_path_join(path, sizeof path, dir, "automation.bmal");
    bm_ai *ai;
    BM_CHECK_EQ_I(bm_ai_open(&ai, path), BM_ERR_NOT_FOUND);
    bm_file *f;
    BM_REQUIRE(bm_file_open(&f, path, BM_FILE_WRITE | BM_FILE_CREATE) == BM_OK);
    BM_CHECK_EQ_I(bm_file_write(f, "BMAL short", 10), BM_OK);
    bm_file_close(f);
    BM_CHECK_EQ_I(bm_ai_open(&ai, path), BM_ERR_FORMAT);

    /* zeros after the last record (a crash), then a frame that goes back */
    autolog_writer *w = malloc(sizeof *w);
    BM_REQUIRE(w && alw_open(w, dir, RATE, NULL, 0));
    const bm_ai_lane g = { BM_STRIP_TRACK, BM_PARAM_GAIN, 1, 0 };
    bm_auto_event e = event_of(&g, 0, -3.0f, BM_AUTO_KEYFRAME);
    alw_put(w, &e);
    e = event_of(&g, 1000, -6.0f, 0);
    alw_put(w, &e);
    alw_flush(w);
    uint8_t zeros[48] = { 0 };
    BM_CHECK_EQ_I(bm_file_write(w->f, zeros, sizeof zeros), BM_OK);
    bm_file_close(w->f);
    free(w);
    BM_REQUIRE(bm_ai_open(&ai, path) == BM_OK);
    BM_CHECK(bm_ai_update(ai, SIZE_MAX) == 2);
    BM_CHECK(bm_ai_update(ai, SIZE_MAX) == 0);
    bm_ai_result r;
    BM_CHECK_EQ_I(bm_ai_query(ai, &g, 1, 0, 0, 2000, &r), BM_OK);
    BM_CHECK_EQ_I(r.mode, BM_AI_EVENTS);
    BM_CHECK_EQ_U(r.n, 1);
    BM_CHECK(r.n == 1 && r.events[0].frame == 1000 && r.events[0].value == -6.0f);
    BM_CHECK(r.start == -3.0f);
    bm_ai_result_free(&r, 1);
    BM_CHECK_EQ_I(bm_ai_query(ai, &g, 0, 0, 0, 10, &r), BM_ERR_INVALID);
    BM_CHECK_EQ_I(bm_ai_query(ai, &g, 1, 31, 0, 10, &r), BM_ERR_INVALID);
    BM_CHECK_EQ_I(bm_ai_query(ai, &g, 1, 0, 0, 5000, &r), BM_ERR_INVALID);
    bm_ai_close(ai);
    bm_test_rmtree(dir);
}

/* ---- one thread updates, another queries (for tsan) ---------------------------------- */

typedef struct pair {
    bm_ai      *ai;
    script     *s;
    atomic_bool done;
    uint32_t    queries;
} pair;

static void query_thread(void *arg)
{
    pair *p = arg;
    while (!atomic_load(&p->done)) {
        bm_ai_lane req[3] = { p->s->lanes[0], p->s->lanes[4], p->s->lanes[9] };
        bm_ai_result res[3];
        if (bm_ai_query(p->ai, req, 3, 12, 0, 2000, res) == BM_OK) {
            bm_ai_result_free(res, 3);
            p->queries++;
        }
    }
}

BM_TEST(read_while_growing)
{
    char dir[BM_PATH_LEN], path[BM_PATH_LEN];
    script s;
    autolog_writer *w = malloc(sizeof *w);
    BM_REQUIRE(w && bm_test_tmpdir(dir, sizeof dir, "auto"));
    make_script(&s, 60ull * RATE, 60000);
    BM_REQUIRE(alw_open(w, dir, RATE, NULL, 0));
    bm_path_join(path, sizeof path, dir, "automation.bmal");
    bm_ai *ai;
    BM_REQUIRE(bm_ai_open(&ai, path) == BM_OK);
    pair p = { ai, &s, false, 0 };
    bm_thread *t = bm_thread_create("query", BM_PRIO_NORMAL, query_thread, &p);
    BM_REQUIRE(t != NULL);
    for (uint32_t done = 0; done < s.n;) {
        uint32_t to = done + 700 < s.n ? done + 700 : s.n;
        BM_CHECK(write_events(w, s.ev, done, to));
        done = to;
        BM_CHECK(bm_ai_update(ai, SIZE_MAX) >= 0);
    }
    atomic_store(&p.done, true);
    bm_thread_join(t);
    BM_CHECK_EQ_U(bm_ai_records(ai), s.n);
    BM_CHECK(p.queries > 0);
    alw_close(w);
    check_queries(&s, ai, s.n, 60ull * RATE, 40, "after");
    bm_ai_close(ai);
    free(s.ev);
    free(w);
    bm_test_rmtree(dir);
}

BM_TEST_MAIN("arr-auto", BM_CASE(finished_log), BM_CASE(growing_log), BM_CASE(bad_logs),
             BM_CASE(read_while_growing))
