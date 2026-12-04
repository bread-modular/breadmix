/*
 * test_recover_crash.c - kill -9 in the middle of a take, many times.
 *
 * Each iteration forks a process that records the counter signal at a
 * steady pace with the real recorder, and kills it with SIGKILL at a random
 * moment: while the take is being created, while it records, while it is
 * being stopped.  Then the recovery pass runs (sometimes it is killed too,
 * and run again) and the take is checked:
 *
 *   - no RECORDING marker; every track file is a valid WAV/RF64 file;
 *   - all tracks have the same length;
 *   - that length is not more than the process had recorded when it died,
 *     and not less than that minus the flush interval (plus a margin for
 *     the scheduler): what a kill can cost is bounded;
 *   - every frame up to the cut is the counter signal, exactly.
 *
 * The child tells the parent how far it got through a page of shared
 * memory.  POSIX only (fork, kill, mmap), hence tests/os/posix/.
 *
 * Environment: BM_TEST_LONG=1 runs hundreds of iterations (make test-long);
 * BM_CRASH_ITERATIONS, BM_CRASH_SEED and BM_CRASH_SLACK_MS override the
 * defaults; BM_TEST_TMPDIR chooses the disk (a real one is the better test:
 * on a RAM disk a sync costs nothing).
 */
#define _DEFAULT_SOURCE
#ifdef __APPLE__
#define _DARWIN_C_SOURCE  /* MAP_ANONYMOUS with _POSIX_C_SOURCE */
#endif
#define _POSIX_C_SOURCE 200809L

#include "bm_test.h"
#include "bm_test_util.h"
#include "test_recorder_util.h"

#include "breadmix/bm_recorder.h"
#include "breadmix/bm_rf64.h"

#include <errno.h>
#include <signal.h>
#include <stdatomic.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define RATE  48000u
#define BLOCK 256u

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define SANITIZED 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define SANITIZED 1
#endif
#endif
#ifndef SANITIZED
#define SANITIZED 0
#endif

enum { PH_INIT = 0, PH_RECORDING = 1, PH_STOPPING = 2, PH_STOPPED = 3, PH_FAILED = 9 };

/* What the recording process tells the test, in shared memory. */
typedef struct shared {
    atomic_uint_fast64_t pushed;        /* frames the recorder has accepted */
    atomic_uint_fast64_t refused;       /* blocks it refused */
    atomic_uint_fast64_t stop_frames;   /* take length given to bm_recorder_stop */
    atomic_int           phase;
    atomic_int           start_rc;
} shared;

typedef struct plan {
    char     dir[BM_PATH_LEN];
    uint32_t n_tracks;
    uint64_t stereo_mask;
    uint32_t pace;           /* times real time */
    uint32_t flush_ms;
    uint64_t stop_after;     /* frames; 0 = record until killed */
    uint32_t kill_after_us;
    uint32_t kill_in_stop_us;   /* with stop_after: this long after the stop began */
    bool     killed;
    pid_t    pid;
    shared  *sh;
} plan;

static char g_root[BM_PATH_LEN];
static unsigned g_take_no;
static uint64_t g_rng;

static uint64_t rnd(void)
{
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 7;
    g_rng ^= g_rng << 17;
    return g_rng;
}

static uint32_t rnd_range(uint32_t lo, uint32_t hi)   /* inclusive */
{
    return lo + (uint32_t)(rnd() % ((uint64_t)hi - lo + 1));
}

static uint32_t env_u32(const char *name, uint32_t fallback)
{
    const char *v = getenv(name);
    return v && *v ? (uint32_t)strtoul(v, NULL, 10) : fallback;
}

/* ---- the process that gets killed ---------------------------------------- */

static void fill_spec(bm_take_spec *spec, const plan *p, uint32_t *n_chans)
{
    memset(spec, 0, sizeof *spec);
    bm_strlcpy(spec->dir, p->dir, sizeof spec->dir);
    for (int i = 0; i < 16; i++) spec->take_uuid[i] = (uint8_t)(i * 17);
    spec->start_unix_ms = 1796259301000ll;
    spec->sample_rate = RATE;
    spec->bit_depth = 24;
    spec->n_tracks = p->n_tracks;
    *n_chans = 0;
    for (uint32_t t = 0; t < p->n_tracks; t++) {
        spec->tracks[t].track_id = t + 1;
        spec->tracks[t].channels = (p->stereo_mask >> t) & 1u ? 2 : 1;
        *n_chans += spec->tracks[t].channels;
    }
}

