/*
 * Benchmark of the mixer: what one block costs with every strip in use
 * (64 tracks, 8 buses), for the block sizes and sample rates the daemon
 * runs at.  It is a test like the others (`make test` runs it and prints
 * the table), and it fails when the mixer alone would use more than half
 * of the block period with nothing moving (it uses 1 to 3 % here; the
 * `moving` load is printed but not judged, a busy machine would make that
 * verdict a matter of luck).
 *
 *   build/tests/test_mixer_bench            the table, about a second
 *   BM_BENCH_MS=500 build/tests/test_mixer_bench    longer runs, steadier numbers
 *
 * Three loads:
 *   typical   32 mono + 32 stereo tracks, each to the master and to two
 *             buses, nothing moving
 *   full      64 stereo tracks, each to the master and to all 8 buses (one
 *             of them pre-fader), nothing moving
 *   moving    `full` with a fader, a pan and a send of every track and the
 *             fader of every bus changed in every block, so every gain in
 *             the mixer is on a ramp all the time, plus 16 frame-stamped
 *             changes that cut each block into segments
 *
 * "us/block" is the mean time of bm_mixer_rt_process, the best of several
 * runs (the machine's other work only ever adds); "worst" the slowest
 * single block seen in any run; "load" is us/block over the block period.
 */
#include "bm_test.h"

#include "test_mixer_rig.h"

#include "breadmix/bm_platform.h"

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define BENCH_SANITIZED 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define BENCH_SANITIZED 1
#endif
#endif
#ifndef BENCH_SANITIZED
#define BENCH_SANITIZED 0
#endif

enum { LOAD_TYPICAL, LOAD_FULL, LOAD_MOVING, LOAD_COUNT_ };
static const char *const load_name[] = { "typical", "full", "moving" };

typedef struct bench {
    bm_mixer   *m;
    uint32_t    rate, block;
    int         load;
    float      *mem;
    float      *out[2];
    bm_mix_io   io;
    bm_frames_t frame;
    uint32_t    seed;
} bench;

static bool bench_open(bench *b, uint32_t rate, uint32_t block, int load)
{
    memset(b, 0, sizeof *b);
    b->rate = rate;
    b->block = block;
    b->load = load;
    b->seed = 0x1234567u;
    bm_mixer_config cfg = { rate, block };
    b->m = bm_mixer_create(&cfg);
    /* one buffer per track channel, as from 128 inputs, plus the outputs */
    b->mem = malloc((size_t)(BM_MAX_TRACKS * 2 + 2) * block * sizeof(float));
    if (!b->m || !b->mem) return false;
    float *p = b->mem;
    for (uint32_t t = 0; t < BM_MAX_TRACKS; t++)
        for (uint32_t c = 0; c < 2; c++, p += block) {
            for (uint32_t i = 0; i < block; i++)
                p[i] = bm_dummy_sample(BM_DUMMY_SIG_NOISE, 0.1f, rate, t * 2 + c, i);
            b->io.track_in[t][c] = p;
        }
    b->out[0] = p;
    b->out[1] = p + block;
    b->io.out_left = b->out[0];
    b->io.out_right = b->out[1];
    b->io.nframes = block;

    bm_ctl_msg m;
    for (uint16_t k = 0; k < BM_MAX_BUSES; k++) {
        memset(&m, 0, sizeof m);
        m.frame = BM_FRAME_NOW;
        m.type = BM_CTL_BUS_CONFIG;
        m.strip = k;
        m.value.u = 1;
        bm_mixer_rt_apply(b->m, &m);
        m = bm_ctl_param(BM_STRIP_BUS, k, BM_PARAM_GAIN, 0, -6.0f, BM_ORIGIN_INTERNAL);
        bm_mixer_rt_apply(b->m, &m);
        m = bm_ctl_param(BM_STRIP_BUS, k, BM_PARAM_PAN, 0, 0.1f * (float)k - 0.4f, BM_ORIGIN_INTERNAL);
        bm_mixer_rt_apply(b->m, &m);
    }
    for (uint16_t t = 0; t < BM_MAX_TRACKS; t++) {
        const bool stereo = load != LOAD_TYPICAL || (t & 1u);
        if (!stereo) b->io.track_in[t][1] = NULL;
        memset(&m, 0, sizeof m);
        m.frame = BM_FRAME_NOW;
        m.type = BM_CTL_TRACK_CONFIG;
        m.strip = t;
        m.value.u = stereo ? 2 : 1;
        bm_mixer_rt_apply(b->m, &m);
        m = bm_ctl_param(BM_STRIP_TRACK, t, BM_PARAM_GAIN, 0, -12.0f + 0.1f * (float)t, BM_ORIGIN_INTERNAL);
        bm_mixer_rt_apply(b->m, &m);
        m = bm_ctl_param(BM_STRIP_TRACK, t, BM_PARAM_PAN, 0, (float)t / 32.0f - 0.99f, BM_ORIGIN_INTERNAL);
        bm_mixer_rt_apply(b->m, &m);
        const uint32_t sends = load == LOAD_TYPICAL ? 2 : BM_MAX_BUSES;
        for (uint32_t s = 0; s < sends; s++) {
            const uint8_t k = (uint8_t)((t + s) % BM_MAX_BUSES);
            m = bm_ctl_param(BM_STRIP_TRACK, t, BM_PARAM_SEND, k, -10.0f - (float)s, BM_ORIGIN_INTERNAL);
            bm_mixer_rt_apply(b->m, &m);
            m = bm_ctl_param(BM_STRIP_TRACK, t, BM_PARAM_SEND_PRE, k, s == 1 ? 1.0f : 0.0f, BM_ORIGIN_INTERNAL);
            bm_mixer_rt_apply(b->m, &m);
        }
    }
    return true;
}

