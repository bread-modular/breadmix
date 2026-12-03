/*
 * test_recorder_long.c - the long take: hours of many tracks through the
 * real engine and the dummy backend in fast mode, written to a real disk
 * and read back sample for sample.
 *
 * By default 8 hours 20 minutes of 16 tracks (14 mono, 2 stereo: 18
 * channels) at 48 kHz / 24 bits: 77.8 GB.  The 20 minutes over eight hours
 * are there so that the MONO files pass 4 GiB as well (a mono file reaches
 * 4 GiB after 8 h 17 min); the stereo files pass it half way.  Every file
 * of the take therefore turns from RIFF into RF64 while it is written by
 * the same code, at the same block size and flush interval, as in a real
 * session.
 *
 * Only with BM_TEST_LONG=1 (make test-long); otherwise it says that it was
 * skipped.  BM_TEST_TMPDIR chooses the disk.  If the disk has too little
 * room the take is shortened to what fits (keeping 20 GB free) and the
 * output says so.  BM_LONG_SECONDS and BM_LONG_TRACKS override the size.
 * The files are deleted afterwards, also when the test fails.
 */
#include "bm_test.h"
#include "bm_test_util.h"
#include "test_recorder_util.h"
#include "test_recorder_engine.h"

static uint64_t env_u64(const char *name, uint64_t fallback)
{
    const char *v = getenv(name);
    return v && *v ? strtoull(v, NULL, 10) : fallback;
}

