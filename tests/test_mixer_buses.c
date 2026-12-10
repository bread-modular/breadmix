/*
 * Bus widths and direct outs in the mixer (bm_mixer.h, docs/ARCHITECTURE.md
 * 5.4): a bus or group of one channel, what feeds it and how it reaches the
 * master; a bus that plays to its direct out instead of the master, or to
 * several outputs at once; the master's further outputs.  Exact values,
 * crossovers without a click, the same samples at any block size.
 */
#include "bm_test.h"

#include "test_mixer_rig.h"

#include "breadmix/bm_insert.h"

#define RATE 48000u
#define SQ   0.70710678118654752440f

/* The track's main output to group `slot`, or to the master (BM_NO_GROUP). */
static void rig_output(rig *r, uint16_t track, uint32_t slot)
{
    bm_ctl_msg m;
    memset(&m, 0, sizeof m);
    m.frame = BM_FRAME_NOW;
    m.type = BM_CTL_TRACK_OUTPUT;
    m.strip_kind = BM_STRIP_TRACK;
    m.strip = track;
    m.value.u = slot;
    bm_mixer_rt_apply(r->m, &m);
}

/* Runs until nothing moves, then one more block; the last frame's values. */
static void settle(rig *r)
{
    BM_CHECK(rig_settle(r) != UINT32_MAX);
    rig_run(r, r->block);
}

#define LAST(buf) ((buf)[r.pos - 1])

static bool all_zero(const float *b, uint32_t from, uint32_t to)
{
    for (uint32_t i = from; i < to; i++)
        if (b[i] != 0.0f) return false;
    return true;
}

static double max_step(const float *b, uint32_t from, uint32_t to)
{
    double m = 0.0;
    for (uint32_t i = from + 1; i < to; i++) {
        const double d = fabs((double)b[i] - (double)b[i - 1]);
        if (d > m) m = d;
    }
    return m;
}

/* A test insert: x * mul, remembering the channel count it was given. */
typedef struct tproc {
    bm_processor base;
    float    mul;
    uint32_t frames, channels;
} tproc;

static void tproc_process(bm_processor *p, bm_sample_t *const *io, uint32_t channels,
                          uint32_t nframes)
{
    tproc *t = (tproc *)p;
    t->frames += nframes;
    t->channels = channels;
    for (uint32_t c = 0; c < channels; c++)
        for (uint32_t i = 0; i < nframes; i++) io[c][i] *= t->mul;
}

static const bm_processor_vtbl tproc_vt = { "test", NULL, NULL, tproc_process, NULL, NULL, NULL, NULL, NULL };

static void *insert_set(rig *r, bm_strip_kind kind, uint16_t strip, uint8_t slot, tproc *p)
{
    bm_ctl_msg m;
    memset(&m, 0, sizeof m);
    m.frame = BM_FRAME_NOW;
    m.type = BM_CTL_INSERT_SET;
    m.strip_kind = (uint8_t)kind;
    m.strip = strip;
    m.index = slot;
    m.data.ptr = p;
    return bm_mixer_rt_apply(r->m, &m);
}

/* ------------------------------------------------------------------------
 * A mono bus
 * --------------------------------------------------------------------- */

BM_TEST(a_send_to_a_mono_bus_is_taken_before_the_pan)
{
    rig r;
    BM_REQUIRE(rig_open(&r, RATE, 256, 32768));
    rig_dc(&r, 0, 0, 1.0f);
    rig_track(&r, 0, 1);
    rig_bus_wide(&r, 0, BM_BUS_CONFIG_BUS, 1);
    T_SET(&r, 0, BM_PARAM_TO_MASTER, 0.0f);
    T_SEND(&r, 0, 0, 0.0f);

    /* wherever the track is panned, the bus has all of it, and plays it
     * into the master like a mono track at the centre */
    const float pans[] = { 0.0f, -1.0f, 1.0f, 0.3f };
    for (uint32_t i = 0; i < BM_ARRAY_LEN(pans); i++) {
        T_SET(&r, 0, BM_PARAM_PAN, pans[i]);
        settle(&r);
        BM_CHECK_NEAR(LAST(r.out[0]), SQ, 1e-6);
        BM_CHECK_NEAR(LAST(r.out[1]), SQ, 1e-6);
    }

    /* after the fader: -6.02 dB on the track is half in the bus */
    T_SET(&r, 0, BM_PARAM_GAIN, -6.0206f);
    settle(&r);
    BM_CHECK_NEAR(LAST(r.out[0]), 0.5f * SQ, 1e-5);

    /* before the fader: the fader does not count */
    T_SEND_PRE(&r, 0, 0, 1.0f);
    settle(&r);
    BM_CHECK_NEAR(LAST(r.out[0]), SQ, 1e-6);
    rig_close(&r);
}

BM_TEST(a_stereo_track_feeds_a_mono_bus_half_of_each_side)
{
    rig r;
    BM_REQUIRE(rig_open(&r, RATE, 256, 32768));
    rig_dc(&r, 0, 0, 1.0f);
    rig_dc(&r, 0, 1, 0.5f);
    rig_track(&r, 0, 2);
    rig_bus_wide(&r, 0, BM_BUS_CONFIG_BUS, 1);
    T_SET(&r, 0, BM_PARAM_TO_MASTER, 0.0f);
    T_SEND(&r, 0, 0, 0.0f);
    B_SET(&r, 0, BM_PARAM_PAN, -1.0f);          /* all of it on the left: the bus itself */
    settle(&r);
    BM_CHECK_NEAR(LAST(r.out[0]), 0.75f, 1e-6);
    BM_CHECK_EQ_I(LAST(r.out[1]) == 0.0f, 1);

    /* the track's balance does not change what a mono bus gets */
    T_SET(&r, 0, BM_PARAM_PAN, 1.0f);
    settle(&r);
    BM_CHECK_NEAR(LAST(r.out[0]), 0.75f, 1e-6);
    rig_close(&r);
}

