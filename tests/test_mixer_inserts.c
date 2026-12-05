/*
 * The mixer's insert slots (bm_mixer.h, "Inserts"; ARCHITECTURE.md
 * sections 5 and 12): where in each strip they run, in which order, on
 * what, how processors come and go, and what a track that changes between
 * mono and stereo does with the ones it has.  Toy processors with a call
 * log, so every assertion is exact.
 */
#include "bm_test.h"
#include "test_mixer_rig.h"

#include "breadmix/bm_insert.h"

#include <math.h>

#define RATE  48000u
#define BLOCK 256u

/* y = x * gain + offset, with a log of its calls. */
typedef struct toy {
    bm_processor base;
    float        gain, offset;
    bool         emit_nan;
    uint32_t     prepared_ch;      /* what it can take */
    uint32_t     calls, frames, resets, params, over;   /* over: more channels than prepared */
    uint32_t     min_n, max_n, last_ch;
    float        last_param;
} toy;

static void toy_process(bm_processor *p, bm_sample_t *const *io, uint32_t ch, uint32_t n)
{
    toy *t = (toy *)p;
    t->calls++;
    t->frames += n;
    t->last_ch = ch;
    if (ch > t->prepared_ch) {
        t->over++;
        return;                    /* it would write past its state */
    }
    if (!t->min_n || n < t->min_n) t->min_n = n;
    if (n > t->max_n) t->max_n = n;
    for (uint32_t c = 0; c < ch; c++)
        for (uint32_t i = 0; i < n; i++)
            io[c][i] = t->emit_nan ? nanf("") : io[c][i] * t->gain + t->offset;
}

static void toy_reset(bm_processor *p)
{
    ((toy *)p)->resets++;
}

static void toy_param(bm_processor *p, uint32_t i, float v)
{
    toy *t = (toy *)p;
    t->params++;
    t->last_param = v;
    if (i == 0) t->gain = v;
}

static const bm_processor_vtbl toy_vt = {
    "toy", NULL, toy_reset, toy_process, toy_param, NULL, NULL, NULL, NULL,
};

static void toy_init(toy *t, float gain, float offset, uint32_t channels)
{
    memset(t, 0, sizeof *t);
    t->base.vt = &toy_vt;
    t->gain = gain;
    t->offset = offset;
    t->prepared_ch = channels;
}

static bm_processor *insert(rig *r, bm_strip_kind kind, uint16_t strip, uint32_t slot,
                            toy *t)
{
    bm_ctl_msg m;
    memset(&m, 0, sizeof m);
    m.frame = BM_FRAME_NOW;
    m.type = BM_CTL_INSERT_SET;
    m.strip_kind = (uint8_t)kind;
    m.strip = strip;
    m.index = (uint8_t)slot;
    m.data.ptr = t ? &t->base : NULL;
    return bm_mixer_rt_apply(r->m, &m);
}

static void bypass(rig *r, bm_strip_kind kind, uint16_t strip, uint32_t slot, bool on)
{
    bm_ctl_msg m;
    memset(&m, 0, sizeof m);
    m.frame = BM_FRAME_NOW;
    m.type = BM_CTL_INSERT_BYPASS;
    m.strip_kind = (uint8_t)kind;
    m.strip = strip;
    m.index = (uint8_t)slot;
    m.value.u = on;
    BM_CHECK(bm_mixer_rt_apply(r->m, &m) == NULL);
}

static void fx_param(rig *r, bm_strip_kind kind, uint16_t strip, uint32_t slot, uint32_t p,
                     float v)
{
    bm_ctl_msg m;
    memset(&m, 0, sizeof m);
    m.frame = BM_FRAME_NOW;
    m.type = BM_CTL_INSERT_PARAM;
    m.strip_kind = (uint8_t)kind;
    m.strip = strip;
    m.index = (uint8_t)slot;
    m.aux = p;
    m.value.f = v;
    BM_CHECK(bm_mixer_rt_apply(r->m, &m) == NULL);
}

/* A mono track at unity to both sides would be -3 dB: hard left instead. */
static void flat_track(rig *r, uint16_t slot, uint32_t channels)
{
    rig_track(r, slot, channels);
    if (channels == 1) T_SET(r, slot, BM_PARAM_PAN, -1.0f);
}

/* The last sample of the left output after the gains have settled. */
static float out_left(rig *r)
{
    rig_settle(r);
    rig_run(r, BLOCK);
    return r->out[0][r->pos - 1];
}

