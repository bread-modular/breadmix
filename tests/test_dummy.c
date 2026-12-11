/* Unit tests for the dummy audio and MIDI backends. */
#include "bm_test.h"

#include "breadmix/bm_audio_dummy.h"
#include "breadmix/bm_midi_backend.h"
#include "breadmix/bm_platform.h"

#include <stdatomic.h>
#include <stdlib.h>

/* What the test's process callback sees and does. */
typedef struct probe {
    bm_dummy_signal signal;
    uint32_t rate;
    uint64_t blocks;
    uint64_t next_frame;
    uint32_t bad_frame, bad_size, bad_input, dirty_output, xrun_flags;
    uint64_t last_time_ns;
    uint32_t time_went_back;
    atomic_uint_fast64_t calls;   /* read by the test while the stream runs */
} probe;

static void probe_process(void *user, const bm_audio_block *blk)
{
    probe *p = user;
    if (blk->frame != p->next_frame) p->bad_frame++;
    if (blk->nframes != 64) p->bad_size++;
    if (blk->flags & BM_BLOCK_XRUN) p->xrun_flags++;
    if (p->blocks && blk->time_ns < p->last_time_ns) p->time_went_back++;
    p->last_time_ns = blk->time_ns;

    for (uint32_t c = 0; c < blk->n_in; c++)
        for (uint32_t i = 0; i < blk->nframes; i += 7)
            if (blk->in[c][i] != bm_dummy_sample(p->signal, 0.0f, p->rate, c, blk->frame + i))
                p->bad_input++;
    for (uint32_t c = 0; c < blk->n_out; c++)
        for (uint32_t i = 0; i < blk->nframes; i++)
            if (blk->out[c][i] != 0.0f) p->dirty_output++;

    /* out 0 = input 1 at half level, out 1 = a constant. */
    if (blk->n_out >= 2 && blk->n_in >= 2) {
        for (uint32_t i = 0; i < blk->nframes; i++) {
            blk->out[0][i] = 0.5f * blk->in[1][i];
            blk->out[1][i] = 0.25f;
        }
    }
    p->next_frame += blk->nframes;
    p->blocks++;
    atomic_fetch_add(&p->calls, 1);
}

static bm_audio_config basic_config(probe *p)
{
    bm_audio_config cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.sample_rate = 48000;
    cfg.block_frames = 64;
    cfg.process = probe_process;
    cfg.user = p;
    p->rate = 48000;
    return cfg;
}

BM_TEST(dummy_enumerate_defaults)
{
    bm_audio_backend *b = bm_audio_backend_create("dummy");
    BM_REQUIRE(b != NULL);
    BM_CHECK_STR(b->vt->name, "dummy");
    BM_CHECK(bm_audio_backend_create("no-such-backend") == NULL);
    BM_CHECK(bm_audio_backend_create(NULL) == NULL);
    BM_CHECK(strlen(bm_audio_backend_native_name()) > 0);

    bm_audio_device_info dev[4];
    BM_CHECK_EQ_I(b->vt->enumerate(b, dev, 4), 1);
    BM_CHECK_STR(dev[0].id, "dummy:0");
    BM_CHECK_EQ_I(dev[0].in_channels, 8);
    BM_CHECK_EQ_I(dev[0].out_channels, 2);
    BM_CHECK(dev[0].flags & BM_AUDIO_DEV_DEFAULT);
    BM_CHECK(dev[0].n_rates >= 2);
    bool has48k = false;
    for (uint32_t i = 0; i < dev[0].n_rates; i++) has48k |= dev[0].rates[i] == 48000;
    BM_CHECK(has48k);
    b->vt->destroy(b);
}