BM_TEST(a_mono_bus_is_panned_into_the_master_with_constant_power)
{
    rig r;
    BM_REQUIRE(rig_open(&r, RATE, 256, 32768));
    rig_dc(&r, 0, 0, 1.0f);
    rig_track(&r, 0, 1);
    rig_bus_wide(&r, 0, BM_BUS_CONFIG_BUS, 1);
    T_SET(&r, 0, BM_PARAM_TO_MASTER, 0.0f);
    T_SEND(&r, 0, 0, 0.0f);
    const float pans[] = { -1.0f, -0.5f, 0.0f, 0.25f, 1.0f };
    for (uint32_t i = 0; i < BM_ARRAY_LEN(pans); i++) {
        float l, rr;
        bm_mixer_pan_gains(1, pans[i], &l, &rr);
        B_SET(&r, 0, BM_PARAM_PAN, pans[i]);
        settle(&r);
        BM_CHECK_NEAR(LAST(r.out[0]), l, 1e-6);
        BM_CHECK_NEAR(LAST(r.out[1]), rr, 1e-6);
    }
    rig_close(&r);
}

BM_TEST(a_mono_bus_has_one_meter_and_gives_its_inserts_one_channel)
{
    rig r;
    BM_REQUIRE(rig_open(&r, RATE, 256, 32768));
    rig_dc(&r, 0, 0, 0.5f);
    rig_track(&r, 0, 1);
    rig_bus_wide(&r, 1, BM_BUS_CONFIG_BUS, 1);
    T_SET(&r, 0, BM_PARAM_TO_MASTER, 0.0f);
    T_SEND(&r, 0, 1, 0.0f);
    tproc p = { { &tproc_vt }, 2.0f, 0, 0 };
    BM_CHECK(insert_set(&r, BM_STRIP_BUS, 1, 0, &p) == NULL);
    settle(&r);
    bm_meter_snapshot *sn = calloc(1, sizeof *sn);
    BM_REQUIRE(sn != NULL);
    bm_mixer_rt_collect_meters(r.m, sn);
    rig_run(&r, 1024);
    bm_mixer_rt_collect_meters(r.m, sn);
    BM_CHECK_EQ_U(p.channels, 1);
    BM_CHECK_NEAR(sn->bus_out[1][0], 1.0f, 1e-6);      /* 0.5 x the insert's 2: before its pan */
    BM_CHECK_EQ_I(sn->bus_out[1][1] == 0.0f, 1);
    BM_CHECK_NEAR(sn->bus_out_rms[1][0], 1.0f, 1e-5);
    BM_CHECK_EQ_I(sn->bus_out_rms[1][1] == 0.0f, 1);
    BM_CHECK_NEAR(LAST(r.out[0]), SQ, 1e-6);
    free(sn);
    BM_CHECK(insert_set(&r, BM_STRIP_BUS, 1, 0, NULL) == &p);
    rig_close(&r);
}

BM_TEST(a_bus_changed_between_mono_and_stereo_keeps_its_values)
{
    rig r;
    BM_REQUIRE(rig_open(&r, RATE, 256, 65536));
    rig_dc(&r, 0, 0, 1.0f);
    rig_track(&r, 0, 1);
    rig_bus(&r, 0, true);
    T_SET(&r, 0, BM_PARAM_TO_MASTER, 0.0f);
    T_SEND(&r, 0, 0, -6.0206f);
    B_SET(&r, 0, BM_PARAM_GAIN, -6.0206f);
    B_SET(&r, 0, BM_PARAM_PAN, -1.0f);
    tproc stereo = { { &tproc_vt }, 1.0f, 0, 0 }, mono = { { &tproc_vt }, 1.0f, 0, 0 };
    insert_set(&r, BM_STRIP_BUS, 0, 0, &stereo);
    settle(&r);
    /* stereo, balance left: the track's left side (-3 dB), the send, the fader */
    BM_CHECK_NEAR(LAST(r.out[0]), 0.25f * SQ, 1e-5);
    BM_CHECK_EQ_I(LAST(r.out[1]) == 0.0f, 1);
    BM_CHECK_EQ_U(stereo.channels, 2);

    /* mono: the same send and fader; the position is a pan now */
    rig_bus_wide(&r, 0, BM_BUS_CONFIG_BUS, 1);
    const uint32_t was = stereo.frames;
    settle(&r);
    BM_CHECK_NEAR(LAST(r.out[0]), 0.25f, 1e-5);
    BM_CHECK_EQ_I(LAST(r.out[1]) == 0.0f, 1);
    /* the processor made for two channels waits for its replacement */
    BM_CHECK_EQ_U(stereo.frames, was);
    BM_CHECK(insert_set(&r, BM_STRIP_BUS, 0, 0, &mono) == &stereo);
    rig_run(&r, 512);
    BM_CHECK_EQ_U(mono.channels, 1);
    BM_CHECK(mono.frames >= 512);

    /* a repeated configuration changes nothing */
    rig_bus_wide(&r, 0, BM_BUS_CONFIG_BUS, 1);
    BM_CHECK(bm_mixer_rt_settled(r.m));

    /* and back */
    rig_bus_wide(&r, 0, BM_BUS_CONFIG_BUS, 2);
    settle(&r);
    BM_CHECK_NEAR(LAST(r.out[0]), 0.25f * SQ, 1e-5);
    BM_CHECK_EQ_I(LAST(r.out[1]) == 0.0f, 1);
    BM_CHECK(insert_set(&r, BM_STRIP_BUS, 0, 0, NULL) == &mono);
    rig_close(&r);
}

