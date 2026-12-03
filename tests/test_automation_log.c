/*
 * test_automation_log.c - the writer and the reader of automation.bmal,
 * without an engine: the test plays the audio thread.
 */
#include "bm_test.h"
#include "bm_test_util.h"
#include "test_automation_util.h"

#include "breadmix/bm_recorder.h"

#include <stdatomic.h>

#define RATE 48000u

typedef struct fixture {
    char           dir[512];
    bm_automation *a;
    bm_model       m;
} fixture;

static bool setup(fixture *f, uint32_t tracks, uint32_t queue)
{
    memset(f, 0, sizeof *f);
    bm_log_set_level((bm_log_level)-1);       /* errors are provoked here */
    at_model(&f->m, tracks);
    const bm_automation_config c = { RATE, queue };
    f->a = bm_automation_create(&c);
    return f->a && bm_test_tmpdir(f->dir, sizeof f->dir, "autolog");
}

static void teardown(fixture *f)
{
    bm_automation_destroy(f->a);
    bm_test_rmtree(f->dir);
    bm_log_set_level(BM_LOG_INFO);
}

static void move(fixture *f, bm_frames_t frame, bm_strip_kind kind, uint16_t slot, bm_param p,
                 uint8_t send, float v)
{
    const bm_ctl_msg m = bm_ctl_param(kind, slot, p, send, v, BM_ORIGIN_MIDI);
    bm_automation_rt_capture(f->a, frame, &m);
}

/* Waits until the writer has taken everything from the queue. */
static bool drained(fixture *f)
{
    for (int i = 0; i < 5000 && bm_automation_queue_fill(f->a) > 0.0f; i++) bm_sleep_ns(1000000);
    return bm_automation_queue_fill(f->a) <= 0.0f;
}

/* Key frame size of a model: every automatable parameter. */
static uint64_t n_params(const bm_model *m)
{
    return (uint64_t)m->n_tracks * (4 + m->n_buses) + (uint64_t)m->n_buses * 4 + 2;
}

