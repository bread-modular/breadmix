/*
 * test_recorder_engine.h - the recorder driven the way the daemon drives
 * it: dummy backend (counter signal) -> bm_engine_process ->
 * bm_recorder_rt_write, with the real engine's take-frame counter.  Shared
 * by test_recorder.c and test_recorder_long.c.  Header only; include it
 * after bm_test.h, bm_test_util.h and test_recorder_util.h.
 */
#ifndef BM_TEST_RECORDER_ENGINE_H
#define BM_TEST_RECORDER_ENGINE_H

#include "breadmix/bm_audio_dummy.h"
#include "breadmix/bm_ctl.h"
#include "breadmix/bm_engine.h"
#include "breadmix/bm_recorder.h"

typedef struct rec_engine {
    bm_audio_backend    *backend;
    bm_engine           *engine;
    bm_recorder         *rec;
    bm_audio_stream_info info;
    uint32_t             n_tracks;
    uint8_t              track_ch[BM_MAX_TRACKS];
    uint32_t             track_in[BM_MAX_TRACKS][2];   /* flat input channels */
    uint32_t             n_in;
} rec_engine;

/* Fast mode back-pressure: the "audio" runs only as fast as the disk. */
static inline bool rec_engine_throttle(void *user)
{
    rec_engine *x = user;
    bm_recorder_stats st;
    bm_recorder_get_stats(x->rec, &st);
    return st.ring_fill < 0.5f;
}

static inline bool rec_engine_push(rec_engine *x, const bm_ctl_msg *m)
{
    return bm_ctlq_push(bm_engine_ctl_queue(x->engine), m);
}

static inline bool rec_engine_transport(rec_engine *x, bm_ctl_type type)
{
    bm_ctl_msg m = { 0 };
    m.frame = BM_FRAME_NOW;
    m.type = (uint16_t)type;
    return rec_engine_push(x, &m);
}

/*
 * Opens backend, engine and recorder for `n_tracks` armed tracks (bit t of
 * stereo_mask = track t is stereo) on consecutive input channels, and
 * starts the stream.  total_frames 0 = until stopped.  ring_ms 0 = the
 * recorder's default.
 */
static inline bool rec_engine_open(rec_engine *x, uint32_t n_tracks, uint64_t stereo_mask,
                                   bm_dummy_pace pace, uint64_t total_frames, uint32_t ring_ms,
                                   uint32_t flush_ms)
{
    memset(x, 0, sizeof *x);
    x->n_tracks = n_tracks;
    for (uint32_t t = 0; t < n_tracks; t++) {
        x->track_ch[t] = (stereo_mask >> t) & 1u ? 2 : 1;
        for (uint32_t c = 0; c < x->track_ch[t]; c++) x->track_in[t][c] = x->n_in++;
    }

    bm_dummy_options opt = { 0 };
    opt.pace = pace;
    opt.signal = BM_DUMMY_SIG_COUNTER;
    opt.n_devices = 1;
    opt.in_channels[0] = (uint16_t)x->n_in;
    opt.total_frames = total_frames;
    opt.throttle = rec_engine_throttle;
    opt.throttle_user = x;
    x->backend = bm_audio_dummy_create(&opt);
    x->engine = bm_engine_create();
    if (!x->backend || !x->engine) return false;

    bm_audio_config cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.sample_rate = 48000;
    cfg.block_frames = 256;
    cfg.process = bm_engine_process;
    cfg.user = x->engine;
    if (x->backend->vt->open(x->backend, &cfg, &x->info) != BM_OK) return false;
    if (x->info.n_in != x->n_in) return false;

    bm_recorder_config rc = { x->info.sample_rate, x->info.block_frames, x->n_in, ring_ms,
                              flush_ms };
    x->rec = bm_recorder_create(&rc);
    if (!x->rec) return false;

    bm_engine_modules mods = { NULL, x->rec, NULL, NULL };
    if (bm_engine_prepare(x->engine, &x->info, &mods) != BM_OK) return false;

    for (uint32_t t = 0; t < n_tracks; t++) {
        bm_ctl_msg m = { 0 };
        m.frame = BM_FRAME_NOW;
        m.type = BM_CTL_TRACK_CONFIG;
        m.strip_kind = BM_STRIP_TRACK;
        m.strip = (uint16_t)t;
        m.value.u = x->track_ch[t];
        m.aux = x->track_in[t][0] |
                (uint32_t)(x->track_ch[t] == 2 ? x->track_in[t][1] : BM_NO_INPUT) << 16;
        if (!rec_engine_push(x, &m)) return false;
        m = bm_ctl_param(BM_STRIP_TRACK, (uint16_t)t, BM_PARAM_REC_ARM, 0, 1.0f, BM_ORIGIN_INTERNAL);
        if (!rec_engine_push(x, &m)) return false;
    }
    return true;
}

