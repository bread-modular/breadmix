/* No hardware I/O: feed the real block adapter and recovery code a fake HAL. */
#include "bm_test.h"
#include "../../../src/os/macos/audio/coreaudio_io.h"
#include "breadmix/bm_platform.h"

#include <pthread.h>
#include <stdlib.h>

#define BLOCK 64u
#define SPEAK 0u
#define MIC 1u
#define A 2u
#define B 3u

typedef struct fake_io {
    ca_plan p;
    ca_io_fn fn;
    void *user;
    atomic_uint *events;
} fake_io;

typedef struct fake {
    pthread_mutex_t lock;
    ca_device card[4];
    unsigned present, opens, starts, closes, auth_calls;
    AudioObjectID default_in, default_out;
    fake_io *running;
    bool reject_start, bad_format;
} fake;

typedef struct observed {
    atomic_uint calls, silent, flags, errors, bad_overlap;
    atomic_bool entered;
    unsigned ni, no;
    uint64_t want_frame, prev_ns;
    float last[4][BLOCK]; /* inspect only after stop */
} observed;

static void process(void *arg, const bm_audio_block *b)
{
    observed *o = arg;
    if (atomic_exchange(&o->entered, true)) {
        atomic_fetch_add(&o->bad_overlap, 1);
        return;
    }
    if (b->frame != o->want_frame || b->nframes != BLOCK || o->ni != b->n_in ||
        o->no != b->n_out || b->time_ns < o->prev_ns || !b->time_ns)
        atomic_fetch_add(&o->errors, 1);
    o->want_frame += b->nframes;
    o->prev_ns = b->time_ns;
    bool silent = true;
    for (unsigned c = 0; c < b->n_in && c < 4; ++c)
        for (unsigned f = 0; f < BLOCK; ++f) {
            if (b->in[c][f] != 0) silent = false;
            o->last[c][f] = b->in[c][f];
        }
    for (unsigned c = 0; c < b->n_out; ++c)
        for (unsigned f = 0; f < BLOCK; ++f) {
            if (b->out[c][f] != 0) atomic_fetch_add(&o->errors, 1);
            b->out[c][f] = b->n_in ? b->in[0][f] : 0;
        }
    if (b->flags & BM_BLOCK_XRUN) atomic_fetch_add(&o->flags, 1);
    if (silent) atomic_fetch_add(&o->silent, 1);
    atomic_fetch_add(&o->calls, 1);
    atomic_store(&o->entered, false);
}

static int scan(void *ctx, ca_devices *s)
{
    fake *f = ctx;
    s->v = calloc(4, sizeof *s->v);
    if (!s->v) return BM_ERR_NOMEM;
    pthread_mutex_lock(&f->lock);
    s->default_in = f->default_in;
    s->default_out = f->default_out;
    for (unsigned i = 0; i < 4; ++i)
        if (f->present & (1u << i)) s->v[s->n++] = f->card[i];
    pthread_mutex_unlock(&f->lock);
    return BM_OK;
}

static int prepare(void *ctx, const ca_plan *p, ca_io_fn fn, void *user, atomic_uint *events,
                   bool authorize_capture, void **handle)
{
    fake *f = ctx;
    fake_io *h = malloc(sizeof *h);
    if (!h) return BM_ERR_NOMEM;
    *h = (fake_io){ *p, fn, user, events };
    pthread_mutex_lock(&f->lock);
    if (authorize_capture) ++f->auth_calls;
    bool bad = f->bad_format;
    if (!bad) ++f->opens;
    pthread_mutex_unlock(&f->lock);
    if (bad) { free(h); return BM_ERR_UNSUPPORTED; }
    *handle = h;
    return BM_OK;
}

static int start(void *ctx, void *handle)
{
    fake *f = ctx;
    pthread_mutex_lock(&f->lock);
    bool failed = f->reject_start;
    if (!failed) { f->running = handle; ++f->starts; }
    pthread_mutex_unlock(&f->lock);
    return failed ? BM_ERR_BUSY : BM_OK;
}

static void close_io(void *ctx, void *handle)
{
    fake *f = ctx;
    pthread_mutex_lock(&f->lock);
    if (f->running == handle) f->running = NULL;
    ++f->closes;
    free(handle);
    pthread_mutex_unlock(&f->lock);
}

