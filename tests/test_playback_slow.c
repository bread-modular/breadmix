/*
 * A slow and a failing disk under a playing take, at a sound card's pace:
 * dummy backend (real time), engine, mixer, playback.  Reads of the track
 * files are delayed and failed through the platform layer's read hook.
 *
 * What must hold: the audio thread never waits for the disk (every call of
 * the engine returns in a small fraction of the delays that are injected);
 * while the disk is behind, the take is silent and the missing blocks are
 * counted; when the disk is back, the audio is back at the right frames;
 * a read that fails silences that stretch of that track only, and is
 * counted.
 */
#include "bm_test.h"
#include "bm_test_util.h"
#include "test_playback_util.h"

#include "breadmix/bm_audio_dummy.h"
#include "breadmix/bm_engine.h"
#include "breadmix/bm_mixer.h"

#include <stdatomic.h>

#define RATE   48000u
#define BLOCK  256u
#define TRACKS 4u

typedef struct trouble {
    uint64_t t0;                 /* ns: when the play was started */
    uint64_t slow_from_ms, slow_to_ms;
    uint32_t delay_ms;           /* per read of a track file */
    uint64_t fail_from_ms, fail_to_ms;
    char     fail_name[40];      /* the file whose reads fail */
    atomic_uint_fast32_t delayed, failed;
} trouble;

static int trouble_cb(void *user, bm_fs_fault *ft)
{
    trouble *t = user;
    if (ft->op != BM_FS_OP_READ || !strstr(ft->path, "track-") || t->t0 == 0) return BM_OK;
    const uint64_t ms = (bm_time_ns() - t->t0) / 1000000u;
    if (ms >= t->fail_from_ms && ms < t->fail_to_ms && strstr(ft->path, t->fail_name)) {
        atomic_fetch_add(&t->failed, 1);
        return BM_ERR_IO;
    }
    if (ms >= t->slow_from_ms && ms < t->slow_to_ms) {
        atomic_fetch_add(&t->delayed, 1);
        bm_sleep_ns((uint64_t)t->delay_ms * 1000000u);
    }
    return BM_OK;
}

/* The engine, timed: how long the audio thread spends in one block. */
typedef struct timed_engine {
    bm_engine *engine;
    atomic_uint_fast64_t worst_ns;
} timed_engine;

static void timed_process(void *user, const bm_audio_block *blk)
{
    timed_engine *te = user;
    const uint64_t t0 = bm_time_ns();
    bm_engine_process(te->engine, blk);
    const uint64_t d = bm_time_ns() - t0;
    if (d > atomic_load_explicit(&te->worst_ns, memory_order_relaxed))
        atomic_store_explicit(&te->worst_ns, d, memory_order_relaxed);
}

static bool push(bm_engine *e, const bm_ctl_msg *m)
{
    return bm_ctlq_push(bm_engine_ctl_queue(e), m);
}

