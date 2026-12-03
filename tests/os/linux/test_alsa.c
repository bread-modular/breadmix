/*
 * The ALSA backend on the sound cards of this machine.
 *
 * Every test here needs hardware and SKIPS, saying why, when there is no
 * card, when the card is held by another program (PipeWire, a player) or
 * when it may not be opened: a skip is not a failure.  What cannot be
 * tested on real cards (losing a card, a second card on its own clock) is
 * tested on simulated ones in test_alsa_sim.c.
 *
 * Nothing audible is played: the callback leaves the outputs silent.  No
 * mixer control is read or written, and no system service is touched.
 */
#include "bm_test.h"

#include "../../../src/os/linux/audio/alsa_io.h"

#include "breadmix/bm_platform.h"
#include "breadmix/bm_util.h"

#include <stdatomic.h>
#include <stdlib.h>

#define SKIP(...)                       \
    do {                                \
        printf("   SKIP: " __VA_ARGS__); \
        printf("\n");                   \
    } while (0)

static bool can_skip(int rc)
{
    return rc == BM_ERR_BUSY || rc == BM_ERR_NOT_FOUND || rc == BM_ERR_ACCESS;
}

/* The callback: measures, plays silence. */
typedef struct hw_probe {
    uint32_t block;
    uint64_t next_frame, last_time, last_wall, first_time, first_wall;
    uint64_t wall_min, wall_max;
    double   wall_sum, wall_sq;
    atomic_uint_fast64_t blocks, bad_frame, time_back, xrun_flags, off_clock;
    atomic_uint_fast32_t peak_bits[4];
    uint64_t end_time, end_wall;
} hw_probe;

static void hw_process(void *user, const bm_audio_block *blk)
{
    hw_probe *p = user;
    const uint64_t wall = bm_time_ns();
    const uint64_t blocks = atomic_load_explicit(&p->blocks, memory_order_relaxed);
    if (blk->frame != p->next_frame) atomic_fetch_add(&p->bad_frame, 1);
    if (blocks && blk->time_ns < p->last_time) atomic_fetch_add(&p->time_back, 1);
    if (blk->flags & BM_BLOCK_XRUN) atomic_fetch_add(&p->xrun_flags, 1);
    /* the block's time stamp is on the clock of bm_time_ns(), a little in
     * the past (the driver's stamps are CLOCK_MONOTONIC) */
    if (blk->time_ns > wall || wall - blk->time_ns > 500000000ull) atomic_fetch_add(&p->off_clock, 1);
    p->next_frame = blk->frame + blk->nframes;

    if (blocks == 0) {
        p->first_time = blk->time_ns;
        p->first_wall = wall;
        p->wall_min = UINT64_MAX;
    } else if (blocks > 8) {            /* the first few follow the start */
        const uint64_t dt = wall - p->last_wall;
        if (dt < p->wall_min) p->wall_min = dt;
        if (dt > p->wall_max) p->wall_max = dt;
        p->wall_sum += (double)dt;
        p->wall_sq += (double)dt * (double)dt;
    }
    p->last_time = blk->time_ns;
    p->last_wall = wall;
    p->end_time = blk->time_ns;
    p->end_wall = wall;

    for (uint32_t c = 0; c < blk->n_in && c < 4; c++) {
        uint32_t bits = (uint32_t)atomic_load_explicit(&p->peak_bits[c], memory_order_relaxed);
        float peak;
        memcpy(&peak, &bits, sizeof peak);
        for (uint32_t i = 0; i < blk->nframes; i++)
            if (fabsf(blk->in[c][i]) > peak) peak = fabsf(blk->in[c][i]);
        memcpy(&bits, &peak, sizeof bits);
        atomic_store_explicit(&p->peak_bits[c], bits, memory_order_relaxed);
    }
    atomic_fetch_add(&p->blocks, 1);
}

static void hw_probe_init(hw_probe *p, uint32_t block)
{
    memset(p, 0, sizeof *p);
    p->block = block;
    atomic_init(&p->blocks, 0);
    atomic_init(&p->bad_frame, 0);
    atomic_init(&p->time_back, 0);
    atomic_init(&p->xrun_flags, 0);
    atomic_init(&p->off_clock, 0);
    for (int c = 0; c < 4; c++) atomic_init(&p->peak_bits[c], 0);
}

