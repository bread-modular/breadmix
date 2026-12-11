/*
 * test_rt_faults.c - the audio thread takes no page fault.
 *
 * Everything the realtime thread reads or writes has to be in memory before
 * the stream starts (docs/ARCHITECTURE.md 2.3).  malloc and calloc do not
 * see to that, and neither does a memset to zero after malloc: GCC makes a
 * calloc of the pair.  Here the kernel is asked how many page faults the
 * thread that plays the audio thread has taken (getrusage, RUSAGE_THREAD:
 * Linux), over the stretch in which every buffer is used for the first
 * time: the first trip round a ring, and the first 45 s of a 16-track take
 * through the whole of bm_app, which is once round the recorder's ring.
 */
#define _GNU_SOURCE
#include "bm_test.h"
#include "bm_test_util.h"

#include "breadmix/bm_app.h"
#include "breadmix/bm_audio_dummy.h"
#include "breadmix/bm_ctl.h"
#include "breadmix/bm_platform.h"
#include "breadmix/bm_ring.h"

#include <sys/resource.h>

static long faults(void)
{
    struct rusage u;
    if (getrusage(RUSAGE_THREAD, &u) != 0) return -1;
    return u.ru_minflt + u.ru_majflt;
}

BM_TEST(ring_is_in_memory_when_it_is_created)
{
    enum { MB = 64 };
    bm_ring *r = bm_ring_create((size_t)MB << 20);
    BM_REQUIRE(r != NULL);
    static uint8_t chunk[4096], back[4096];
    memset(chunk, 0x5a, sizeof chunk);
    const long before = faults();
    /* once round, and a bit */
    for (size_t done = 0; done < ((size_t)MB << 20) + 8 * sizeof chunk; done += sizeof chunk) {
        BM_REQUIRE(bm_ring_write(r, chunk, sizeof chunk));
        BM_REQUIRE(bm_ring_read(r, back, sizeof back));
    }
    const long took = faults() - before;
    printf("   %d MiB ring, first trip round: %ld page faults\n", MB, took);
    if (!BM_TEST_SANITIZED) BM_CHECK(took <= 2);     /* a calloc'ed ring takes 16384 */
    bm_ring_destroy(r);
}

BM_TEST(control_queue_is_in_memory_when_it_is_created)
{
    bm_ctlq *q = bm_ctlq_create(131072);
    BM_REQUIRE(q != NULL);
    bm_ctl_msg m, out;
    memset(&m, 0, sizeof m);
    const long before = faults();
    for (uint32_t i = 0; i < 131072 + 16; i++) {
        BM_REQUIRE(bm_ctlq_push(q, &m));
        BM_REQUIRE(bm_ctlq_pop(q, &out));
    }
    const long took = faults() - before;
    printf("   queue of 131072 messages, first trip round: %ld page faults\n", took);
    if (!BM_TEST_SANITIZED) BM_CHECK(took <= 2);
    bm_ctlq_destroy(q);
}

/* The whole daemon without its server: bm_app on the dummy backend, the
 * blocks stepped by this thread, which so is the audio thread. */