static inline void rec_engine_close(rec_engine *x)
{
    if (x->backend) x->backend->vt->destroy(x->backend);
    bm_recorder_destroy(x->rec);
    bm_engine_destroy(x->engine);
    memset(x, 0, sizeof *x);
}

/* The take spec for the fixture's tracks: ids 1.., in slot order. */
static inline void rec_engine_spec(const rec_engine *x, bm_take_spec *spec, const char *dir,
                                   uint8_t bits)
{
    memset(spec, 0, sizeof *spec);
    bm_strlcpy(spec->dir, dir, sizeof spec->dir);
    for (int i = 0; i < 16; i++) spec->take_uuid[i] = (uint8_t)(0xA0 + i);
    spec->start_unix_ms = 1796259301000ll;
    spec->sample_rate = x->info.sample_rate;
    spec->bit_depth = bits;
    spec->n_tracks = x->n_tracks;
    for (uint32_t t = 0; t < x->n_tracks; t++) {
        spec->tracks[t].track_id = t + 1;
        spec->tracks[t].channels = x->track_ch[t];
        snprintf(spec->tracks[t].name, sizeof spec->tracks[t].name, "Track %u", (unsigned)t + 1);
    }
}

/* Waits (up to timeout_ms) for the engine's next transport event of the
 * given state; false on timeout. */
static inline bool rec_engine_wait_transport(rec_engine *x, bm_transport_state state,
                                             bm_ctl_msg *ev, uint32_t timeout_ms)
{
    const uint64_t deadline = bm_time_ns() + (uint64_t)timeout_ms * 1000000ull;
    for (;;) {
        while (bm_ctlq_pop(bm_engine_event_queue(x->engine), ev))
            if (ev->type == BM_EVT_TRANSPORT && ev->value.u == (uint32_t)state) return true;
        if (bm_time_ns() > deadline) return false;
        bm_sleep_ns(200 * 1000);
    }
}

/* ---- verifying many large files at once ---------------------------------- */

typedef struct verify_job {
    char         path[BM_PATH_LEN];
    track_expect expect;
    uint64_t     bad;
    char         msg[256];
} verify_job;

static inline void verify_job_run(void *arg)
{
    verify_job *j = arg;
    j->bad = verify_counter_track(j->path, &j->expect, j->msg, sizeof j->msg);
}

/* Verifies every track of a take recorded through the fixture, the files in
 * parallel.  Returns the number of files that are not exactly right. */
static inline uint32_t rec_engine_verify(const rec_engine *x, const char *dir, uint64_t frame0,
                                         uint64_t frames)
{
    verify_job *jobs = calloc(x->n_tracks, sizeof *jobs);
    bm_thread **th = calloc(x->n_tracks, sizeof *th);
    uint32_t wrong = 0;
    if (!jobs || !th) {
        free(jobs);
        free(th);
        return x->n_tracks;
    }
    for (uint32_t t = 0; t < x->n_tracks; t++) {
        track_path(jobs[t].path, sizeof jobs[t].path, dir, t + 1);
        jobs[t].expect.channels = x->track_ch[t];
        jobs[t].expect.in_ch[0] = x->track_in[t][0];
        jobs[t].expect.in_ch[1] = x->track_in[t][1];
        jobs[t].expect.frame0 = frame0;
        jobs[t].expect.frames = frames;
        th[t] = bm_thread_create("verify", BM_PRIO_NORMAL, verify_job_run, &jobs[t]);
        if (!th[t]) verify_job_run(&jobs[t]);
    }
    for (uint32_t t = 0; t < x->n_tracks; t++) {
        bm_thread_join(th[t]);
        if (jobs[t].bad != 0) {
            wrong++;
            fprintf(stderr, "    track %u: %llu wrong frames: %s\n", (unsigned)t + 1,
                    (unsigned long long)jobs[t].bad, jobs[t].msg);
        }
    }
    free(jobs);
    free(th);
    return wrong;
}

#endif /* BM_TEST_RECORDER_ENGINE_H */