static const char *flag_text(uint32_t flags)
{
    if ((flags & BM_AUDIO_DEV_BUSY) && (flags & BM_AUDIO_DEV_DEFAULT)) return " [default, busy]";
    if (flags & BM_AUDIO_DEV_BUSY) return " [busy]";
    if (flags & BM_AUDIO_DEV_DEFAULT) return " [default]";
    return "";
}

BM_TEST(hw_enumerate)
{
    bm_log_set_level(BM_LOG_ERROR);
    bm_audio_backend *b = bm_audio_backend_create("alsa");
    BM_REQUIRE(b != NULL);
    BM_CHECK_STR(b->vt->name, "alsa");
    BM_CHECK_STR(bm_audio_backend_native_name(), "alsa");

    bm_audio_device_info dev[32];
    int n = b->vt->enumerate(b, dev, 32);
    BM_CHECK(n >= 0);
    if (n <= 0) {
        SKIP("no sound card found (or /dev/snd is not accessible)");
        b->vt->destroy(b);
        return;
    }
    int defaults = 0;
    for (int i = 0; i < n && i < 32; i++) {
        char rates[96] = "";
        for (uint32_t r = 0; r < dev[i].n_rates; r++) {
            char one[16];
            snprintf(one, sizeof one, "%s%u", r ? " " : "", (unsigned)dev[i].rates[r]);
            strncat(rates, one, sizeof rates - strlen(rates) - 1);
        }
        printf("   %-16s %-36s %2u in %2u out  rates: %s%s\n", dev[i].id, dev[i].name,
               (unsigned)dev[i].in_channels, (unsigned)dev[i].out_channels, rates,
               flag_text(dev[i].flags));
        BM_CHECK(strncmp(dev[i].id, "alsa:", 5) == 0);
        BM_CHECK(strlen(dev[i].name) > 0);
        BM_CHECK(dev[i].in_channels > 0 || dev[i].out_channels > 0);
        if (!(dev[i].flags & BM_AUDIO_DEV_BUSY)) BM_CHECK(dev[i].n_rates > 0);
        for (uint32_t r = 1; r < dev[i].n_rates; r++) BM_CHECK(dev[i].rates[r] > dev[i].rates[r - 1]);
        for (int j = 0; j < i; j++) BM_CHECK(strcmp(dev[i].id, dev[j].id) != 0);
        if (dev[i].flags & BM_AUDIO_DEV_DEFAULT) defaults++;
    }
    BM_CHECK_EQ_I(defaults, 1);
    /* asking for fewer entries than there are */
    BM_CHECK_EQ_I(b->vt->enumerate(b, dev, 1), n);
    b->vt->destroy(b);
}

/* What the kernel says a device can do, straight through the ioctl layer. */
BM_TEST(hw_capabilities)
{
    bm_log_set_level(BM_LOG_ERROR);
    const alsa_io *io = bm_alsa_kernel_io();
    alsa_dev_desc list[32];
    int n = io->list(io->ctx, list, 32);
    if (n <= 0) {
        SKIP("no sound card");
        return;
    }
    int shown = 0;
    for (int i = 0; i < n && i < 32; i++) {
        for (int stream = ALSA_CAPTURE; stream <= ALSA_PLAYBACK; stream++) {
            if (stream == ALSA_CAPTURE ? !list[i].has_capture : !list[i].has_playback) continue;
            if (!list[i].has_capture && shown >= 2) continue;   /* not every HDMI output */
            alsa_pcm *p = NULL;
            int rc = io->open(io->ctx, list[i].id, stream, &p);
            if (rc != BM_OK) {
                BM_CHECK(can_skip(rc) || rc == BM_ERR_IO);
                printf("   %s %s: %s\n", list[i].id, stream == ALSA_CAPTURE ? "capture " : "playback",
                       bm_strerror(rc));
                continue;
            }
            alsa_caps caps;
            rc = io->caps(p, &caps);
            if (rc == BM_OK) {
                char fmts[64] = "";
                for (int f = 0; f < BM_PCM_FORMAT_COUNT; f++)
                    if (caps.formats & (1u << f)) {
                        strncat(fmts, bm_pcm_format_name((bm_pcm_format)f), sizeof fmts - strlen(fmts) - 1);
                        strncat(fmts, " ", sizeof fmts - strlen(fmts) - 1);
                    }
                printf("   %s %s: %u..%u channels, formats %s, %u rates\n", list[i].id,
                       stream == ALSA_CAPTURE ? "capture " : "playback", (unsigned)caps.ch_min,
                       (unsigned)caps.ch_max, fmts, (unsigned)caps.n_rates);
                BM_CHECK(caps.ch_min >= 1 && caps.ch_max >= caps.ch_min);
                BM_CHECK(caps.n_rates >= 1);
                shown++;
            }
            io->close(p);
        }
    }
    /* an id that is not there, and ones that are not ids */
    alsa_pcm *p = NULL;
    BM_CHECK_EQ_I(io->open(io->ctx, "alsa:NoSuchCard:0", ALSA_CAPTURE, &p), BM_ERR_NOT_FOUND);
    BM_CHECK_EQ_I(io->open(io->ctx, "dummy:0", ALSA_CAPTURE, &p), BM_ERR_NOT_FOUND);
    BM_CHECK_EQ_I(io->open(io->ctx, "alsa::", ALSA_CAPTURE, &p), BM_ERR_NOT_FOUND);
    BM_CHECK_EQ_I(io->open(io->ctx, "alsa:PCH:x", ALSA_CAPTURE, &p), BM_ERR_NOT_FOUND);
}