/* Largest and smallest sample of b[from, to). */
static void range(const float *b, uint32_t from, uint32_t to, float *lo, float *hi)
{
    *lo = *hi = b[from];
    for (uint32_t i = from; i < to; i++) {
        if (b[i] < *lo) *lo = b[i];
        if (b[i] > *hi) *hi = b[i];
    }
}

BM_TEST(a_change_of_width_is_heard_at_once_and_without_a_bump)
{
    rig r;
    BM_REQUIRE(rig_open(&r, RATE, 64, 65536));
    rig_dc(&r, 0, 0, 1.0f);                     /* a mono track in the centre */
    rig_dc(&r, 1, 0, 0.5f);                     /* a stereo track, the same on both sides */
    rig_dc(&r, 1, 1, 0.5f);
    rig_track(&r, 0, 1);
    rig_track(&r, 1, 2);
    rig_bus(&r, 0, true);
    T_SET(&r, 0, BM_PARAM_TO_MASTER, 0.0f);
    T_SET(&r, 1, BM_PARAM_TO_MASTER, 0.0f);
    T_SEND(&r, 0, 0, 0.0f);
    settle(&r);
    BM_CHECK_NEAR(LAST(r.out[0]), SQ, 1e-6);

    /* The mono track alone: through a mono bus at the centre it is where
     * it was, so not one sample differs across the change, either way. */
    float lo, hi;
    for (uint32_t w = 1; w <= 2; w++) {
        const uint32_t from = r.pos;
        rig_bus_wide(&r, 0, BM_BUS_CONFIG_BUS, w);
        rig_run(&r, 2048);
        for (uint32_t c = 0; c < 2; c++) {
            range(r.out[c], from - 64, r.pos, &lo, &hi);
            BM_CHECK_NEAR(lo, SQ, 1e-6);
            BM_CHECK_NEAR(hi, SQ, 1e-6);
        }
        BM_CHECK(bm_mixer_rt_settled(r.m));
    }

    /* With the stereo track too (1.0 on each side of the stereo bus): the
     * mono bus has 2.0 of them in its one channel, at -3 dB on each side
     * of the master.  The level steps from one to the other with the
     * block and is never above the higher of the two on the way. */
    T_SEND(&r, 1, 0, 0.0f);
    settle(&r);
    /* stereo: the mono track's side (-3 dB) + the stereo track's side;
     * mono: 1.0 (the mono track) + (0.5 + 0.5) / 2, at the centre */
    const float stereo = SQ + 0.5f, mono = 1.5f * SQ;
    BM_CHECK_NEAR(LAST(r.out[0]), stereo, 1e-6);
    uint32_t from = r.pos;
    rig_bus_wide(&r, 0, BM_BUS_CONFIG_BUS, 1);
    rig_run(&r, 2048);
    for (uint32_t c = 0; c < 2; c++) {
        range(r.out[c], from, r.pos, &lo, &hi);
        BM_CHECK_NEAR(lo, mono, 1e-6);
        BM_CHECK_NEAR(hi, mono, 1e-6);
    }
    BM_CHECK_NEAR(r.out[0][from - 1], stereo, 1e-6);
    from = r.pos;
    rig_bus_wide(&r, 0, BM_BUS_CONFIG_BUS, 2);
    rig_run(&r, 2048);
    for (uint32_t c = 0; c < 2; c++) {
        range(r.out[c], from, r.pos, &lo, &hi);
        BM_CHECK_NEAR(lo, stereo, 1e-6);
        BM_CHECK_NEAR(hi, stereo, 1e-6);
    }

    /* a bus that is fading (a mute) when it changes does not get louder */
    B_SET(&r, 0, BM_PARAM_MUTE, 1.0f);
    rig_run(&r, 64);
    from = r.pos;
    rig_bus_wide(&r, 0, BM_BUS_CONFIG_BUS, 1);
    settle(&r);
    range(r.out[0], from, r.pos, &lo, &hi);
    BM_CHECK(hi <= r.out[0][from - 1] + 1e-6f);
    BM_CHECK_EQ_I(LAST(r.out[0]) == 0.0f, 1);
    rig_close(&r);
}

BM_TEST(a_mono_group_takes_its_members_before_their_pan)
{
    rig r;
    BM_REQUIRE(rig_open(&r, RATE, 256, 65536));
    rig_dc(&r, 0, 0, 1.0f);                     /* a mono member, panned right */
    rig_dc(&r, 1, 0, 0.5f);                     /* a stereo member */
    rig_dc(&r, 1, 1, 0.25f);
    rig_track(&r, 0, 1);
    rig_track(&r, 1, 2);
    rig_bus_wide(&r, 2, BM_BUS_CONFIG_GROUP, 1);
    rig_output(&r, 0, 2);
    rig_output(&r, 1, 2);
    T_SET(&r, 0, BM_PARAM_PAN, 1.0f);
    T_SET(&r, 0, BM_PARAM_GAIN, -6.0206f);
    settle(&r);
    /* 1 x 0.5 (its fader) + (0.5 + 0.25) / 2, panned at the centre */
    const float sum = 0.5f + 0.375f;
    BM_CHECK_NEAR(LAST(r.out[0]), sum * SQ, 1e-5);
    BM_CHECK_NEAR(LAST(r.out[1]), sum * SQ, 1e-5);

    /* the member's own meter is still its output after the pan */
    bm_meter_snapshot *sn = calloc(1, sizeof *sn);
    BM_REQUIRE(sn != NULL);
    bm_mixer_rt_collect_meters(r.m, sn);
    rig_run(&r, 512);
    bm_mixer_rt_collect_meters(r.m, sn);
    BM_CHECK_EQ_I(sn->track_out[0][0] == 0.0f, 1);
    BM_CHECK_NEAR(sn->track_out[0][1], 0.5f, 1e-5);
    BM_CHECK_NEAR(sn->bus_out[2][0], sum, 1e-5);
    free(sn);

    /* to_master off: nothing of it in the group; a muted member neither */
    T_SET(&r, 0, BM_PARAM_TO_MASTER, 0.0f);
    T_SET(&r, 1, BM_PARAM_MUTE, 1.0f);
    settle(&r);
    BM_CHECK_EQ_I(LAST(r.out[0]) == 0.0f, 1);

    /* out of the group it is a track on the master again, with its pan */
    T_SET(&r, 0, BM_PARAM_TO_MASTER, 1.0f);
    rig_output(&r, 0, BM_NO_GROUP);
    settle(&r);
    BM_CHECK_EQ_I(LAST(r.out[0]) == 0.0f, 1);
    BM_CHECK_NEAR(LAST(r.out[1]), 0.5f, 1e-5);
    rig_close(&r);
}