BM_TEST(audio_thread_takes_no_page_fault_in_the_first_trip_round_the_recorder_ring)
{
    enum { TRACKS = 16, BLOCK = 256 };
    char dir[BM_PATH_LEN];
    BM_REQUIRE(bm_test_tmpdir(dir, sizeof dir, "rtfaults"));
    bm_log_set_level(BM_LOG_ERROR);

    bm_dummy_options o;
    memset(&o, 0, sizeof o);
    o.pace = BM_DUMMY_PACE_MANUAL;
    o.signal = BM_DUMMY_SIG_COUNTER;
    o.n_devices = 1;
    o.in_channels[0] = TRACKS;
    bm_audio_backend *audio = bm_audio_dummy_create(&o);
    bm_midi_backend *midi = bm_midi_dummy_create();
    bm_app_config ac = { audio, midi, dir, NULL };
    bm_app *app = bm_app_create(&ac);
    BM_REQUIRE(app != NULL);
    bm_settings set = { .sample_rate = BM_DEFAULT_SAMPLE_RATE, .bit_depth = BM_DEFAULT_BIT_DEPTH,
                        .block_frames = BM_DEFAULT_BLOCK_FRAMES, .n_devices = 1,
                        .devices = { { .id = "dummy:0" } }, .clock_master = "dummy:0" };
    BM_REQUIRE(bm_app_set_settings(app, &set) == BM_OK);
    uint32_t id[TRACKS];
    for (uint16_t i = 0; i < TRACKS; i++) {
        bm_input_ref in = { "dummy:0", i };
        BM_REQUIRE(bm_app_track_add(app, NULL, 1, &in, &id[i]) == BM_OK);
    }
    BM_REQUIRE(bm_app_engine_start(app) == BM_OK);
    BM_REQUIRE(bm_app_session_new(app, "s", 48000, 24) == BM_OK);
    BM_REQUIRE(bm_audio_dummy_step(audio, 8) == 8);
    BM_REQUIRE(bm_app_record(app) == BM_OK);

    /* 16 channels of 256 floats a block: the recorder's 128 MiB are gone
     * round after 8000 blocks (43 s of audio).  10000 blocks, with fader
     * moves, events read and the disk thread given its time. */
    static bm_app_event ev[64];
    static bm_meter_snapshot snap;
    bm_status *st = malloc(sizeof *st);
    BM_REQUIRE(st != NULL);
    long took = 0, worst = 0;
    uint64_t worst_at = 0;
    for (uint32_t b = 0; b < 10000; b++) {
        bm_app_set_param(app, BM_STRIP_TRACK, id[b % TRACKS], BM_PARAM_GAIN, 0,
                         -(float)(b % 400) / 10.0f, BM_ORIGIN_UI, 0);
        const long before = faults();
        BM_REQUIRE(bm_audio_dummy_step(audio, 1) == 1);
        const long n = faults() - before;
        took += n;
        if (n > worst) worst = n, worst_at = b;
        while (bm_app_poll(app, ev, 64) > 0) {
        }
        while (bm_app_read_meters(app, &snap)) {
        }
        if (b % 64 == 63) {
            for (;;) {      /* as fast as the disk takes it */
                bm_app_get_status(app, st);
                if (st->rec.ring_fill < 0.25f) break;
                bm_sleep_ns(1000000);
            }
        }
    }
    for (int i = 0; i < 5000; i++) {        /* the disk thread writes what is left */
        bm_app_get_status(app, st);
        if (st->rec.frames_written >= 10000u * BLOCK) break;
        bm_sleep_ns(1000000);
    }
    BM_CHECK_EQ_U(st->rec.dropped_blocks, 0);
    BM_CHECK_EQ_U(st->engine.rec_dropped_blocks, 0);
    BM_CHECK_EQ_U(st->rec.frames_written, 10000u * BLOCK);
    printf("   10000 blocks of a 16-track take (%.0f s, once round the recorder's ring): "
           "%ld page faults on the audio thread (most in one block: %ld, block %llu)\n",
           10000.0 * BLOCK / 48000.0, took, worst, (unsigned long long)worst_at);
    /* With an untouched ring it is one fault per 4 KiB: 32000 of them. */
    if (!BM_TEST_SANITIZED) BM_CHECK(took <= 8);     /* a sanitizer's shadow memory faults on its own */

    BM_CHECK_EQ_I(bm_app_stop(app), BM_OK);
    for (int i = 0; i < 400; i++) {
        bm_transport_info ti;
        BM_REQUIRE(bm_audio_dummy_step(audio, 1) == 1);
        bm_app_get_transport(app, &ti);
        if (ti.state == BM_TRANSPORT_STOPPED && ti.recording_take == 0) break;
    }
    free(st);
    bm_app_destroy(app);
    midi->vt->destroy(midi);
    audio->vt->destroy(audio);
    bm_test_rmtree(dir);
    bm_log_set_level(BM_LOG_INFO);
}

BM_TEST_MAIN("rt-faults", BM_CASE(ring_is_in_memory_when_it_is_created),
             BM_CASE(control_queue_is_in_memory_when_it_is_created),
             BM_CASE(audio_thread_takes_no_page_fault_in_the_first_trip_round_the_recorder_ring))