BM_TEST(file_layout)
{
    fixture f;
    BM_REQUIRE(setup(&f, 2, 0));
    f.m.tracks[1].gain_db = -7.25f;
    f.m.tracks[1].sends[1].level_db = -11.5f;
    f.m.buses[0].solo = true;
    f.m.master.mute = true;
    BM_CHECK_EQ_I(bm_automation_stop(f.a, 0), BM_ERR_STATE);
    BM_REQUIRE(bm_automation_start(f.a, f.dir, &f.m, k_uuid, 1796259301000ll) == BM_OK);
    BM_CHECK_EQ_I(bm_automation_start(f.a, f.dir, &f.m, k_uuid, 0), BM_ERR_STATE);

    /* Header and key frame are in the file when start returns. */
    at_log l;
    BM_REQUIRE(at_log_read(&l, f.dir));
    BM_CHECK_EQ_U(l.rate, RATE);
    BM_CHECK_EQ_U(l.interval, 60 * RATE);
    BM_CHECK(memcmp(l.uuid, k_uuid, 16) == 0);
    BM_CHECK_EQ_I(l.start_ms, 1796259301000ll);
    BM_CHECK_EQ_U(l.n, n_params(&f.m));
    BM_CHECK_EQ_U(l.bad, 0);
    uint32_t found = 0;
    for (uint64_t i = 0; i < l.n; i++) {
        const bm_auto_event *e = &l.ev[i];
        BM_CHECK_EQ_U(e->frame, 0);
        BM_CHECK_EQ_I(e->flags, BM_AUTO_VALID | BM_AUTO_KEYFRAME);
        float want = e->param == BM_PARAM_SEND ? -60.0f : 0.0f;
        if (e->strip_kind == BM_STRIP_TRACK && e->strip_id == f.m.tracks[1].id) {
            if (e->param == BM_PARAM_GAIN) want = -7.25f, found++;
            if (e->param == BM_PARAM_SEND && e->bus_id == f.m.buses[1].id) want = -11.5f, found++;
        }
        if (e->strip_kind == BM_STRIP_BUS && e->strip_id == f.m.buses[0].id &&
            e->param == BM_PARAM_SOLO) want = 1.0f, found++;
        if (e->strip_kind == BM_STRIP_MASTER && e->param == BM_PARAM_MUTE) want = 1.0f, found++;
        BM_CHECK_NEAR(e->value, want, 0);
    }
    BM_CHECK_EQ_U(found, 4);
    at_log_free(&l);

    /* Events, by id; a slot without a strip and a parameter that is not
     * automated leave no trace. */
    move(&f, 256, BM_STRIP_TRACK, f.m.tracks[0].slot, BM_PARAM_GAIN, 0, -3.5f);
    move(&f, 256, BM_STRIP_TRACK, f.m.tracks[0].slot, BM_PARAM_SEND, (uint8_t)f.m.buses[1].slot, -9.0f);
    move(&f, 512, BM_STRIP_BUS, f.m.buses[1].slot, BM_PARAM_PAN, 0, 0.5f);
    move(&f, 768, BM_STRIP_MASTER, 0, BM_PARAM_GAIN, 0, 1.0f);
    move(&f, 768, BM_STRIP_TRACK, 40, BM_PARAM_GAIN, 0, 1.0f);
    move(&f, 768, BM_STRIP_TRACK, f.m.tracks[0].slot, BM_PARAM_TO_MASTER, 0, 1.0f);
    move(&f, 768, BM_STRIP_TRACK, 999, BM_PARAM_GAIN, 0, 1.0f);
    BM_CHECK_EQ_I(bm_automation_stop(f.a, 1024), BM_OK);
    BM_REQUIRE(at_log_read(&l, f.dir));
    BM_CHECK_EQ_U(l.bad, 0);
    BM_REQUIRE(l.n == n_params(&f.m) + 4);
    const bm_auto_event *e = &l.ev[l.n - 4];
    BM_CHECK(e[0].frame == 256 && e[0].strip_id == f.m.tracks[0].id && e[0].param == BM_PARAM_GAIN &&
             e[0].value == -3.5f && e[0].flags == BM_AUTO_VALID);
    BM_CHECK(e[1].frame == 256 && e[1].param == BM_PARAM_SEND && e[1].bus_id == f.m.buses[1].id);
    BM_CHECK(e[2].frame == 512 && e[2].strip_kind == BM_STRIP_BUS &&
             e[2].strip_id == f.m.buses[1].id && e[2].value == 0.5f);
    BM_CHECK(e[3].frame == 768 && e[3].strip_kind == BM_STRIP_MASTER && e[3].strip_id == 0);
    BM_CHECK_EQ_U(bm_automation_dropped(f.a), 0);
    at_log_free(&l);

    /* The directory has a log now: a second take must not overwrite it. */
    BM_CHECK_EQ_I(bm_automation_start(f.a, f.dir, &f.m, k_uuid, 0), BM_ERR_EXISTS);
    teardown(&f);
}

/* Faders that moved between bm_automation_start and the first block. */
BM_TEST(start_values_are_brought_up_to_date)
{
    fixture f;
    BM_REQUIRE(setup(&f, 3, 0));
    BM_REQUIRE(bm_automation_start(f.a, f.dir, &f.m, k_uuid, 0) == BM_OK);
    bm_automation_update_start(f.a, &f.m);                    /* nothing moved */
    f.m.tracks[2].gain_db = -20.0f;
    f.m.buses[0].mute = true;
    bm_automation_update_start(f.a, &f.m);
    move(&f, 256, BM_STRIP_TRACK, f.m.tracks[2].slot, BM_PARAM_GAIN, 0, -19.0f);
    BM_CHECK_EQ_I(bm_automation_stop(f.a, 1024), BM_OK);

    at_log l;
    BM_REQUIRE(at_log_read(&l, f.dir));
    BM_CHECK_EQ_U(l.n, n_params(&f.m) + 3);
    BM_CHECK_EQ_U(l.bad, 0);
    at_log_free(&l);

    bm_autolog *r;
    static bm_auto_event st[BM_AUTOLOG_MAX_STATE];
    BM_REQUIRE(bm_autolog_open(&r, f.dir) == BM_OK);
    const int n = bm_autolog_seek(r, 0, st, BM_AUTOLOG_MAX_STATE);
    BM_CHECK_EQ_I(n, n_params(&f.m));
    int right = 0;
    for (int i = 0; i < n; i++)
        right += (st[i].strip_id == f.m.tracks[2].id && st[i].param == BM_PARAM_GAIN &&
                  st[i].value == -20.0f) ||
                 (st[i].strip_id == f.m.buses[0].id && st[i].param == BM_PARAM_MUTE &&
                  st[i].value == 1.0f);
    BM_CHECK_EQ_I(right, 2);
    bm_autolog_close(r);
    teardown(&f);
}