/* ------------------------------------------------------------------------
 * Direct outs
 * --------------------------------------------------------------------- */

BM_TEST(a_bus_on_its_direct_out_is_not_in_the_master)
{
    rig r;
    BM_REQUIRE(rig_open(&r, RATE, 256, 65536));
    rig_dc(&r, 0, 0, 1.0f);
    rig_dc(&r, 0, 1, 0.5f);
    rig_track(&r, 0, 2);
    rig_bus(&r, 0, true);
    rig_bus_direct(&r, 0, true);
    float *dl = rig_bout(&r, 0, 0), *dr = rig_bout(&r, 0, 1);
    T_SEND(&r, 0, 0, 0.0f);
    B_SET(&r, 0, BM_PARAM_GAIN, -6.0206f);
    settle(&r);
    /* the master has the track alone, the direct out the bus after its fader */
    BM_CHECK_NEAR(LAST(r.out[0]), 1.0f, 1e-6);
    BM_CHECK_NEAR(LAST(r.out[1]), 0.5f, 1e-6);
    BM_CHECK_NEAR(LAST(dl), 0.5f, 1e-5);
    BM_CHECK_NEAR(LAST(dr), 0.25f, 1e-5);
    /* never a sample of it in the master, from the first block on */
    for (uint32_t i = 0; i < r.pos; i++) {
        if (r.out[0][i] > 1.0f + 1e-6f || r.out[1][i] > 0.5f + 1e-6f) {
            BM_CHECK(r.out[0][i] <= 1.0f + 1e-6f && r.out[1][i] <= 0.5f + 1e-6f);
            break;
        }
    }

    /* its balance counts on the direct out */
    B_SET(&r, 0, BM_PARAM_PAN, -1.0f);
    settle(&r);
    BM_CHECK_NEAR(LAST(dl), 0.5f, 1e-5);
    BM_CHECK_EQ_I(LAST(dr) == 0.0f, 1);
    B_SET(&r, 0, BM_PARAM_PAN, 0.0f);

    /* the master's fader and mute do not reach it; its own mute does */
    M_SET(&r, BM_PARAM_MUTE, 1.0f);
    settle(&r);
    BM_CHECK_EQ_I(LAST(r.out[0]) == 0.0f, 1);
    BM_CHECK_NEAR(LAST(dl), 0.5f, 1e-5);
    B_SET(&r, 0, BM_PARAM_MUTE, 1.0f);
    settle(&r);
    BM_CHECK_EQ_I(LAST(dl) == 0.0f && LAST(dr) == 0.0f, 1);
    B_SET(&r, 0, BM_PARAM_MUTE, 0.0f);
    M_SET(&r, BM_PARAM_MUTE, 0.0f);

    /* the meter is the bus's, wherever it plays */
    bm_meter_snapshot *sn = calloc(1, sizeof *sn);
    BM_REQUIRE(sn != NULL);
    settle(&r);
    bm_mixer_rt_collect_meters(r.m, sn);
    rig_run(&r, 512);
    bm_mixer_rt_collect_meters(r.m, sn);
    BM_CHECK_NEAR(sn->bus_out[0][0], 0.5f, 1e-5);
    BM_CHECK_NEAR(sn->bus_out[0][1], 0.25f, 1e-5);
    BM_CHECK_NEAR(sn->master_out[0], 1.0f, 1e-6);
    free(sn);
    rig_close(&r);
}

BM_TEST(a_mono_bus_plays_one_channel_on_its_direct_out_whatever_its_pan)
{
    rig r;
    BM_REQUIRE(rig_open(&r, RATE, 256, 32768));
    rig_dc(&r, 0, 0, 1.0f);
    rig_track(&r, 0, 1);
    rig_bus_wide(&r, 3, BM_BUS_CONFIG_BUS, 1);
    rig_bus_direct(&r, 3, true);
    float *d = rig_bout(&r, 3, 0), *other = rig_bout(&r, 3, 1);
    T_SET(&r, 0, BM_PARAM_TO_MASTER, 0.0f);
    T_SEND(&r, 0, 3, 0.0f);
    const float pans[] = { 0.0f, -1.0f, 1.0f };
    for (uint32_t i = 0; i < BM_ARRAY_LEN(pans); i++) {
        B_SET(&r, 3, BM_PARAM_PAN, pans[i]);
        settle(&r);
        BM_CHECK_NEAR(LAST(d), 1.0f, 1e-6);
    }
    BM_CHECK(all_zero(other, 0, r.pos));
    BM_CHECK(all_zero(r.out[0], 0, r.pos) && all_zero(r.out[1], 0, r.pos));
    rig_close(&r);
}