static void bench_close(bench *b)
{
    bm_mixer_destroy(b->m);
    free(b->mem);
}

/* One block; returns its time in ns (the parameter changes of `moving` are
 * made outside the measured part, as the engine's own work would be). */
static uint64_t bench_block(bench *b)
{
    if (b->load == LOAD_MOVING) {
        bm_ctl_msg m;
        for (uint16_t t = 0; t < BM_MAX_TRACKS; t++) {
            m = bm_ctl_param(BM_STRIP_TRACK, t, BM_PARAM_GAIN, 0, rig_randf(&b->seed, -20.0f, 0.0f), BM_ORIGIN_UI);
            bm_mixer_rt_apply(b->m, &m);
            m = bm_ctl_param(BM_STRIP_TRACK, t, BM_PARAM_PAN, 0, rig_randf(&b->seed, -1.0f, 1.0f), BM_ORIGIN_UI);
            bm_mixer_rt_apply(b->m, &m);
            m = bm_ctl_param(BM_STRIP_TRACK, t, BM_PARAM_SEND, (uint8_t)(rig_rand(&b->seed) % BM_MAX_BUSES),
                             rig_randf(&b->seed, -20.0f, 0.0f), BM_ORIGIN_UI);
            bm_mixer_rt_apply(b->m, &m);
        }
        for (uint16_t k = 0; k < BM_MAX_BUSES; k++) {
            m = bm_ctl_param(BM_STRIP_BUS, k, BM_PARAM_GAIN, 0, rig_randf(&b->seed, -12.0f, 0.0f), BM_ORIGIN_UI);
            bm_mixer_rt_apply(b->m, &m);
        }
        m = bm_ctl_param(BM_STRIP_MASTER, 0, BM_PARAM_GAIN, 0, rig_randf(&b->seed, -6.0f, 0.0f), BM_ORIGIN_UI);
        bm_mixer_rt_apply(b->m, &m);
        for (uint32_t i = 0; i < 16; i++) {
            m = bm_ctl_param(BM_STRIP_TRACK, (uint16_t)(rig_rand(&b->seed) % BM_MAX_TRACKS), BM_PARAM_MUTE, 0,
                             (float)(rig_rand(&b->seed) % 8 == 0), BM_ORIGIN_AUTOMATION);
            m.frame = b->frame + rig_rand(&b->seed) % b->block;
            bm_mixer_rt_apply(b->m, &m);
        }
    }
    b->io.frame = b->frame;
    const uint64_t t0 = bm_time_ns();
    bm_mixer_rt_process(b->m, &b->io);
    const uint64_t t1 = bm_time_ns();
    b->frame += b->block;
    return t1 - t0;
}