/* ---- reading and seeking -------------------------------------------------- */

static uint32_t rnd(uint64_t *s)
{
    *s ^= *s << 13;
    *s ^= *s >> 7;
    *s ^= *s << 17;
    return (uint32_t)(*s >> 32);
}

typedef struct truth {
    float v[BM_MAX_TRACKS][2];     /* gain, send to bus 0 */
} truth;

/* An hour with moves at random moments and a 20 minute rest: the state at
 * any frame, and the events after it, must be those of the moves. */
BM_TEST(seek_anywhere)
{
    enum { TRACKS = 5, MOVES = 60000 };
    fixture f;
    BM_REQUIRE(setup(&f, TRACKS, 0));
    BM_REQUIRE(bm_automation_start(f.a, f.dir, &f.m, k_uuid, 0) == BM_OK);
    static struct { bm_frames_t frame; uint8_t t, p; float v; } mv[MOVES];
    uint64_t seed = 42;
    bm_frames_t at = 0;
    const bm_frames_t take = (bm_frames_t)3600 * RATE;
    for (int i = 0; i < MOVES; i++) {
        at += (rnd(&seed) % 8) * 256;
        if (i == MOVES / 2) at += (bm_frames_t)1200 * RATE;
        if (i % 100 == 99) at += 256 * (rnd(&seed) % 400);
        mv[i].frame = at;
        mv[i].t = (uint8_t)(rnd(&seed) % TRACKS);
        mv[i].p = rnd(&seed) & 1;
        mv[i].v = -(float)(rnd(&seed) % 600) / 10.0f;
        BM_REQUIRE(at < take);
        move(&f, at, BM_STRIP_TRACK, f.m.tracks[mv[i].t].slot, mv[i].p ? BM_PARAM_SEND : BM_PARAM_GAIN,
             0, mv[i].v);
        if (i % 20000 == 0) BM_CHECK(drained(&f));
    }
    BM_CHECK_EQ_I(bm_automation_stop(f.a, take), BM_OK);
    BM_CHECK_EQ_U(bm_automation_dropped(f.a), 0);

    /* Key frames at every minute of the hour, all of them complete. */
    at_log l;
    BM_REQUIRE(at_log_read(&l, f.dir));
    BM_CHECK_EQ_U(l.bad, 0);
    uint64_t keys = 0;
    for (uint64_t i = 0; i < l.n; i++) keys += l.ev[i].flags & 1;
    BM_CHECK_EQ_U(keys, 60 * n_params(&f.m));
    BM_CHECK_EQ_U(l.n, keys + MOVES);
    at_log_free(&l);

    bm_autolog *r;
    static bm_auto_event st[BM_AUTOLOG_MAX_STATE];
    BM_REQUIRE(bm_autolog_open(&r, f.dir) == BM_OK);
    BM_CHECK_EQ_U(bm_autolog_sample_rate(r), RATE);
    uint64_t wrong = 0;
    for (int round = 0; round < 400; round++) {
        bm_frames_t to = ((uint64_t)rnd(&seed) * RATE / 1000) % take;
        if (round % 4 == 0) to = mv[rnd(&seed) % MOVES].frame;
        if (round % 4 == 1) to = to / (60 * RATE) * (60 * RATE);
        if (round == 2) to = 0;
        if (round == 3) to = take + 12345;
        truth want;
        for (int t = 0; t < TRACKS; t++) want.v[t][0] = 0.0f, want.v[t][1] = -60.0f;
        int k = 0;
        for (; k < MOVES && mv[k].frame <= to; k++) want.v[mv[k].t][mv[k].p] = mv[k].v;

        const int n = bm_autolog_seek(r, to, st, BM_AUTOLOG_MAX_STATE);
        wrong += n != (int)n_params(&f.m);
        for (int i = 0; i < n; i++) {
            wrong += st[i].frame != to;
            for (int t = 0; t < TRACKS; t++) {
                if (st[i].strip_kind != BM_STRIP_TRACK || st[i].strip_id != f.m.tracks[t].id) continue;
                if (st[i].param == BM_PARAM_GAIN) wrong += st[i].value != want.v[t][0];
                if (st[i].param == BM_PARAM_SEND && st[i].bus_id == f.m.buses[0].id)
                    wrong += st[i].value != want.v[t][1];
            }
        }
        for (int i = 0; i < 300; i++, k++) {
            bm_auto_event e;
            const int rc = bm_autolog_next(r, &e);
            if (k >= MOVES) {
                wrong += rc != BM_ERR_NOT_FOUND;
                break;
            }
            wrong += rc != BM_OK || e.frame != mv[k].frame || e.value != mv[k].v ||
                     e.strip_id != f.m.tracks[mv[k].t].id;
        }
    }
    BM_CHECK_EQ_U(wrong, 0);
    /* A small array gets what fits. */
    BM_CHECK_EQ_I(bm_autolog_seek(r, 0, st, 3), 3);
    BM_CHECK_EQ_I(bm_autolog_seek(r, 0, NULL, 0), 0);
    bm_autolog_close(r);
    teardown(&f);
}