static void child_main(const plan *p)
{
    static bm_sample_t buf[BM_MAX_TRACKS * 2][BLOCK];
    const bm_sample_t *chans[BM_MAX_TRACKS * 2];
    bm_take_spec spec;
    uint32_t n_chans = 0;
    fill_spec(&spec, p, &n_chans);
    for (uint32_t c = 0; c < n_chans; c++) chans[c] = buf[c];

    bm_log_set_level((bm_log_level)-1);
    bm_recorder_config cfg = { RATE, BLOCK, n_chans, 0, p->flush_ms };
    bm_recorder *r = bm_recorder_create(&cfg);
    int rc = r ? bm_recorder_start(r, &spec) : BM_ERR_NOMEM;
    atomic_store(&p->sh->start_rc, rc);
    if (rc != BM_OK) {
        atomic_store(&p->sh->phase, PH_FAILED);
        _exit(3);
    }
    atomic_store(&p->sh->phase, PH_RECORDING);

    /* The "audio thread": one block every block period / pace. */
    const uint64_t block_ns = 1000000000ull * BLOCK / RATE / p->pace;
    const uint64_t t0 = bm_time_ns();
    for (uint64_t k = 0;; k++) {
        const uint64_t frame = k * BLOCK;
        if (p->stop_after && frame >= p->stop_after) {
            atomic_store(&p->sh->stop_frames, frame);
            atomic_store(&p->sh->phase, PH_STOPPING);
            rc = bm_recorder_stop(r, frame);
            atomic_store(&p->sh->phase, rc == BM_OK ? PH_STOPPED : PH_FAILED);
            for (;;) pause();                   /* until the kill arrives */
        }
        for (uint32_t c = 0; c < n_chans; c++)
            for (uint32_t i = 0; i < BLOCK; i++) buf[c][i] = counter_float(c, frame + i);
        if (bm_recorder_rt_write(r, frame, BLOCK, chans, n_chans))
            atomic_store(&p->sh->pushed, frame + BLOCK);
        else
            atomic_fetch_add(&p->sh->refused, 1);
        bm_sleep_until_ns(t0 + (k + 1) * block_ns);
    }
}

/* ---- the test ------------------------------------------------------------- */

typedef struct outcome {
    uint64_t iterations, killed_in_start, killed_recording, killed_stopping, clean;
    uint64_t recovered, recovery_killed, empty_takes;
    double   worst_loss_ms, sum_loss_ms;
    uint64_t loss_samples;
    uint64_t frames_verified;
    uint64_t recovery_ns;      /* how long the last undisturbed pass took */
} outcome;

static bool exists(const char *dir, const char *name)
{
    char path[BM_PATH_LEN];
    return bm_path_join(path, sizeof path, dir, name) && bm_fs_stat(path, NULL) == BM_OK;
}

static void rm_take(const char *dir)
{
    bm_test_rmtree(dir);
}

/* Runs the recovery pass in a process of its own and kills that one, too. */
static void recover_and_kill(const char *dir, uint32_t after_us)
{
    pid_t pid = fork();
    if (pid == 0) {
        bm_log_set_level((bm_log_level)-1);
        bm_recover_take(dir, NULL);
        _exit(0);
    }
    if (pid < 0) return;
    bm_sleep_ns((uint64_t)after_us * 1000u);
    kill(pid, SIGKILL);
    int status;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
}