static bool valid(void *ctx, void *handle)
{
    (void)handle;
    fake *f = ctx;
    pthread_mutex_lock(&f->lock);
    bool ok = !f->bad_format;
    pthread_mutex_unlock(&f->lock);
    return ok;
}

static const ca_driver driver = { scan, prepare, start, valid, close_io };

static void setup(fake *f)
{
    static const char *const names[] = { "speakers", "microphone", "usbA", "usbB" };
    static const uint16_t in[] = { 0, 2, 2, 1 }, out[] = { 2, 0, 1, 0 };
    f->present = 15;
    f->default_in = 11;
    f->default_out = 10;
    (void)pthread_mutex_init(&f->lock, NULL);
    for (unsigned i = 0; i < 4; ++i) {
        f->card[i].object = 10 + i;
        f->card[i].nominal_rate = 48000;
        f->card[i].period_frames = 4096;
        f->card[i].in_latency = 100;
        f->card[i].out_latency = 150;
        f->card[i].info.in_channels = in[i];
        f->card[i].info.out_channels = out[i];
        f->card[i].info.rates[0] = 48000;
        f->card[i].info.n_rates = 1;
        ca_stable_id(f->card[i].info.id, names[i], NULL);
    }
}

/* Samples with identifiable source lane and ordinal. The fake
 * mutex serializes driver calls outside the production callback. */
static bool cycle(fake *f, unsigned n, unsigned ordinal, bool null_mic, bool invalid,
                  float *first_output, bool *unused_zero)
{
    AudioBufferList *in = calloc(1, offsetof(AudioBufferList, mBuffers) + 4 * sizeof(AudioBuffer));
    AudioBufferList *out = calloc(1, offsetof(AudioBufferList, mBuffers) + 4 * sizeof(AudioBuffer));
    if (!in || !out) { free(in); free(out); return false; }
    float ic[4][2 * BLOCK] = {{0}}, oc[4][2 * BLOCK] = {{0}};
    pthread_mutex_lock(&f->lock);
    fake_io *h = f->running;
    if (h) {
        for (unsigned j = 0; j < h->p.n; ++j) {
            const ca_device *d = &h->p.endpoint[j];
            unsigned card = d->object % 10;
            unsigned ni = d->info.in_channels, no = d->info.out_channels;
            if (ni) {
                for (unsigned frame = 0; frame < n; ++frame)
                    for (unsigned ch = 0; ch < ni; ++ch)
                        ic[j][frame * ni + ch] = (float)(card * 1000 + ch * 500 + ordinal + frame);
                in->mBuffers[in->mNumberBuffers++] = (AudioBuffer){ni, (UInt32)(n * ni * sizeof(float)),
                                                                   card == MIC && null_mic ? NULL : ic[j]};
            }
            if (no) out->mBuffers[out->mNumberBuffers++] = (AudioBuffer){no, (UInt32)(n * no * sizeof(float)), oc[j]};
        }
        if (invalid && in->mNumberBuffers) ++in->mBuffers[0].mDataByteSize;
        AudioTimeStamp ts = {.mSampleTime = ordinal, .mFlags = kAudioTimeStampSampleTimeValid};
        h->fn(h->user, in, out, &ts, &ts);
        if (first_output) *first_output = oc[0][0];
        if (unused_zero) {
            *unused_zero = true;
            for (unsigned i = 0; i < n; ++i)
                if (oc[0][i * 2 + 1] != 0) *unused_zero = false;
        }
    }
    bool had_handle = h != NULL;
    pthread_mutex_unlock(&f->lock);
    free(out);
    free(in);
    return had_handle;
}

static void signal_change(fake *f, unsigned present, bool replug)
{
    pthread_mutex_lock(&f->lock);
    f->present = present;
    if (replug) f->card[SPEAK].object += 10;
    if (f->running) atomic_fetch_or(f->running->events, CA_IO_CHANGED);
    pthread_mutex_unlock(&f->lock);
}

static bool wait_state(bm_audio_backend *b, unsigned mask, unsigned min_frames)
{
    for (unsigned i = 0; i < 1500; ++i) {
        bm_audio_stats s;
        b->vt->get_stats(b, &s);
        unsigned actual = 0;
        for (unsigned j = 0; j < s.n_devices; ++j) if (s.dev[j].present) actual |= 1u << j;
        if (actual == mask && s.frames >= min_frames) return true;
        bm_sleep_ns(1000000);
    }
    return false;
}