BM_TEST(what_is_not_a_log)
{
    fixture f;
    BM_REQUIRE(setup(&f, 1, 0));
    bm_autolog *r = NULL;
    BM_CHECK_EQ_I(bm_autolog_open(&r, f.dir), BM_ERR_NOT_FOUND);
    char path[600];
    snprintf(path, sizeof path, "%s/automation.bmal", f.dir);
    uint8_t junk[200];
    memset(junk, 0x55, sizeof junk);
    BM_CHECK_EQ_I(bm_fs_write_atomic(path, junk, sizeof junk), BM_OK);
    BM_CHECK_EQ_I(bm_autolog_open(&r, f.dir), BM_ERR_FORMAT);
    BM_CHECK_EQ_I(bm_fs_write_atomic(path, "BMAL", 4), BM_OK);
    BM_CHECK_EQ_I(bm_autolog_open(&r, f.dir), BM_ERR_FORMAT);
    BM_CHECK(r == NULL);
    bm_fs_remove(path);

    /* Half a record and zeros at the end, a hole in the middle: the reader
     * stops where the log stops. */
    BM_REQUIRE(bm_automation_start(f.a, f.dir, &f.m, k_uuid, 0) == BM_OK);
    for (int i = 0; i < 10; i++) move(&f, 256u * (uint32_t)i, BM_STRIP_TRACK, 0, BM_PARAM_GAIN, 0, -(float)i);
    BM_CHECK_EQ_I(bm_automation_stop(f.a, 10000), BM_OK);
    bm_file *w;
    BM_REQUIRE(bm_file_open(&w, path, BM_FILE_READ | BM_FILE_WRITE) == BM_OK);
    const int64_t size = bm_file_size(w);
    bm_file_truncate(w, (uint64_t)size + 24 * 3 + 7);
    BM_REQUIRE(bm_autolog_open(&r, f.dir) == BM_OK);
    BM_CHECK_EQ_I(bm_autolog_seek(r, 0, NULL, 0), 0);
    bm_auto_event e;
    int n = 0;
    while (bm_autolog_next(r, &e) == BM_OK) n++;
    BM_CHECK_EQ_I(n, 9);                                   /* the one at frame 0 is state */
    bm_autolog_close(r);
    memset(junk, 0, 24);
    bm_file_pwrite(w, junk, 24, (uint64_t)size - 24 * 5);
    bm_file_close(w);
    BM_REQUIRE(bm_autolog_open(&r, f.dir) == BM_OK);
    (void)bm_autolog_seek(r, 0, NULL, 0);
    for (n = 0; bm_autolog_next(r, &e) == BM_OK;) n++;
    BM_CHECK_EQ_I(n, 4);
    bm_autolog_close(r);
    teardown(&f);
}