static void check_take(const plan *p, outcome *o, uint32_t slack_ms)
{
    const uint64_t pushed = atomic_load(&p->sh->pushed);
    const int phase = atomic_load(&p->sh->phase);
    const uint64_t stop_frames = atomic_load(&p->sh->stop_frames);
    o->iterations++;

    BM_CHECK(phase != PH_FAILED);
    BM_CHECK_EQ_U(atomic_load(&p->sh->refused), 0);     /* the disk kept up */
    if (phase == PH_INIT) o->killed_in_start++;
    else if (phase == PH_RECORDING) o->killed_recording++;
    else if (phase == PH_STOPPING) o->killed_stopping++;
    else if (phase == PH_STOPPED) o->clean++;

    if (bm_fs_stat(p->dir, NULL) == BM_ERR_NOT_FOUND) {
        /* Killed before the directory existed: there is no take. */
        BM_CHECK_EQ_I(phase, PH_INIT);
        BM_CHECK_EQ_U(pushed, 0);
        return;
    }

    const bool marker = exists(p->dir, "RECORDING");
    if (phase == PH_STOPPED) BM_CHECK(!marker);         /* stop had returned */
    if (phase == PH_RECORDING) BM_CHECK(marker);

    if (marker) {
        /* One time in three the repair is itself cut short first. */
        if (rnd() % 3 == 0) {
            const uint32_t span = (uint32_t)(o->recovery_ns / 1000u) * 12 / 10 + 200;
            recover_and_kill(p->dir, rnd_range(0, span));
            o->recovery_killed++;
        }
        bm_recover_report rep;
        const uint64_t t0 = bm_time_ns();
        const int rc = bm_recover_take(p->dir, &rep);
        const uint64_t dt = bm_time_ns() - t0;
        BM_CHECK_EQ_I(rc, BM_OK);
        if (rep.takes_repaired) {
            o->recovery_ns = dt;
            o->recovered++;
        }
    }
    BM_CHECK(!exists(p->dir, "RECORDING"));
    BM_CHECK_EQ_I(exists(p->dir, "RECOVERED"), marker);

    /* Every track file that is there. */
    uint64_t len = UINT64_MAX;
    uint32_t n_files = 0, n_valid = 0, ch = 0;
    for (uint32_t t = 0; t < p->n_tracks; t++) {
        const uint32_t channels = (p->stereo_mask >> t) & 1u ? 2 : 1;
        char path[BM_PATH_LEN];
        track_path(path, sizeof path, p->dir, t + 1);
        bm_fs_info info;
        if (bm_fs_stat(path, &info) == BM_OK) {
            n_files++;
            wavchk c;
            c.err[0] = '\0';
            if (info.size >= 128 && wavchk_open(&c, path)) {
                n_valid++;
                if (len == UINT64_MAX) len = c.frames;
                if (c.frames != len)
                    BM_FAIL_("track %u has %llu frames, the others %llu", (unsigned)t + 1,
                             (unsigned long long)c.frames, (unsigned long long)len);
                wavchk_close(&c);

                /* Sample-exact up to the cut. */
                char msg[256];
                track_expect x = { channels, { ch, ch + 1 }, 0, len, NULL, 0 };
                const uint64_t bad = verify_counter_track(path, &x, msg, sizeof msg);
                if (bad) BM_FAIL_("track %u: %s", (unsigned)t + 1, msg);
                else o->frames_verified += len * channels;
            } else if (info.size >= 128) {
                BM_FAIL_("track %u is not a valid file after recovery: %s", (unsigned)t + 1,
                         c.err);
            }
            /* A file shorter than its header can only come from a kill
             * while the take was being created; checked below. */
        }
        ch += channels;
    }
    if (len == UINT64_MAX) len = 0;

    if (phase != PH_INIT) {
        /* The take had been announced completely before any audio. */
        BM_CHECK_EQ_U(n_files, p->n_tracks);
        BM_CHECK_EQ_U(n_valid, p->n_tracks);
    } else {
        BM_CHECK_EQ_U(len, 0);
        BM_CHECK_EQ_U(pushed, 0);
    }

    if (!marker && phase >= PH_STOPPING) {
        /* A clean stop: exactly the length it was told. */
        BM_CHECK_EQ_U(len, stop_frames);
        return;
    }
    if (len == 0) o->empty_takes++;

    /* Never more than was recorded (one block may have been accepted
     * without the test hearing of it), and what is missing is bounded. */
    BM_CHECK(len <= pushed + BLOCK);
    const double loss_ms = len >= pushed ? 0.0 : (double)(pushed - len) * 1000.0 /
                                                 ((double)RATE * p->pace);
    if (loss_ms > (double)(p->flush_ms + slack_ms))
        BM_FAIL_("lost %.1f ms of recording (pushed %llu, kept %llu), flush interval %u ms",
                 loss_ms, (unsigned long long)pushed, (unsigned long long)len,
                 (unsigned)p->flush_ms);
    if (loss_ms > o->worst_loss_ms) o->worst_loss_ms = loss_ms;
    o->sum_loss_ms += loss_ms;
    o->loss_samples++;
}