BM_TEST(direct_outs_add_to_what_shares_their_output)
{
    rig r;
    BM_REQUIRE(rig_open(&r, RATE, 256, 32768));
    rig_dc(&r, 0, 0, 1.0f);
    rig_dc(&r, 0, 1, 1.0f);
    rig_track(&r, 0, 2);
    rig_bus(&r, 0, true);
    rig_bus(&r, 1, true);
    rig_bus_direct(&r, 0, true);
    rig_bus_direct(&r, 1, true);
    T_SEND(&r, 0, 0, -6.0206f);
    T_SEND(&r, 0, 1, -12.0412f);
    /* both buses and the master on the same pair of outputs */
    r.bout[0][0] = r.bout[1][0] = r.out[0];
    r.bout[0][1] = r.bout[1][1] = r.out[1];
    settle(&r);
    BM_CHECK_NEAR(LAST(r.out[0]), 1.75f, 1e-5);
    BM_CHECK_NEAR(LAST(r.out[1]), 1.75f, 1e-5);
    r.bout[0][0] = r.bout[1][0] = r.bout[0][1] = r.bout[1][1] = NULL;   /* the rig frees them */
    rig_close(&r);
}

BM_TEST(a_direct_out_that_is_not_connected_is_silent_and_harmless)
{
    rig r;
    BM_REQUIRE(rig_open(&r, RATE, 256, 32768));
    rig_dc(&r, 0, 0, 1.0f);
    rig_track(&r, 0, 1);
    rig_bus(&r, 0, true);
    rig_bus_direct(&r, 0, true);
    float *dr = rig_bout(&r, 0, 1);             /* only the right side has an output */
    T_SET(&r, 0, BM_PARAM_TO_MASTER, 0.0f);
    T_SEND(&r, 0, 0, 0.0f);
    settle(&r);
    BM_CHECK(all_zero(r.out[0], 0, r.pos) && all_zero(r.out[1], 0, r.pos));
    BM_CHECK_NEAR(LAST(dr), SQ, 1e-6);
    bm_meter_snapshot *sn = calloc(1, sizeof *sn);
    BM_REQUIRE(sn != NULL);
    bm_mixer_rt_collect_meters(r.m, sn);
    rig_run(&r, 512);
    bm_mixer_rt_collect_meters(r.m, sn);
    BM_CHECK_NEAR(sn->bus_out[0][0], SQ, 1e-6);  /* the bus is there, it just plays nowhere */
    free(sn);
    rig_close(&r);
}

BM_TEST(a_bus_crosses_over_between_the_master_and_its_direct_out)
{
    rig r;
    BM_REQUIRE(rig_open(&r, RATE, 256, 65536));
    rig_dc(&r, 0, 0, 1.0f);
    rig_dc(&r, 0, 1, 1.0f);
    rig_track(&r, 0, 2);
    rig_bus(&r, 0, true);
    float *dl = rig_bout(&r, 0, 0);
    rig_bout(&r, 0, 1);
    T_SET(&r, 0, BM_PARAM_TO_MASTER, 0.0f);
    T_SEND(&r, 0, 0, 0.0f);
    settle(&r);
    BM_CHECK_NEAR(LAST(r.out[0]), 1.0f, 1e-6);
    BM_CHECK(all_zero(dl, 0, r.pos));

    const uint32_t ramp = bm_mixer_ramp_frames(r.m, BM_PARAM_GAIN);
    uint32_t from = r.pos;
    rig_bus_direct(&r, 0, true);
    rig_run(&r, ramp + 512);
    /* what leaves the master arrives on the direct out, sample by sample */
    for (uint32_t i = from; i < r.pos; i++)
        if (fabsf(r.out[0][i] + dl[i] - 1.0f) > 1e-5f) {
            BM_CHECK_NEAR(r.out[0][i] + dl[i], 1.0f, 1e-5);
            break;
        }
    BM_CHECK(max_step(r.out[0], from - 1, r.pos) <= 1.0 / ramp + 1e-6);
    BM_CHECK(max_step(dl, from - 1, r.pos) <= 1.0 / ramp + 1e-6);
    BM_CHECK_EQ_I(r.out[0][from + ramp - 1] == 0.0f, 1);      /* the ramp's last sample is the target */
    BM_CHECK_EQ_I(dl[from + ramp - 1] == 1.0f, 1);
    BM_CHECK(r.out[0][from + ramp - 2] > 0.0f);

    /* and back */
    from = r.pos;
    rig_bus_direct(&r, 0, false);
    rig_run(&r, ramp + 512);
    BM_CHECK(max_step(r.out[0], from - 1, r.pos) <= 1.0 / ramp + 1e-6);
    BM_CHECK_EQ_I(LAST(r.out[0]) == 1.0f && LAST(dl) == 0.0f, 1);
    /* the same switch again restarts nothing */
    rig_bus_direct(&r, 0, false);
    BM_CHECK(bm_mixer_rt_settled(r.m));
    rig_close(&r);
}

BM_TEST(a_bus_that_starts_or_ends_on_a_direct_out_never_touches_the_master)
{
    rig r;
    BM_REQUIRE(rig_open(&r, RATE, 64, 32768));
    rig_dc(&r, 0, 0, 1.0f);
    rig_track(&r, 0, 1);
    T_SET(&r, 0, BM_PARAM_TO_MASTER, 0.0f);
    settle(&r);

    /* switched on with its direct out in the same block, as bm_app does */
    rig_bus(&r, 5, true);
    rig_bus_direct(&r, 5, true);
    float *dl = rig_bout(&r, 5, 0);
    T_SEND(&r, 0, 5, 0.0f);
    settle(&r);
    BM_CHECK_NEAR(LAST(dl), SQ, 1e-6);

    /* removed: it fades out where it plays */
    const uint32_t from = r.pos;
    rig_bus(&r, 5, false);
    settle(&r);
    BM_CHECK(dl[from] > 0.0f && dl[from] < SQ);
    BM_CHECK_EQ_I(LAST(dl) == 0.0f, 1);
    BM_CHECK(all_zero(r.out[0], 0, r.pos) && all_zero(r.out[1], 0, r.pos));

    /* the slot's next bus is on the master, whatever the last one was */
    rig_bus(&r, 5, true);
    T_SEND(&r, 0, 5, 0.0f);
    settle(&r);
    BM_CHECK_NEAR(LAST(r.out[0]), SQ, 1e-6);
    BM_CHECK_EQ_I(LAST(dl) == 0.0f, 1);
    rig_close(&r);
}

