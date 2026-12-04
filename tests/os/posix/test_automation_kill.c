/*
 * test_automation_kill.c - kill -9 while a take with constant controller
 * movement records; then the recorder's recovery pass, and the automation
 * log has to fit the audio it left.
 *
 * Each iteration forks a process that runs tests/test_automation_rig.h in
 * real time (16 tracks, 5100 moves a second) and is killed at a random
 * moment: while the take is made, while it records, while it stops.  After
 * bm_recover_take the log must be valid, must contain nothing at or after
 * the end of the audio, and must be an exact prefix of the moves that were
 * made: no gap, no repetition, every value and sample right.  What a kill
 * may cost is bounded.
 *
 * Environment as in test_recover_crash.c: BM_TEST_LONG, BM_CRASH_SEED,
 * BM_TEST_TMPDIR.  POSIX only.
 */
#define _DEFAULT_SOURCE
#ifdef __APPLE__
#define _DARWIN_C_SOURCE  /* MAP_ANONYMOUS with _POSIX_C_SOURCE */
#endif
#define _POSIX_C_SOURCE 200809L

#include "bm_test.h"
#include "bm_test_util.h"
#include "test_automation_util.h"
#include "test_recorder_util.h"
#include "test_recorder_engine.h"
#include "test_automation_rig.h"

#include <errno.h>
#include <signal.h>
#include <stdatomic.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

typedef struct shared {
    atomic_uint_fast64_t blocks;          /* processed */
    atomic_int           phase;           /* 0 starting, 1 recording, 2 stopping, 3 stopped, 9 bad */
} shared;

static uint64_t g_rng;
static uint32_t rnd(uint32_t n)
{
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 7;
    g_rng ^= g_rng << 17;
    return (uint32_t)((g_rng >> 32) % n);
}

static void child(const char *dir, shared *sh, uint64_t stop_after)
{
    static arig r;
    bm_log_set_level((bm_log_level)-1);
    if (!arig_open(&r, 0, 2000) || arig_record(&r, dir) != BM_OK) {
        atomic_store(&sh->phase, 9);
        _exit(3);
    }
    atomic_store(&sh->phase, 1);
    const uint64_t t0 = bm_time_ns();
    for (;;) {
        if (stop_after && r.block == stop_after) {
            atomic_store(&sh->phase, 2);
            rec_engine_transport(&r.x, BM_CTL_TRANSPORT_STOP);
            (void)bm_audio_dummy_step(r.x.backend, 1);
            bm_automation_stop(r.a, stop_after * 256);
            bm_recorder_stop(r.x.rec, stop_after * 256);
            atomic_store(&sh->phase, 3);
            for (;;) pause();
        }
        if (!arig_step(&r)) _exit(4);
        atomic_store(&sh->blocks, r.block);
        bm_sleep_until_ns(t0 + r.block * 5333333ull);
    }
}

