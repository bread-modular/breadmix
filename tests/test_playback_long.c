/*
 * A long take played faster than real time, with random seeks: dummy
 * backend (fast, throttled by the playback ring), engine, mixer, playback.
 *
 *   make test        one minute x 16 tracks (150 MB), a dozen seeks
 *   make test-long   BM_TEST_LONG=1: 8 h 20 min x 16 tracks (14 mono, 2
 *                    stereo; 78 GB, every file past 4 GiB and so RF64),
 *                    with an automation log of 1.5 million events, played
 *                    for the take's whole length in stretches between
 *                    random seeks.  BM_TEST_TMPDIR must be a real disk.
 *
 * Every track is hard left at 0 dB, where the mixer passes a signal bit for
 * bit, and every sample is a small exact number: the left output must be
 * the plain sum of the 16 tracks at the frame the transport is at, in every
 * block (but in the 20 ms after a play starts and the 10 ms in which it
 * fades out).  The audio thread checks that itself, block by block, so all
 * of the take that is played is verified.  The automation moves sends into
 * a bus that is muted: it is replayed in full and cannot change the sum.
 */
#include "bm_test.h"
#include "bm_test_util.h"
#include "test_playback_util.h"

#include "breadmix/bm_audio_dummy.h"
#include "breadmix/bm_engine.h"
#include "breadmix/bm_mixer.h"

#include <stdatomic.h>

#define RATE     48000u
#define BLOCK    256u
#define N_TRACKS 16u
#define SKIP_AFTER_START 1920u       /* 40 ms: fade-in and the mixer's ramps */

/* ---- the take ------------------------------------------------------------- */

/* Cheaper than pbt_sample (26 thousand million of them are made and checked
 * again): still a different exact 20-bit number for every frame and track. */
static inline bm_sample_t long_sample(uint32_t track, uint32_t ch, bm_frames_t frame)
{
    const uint32_t x = (uint32_t)(frame + 77u * track + 131u * ch) * (2654435761u + 2u * track + 16u * ch);
    return (bm_sample_t)((int32_t)(x >> 12) - 0x80000) * (1.0f / 8388608.0f);
}

typedef struct gen_job {
    char      dir[BM_PATH_LEN];
    uint32_t  track, id, channels;
    uint64_t  frames;
    bool      ok;
} gen_job;

static void gen_main(void *arg)
{
    gen_job *j = arg;
    char path[BM_PATH_LEN], name[40];
    snprintf(name, sizeof name, "track-%04u.wav", (unsigned)j->id);
    j->ok = false;
    if (!bm_path_join(path, sizeof path, j->dir, name)) return;
    bm_wav_format fmt = { RATE, (uint16_t)j->channels, 24 };
    bm_wav_ident ident;
    memset(&ident, 0, sizeof ident);
    ident.track_id = j->id;
    pbt_uuid(1, ident.take_uuid);
    bm_rf64_writer *w = NULL;
    if (bm_rf64_create(&w, path, &fmt, &ident) != BM_OK) return;
    enum { CHUNK = 65536 };
    bm_sample_t *buf = malloc(sizeof(bm_sample_t) * CHUNK * 2);
    bool ok = buf != NULL;
    for (uint64_t at = 0; ok && at < j->frames;) {
        const uint32_t n = j->frames - at < CHUNK ? (uint32_t)(j->frames - at) : CHUNK;
        const bm_sample_t *chans[2] = { buf, buf + CHUNK };
        for (uint32_t c = 0; c < j->channels; c++)
            for (uint32_t i = 0; i < n; i++) buf[c * CHUNK + i] = long_sample(j->track, c, at + i);
        ok = bm_rf64_write(w, chans, n) == BM_OK;
        at += n;
    }
    free(buf);
    if (bm_rf64_close(w) != BM_OK) ok = false;
    j->ok = ok;
}

/* ---- the engine, checking its own output ---------------------------------- */

typedef struct checker {
    bm_engine  *engine;
    bm_playback *pb;
    bm_frames_t len;
    /* audio thread only */
    bool        was_playing;
    bm_frames_t next_pos;
    uint64_t    skip;                /* frames not to check yet */
    /* shared */
    atomic_bool stopping;            /* a stop is on its way: its fade is not checked */
    atomic_uint_fast64_t checked, bad, plays_seen;
} checker;