static bm_audio_config config(fake *f, observed *o)
{
    bm_audio_config c = { .block_frames = BLOCK, .master = { .out_channels = 1 },
                          .n_extra = 2, .process = process, .user = o };
    memcpy(c.extra[0].id, f->card[A].info.id, BM_ID_LEN);
    c.extra[0].in_channels = 1;
    memcpy(c.extra[1].id, f->card[B].info.id, BM_ID_LEN);
    return c;
}

BM_TEST(identities_formats_and_config)
{
    fake f = {0};
    setup(&f);
    bm_audio_backend *b = ca_create_with_driver(&driver, &f);
    BM_REQUIRE(b);
    char l1[200], l2[200], id1[BM_ID_LEN], id2[BM_ID_LEN];
    memset(l1, 'a', sizeof l1 - 1); l1[sizeof l1 - 1] = 0;
    memcpy(l2, l1, sizeof l1); l2[180] = 'b';
    ca_stable_id(id1, l1, NULL); ca_stable_id(id2, l2, NULL);
    BM_CHECK(strcmp(id1, id2) != 0);
    BM_CHECK(strlen(id1) < BM_ID_LEN);
    ca_stable_id(id2, l1, NULL); BM_CHECK_STR(id1, id2);
    /* The default output has its own unused input. The selected default mic
     * must nevertheless define capture for the saved logical pair. */
    f.card[SPEAK].info.in_channels = 1;
    bm_audio_device_info d[2];
    BM_CHECK_EQ_I(b->vt->enumerate(b, NULL, 0), 5);
    BM_CHECK_EQ_I(b->vt->enumerate(b, d, 2), 5);
    BM_CHECK_EQ_U(d[0].flags, BM_AUDIO_DEV_DEFAULT);
    BM_CHECK_EQ_U(d[0].in_channels, 2);
    BM_CHECK_EQ_U(d[0].out_channels, 2);
    BM_CHECK_STR(d[1].id, "coreaudio:speakers");
    f.card[MIC].nominal_rate = 44100;
    BM_CHECK_EQ_I(b->vt->enumerate(b, d, 2), 5);
    BM_CHECK_EQ_U(d[0].n_rates, 0);
    observed o = {.ni = 4, .no = 2};
    bm_audio_config c = config(&f, &o);
    bm_audio_stream_info s;
    BM_CHECK_EQ_I(b->vt->open(b, &c, &s), BM_ERR_UNSUPPORTED);
    c.sample_rate = 44100;
    BM_CHECK_EQ_I(b->vt->open(b, &c, &s), BM_ERR_UNSUPPORTED);
    f.card[MIC].nominal_rate = 48000;
    BM_CHECK_EQ_I(b->vt->open(b, &c, &s), BM_ERR_UNSUPPORTED);
    c.sample_rate = 0;
    f.card[B].nominal_rate = 44100;
    BM_CHECK_EQ_I(b->vt->open(b, &c, &s), BM_ERR_UNSUPPORTED);
    BM_CHECK_EQ_U(f.opens, 0);
    BM_CHECK_EQ_U(f.auth_calls, 0);
    f.card[B].nominal_rate = 48000;
    c.master.out_channels = 3;
    BM_CHECK_EQ_I(b->vt->open(b, &c, &s), BM_ERR_UNSUPPORTED);
    c.master.out_channels = 1;
    f.card[A].info.flags = BM_AUDIO_DEV_BUSY;
    BM_CHECK_EQ_I(b->vt->open(b, &c, &s), BM_ERR_BUSY);
    f.card[A].info.flags = 0;
    c.extra[1] = c.extra[0];
    BM_CHECK_EQ_I(b->vt->open(b, &c, &s), BM_ERR_INVALID);
    c = config(&f, &o);
    memcpy(c.master.id, d[0].id, BM_ID_LEN);
    f.default_out = 12;
    f.card[SPEAK].object = 20;
    BM_CHECK_EQ_I(b->vt->open(b, &c, &s), BM_OK);
    BM_CHECK_STR(s.device_ids[0], d[0].id);
    BM_CHECK_EQ_U(s.n_out, 2);
    BM_CHECK_EQ_U(s.out_map[0].device, 0);
    BM_CHECK_EQ_U(s.out_map[0].channel, 0);
    BM_CHECK_EQ_U(s.out_map[1].device, 1);
    BM_CHECK_EQ_U(s.out_map[1].channel, 0);
    BM_CHECK_EQ_U(s.in_latency_frames[0], 100 + BLOCK);
    BM_CHECK_EQ_U(s.out_latency_frames[0], 150 + BLOCK);
    BM_CHECK_EQ_U(s.out_latency_frames[1], 150 + BLOCK);
    BM_CHECK_EQ_U(atomic_load(&o.calls), 0);
    f.reject_start = true;
    BM_CHECK_EQ_I(b->vt->start(b), BM_ERR_BUSY);
    BM_CHECK_EQ_U(atomic_load(&o.calls), 0);
    b->vt->destroy(b);
    BM_CHECK_EQ_U(f.opens, f.closes);
    BM_CHECK_EQ_U(f.auth_calls, 1);
    pthread_mutex_destroy(&f.lock);

    AudioStreamBasicDescription fmt = {.mSampleRate = 48000, .mFormatID = kAudioFormatLinearPCM,
        .mFormatFlags = kAudioFormatFlagsNativeFloatPacked, .mBytesPerFrame = 8, .mChannelsPerFrame = 2,
        .mFramesPerPacket = 1, .mBytesPerPacket = 8, .mBitsPerChannel = 32};
    BM_CHECK(ca_hal_float_format(&fmt, 48000));
    BM_CHECK(!ca_hal_float_format(&fmt, 44100));
    fmt.mFormatFlags |= kAudioFormatFlagIsNonInterleaved;
    BM_CHECK(!ca_hal_float_format(&fmt, 48000));
    fmt.mBytesPerFrame = fmt.mBytesPerPacket = 4;
    BM_CHECK(ca_hal_float_format(&fmt, 48000));
    fmt.mFormatFlags ^= kAudioFormatFlagIsFloat;
    BM_CHECK(!ca_hal_float_format(&fmt, 48000));
}