BM_TEST(the_log_fits_the_audio)
{
    const bool long_run = getenv("BM_TEST_LONG") && atoi(getenv("BM_TEST_LONG"));
    const int iterations = long_run ? 120 : 16;
    char root[512];
    BM_REQUIRE(bm_test_tmpdir(root, sizeof root, "autokill"));
    shared *sh = mmap(NULL, sizeof *sh, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    BM_REQUIRE(sh != MAP_FAILED);

    bm_log_set_level((bm_log_level)-1);
    static arig ref;                      /* only for arig_is_event */
    at_model(&ref.model, RIG_TRACKS);
    uint64_t checked = 0, logs = 0, trimmed = 0;
    double worst_gap_ms = 0.0, worst_loss_ms = 0.0;
    int phases[10] = { 0 };
    for (int it = 0; it < iterations; it++) {
        char dir[600];
        snprintf(dir, sizeof dir, "%s/%d", root, it);
        atomic_store(&sh->blocks, 0);
        atomic_store(&sh->phase, 0);
        const uint64_t stop_after = rnd(3) == 0 ? 40 + rnd(700) : 0;
        fflush(stdout);
        const pid_t pid = fork();
        if (pid == 0) child(dir, sh, stop_after);
        BM_REQUIRE(pid > 0);
        const uint64_t limit = bm_time_ns() + 10000000000ull;
        if (stop_after) {
            while (atomic_load(&sh->phase) < 2 && bm_time_ns() < limit) bm_sleep_ns(200000);
            bm_sleep_ns(rnd(long_run ? 60000 : 4000) * 1000ull);
        } else if (it % 5 == 0) {
            bm_sleep_ns(rnd(long_run ? 80000 : 12000) * 1000ull);   /* while it starts */
        } else {
            while (atomic_load(&sh->phase) == 0 && bm_time_ns() < limit) bm_sleep_ns(100000);
            bm_sleep_ns(rnd(long_run ? 5000000 : 900000) * 1000ull);
        }
        kill(pid, SIGKILL);
        int status;
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
        }
        const int phase = atomic_load(&sh->phase);
        const uint64_t blocks = atomic_load(&sh->blocks);
        BM_CHECK(WIFSIGNALED(status) && phase != 9);
        phases[phase]++;
        if (bm_fs_stat(dir, NULL) != BM_OK) continue;         /* killed before it existed */

        char marker[700];
        snprintf(marker, sizeof marker, "%s/RECORDING", dir);
        const bool unfinished = bm_fs_stat(marker, NULL) == BM_OK;
        bm_recover_report rep;
        BM_CHECK_EQ_I(bm_recover_take(dir, &rep), BM_OK);
        uint64_t frames = unfinished ? rep.frames_kept : stop_after * 256;

        at_log l;
        if (!at_log_read(&l, dir)) {
            BM_CHECK(phase == 0);                             /* the log was not made yet */
            bm_test_rmtree(dir);
            continue;
        }
        logs++;
        BM_CHECK_EQ_U(l.bad, 0);
        uint64_t next = 0, wrong = 0;
        for (uint64_t i = 0; i < l.n; i++) {
            wrong += l.ev[i].frame >= frames;
            if (l.ev[i].flags & BM_AUTO_KEYFRAME) continue;
            wrong += !arig_is_event(&ref, next++, &l.ev[i]);
        }
        BM_CHECK_EQ_U(wrong, 0);
        checked += next;
        /* Moves that belong to the kept audio and are missing from the log;
         * and the audio that is missing from the take. */
        if (frames) {
            const uint64_t should = rig_moves_before(frames / 256);
            const double gap = next >= should ? 0.0
                               : (double)(frames / 256 - rig_block_of(next)) * 256 / 48.0;
            if (gap > worst_gap_ms) worst_gap_ms = gap;
            trimmed += unfinished;
            BM_CHECK(gap < 1000.0);
            if (blocks * 256 > frames && (double)(blocks * 256 - frames) / 48.0 > worst_loss_ms)
                worst_loss_ms = (double)(blocks * 256 - frames) / 48.0;
        }
        /* What a player and the export make of it. */
        if (frames) {
            BM_CHECK_EQ_I(bm_automation_export_mid(dir, 0, &ref.model, 1), BM_OK);
            mid_file m;
            char mid[700];
            snprintf(mid, sizeof mid, "%s/automation.mid", dir);
            BM_CHECK(mid_read(&m, mid));
            mid_free(&m);
        }
        at_log_free(&l);
        bm_test_rmtree(dir);
    }
    printf("   %d kills (%d at the start, %d recording, %d stopping, %d after): %llu logs, %llu cut with their\n"
           "   audio, %llu moves exact; worst hole between log and audio %.1f ms, audio lost at most %.1f ms\n",
           iterations, phases[0], phases[1], phases[2], phases[3], (unsigned long long)logs,
           (unsigned long long)trimmed, (unsigned long long)checked, worst_gap_ms, worst_loss_ms);
    BM_CHECK(checked > 1000);
    bm_log_set_level(BM_LOG_INFO);
    munmap(sh, sizeof *sh);
    bm_test_rmtree(root);
}

/* A power cut can leave zeros between records that did reach the disk. */
BM_TEST(recovery_cuts_at_a_hole)
{
    char dir[512], path[600];
    BM_REQUIRE(bm_test_tmpdir(dir, sizeof dir, "autohole"));
    bm_test_rmtree(dir);
    static arig r;
    bm_log_set_level((bm_log_level)-1);
    BM_REQUIRE(arig_open(&r, 0, 0) && arig_record(&r, dir) == BM_OK);
    for (int i = 0; i < 200; i++) BM_CHECK(arig_step(&r));
    BM_CHECK(rec_engine_transport(&r.x, BM_CTL_TRANSPORT_STOP));
    BM_CHECK_EQ_I(bm_audio_dummy_step(r.x.backend, 1), 1);
    BM_CHECK_EQ_I(bm_automation_stop(r.a, 200 * 256), BM_OK);
    BM_CHECK_EQ_I(bm_recorder_stop(r.x.rec, 200 * 256), BM_OK);

    at_log l;
    BM_REQUIRE(at_log_read(&l, dir));
    const uint64_t whole = l.n;
    at_log_free(&l);
    BM_REQUIRE(whole > 1000);
    snprintf(path, sizeof path, "%s/automation.bmal", dir);
    bm_file *f;
    BM_REQUIRE(bm_file_open(&f, path, BM_FILE_READ | BM_FILE_WRITE) == BM_OK);
    static const uint8_t zeros[4096];
    BM_CHECK_EQ_I(bm_file_pwrite(f, zeros, sizeof zeros, 64 + 24 * 700), BM_OK);
    bm_file_close(f);
    snprintf(path, sizeof path, "%s/RECORDING", dir);
    BM_CHECK_EQ_I(bm_fs_write_atomic(path, "x", 1), BM_OK);
    BM_CHECK_EQ_I(bm_recover_take(dir, NULL), BM_OK);
    BM_REQUIRE(at_log_read(&l, dir));
    BM_CHECK_EQ_U(l.n, 700);
    BM_CHECK_EQ_U(l.bad, 0);
    at_log_free(&l);
    arig_close(&r);
    bm_log_set_level(BM_LOG_INFO);
    bm_test_rmtree(dir);
}