BM_TEST(dummy_open_errors)
{
    probe p = { 0 };
    bm_audio_backend *b = bm_audio_dummy_create(NULL);
    BM_REQUIRE(b != NULL);
    bm_audio_stream_info info;

    bm_audio_config cfg = basic_config(&p);
    cfg.process = NULL;
    BM_CHECK_EQ_I(b->vt->open(b, &cfg, &info), BM_ERR_INVALID);

    cfg = basic_config(&p);
    snprintf(cfg.master.id, sizeof cfg.master.id, "dummy:7");
    BM_CHECK_EQ_I(b->vt->open(b, &cfg, &info), BM_ERR_NOT_FOUND);

    cfg = basic_config(&p);
    cfg.sample_rate = 12345;
    BM_CHECK_EQ_I(b->vt->open(b, &cfg, &info), BM_ERR_UNSUPPORTED);

    cfg = basic_config(&p);
    cfg.block_frames = BM_MAX_BLOCK + 1;
    BM_CHECK_EQ_I(b->vt->open(b, &cfg, &info), BM_ERR_INVALID);

    cfg = basic_config(&p);
    cfg.master.in_channels = 9;                 /* it has 8 */
    BM_CHECK_EQ_I(b->vt->open(b, &cfg, &info), BM_ERR_UNSUPPORTED);

    cfg = basic_config(&p);
    cfg.master.out_channels = 3;                /* it has 2 */
    BM_CHECK_EQ_I(b->vt->open(b, &cfg, &info), BM_ERR_UNSUPPORTED);

    BM_CHECK_EQ_I(b->vt->start(b), BM_ERR_STATE);           /* not open */
    BM_CHECK_EQ_I(bm_audio_dummy_step(b, 1), BM_ERR_STATE);

    /* Defaults: rate 0 and block 0 pick the documented ones. */
    cfg = basic_config(&p);
    cfg.sample_rate = 0;
    cfg.block_frames = 0;
    BM_CHECK_EQ_I(b->vt->open(b, &cfg, &info), BM_OK);
    BM_CHECK_EQ_U(info.sample_rate, BM_DEFAULT_SAMPLE_RATE);
    BM_CHECK_EQ_U(info.block_frames, BM_DEFAULT_BLOCK_FRAMES);
    BM_CHECK_EQ_I(b->vt->open(b, &cfg, &info), BM_ERR_STATE);   /* already open */
    b->vt->close(b);
    b->vt->close(b);                                             /* harmless twice */
    b->vt->destroy(b);
}

static void run_manual_signal(bm_dummy_signal sig)
{
    probe p = { 0 };
    p.signal = sig;
    bm_dummy_options opt = { 0 };
    opt.pace = BM_DUMMY_PACE_MANUAL;
    opt.signal = sig;
    opt.capture_frames = 200;
    bm_audio_backend *b = bm_audio_dummy_create(&opt);
    BM_REQUIRE(b != NULL);

    bm_audio_config cfg = basic_config(&p);
    bm_audio_stream_info info;
    BM_REQUIRE(b->vt->open(b, &cfg, &info) == BM_OK);
    BM_CHECK_EQ_U(info.n_in, 8);
    BM_CHECK_EQ_U(info.n_out, 2);
    BM_CHECK_EQ_U(info.n_devices, 1);
    BM_CHECK_STR(info.device_ids[0], "dummy:0");
    BM_CHECK_EQ_U(info.in_map[5].device, 0);
    BM_CHECK_EQ_U(info.in_map[5].channel, 5);

    BM_REQUIRE(b->vt->start(b) == BM_OK);
    BM_CHECK_EQ_I(b->vt->start(b), BM_ERR_STATE);
    BM_CHECK_EQ_I(bm_audio_dummy_step(b, 1000), 1000);
    BM_CHECK_EQ_U(p.blocks, 1000);
    BM_CHECK_EQ_U(p.bad_frame, 0);        /* frame counter continuous from 0 */
    BM_CHECK_EQ_U(p.bad_size, 0);         /* always exactly block_frames */
    BM_CHECK_EQ_U(p.bad_input, 0);        /* inputs = bm_dummy_sample() */
    BM_CHECK_EQ_U(p.dirty_output, 0);     /* outputs arrive zeroed */
    BM_CHECK_EQ_U(p.xrun_flags, 0);
    BM_CHECK_EQ_U(p.time_went_back, 0);

    bm_audio_stats st;
    b->vt->get_stats(b, &st);
    BM_CHECK_EQ_U(st.frames, 64000);
    BM_CHECK_EQ_U(st.xruns, 0);
    BM_CHECK(st.dev[0].present);

    /* What the callback wrote is what "the card" got. */
    uint32_t n = 0;
    const bm_sample_t *out0 = bm_audio_dummy_captured(b, 0, &n);
    const bm_sample_t *out1 = bm_audio_dummy_captured(b, 1, NULL);
    BM_REQUIRE(out0 != NULL && out1 != NULL);
    BM_CHECK_EQ_U(n, 200);                /* capture stops at capture_frames */
    uint32_t wrong = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (out0[i] != 0.5f * bm_dummy_sample(sig, 0.0f, 48000, 1, i)) wrong++;
        if (out1[i] != 0.25f) wrong++;
    }
    BM_CHECK_EQ_U(wrong, 0);
    BM_CHECK_NEAR(bm_audio_dummy_output_peak(b, 1), 0.25, 0);
    BM_CHECK(bm_audio_dummy_captured(b, 2, &n) == NULL);

    /* Stop, start again: a new stream starts at frame 0. */
    BM_CHECK_EQ_I(b->vt->stop(b), BM_OK);
    BM_CHECK_EQ_I(bm_audio_dummy_step(b, 1), BM_ERR_STATE);
    p.next_frame = 0;
    BM_CHECK_EQ_I(b->vt->start(b), BM_OK);
    BM_CHECK_EQ_I(bm_audio_dummy_step(b, 3), 3);
    BM_CHECK_EQ_U(p.bad_frame, 0);
    b->vt->destroy(b);
}