BM_TEST(fixed_blocks_duplex_and_xrun)
{
    fake f = {0}; setup(&f);
    f.card[SPEAK].info.in_channels = 1; /* must not leak into the default mic lanes */
    observed o = {.ni = 4, .no = 2};
    bm_audio_backend *b = ca_create_with_driver(&driver, &f);
    BM_REQUIRE(b);
    bm_audio_config c = config(&f, &o);
    bm_audio_stream_info s = {0};
    BM_CHECK_EQ_I(b->vt->open(b, &c, &s), BM_OK);
    BM_CHECK_EQ_U(s.n_devices, 3);
    BM_CHECK_EQ_U(s.n_in, 4);
    BM_CHECK_EQ_U(s.n_out, 2);
    BM_CHECK_EQ_U(s.in_map[0].device, 0);
    BM_CHECK_EQ_U(s.in_map[1].channel, 1);
    BM_CHECK_EQ_U(s.in_map[2].device, 1);
    BM_CHECK_EQ_U(s.in_map[3].device, 2);
    BM_CHECK_EQ_I(b->vt->start(b), BM_OK);
    float first = -1;
    bool unused = false;
    BM_CHECK(cycle(&f, 17, 0, false, false, &first, &unused));
    BM_CHECK_EQ_U(atomic_load(&o.calls), 0);
    BM_CHECK_NEAR(first, 0, 0);
    BM_CHECK(cycle(&f, 47, 17, false, false, &first, &unused));
    BM_CHECK_EQ_U(atomic_load(&o.calls), 1);
    BM_CHECK_NEAR(first, 0, 0);
    BM_CHECK(cycle(&f, 64, 64, false, false, &first, &unused));
    BM_CHECK_NEAR(first, 1000, 0);
    BM_CHECK(unused);
    BM_CHECK(cycle(&f, 64, 128, true, false, &first, &unused));
    BM_CHECK_NEAR(first, 1064, 0);
    BM_CHECK(cycle(&f, 64, 250, false, false, &first, &unused));
    BM_CHECK_NEAR(first, 0, 0); /* discontinuity discards queued playback */
    BM_CHECK(cycle(&f, 64, 314, false, false, &first, &unused));
    BM_CHECK_NEAR(first, 1250, 0);
    BM_CHECK_EQ_I(b->vt->stop(b), BM_OK);
    BM_CHECK_EQ_U(atomic_load(&o.calls), 5);
    BM_CHECK_EQ_U(atomic_load(&o.flags), 1);
    BM_CHECK_EQ_U(atomic_load(&o.errors), 0);
    BM_CHECK_NEAR(o.last[0][0], 1314, 0);
    BM_CHECK_NEAR(o.last[1][63], 1877, 0);
    BM_CHECK_NEAR(o.last[2][0], 2314, 0);
    BM_CHECK_NEAR(o.last[3][63], 3377, 0);
    bm_audio_stats stats;
    b->vt->get_stats(b, &stats);
    BM_CHECK_EQ_U(stats.frames, 5 * BLOCK);
    BM_CHECK_EQ_U(stats.xruns, 1);
    BM_CHECK(!cycle(&f, 64, 0, false, false, NULL, NULL));
    /* Restart with the original callback/context, but a fresh frame clock. */
    o.want_frame = o.prev_ns = 0;
    atomic_store(&o.calls, 0);
    BM_CHECK_EQ_I(b->vt->start(b), BM_OK);
    BM_CHECK(cycle(&f, 64, 0, false, false, NULL, NULL));
    b->vt->destroy(b);
    BM_CHECK_EQ_U(atomic_load(&o.errors), 0);
    BM_CHECK_EQ_U(atomic_load(&o.calls), 1);
    BM_CHECK_EQ_U(f.opens, f.closes);
    pthread_mutex_destroy(&f.lock);
}