BM_TEST(inserts_run_where_the_graph_has_them)
{
    rig r;
    BM_REQUIRE(rig_open(&r, RATE, BLOCK, 1u << 16));
    flat_track(&r, 3, 1);
    rig_dc(&r, 3, 0, 0.25f);
    BM_CHECK_NEAR(out_left(&r), 0.25f, 1e-7);

    /* Track: before the fader, after the copy (the source is untouched),
     * and the meter of the input is the source's. */
    toy t;
    toy_init(&t, 2.0f, 0.0f, 1);
    BM_CHECK(insert(&r, BM_STRIP_TRACK, 3, 0, &t) == NULL);
    T_SET(&r, 3, BM_PARAM_GAIN, -6.0f);
    const float g6 = powf(10.0f, -6.0f / 20.0f);
    BM_CHECK_NEAR(out_left(&r), 0.25f * 2.0f * g6, 1e-6);
    BM_CHECK(r.src[3][0][r.pos - 1] == 0.25f);
    BM_CHECK_EQ_U(t.last_ch, 1);
    BM_CHECK_EQ_U(t.over, 0);
    bm_meter_snapshot snap;
    bm_mixer_rt_collect_meters(r.m, &snap);
    rig_run(&r, BLOCK);
    bm_mixer_rt_collect_meters(r.m, &snap);
    BM_CHECK_NEAR(snap.track_in[3][0], 0.25f, 1e-7);
    T_SET(&r, 3, BM_PARAM_GAIN, 0.0f);

    /* In slot order: (x * 2 + 0) then (x * 1 + 0.5) is not the other way. */
    toy o;
    toy_init(&o, 1.0f, 0.5f, 1);
    BM_CHECK(insert(&r, BM_STRIP_TRACK, 3, 2, &o) == NULL);
    BM_CHECK_NEAR(out_left(&r), 0.25f * 2.0f + 0.5f, 1e-6);
    BM_CHECK(insert(&r, BM_STRIP_TRACK, 3, 0, NULL) == &t.base);
    BM_CHECK(insert(&r, BM_STRIP_TRACK, 3, 2, NULL) == &o.base);
    BM_CHECK(insert(&r, BM_STRIP_TRACK, 3, 0, &o) == NULL);
    BM_CHECK(insert(&r, BM_STRIP_TRACK, 3, 1, &t) == NULL);
    BM_CHECK_NEAR(out_left(&r), (0.25f + 0.5f) * 2.0f, 1e-6);
    BM_CHECK(insert(&r, BM_STRIP_TRACK, 3, 0, NULL) == &o.base);
    BM_CHECK(insert(&r, BM_STRIP_TRACK, 3, 1, NULL) == &t.base);

    /* Bus: on the sum of the sends, before its fader. */
    rig_bus(&r, 1, true);
    T_SEND(&r, 3, 1, 0.0f);
    T_SET(&r, 3, BM_PARAM_TO_MASTER, 0.0f);
    B_SET(&r, 1, BM_PARAM_PAN, -1.0f);         /* balance: the left side stays */
    BM_CHECK_NEAR(out_left(&r), 0.25f, 1e-6);
    toy b;
    toy_init(&b, 3.0f, 0.0f, 2);
    BM_CHECK(insert(&r, BM_STRIP_BUS, 1, 3, &b) == NULL);
    BM_CHECK_NEAR(out_left(&r), 0.75f, 1e-6);
    BM_CHECK_EQ_U(b.last_ch, 2);

    /* Master: on the sum, before its fader; the meter is after it. */
    toy mst;
    toy_init(&mst, 0.5f, 0.0f, 2);
    BM_CHECK(insert(&r, BM_STRIP_MASTER, 0, 1, &mst) == NULL);
    M_SET(&r, BM_PARAM_GAIN, -6.0f);
    BM_CHECK_NEAR(out_left(&r), 0.75f * 0.5f * g6, 1e-6);
    bm_mixer_rt_collect_meters(r.m, &snap);
    rig_run(&r, BLOCK);
    bm_mixer_rt_collect_meters(r.m, &snap);
    BM_CHECK_NEAR(snap.master_out[0], 0.75f * 0.5f * g6, 1e-6);
    BM_CHECK_EQ_U(mst.last_ch, 2);

    /* Bypass leaves the signal alone and resets when it is switched off;
     * parameters reach the processor bypassed or not. */
    bypass(&r, BM_STRIP_MASTER, 0, 1, true);
    const uint32_t calls = mst.calls;
    BM_CHECK_NEAR(out_left(&r), 0.75f * g6, 1e-6);
    BM_CHECK_EQ_U(mst.calls, calls);
    fx_param(&r, BM_STRIP_MASTER, 0, 1, 0, 0.25f);
    BM_CHECK_EQ_U(mst.params, 1);
    BM_CHECK_EQ_U(mst.resets, 0);
    bypass(&r, BM_STRIP_MASTER, 0, 1, false);
    BM_CHECK_EQ_U(mst.resets, 1);
    BM_CHECK_NEAR(out_left(&r), 0.75f * 0.25f * g6, 1e-6);

    BM_CHECK_EQ_U(t.over + o.over + b.over + mst.over, 0);
    BM_CHECK(insert(&r, BM_STRIP_BUS, 1, 3, NULL) == &b.base);
    BM_CHECK(insert(&r, BM_STRIP_MASTER, 0, 1, NULL) == &mst.base);
    rig_close(&r);
}