static void report_timing(const hw_probe *p, const bm_audio_stream_info *info, const char *what)
{
    const uint64_t blocks = atomic_load(&p->blocks);
    if (blocks < 20) return;
    const double n = (double)(blocks - 9);
    const double mean = p->wall_sum / n;
    const double var = p->wall_sq / n - mean * mean;
    const double nominal = (double)info->block_frames / (double)info->sample_rate * 1e9;
    /* the card's rate against the monotonic clock, from the block time
     * stamps (which come from the driver) */
    const double span = (double)(p->end_time - p->first_time) * 1e-9;
    const double rate = span > 0.0 ? (double)(blocks - 1) * info->block_frames / span : 0.0;
    printf("   %s: %llu blocks of %u; callback interval mean %.3f ms (nominal %.3f), "
           "min %.3f, max %.3f, sd %.3f ms\n",
           what, (unsigned long long)blocks, (unsigned)info->block_frames, mean / 1e6,
           nominal / 1e6, (double)p->wall_min / 1e6, (double)p->wall_max / 1e6,
           sqrt(var > 0.0 ? var : 0.0) / 1e6);
    printf("   %s: card rate by the driver's time stamps %.2f Hz (%+.0f ppm against the "
           "system clock)\n",
           what, rate, (rate / (double)info->sample_rate - 1.0) * 1e6);
}