BM_TEST(dummy_manual_all_signals)
{
    run_manual_signal(BM_DUMMY_SIG_SINE);
    run_manual_signal(BM_DUMMY_SIG_COUNTER);
    run_manual_signal(BM_DUMMY_SIG_NOISE);
    run_manual_signal(BM_DUMMY_SIG_IMPULSE);
    run_manual_signal(BM_DUMMY_SIG_SILENCE);
}

BM_TEST(dummy_signal_properties)
{
    /* Sine: channel c is (110 + 55 c) Hz, peak = amplitude. */
    for (uint32_t ch = 0; ch < 3; ch++) {
        int rising = 0;
        float peak = 0.0f, prev = bm_dummy_sample(BM_DUMMY_SIG_SINE, 0.8f, 48000, ch, 0);
        /* One second and a few frames: the cycle that starts at frame 0 is
         * not a crossing, the one that ends the second is (the phase step
         * is rounded down, so it lands a hair after frame 48000). */
        for (bm_frames_t f = 1; f <= 48000 + 20; f++) {
            float s = bm_dummy_sample(BM_DUMMY_SIG_SINE, 0.8f, 48000, ch, f);
            if (prev < 0.0f && s >= 0.0f) rising++;
            if (fabsf(s) > peak) peak = fabsf(s);
            prev = s;
        }
        BM_CHECK_EQ_I(rising, 110 + 55 * (int)ch);
        BM_CHECK_NEAR(peak, 0.8, 0.001);
    }
    /* ... and close to a real sine. */
    double worst = 0.0;
    for (bm_frames_t f = 0; f < 4800; f++) {
        double want = sin(2.0 * 3.14159265358979323846 * 110.0 * (double)f / 48000.0);
        double got = bm_dummy_sample(BM_DUMMY_SIG_SINE, 1.0f, 48000, 0, f);
        if (fabs(got - want) > worst) worst = fabs(got - want);
    }
    BM_CHECK(worst < 0.002);

    /* Counter: exact 24-bit values, one step per frame, per-channel offset,
     * also hours into a session. */
    const bm_frames_t far = 48000ull * 3600 * 9;   /* 9 hours */
    for (uint32_t ch = 0; ch < 16; ch += 5) {
        for (bm_frames_t f = far; f < far + 100; f++) {
            int32_t want = (int32_t)((f + 1000003ull * ch) & 0xFFFFFF) - 0x800000;
            float s = bm_dummy_sample(BM_DUMMY_SIG_COUNTER, 0.0f, 48000, ch, f);
            BM_CHECK_EQ_I(bm_float_to_s24(s), want);
        }
    }

    /* Noise: bounded, different per channel, repeatable. */
    float a = bm_dummy_sample(BM_DUMMY_SIG_NOISE, 0.5f, 48000, 0, 1234);
    float c = bm_dummy_sample(BM_DUMMY_SIG_NOISE, 0.5f, 48000, 1, 1234);
    BM_CHECK(a != c);
    BM_CHECK(a == bm_dummy_sample(BM_DUMMY_SIG_NOISE, 0.5f, 48000, 0, 1234));
    for (bm_frames_t f = 0; f < 10000; f++)
        BM_CHECK(fabsf(bm_dummy_sample(BM_DUMMY_SIG_NOISE, 0.5f, 48000, 3, f)) <= 0.5f);

    /* Impulse: one sample per second on every channel. */
    BM_CHECK(bm_dummy_sample(BM_DUMMY_SIG_IMPULSE, 0.0f, 44100, 4, 0) == 1.0f);
    BM_CHECK(bm_dummy_sample(BM_DUMMY_SIG_IMPULSE, 0.0f, 44100, 4, 1) == 0.0f);
    BM_CHECK(bm_dummy_sample(BM_DUMMY_SIG_IMPULSE, 0.0f, 44100, 4, 44100ull * 7) == 1.0f);
    BM_CHECK(bm_dummy_sample(BM_DUMMY_SIG_SILENCE, 0.0f, 48000, 0, 99) == 0.0f);
}