/* A key frame group that a crash, or a look at a log being written, caught
 * half finished is not the state; the one before it and what follows is. */
BM_TEST(an_unfinished_key_frame_does_not_count)
{
    fixture f;
    BM_REQUIRE(setup(&f, 16, 0));
    BM_REQUIRE(bm_automation_start(f.a, f.dir, &f.m, k_uuid, 0) == BM_OK);
    const bm_frames_t minute = 60 * RATE;
    for (uint32_t t = 0; t < 16; t++)
        move(&f, 1000 + t, BM_STRIP_TRACK, f.m.tracks[t].slot, BM_PARAM_GAIN, 0, -(float)(t + 1));
    move(&f, 3 * minute, BM_STRIP_MASTER, 0, BM_PARAM_GAIN, 0, -1.0f);
    BM_CHECK_EQ_I(bm_automation_stop(f.a, 3 * minute + 10), BM_OK);
    const uint64_t g = n_params(&f.m);
    bm_file *w;
    char path[600];
    snprintf(path, sizeof path, "%s/automation.bmal", f.dir);
    BM_REQUIRE(bm_file_open(&w, path, BM_FILE_READ | BM_FILE_WRITE) == BM_OK);
    static bm_auto_event st[BM_AUTOLOG_MAX_STATE];
    for (int k = 0; k < 2; k++) {
        /* Minutes 1 and 2 are complete, minute 3 is missing its second half;
         * then minute 2 is, too. */
        BM_CHECK_EQ_I(bm_file_truncate(w, 64 + 24 * (g * (3 - (uint64_t)k) + 16 + g / 2)), BM_OK);
        bm_autolog *r;
        BM_REQUIRE(bm_autolog_open(&r, f.dir) == BM_OK);
        BM_CHECK_EQ_I(bm_autolog_seek(r, 3 * minute + 5, st, BM_AUTOLOG_MAX_STATE), g);
        uint64_t right = 0;
        for (uint64_t i = 0; i < g; i++)
            for (uint32_t t = 0; t < 16; t++)
                right += st[i].strip_kind == BM_STRIP_TRACK && st[i].strip_id == f.m.tracks[t].id &&
                         st[i].param == BM_PARAM_GAIN && st[i].value == -(float)(t + 1);
        BM_CHECK_EQ_U(right, 16);
        BM_CHECK_EQ_I(bm_autolog_seek(r, UINT64_MAX, st, BM_AUTOLOG_MAX_STATE), g);
        bm_autolog_close(r);
    }
    bm_file_close(w);
    teardown(&f);
}

/* ---- the end of a take ---------------------------------------------------- */

BM_TEST(cut_where_the_audio_ends)
{
    for (int k = 0; k < 3; k++) {
        fixture f;
        BM_REQUIRE(setup(&f, 1, 0));
        BM_REQUIRE(bm_automation_start(f.a, f.dir, &f.m, k_uuid, 0) == BM_OK);
        for (uint32_t i = 1; i <= 100; i++) move(&f, 256 * i, BM_STRIP_MASTER, 0, BM_PARAM_GAIN, 0, -(float)(i % 50));
        const bm_frames_t len = k == 0 ? 256 * 50 : k == 1 ? 256 * 50 + 1 : 0;
        BM_CHECK_EQ_I(bm_automation_stop(f.a, len), BM_OK);
        at_log l;
        BM_REQUIRE(at_log_read(&l, f.dir));
        BM_CHECK_EQ_U(l.bad, 0);
        BM_CHECK_EQ_U(l.n, k == 2 ? 0 : n_params(&f.m) + 49 + (unsigned)k);
        at_log_free(&l);
        teardown(&f);
    }
}