static uint32_t bench_ms(void)
{
    const char *e = getenv("BM_BENCH_MS");
    const long v = e ? strtol(e, NULL, 10) : 0;
    return v > 0 && v <= 60000 ? (uint32_t)v : 24;
}

/* mean_us: best mean over the runs; worst_us: slowest single block. */
static void bench_measure(uint32_t rate, uint32_t block, int load, double *mean_us,
                          double *worst_us, float *peak)
{
    enum { RUNS = 4 };
    bench b;
    *mean_us = *worst_us = 0.0;
    *peak = 0.0f;
    if (!bench_open(&b, rate, block, load)) {
        BM_FAIL_("out of memory");
        bench_close(&b);
        return;
    }
    /* warm up: the fade-in, the caches */
    for (uint32_t i = 0; i < 20 || !(load == LOAD_MOVING || bm_mixer_rt_settled(b.m)); i++)
        (void)bench_block(&b);

    const uint64_t budget = (uint64_t)bench_ms() * 1000000u / RUNS;
    double best = 0.0;
    uint64_t worst = 0;
    for (int run = 0; run < RUNS; run++) {
        uint64_t total = 0, blocks = 0;
        while (total < budget || blocks < 8) {
            const uint64_t ns = bench_block(&b);
            total += ns;
            blocks++;
            if (ns > worst) worst = ns;
        }
        const double mean = (double)total / (double)blocks;
        if (run == 0 || mean < best) best = mean;
    }
    *mean_us = best / 1000.0;
    *worst_us = (double)worst / 1000.0;
    for (uint32_t i = 0; i < block; i++) {
        if (fabsf(b.out[0][i]) > *peak) *peak = fabsf(b.out[0][i]);
        if (fabsf(b.out[1][i]) > *peak) *peak = fabsf(b.out[1][i]);
    }
    BM_CHECK_EQ_U(rig_bad_samples(b.out[0], block) + rig_bad_samples(b.out[1], block), 0);
    bench_close(&b);
}

BM_TEST(cost_per_block_64_tracks_8_buses)
{
    static const uint32_t rates[] = { 48000, 96000 };
    static const uint32_t blocks[] = { 64, 128, 256, 512, 1024, 2048 };

    printf("   mixer benchmark: 64 tracks, 8 buses, one block (%s build)\n",
           BENCH_SANITIZED ? "sanitizer" : "normal");
    printf("   %-8s %6s %6s %10s %10s %9s %8s %7s\n", "load", "rate", "block", "us/block",
           "worst us", "ns/frame", "period", "load");
    double highest = 0.0, highest_steady = 0.0;
    for (int load = 0; load < LOAD_COUNT_; load++)
        for (size_t r = 0; r < BM_ARRAY_LEN(rates); r++)
            for (size_t k = 0; k < BM_ARRAY_LEN(blocks); k++) {
                double mean, worst;
                float peak;
                bench_measure(rates[r], blocks[k], load, &mean, &worst, &peak);
                const double period = 1e6 * (double)blocks[k] / (double)rates[r];
                const double share = mean / period;
                printf("   %-8s %6u %6u %10.1f %10.1f %9.1f %6.0f us %6.2f%%\n", load_name[load],
                       (unsigned)rates[r], (unsigned)blocks[k], mean, worst,
                       1000.0 * mean / (double)blocks[k], period, 100.0 * share);
                if (share > highest) highest = share;
                if (load != LOAD_MOVING && share > highest_steady) highest_steady = share;
                BM_CHECK(peak > 0.01f);                  /* it mixed something */
            }
    printf("   highest load: %.2f%% of the block period (%.2f%% with nothing moving)\n",
           100.0 * highest, 100.0 * highest_steady);
    /* The headroom: the mixer alone must stay far from the block period.
     * Not judged under a sanitizer, which slows it tenfold. */
    if (!BENCH_SANITIZED) BM_CHECK(highest_steady < 0.5);
}

BM_TEST_MAIN("mixer_bench", BM_CASE(cost_per_block_64_tracks_8_buses))