/* ------------------------------------------------------------------------
 * Several outputs
 * --------------------------------------------------------------------- */

BM_TEST(a_bus_plays_to_the_master_and_to_each_of_its_direct_outs)
{
    rig r;
    BM_REQUIRE(rig_open(&r, RATE, 256, 65536));
    rig_dc(&r, 0, 0, 1.0f);
    rig_dc(&r, 0, 1, 0.5f);
    rig_track(&r, 0, 2);
    rig_bus(&r, 0, true);
    T_SET(&r, 0, BM_PARAM_TO_MASTER, 0.0f);
    T_SEND(&r, 0, 0, 0.0f);
    B_SET(&r, 0, BM_PARAM_GAIN, -6.0206f);
    /* the master (as it starts) and two direct outs, all at once */
    rig_output_switch(&r, BM_STRIP_BUS, 0, 0, true);
    rig_output_switch(&r, BM_STRIP_BUS, 0, 2, true);
    float *al = rig_bout_at(&r, 0, 0, 0), *ar = rig_bout_at(&r, 0, 0, 1);
    float *cl = rig_bout_at(&r, 0, 2, 0), *cr = rig_bout_at(&r, 0, 2, 1);
    float *bl = rig_bout_at(&r, 0, 1, 0);          /* connected, never switched on */
    settle(&r);
    BM_CHECK_NEAR(LAST(r.out[0]), 0.5f, 1e-5);
    BM_CHECK_NEAR(LAST(r.out[1]), 0.25f, 1e-5);
    BM_CHECK_NEAR(LAST(al), 0.5f, 1e-5);
    BM_CHECK_NEAR(LAST(ar), 0.25f, 1e-5);
    BM_CHECK_NEAR(LAST(cl), 0.5f, 1e-5);
    BM_CHECK_NEAR(LAST(cr), 0.25f, 1e-5);
    BM_CHECK(all_zero(bl, 0, r.pos));
    /* each is the bus itself: the same samples everywhere */
    BM_CHECK(memcmp(al, cl, r.pos * sizeof(float)) == 0);
    BM_CHECK(memcmp(ar, cr, r.pos * sizeof(float)) == 0);

    /* One of them goes: it fades in the ramp, the others do not move. */
    const uint32_t ramp = bm_mixer_ramp_frames(r.m, BM_PARAM_GAIN);
    uint32_t from = r.pos;
    rig_output_switch(&r, BM_STRIP_BUS, 0, 0, false);
    rig_run(&r, ramp + 512);
    BM_CHECK(max_step(al, from - 1, r.pos) <= 0.5 / ramp + 1e-6);
    BM_CHECK_EQ_I(al[from + ramp - 1] == 0.0f && al[from + ramp - 2] > 0.0f, 1);
    for (uint32_t i = from; i < r.pos; i++)
        if (cl[i] != cl[from - 1] || r.out[0][i] != r.out[0][from - 1]) {
            BM_CHECK(cl[i] == cl[from - 1] && r.out[0][i] == r.out[0][from - 1]);
            break;
        }

    /* Off the master too: it plays on its one direct out alone. */
    from = r.pos;
    rig_output_switch(&r, BM_STRIP_BUS, 0, BM_OUT_MASTER, false);
    settle(&r);
    BM_CHECK_EQ_I(LAST(r.out[0]) == 0.0f && LAST(r.out[1]) == 0.0f, 1);
    BM_CHECK_NEAR(LAST(cl), 0.5f, 1e-5);
    BM_CHECK(max_step(r.out[0], from - 1, r.pos) <= 0.5 / ramp + 1e-6);
    /* and with no output at all it plays nowhere, its meter still its own */
    rig_output_switch(&r, BM_STRIP_BUS, 0, 2, false);
    settle(&r);
    bm_meter_snapshot *sn = calloc(1, sizeof *sn);
    BM_REQUIRE(sn != NULL);
    bm_mixer_rt_collect_meters(r.m, sn);
    rig_run(&r, 512);
    bm_mixer_rt_collect_meters(r.m, sn);
    BM_CHECK_EQ_I(LAST(cl) == 0.0f && LAST(r.out[0]) == 0.0f, 1);
    BM_CHECK_NEAR(sn->bus_out[0][0], 0.5f, 1e-5);
    free(sn);

    /* An output the bus does not have is nothing; the same switch again
     * restarts nothing. */
    rig_output_switch(&r, BM_STRIP_BUS, 0, BM_STRIP_OUTPUTS, true);
    rig_output_switch(&r, BM_STRIP_BUS, 0, 2, false);
    BM_CHECK(bm_mixer_rt_settled(r.m));
    rig_close(&r);
}

BM_TEST(a_new_bus_in_a_slot_starts_on_the_master_without_direct_outs)
{
    rig r;
    BM_REQUIRE(rig_open(&r, RATE, 64, 32768));
    rig_dc(&r, 0, 0, 1.0f);
    rig_track(&r, 0, 1);
    T_SET(&r, 0, BM_PARAM_TO_MASTER, 0.0f);
    rig_bus(&r, 4, true);
    rig_output_switch(&r, BM_STRIP_BUS, 4, BM_OUT_MASTER, false);
    rig_output_switch(&r, BM_STRIP_BUS, 4, 1, true);
    rig_output_switch(&r, BM_STRIP_BUS, 4, 3, true);
    float *x = rig_bout_at(&r, 4, 1, 0), *y = rig_bout_at(&r, 4, 3, 0);
    T_SEND(&r, 0, 4, 0.0f);
    settle(&r);
    BM_CHECK_NEAR(LAST(x), SQ, 1e-6);
    BM_CHECK_NEAR(LAST(y), SQ, 1e-6);
    BM_CHECK(all_zero(r.out[0], 0, r.pos));

    rig_bus(&r, 4, false);
    settle(&r);
    BM_CHECK_EQ_I(LAST(x) == 0.0f && LAST(y) == 0.0f, 1);
    const uint32_t from = r.pos;
    rig_bus(&r, 4, true);
    T_SEND(&r, 0, 4, 0.0f);
    settle(&r);
    BM_CHECK_NEAR(LAST(r.out[0]), SQ, 1e-6);
    BM_CHECK(all_zero(x, from, r.pos) && all_zero(y, from, r.pos));
    rig_close(&r);
}