/* ---- too much at once, and a disk that does not take it -------------------- */

static atomic_int g_fault;         /* bm_err for writes, 0 = none */
static atomic_int g_slow_ms;
static atomic_int g_bad_syncs;     /* how many syncs still fail */

static int fault_hook(void *user, bm_fs_fault *f)
{
    (void)user;
    if (!strstr(f->path, "automation.bmal")) return BM_OK;
    const int ms = atomic_load(&g_slow_ms);
    if (ms && (f->op == BM_FS_OP_SYNC || f->op == BM_FS_OP_WRITE)) bm_sleep_ns((uint64_t)ms * 1000000);
    if (f->op == BM_FS_OP_SYNC && atomic_load(&g_bad_syncs) > 0) {
        atomic_fetch_sub(&g_bad_syncs, 1);
        return BM_ERR_IO;
    }
    const int rc = atomic_load(&g_fault);
    if (rc && f->op == BM_FS_OP_WRITE) {
        f->size = f->size > 31 ? 31 : 0;          /* torn in the middle of a record */
        return rc;
    }
    return BM_OK;
}

BM_TEST(overload_is_counted_and_ends_right)
{
    fixture f;
    BM_REQUIRE(setup(&f, 8, 256));
    bm_fs_set_fault_hook(fault_hook, NULL);
    BM_REQUIRE(bm_automation_start(f.a, f.dir, &f.m, k_uuid, 0) == BM_OK);
    atomic_store(&g_slow_ms, 300);
    float last[8][2];
    bm_frames_t frame = 0;
    uint64_t slowest = 0;
    for (int i = 0; i < 40000; i++) {
        const int t = i % 8, p = (i / 8) & 1;
        last[t][p] = -(float)(i % 599) / 10.0f;
        frame = (bm_frames_t)(i / 4) * 256;
        const uint64_t t0 = bm_time_ns();
        move(&f, frame, BM_STRIP_TRACK, f.m.tracks[t].slot, p ? BM_PARAM_SEND : BM_PARAM_GAIN, 0,
             last[t][p]);
        const uint64_t dt = bm_time_ns() - t0;
        if (dt > slowest) slowest = dt;
        if (i == 20000) bm_sleep_ns(700000000);      /* room in the middle */
    }
    atomic_store(&g_slow_ms, 0);
    BM_CHECK_EQ_I(bm_automation_stop(f.a, frame + 256), BM_OK);
    bm_fs_set_fault_hook(NULL, NULL);
    const uint64_t dropped = bm_automation_dropped(f.a);
    printf("   overload: %llu of 40000 changes dropped, slowest capture %.1f us\n",
           (unsigned long long)dropped, (double)slowest / 1e3);
    BM_CHECK(dropped > 0 && dropped < 40000);

    at_log l;
    BM_REQUIRE(at_log_read(&l, f.dir));
    BM_CHECK_EQ_U(l.bad, 0);
    at_log_free(&l);
    static bm_auto_event st[BM_AUTOLOG_MAX_STATE];
    bm_autolog *r;
    BM_REQUIRE(bm_autolog_open(&r, f.dir) == BM_OK);
    const int n = bm_autolog_seek(r, frame, st, BM_AUTOLOG_MAX_STATE);
    int right = 0;
    for (int i = 0; i < n; i++)
        for (int t = 0; t < 8; t++)
            if (st[i].strip_kind == BM_STRIP_TRACK && st[i].strip_id == f.m.tracks[t].id)
                right += (st[i].param == BM_PARAM_GAIN && st[i].value == last[t][0]) ||
                         (st[i].param == BM_PARAM_SEND && st[i].bus_id == f.m.buses[0].id &&
                          st[i].value == last[t][1]);
    BM_CHECK_EQ_I(right, 16);
    bm_autolog_close(r);
    teardown(&f);
}

