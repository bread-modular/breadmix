/*
 * test_integration_long.c - hours of multitrack recording through the whole
 * daemon: bm_app with every module, the server and the page's routes, the
 * dummy backends (test_integration_rig.h), faster than real time, the disk
 * setting the pace.
 *
 *   make test        90 s x 16 tracks (14 mono, 2 stereo), 0.4 million
 *                    controller moves
 *   make test-long   BM_TEST_LONG=1: 8 h 20 min (every file past 4 GiB and
 *                    so RF64), 146 million moves on 68 parameters, 82 GB
 *                    under BM_TEST_TMPDIR, which must be a real disk; with
 *                    less room the take is shortened, and the output says
 *                    so.  BM_LONG_SECONDS overrides the length.
 *
 * Then: nothing dropped anywhere; every track file sample for sample; every
 * record of the log and every event of the .mid against what the
 * controller sent, to the frame; the audio thread's block times; memory
 * and open files at 5 % and at the end; the take played back whole (the
 * mix that was heard, block for block, to its last second) and from other
 * places, among them across the 4 GiB border of the files and the very
 * end; the arrangement's routes timed; a new daemon that opens the session
 * and plays its end and its beginning.
 *
 * BM_INT_WATCH: a command that is started with the daemon's URL and a file
 * name before the take and left to run (a browser on the arrangement view:
 * tests/web/watch.mjs); what it writes to the file is printed.
 * BM_ARR_BROWSER: as in test_arrange_long.c, run on the finished session
 * (frame times of the arrangement view: tests/web/arrange.mjs).
 */
#include "bm_test.h"
#include "bm_test_util.h"
#include "bm_test_ws.h"
#include "test_recorder_util.h"
#include "test_integration_rig.h"

#include "breadmix/bm_json.h"
#include "breadmix/bm_session.h"

#define TRACKS 16u
#define STEREO ((1ull << 7) | (1ull << 15))

static uint64_t env_u64(const char *name, uint64_t fallback)
{
    const char *v = getenv(name);
    return v && *v ? strtoull(v, NULL, 10) : fallback;
}

static double secs_since(uint64_t t0)
{
    return (double)(bm_time_ns() - t0) / 1e9;
}

static bool is_playing(const bm_transport_info *t, void *user)
{
    (void)user;
    return t->state == BM_TRANSPORT_PLAYING;
}

/* ---- the track files, all at once -------------------------------------------- */

typedef struct file_job {
    char         path[BM_PATH_LEN];
    track_expect expect;
    uint64_t     bad, size;
    bool         rf64;
    char         msg[256];
} file_job;

static void file_job_run(void *arg)
{
    file_job *j = arg;
    wavchk w;
    if (wavchk_open(&w, j->path)) {
        j->rf64 = w.rf64;
        j->size = w.file_size;
        wavchk_close(&w);
    }
    j->bad = verify_counter_track(j->path, &j->expect, j->msg, sizeof j->msg);
}

/* ---- a play, compared block for block ----------------------------------------- */

/* Plays `blocks` blocks from where the transport stands (or to the end). */
static void play_on(irig *r, uint64_t length, uint64_t blocks)
{
    for (uint64_t b = 0; b < blocks; b++) {
        ir_wait_for_reader(r, length);
        if (r->st.engine.transport_state != BM_TRANSPORT_PLAYING) break;
        BM_REQUIRE(ir_step(r));
    }
}

/* Stops, goes to `frame`, plays `blocks` blocks from there. */
static void play_from(irig *r, uint64_t length, uint64_t frame, uint64_t blocks)
{
    const uint64_t plays = r->plays_seen;
    r->stop_coming = true;
    BM_CHECK_EQ_I(bm_app_stop(r->app), BM_OK);
    BM_REQUIRE(ir_step_until(r, ir_is_stopped, NULL, 8000));
    BM_CHECK_EQ_I(bm_app_seek(r->app, frame), BM_OK);
    BM_REQUIRE(ir_steps(r, 16));
    BM_CHECK_EQ_I(bm_app_play(r->app, BM_FRAME_NOW), BM_OK);
    BM_REQUIRE(ir_step_until(r, is_playing, NULL, 8000));
    for (int k = 0; k < 20000 && r->plays_seen == plays; k++) {
        BM_REQUIRE(ir_step(r));
        if (k % 4 == 3) bm_sleep_ns(200 * 1000);
    }
    BM_CHECK(r->plays_seen == plays + 1);
    BM_CHECK_EQ_U(r->play_from, frame);
    play_on(r, length, blocks);
}