static void checking_process(void *user, const bm_audio_block *blk)
{
    checker *c = user;
    bm_engine_process(c->engine, blk);

    bm_engine_stats es;
    bm_engine_get_stats(c->engine, &es);
    const uint32_t n = blk->nframes;
    const bool playing = es.transport_state == BM_TRANSPORT_PLAYING;
    /* The block just played take frames [pos, pos + n) if the transport was
     * playing in it; a play that ended in this block has moved on as well. */
    const bool moved = playing || (c->was_playing && es.transport_frame == c->next_pos + n);
    if (moved && es.transport_frame >= n) {
        const bm_frames_t pos = es.transport_frame - n;
        if (!c->was_playing || pos != c->next_pos) {
            c->skip = SKIP_AFTER_START;           /* a play began in this block */
            atomic_fetch_add_explicit(&c->plays_seen, 1, memory_order_relaxed);
        }
        const bm_sample_t *out = blk->out[0];
        const uint32_t tail = BM_PLAYBACK_TAIL_MS * RATE / 1000u;
        if (c->skip >= n) {
            c->skip -= n;
        } else if (c->skip > 0) {
            c->skip = 0;
        } else if (!atomic_load_explicit(&c->stopping, memory_order_acquire) &&
                   pos + n + tail <= c->len) {
            uint32_t bad = 0;
            for (uint32_t i = 0; i < n; i++) {
                float sum = 0.0f;
                for (uint32_t t = 0; t < N_TRACKS; t++) sum += long_sample(t, 0, pos + i);
                if (out[i] != sum) bad++;
            }
            atomic_fetch_add_explicit(&c->checked, n, memory_order_relaxed);
            if (bad) atomic_fetch_add_explicit(&c->bad, bad, memory_order_relaxed);
        }
        c->next_pos = es.transport_frame;
    }
    c->was_playing = playing;
}

/* Back-pressure: the stream goes only as fast as the disk reader. */
static bool play_throttle(void *user)
{
    checker *c = user;
    bm_engine_stats es;
    bm_engine_get_stats(c->engine, &es);
    if (es.transport_state != BM_TRANSPORT_PLAYING) return true;
    bm_playback_stats st;
    bm_playback_get_stats(c->pb, &st);
    return st.read_pos >= c->len || st.queued_frames >= 16 * BLOCK;
}

/* Resident memory of this process in KiB (Linux; 0 where there is no /proc). */
static long memory_kib(const char *key)
{
    FILE *f = fopen("/proc/self/status", "r");
    if (!f) return 0;
    char line[256];
    long v = 0;
    const size_t klen = strlen(key);
    while (fgets(line, sizeof line, f))
        if (strncmp(line, key, klen) == 0) {
            v = strtol(line + klen + 1, NULL, 10);
            break;
        }
    fclose(f);
    return v;
}

static bool wait_event(bm_engine *e, bm_transport_state state, bm_ctl_msg *out, uint64_t *params)
{
    const uint64_t deadline = bm_time_ns() + 60ull * 1000000000ull;
    bm_ctl_msg ev;
    for (;;) {
        while (bm_ctlq_pop(bm_engine_event_queue(e), &ev)) {
            if (ev.type == BM_EVT_PARAM) (*params)++;
            if (ev.type == BM_EVT_TRANSPORT && ev.value.u == (uint32_t)state) {
                if (out) *out = ev;
                return true;
            }
        }
        if (bm_time_ns() > deadline) return false;
        bm_sleep_ns(100 * 1000);
    }
}