/* The same on records alone: a key frame cut short, and a record whose first
 * 16 bytes reached the disk and whose last 8 did not (a page boundary). */
BM_TEST(recovery_drops_half_written_ends)
{
    char dir[512], path[600];
    BM_REQUIRE(bm_test_tmpdir(dir, sizeof dir, "autohalf"));
    bm_test_rmtree(dir);
    static arig r;
    bm_log_set_level((bm_log_level)-1);
    BM_REQUIRE(arig_open(&r, 0, 0) && arig_record(&r, dir) == BM_OK);
    for (int i = 0; i < 400; i++) BM_CHECK(arig_step(&r));
    BM_CHECK(rec_engine_transport(&r.x, BM_CTL_TRANSPORT_STOP));
    BM_CHECK_EQ_I(bm_audio_dummy_step(r.x.backend, 1), 1);
    BM_CHECK_EQ_I(bm_automation_stop(r.a, 400 * 256), BM_OK);
    BM_CHECK_EQ_I(bm_recorder_stop(r.x.rec, 400 * 256), BM_OK);

    at_log l;
    BM_REQUIRE(at_log_read(&l, dir));
    const uint64_t group = (uint64_t)RIG_TRACKS * 6 + 2 * 4 + 2;
    const uint64_t before = l.n;
    at_log_free(&l);

    /* The first page boundary that cuts a record 16 / 8: bytes of the record
     * at or behind it are zero, and so is everything after. */
    uint64_t cut = 0;
    for (uint64_t p = 4096; p < 64 + 24 * before && !cut; p += 4096)
        if ((p - 64) % 24 == 16 && (p - 64) / 24 > group) cut = p;
    BM_REQUIRE(cut != 0);
    snprintf(path, sizeof path, "%s/automation.bmal", dir);
    bm_file *f;
    BM_REQUIRE(bm_file_open(&f, path, BM_FILE_READ | BM_FILE_WRITE) == BM_OK);
    static const uint8_t zeros[4096];
    BM_CHECK_EQ_I(bm_file_pwrite(f, zeros, sizeof zeros, cut), BM_OK);
    bm_file_close(f);
    snprintf(path, sizeof path, "%s/RECORDING", dir);
    BM_CHECK_EQ_I(bm_fs_write_atomic(path, "x", 1), BM_OK);
    BM_CHECK_EQ_I(bm_recover_take(dir, NULL), BM_OK);
    BM_REQUIRE(at_log_read(&l, dir));
    BM_CHECK_EQ_U(l.n, (cut - 64) / 24);                 /* without the torn one */
    BM_CHECK_EQ_U(l.bad, 0);
    at_log_free(&l);

    /* A key frame with its end missing: built by hand behind the log. */
    BM_REQUIRE(at_log_read(&l, dir));
    const uint64_t good = l.n;
    at_log_free(&l);
    snprintf(path, sizeof path, "%s/automation.bmal", dir);
    BM_REQUIRE(bm_file_open(&f, path, BM_FILE_READ | BM_FILE_WRITE) == BM_OK);
    uint8_t rec[24] = { 0 };
    const uint64_t at = 399 * 256;                       /* inside the audio */
    for (int k = 0; k < 8; k++) rec[k] = (uint8_t)(at >> (8 * k));
    rec[14] = BM_AUTO_VALID | BM_AUTO_KEYFRAME;
    for (uint64_t k = 0; k < group / 2; k++)
        BM_CHECK_EQ_I(bm_file_pwrite(f, rec, sizeof rec, 64 + 24 * (good + k)), BM_OK);
    bm_file_close(f);
    snprintf(path, sizeof path, "%s/RECORDING", dir);
    BM_CHECK_EQ_I(bm_fs_write_atomic(path, "x", 1), BM_OK);
    BM_CHECK_EQ_I(bm_recover_take(dir, NULL), BM_OK);
    BM_REQUIRE(at_log_read(&l, dir));
    BM_CHECK_EQ_U(l.n, good);
    at_log_free(&l);
    arig_close(&r);
    bm_log_set_level(BM_LOG_INFO);
    bm_test_rmtree(dir);
}

int main(int argc, char **argv)
{
    static const bm_test_case cases[] = {
        BM_CASE(the_log_fits_the_audio),
        BM_CASE(recovery_cuts_at_a_hole),
        BM_CASE(recovery_drops_half_written_ends),
    };
    const char *seed = getenv("BM_CRASH_SEED");
    g_rng = seed && *seed ? strtoull(seed, NULL, 10) : (uint64_t)bm_wallclock_ms() | 1u;
    printf("   kill test seed %llu (BM_CRASH_SEED repeats the plan)\n", (unsigned long long)g_rng);
    return bm_test_run("auto-kill", cases, BM_ARRAY_LEN(cases), argc, argv);
}