/* ---- the arrangement's routes, as a page asks ------------------------------------ */

/* GET; the time it took in ms, or -1.  The status must be 200. */
static double timed_get(uint16_t port, const char *target, size_t *len)
{
    const uint64_t t0 = bm_time_ns();
    tc_response r = tc_http(port, "GET", target, NULL);
    const double ms = (double)(bm_time_ns() - t0) / 1e6;
    const bool ok = r.status == 200;
    if (len) *len = r.body_len;
    tc_response_free(&r);
    return ok ? ms : -1.0;
}

/* Whether /api/arrange says that every waveform and the automation of take 1
 * are ready. */
static bool arrangement_ready(uint16_t port, uint64_t frames, uint32_t tracks)
{
    tc_response r = tc_http(port, "GET", "/api/arrange", NULL);
    bm_json *v = r.body ? bm_json_parse(r.body, r.body_len, NULL, 0) : NULL;
    const bm_json *t = bm_json_at(bm_json_get(v, "takes"), 0), *tr = bm_json_get(t, "tracks");
    bool ok = v && bm_json_len(tr) == tracks && !strcmp(bm_json_str(bm_json_get(t, "auto"), ""), "ready");
    for (size_t k = 0; ok && k < bm_json_len(tr); k++)
        ok = !strcmp(bm_json_str(bm_json_get(bm_json_at(tr, k), "peaks"), ""), "ready") &&
             (uint64_t)bm_json_num(bm_json_get(bm_json_at(tr, k), "frames"), 0) == frames;
    bm_json_free(v);
    tc_response_free(&r);
    return ok;
}