/* The PCM helpers the recorder and the backends share. */
BM_TEST(pcm_conversion_roundtrip)
{
    for (int32_t s = -8388608; s <= 8388607; s += 4099)
        BM_CHECK_EQ_I(bm_float_to_s24(bm_s24_to_float(s)), s);
    BM_CHECK_EQ_I(bm_float_to_s24(bm_s24_to_float(8388607)), 8388607);
    BM_CHECK_EQ_I(bm_float_to_s24(1.0f), 8388607);       /* clipped, not wrapped */
    BM_CHECK_EQ_I(bm_float_to_s24(-1.0f), -8388608);
    BM_CHECK_EQ_I(bm_float_to_s24(7.5f), 8388607);
    BM_CHECK_EQ_I(bm_float_to_s24(-7.5f), -8388608);
    BM_CHECK_EQ_I(bm_float_to_s24(nanf("")), -8388608);  /* defined, no trap */
    for (int32_t s = -32768; s <= 32767; s += 13)
        BM_CHECK_EQ_I(bm_float_to_s16(bm_s16_to_float((int16_t)s)), s);
    BM_CHECK_EQ_I(bm_float_to_s16(2.0f), 32767);
    BM_CHECK_EQ_I(bm_float_to_s16(-2.0f), -32768);

    /* Fader law: ends, unity, monotonic, the two directions agree. */
    BM_CHECK(bm_db_to_gain(BM_GAIN_MIN_DB) == 0.0f);
    BM_CHECK(bm_db_to_gain(-200.0f) == 0.0f);
    BM_CHECK_NEAR(bm_db_to_gain(0.0f), 1.0, 1e-6);
    BM_CHECK_NEAR(bm_db_to_gain(-6.0206f), 0.5, 1e-4);
    BM_CHECK_NEAR(bm_gain_to_db(0.5f, -120.0f), -6.0206, 1e-3);
    BM_CHECK_NEAR(bm_gain_to_db(0.0f, -120.0f), -120.0, 0);
    BM_CHECK_NEAR(bm_fader_pos_to_db(0.0f), BM_GAIN_MIN_DB, 0);
    BM_CHECK_NEAR(bm_fader_pos_to_db(1.0f), BM_GAIN_MAX_DB, 0);
    BM_CHECK_NEAR(bm_cc_to_db(0), BM_GAIN_MIN_DB, 0);
    BM_CHECK_NEAR(bm_cc_to_db(127), BM_GAIN_MAX_DB, 0);
    float prev = -1000.0f;
    for (int cc = 0; cc <= 127; cc++) {
        float db = bm_cc_to_db((uint8_t)cc);
        BM_CHECK(db > prev);
        BM_CHECK_EQ_I(bm_db_to_cc(db), cc);
        BM_CHECK_NEAR(bm_fader_pos_to_db(bm_fader_db_to_pos(db)), db, 1e-3);
        prev = db;
    }
}