BM_TEST(audio_thread_never_waits_for_the_disk)
{
    char root[BM_PATH_LEN], dir[BM_PATH_LEN];
    BM_REQUIRE(bm_test_tmpdir(root, sizeof root, "pbslow"));
    BM_REQUIRE(bm_path_join(dir, sizeof dir, root, "takes/0001"));
    bm_log_set_level((bm_log_level)-1);          /* the read errors are counted, not read */

    bm_model *model = calloc(1, sizeof *model);
    BM_REQUIRE(model != NULL);
    bm_model_init(model);
    pbt_track tracks[TRACKS];
    for (uint32_t t = 0; t < TRACKS; t++) {
        BM_REQUIRE(bm_model_add_track(model, NULL, 1, NULL) == (int)t);
        tracks[t] = (pbt_track){ model->tracks[t].id, 1 };
    }
    const bm_frames_t len = 3 * RATE + RATE / 2;                 /* 3.5 s */
    BM_REQUIRE(pbt_make_take(dir, 1, tracks, TRACKS, len, RATE, 24, 0));

    const uint64_t total = len + RATE;                           /* a second before and after */
    bm_dummy_options opt = { 0 };
    opt.pace = BM_DUMMY_PACE_REALTIME;
    opt.signal = BM_DUMMY_SIG_SILENCE;
    opt.total_frames = total;
    opt.capture_frames = (uint32_t)total + BLOCK;
    bm_audio_backend *backend = bm_audio_dummy_create(&opt);
    timed_engine te;
    te.engine = bm_engine_create();
    atomic_init(&te.worst_ns, 0);
    BM_REQUIRE(backend && te.engine);
    bm_audio_config cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.sample_rate = RATE;
    cfg.block_frames = BLOCK;
    cfg.process = timed_process;
    cfg.user = &te;
    bm_audio_stream_info info;
    BM_REQUIRE(backend->vt->open(backend, &cfg, &info) == BM_OK);

    bm_mixer_config mc = { RATE, BLOCK };
    bm_playback_config pc;
    memset(&pc, 0, sizeof pc);
    pc.sample_rate = RATE;
    pc.block_frames = BLOCK;
    pc.ring_ms = 300;                            /* a short read-ahead: it runs dry soon */
    pc.timed_queue = bm_engine_timed_queue(te.engine);
    bm_mixer *mixer = bm_mixer_create(&mc);
    bm_playback *pb = bm_playback_create(&pc);
    BM_REQUIRE(mixer && pb);
    bm_engine_modules mods = { mixer, NULL, pb, NULL };
    BM_REQUIRE(bm_engine_prepare(te.engine, &info, &mods) == BM_OK);
    for (uint16_t t = 0; t < TRACKS; t++) {
        bm_ctl_msg m = { 0 };
        m.frame = BM_FRAME_NOW;
        m.type = BM_CTL_TRACK_CONFIG;
        m.strip_kind = BM_STRIP_TRACK;
        m.strip = t;
        m.value.u = 1;
        m.aux = (uint32_t)BM_NO_INPUT | ((uint32_t)BM_NO_INPUT << 16);
        BM_CHECK(push(te.engine, &m));
        m = bm_ctl_param(BM_STRIP_TRACK, t, BM_PARAM_PAN, 0, -1.0f, BM_ORIGIN_INTERNAL);
        BM_CHECK(push(te.engine, &m));
        m = bm_ctl_param(BM_STRIP_TRACK, t, BM_PARAM_SOURCE, 0, 1.0f, BM_ORIGIN_INTERNAL);
        BM_CHECK(push(te.engine, &m));
    }

    BM_REQUIRE(bm_playback_open(pb, dir, model, NULL) == BM_OK);
    /* The disk's troubles, by the clock: from 0.5 s to 1.5 s every read of
     * a track file takes 120 ms (a chunk of four files: half a second for
     * 170 ms of audio); from 2.2 s to 2.5 s the reads of the third track
     * fail. */
    trouble tr;
    memset(&tr, 0, sizeof tr);
    tr.slow_from_ms = 500;
    tr.slow_to_ms = 1500;
    tr.delay_ms = 120;
    tr.fail_from_ms = 2200;
    tr.fail_to_ms = 2500;
    snprintf(tr.fail_name, sizeof tr.fail_name, "track-%04u.wav", (unsigned)tracks[2].id);
    tr.t0 = bm_time_ns();                        /* before the reader thread can look at it */
    bm_fs_set_read_hook(trouble_cb, &tr);        /* nobody is reading: nothing is located */

    BM_REQUIRE(bm_playback_locate(pb, 0, 1, false) == BM_OK);
    bm_ctl_msg m = { 0 };
    m.frame = BM_FRAME_NOW;
    m.type = BM_CTL_TRANSPORT_PLAY;
    m.aux = 1;
    BM_CHECK(push(te.engine, &m));
    BM_REQUIRE(backend->vt->start(backend) == BM_OK);
    BM_CHECK_EQ_I(bm_audio_dummy_wait(backend, 20000), BM_OK);

    bm_playback_stats st;
    bm_playback_get_stats(pb, &st);
    bm_playback_close(pb);
    bm_fs_set_read_hook(NULL, NULL);

    /* Where the play began and ended. */
    bm_ctl_msg ev, started = { 0 }, stopped = { 0 };
    bool have_start = false, have_stop = false;
    while (bm_ctlq_pop(bm_engine_event_queue(te.engine), &ev)) {
        if (ev.type != BM_EVT_TRANSPORT) continue;
        if (ev.value.u == BM_TRANSPORT_PLAYING) {
            started = ev;
            have_start = true;
        } else if (ev.value.u == BM_TRANSPORT_STOPPED) {
            stopped = ev;
            have_stop = true;
        }
    }
    BM_REQUIRE(have_start && have_stop);
    /* The position kept moving through the gap: the take ended on time, by
     * the sample clock, exactly its length after it began. */
    BM_CHECK_EQ_U(stopped.aux, 1);
    BM_CHECK_EQ_U(stopped.frame - started.frame, (len + BLOCK - 1) / BLOCK * BLOCK);

    /* Every block of the output is one of: the take, in its place; silence
     * (the block was missing); the take faded in over the block (the first
     * one after a gap); the take without the track whose read failed. */
    uint32_t n = 0;
    const bm_sample_t *out = bm_audio_dummy_captured(backend, 0, &n);
    BM_REQUIRE(out && started.frame + len <= n);
    const uint32_t tail = BM_PLAYBACK_TAIL_MS * RATE / 1000u;
    uint64_t full = 0, silent = 0, faded = 0, partial = 0, other = 0;
    uint64_t first_silent = 0, last_silent = 0;
    /* (from the sixth block on: the stream starts with the play, and the
     * mixer opens its master over the first 20 ms) */
    for (bm_frames_t p = 5 * BLOCK; p + BLOCK + tail <= len; p += BLOCK) {
        const bm_sample_t *o = out + started.frame + p;
        bool is_full = true, is_silent = true, is_faded = true, is_partial = true,
             is_partial_faded = true;
        for (uint32_t i = 0; i < BLOCK; i++) {
            float sum = 0.0f, without = 0.0f;
            for (uint32_t t = 0; t < TRACKS; t++) {
                const float v = pbt_sample(1, tracks[t].id, 0, p + i);
                sum += v;
                if (t != 2) without += v;
            }
            const float g = (float)(i + 1) * (1.0f / (float)BLOCK);
            if (o[i] != sum) is_full = false;
            if (o[i] != 0.0f) is_silent = false;
            if (o[i] != without) is_partial = false;
            float f = 0.0f, fp = 0.0f;
            for (uint32_t t = 0; t < TRACKS; t++) {
                const float v = pbt_sample(1, tracks[t].id, 0, p + i) * g;
                f += v;
                if (t != 2) fp += v;
            }
            if (fabsf(o[i] - f) > 1e-6f) is_faded = false;
            if (fabsf(o[i] - fp) > 1e-6f) is_partial_faded = false;
        }
        if (is_full) full++;
        else if (is_silent) {
            if (!silent) first_silent = p;
            last_silent = p;
            silent++;
        } else if (is_faded || is_partial_faded) faded++;
        else if (is_partial) partial++;
        else {
            other++;
            uint32_t nz = 0, eq_full = 0, eq_part = 0;
            for (uint32_t i = 0; i < BLOCK; i++) {
                float sum = 0.0f, without = 0.0f;
                for (uint32_t t = 0; t < TRACKS; t++) {
                    const float v = pbt_sample(1, tracks[t].id, 0, p + i);
                    sum += v;
                    if (t != 2) without += v;
                }
                if (o[i] != 0.0f) nz++;
                if (o[i] == sum) eq_full++;
                if (o[i] == without) eq_part++;
            }
            fprintf(stderr, "    block at %llu: %u non-zero, %u as the take, %u without the track\n",
                    (unsigned long long)p, nz, eq_full, eq_part);
        }
    }
    BM_CHECK_EQ_U(other, 0);
    BM_CHECK(silent > 0);
    BM_CHECK(full > silent);
    BM_CHECK(faded >= 1);
    BM_CHECK(partial > 0);
    /* Counted: every silent block is an underrun (blocks in the first and
     * last 10 ms are not looked at above, hence "at least"). */
    BM_CHECK(st.underruns >= silent && st.underruns <= silent + 7);
    BM_CHECK_EQ_U(st.underrun_frames, st.underruns * BLOCK);
    BM_CHECK(st.read_errors > 0);
    BM_CHECK_EQ_U(st.read_errors, atomic_load(&tr.failed));
    BM_CHECK(atomic_load(&tr.delayed) > 0);
    /* The audio came back while the take was still playing. */
    BM_CHECK(last_silent + 20 * BLOCK < len);

    /* And the audio thread never waited: its longest block is far below
     * one injected delay of 120 ms.  (It runs at normal priority here, so
     * this bound leaves room for the scheduler; a block is 5.3 ms.) */
    const double worst_ms = (double)atomic_load(&te.worst_ns) / 1e6;
    BM_CHECK(worst_ms < 40.0);
    printf("   reads delayed %u times by 120 ms and failed %u times: %llu blocks silent "
           "(%.2f s to %.2f s of the take), %llu in place, %llu faded in after a gap, %llu without "
           "the failed track; longest engine block %.3f ms; %llu blocks read too late\n",
           (unsigned)atomic_load(&tr.delayed), (unsigned)atomic_load(&tr.failed),
           (unsigned long long)silent, (double)first_silent / RATE,
           (double)(last_silent + BLOCK) / RATE, (unsigned long long)full,
           (unsigned long long)faded, (unsigned long long)partial, worst_ms,
           (unsigned long long)st.late_records);

    backend->vt->destroy(backend);
    bm_playback_destroy(pb);
    bm_mixer_destroy(mixer);
    bm_engine_destroy(te.engine);
    free(model);
    bm_test_rmtree(root);
    bm_log_set_level(BM_LOG_INFO);
}

BM_TEST_MAIN("pb-slow", BM_CASE(audio_thread_never_waits_for_the_disk))