BM_TEST(loss_silence_channel_stability_and_replug)
{
    fake f = {0}; setup(&f);
    observed o = {.ni = 4, .no = 2};
    bm_audio_backend *b = ca_create_with_driver(&driver, &f);
    BM_REQUIRE(b);
    bm_audio_config c = config(&f, &o);
    bm_audio_stream_info s;
    BM_CHECK_EQ_I(b->vt->open(b, &c, &s), BM_OK);
    BM_CHECK_EQ_I(b->vt->start(b), BM_OK);
    BM_CHECK(cycle(&f, 64, 0, false, false, NULL, NULL));
    signal_change(&f, 15u & ~(1u << SPEAK), false);
    uint64_t began = bm_time_ns();
    BM_CHECK(wait_state(b, 6, 12 * BLOCK));
    uint64_t elapsed = bm_time_ns() - began;
    BM_CHECK_EQ_U(atomic_load(&o.flags), 1);
    BM_CHECK(atomic_load(&o.silent) >= 11);
    signal_change(&f, 15u & ~(1u << A), true);
    BM_CHECK(wait_state(b, 5, 12 * BLOCK));
    /* One packet may overlap a silence callback during handoff. Count
     * successful non-silent delivery rather than assuming the first wins. */
    bool recovered = false;
    for (unsigned i = 0; i < 30 && !recovered; ++i) {
        (void)cycle(&f, 64, 700, false, false, NULL, NULL);
        unsigned calls = atomic_load(&o.calls), silent = atomic_load(&o.silent);
        recovered = calls > silent + 1;
        if (!recovered) bm_sleep_ns(1000000);
    }
    BM_CHECK(recovered);
    BM_CHECK_EQ_I(b->vt->stop(b), BM_OK);
    BM_CHECK_EQ_U(atomic_load(&o.errors), 0);
    BM_CHECK_EQ_U(atomic_load(&o.bad_overlap), 0);
    BM_CHECK_NEAR(o.last[0][0], 1700, 0);
    BM_CHECK_NEAR(o.last[2][0], 0, 0);
    BM_CHECK_NEAR(o.last[3][0], 3700, 0);
    unsigned calls = atomic_load(&o.calls);
    bm_sleep_ns(5000000);
    BM_CHECK_EQ_U(atomic_load(&o.calls), calls);
    b->vt->destroy(b);
    BM_CHECK_EQ_U(f.opens, f.closes);
    pthread_mutex_destroy(&f.lock);
    printf("   simulated master loss: 11 silent 64-frame blocks by %.2f ms\n", (double)elapsed / 1000000.0);
}