BM_TEST(the_master_plays_on_its_further_outputs_as_it_plays_on_its_own)
{
    rig r;
    BM_REQUIRE(rig_open(&r, RATE, 256, 65536));
    rig_dc(&r, 0, 0, 1.0f);
    rig_dc(&r, 0, 1, 0.5f);
    rig_track(&r, 0, 2);
    M_SET(&r, BM_PARAM_GAIN, -6.0206f);
    float *el = rig_mout(&r, 0, 0), *er = rig_mout(&r, 0, 1), *fl = rig_mout(&r, 2, 0);
    rig_mout(&r, 1, 0);
    /* switched on before anything has played: there from the first sample */
    rig_output_switch(&r, BM_STRIP_MASTER, 0, 0, true);
    settle(&r);
    BM_CHECK_NEAR(LAST(r.out[0]), 0.5f, 1e-5);
    BM_CHECK_NEAR(LAST(r.out[1]), 0.25f, 1e-5);
    BM_CHECK(memcmp(el, r.out[0], r.pos * sizeof(float)) == 0);
    BM_CHECK(memcmp(er, r.out[1], r.pos * sizeof(float)) == 0);
    BM_CHECK(all_zero(fl, 0, r.pos) && all_zero(r.mout[1][0], 0, r.pos));

    /* another one while the master plays: it fades in, the master and the
     * first do not move */
    const uint32_t ramp = bm_mixer_ramp_frames(r.m, BM_PARAM_GAIN);
    uint32_t from = r.pos;
    rig_output_switch(&r, BM_STRIP_MASTER, 0, 2, true);
    BM_CHECK(!bm_mixer_rt_settled(r.m));
    rig_run(&r, ramp + 512);
    BM_CHECK(bm_mixer_rt_settled(r.m));
    BM_CHECK(max_step(fl, from - 1, r.pos) <= 0.5 / ramp + 1e-6);
    BM_CHECK_NEAR(LAST(fl), 0.5f, 1e-5);
    BM_CHECK(fl[from] < 0.01f);
    BM_CHECK(memcmp(el + from, r.out[0] + from, (r.pos - from) * sizeof(float)) == 0);
    BM_CHECK_NEAR(r.out[0][from], 0.5f, 1e-5);

    /* the master's mute and fader are in every one of them */
    M_SET(&r, BM_PARAM_MUTE, 1.0f);
    settle(&r);
    BM_CHECK_EQ_I(LAST(el) == 0.0f && LAST(fl) == 0.0f && LAST(r.out[0]) == 0.0f, 1);
    /* switched while nothing comes out of the master: unheard, at once */
    rig_output_switch(&r, BM_STRIP_MASTER, 0, 0, false);
    BM_CHECK(bm_mixer_rt_settled(r.m));
    M_SET(&r, BM_PARAM_MUTE, 0.0f);
    from = r.pos;
    settle(&r);
    BM_CHECK(all_zero(el, from, r.pos));
    BM_CHECK_NEAR(LAST(fl), 0.5f, 1e-5);

    /* off again while it plays: a fade, not a cut */
    from = r.pos;
    rig_output_switch(&r, BM_STRIP_MASTER, 0, 2, false);
    rig_run(&r, ramp + 512);
    BM_CHECK(max_step(fl, from - 1, r.pos) <= 0.5 / ramp + 1e-6);
    BM_CHECK_EQ_I(LAST(fl) == 0.0f, 1);
    BM_CHECK_NEAR(LAST(r.out[0]), 0.5f, 1e-5);
    rig_close(&r);
}

BM_TEST(a_further_output_of_the_master_adds_to_what_shares_it)
{
    rig r;
    BM_REQUIRE(rig_open(&r, RATE, 256, 32768));
    rig_dc(&r, 0, 0, 1.0f);
    rig_dc(&r, 0, 1, 1.0f);
    rig_track(&r, 0, 2);
    rig_bus(&r, 0, true);
    rig_bus_direct(&r, 0, true);
    T_SEND(&r, 0, 0, -6.0206f);
    /* the master's further output and a bus's direct out on one pair */
    float *sl = rig_mout(&r, 1, 0), *sr = rig_mout(&r, 1, 1);
    r.bout[0][0] = sl;
    r.bout[0][1] = sr;
    rig_output_switch(&r, BM_STRIP_MASTER, 0, 1, true);
    settle(&r);
    BM_CHECK_NEAR(LAST(r.out[0]), 1.0f, 1e-6);
    BM_CHECK_NEAR(LAST(sl), 1.5f, 1e-5);
    BM_CHECK_NEAR(LAST(sr), 1.5f, 1e-5);
    r.bout[0][0] = r.bout[0][1] = NULL;            /* the rig frees them once */
    rig_close(&r);
}