BM_TEST(dummy_total_frames_and_xruns)
{
    probe p = { 0 };
    bm_dummy_options opt = { 0 };
    opt.pace = BM_DUMMY_PACE_MANUAL;
    opt.total_frames = 64 * 20 - 10;      /* rounds up to 20 blocks */
    opt.xrun_every_blocks = 4;            /* blocks 4, 8, 12, 16 */
    bm_audio_backend *b = bm_audio_dummy_create(&opt);
    BM_REQUIRE(b != NULL);
    bm_audio_config cfg = basic_config(&p);
    BM_REQUIRE(b->vt->open(b, &cfg, NULL) == BM_OK);
    BM_REQUIRE(b->vt->start(b) == BM_OK);

    BM_CHECK(!bm_audio_dummy_finished(b));
    BM_CHECK_EQ_I(bm_audio_dummy_step(b, 15), 15);
    BM_CHECK(!bm_audio_dummy_finished(b));
    BM_CHECK_EQ_I(bm_audio_dummy_step(b, 15), 5);     /* only 5 were left */
    BM_CHECK(bm_audio_dummy_finished(b));
    BM_CHECK_EQ_I(bm_audio_dummy_step(b, 15), 0);
    BM_CHECK_EQ_I(bm_audio_dummy_wait(b, 10), BM_OK);

    bm_audio_stats st;
    b->vt->get_stats(b, &st);
    BM_CHECK_EQ_U(st.frames, 64 * 20);
    BM_CHECK_EQ_U(st.xruns, 4);
    BM_CHECK_EQ_U(p.xrun_flags, 4);
    BM_CHECK_EQ_U(p.bad_frame, 0);        /* an xrun keeps the counter continuous */
    b->vt->destroy(b);
}

BM_TEST(dummy_several_devices)
{
    probe p = { 0 };
    bm_dummy_options opt = { 0 };
    opt.pace = BM_DUMMY_PACE_MANUAL;
    opt.n_devices = 3;
    opt.in_channels[0] = 4;
    opt.in_channels[1] = 2;
    opt.in_channels[2] = 6;
    opt.out_channels = 4;
    opt.dev_out_channels[1] = 2;
    bm_audio_backend *b = bm_audio_dummy_create(&opt);
    BM_REQUIRE(b != NULL);

    bm_audio_device_info dev[8];
    BM_CHECK_EQ_I(b->vt->enumerate(b, dev, 8), 3);
    BM_CHECK_EQ_I(dev[2].in_channels, 6);
    BM_CHECK_EQ_I(dev[2].out_channels, 0);
    BM_CHECK_EQ_I(dev[1].out_channels, 2);
    BM_CHECK_EQ_I(dev[0].out_channels, 4);
    BM_CHECK_EQ_I(b->vt->enumerate(b, dev, 1), 3);   /* count, even if cut */

    /* Master dummy:0 (4 in, 4 out), plus dummy:2 (3 of 6 in, 0 out) and dummy:1 (2 in, 2 out). */
    bm_audio_config cfg = basic_config(&p);
    cfg.n_extra = 2;
    snprintf(cfg.extra[0].id, sizeof cfg.extra[0].id, "dummy:2");
    cfg.extra[0].in_channels = 3;
    snprintf(cfg.extra[1].id, sizeof cfg.extra[1].id, "dummy:1");
    bm_audio_stream_info info;
    BM_REQUIRE(b->vt->open(b, &cfg, &info) == BM_OK);
    BM_CHECK_EQ_U(info.n_devices, 3);
    BM_CHECK_EQ_U(info.n_in, 9);
    BM_CHECK_EQ_U(info.n_out, 6);
    BM_CHECK_STR(info.device_ids[1], "dummy:2");
    BM_CHECK_STR(info.device_ids[2], "dummy:1");
    BM_CHECK_EQ_U(info.in_map[3].device, 0);
    BM_CHECK_EQ_U(info.in_map[3].channel, 3);
    BM_CHECK_EQ_U(info.in_map[4].device, 1);
    BM_CHECK_EQ_U(info.in_map[4].channel, 0);
    BM_CHECK_EQ_U(info.in_map[6].channel, 2);
    BM_CHECK_EQ_U(info.out_map[3].device, 0);
    BM_CHECK_EQ_U(info.out_map[3].channel, 3);
    BM_CHECK_EQ_U(info.out_map[4].device, 2);
    BM_CHECK_EQ_U(info.out_map[4].channel, 0);
    BM_CHECK_EQ_U(info.out_map[5].device, 2);
    BM_CHECK_EQ_U(info.out_map[5].channel, 1);

    BM_REQUIRE(b->vt->start(b) == BM_OK);
    BM_CHECK_EQ_I(bm_audio_dummy_step(b, 10), 10);
    BM_CHECK_EQ_U(p.bad_input, 0);
    bm_audio_stats st;
    b->vt->get_stats(b, &st);
    BM_CHECK_EQ_U(st.n_devices, 3);
    b->vt->close(b);

    /* The same device twice is refused. */
    cfg.n_extra = 1;
    snprintf(cfg.extra[0].id, sizeof cfg.extra[0].id, "dummy:0");
    BM_CHECK_EQ_I(b->vt->open(b, &cfg, &info), BM_ERR_INVALID);
    b->vt->destroy(b);
}