static int by_kill_time(const void *a, const void *b)
{
    const plan *x = a, *y = b;
    return x->kill_after_us < y->kill_after_us ? -1 : x->kill_after_us > y->kill_after_us;
}

/* `count` iterations, `parallel` recording processes at a time. */
static void run_iterations(uint32_t count, uint32_t parallel, uint32_t flush_ms,
                           uint32_t window_ms, uint32_t slack_ms, outcome *o)
{
    shared *sh = mmap(NULL, parallel * sizeof *sh, PROT_READ | PROT_WRITE,
                      MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    plan *plans = calloc(parallel, sizeof *plans);
    BM_REQUIRE(sh != MAP_FAILED && plans != NULL);

    for (uint32_t done = 0; done < count;) {
        const uint32_t n = count - done < parallel ? count - done : parallel;
        memset(sh, 0, parallel * sizeof *sh);
        for (uint32_t i = 0; i < n; i++) {
            plan *p = &plans[i];
            memset(p, 0, sizeof *p);
            take_path(p->dir, sizeof p->dir, g_root, ++g_take_no);
            p->n_tracks = rnd_range(1, 16);
            p->stereo_mask = rnd() & 0x5555;                 /* some stereo tracks */
            p->pace = rnd_range(1, 4);
            p->flush_ms = flush_ms;
            p->sh = &sh[i];
            const uint32_t kind = rnd_range(0, 99);
            if (kind < 10) {
                /* while the take is being created (a RAM disk does that in
                 * well under a millisecond, a real disk takes longer) */
                p->kill_after_us = rnd_range(0, 3000);
            } else if (kind < 20) {
                p->kill_after_us = rnd_range(0, 40000);
            } else if (kind < 70) {
                /* somewhere in the take */
                p->kill_after_us = rnd_range(25000, window_ms * 1000);
            } else {
                /* while the take is being stopped, or just after: the kill
                 * is timed from the moment the child says it is stopping */
                const uint32_t stop_ms = rnd_range(40, window_ms > 80 ? window_ms - 40 : 41);
                p->stop_after = (uint64_t)stop_ms * RATE / 1000u * p->pace / BLOCK * BLOCK;
                p->kill_after_us = (window_ms + 2000) * 1000u;      /* a backstop only */
                p->kill_in_stop_us = rnd() & 1u ? rnd_range(0, 500) : rnd_range(0, 30000);
            }
        }
        qsort(plans, n, sizeof *plans, by_kill_time);

        const uint64_t t0 = bm_time_ns();
        for (uint32_t i = 0; i < n; i++) {
            plans[i].pid = fork();
            if (plans[i].pid == 0) {
                child_main(&plans[i]);
                _exit(0);
            }
            BM_REQUIRE(plans[i].pid > 0);
        }
        /* Kill each at its time.  Those that stop their take are watched,
         * and their time is set when they begin to stop. */
        for (uint32_t alive = n; alive > 0;) {
            const uint64_t now = bm_time_ns();
            for (uint32_t i = 0; i < n; i++) {
                plan *p = &plans[i];
                if (p->killed) continue;
                if (p->stop_after && p->kill_in_stop_us != UINT32_MAX &&
                    atomic_load(&p->sh->phase) >= PH_STOPPING) {
                    p->kill_after_us = (uint32_t)((now - t0) / 1000u) + p->kill_in_stop_us;
                    p->kill_in_stop_us = UINT32_MAX;                /* armed */
                }
                if (now >= t0 + (uint64_t)p->kill_after_us * 1000u) {
                    kill(p->pid, SIGKILL);
                    p->killed = true;
                    alive--;
                }
            }
            bm_sleep_ns(20 * 1000);
        }
        for (uint32_t i = 0; i < n; i++) {
            int status = 0;
            while (waitpid(plans[i].pid, &status, 0) < 0 && errno == EINTR) {}
            BM_CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
        }
        for (uint32_t i = 0; i < n; i++) {
            check_take(&plans[i], o, slack_ms);
            rm_take(plans[i].dir);
        }
        done += n;
    }
    free(plans);
    munmap(sh, parallel * sizeof *sh);
}

static void print_outcome(const char *what, const outcome *o, uint32_t flush_ms)
{
    printf("   %s: %llu kills (%llu during take start, %llu recording, %llu during stop, "
           "%llu after a clean stop); %llu takes recovered, %llu of them empty, the pass "
           "itself killed %llu times;\n"
           "   loss with a %u ms flush interval: worst %.1f ms, mean %.1f ms; "
           "%.1f million samples verified exact\n",
           what, (unsigned long long)o->iterations, (unsigned long long)o->killed_in_start,
           (unsigned long long)o->killed_recording, (unsigned long long)o->killed_stopping,
           (unsigned long long)o->clean, (unsigned long long)o->recovered,
           (unsigned long long)o->empty_takes, (unsigned long long)o->recovery_killed,
           (unsigned)flush_ms, o->worst_loss_ms,
           o->loss_samples ? o->sum_loss_ms / (double)o->loss_samples : 0.0,
           (double)o->frames_verified / 1e6);
}

BM_TEST(kill_9_at_random_points)
{
    const bool long_run = env_u32("BM_TEST_LONG", 0) != 0;
    const uint32_t iterations = env_u32("BM_CRASH_ITERATIONS", long_run ? 600 : 24);
    const uint32_t parallel = env_u32("BM_CRASH_PARALLEL", 8);
    const uint32_t slack_ms = env_u32("BM_CRASH_SLACK_MS", SANITIZED ? 1000 : 250);
    const uint32_t flush_ms = 100;

    outcome o;
    memset(&o, 0, sizeof o);
    run_iterations(iterations, parallel, flush_ms, long_run ? 1500 : 450, slack_ms, &o);
    print_outcome("kill -9", &o, flush_ms);
    BM_CHECK_EQ_U(o.iterations, iterations);
    BM_CHECK(o.recovered > 0);
    BM_CHECK(o.frames_verified > 0);
}

/* The same with the flush interval the format document gives (2 s): takes
 * of several seconds, so only in the long run. */
BM_TEST(kill_9_with_the_default_flush_interval)
{
    if (env_u32("BM_TEST_LONG", 0) == 0) {
        printf("   (2 s flush interval: skipped, runs with BM_TEST_LONG=1 / make test-long)\n");
        return;
    }
    const uint32_t iterations = env_u32("BM_CRASH_ITERATIONS_2S", 48);
    const uint32_t slack_ms = env_u32("BM_CRASH_SLACK_MS", SANITIZED ? 1000 : 250);
    outcome o;
    memset(&o, 0, sizeof o);
    run_iterations(iterations, 8, 2000, 9000, slack_ms, &o);
    print_outcome("kill -9, 2 s flush", &o, 2000);
    BM_CHECK_EQ_U(o.iterations, iterations);
    BM_CHECK(o.recovered > 0);
}

int main(int argc, char **argv)
{
    static const bm_test_case cases[] = {
        BM_CASE(kill_9_at_random_points),
        BM_CASE(kill_9_with_the_default_flush_interval),
    };
    if (!bm_test_tmpdir(g_root, sizeof g_root, "crash")) {
        fprintf(stderr, "cannot create a temporary directory\n");
        return 1;
    }
    g_rng = env_u32("BM_CRASH_SEED", 0);
    if (g_rng == 0) g_rng = (uint64_t)bm_wallclock_ms() | 1u;
    printf("   crash test seed %llu (BM_CRASH_SEED repeats the plan)\n", (unsigned long long)g_rng);
    bm_log_set_level((bm_log_level)-1);

    int rc = bm_test_run("crash", cases, BM_ARRAY_LEN(cases), argc, argv);
    bm_test_rmtree(g_root);
    if (bm_fs_stat(g_root, NULL) != BM_ERR_NOT_FOUND) {
        fprintf(stderr, "test output was not removed: %s\n", g_root);
        rc = 1;
    }
    return rc;
}