BM_TEST(disk_errors)
{
    /* Fails for a while, then works again: nothing is lost. */
    fixture f;
    BM_REQUIRE(setup(&f, 1, 0));
    bm_fs_set_fault_hook(fault_hook, NULL);
    BM_REQUIRE(bm_automation_start(f.a, f.dir, &f.m, k_uuid, 0) == BM_OK);
    atomic_store(&g_fault, BM_ERR_NO_SPACE);
    for (uint32_t i = 1; i <= 10000; i++) move(&f, 256 * i, BM_STRIP_MASTER, 0, BM_PARAM_GAIN, 0, -(float)(i % 50));
    bm_sleep_ns(100000000);
    atomic_store(&g_fault, 0);
    BM_CHECK_EQ_I(bm_automation_stop(f.a, 256 * 20000), BM_OK);
    BM_CHECK_EQ_U(bm_automation_dropped(f.a), 0);
    at_log l;
    BM_REQUIRE(at_log_read(&l, f.dir));
    BM_CHECK_EQ_U(l.bad, 0);
    BM_CHECK_EQ_U(l.n, n_params(&f.m) * 2 + 10000);       /* 106 s: one more key frame */
    at_log_free(&l);
    teardown(&f);

    /* Fails until the end: an error, a count, and a log valid up to there. */
    BM_REQUIRE(setup(&f, 1, 0));
    BM_REQUIRE(bm_automation_start(f.a, f.dir, &f.m, k_uuid, 0) == BM_OK);
    for (uint32_t i = 1; i <= 100; i++) move(&f, 256 * i, BM_STRIP_MASTER, 0, BM_PARAM_GAIN, 0, -(float)(i % 50));
    BM_CHECK(drained(&f));
    bm_sleep_ns(60000000);
    atomic_store(&g_fault, BM_ERR_NO_SPACE);
    for (uint32_t i = 101; i <= 150; i++) move(&f, 256 * i, BM_STRIP_MASTER, 0, BM_PARAM_GAIN, 0, -(float)(i % 50));
    BM_CHECK_EQ_I(bm_automation_stop(f.a, 256 * 200), BM_ERR_NO_SPACE);
    BM_CHECK_EQ_U(bm_automation_dropped(f.a), 50);
    atomic_store(&g_fault, 0);
    BM_REQUIRE(at_log_read(&l, f.dir));
    BM_CHECK_EQ_U(l.bad, 0);
    BM_CHECK_EQ_U(l.n, n_params(&f.m) + 100);
    at_log_free(&l);
    teardown(&f);

    /* One sync fails, the next works: the kernel says it once, so must we. */
    BM_REQUIRE(setup(&f, 1, 0));
    BM_REQUIRE(bm_automation_start(f.a, f.dir, &f.m, k_uuid, 0) == BM_OK);
    move(&f, 256, BM_STRIP_MASTER, 0, BM_PARAM_GAIN, 0, -1.0f);
    atomic_store(&g_bad_syncs, 1);
    for (int i = 0; i < 4000 && atomic_load(&g_bad_syncs) > 0; i++) bm_sleep_ns(1000000);
    BM_CHECK_EQ_I(atomic_load(&g_bad_syncs), 0);
    BM_CHECK_EQ_I(bm_automation_stop(f.a, 1000), BM_ERR_IO);
    teardown(&f);

    /* Fails at once: no take, no file. */
    BM_REQUIRE(setup(&f, 1, 0));
    atomic_store(&g_fault, BM_ERR_IO);
    BM_CHECK_EQ_I(bm_automation_start(f.a, f.dir, &f.m, k_uuid, 0), BM_ERR_IO);
    atomic_store(&g_fault, 0);
    char path[600];
    snprintf(path, sizeof path, "%s/automation.bmal", f.dir);
    BM_CHECK_EQ_I(bm_fs_stat(path, NULL), BM_ERR_NOT_FOUND);
    BM_CHECK_EQ_I(bm_automation_start(f.a, f.dir, &f.m, k_uuid, 0), BM_OK);   /* and again */
    BM_CHECK_EQ_I(bm_automation_stop(f.a, 1), BM_OK);
    bm_fs_set_fault_hook(NULL, NULL);
    teardown(&f);
}

