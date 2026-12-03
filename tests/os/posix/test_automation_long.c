/*
 * test_automation_long.c - eight hours of 16 tracks with controllers that
 * never stand still: 51 parameters, each moving about 100 times a second
 * (5100 moves a second, 147 million in all), as MIDI bytes through parser,
 * mapping, engine, recorder and automation log, as fast as the disk allows.
 * Afterwards every record of the log is compared with the move it has to
 * be, the .mid is made and parsed, seeks are timed.
 *
 * Only with BM_TEST_LONG=1 (make test-long); `make test` runs two minutes
 * without the recorder's audio being looked at.  BM_LONG_SECONDS overrides
 * the length.  BM_TEST_TMPDIR chooses the disk: the full run needs 66 GB
 * for the audio and 4 GB for log and .mid, all removed at the end.  With
 * less room the take is shortened, and the output says so.
 */
#define _DEFAULT_SOURCE

#include "bm_test.h"
#include "bm_test_util.h"
#include "test_automation_util.h"
#include "test_recorder_util.h"
#include "test_recorder_engine.h"
#include "test_automation_rig.h"

#include <sys/resource.h>

static uint64_t env_u64(const char *name, uint64_t fallback)
{
    const char *v = getenv(name);
    return v && *v ? strtoull(v, NULL, 10) : fallback;
}

static double peak_mib(void)
{
    struct rusage u;
    getrusage(RUSAGE_SELF, &u);
#if defined(__APPLE__)
    return (double)u.ru_maxrss / 1048576.0;
#else
    return (double)u.ru_maxrss / 1024.0;
#endif
}

/* Parses the .mid in pieces: the chunk lengths have to lead from one chunk
 * to the next and to the end, every event has to be one.  Returns the
 * number of controller events, or -1. */
static int64_t parse_mid(const char *path, uint64_t *size, uint64_t *last_tick)
{
    bm_file *f;
    if (bm_file_open(&f, path, BM_FILE_READ) != BM_OK) return -1;
    enum { BUF = 1 << 20 };
    uint8_t *b = malloc(BUF);
    int64_t total = bm_file_size(f), events = 0;
    uint64_t pos = 14;                    /* after MThd, checked by the short tests */
    bool ok = b && total > 14;
    *last_tick = 0;
    *size = (uint64_t)total;
    while (ok && pos < (uint64_t)total) {
        uint8_t h[8];
        ok = bm_file_pread(f, h, 8, pos) == 8 && memcmp(h, "MTrk", 4) == 0;
        pos += 8;
        const uint64_t end = pos + mid_be(h + 4, 4);
        ok = ok && end <= (uint64_t)total;
        uint64_t tick = 0;
        size_t have = 0, at = 0;
        while (ok && pos < end) {
            if (have - at < 300) {        /* refill; the rest of the chunk may be shorter */
                memmove(b, b + at, have - at);
                have -= at;
                at = 0;
                const uint64_t left = end - pos - have;
                const size_t want = left < BUF - have ? (size_t)left : BUF - have;
                if (want && bm_file_pread(f, b + have, want, pos + have) != (int64_t)want) ok = false;
                have += want;
            }
            const size_t start = at;
            uint32_t v = 0;
            do v = v << 7 | (b[at] & 0x7F); while (b[at++] & 0x80);
            tick += v;
            if (b[at] == 0xFF) {
                at += 3u + b[at + 2];
            } else {
                ok = ok && b[at] == 0xB0 && b[at + 1] < 128 && b[at + 2] < 128;
                at += 3;
                events++;
            }
            pos += at - start;
        }
        ok = ok && pos == end;
        if (tick > *last_tick) *last_tick = tick;
    }
    free(b);
    bm_file_close(f);
    return ok ? events : -1;
}