BM_TEST(malformed_packet_recovers)
{
    fake f = {0}; setup(&f);
    observed o = {.ni = 4, .no = 2};
    bm_audio_backend *b = ca_create_with_driver(&driver, &f);
    BM_REQUIRE(b);
    bm_audio_config c = config(&f, &o);
    bm_audio_stream_info s;
    BM_CHECK_EQ_I(b->vt->open(b, &c, &s), BM_OK);
    BM_CHECK_EQ_I(b->vt->start(b), BM_OK);
    BM_CHECK(cycle(&f, 64, 0, false, false, NULL, NULL));
    BM_CHECK(cycle(&f, 64, 64, false, true, NULL, NULL));
    for (unsigned i = 0; i < 500; ++i) {
        pthread_mutex_lock(&f.lock);
        bool recovered = f.starts >= 2;
        pthread_mutex_unlock(&f.lock);
        if (recovered) break;
        bm_sleep_ns(1000000);
    }
    BM_CHECK(wait_state(b, 7, BLOCK));
    BM_CHECK(cycle(&f, 64, 500, false, false, NULL, NULL));
    BM_CHECK_EQ_I(b->vt->stop(b), BM_OK);
    BM_CHECK_EQ_U(f.starts, 2);
    BM_CHECK_EQ_U(atomic_load(&o.errors), 0);
    BM_CHECK_EQ_U(atomic_load(&o.flags), 1);
    BM_CHECK_NEAR(o.last[0][0], 1500, 0);
    b->vt->destroy(b);
    BM_CHECK_EQ_U(f.opens, f.closes);
    pthread_mutex_destroy(&f.lock);
}

BM_TEST(repeated_start_without_io_and_format_change)
{
    fake f = {0}; setup(&f);
    f.card[SPEAK].period_frames = BLOCK;
    observed o = {.ni = 4, .no = 2};
    bm_audio_backend *b = ca_create_with_driver(&driver, &f);
    BM_REQUIRE(b);
    bm_audio_config c = config(&f, &o);
    bm_audio_stream_info s;
    BM_CHECK_EQ_I(b->vt->open(b, &c, &s), BM_OK);
    BM_CHECK_EQ_I(b->vt->start(b), BM_OK);
    unsigned starts = 0;
    uint64_t began = bm_time_ns();
    while (bm_time_ns() - began < 160000000u) {
        pthread_mutex_lock(&f.lock);
        starts = f.starts;
        pthread_mutex_unlock(&f.lock);
        bm_sleep_ns(1000000);
    }
    unsigned silent = atomic_load(&o.silent);
    BM_CHECK(starts >= 3);
    BM_CHECK(silent >= 40); /* fails if each successful restart silences the fallback */
    BM_CHECK_EQ_U(atomic_load(&o.flags), 0);

    pthread_mutex_lock(&f.lock);
    f.bad_format = true; /* unchanged widths and object IDs */
    pthread_mutex_unlock(&f.lock);
    BM_CHECK(wait_state(b, 6, (silent + 5) * BLOCK));
    pthread_mutex_lock(&f.lock);
    f.bad_format = false;
    pthread_mutex_unlock(&f.lock);
    BM_CHECK(wait_state(b, 7, (silent + 6) * BLOCK));
    bool native = false;
    for (unsigned i = 0; i < 30 && !native; ++i) {
        float first = 0;
        (void)cycle(&f, 64, i * 64, false, false, &first, NULL);
        native = first > 0;
        if (!native) bm_sleep_ns(1000000);
    }
    BM_CHECK(native);
    b->vt->destroy(b);
    BM_CHECK_EQ_U(f.opens, f.closes);
    BM_CHECK_EQ_U(f.auth_calls, 1);
    BM_CHECK_EQ_U(atomic_load(&o.errors), 0);
    BM_CHECK_EQ_U(atomic_load(&o.bad_overlap), 0);
    pthread_mutex_destroy(&f.lock);
    printf("   no-IO recovery: %u start successes; %u silence blocks in the first 160 ms\n", starts, silent);
}