BM_TEST(long_take_with_random_seeks)
{
    const bool is_long = getenv("BM_TEST_LONG") != NULL;
    uint64_t seconds = is_long ? 30000 : 60;
    char root[BM_PATH_LEN], dir[BM_PATH_LEN];
    BM_REQUIRE(bm_test_tmpdir(root, sizeof root, "pblong"));
    BM_REQUIRE(bm_path_join(dir, sizeof dir, root, "takes/0001"));
    BM_REQUIRE(bm_fs_mkdir_p(dir) == BM_OK);

    /* 14 mono tracks and 2 stereo: 18 channels of 24 bits. */
    const uint64_t bytes_per_second = 18ull * 3 * RATE;
    uint64_t free_bytes = 0;
    if (bm_fs_free_bytes(root, &free_bytes) == BM_OK) {
        const uint64_t room = free_bytes > (8ull << 30) ? free_bytes - (8ull << 30) : 0;
        if (seconds * bytes_per_second > room) {
            seconds = room / bytes_per_second;
            printf("   NOT ENOUGH DISK for the whole take: shortened to %llu s\n",
                   (unsigned long long)seconds);
        }
    }
    BM_REQUIRE(seconds >= 30);
    const bm_frames_t len = seconds * RATE + 12345;        /* not a whole number of blocks */

    bm_model *model = calloc(1, sizeof *model);
    BM_REQUIRE(model != NULL);
    bm_model_init(model);
    pbt_track tracks[N_TRACKS];
    for (uint32_t t = 0; t < N_TRACKS; t++) {
        BM_REQUIRE(bm_model_add_track(model, NULL, t >= 14 ? 2 : 1, NULL) == (int)t);
        tracks[t] = (pbt_track){ model->tracks[t].id, t >= 14 ? 2u : 1u };
    }

    /* The files, one thread each. */
    uint64_t t0 = bm_time_ns();
    BM_REQUIRE(pbt_write_take_json(dir, 1, tracks, N_TRACKS, RATE, 24, 0));
    gen_job *jobs = calloc(N_TRACKS, sizeof *jobs);
    bm_thread *th[N_TRACKS];
    BM_REQUIRE(jobs != NULL);
    for (uint32_t t = 0; t < N_TRACKS; t++) {
        bm_strlcpy(jobs[t].dir, dir, sizeof jobs[t].dir);
        jobs[t].track = t;
        jobs[t].id = tracks[t].id;
        jobs[t].channels = tracks[t].channels;
        jobs[t].frames = len;
        th[t] = bm_thread_create("gen", BM_PRIO_NORMAL, gen_main, &jobs[t]);
    }
    bool gen_ok = true;
    for (uint32_t t = 0; t < N_TRACKS; t++) {
        bm_thread_join(th[t]);
        gen_ok = gen_ok && th[t] && jobs[t].ok;
    }
    free(jobs);
    BM_REQUIRE(gen_ok);
    const double gen_s = (double)(bm_time_ns() - t0) / 1e9;

    /* The log: every parameter at 0 and once a minute; between them 48
     * changes a second of the sends into bus 1, which is muted. */
    const uint32_t bus1 = model->buses[0].id, bus2 = model->buses[1].id;
    pbt_log w;
    BM_REQUIRE(pbt_log_create(&w, dir, 1, RATE, 60 * RATE));
    float send[N_TRACKS];
    for (uint32_t t = 0; t < N_TRACKS; t++) send[t] = -30.0f;
    for (bm_frames_t f = 0; f < len; f += 1000) {
        if (f % (60 * RATE) == 0) {
            for (uint32_t t = 0; t < N_TRACKS; t++) {
                pbt_log_event(&w, f, BM_STRIP_TRACK, tracks[t].id, BM_PARAM_GAIN, 0, 0.0f, true);
                pbt_log_event(&w, f, BM_STRIP_TRACK, tracks[t].id, BM_PARAM_PAN, 0, -1.0f, true);
                pbt_log_event(&w, f, BM_STRIP_TRACK, tracks[t].id, BM_PARAM_MUTE, 0, 0.0f, true);
                pbt_log_event(&w, f, BM_STRIP_TRACK, tracks[t].id, BM_PARAM_SOLO, 0, 0.0f, true);
                pbt_log_event(&w, f, BM_STRIP_TRACK, tracks[t].id, BM_PARAM_SEND, bus1, send[t], true);
                pbt_log_event(&w, f, BM_STRIP_TRACK, tracks[t].id, BM_PARAM_SEND, bus2, -60.0f, true);
            }
            pbt_log_event(&w, f, BM_STRIP_BUS, bus1, BM_PARAM_GAIN, 0, 0.0f, true);
            pbt_log_event(&w, f, BM_STRIP_BUS, bus1, BM_PARAM_MUTE, 0, 1.0f, true);
            pbt_log_event(&w, f, BM_STRIP_BUS, bus2, BM_PARAM_GAIN, 0, 0.0f, true);
            pbt_log_event(&w, f, BM_STRIP_BUS, bus2, BM_PARAM_MUTE, 0, 0.0f, true);
            pbt_log_event(&w, f, BM_STRIP_MASTER, 0, BM_PARAM_GAIN, 0, 0.0f, true);
            pbt_log_event(&w, f, BM_STRIP_MASTER, 0, BM_PARAM_MUTE, 0, 0.0f, true);
        }
        const uint32_t t = (uint32_t)(f / 1000) % N_TRACKS;
        send[t] = -40.0f + (float)((f / 1000) % 97) * 0.5f;
        pbt_log_event(&w, f + 500, BM_STRIP_TRACK, tracks[t].id, BM_PARAM_SEND, bus1, send[t], false);
    }
    BM_REQUIRE(pbt_log_close(&w));
    const uint64_t log_bytes = 64 + w.records * 24;

    /* The stream. */
    checker ck;
    memset(&ck, 0, sizeof ck);
    ck.len = len;
    atomic_init(&ck.stopping, false);
    bm_dummy_options opt = { 0 };
    opt.pace = BM_DUMMY_PACE_FAST;
    opt.signal = BM_DUMMY_SIG_SILENCE;
    opt.throttle = play_throttle;
    opt.throttle_user = &ck;
    bm_audio_backend *backend = bm_audio_dummy_create(&opt);
    ck.engine = bm_engine_create();
    BM_REQUIRE(backend && ck.engine);
    bm_audio_config cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.sample_rate = RATE;
    cfg.block_frames = BLOCK;
    cfg.process = checking_process;
    cfg.user = &ck;
    bm_audio_stream_info info;
    BM_REQUIRE(backend->vt->open(backend, &cfg, &info) == BM_OK);
    bm_mixer_config mc = { RATE, BLOCK };
    bm_playback_config pc;
    memset(&pc, 0, sizeof pc);
    pc.sample_rate = RATE;
    pc.block_frames = BLOCK;
    pc.timed_queue = bm_engine_timed_queue(ck.engine);
    bm_mixer *mixer = bm_mixer_create(&mc);
    ck.pb = bm_playback_create(&pc);
    BM_REQUIRE(mixer && ck.pb);
    bm_engine_modules mods = { mixer, NULL, ck.pb, NULL };
    BM_REQUIRE(bm_engine_prepare(ck.engine, &info, &mods) == BM_OK);
    bm_ctlq *q = bm_engine_ctl_queue(ck.engine);
    bm_ctl_msg m;
    for (uint16_t b = 0; b < 2; b++) {
        memset(&m, 0, sizeof m);
        m.frame = BM_FRAME_NOW;
        m.type = BM_CTL_BUS_CONFIG;
        m.strip_kind = BM_STRIP_BUS;
        m.strip = b;
        m.value.u = 1;
        BM_CHECK(bm_ctlq_push(q, &m));
    }
    for (uint16_t t = 0; t < N_TRACKS; t++) {
        memset(&m, 0, sizeof m);
        m.frame = BM_FRAME_NOW;
        m.type = BM_CTL_TRACK_CONFIG;
        m.strip_kind = BM_STRIP_TRACK;
        m.strip = t;
        m.value.u = tracks[t].channels;
        m.aux = (uint32_t)BM_NO_INPUT | ((uint32_t)BM_NO_INPUT << 16);
        BM_CHECK(bm_ctlq_push(q, &m));
        m = bm_ctl_param(BM_STRIP_TRACK, t, BM_PARAM_SOURCE, 0, 1.0f, BM_ORIGIN_INTERNAL);
        BM_CHECK(bm_ctlq_push(q, &m));
        /* the take's own values come with its first key frame */
    }

    const long rss_before = memory_kib("VmRSS:");
    bm_take_info ti;
    t0 = bm_time_ns();
    BM_REQUIRE(bm_playback_open(ck.pb, dir, model, &ti) == BM_OK);
    const double open_ms = (double)(bm_time_ns() - t0) / 1e6;
    BM_CHECK_EQ_U(ti.length, len);
    BM_CHECK_EQ_U(ti.n_matched, N_TRACKS);
    BM_CHECK(ti.has_automation);
    if (is_long) {
        /* every file is RF64 */
        char path[BM_PATH_LEN], name[40];
        snprintf(name, sizeof name, "track-%04u.wav", (unsigned)tracks[0].id);
        BM_REQUIRE(bm_path_join(path, sizeof path, dir, name));
        bm_file *fh = NULL;
        uint8_t magic[4] = { 0 };
        BM_REQUIRE(bm_file_open(&fh, path, BM_FILE_READ) == BM_OK);
        BM_CHECK_EQ_I(bm_file_pread(fh, magic, 4, 0), 4);
        BM_CHECK(memcmp(magic, "RF64", 4) == 0);
        bm_file_close(fh);
    }
    BM_REQUIRE(backend->vt->start(backend) == BM_OK);

    /* Play the take's length in stretches, each from a random place. */
    pbt_rng rng = { 20261203 };
    const bm_frames_t rf64_from = 1431655800ull;     /* a mono file's audio past 4 GiB */
    const uint64_t target = len;                     /* frames to play in total */
    const uint32_t n_stretches = is_long ? 60 : 12;
    uint64_t played = 0, params = 0;
    uint32_t seeks = 0, ends = 0, past_4g = 0;
    double locate_sum = 0, locate_max = 0, seek_sum = 0, seek_max = 0;
    uint32_t epoch = 0;
    const uint64_t play_t0 = bm_time_ns();
    bool ok = true;
    for (uint32_t k = 0; ok; k++) {
        /* where from, and for how long */
        bm_frames_t from, want;
        const uint64_t remaining = target > played ? target - played : 0;
        if (remaining == 0) break;
        want = target / n_stretches / 2 + pbt_below(&rng, target / n_stretches);
        if (want > remaining) want = remaining;
        if (k == 0) from = 0;
        else if (k == 1) from = len - 3 * RATE - 77;                   /* runs into the end */
        else if (k == 2 && len > rf64_from + 20 * RATE) from = rf64_from - 5 * RATE;   /* across 4 GiB */
        else from = pbt_below(&rng, len - RATE);
        if (from + want > len) want = len - from;
        if (from + want > rf64_from && len > rf64_from) past_4g++;

        const uint64_t ts = bm_time_ns();
        epoch++;
        if (bm_playback_locate(ck.pb, from, epoch, true) != BM_OK) {
            BM_FAIL_("locate at %llu failed", (unsigned long long)from);
            break;
        }
        const double locate_ms = (double)(bm_time_ns() - ts) / 1e6;
        atomic_store(&ck.stopping, false);
        memset(&m, 0, sizeof m);
        m.frame = BM_FRAME_NOW;
        m.type = BM_CTL_TRANSPORT_PLAY;
        m.aux = epoch;
        m.data.u64 = from;
        BM_CHECK(bm_ctlq_push(q, &m));
        ok = wait_event(ck.engine, BM_TRANSPORT_PLAYING, NULL, &params);
        const double seek_ms = (double)(bm_time_ns() - ts) / 1e6;
        if (!ok) {
            BM_FAIL_("the play at %llu did not start", (unsigned long long)from);
            break;
        }
        if (k > 0) {
            seeks++;
            locate_sum += locate_ms;
            seek_sum += seek_ms;
            if (locate_ms > locate_max) locate_max = locate_ms;
            if (seek_ms > seek_max) seek_max = seek_ms;
        }

        /* let it play `want` frames (or to the end of the take) */
        bool ended = false;
        bm_ctl_msg ev;
        for (;;) {
            bm_engine_stats es;
            bm_engine_get_stats(ck.engine, &es);
            while (bm_ctlq_pop(bm_engine_event_queue(ck.engine), &ev)) {
                if (ev.type == BM_EVT_PARAM) params++;
                if (ev.type == BM_EVT_TRANSPORT && ev.value.u == BM_TRANSPORT_STOPPED) ended = true;
            }
            if (ended) break;
            if (es.transport_state == BM_TRANSPORT_PLAYING && es.transport_frame >= from + want) break;
            bm_sleep_ns(200 * 1000);
        }
        if (ended) {
            ends++;
            played += len - from;
        } else {
            atomic_store(&ck.stopping, true);
            memset(&m, 0, sizeof m);
            m.frame = BM_FRAME_NOW;
            m.type = BM_CTL_TRANSPORT_STOP;
            BM_CHECK(bm_ctlq_push(q, &m));
            ok = wait_event(ck.engine, BM_TRANSPORT_STOPPED, &ev, &params);
            if (!ok) BM_FAIL_("the stop did not come");
            else played += ev.data.u64 - from;
        }
    }
    const double play_s = (double)(bm_time_ns() - play_t0) / 1e9;
    backend->vt->stop(backend);

    bm_playback_stats st;
    bm_playback_get_stats(ck.pb, &st);
    bm_engine_stats es;
    bm_engine_get_stats(ck.engine, &es);
    const long rss_after = memory_kib("VmRSS:"), rss_peak = memory_kib("VmHWM:");

    BM_CHECK(played >= target);
    BM_CHECK_EQ_U(atomic_load(&ck.bad), 0);
    BM_CHECK(atomic_load(&ck.checked) > played * 9 / 10);
    BM_CHECK_EQ_U(st.underruns, 0);
    BM_CHECK_EQ_U(st.read_errors, 0);
    BM_CHECK_EQ_U(st.late_records, 0);
    BM_CHECK_EQ_U(st.auto_late, 0);
    BM_CHECK_EQ_U(es.timed_dropped, 0);
    BM_CHECK_EQ_U(bm_mixer_timed_overflows(mixer), 0);
    BM_CHECK(ends >= 1);
    /* about one send change per 1000 frames played reached the mixer, plus
     * the state after every seek */
    BM_CHECK(st.auto_events > played / 1000);
    BM_CHECK(params + es.evt_dropped > played / 1100);
    if (is_long) BM_CHECK(past_4g >= 1);
    /* Nothing is loaded: the memory is the ring and the buffers, whatever
     * the take's length. */
    if (rss_before > 0) BM_CHECK(rss_after - rss_before < 64 * 1024);

    const double audio_s = (double)played / RATE;
    const double mb_read = (double)st.frames_read * 18.0 * 3.0 / 1e6;
    printf("   take: %.0f s x 16 tracks (18 channels), %.2f GB written in %.0f s; log %.1f MB, "
           "%llu events; opened in %.1f ms\n",
           (double)len / RATE, (double)len * 54.0 / 1e9, gen_s, (double)log_bytes / 1e6,
           (unsigned long long)w.records, open_ms);
    printf("   played %.0f s of audio in %.1f s (%.0fx real time) in %u stretches: %u seeks "
           "(%u reached past 4 GiB, %u ran into the end)\n",
           audio_s, play_s, audio_s / play_s, seeks + 1, seeks, past_4g, ends);
    printf("   seek: locate %.2f ms on average, %.2f ms worst; until the engine plays there "
           "%.2f ms on average, %.2f ms worst\n",
           seeks ? locate_sum / seeks : 0.0, locate_max, seeks ? seek_sum / seeks : 0.0, seek_max);
    /* (The ring's fill says nothing here: the stream is held back only when
     * the ring is nearly empty, so it is run down on purpose.  The headroom
     * is how much faster than a sound card the reader could deliver.) */
    printf("   reader: %.0f MB/s from disk, real time needs %.2f MB/s: headroom %.0fx; underruns "
           "%llu, blocks read too late %llu, read errors %llu\n",
           mb_read / play_s, 18.0 * 3.0 * RATE / 1e6, (mb_read / play_s) / (18.0 * 3.0 * RATE / 1e6),
           (unsigned long long)st.underruns, (unsigned long long)st.late_records,
           (unsigned long long)st.read_errors);
    printf("   checked %llu frames of output against the 16 tracks: %llu differ; automation: "
           "%llu messages queued, %llu late, %llu reported back (%llu not: event queue full)\n",
           (unsigned long long)atomic_load(&ck.checked), (unsigned long long)atomic_load(&ck.bad),
           (unsigned long long)st.auto_events, (unsigned long long)st.auto_late,
           (unsigned long long)params, (unsigned long long)es.evt_dropped);
    printf("   memory: %ld KiB resident before the take was opened, %ld KiB after playing, peak "
           "%ld KiB (the peak includes writing the take)\n", rss_before, rss_after, rss_peak);

    bm_playback_close(ck.pb);
    backend->vt->destroy(backend);
    bm_playback_destroy(ck.pb);
    bm_mixer_destroy(mixer);
    bm_engine_destroy(ck.engine);
    free(model);
    bm_test_rmtree(root);
}

BM_TEST_MAIN("pb-long", BM_CASE(long_take_with_random_seeks))