typedef struct throttle_ctx {
    int calls;
    int refuse;
} throttle_ctx;

static bool throttle_cb(void *user)
{
    throttle_ctx *t = user;
    t->calls++;
    return t->calls > t->refuse;
}

BM_TEST(dummy_fast_pace)
{
    probe p = { 0 };
    throttle_ctx th = { 0, 5 };
    bm_dummy_options opt = { 0 };
    opt.pace = BM_DUMMY_PACE_FAST;
    opt.total_frames = 48000ull * 60;     /* a minute of audio */
    opt.throttle = throttle_cb;
    opt.throttle_user = &th;
    bm_audio_backend *b = bm_audio_dummy_create(&opt);
    BM_REQUIRE(b != NULL);
    bm_audio_config cfg = basic_config(&p);
    BM_REQUIRE(b->vt->open(b, &cfg, NULL) == BM_OK);

    uint64_t t0 = bm_time_ns();
    BM_REQUIRE(b->vt->start(b) == BM_OK);
    BM_CHECK_EQ_I(bm_audio_dummy_wait(b, 30000), BM_OK);
    uint64_t elapsed = bm_time_ns() - t0;
    BM_CHECK(bm_audio_dummy_finished(b));
    BM_CHECK_EQ_I(b->vt->stop(b), BM_OK);

    BM_CHECK_EQ_U(p.blocks, 45000);       /* 60 s * 48000 / 64 */
    BM_CHECK_EQ_U(p.bad_frame, 0);
    BM_CHECK_EQ_U(p.bad_input, 0);
    BM_CHECK(elapsed < 30ull * 1000 * 1000 * 1000);   /* not paced: well under 60 s */
    BM_CHECK(th.calls >= 45000 + 5);      /* asked before every block; 5 refusals */
    b->vt->destroy(b);
}

BM_TEST(dummy_realtime_pace)
{
    probe p = { 0 };
    bm_dummy_options opt = { 0 };
    opt.pace = BM_DUMMY_PACE_REALTIME;
    opt.total_frames = 12000;             /* 0.25 s */
    bm_audio_backend *b = bm_audio_dummy_create(&opt);
    BM_REQUIRE(b != NULL);
    bm_audio_config cfg = basic_config(&p);
    BM_REQUIRE(b->vt->open(b, &cfg, NULL) == BM_OK);

    uint64_t t0 = bm_time_ns();
    BM_REQUIRE(b->vt->start(b) == BM_OK);
    BM_CHECK_EQ_I(bm_audio_dummy_wait(b, 1), BM_ERR_TIMEOUT);    /* still running */
    BM_CHECK_EQ_I(bm_audio_dummy_wait(b, 10000), BM_OK);
    uint64_t elapsed = bm_time_ns() - t0;
    BM_CHECK_EQ_I(b->vt->stop(b), BM_OK);

    BM_CHECK_EQ_U(p.blocks, 188);         /* 12000 / 64 rounded up */
    BM_CHECK_EQ_U(p.bad_frame, 0);
    BM_CHECK(elapsed >= 240ull * 1000 * 1000);          /* paced like a card */
    b->vt->destroy(b);
}

BM_TEST(dummy_stop_while_running)
{
    probe p = { 0 };
    bm_dummy_options opt = { 0 };
    opt.pace = BM_DUMMY_PACE_REALTIME;    /* no total_frames: runs until stop */
    bm_audio_backend *b = bm_audio_dummy_create(&opt);
    BM_REQUIRE(b != NULL);
    bm_audio_config cfg = basic_config(&p);
    BM_REQUIRE(b->vt->open(b, &cfg, NULL) == BM_OK);
    BM_REQUIRE(b->vt->start(b) == BM_OK);

    for (int i = 0; i < 2000 && atomic_load(&p.calls) < 5; i++) bm_sleep_ns(1000 * 1000);
    BM_CHECK(atomic_load(&p.calls) >= 5);
    BM_CHECK_EQ_I(b->vt->stop(b), BM_OK);

    /* After stop returns the callback never runs again. */
    uint64_t at_stop = atomic_load(&p.calls);
    bm_sleep_ns(20 * 1000 * 1000);
    BM_CHECK_EQ_U(atomic_load(&p.calls), at_stop);
    BM_CHECK(!bm_audio_dummy_finished(b));
    BM_CHECK_EQ_I(bm_audio_dummy_wait(b, 0), BM_OK);   /* stopped: returns */
    BM_CHECK_EQ_I(b->vt->stop(b), BM_OK);              /* harmless twice */
    b->vt->destroy(b);
}