BM_TEST(long_take_through_the_engine)
{
    if (env_u64("BM_TEST_LONG", 0) == 0) {
        printf("   (the 8 h x 16 track take: skipped, runs with BM_TEST_LONG=1 / make test-long)\n");
        return;
    }
    uint64_t seconds = env_u64("BM_LONG_SECONDS", 30000);          /* 8 h 20 min */
    const uint32_t n_tracks = (uint32_t)env_u64("BM_LONG_TRACKS", 16);
    BM_REQUIRE(n_tracks >= 1 && n_tracks <= BM_MAX_TRACKS);
    /* Every eighth track is stereo (tracks 8 and 16 of 16). */
    uint64_t stereo_mask = 0;
    uint32_t n_chans = 0;
    for (uint32_t t = 0; t < n_tracks; t++) {
        if (t % 8 == 7) stereo_mask |= 1ull << t;
        n_chans += t % 8 == 7 ? 2 : 1;
    }
    const uint64_t byte_rate = 48000ull * 3 * n_chans;

    char root[BM_PATH_LEN], dir[BM_PATH_LEN];
    BM_REQUIRE(bm_test_tmpdir(root, sizeof root, "longtake"));
    take_path(dir, sizeof dir, root, 1);

    /* How much really fits? */
    uint64_t free_bytes = 0;
    BM_REQUIRE(bm_fs_free_bytes(root, &free_bytes) == BM_OK);
    const uint64_t keep_free = 20ull << 30;
    const uint64_t asked = seconds;
    if (free_bytes < keep_free + 60 * byte_rate) {
        printf("   long take SKIPPED: only %.1f GB free in %s\n", (double)free_bytes / 1e9, root);
        bm_test_rmtree(root);
        return;
    }
    if (seconds * byte_rate > free_bytes - keep_free) seconds = (free_bytes - keep_free) / byte_rate;
    const uint64_t total_frames = seconds * 48000;      /* a whole number of blocks */
    printf("   long take: %llu s (%.2f h) x %u tracks (%u channels), %.1f GB to write; "
           "%.1f GB free%s\n",
           (unsigned long long)seconds, (double)seconds / 3600.0, (unsigned)n_tracks,
           (unsigned)n_chans, (double)(seconds * byte_rate) / 1e9, (double)free_bytes / 1e9,
           seconds < asked ? "  ** REDUCED: the disk is too small for the full take **" : "");
    fflush(stdout);

    rec_engine x;
    bool opened = rec_engine_open(&x, n_tracks, stereo_mask, BM_DUMMY_PACE_FAST, total_frames, 0, 0);
    if (!opened) BM_FAIL_("cannot open the engine fixture");
    bm_take_spec spec;
    int rc = BM_ERR;
    if (opened) {
        rec_engine_spec(&x, &spec, dir, 24);
        rc = bm_recorder_start(x.rec, &spec);
        BM_CHECK_EQ_I(rc, BM_OK);
    }
    uint64_t frames = 0;
    if (opened && rc == BM_OK) {
        /* Recording starts in the stream's first block: take frame 0 is
         * engine frame 0. */
        BM_CHECK(rec_engine_transport(&x, BM_CTL_TRANSPORT_RECORD));
        const uint64_t t0 = bm_time_ns();
        BM_CHECK_EQ_I(x.backend->vt->start(x.backend), BM_OK);
        uint64_t last_print = t0;
        bm_recorder_stats st;
        while (bm_audio_dummy_wait(x.backend, 1000) == BM_ERR_TIMEOUT) {
            bm_recorder_get_stats(x.rec, &st);
            if (st.error != BM_OK) break;
            if (bm_time_ns() - last_print > 30ull * 1000000000ull) {
                last_print = bm_time_ns();
                printf("     ... %.2f h recorded, %.1f GB, ring peak %.0f %%\n",
                       (double)st.frames_written / 48000.0 / 3600.0,
                       (double)st.bytes_written / 1e9, 100.0 * st.ring_fill_peak);
                fflush(stdout);
            }
        }
        x.backend->vt->stop(x.backend);
        bm_engine_stats es;
        bm_engine_get_stats(x.engine, &es);
        frames = es.transport_frame;                    /* the length the engine counted */
        BM_CHECK_EQ_U(frames, total_frames);
        BM_CHECK_EQ_U(es.rec_dropped_blocks, 0);
        BM_CHECK_EQ_I(bm_recorder_stop(x.rec, frames), BM_OK);
        const double write_s = (double)(bm_time_ns() - t0) / 1e9;

        bm_recorder_get_stats(x.rec, &st);
        BM_CHECK_EQ_U(st.frames_written, frames);
        BM_CHECK_EQ_U(st.bytes_written, frames * 3 * n_chans);
        BM_CHECK_EQ_U(st.dropped_blocks, 0);
        BM_CHECK_EQ_U(st.dropped_frames, 0);
        BM_CHECK_EQ_U(st.silence_frames, 0);
        BM_CHECK_EQ_I(st.error, BM_OK);
        printf("   written: %llu frames per track, %.2f GB in %.1f s = %.0f MB/s, %.0f x real "
               "time (real time needs %.2f MB/s); ring peak %.0f %%, dropped blocks %llu\n",
               (unsigned long long)frames, (double)st.bytes_written / 1e9, write_s,
               (double)st.bytes_written / 1e6 / write_s, (double)seconds / write_s,
               (double)byte_rate / 1e6, 100.0 * st.ring_fill_peak,
               (unsigned long long)st.dropped_blocks);
        fflush(stdout);

        /* Which files became RF64? */
        uint32_t n_rf64 = 0, n_expected_rf64 = 0;
        uint64_t on_disk = 0;
        for (uint32_t t = 0; t < n_tracks; t++) {
            char path[BM_PATH_LEN];
            track_path(path, sizeof path, dir, t + 1);
            wavchk c;
            if (!wavchk_open(&c, path)) {
                BM_FAIL_("track %u: %s", (unsigned)t + 1, c.err);
                continue;
            }
            const uint64_t data = frames * 3 * x.track_ch[t];
            if (120 + data + (data & 1) > 0xFFFFFFFFull) n_expected_rf64++;
            if (c.rf64) n_rf64++;
            BM_CHECK_EQ_U(c.frames, frames);
            on_disk += c.file_size;
            wavchk_close(&c);
        }
        BM_CHECK_EQ_U(n_rf64, n_expected_rf64);
        BM_CHECK(!bm_fs_stat(dir, NULL) && on_disk >= st.bytes_written);

        /* Every sample of every file. */
        const uint64_t v0 = bm_time_ns();
        const uint32_t wrong = rec_engine_verify(&x, dir, 0, frames);
        BM_CHECK_EQ_U(wrong, 0);
        printf("   verified: %u files, %u of them RF64 (past 4 GiB), %.2f GB read back in %.1f s: "
               "%llu samples, %s\n",
               (unsigned)n_tracks, (unsigned)n_rf64, (double)on_disk / 1e9,
               (double)(bm_time_ns() - v0) / 1e9, (unsigned long long)(frames * n_chans),
               wrong == 0 ? "all exact" : "MISMATCH");
    }
    if (opened) rec_engine_close(&x);
    bm_test_rmtree(root);
    BM_CHECK_EQ_I(bm_fs_stat(root, NULL), BM_ERR_NOT_FOUND);       /* nothing left behind */
}

BM_TEST_MAIN("rec-long", BM_CASE(long_take_through_the_engine))