BM_TEST(hours_of_constant_movement)
{
    const bool long_run = env_u64("BM_TEST_LONG", 0) != 0;
    uint64_t seconds = env_u64("BM_LONG_SECONDS", long_run ? 28800 : 120);
    const uint64_t byte_rate = 48000ull * 3 * RIG_TRACKS + 5100ull * 60;
    char root[512], dir[600], path[700];
    BM_REQUIRE(bm_test_tmpdir(root, sizeof root, "autolong"));
    snprintf(dir, sizeof dir, "%s/0001", root);
    uint64_t free_bytes = 0;
    BM_REQUIRE(bm_fs_free_bytes(root, &free_bytes) == BM_OK);
    const uint64_t keep = long_run ? 20ull << 30 : 1ull << 30;
    if (free_bytes < keep + 60 * byte_rate) {
        printf("   SKIPPED: only %.1f GB free in %s\n", (double)free_bytes / 1e9, root);
        bm_test_rmtree(root);
        return;
    }
    if (seconds * byte_rate > free_bytes - keep) {
        seconds = (free_bytes - keep) / byte_rate;
        printf("   ** REDUCED to %llu s: the disk is too small **\n", (unsigned long long)seconds);
    }
    const uint64_t blocks = seconds * 48000 / 256, frames = blocks * 256;
    const uint64_t moves = rig_moves_before(blocks);

    static arig r;
    BM_REQUIRE(arig_open(&r, 0, 0) && arig_record(&r, dir) == BM_OK);
    BM_CHECK(bm_audio_dummy_step(r.x.backend, 0) == 0);

    /* As fast as it goes, with the disk setting the pace: not more than
     * half full, neither the recorder's ring nor the log's queue. */
    uint64_t t0 = bm_time_ns(), waited = 0, last_print = t0;
    double mib_early = 0.0;
    /* By then every ring and queue has been used from end to end. */
    const uint64_t mark = long_run ? blocks / 20 : blocks / 2;
    float worst_fill = 0.0f, worst_ring = 0.0f;
    for (uint64_t b = 0; b < blocks; b++) {
        BM_REQUIRE(arig_step(&r));
        if (b % 16 == 0) {
            bm_recorder_stats st;
            const float fill = bm_automation_queue_fill(r.a);
            if (fill > worst_fill) worst_fill = fill;
            bm_recorder_get_stats(r.x.rec, &st);
            if (st.ring_fill > worst_ring) worst_ring = st.ring_fill;
            while (st.ring_fill > 0.5f || bm_automation_queue_fill(r.a) > 0.5f) {
                const uint64_t w = bm_time_ns();
                bm_sleep_ns(500000);
                waited += bm_time_ns() - w;
                bm_recorder_get_stats(r.x.rec, &st);
            }
            bm_ctl_msg ev;
            while (bm_ctlq_pop(bm_engine_event_queue(r.x.engine), &ev)) {
            }
        }
        if (b == mark) mib_early = peak_mib();
        if (b % 4096 == 0 && bm_time_ns() - last_print > 30000000000ull) {
            last_print = bm_time_ns();
            printf("     ... %.2f h\n", (double)b * 256 / 48000 / 3600);
            fflush(stdout);
        }
    }
    BM_CHECK(rec_engine_transport(&r.x, BM_CTL_TRANSPORT_STOP));
    BM_CHECK_EQ_I(bm_audio_dummy_step(r.x.backend, 1), 1);
    const double run_s = (double)(bm_time_ns() - t0) / 1e9;
    const double mib_late = peak_mib();
    BM_CHECK_EQ_I(bm_automation_stop(r.a, frames), BM_OK);
    BM_CHECK_EQ_I(bm_recorder_stop(r.x.rec, frames), BM_OK);

    /* Nothing was lost anywhere on the way. */
    bm_engine_stats es;
    bm_engine_get_stats(r.x.engine, &es);
    BM_CHECK_EQ_U(r.full, 0);
    BM_CHECK_EQ_U(es.ctl_dropped, 0);
    BM_CHECK_EQ_U(es.rec_dropped_blocks, 0);
    BM_CHECK_EQ_U(bm_automation_dropped(r.a), 0);
    /* And memory does not grow with the length. */
    BM_CHECK(mib_late - mib_early < 8.0);

    snprintf(path, sizeof path, "%s/automation.bmal", dir);
    bm_fs_info info;
    BM_REQUIRE(bm_fs_stat(path, &info) == BM_OK);
    printf("   %.2f h, %llu moves on %u parameters (%.0f a second) recorded in %.1f s: %.0f x real time,\n"
           "   %.0f %% of it waiting for the disk; queue at most %.0f %% full, recorder ring %.0f %%; peak memory\n"
           "   %.0f MiB after %.0f %% of the take and %.0f MiB at the end; nothing lost\n",
           (double)seconds / 3600.0, (unsigned long long)moves, (unsigned)RIG_PARAMS,
           (double)moves / (double)seconds, run_s, (double)seconds / run_s,
           100.0 * (double)waited / 1e9 / run_s, 100.0 * (double)worst_fill, 100.0 * (double)worst_ring,
           mib_early, 100.0 * (double)mark / (double)blocks, mib_late);

    /* Every record. */
    t0 = bm_time_ns();
    bm_autolog *log;
    BM_REQUIRE(bm_autolog_open(&log, dir) == BM_OK);
    uint64_t n = 0, wrong = 0;
    bm_auto_event e;
    while (bm_autolog_next(log, &e) == BM_OK) wrong += !arig_is_event(&r, n++, &e);
    BM_CHECK_EQ_U(n, moves);
    BM_CHECK_EQ_U(wrong, 0);
    const double read_s = (double)(bm_time_ns() - t0) / 1e9;
    printf("   log %.3f GB (%.0f bytes a move, %.2f %% of the audio); read back in %.1f s: %llu moves, "
           "%llu wrong\n", (double)info.size / 1e9, (double)info.size / (double)moves,
           100.0 * (double)info.size / ((double)frames * 3 * RIG_TRACKS), read_s,
           (unsigned long long)n, (unsigned long long)wrong);

    /* Seeks: a minute of log each, at most. */
    static bm_auto_event st[BM_AUTOLOG_MAX_STATE];
    double worst_seek = 0.0;
    uint64_t state_wrong = 0;
    for (uint32_t k = 0; k < 50; k++) {
        const uint64_t block = (blocks - 1) * k / 49;
        const uint64_t last = rig_moves_before(block + 1);   /* moves up to this block */
        t0 = bm_time_ns();
        const int ns = bm_autolog_seek(log, block * 256 + 100, st, BM_AUTOLOG_MAX_STATE);
        const double ms = (double)(bm_time_ns() - t0) / 1e6;
        if (ms > worst_seek) worst_seek = ms;
        state_wrong += ns <= 0;
        /* The newest move of every parameter that has moved is the state. */
        for (int i = 0; i < ns; i++) {
            for (uint64_t m = last > RIG_PARAMS ? last - RIG_PARAMS : 0; m < last; m++) {
                const uint32_t p = (uint32_t)(m % RIG_PARAMS);
                const bool same = p < 16 ? st[i].strip_kind == BM_STRIP_TRACK &&
                                               st[i].param == BM_PARAM_GAIN &&
                                               st[i].strip_id == r.model.tracks[p].id
                                         : false;
                if (same) state_wrong += st[i].value != bm_cc_to_db(rig_cc_value(m));
            }
        }
    }
    BM_CHECK_EQ_U(state_wrong, 0);
    bm_autolog_close(log);

    /* The export. */
    t0 = bm_time_ns();
    const double before_mid = peak_mib();
    BM_CHECK_EQ_I(bm_automation_export_mid(dir, 0, &r.model, 1), BM_OK);
    const double mid_s = (double)(bm_time_ns() - t0) / 1e9;
    snprintf(path, sizeof path, "%s/automation.mid", dir);
    uint64_t size = 0, tick = 0;
    const int64_t events = parse_mid(path, &size, &tick);
    const uint64_t want_tick = (rig_block_of(moves - 1) * 256 * 1920 + 24000) / 48000;
    BM_CHECK(events > 0);
    BM_CHECK(tick == want_tick);
    printf("   seek at most %.1f ms; .mid %.3f GB, %lld events, made in %.1f s with %.0f MiB more memory, "
           "parsed back\n", worst_seek, (double)size / 1e9, (long long)events, mid_s,
           peak_mib() - before_mid);

    arig_close(&r);
    bm_test_rmtree(root);
    BM_CHECK_EQ_I(bm_fs_stat(root, NULL), BM_ERR_NOT_FOUND);
}

BM_TEST_MAIN("auto-long", BM_CASE(hours_of_constant_movement))