/* ---- MIDI --------------------------------------------------------------- */

typedef struct midi_probe {
    int     calls;
    int     changed;
    char    last_port[BM_ID_LEN];
    uint8_t bytes[16];
    size_t  n;
    uint64_t last_time;
    bool    time_ok;
} midi_probe;

static void midi_in(void *user, const bm_midi_port_info *port, uint64_t time_ns,
                    const uint8_t *bytes, size_t n)
{
    midi_probe *m = user;
    m->calls++;
    snprintf(m->last_port, sizeof m->last_port, "%s", port->id);
    m->n = n < sizeof m->bytes ? n : sizeof m->bytes;
    memcpy(m->bytes, bytes, m->n);
    m->time_ok = time_ns > m->last_time;
    m->last_time = time_ns;
}

BM_TEST(dummy_midi)
{
    bm_midi_backend *b = bm_midi_backend_create("dummy");
    BM_REQUIRE(b != NULL);
    BM_CHECK(bm_midi_backend_create("no-such-backend") == NULL);

    bm_midi_port_info ports[4];
    BM_CHECK_EQ_I(b->vt->enumerate(b, ports, 4), 2);
    BM_CHECK_STR(ports[1].id, "dummy-midi:1");

    const uint8_t cc[] = { 0xB0, 7, 100 };        /* CC 7 = 100 on channel 1 */
    BM_CHECK_EQ_I(bm_midi_dummy_inject(b, 0, cc, sizeof cc), BM_ERR_STATE);

    midi_probe m = { 0 };
    bm_midi_config cfg = { midi_in, NULL, &m };
    bm_midi_config bad = { NULL, NULL, NULL };
    BM_CHECK_EQ_I(b->vt->start(b, &bad), BM_ERR_INVALID);
    BM_CHECK_EQ_I(b->vt->start(b, &cfg), BM_OK);
    BM_CHECK_EQ_I(b->vt->start(b, &cfg), BM_ERR_STATE);

    BM_CHECK_EQ_I(bm_midi_dummy_inject(b, 1, cc, sizeof cc), BM_OK);
    BM_CHECK_EQ_I(m.calls, 1);
    BM_CHECK_STR(m.last_port, "dummy-midi:1");
    BM_CHECK_EQ_U(m.n, 3);
    BM_CHECK(memcmp(m.bytes, cc, 3) == 0);
    BM_CHECK(m.time_ok);

    /* Running status arrives as it is: parsing is not the backend's job. */
    const uint8_t running[] = { 7, 101 };
    BM_CHECK_EQ_I(bm_midi_dummy_inject(b, 1, running, sizeof running), BM_OK);
    BM_CHECK_EQ_U(m.n, 2);
    BM_CHECK(m.time_ok);
    BM_CHECK_EQ_I(bm_midi_dummy_inject(b, 2, cc, sizeof cc), BM_ERR_INVALID);

    BM_CHECK_EQ_I(b->vt->stop(b), BM_OK);
    BM_CHECK_EQ_I(bm_midi_dummy_inject(b, 0, cc, sizeof cc), BM_ERR_STATE);
    BM_CHECK_EQ_I(m.calls, 2);
    b->vt->destroy(b);
}

BM_TEST_MAIN("dummy",
             BM_CASE(dummy_enumerate_defaults),
             BM_CASE(dummy_open_errors),
             BM_CASE(dummy_manual_all_signals),
             BM_CASE(dummy_signal_properties),
             BM_CASE(pcm_conversion_roundtrip),
             BM_CASE(dummy_total_frames_and_xruns),
             BM_CASE(dummy_several_devices),
             BM_CASE(dummy_fast_pace),
             BM_CASE(dummy_realtime_pace),
             BM_CASE(dummy_stop_while_running),
             BM_CASE(dummy_midi))