BM_TEST(hours_through_the_whole_daemon)
{
    const bool long_run = env_u64("BM_TEST_LONG", 0) != 0;
    /* As breadmixd does: where the limit allows it.  (A sanitizer answers
     * "done" and does nothing.) */
    const bool locked = bm_mem_lock_all() == BM_OK && !BM_TEST_SANITIZED;
    uint64_t seconds = env_u64("BM_LONG_SECONDS", long_run ? 30000 : 90);
    const uint64_t byte_rate = 48000ull * 3 * (TRACKS + 2) + 5000ull * 24 + 20000;     /* audio, log, .mid and caches */
    char root[BM_PATH_LEN], take[BM_PATH_LEN], path[BM_PATH_LEN], line[3 * BM_PATH_LEN];
    BM_REQUIRE(bm_test_tmpdir(root, sizeof root, "integration-long"));
    uint64_t free_bytes = 0;
    BM_REQUIRE(bm_fs_free_bytes(root, &free_bytes) == BM_OK);
    const uint64_t keep = long_run ? 20ull << 30 : 1ull << 30;
    if (free_bytes < keep + 60 * byte_rate) {
        printf("   SKIPPED: only %.1f GB free in %s\n", (double)free_bytes / 1e9, root);
        bm_test_rmtree(root);
        return;
    }
    const uint64_t asked = seconds;
    if (seconds * byte_rate > free_bytes - keep) seconds = (free_bytes - keep) / byte_rate;
    const uint64_t blocks = seconds * IR_RATE / IR_BLOCK, frames = blocks * IR_BLOCK;
    const uint64_t moves = ir_moves_before(blocks);
    printf("   %.2f h x %u tracks (%u channels) at 48 kHz / 24 bit, %.1f GB, %llu controller moves%s\n",
           (double)seconds / 3600, (unsigned)TRACKS, (unsigned)TRACKS + 2, (double)(frames * 3 * (TRACKS + 2)) / 1e9,
           (unsigned long long)moves, seconds < asked ? "  ** REDUCED: the disk is too small **" : "");
    fflush(stdout);
    bm_log_set_level(BM_LOG_WARN);

    static irig r;
    bm_model *m = malloc(sizeof *m);
    BM_REQUIRE(m != NULL);
    BM_REQUIRE(ir_open_rig(&r, root, "web", TRACKS, STEREO, blocks + 16, true));
    const uint16_t port = bm_server_port(r.server);
    BM_REQUIRE(bm_app_session_new(r.app, "long", IR_RATE, 24) == BM_OK);
    BM_REQUIRE(bm_app_bus_add(r.app, NULL, NULL) == BM_OK);
    BM_REQUIRE(ir_read_model(&r, m));
    ir_cc_table(&r);
    BM_CHECK_EQ_U(r.n_cc, TRACKS + TRACKS * 3 + 3 + 1);          /* 68: every fader, every send */
    BM_REQUIRE(ir_learn_all(&r));
    for (uint32_t p = 0; p < r.n_cc; p++)
        BM_REQUIRE(ir_send_cc(&r, (uint8_t)p, (uint8_t)((ir_cc_value(p, r.n_cc) + 60u) % 128u)));
    BM_REQUIRE(ir_steps(&r, 32));
    take_path(take, sizeof take, r.session, 1);

    /* a browser on the arrangement view, for as long as it likes */
    char watch_out[BM_PATH_LEN] = "";
    const char *watch = getenv("BM_INT_WATCH");
    if (watch && *watch && bm_path_join(watch_out, sizeof watch_out, root, "watch.txt")) {
        snprintf(line, sizeof line, "%s http://127.0.0.1:%u '%s' >/dev/null 2>&1 &", watch, (unsigned)port, watch_out);
        BM_CHECK_EQ_I(system(line), 0);
        for (int i = 0; i < 300; i++) {                      /* until it looks (it writes a first line) */
            if (bm_fs_stat(watch_out, NULL) == BM_OK) break;
            BM_REQUIRE(ir_steps(&r, 4));
            bm_sleep_ns(100 * 1000000ull);
        }
    }

    /* ---- the take ---- */
    const uint64_t frame0 = r.blocks * IR_BLOCK;
    memset(&r.times, 0, sizeof r.times);
    BM_REQUIRE(bm_app_record(r.app) == BM_OK);
    r.rec_i = 0;
    r.tap_mode = IR_TAP_RECORD;
    uint64_t t0 = bm_time_ns(), waited = 0, last_print = t0, last_look = t0;
    const uint64_t mark = blocks / 20;
    double rss_early = 0, idx_early = 0, look_worst = 0;
    uint32_t fds_early = 0, looks = 0, looks_failed = 0;
    float worst_ring = 0, worst_queue = 0;
    for (uint64_t b = 0; b < blocks; b++) {
        BM_REQUIRE(ir_inject_block(&r, b));
        BM_REQUIRE(ir_step(&r));
        if (b % 16 == 15) {
            ir_wait_for_disk(&r, &waited);
            if (r.st.rec.ring_fill_peak > worst_ring) worst_ring = r.st.rec.ring_fill_peak;
            if (r.st.automation_fill > worst_queue) worst_queue = r.st.automation_fill;
        }
        if (b == mark) {
            /* The numbers to compare the end with: taken when a page has
             * looked and the view has the growing take open (a file per
             * track for the audio and for its peaks, the log), not at
             * whatever moment the view's thread has got to. */
            uint32_t seen = 0, same = 0;
            for (int i = 0; i < 300 && same < 3; i++) {
                tc_response look = tc_http(port, "GET", "/api/arrange", NULL);
                tc_response_free(&look);
                snprintf(line, sizeof line, "/api/arrange/peaks?take=1&k=14&first=0&n=64&tracks=%u", (unsigned)r.track_id[0]);
                (void)timed_get(port, line, NULL);
                bm_sleep_ns(20 * 1000000ull);
                const uint32_t n = ir_open_files();
                same = n == seen && n > 4 * TRACKS ? same + 1 : 0;
                seen = n;
            }
            rss_early = ir_rss_mb();
            idx_early = (double)bm_server_arrange_index_bytes(r.server) / 1048576.0;
            fds_early = seen;                                /* the number that stood still, not a fresh look */
        }
        if (b % 1024 == 0) {
            const uint64_t now = bm_time_ns();
            if (now - last_look > 500000000ull) {            /* a page that looks at the growing take */
                last_look = now;
                snprintf(line, sizeof line, "/api/arrange/peaks?take=1&k=14&first=%llu&n=512&tracks=%u,%u,%u,%u",
                         (unsigned long long)((b * IR_BLOCK) >> 14 > 512 ? ((b * IR_BLOCK) >> 14) - 512 : 0),
                         (unsigned)r.track_id[0], (unsigned)r.track_id[5], (unsigned)r.track_id[7], (unsigned)r.track_id[15]);
                const double ms = timed_get(port, line, NULL);
                looks++;
                if (ms < 0) looks_failed++;
                else if (ms > look_worst) look_worst = ms;
            }
            if (now - last_print > 30000000000ull) {
                last_print = now;
                printf("     ... %.2f h recorded\n", (double)b * IR_BLOCK / IR_RATE / 3600);
                fflush(stdout);
            }
        }
    }
    r.tap_mode = IR_TAP_OFF;
    const ir_times rec_times = r.times;
    const double rec_s = secs_since(t0);
    const double rss_end = ir_rss_mb();
    const double idx_end = (double)bm_server_arrange_index_bytes(r.server) / 1048576.0;
    /* Counted when the count stands still, as the early one was: while a
     * take grows, the arrangement view looks through the session every
     * 30 ms and has a directory, a take.json or a WAV file's header open
     * for a fraction of a millisecond each time. */
    uint32_t fds_end = 0;
    for (int i = 0, same = 0; i < 300 && same < 3; i++) {
        bm_sleep_ns(20 * 1000000ull);
        const uint32_t n = ir_open_files();
        same = n == fds_end ? same + 1 : 0;
        fds_end = n;
    }
    t0 = bm_time_ns();
    BM_CHECK_EQ_I(bm_app_stop(r.app), BM_OK);
    BM_REQUIRE(ir_step_until(&r, ir_is_stopped, NULL, 400000));
    const double stop_s = secs_since(t0);

    bm_transport_info ti;
    bm_app_get_transport(r.app, &ti);
    BM_CHECK_EQ_U(ti.take, 1);
    BM_CHECK_EQ_U(ti.take_length, frames);
    bm_app_get_status(r.app, &r.st);
    BM_CHECK_EQ_U(r.st.rec.dropped_blocks, 0);
    BM_CHECK_EQ_U(r.st.rec.dropped_frames, 0);
    BM_CHECK_EQ_U(r.st.engine.rec_dropped_blocks, 0);
    BM_CHECK_EQ_U(r.st.engine.ctl_dropped, 0);
    BM_CHECK_EQ_U(r.st.automation_dropped, 0);
    BM_CHECK_EQ_U(r.st.engine.xruns, 0);
    BM_CHECK_EQ_U(looks_failed, 0);
    printf("   recorded in %.1f s (%.0f x real time, %.0f %% of it waiting for the disk; recorder ring at most %.0f %% full, "
           "the log's queue %.0f %%); 0 blocks dropped, 0 moves dropped; the stop took %.2f s\n",
           rec_s, (double)seconds / rec_s, 100.0 * (double)waited / 1e9 / rec_s, 100.0 * (double)worst_ring,
           100.0 * (double)worst_queue, stop_s);
    printf("   audio thread, %llu blocks of the take that ran undisturbed: mean %.1f us, 99.99 %% under %.2f us, worst %.1f us "
           "(block %llu); a block lasts 5333 us\n", (unsigned long long)rec_times.n,
           (double)rec_times.sum_ns / (double)(rec_times.n ? rec_times.n : 1) / 1000.0, ir_times_quantile(&rec_times, 0.9999),
           (double)rec_times.worst_ns / 1000.0, (unsigned long long)rec_times.worst_block);
    if (rec_times.usage)
        printf("   and %llu blocks in which the scheduler took the CPU from the test's thread (normal priority, %.0f x real "
               "time): worst %.1f us; in all blocks together the thread waited %llu times and took %llu page faults, %llu "
               "of them with a read from the disk (memory %s)\n",
               (unsigned long long)rec_times.pre_n, (double)seconds / rec_s, (double)rec_times.pre_worst_ns / 1000.0,
               (unsigned long long)rec_times.waits, (unsigned long long)rec_times.faults,
               (unsigned long long)rec_times.reads, locked ? "locked" : "not locked: the limit of this user does not allow it");
    else
        printf("   (this OS does not count a thread's waits and preemptions: the times are those of all blocks)\n");
    printf("   memory %.0f MB after 5 %% of the take, %.0f MB at its end; the arrangement view's index of the automation log "
           "had reserved %.0f and %.0f MB of that (up to twice what it uses; the log has %.0f MB); open files %u and %u; %u "
           "looks of a page at the growing take, slowest %.1f ms\n", rss_early, rss_end, idx_early, idx_end,
           (double)moves * 24.0 / 1048576.0, (unsigned)fds_early, (unsigned)fds_end, (unsigned)looks, look_worst);
    fflush(stdout);
    /* Open files do not grow with the length, and memory does not apart
     * from the arrangement view's index of the automation log (an entry
     * per moving lane in every 512 records: with 68 controls moved all the
     * time, a ninth of the log).  The index is counted by what it has
     * reserved, which can be up to twice what it uses: half of the early
     * number is the allowance for that. */
    BM_CHECK_EQ_U(fds_end, fds_early);
    if (!BM_TEST_SANITIZED) BM_CHECK((rss_end - rss_early) - (idx_end - idx_early) < 16.0 + idx_early / 2);
    /* No block took as long as a block lasts; all but one in ten thousand a
     * tenth of it.  The audio thread waited for nothing of its own accord:
     * a lock or a sleep in the code would be a wait without a page fault,
     * and in thousands.  What is left is the kernel's: while 78 GB go
     * through the page cache it moves pages (compaction) or, where the
     * memory is not locked (the usual limit of a desktop user), takes one
     * away, and the thread that touches such a page waits for it: a
     * handful of times in the whole take, each one a page fault.  With the
     * memory locked none of them reads from the disk. */
    if (!BM_TEST_SANITIZED) {                               /* there the times and the faults are the sanitizer's */
        BM_CHECK(rec_times.pre_n * 10u < rec_times.n);      /* the times are those of nearly all blocks */
        BM_CHECK(rec_times.worst_ns < 5333000u);
        BM_CHECK(ir_times_quantile(&rec_times, 0.9999) < 533.0);
        BM_CHECK(rec_times.waits <= rec_times.faults);
        BM_CHECK(rec_times.faults <= 16u);
    }
    if (locked) BM_CHECK_EQ_U(rec_times.reads, 0);

    /* ---- the files ---- */
    t0 = bm_time_ns();
    file_job *jobs = calloc(TRACKS, sizeof *jobs);
    bm_thread *th[TRACKS];
    BM_REQUIRE(jobs != NULL);
    for (uint32_t t = 0; t < TRACKS; t++) {
        track_path(jobs[t].path, sizeof jobs[t].path, take, r.track_id[t]);
        jobs[t].expect = (track_expect){ r.track_ch[t], { r.track_in[t], r.track_in[t] + 1 }, frame0, frames, NULL, 0 };
        th[t] = bm_thread_create("verify", BM_PRIO_NORMAL, file_job_run, &jobs[t]);
        if (!th[t]) file_job_run(&jobs[t]);
    }
    uint32_t wrong_files = 0, rf64 = 0;
    uint64_t audio_bytes = 0;
    for (uint32_t t = 0; t < TRACKS; t++) {
        bm_thread_join(th[t]);
        if (jobs[t].bad) fprintf(stderr, "    track %u: %s\n", (unsigned)t + 1, jobs[t].msg);
        wrong_files += jobs[t].bad != 0;
        rf64 += jobs[t].rf64;
        audio_bytes += jobs[t].size;
        /* past 4 GiB a file is RF64, and only then */
        BM_CHECK(jobs[t].rf64 == (jobs[t].size > 0xFFFFFFFFull + 8));
    }
    BM_CHECK_EQ_U(wrong_files, 0);
    if (long_run && seconds >= 30000) BM_CHECK_EQ_U(rf64, TRACKS);
    printf("   %u track files, %.2f GB, %u of them past 4 GiB and RF64: read back in %.1f s, every sample as it was played "
           "(%llu samples)\n", (unsigned)TRACKS, (double)audio_bytes / 1e9, (unsigned)rf64, secs_since(t0),
           (unsigned long long)(frames * (TRACKS + 2)));
    free(jobs);
    fflush(stdout);

    /* ---- the automation ---- */
    t0 = bm_time_ns();
    ir_log_result lr;
    BM_CHECK(ir_check_log(&r, take, frames, &lr));
    if (lr.wrong) fprintf(stderr, "    log: %s\n", lr.what);
    BM_CHECK_EQ_U(lr.wrong, 0);
    BM_CHECK_EQ_U(lr.moves, moves);
    BM_CHECK_EQ_U(lr.by_hand, 0);
    BM_CHECK_EQ_U(lr.bad_key, 0);
    BM_CHECK_EQ_U(lr.key_groups, (frames - 1) / (60ull * IR_RATE) + 1);       /* one a minute, to the end */
    const double log_s = secs_since(t0);
    t0 = bm_time_ns();
    BM_CHECK_EQ_I(bm_app_take_export_mid(r.app, 1), BM_OK);                  /* waits for the export that began at the stop */
    const double mid_wait = secs_since(t0);
    t0 = bm_time_ns();
    ir_mid_result mr;
    BM_CHECK(ir_check_mid(&r, take, moves, &mr));
    if (mr.wrong) fprintf(stderr, "    mid: %s\n", mr.what);
    BM_CHECK_EQ_U(mr.wrong, 0);
    BM_CHECK_EQ_U(mr.moves, moves);
    BM_CHECK_EQ_U(mr.tracks, 1 + TRACKS + 3 + 1);
    BM_CHECK_EQ_U(mr.last_tick, (ir_block_of(moves - 1) * IR_BLOCK * 1920 + IR_RATE / 2) / IR_RATE);
    printf("   log %.3f GB: %llu moves and %llu key frames of %llu values, each record on the frame it was sent for (read in "
           "%.1f s); .mid %.3f GB, %llu events on their ticks (ready %.1f s after the stop was answered, read in %.1f s)\n",
           (double)lr.size / 1e9, (unsigned long long)lr.moves, (unsigned long long)lr.key_groups,
           (unsigned long long)(lr.key_groups ? lr.key_records / lr.key_groups : 0), log_s, (double)mr.size / 1e9,
           (unsigned long long)mr.events, mid_wait, secs_since(t0));
    fflush(stdout);

    /* ---- the arrangement view's routes on the finished take ---- */
    t0 = bm_time_ns();
    bool ready = false;
    for (int i = 0; i < 60000 && !ready; i++) {
        ready = arrangement_ready(port, frames, TRACKS);
        if (!ready) bm_sleep_ns(50 * 1000000ull);
    }
    BM_CHECK(ready);
    const double cache_s = secs_since(t0);
    uint32_t k = 0;
    while ((frames >> k) > 1500) k++;
    char ids[256] = "";
    for (uint32_t t = 0; t < TRACKS; t++)
        snprintf(ids + strlen(ids), sizeof ids - strlen(ids), "%s%u", t ? "," : "", (unsigned)r.track_id[t]);
    double whole = 0, worst_any = 0;
    size_t len = 0;
    snprintf(line, sizeof line, "/api/arrange/peaks?take=1&k=%u&first=0&n=1500&tracks=%s", (unsigned)k, ids);
    whole = timed_get(port, line, &len);
    BM_CHECK(whole >= 0);
    static const uint32_t ks[] = { 16, 12, 8, 7, 0 };
    for (size_t i = 0; i < BM_ARRAY_LEN(ks); i++)
        for (int n = 0; n < 6; n++) {
            const uint64_t all = (frames >> ks[i]) + 1, first = n == 0 ? 0 : n == 1 && all > 1600 ? all - 1600 : (all / 7) * (uint64_t)n;
            snprintf(line, sizeof line, "/api/arrange/peaks?take=1&k=%u&first=%llu&n=1600&tracks=%s", (unsigned)ks[i],
                     (unsigned long long)first, ids);
            const double ms = timed_get(port, line, NULL);
            BM_CHECK(ms >= 0);
            if (ms > worst_any) worst_any = ms;
        }
    double auto_ms = 0;
    snprintf(line, sizeof line, "/api/arrange/auto?take=1&k=%u&first=0&n=1500&lanes=track:%u:gain,track:%u:send:%u,master:0:gain",
             (unsigned)k, (unsigned)r.track_id[0], (unsigned)r.track_id[3], (unsigned)r.bus_id[2]);
    auto_ms = timed_get(port, line, NULL);
    BM_CHECK(auto_ms >= 0);
    printf("   arrangement: waveforms and automation ready %.1f s after the take; the whole take, 1500 columns of 16 tracks: "
           "%.1f ms (%.0f kB); 1600 columns anywhere at 5 zooms down to single frames: worst %.1f ms; three automation lanes "
           "over the whole take: %.1f ms\n", cache_s, whole, (double)len / 1000, worst_any, auto_ms);
    BM_CHECK(whole < 2000 && worst_any < 2000 && auto_ms < 2000);
    const double rss_idle = ir_rss_mb();
    fflush(stdout);

    /* ---- what the browser saw meanwhile ----
     * Before anything is played: at this speed a play reports its replayed
     * moves 200 times as fast as a sound card's would, the page is sent the
     * whole state instead of them many times a second, and its frame rate
     * says nothing about the view.  (The same goes for the numbers it took
     * while the take was recorded; they are printed as what they are.) */
    if (watch_out[0]) {
        size_t n = 0;
        uint8_t *text = NULL;
        for (int i = 0; i < 1200; i++) {                     /* it ends by itself when the take has been shown whole */
            free(text);
            text = slurp(watch_out, &n);
            if (text && n > 4 && strstr((char *)text, "\ndone")) break;
            bm_sleep_ns(100 * 1000000ull);
        }
        BM_CHECK(text && strstr((char *)text, "\ndone") != NULL);
        BM_CHECK(text && strstr((char *)text, "FAIL") == NULL);
        if (text) printf("   a browser on the arrangement view from before the take:\n%.*s", (int)n, (char *)text);
        free(text);
    }

    /* ---- played back: the mix that was heard, to the last second ---- */
    BM_CHECK_EQ_I(bm_app_seek(r.app, 0), BM_OK);
    BM_REQUIRE(ir_steps(&r, 16));
    t0 = bm_time_ns();
    r.tap_mode = IR_TAP_COMPARE;
    BM_CHECK_EQ_I(bm_app_play(r.app, BM_FRAME_NOW), BM_OK);
    BM_REQUIRE(ir_step_until(&r, is_playing, NULL, 8000) && ir_play_runs(&r));
    play_on(&r, frames, blocks + 64);
    BM_REQUIRE(ir_step_until(&r, ir_is_stopped, NULL, 8000));
    const double play_s = secs_since(t0);
    BM_CHECK(r.checked >= blocks - IR_SETTLE - 8);
    BM_CHECK_EQ_U(r.differ, 0);
    BM_CHECK_EQ_U(r.unaligned, 0);
    const uint64_t whole_checked = r.checked;
    printf("   played back whole in %.1f s (%.0f x real time): %llu blocks compared with the mix that was heard while "
           "recording, the last one %.0f ms before the end: %llu differ\n", play_s, (double)seconds / play_s,
           (unsigned long long)r.checked, 4.0 * IR_BLOCK * 1000 / IR_RATE, (unsigned long long)r.differ);
    fflush(stdout);

    /* from other places: across the 4 GiB border of a mono file (frame
     * 1 431 655 723 is the first whose bytes lie past 2^32) and of a stereo
     * one, the very end, the start, and anywhere */
    const uint64_t border_mono = ((1ull << 32) - 128) / 3, border_stereo = ((1ull << 32) - 128) / 6;
    uint64_t places[8];
    uint32_t n_places = 0;
    if (frames > border_mono + 2 * IR_RATE) places[n_places++] = border_mono / IR_BLOCK * IR_BLOCK - 300 * IR_BLOCK;
    if (frames > border_stereo + 2 * IR_RATE) places[n_places++] = border_stereo / IR_BLOCK * IR_BLOCK - 300 * IR_BLOCK;
    places[n_places++] = frames - 600 * IR_BLOCK;                  /* the last 3.2 s: plays into the end */
    places[n_places++] = frames / 3 / IR_BLOCK * IR_BLOCK;
    places[n_places++] = 0;
    places[n_places++] = frames / 7 * 5 / IR_BLOCK * IR_BLOCK;
    t0 = bm_time_ns();
    for (uint32_t i = 0; i < n_places; i++) play_from(&r, frames, places[i], 700);
    r.stop_coming = true;
    BM_CHECK_EQ_I(bm_app_stop(r.app), BM_OK);
    BM_REQUIRE(ir_step_until(&r, ir_is_stopped, NULL, 8000));
    r.tap_mode = IR_TAP_OFF;
    BM_CHECK(r.checked >= whole_checked + n_places * 400ull);
    BM_CHECK_EQ_U(r.differ, 0);
    for (uint64_t i = 0; i < r.differ && i < 8; i++)
        fprintf(stderr, "    a block that differs: take frame %llu of the play from frame %llu\n",
                (unsigned long long)r.differ_at[i], (unsigned long long)r.differ_play[i]);
    bm_app_get_status(r.app, &r.st);
    BM_CHECK_EQ_U(r.st.play.underruns, 0);
    BM_CHECK_EQ_U(r.st.play.read_errors, 0);
    BM_CHECK_EQ_U(r.st.play.auto_late, 0);
    printf("   played from %u other places (across the 4 GiB border of the mono and of the stereo files, into the very end, "
           "the start): %llu blocks more, %llu differ; 0 underruns, 0 read errors, 0 late moves; the last locate took "
           "%.1f ms\n", (unsigned)n_places, (unsigned long long)(r.checked - whole_checked),
           (unsigned long long)r.differ, r.st.play.last_locate_ms);
    const double rss_played = ir_rss_mb();
    const uint32_t fds_played = ir_open_files();
    printf("   memory %.0f MB with the arrangement's caches read, %.0f MB after the plays; open files %u\n", rss_idle,
           rss_played, (unsigned)fds_played);
    fflush(stdout);

    /* ---- the daemon goes; another one opens the session ---- */
    uint64_t *hash = r.hash;
    const uint64_t rec_i = r.rec_i;
    r.hash = NULL;
    ir_close_rig(&r);
    const double rss_closed = ir_rss_mb();
    t0 = bm_time_ns();
    BM_REQUIRE(ir_open_rig(&r, root, "web", TRACKS, STEREO, 0, false));
    free(r.hash);
    r.hash = hash;
    r.hash_cap = blocks + 16;
    r.rec_i = rec_i;
    BM_REQUIRE(bm_path_join(path, sizeof path, root, "long"));
    BM_REQUIRE(bm_app_session_open(r.app, path) == BM_OK);
    const double open_s = secs_since(t0);
    BM_REQUIRE(ir_steps(&r, 8));
    BM_REQUIRE(ir_read_model(&r, m));
    ir_cc_table(&r);
    BM_CHECK_EQ_U(m->n_mappings, r.n_cc);
    BM_CHECK_EQ_I(bm_app_take_select(r.app, 1), BM_OK);
    bm_app_get_transport(r.app, &ti);
    BM_CHECK_EQ_U(ti.take, 1);
    BM_CHECK_EQ_U(ti.take_length, frames);
    const uint16_t port2 = bm_server_port(r.server);
    t0 = bm_time_ns();
    ready = false;
    for (int i = 0; i < 6000 && !ready; i++) {
        ready = arrangement_ready(port2, frames, TRACKS);
        if (!ready) bm_sleep_ns(10 * 1000000ull);
    }
    BM_CHECK(ready);
    const double again_s = secs_since(t0);
    const double rss_again = ir_rss_mb();
    r.tap_mode = IR_TAP_COMPARE;
    const uint64_t before = r.checked;
    BM_CHECK_EQ_I(bm_app_seek(r.app, frames - 2000 * IR_BLOCK), BM_OK);
    BM_REQUIRE(ir_steps(&r, 16));
    BM_CHECK_EQ_I(bm_app_play(r.app, BM_FRAME_NOW), BM_OK);
    BM_REQUIRE(ir_step_until(&r, is_playing, NULL, 8000) && ir_play_runs(&r));
    play_on(&r, frames, 2100);                                 /* to the end: it stops by itself */
    BM_REQUIRE(ir_step_until(&r, ir_is_stopped, NULL, 8000));
    play_from(&r, frames, 0, 2000);
    r.stop_coming = true;
    BM_CHECK_EQ_I(bm_app_stop(r.app), BM_OK);
    BM_REQUIRE(ir_step_until(&r, ir_is_stopped, NULL, 8000));
    r.tap_mode = IR_TAP_OFF;
    BM_CHECK(r.checked >= before + 3000);
    BM_CHECK_EQ_U(r.differ, 0);
    printf("   a new daemon: session open after %.2f s, the arrangement's waveforms and automation after %.2f s more; the "
           "last and the first 10 s of the take played: %llu blocks, %llu differ\n", open_s, again_s,
           (unsigned long long)(r.checked - before), (unsigned long long)r.differ);
    printf("   its memory: %.0f MB of this test's process with no daemon, %.0f MB with the new one and the session's "
           "arrangement in it (the index of the automation log is the part that grows with a take)\n", rss_closed, rss_again);
    fflush(stdout);
    ir_close_rig(&r);

    /* ---- the arrangement view in a browser, on the finished session ---- */
    const char *cmd = getenv("BM_ARR_BROWSER");
    if (cmd && *cmd) {
        snprintf(line, sizeof line, "ARR_SESSION='%s' %s", path, cmd);
        fflush(stdout);
        BM_CHECK_EQ_I(system(line), 0);
    }

    free(m);
    bm_test_rmtree(root);
    BM_CHECK_EQ_I(bm_fs_stat(root, NULL), BM_ERR_NOT_FOUND);
    bm_log_set_level(BM_LOG_INFO);
}

BM_TEST_MAIN("int-long", BM_CASE(hours_through_the_whole_daemon))