BM_TEST(same_width_format_is_revalidated_before_watchdog)
{
    fake f = {0}; setup(&f);
    observed o = {.ni = 4, .no = 2};
    bm_audio_backend *b = ca_create_with_driver(&driver, &f);
    BM_REQUIRE(b);
    bm_audio_config c = config(&f, &o);
    bm_audio_stream_info s;
    BM_CHECK_EQ_I(b->vt->open(b, &c, &s), BM_OK);
    BM_CHECK_EQ_I(b->vt->start(b), BM_OK);
    pthread_mutex_lock(&f.lock);
    f.bad_format = true;
    pthread_mutex_unlock(&f.lock);
    /* Keep the heartbeat alive; width, object IDs and timestamps all stay the
     * same. Only the driver's non-RT validation can retire this handle. */
    bool closed = false;
    for (unsigned i = 0; i < 200 && !closed; ++i) {
        (void)cycle(&f, BLOCK, i * BLOCK, false, false, NULL, NULL);
        pthread_mutex_lock(&f.lock);
        closed = f.closes > 0;
        pthread_mutex_unlock(&f.lock);
        if (!closed) bm_sleep_ns(1000000);
    }
    BM_CHECK(closed);
    BM_CHECK(wait_state(b, 6, BLOCK));
    b->vt->destroy(b);
    BM_CHECK_EQ_U(f.opens, f.closes);
    BM_CHECK_EQ_U(f.auth_calls, 1);
    BM_CHECK_EQ_U(atomic_load(&o.bad_overlap), 0);
    pthread_mutex_destroy(&f.lock);
}

BM_TEST(playback_only_does_not_authorize)
{
    fake f = {0}; setup(&f);
    observed o = {.ni = 0, .no = 1};
    bm_audio_backend *b = ca_create_with_driver(&driver, &f);
    BM_REQUIRE(b);
    bm_audio_config c = {.block_frames = BLOCK, .master = {.out_channels = 1}, .process = process, .user = &o};
    memcpy(c.master.id, f.card[SPEAK].info.id, BM_ID_LEN);
    bm_audio_stream_info s;
    BM_CHECK_EQ_I(b->vt->open(b, &c, &s), BM_OK);
    BM_CHECK_EQ_U(s.n_in, 0);
    BM_CHECK_EQ_U(s.in_latency_frames[0], 0);
    BM_CHECK_EQ_I(b->vt->start(b), BM_OK);
    BM_CHECK(cycle(&f, BLOCK, 0, false, false, NULL, NULL));
    b->vt->destroy(b);
    BM_CHECK_EQ_U(atomic_load(&o.calls), 1);
    BM_CHECK_EQ_U(atomic_load(&o.errors), 0);
    BM_CHECK_EQ_U(f.auth_calls, 0);
    BM_CHECK_EQ_U(f.opens, f.closes);
    pthread_mutex_destroy(&f.lock);
}

static void process_tagged_out(void *arg, const bm_audio_block *b)
{
    (void)arg;
    for (unsigned c = 0; c < b->n_out; ++c)
        for (unsigned f = 0; f < b->nframes; ++f)
            b->out[c][f] = (float)(100u * (c + 1u));
}

static bool cycle_capture_outs(fake *f, double *sample_time, float dev_out[4][2])
{
    AudioBufferList *in = calloc(1, offsetof(AudioBufferList, mBuffers) + 4 * sizeof(AudioBuffer));
    AudioBufferList *out = calloc(1, offsetof(AudioBufferList, mBuffers) + 4 * sizeof(AudioBuffer));
    if (!in || !out) { free(in); free(out); return false; }
    float ic[4][2 * BLOCK] = {{0}}, oc[4][2 * BLOCK] = {{0}};
    for (unsigned i = 0; i < 4; ++i) dev_out[i][0] = dev_out[i][1] = 0.0f;
    pthread_mutex_lock(&f->lock);
    fake_io *h = f->running;
    if (h) {
        for (unsigned j = 0; j < h->p.n; ++j) {
            const ca_device *d = &h->p.endpoint[j];
            unsigned ni = d->info.in_channels, no = d->info.out_channels;
            if (ni) in->mBuffers[in->mNumberBuffers++] = (AudioBuffer){ni, (UInt32)(BLOCK * ni * sizeof(float)), ic[j]};
            if (no) out->mBuffers[out->mNumberBuffers++] = (AudioBuffer){no, (UInt32)(BLOCK * no * sizeof(float)), oc[j]};
        }
        AudioTimeStamp ts = {.mSampleTime = *sample_time, .mFlags = kAudioTimeStampSampleTimeValid};
        *sample_time += BLOCK;
        h->fn(h->user, in, out, &ts, &ts);
        for (unsigned j = 0; j < h->p.n; ++j) {
            unsigned card = h->p.endpoint[j].object % 10;
            unsigned no = h->p.endpoint[j].info.out_channels;
            if (no >= 1) dev_out[card][0] = oc[j][0];
            if (no >= 2) dev_out[card][1] = oc[j][1];
        }
    }
    bool had = h != NULL;
    pthread_mutex_unlock(&f->lock);
    free(out);
    free(in);
    return had;
}