/* Moves reach the OS within a poll or two, so a killed daemon loses next to
 * nothing; destroying the object in the middle of a take leaves the file for
 * the recovery pass. */
BM_TEST(reaches_the_file_soon)
{
    fixture f;
    BM_REQUIRE(setup(&f, 1, 0));
    BM_REQUIRE(bm_automation_start(f.a, f.dir, &f.m, k_uuid, 0) == BM_OK);
    for (uint32_t i = 1; i <= 100; i++) move(&f, 256 * i, BM_STRIP_MASTER, 0, BM_PARAM_GAIN, 0, -(float)(i % 50));
    at_log l;
    uint64_t have = 0;
    const uint64_t t0 = bm_time_ns();
    while (have < n_params(&f.m) + 100 && bm_time_ns() - t0 < 5000000000ull) {
        bm_sleep_ns(1000000);
        if (at_log_read(&l, f.dir)) have = l.n;
        at_log_free(&l);
    }
    const double ms = (double)(bm_time_ns() - t0) / 1e6;
    printf("   100 moves were in the file after %.1f ms\n", ms);
    BM_CHECK_EQ_U(have, n_params(&f.m) + 100);
    bm_automation_destroy(f.a);
    f.a = NULL;
    BM_CHECK(at_log_read(&l, f.dir));
    BM_CHECK_EQ_U(l.n, n_params(&f.m) + 100);
    at_log_free(&l);
    teardown(&f);
}

/* ---- two threads ----------------------------------------------------------- */

typedef struct rt_job {
    fixture  *f;
    uint32_t  moves;
} rt_job;

static void rt_thread(void *arg)
{
    rt_job *j = arg;
    for (uint32_t i = 0; i < j->moves; i++) {
        move(j->f, 256ull * (i / 10), BM_STRIP_TRACK, j->f->m.tracks[i % 4].slot, BM_PARAM_GAIN, 0,
             -(float)(i % 600) / 10.0f);
        if (i % 1000 == 0)
            while (bm_automation_queue_fill(j->f->a) > 0.5f) bm_sleep_ns(100000);
    }
}

BM_TEST(nothing_lost_between_threads)
{
    fixture f;
    BM_REQUIRE(setup(&f, 4, 0));
    BM_REQUIRE(bm_automation_start(f.a, f.dir, &f.m, k_uuid, 0) == BM_OK);
    rt_job j = { &f, 500000 };
    bm_thread *t = bm_thread_create("rt", BM_PRIO_NORMAL, rt_thread, &j);
    BM_REQUIRE(t);
    bm_thread_join(t);
    BM_CHECK_EQ_I(bm_automation_stop(f.a, 256ull * 50000), BM_OK);
    BM_CHECK_EQ_U(bm_automation_dropped(f.a), 0);
    at_log l;
    BM_REQUIRE(at_log_read(&l, f.dir));
    BM_CHECK_EQ_U(l.bad, 0);
    uint64_t i = 0, wrong = 0;
    for (uint64_t k = 0; k < l.n; k++) {
        if (l.ev[k].flags & 1) continue;
        wrong += l.ev[k].frame != 256 * (i / 10) || l.ev[k].value != -(float)(i % 600) / 10.0f ||
                 l.ev[k].strip_id != f.m.tracks[i % 4].id;
        i++;
    }
    BM_CHECK_EQ_U(i, 500000);
    BM_CHECK_EQ_U(wrong, 0);
    at_log_free(&l);
    teardown(&f);
}

BM_TEST_MAIN("automation",
             BM_CASE(file_layout),
             BM_CASE(start_values_are_brought_up_to_date),
             BM_CASE(seek_anywhere),
             BM_CASE(what_is_not_a_log),
             BM_CASE(an_unfinished_key_frame_does_not_count),
             BM_CASE(cut_where_the_audio_ends),
             BM_CASE(overload_is_counted_and_ends_right),
             BM_CASE(disk_errors),
             BM_CASE(reaches_the_file_soon),
             BM_CASE(nothing_lost_between_threads))