BM_TEST(a_slot_that_does_not_exist_gives_the_processor_back)
{
    rig r;
    BM_REQUIRE(rig_open(&r, RATE, BLOCK, 4096));
    toy t;
    toy_init(&t, 1.0f, 0.0f, 2);
    BM_CHECK(insert(&r, BM_STRIP_TRACK, BM_MAX_TRACKS, 0, &t) == &t.base);
    BM_CHECK(insert(&r, BM_STRIP_BUS, BM_MAX_BUSES, 0, &t) == &t.base);
    BM_CHECK(insert(&r, BM_STRIP_TRACK, 0, BM_MAX_INSERTS, &t) == &t.base);
    BM_CHECK(insert(&r, BM_STRIP_MASTER, 0, 200, &t) == &t.base);
    BM_CHECK(insert(&r, (bm_strip_kind)9, 0, 0, &t) == &t.base);
    /* A strip that is off takes one (its owner empties it on removal) and
     * does not run it. */
    BM_CHECK(insert(&r, BM_STRIP_BUS, 5, 0, &t) == NULL);
    rig_run(&r, BLOCK * 4);
    BM_CHECK_EQ_U(t.calls, 0);
    toy u;
    toy_init(&u, 1.0f, 0.0f, 2);
    BM_CHECK(insert(&r, BM_STRIP_BUS, 5, 0, &u) == &t.base);
    BM_CHECK(insert(&r, BM_STRIP_BUS, 5, 0, NULL) == &u.base);
    BM_CHECK(insert(&r, BM_STRIP_BUS, 5, 0, NULL) == NULL);
    rig_close(&r);
}

BM_TEST(an_insert_has_a_tail_on_silence_and_its_garbage_stops_at_the_strip)
{
    rig r;
    BM_REQUIRE(rig_open(&r, RATE, BLOCK, 1u << 15));
    flat_track(&r, 0, 1);                  /* no source at all */
    toy t;
    toy_init(&t, 1.0f, 0.125f, 1);
    BM_CHECK(insert(&r, BM_STRIP_TRACK, 0, 1, &t) == NULL);
    BM_CHECK_NEAR(out_left(&r), 0.125f, 1e-7);      /* it made a sound of its own */
    BM_CHECK(t.calls > 0);

    /* Bypassed, with nothing coming in: the strip is not even run. */
    bypass(&r, BM_STRIP_TRACK, 0, 1, true);
    const uint32_t calls = t.calls;
    BM_CHECK(out_left(&r) == 0.0f);
    BM_CHECK_EQ_U(t.calls, calls);
    bypass(&r, BM_STRIP_TRACK, 0, 1, false);

    /* NaN out of an effect is silence after it, on every strip. */
    rig_dc(&r, 0, 0, 0.5f);
    t.emit_nan = true;
    rig_settle(&r);
    rig_run(&r, BLOCK * 2);
    BM_CHECK_EQ_U(rig_bad_samples(r.out[0], r.pos), 0);
    BM_CHECK_EQ_U(rig_bad_samples(r.out[1], r.pos), 0);
    BM_CHECK(r.out[0][r.pos - 1] == 0.0f);
    t.emit_nan = false;
    toy m;
    toy_init(&m, 1.0f, 0.0f, 2);
    m.emit_nan = true;
    BM_CHECK(insert(&r, BM_STRIP_MASTER, 0, 0, &m) == NULL);
    rig_run(&r, BLOCK * 2);
    BM_CHECK_EQ_U(rig_bad_samples(r.out[0], r.pos), 0);
    BM_CHECK(r.out[0][r.pos - 1] == 0.0f);
    BM_CHECK(insert(&r, BM_STRIP_MASTER, 0, 0, NULL) == &m.base);
    BM_CHECK(insert(&r, BM_STRIP_TRACK, 0, 1, NULL) == &t.base);
    rig_close(&r);
}