/* Full duplex on the default device, for real. */
BM_TEST(hw_duplex)
{
    bm_log_set_level(BM_LOG_ERROR);
    bm_audio_backend *b = bm_audio_backend_create("alsa");
    BM_REQUIRE(b != NULL);
    hw_probe p;
    hw_probe_init(&p, 256);

    bm_audio_config cfg;
    memset(&cfg, 0, sizeof cfg);            /* default device, 48 kHz, 256 */
    cfg.process = hw_process;
    cfg.user = &p;
    bm_audio_stream_info info;
    int rc = b->vt->open(b, &cfg, &info);
    if (can_skip(rc)) {
        SKIP("the default device cannot be opened: %s (held by another program?)", bm_strerror(rc));
        b->vt->destroy(b);
        return;
    }
    BM_REQUIRE(rc == BM_OK);
    BM_CHECK_EQ_U(info.sample_rate, 48000);
    BM_CHECK_EQ_U(info.block_frames, 256);
    BM_CHECK_EQ_U(info.n_devices, 1);
    BM_CHECK(info.n_in + info.n_out > 0);
    printf("   opened %s: %u in, %u out, input latency %u frames, output latency %u frames\n",
           info.device_ids[0], (unsigned)info.n_in, (unsigned)info.n_out,
           (unsigned)info.in_latency_frames[0], (unsigned)info.out_latency_frames);

    /* while we hold it, it is busy for everybody else: what PipeWire's
     * hold looks like to us, seen from the other side */
    {
        bm_audio_backend *other = bm_audio_backend_create("alsa");
        BM_REQUIRE(other != NULL);
        hw_probe q;
        hw_probe_init(&q, 256);
        bm_audio_config cfg2 = cfg;
        cfg2.user = &q;
        snprintf(cfg2.master.id, sizeof cfg2.master.id, "%s", info.device_ids[0]);
        BM_CHECK_EQ_I(other->vt->open(other, &cfg2, NULL), BM_ERR_BUSY);
        bm_audio_device_info dev[32];
        int n = other->vt->enumerate(other, dev, 32);
        bool seen_busy = false;
        for (int i = 0; i < n && i < 32; i++)
            if (strcmp(dev[i].id, info.device_ids[0]) == 0)
                seen_busy = (dev[i].flags & BM_AUDIO_DEV_BUSY) != 0;
        BM_CHECK(seen_busy);
        other->vt->destroy(other);

        /* ... and to ourselves it is ours */
        n = b->vt->enumerate(b, dev, 32);
        for (int i = 0; i < n && i < 32; i++)
            if (strcmp(dev[i].id, info.device_ids[0]) == 0)
                BM_CHECK(!(dev[i].flags & BM_AUDIO_DEV_BUSY));
    }

    rc = b->vt->start(b);
    BM_REQUIRE(rc == BM_OK);
    bm_sleep_ns(3000ull * 1000000ull);
    b->vt->stop(b);

    bm_audio_stats st;
    b->vt->get_stats(b, &st);
    const uint64_t blocks = atomic_load(&p.blocks);
    report_timing(&p, &info, "duplex 3 s");
    float peaks[4] = { 0 };
    for (int c = 0; c < 4; c++) {
        uint32_t bits = (uint32_t)atomic_load(&p.peak_bits[c]);
        memcpy(&peaks[c], &bits, sizeof(float));
    }
    printf("   duplex 3 s: xruns %llu, audio thread %s, input peaks %.1f / %.1f dBFS\n",
           (unsigned long long)st.xruns, st.realtime ? "realtime" : "normal priority",
           (double)bm_gain_to_db(peaks[0], -120.0f), (double)bm_gain_to_db(peaks[1], -120.0f));

    BM_CHECK_EQ_U(st.frames, blocks * 256);
    BM_CHECK_EQ_U(atomic_load(&p.bad_frame), 0);
    BM_CHECK_EQ_U(atomic_load(&p.time_back), 0);
    BM_CHECK_EQ_U(atomic_load(&p.off_clock), 0);
    BM_CHECK(st.dev[0].present);
    /* 3 s of audio, give or take start-up and a loaded machine */
    BM_CHECK(blocks * 256 > 48000 * 2 && blocks * 256 < 48000 * 4);
    BM_CHECK(atomic_load(&p.xrun_flags) <= st.xruns);
    /* a healthy stream delivers blocks at the card's pace */
    if (st.xruns == 0 && blocks > 20) {
        const double mean = p.wall_sum / (double)(blocks - 9);
        BM_CHECK_NEAR(mean, 256.0 / 48000.0 * 1e9, 0.02 * 256.0 / 48000.0 * 1e9);
    }

    /* again: the frame count starts at 0 */
    hw_probe_init(&p, 256);
    BM_REQUIRE(b->vt->start(b) == BM_OK);
    bm_sleep_ns(300ull * 1000000ull);
    b->vt->stop(b);
    BM_CHECK(atomic_load(&p.blocks) > 20);
    BM_CHECK_EQ_U(atomic_load(&p.bad_frame), 0);
    b->vt->close(b);

    /* other block sizes and rates the card has */
    static const struct { uint32_t rate, block; } more[] = { { 48000, 64 }, { 48000, 1024 },
                                                             { 44100, 256 }, { 96000, 512 } };
    for (size_t i = 0; i < BM_ARRAY_LEN(more); i++) {
        hw_probe_init(&p, more[i].block);
        cfg.sample_rate = more[i].rate;
        cfg.block_frames = more[i].block;
        rc = b->vt->open(b, &cfg, &info);
        if (rc != BM_OK) {
            BM_CHECK(can_skip(rc) || rc == BM_ERR_UNSUPPORTED);
            printf("   %u Hz / %u: %s\n", (unsigned)more[i].rate, (unsigned)more[i].block,
                   bm_strerror(rc));
            continue;
        }
        BM_CHECK_EQ_U(info.sample_rate, more[i].rate);
        BM_CHECK_EQ_U(info.block_frames, more[i].block);
        BM_REQUIRE(b->vt->start(b) == BM_OK);
        bm_sleep_ns(700ull * 1000000ull);
        b->vt->stop(b);
        b->vt->get_stats(b, &st);
        char what[32];
        snprintf(what, sizeof what, "%u Hz / %u", (unsigned)more[i].rate, (unsigned)more[i].block);
        report_timing(&p, &info, what);
        printf("   %s: xruns %llu, output latency %u frames\n", what,
               (unsigned long long)st.xruns, (unsigned)info.out_latency_frames);
        BM_CHECK_EQ_U(atomic_load(&p.bad_frame), 0);
        /* 0.7 s of it, unless the machine could not keep up at this size */
        BM_CHECK(atomic_load(&p.blocks) * more[i].block > more[i].rate / 4 || st.xruns > 0);
        b->vt->close(b);
    }

    /* a rate no card has */
    cfg.sample_rate = 12345;
    cfg.block_frames = 256;
    rc = b->vt->open(b, &cfg, &info);
    BM_CHECK(rc == BM_ERR_UNSUPPORTED || can_skip(rc));
    if (rc == BM_OK) b->vt->close(b);
    b->vt->destroy(b);
}