BM_TEST(solo_rules_hold_for_a_bus_on_a_direct_out)
{
    rig r;
    BM_REQUIRE(rig_open(&r, RATE, 256, 65536));
    rig_dc(&r, 0, 0, 1.0f);
    rig_dc(&r, 1, 0, 0.5f);
    rig_track(&r, 0, 1);
    rig_track(&r, 1, 1);
    rig_bus(&r, 0, true);
    rig_bus(&r, 1, true);
    rig_bus_direct(&r, 0, true);
    float *dl = rig_bout(&r, 0, 0);
    T_SEND(&r, 0, 0, 0.0f);
    T_SEND(&r, 1, 0, 0.0f);
    settle(&r);
    BM_CHECK_NEAR(LAST(dl), 1.5f * SQ, 1e-5);

    /* another bus soloed: this one is silent; a track soloed: only its send */
    B_SET(&r, 1, BM_PARAM_SOLO, 1.0f);
    settle(&r);
    BM_CHECK_EQ_I(LAST(dl) == 0.0f, 1);
    B_SET(&r, 1, BM_PARAM_SOLO, 0.0f);
    T_SET(&r, 1, BM_PARAM_SOLO, 1.0f);
    settle(&r);
    BM_CHECK_NEAR(LAST(dl), 0.5f * SQ, 1e-5);
    rig_close(&r);
}

/* The same scene at two block sizes, with a stamped change in the middle. */
static void scene(rig *r, uint32_t block)
{
    BM_REQUIRE(rig_open(r, RATE, block, 16384));
    rig_signal(r, 0, 0, BM_DUMMY_SIG_NOISE, 0.8f, 0);
    rig_signal(r, 1, 0, BM_DUMMY_SIG_NOISE, 0.8f, 1);
    rig_signal(r, 1, 1, BM_DUMMY_SIG_NOISE, 0.8f, 2);
    rig_track(r, 0, 1);
    rig_track(r, 1, 2);
    rig_bus_wide(r, 0, BM_BUS_CONFIG_BUS, 1);
    rig_bus_wide(r, 1, BM_BUS_CONFIG_GROUP, 1);
    rig_bus_wide(r, 2, BM_BUS_CONFIG_BUS, 2);
    rig_bus_direct(r, 0, true);
    rig_bus_direct(r, 2, true);
    rig_bout(r, 0, 0);
    rig_bout(r, 2, 0);
    rig_bout(r, 2, 1);
    rig_output(r, 1, 1);
    T_SEND(r, 0, 0, -3.0f);
    T_SEND(r, 1, 0, -9.0f);
    T_SEND(r, 1, 2, 0.0f);
    T_SET(r, 0, BM_PARAM_PAN, -0.4f);
    B_SET(r, 1, BM_PARAM_PAN, 0.6f);
    rig_set_at(r, 3001, BM_STRIP_BUS, 0, BM_PARAM_GAIN, 0, -12.0f);
    rig_set_at(r, 5003, BM_STRIP_BUS, 2, BM_PARAM_PAN, 0, 0.5f);
    rig_set_at(r, 7007, BM_STRIP_TRACK, 1, BM_PARAM_GAIN, 0, -20.0f);
    rig_run(r, 12288);
}

BM_TEST(widths_and_direct_outs_do_not_depend_on_the_block_size)
{
    rig a, b;
    scene(&a, 64);
    scene(&b, 1024);
    BM_REQUIRE(a.m && b.m);
    const size_t bytes = 12288 * sizeof(float);
    BM_CHECK(memcmp(a.out[0], b.out[0], bytes) == 0);
    BM_CHECK(memcmp(a.out[1], b.out[1], bytes) == 0);
    BM_CHECK(memcmp(a.bout[0][0], b.bout[0][0], bytes) == 0);
    BM_CHECK(memcmp(a.bout[2][0], b.bout[2][0], bytes) == 0);
    BM_CHECK(memcmp(a.bout[2][1], b.bout[2][1], bytes) == 0);
    /* and something is in each of them */
    BM_CHECK(!all_zero(a.out[0], 0, 12288) && !all_zero(a.bout[0][0], 0, 12288) &&
             !all_zero(a.bout[2][1], 0, 12288));
    BM_CHECK_EQ_U(rig_bad_samples(a.bout[0][0], 12288) + rig_bad_samples(a.bout[2][0], 12288), 0);
    rig_close(&a);
    rig_close(&b);
}

BM_TEST_MAIN("mixer_buses",
             BM_CASE(a_send_to_a_mono_bus_is_taken_before_the_pan),
             BM_CASE(a_stereo_track_feeds_a_mono_bus_half_of_each_side),
             BM_CASE(a_mono_bus_is_panned_into_the_master_with_constant_power),
             BM_CASE(a_mono_bus_has_one_meter_and_gives_its_inserts_one_channel),
             BM_CASE(a_bus_changed_between_mono_and_stereo_keeps_its_values),
             BM_CASE(a_change_of_width_is_heard_at_once_and_without_a_bump),
             BM_CASE(a_mono_group_takes_its_members_before_their_pan),
             BM_CASE(a_bus_on_its_direct_out_is_not_in_the_master),
             BM_CASE(a_mono_bus_plays_one_channel_on_its_direct_out_whatever_its_pan),
             BM_CASE(direct_outs_add_to_what_shares_their_output),
             BM_CASE(a_direct_out_that_is_not_connected_is_silent_and_harmless),
             BM_CASE(a_bus_crosses_over_between_the_master_and_its_direct_out),
             BM_CASE(a_bus_that_starts_or_ends_on_a_direct_out_never_touches_the_master),
             BM_CASE(a_bus_plays_to_the_master_and_to_each_of_its_direct_outs),
             BM_CASE(a_new_bus_in_a_slot_starts_on_the_master_without_direct_outs),
             BM_CASE(the_master_plays_on_its_further_outputs_as_it_plays_on_its_own),
             BM_CASE(a_further_output_of_the_master_adds_to_what_shares_it),
             BM_CASE(solo_rules_hold_for_a_bus_on_a_direct_out),
             BM_CASE(widths_and_direct_outs_do_not_depend_on_the_block_size))