BM_TEST(a_track_turned_stereo_leaves_out_what_was_prepared_for_mono)
{
    rig r;
    BM_REQUIRE(rig_open(&r, RATE, BLOCK, 1u << 16));
    flat_track(&r, 7, 1);
    rig_dc(&r, 7, 0, 0.25f);
    rig_dc(&r, 7, 1, 0.25f);
    toy mono;
    toy_init(&mono, 2.0f, 0.0f, 1);
    BM_CHECK(insert(&r, BM_STRIP_TRACK, 7, 0, &mono) == NULL);
    BM_CHECK_NEAR(out_left(&r), 0.5f, 1e-6);

    /* Stereo now: the mono processor waits, the signal is dry. */
    rig_track(&r, 7, 2);
    T_SET(&r, 7, BM_PARAM_PAN, 0.0f);
    const uint32_t calls = mono.calls;
    BM_CHECK_NEAR(out_left(&r), 0.25f, 1e-6);
    BM_CHECK_EQ_U(mono.calls, calls);
    BM_CHECK_EQ_U(mono.over, 0);

    /* Its replacement, put in after the configuration, runs on two. */
    toy st;
    toy_init(&st, 4.0f, 0.0f, 2);
    BM_CHECK(insert(&r, BM_STRIP_TRACK, 7, 0, &st) == &mono.base);
    BM_CHECK_NEAR(out_left(&r), 1.0f, 1e-6);
    BM_CHECK_NEAR(r.out[1][r.pos - 1], 1.0f, 1e-6);
    BM_CHECK_EQ_U(st.last_ch, 2);

    /* And back: the stereo one may take one channel, but it is the same
     * rule, so it waits too. */
    rig_track(&r, 7, 1);
    T_SET(&r, 7, BM_PARAM_PAN, -1.0f);
    const uint32_t st_calls = st.calls;
    BM_CHECK_NEAR(out_left(&r), 0.25f, 1e-6);
    BM_CHECK_EQ_U(st.calls, st_calls);
    BM_CHECK(insert(&r, BM_STRIP_TRACK, 7, 0, NULL) == &st.base);

    /* A strip switched on in a slot whose processor came with it. */
    toy n;
    toy_init(&n, 2.0f, 0.0f, 2);
    flat_track(&r, 9, 2);
    BM_CHECK(insert(&r, BM_STRIP_TRACK, 9, 3, &n) == NULL);
    rig_dc(&r, 9, 0, 0.125f);
    rig_dc(&r, 9, 1, 0.125f);
    T_SET(&r, 7, BM_PARAM_MUTE, 1.0f);
    BM_CHECK_NEAR(out_left(&r), 0.25f, 1e-6);
    BM_CHECK_EQ_U(n.last_ch, 2);
    BM_CHECK_EQ_U(mono.over + st.over + n.over, 0);
    BM_CHECK(insert(&r, BM_STRIP_TRACK, 9, 3, NULL) == &n.base);
    rig_close(&r);
}

BM_TEST(stamped_changes_cut_the_inserts_blocks_but_not_their_frames)
{
    rig r;
    BM_REQUIRE(rig_open(&r, RATE, BLOCK, 1u << 15));
    flat_track(&r, 0, 1);
    rig_dc(&r, 0, 0, 0.5f);
    rig_settle(&r);
    toy t, m;
    toy_init(&t, 1.0f, 0.0f, 1);
    toy_init(&m, 1.0f, 0.0f, 2);
    BM_CHECK(insert(&r, BM_STRIP_TRACK, 0, 0, &t) == NULL);
    BM_CHECK(insert(&r, BM_STRIP_MASTER, 0, 0, &m) == NULL);
    const bm_frames_t at = r.pos;
    rig_set_at(&r, at + 3, BM_STRIP_TRACK, 0, BM_PARAM_GAIN, 0, -3.0f);
    rig_set_at(&r, at + 100, BM_STRIP_TRACK, 0, BM_PARAM_GAIN, 0, -6.0f);
    rig_run(&r, BLOCK);
    BM_CHECK_EQ_U(t.frames, BLOCK);
    BM_CHECK_EQ_U(m.frames, BLOCK);
    BM_CHECK_EQ_U(t.calls, 3);
    BM_CHECK_EQ_U(t.min_n, 3);
    BM_CHECK(t.max_n <= BLOCK);
    BM_CHECK(insert(&r, BM_STRIP_TRACK, 0, 0, NULL) == &t.base);
    BM_CHECK(insert(&r, BM_STRIP_MASTER, 0, 0, NULL) == &m.base);
    rig_close(&r);
}

BM_TEST_MAIN("mixer-inserts",
             BM_CASE(inserts_run_where_the_graph_has_them),
             BM_CASE(a_slot_that_does_not_exist_gives_the_processor_back),
             BM_CASE(an_insert_has_a_tail_on_silence_and_its_garbage_stops_at_the_strip),
             BM_CASE(a_track_turned_stereo_leaves_out_what_was_prepared_for_mono),
             BM_CASE(stamped_changes_cut_the_inserts_blocks_but_not_their_frames))