BM_TEST(extra_device_outputs_and_unplug)
{
    fake f = {0}; setup(&f);
    f.card[B].info.in_channels = 0;
    f.card[B].info.out_channels = 2; /* output-only extra (like a headphone DAC) */
    bm_audio_backend *b = ca_create_with_driver(&driver, &f);
    BM_REQUIRE(b);
    bm_audio_config c = {.block_frames = BLOCK, .n_extra = 2, .process = process_tagged_out};
    memcpy(c.master.id, f.card[SPEAK].info.id, BM_ID_LEN);
    memcpy(c.extra[0].id, f.card[A].info.id, BM_ID_LEN);
    memcpy(c.extra[1].id, f.card[B].info.id, BM_ID_LEN);
    bm_audio_stream_info s = {0};
    BM_REQUIRE(b->vt->open(b, &c, &s) == BM_OK);
    BM_CHECK_EQ_U(s.n_devices, 3);
    BM_CHECK_EQ_U(s.n_out, 5);
    BM_CHECK_EQ_U(s.out_map[0].device, 0); BM_CHECK_EQ_U(s.out_map[0].channel, 0);
    BM_CHECK_EQ_U(s.out_map[1].device, 0); BM_CHECK_EQ_U(s.out_map[1].channel, 1);
    BM_CHECK_EQ_U(s.out_map[2].device, 1); BM_CHECK_EQ_U(s.out_map[2].channel, 0);
    BM_CHECK_EQ_U(s.out_map[3].device, 2); BM_CHECK_EQ_U(s.out_map[3].channel, 0);
    BM_CHECK_EQ_U(s.out_map[4].device, 2); BM_CHECK_EQ_U(s.out_map[4].channel, 1);
    BM_REQUIRE(b->vt->start(b) == BM_OK);
    double sample_time = 0.0;
    float got[4][2];
    BM_CHECK(cycle_capture_outs(&f, &sample_time, got)); /* first block primes output buffer */
    BM_CHECK(cycle_capture_outs(&f, &sample_time, got));
    BM_CHECK_NEAR(got[SPEAK][0], 100.0f, 0.0f);
    BM_CHECK_NEAR(got[SPEAK][1], 200.0f, 0.0f);
    BM_CHECK_NEAR(got[A][0],     300.0f, 0.0f);
    BM_CHECK_NEAR(got[B][0],     400.0f, 0.0f);
    BM_CHECK_NEAR(got[B][1],     500.0f, 0.0f);

    /* Unplug A: B's output channels must stay on 400 / 500 without shifting. */
    signal_change(&f, 15u & ~(1u << A), false);
    BM_CHECK(wait_state(b, 5, 2 * BLOCK));
    bool ok = false;
    for (unsigned i = 0; i < 30 && !ok; ++i) {
        (void)cycle_capture_outs(&f, &sample_time, got);
        ok = got[SPEAK][0] == 100.0f && got[B][0] == 400.0f && got[B][1] == 500.0f;
        if (!ok) bm_sleep_ns(1000000);
    }
    BM_CHECK(ok);
    b->vt->destroy(b);
    BM_CHECK_EQ_U(f.opens, f.closes);
    pthread_mutex_destroy(&f.lock);
}

BM_TEST_MAIN("coreaudio-sim", BM_CASE(identities_formats_and_config),
             BM_CASE(fixed_blocks_duplex_and_xrun), BM_CASE(loss_silence_channel_stability_and_replug),
             BM_CASE(malformed_packet_recovers), BM_CASE(repeated_start_without_io_and_format_change),
             BM_CASE(same_width_format_is_revalidated_before_watchdog), BM_CASE(playback_only_does_not_authorize),
             BM_CASE(extra_device_outputs_and_unplug))