/* A second card with inputs, if this machine has one (a USB interface, or
 * snd-aloop loaded by hand): the real multi-card path. */
BM_TEST(hw_two_cards)
{
    bm_log_set_level(BM_LOG_ERROR);
    bm_audio_backend *b = bm_audio_backend_create("alsa");
    BM_REQUIRE(b != NULL);
    bm_audio_device_info dev[32];
    int n = b->vt->enumerate(b, dev, 32);
    int master = -1, second = -1;
    for (int i = 0; i < n && i < 32; i++)
        if ((dev[i].flags & BM_AUDIO_DEV_DEFAULT) && !(dev[i].flags & BM_AUDIO_DEV_BUSY)) master = i;
    for (int i = 0; i < n && i < 32 && master >= 0; i++) {
        if (i == master || dev[i].in_channels == 0 || (dev[i].flags & BM_AUDIO_DEV_BUSY)) continue;
        /* another card, not another device of the master's card */
        const char *a = strchr(dev[i].id + 5, ':'), *m = strchr(dev[master].id + 5, ':');
        if (a && m && (a - dev[i].id) == (m - dev[master].id) &&
            strncmp(dev[i].id, dev[master].id, (size_t)(a - dev[i].id)) == 0)
            continue;
        second = i;
        break;
    }
    if (master < 0 || second < 0) {
        SKIP("one sound card with inputs only: the two-card path runs on simulated cards "
             "(test_alsa_sim)");
        b->vt->destroy(b);
        return;
    }

    hw_probe p;
    hw_probe_init(&p, 256);
    bm_audio_config cfg;
    memset(&cfg, 0, sizeof cfg);
    snprintf(cfg.master.id, sizeof cfg.master.id, "%s", dev[master].id);
    snprintf(cfg.extra[0].id, sizeof cfg.extra[0].id, "%s", dev[second].id);
    cfg.n_extra = 1;
    cfg.process = hw_process;
    cfg.user = &p;
    bm_audio_stream_info info;
    int rc = b->vt->open(b, &cfg, &info);
    if (rc != BM_OK) {
        SKIP("%s + %s cannot be opened together: %s", dev[master].id, dev[second].id,
             bm_strerror(rc));
        b->vt->destroy(b);
        return;
    }
    BM_CHECK_EQ_U(info.n_devices, 2);
    BM_REQUIRE(b->vt->start(b) == BM_OK);
    bm_audio_stats st;
    for (int s = 0; s < 10; s++) {
        bm_sleep_ns(1000ull * 1000000ull);
        b->vt->get_stats(b, &st);
    }
    b->vt->stop(b);
    printf("   %s + %s, 10 s: drift %.1f ppm, buffer %u frames, resyncs %llu, xruns %llu\n",
           dev[master].id, dev[second].id, st.dev[1].drift_ppm, (unsigned)st.dev[1].buffer_frames,
           (unsigned long long)st.dev[1].resyncs, (unsigned long long)st.xruns);
    BM_CHECK(st.dev[1].present);
    BM_CHECK(fabs(st.dev[1].drift_ppm) <= 1000.0);
    BM_CHECK_EQ_U(atomic_load(&p.bad_frame), 0);
    b->vt->destroy(b);
}

BM_TEST_MAIN("alsa-hw",
             BM_CASE(hw_enumerate),
             BM_CASE(hw_capabilities),
             BM_CASE(hw_duplex),
             BM_CASE(hw_two_cards))
