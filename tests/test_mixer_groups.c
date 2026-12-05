/*
 * Groups in the mixer (bm_mixer.h, docs/ARCHITECTURE.md 5.3): a bus slot
 * switched on as a group takes the main output of its member tracks
 * (BM_CTL_TRACK_OUTPUT) instead of the master, and no sends; it is
 * processed like a bus.  Exact values, the solo and mute rules against a
 * reference of their own, crossovers without a click, groups that go.
 */
#include "bm_test.h"

#include "test_mixer_rig.h"

#include "breadmix/bm_insert.h"

#define RATE 48000u

/* ---- messages ---------------------------------------------------------- */

static void rig_group(rig *r, uint16_t slot, bool on)
{
    bm_ctl_msg m;
    memset(&m, 0, sizeof m);
    m.frame = BM_FRAME_NOW;
    m.type = BM_CTL_BUS_CONFIG;
    m.strip_kind = BM_STRIP_BUS;
    m.strip = slot;
    m.value.u = on ? BM_BUS_CONFIG_GROUP : 0u;
    bm_mixer_rt_apply(r->m, &m);
}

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

/* The last sample of the next `n` frames, left. */
static float run_last(rig *r, uint32_t n)
{
    rig_run(r, n);
    return r->out[0][r->pos - 1];
}

static bool absmax_nonzero(const float *b, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++)
        if (b[i] != 0.0f) return true;
    return false;
}

static double max_step(const float *b, uint32_t from, uint32_t to)
{
    double m = 0.0;
    for (uint32_t i = from + 1; i <= to; i++) {
        const double d = fabs((double)b[i] - (double)b[i - 1]);
        if (d > m) m = d;
    }
    return m;
}

/* A test insert: x * mul + add, counting what it was given. */
typedef struct tproc {
    bm_processor base;
    float    mul, add;
    uint32_t frames, channels;
} tproc;

static void tproc_process(bm_processor *p, bm_sample_t *const *io, uint32_t channels,
                          uint32_t nframes)
{
    tproc *t = (tproc *)p;
    t->frames += nframes;
    t->channels = channels;
    for (uint32_t c = 0; c < channels; c++)
        for (uint32_t i = 0; i < nframes; i++) io[c][i] = io[c][i] * t->mul + t->add;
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
 * Routing and values
 * --------------------------------------------------------------------- */

BM_TEST(a_group_takes_the_main_output_instead_of_the_master)
{
    rig r;
    BM_REQUIRE(rig_open(&r, RATE, 256, 32768));
    rig_signal(&r, 3, 0, BM_DUMMY_SIG_NOISE, 0.9f, 0);
    rig_signal(&r, 3, 1, BM_DUMMY_SIG_NOISE, 0.9f, 1);
    rig_track(&r, 3, 2);
    rig_group(&r, 2, true);
    rig_output(&r, 3, 2);
    BM_REQUIRE(rig_settle(&r) != UINT32_MAX);

    /* At 0 dB and centre the group passes its one member bit for bit, and
     * only once: the track no longer reaches the master directly. */
    uint32_t p = r.pos;
    rig_run(&r, 4096);
    BM_CHECK(memcmp(r.out[0] + p, r.src[3][0] + p, 4096 * sizeof(float)) == 0);
    BM_CHECK(memcmp(r.out[1] + p, r.src[3][1] + p, 4096 * sizeof(float)) == 0);

    /* Track fader, then the group's fader and balance, in that order. */
    const float g6 = bm_db_to_gain(-6.0f), g3 = bm_db_to_gain(-3.0f);
    T_SET(&r, 3, BM_PARAM_GAIN, -6.0f);
    B_SET(&r, 2, BM_PARAM_GAIN, -3.0f);
    B_SET(&r, 2, BM_PARAM_PAN, 0.5f);
    BM_REQUIRE(rig_settle(&r) != UINT32_MAX);
    p = r.pos;
    rig_run(&r, 2048);
    uint32_t wrong = 0;
    for (uint32_t i = p; i < p + 2048; i++) {
        wrong += r.out[0][i] != (r.src[3][0][i] * g6) * (g3 * 0.5f);
        wrong += r.out[1][i] != (r.src[3][1][i] * g6) * g3;
    }
    BM_CHECK_EQ_U(wrong, 0);

    /* The meters: the track's output before the group, the group after
     * its fader. */
    bm_meter_snapshot *sn = malloc(sizeof *sn);
    BM_REQUIRE(sn != NULL);
    bm_mixer_rt_collect_meters(r.m, sn);
    rig_dc(&r, 3, 0, 0.5f);
    rig_dc(&r, 3, 1, 0.5f);
    rig_run(&r, 256);
    bm_mixer_rt_collect_meters(r.m, sn);
    BM_CHECK(sn->track_out[3][1] == 0.5f * g6);
    BM_CHECK(sn->bus_out[2][1] == 0.5f * g6 * g3);
    BM_CHECK(sn->master_out[1] == 0.5f * g6 * g3);
    free(sn);

    /* to_master switches the main output wherever it goes. */
    T_SET(&r, 3, BM_PARAM_TO_MASTER, 0.0f);
    BM_REQUIRE(rig_settle(&r) != UINT32_MAX);
    BM_CHECK(run_last(&r, 64) == 0.0f);
    T_SET(&r, 3, BM_PARAM_TO_MASTER, 1.0f);
    BM_REQUIRE(rig_settle(&r) != UINT32_MAX);
    BM_CHECK(run_last(&r, 64) == 0.5f * g6 * g3 * 0.5f);

    /* Back to the master: the group's fader no longer applies. */
    rig_output(&r, 3, BM_NO_GROUP);
    BM_REQUIRE(rig_settle(&r) != UINT32_MAX);
    BM_CHECK(run_last(&r, 64) == 0.5f * g6);
    BM_CHECK(r.out[1][r.pos - 1] == 0.5f * g6);

    /* A slot that is not a group in use means the master. */
    rig_bus(&r, 4, true);
    rig_output(&r, 3, 4);
    rig_output(&r, 3, 6);
    rig_output(&r, 3, 200);
    BM_REQUIRE(rig_settle(&r) != UINT32_MAX);
    BM_CHECK(run_last(&r, 64) == 0.5f * g6);
    rig_close(&r);
}

BM_TEST(sends_stay_and_nothing_sends_to_a_group)
{
    rig r;
    BM_REQUIRE(rig_open(&r, RATE, 128, 32768));
    rig_dc(&r, 0, 0, 0.25f);
    rig_dc(&r, 0, 1, 0.25f);
    rig_track(&r, 0, 2);
    rig_bus(&r, 1, true);                 /* the "reverb" */
    rig_group(&r, 5, true);
    rig_output(&r, 0, 5);
    T_SEND(&r, 0, 1, 0.0f);
    B_SET(&r, 5, BM_PARAM_GAIN, -6.0f);
    BM_REQUIRE(rig_settle(&r) != UINT32_MAX);
    const float g6 = bm_db_to_gain(-6.0f);
    /* through the group and through the bus, each once */
    BM_CHECK(run_last(&r, 128) == 0.25f * g6 + 0.25f);

    /* A send to the group's slot is no path: nothing changes. */
    T_SEND(&r, 0, 5, 0.0f);
    T_SEND_PRE(&r, 0, 5, 1.0f);
    BM_REQUIRE(rig_settle(&r) != UINT32_MAX);
    BM_CHECK(run_last(&r, 128) == 0.25f * g6 + 0.25f);

    /* A pre-fader send still leaves before the fader: with the fader off
     * the group gets nothing and the bus everything. */
    T_SEND_PRE(&r, 0, 1, 1.0f);
    T_SET(&r, 0, BM_PARAM_GAIN, BM_GAIN_MIN_DB);
    BM_REQUIRE(rig_settle(&r) != UINT32_MAX);
    BM_CHECK(run_last(&r, 128) == 0.25f);

    /* The group's mute closes the group alone (like a bus's): the send
     * goes on.  Its solo makes it heard when muted. */
    T_SET(&r, 0, BM_PARAM_GAIN, 0.0f);
    T_SEND_PRE(&r, 0, 1, 0.0f);
    B_SET(&r, 5, BM_PARAM_MUTE, 1.0f);
    BM_REQUIRE(rig_settle(&r) != UINT32_MAX);
    BM_CHECK(run_last(&r, 128) == 0.25f);
    B_SET(&r, 5, BM_PARAM_SOLO, 1.0f);
    BM_REQUIRE(rig_settle(&r) != UINT32_MAX);
    BM_CHECK(run_last(&r, 128) == 0.25f * g6 + 0.25f);
    rig_close(&r);
}

BM_TEST(a_groups_inserts_process_the_sum_of_its_members)
{
    rig r;
    BM_REQUIRE(rig_open(&r, RATE, 64, 16384));
    rig_dc(&r, 0, 0, 0.25f);
    rig_track(&r, 0, 1);
    T_SET(&r, 0, BM_PARAM_PAN, -1.0f);
    rig_dc(&r, 1, 0, 0.125f);
    rig_track(&r, 1, 1);
    T_SET(&r, 1, BM_PARAM_PAN, -1.0f);
    rig_dc(&r, 2, 0, 0.0625f);
    rig_track(&r, 2, 1);                  /* not a member */
    T_SET(&r, 2, BM_PARAM_PAN, -1.0f);
    rig_group(&r, 7, true);
    rig_output(&r, 0, 7);
    rig_output(&r, 1, 7);
    B_SET(&r, 7, BM_PARAM_GAIN, -6.0f);
    BM_REQUIRE(rig_settle(&r) != UINT32_MAX);

    tproc fx;
    memset(&fx, 0, sizeof fx);
    fx.base.vt = &tproc_vt;
    fx.mul = 2.0f;
    fx.add = 0.5f;
    BM_CHECK(insert_set(&r, BM_STRIP_BUS, 7, 0, &fx) == NULL);
    const float g6 = bm_db_to_gain(-6.0f);
    /* after the sum, before the group's fader; the other track beside it */
    BM_CHECK(run_last(&r, 64) == ((0.25f + 0.125f) * 2.0f + 0.5f) * g6 + 0.0625f);
    BM_CHECK(r.out[1][r.pos - 1] == 0.5f * g6);           /* the right side has the insert too */
    BM_CHECK_EQ_U(fx.channels, 2);
    fx.frames = 0;
    rig_run(&r, 640);
    BM_CHECK_EQ_U(fx.frames, 640);
    BM_CHECK(insert_set(&r, BM_STRIP_BUS, 7, 0, NULL) == &fx);
    rig_close(&r);
}

/* ------------------------------------------------------------------------
 * Changes of membership
 * --------------------------------------------------------------------- */

/* out[at - 1] is `from`, out[at .. at + len - 1] the straight line to `to`
 * (within float rounding), held after. */
static uint32_t off_ramp(const float *out, uint32_t at, uint32_t len, float from, float to)
{
    uint32_t off = 0;
    const double step = ((double)to - (double)from) / (double)len;
    for (uint32_t n = 1; n <= len; n++)
        off += fabs((double)out[at + n - 1] - ((double)from + step * n)) > 2e-6;
    for (uint32_t i = at + len; i < at + len + 64; i++) off += fabs((double)out[i] - to) > 1e-7;
    return off + (out[at - 1] != from);
}

BM_TEST(moving_a_track_crosses_over_without_a_click)
{
    rig r;
    BM_REQUIRE(rig_open(&r, RATE, 100, 48000));
    rig_dc(&r, 0, 0, 0.5f);
    rig_dc(&r, 0, 1, 0.5f);
    rig_track(&r, 0, 2);
    rig_group(&r, 1, true);
    rig_group(&r, 3, true);
    B_SET(&r, 1, BM_PARAM_GAIN, -6.0f);
    B_SET(&r, 3, BM_PARAM_GAIN, 6.0f);
    BM_REQUIRE(rig_settle(&r) != UINT32_MAX);
    const uint32_t len = bm_mixer_ramp_frames(r.m, BM_PARAM_TO_MASTER);
    BM_CHECK_EQ_U(len, 960);
    const float a = 0.5f, b = 0.5f * bm_db_to_gain(-6.0f), c = 0.5f * bm_db_to_gain(6.0f);
    struct { uint32_t to; float from, want; const char *what; } steps[] = {
        { 1, a, b, "master to group 1" },
        { 3, b, c, "group 1 to group 3" },
        { BM_NO_GROUP, c, a, "group 3 to the master" },
        { 3, a, c, "master to group 3" },
    };
    for (size_t i = 0; i < BM_ARRAY_LEN(steps); i++) {
        rig_run(&r, 37);                  /* a block boundary that is no multiple of 100 */
        const uint32_t at = r.pos;
        rig_output(&r, 0, steps[i].to);
        BM_CHECK_EQ_U(rig_settle(&r), (len + 99) / 100 * 100 - 0);
        rig_run(&r, 200);
        const uint32_t off = off_ramp(r.out[0], at, len, steps[i].from, steps[i].want);
        if (off) BM_FAIL_("%s: %u samples off the line", steps[i].what, off);
        bm_test_checks_++;
    }
    /* the same place again: nothing moves */
    rig_output(&r, 0, 3);
    BM_CHECK(bm_mixer_rt_settled(r.m));
    rig_close(&r);
}

BM_TEST(a_group_that_goes_sends_its_members_to_the_master)
{
    rig r;
    BM_REQUIRE(rig_open(&r, RATE, 64, 48000));
    rig_dc(&r, 0, 0, 0.5f);
    rig_dc(&r, 0, 1, 0.5f);
    rig_track(&r, 0, 2);
    rig_group(&r, 2, true);
    rig_output(&r, 0, 2);
    B_SET(&r, 2, BM_PARAM_GAIN, -6.0f);
    BM_REQUIRE(rig_settle(&r) != UINT32_MAX);
    const float g6 = bm_db_to_gain(-6.0f);
    BM_CHECK(run_last(&r, 64) == 0.5f * g6);

    /* Removed: it fades, the member crosses over to the master; no step
     * bigger than a ramp's, nothing lost on the way. */
    const uint32_t at = r.pos;
    rig_group(&r, 2, false);
    BM_REQUIRE(rig_settle(&r) != UINT32_MAX);
    rig_run(&r, 64);
    BM_CHECK(r.out[0][r.pos - 1] == 0.5f);
    const uint32_t fast = bm_mixer_ramp_frames(r.m, BM_PARAM_MUTE);
    BM_CHECK(max_step(r.out[0], at - 1, r.pos - 1) < 2.0 / fast);
    float low = 1.0f;
    for (uint32_t i = at; i < r.pos; i++) low = r.out[0][i] < low ? r.out[0][i] : low;
    BM_CHECK(low > 0.5f * g6 * 0.7f);     /* a crossover, not a gap */

    /* The slot used again, as a bus or as a group, does not take the old
     * member back. */
    rig_bus(&r, 2, true);
    T_SEND(&r, 0, 2, BM_GAIN_MIN_DB);
    BM_REQUIRE(rig_settle(&r) != UINT32_MAX);
    BM_CHECK(run_last(&r, 64) == 0.5f);
    rig_bus(&r, 2, false);
    BM_REQUIRE(rig_settle(&r) != UINT32_MAX);
    rig_group(&r, 2, true);
    BM_REQUIRE(rig_settle(&r) != UINT32_MAX);
    BM_CHECK(run_last(&r, 64) == 0.5f);

    /* A group that is gone again before it has faded: the same. */
    rig_output(&r, 0, 2);
    BM_REQUIRE(rig_settle(&r) != UINT32_MAX);
    rig_group(&r, 2, false);
    rig_run(&r, 64);
    rig_group(&r, 2, true);
    BM_REQUIRE(rig_settle(&r) != UINT32_MAX);
    BM_CHECK(run_last(&r, 64) == 0.5f);

    /* A member that is removed and comes back (another track in its slot)
     * starts on the master. */
    rig_output(&r, 0, 2);
    BM_REQUIRE(rig_settle(&r) != UINT32_MAX);
    rig_track(&r, 0, 0);
    BM_REQUIRE(rig_settle(&r) != UINT32_MAX);
    BM_CHECK(run_last(&r, 64) == 0.0f);
    rig_track(&r, 0, 2);
    BM_REQUIRE(rig_settle(&r) != UINT32_MAX);
    BM_CHECK(run_last(&r, 64) == 0.5f);
    rig_close(&r);
}

BM_TEST(a_slot_changes_its_role_in_place)
{
    rig r;
    BM_REQUIRE(rig_open(&r, RATE, 64, 48000));
    rig_dc(&r, 0, 0, 0.5f);
    rig_dc(&r, 0, 1, 0.5f);
    rig_track(&r, 0, 2);
    T_SET(&r, 0, BM_PARAM_TO_MASTER, 0.0f);
    rig_bus(&r, 1, true);
    T_SEND(&r, 0, 1, -6.0f);
    BM_REQUIRE(rig_settle(&r) != UINT32_MAX);
    const float g6 = bm_db_to_gain(-6.0f);
    BM_CHECK(run_last(&r, 64) == 0.5f * g6);

    /* A bus becomes a group: the send to it is gone and stays gone. */
    rig_group(&r, 1, true);
    BM_REQUIRE(rig_settle(&r) != UINT32_MAX);
    BM_CHECK(run_last(&r, 64) == 0.0f);
    T_SET(&r, 0, BM_PARAM_TO_MASTER, 1.0f);
    rig_output(&r, 0, 1);
    B_SET(&r, 1, BM_PARAM_GAIN, -6.0f);
    BM_REQUIRE(rig_settle(&r) != UINT32_MAX);
    BM_CHECK(run_last(&r, 64) == 0.5f * g6);

    /* ... and back: the member goes to the master, the send starts off. */
    rig_bus(&r, 1, true);
    BM_REQUIRE(rig_settle(&r) != UINT32_MAX);
    BM_CHECK(run_last(&r, 64) == 0.5f);
    T_SET(&r, 0, BM_PARAM_TO_MASTER, 0.0f);
    BM_REQUIRE(rig_settle(&r) != UINT32_MAX);
    BM_CHECK(run_last(&r, 64) == 0.0f);
    rig_close(&r);
}

/* ------------------------------------------------------------------------
 * Mute and solo
 * --------------------------------------------------------------------- */

/* The rules of docs/ARCHITECTURE.md 5.1 and 5.3 in plain double
 * arithmetic, for stereo tracks at centre (unity on both sides). */
typedef struct gscene {
    int    n;
    double in[4];
    bool   mute[4], solo[4];
    int    group[4];                    /* bus slot or -1 */
    double send[4][4];                  /* linear, 0 = off */
    bool   on[4], is_group[4], bmute[4], bsolo[4];
    double bgain[4];
} gscene;

static double gscene_ref(const gscene *s)
{
    bool any_ts = false, any_bs = false;
    bool soloed[4];
    for (int t = 0; t < s->n; t++) {
        soloed[t] = s->solo[t] || (s->group[t] >= 0 && s->bsolo[s->group[t]]);
        any_ts |= soloed[t];
    }
    for (int k = 0; k < 4; k++) any_bs |= s->on[k] && s->bsolo[k];
    const bool any = any_ts || any_bs;
    double mst = 0.0, bus[4] = { 0, 0, 0, 0 };
    for (int t = 0; t < s->n; t++) {
        const bool open = !s->mute[t] || s->solo[t];
        const double y = open && (!any || soloed[t]) ? s->in[t] : 0.0;
        if (s->group[t] >= 0) bus[s->group[t]] += y;
        else mst += y;
        for (int k = 0; k < 4; k++) {
            if (!s->on[k] || s->is_group[k]) continue;
            const bool pass = open && (!any || soloed[t] || s->bsolo[k]);
            bus[k] += pass ? s->in[t] * s->send[t][k] : 0.0;
        }
    }
    for (int k = 0; k < 4; k++) {
        if (!s->on[k]) continue;
        const bool open = (!s->bmute[k] || s->bsolo[k]) && (!any || s->bsolo[k] || any_ts);
        mst += open ? bus[k] * s->bgain[k] : 0.0;
    }
    return mst;
}

BM_TEST(every_mute_and_solo_combination_with_groups)
{
    rig r;
    BM_REQUIRE(rig_open(&r, RATE, 48, 2048));
    gscene s;
    memset(&s, 0, sizeof s);
    /* A and B in group 2, C and D on the master; A and C send to bus 0
     * (the reverb), D to bus 1; group 3 is empty. */
    s.n = 4;
    const double in[4] = { 0.011, 0.023, 0.047, 0.089 };
    const int grp[4] = { 2, 2, -1, -1 };
    for (uint16_t t = 0; t < 4; t++) {
        s.in[t] = in[t];
        s.group[t] = grp[t];
        rig_dc(&r, t, 0, (float)in[t]);
        rig_dc(&r, t, 1, (float)in[t]);
        rig_track(&r, t, 2);
    }
    for (uint16_t k = 0; k < 4; k++) {
        s.on[k] = true;
        s.is_group[k] = k >= 2;
        s.bgain[k] = k == 2 ? (double)bm_db_to_gain(-3.0f) : 1.0;
        if (s.is_group[k]) rig_group(&r, k, true);
        else rig_bus(&r, k, true);
    }
    B_SET(&r, 2, BM_PARAM_GAIN, -3.0f);
    rig_output(&r, 0, 2);
    rig_output(&r, 1, 2);
    s.send[0][0] = s.send[2][0] = (double)bm_db_to_gain(-6.0f);
    s.send[3][1] = 1.0;
    T_SEND(&r, 0, 0, -6.0f);
    T_SEND(&r, 2, 0, -6.0f);
    T_SEND(&r, 3, 1, 0.0f);
    BM_REQUIRE(rig_settle(&r) != UINT32_MAX);

    const uint32_t fast = bm_mixer_ramp_frames(r.m, BM_PARAM_MUTE);
    uint32_t wrong = 0, not_zero = 0, slow = 0, audible = 0;
    /* tracks A..C mute and solo (6 bits), bus 0, group 2 and the empty
     * group 3 mute and solo (6 bits) */
    for (uint32_t bits = 0; bits < (1u << 12); bits++) {
        for (uint16_t t = 0; t < 3; t++) {
            s.mute[t] = (bits >> t) & 1u;
            s.solo[t] = (bits >> (3 + t)) & 1u;
            T_SET(&r, t, BM_PARAM_MUTE, s.mute[t]);
            T_SET(&r, t, BM_PARAM_SOLO, s.solo[t]);
        }
        const uint16_t slots[3] = { 0, 2, 3 };
        for (int j = 0; j < 3; j++) {
            const uint16_t k = slots[j];
            s.bmute[k] = (bits >> (6 + 2 * j)) & 1u;
            s.bsolo[k] = (bits >> (7 + 2 * j)) & 1u;
            B_SET(&r, k, BM_PARAM_MUTE, s.bmute[k]);
            B_SET(&r, k, BM_PARAM_SOLO, s.bsolo[k]);
        }
        rig_rewind(&r);
        if (rig_settle(&r) > fast) slow++;
        rig_run(&r, 48);
        const double want = gscene_ref(&s);
        const float got = r.out[0][r.pos - 1];
        if (fabs((double)got - want) > 1e-6) {
            if (wrong < 5) BM_FAIL_("case %#x: %.6f, expected %.6f", bits, (double)got, want);
            wrong++;
        }
        if (want == 0.0 && got != 0.0f) not_zero++;
        if (want != 0.0) audible++;
    }
    BM_CHECK_EQ_U(wrong, 0);
    BM_CHECK_EQ_U(not_zero, 0);
    BM_CHECK_EQ_U(slow, 0);
    BM_CHECK(audible > 2000);
    rig_close(&r);
}

/* The rules as an engineer checks them at the desk: every path to the
 * master has its own decimal place. */
BM_TEST(group_solo_and_mute_at_the_desk)
{
    rig r;
    BM_REQUIRE(rig_open(&r, RATE, 64, 2048));
    /* Kick (slot 0) and Snare (1) in the drum group (bus slot 2), Bass (2)
     * on the master.  Kick sends to the reverb (bus 0).  Sources 1, 10 and
     * 100 (x 0.0001); the reverb is reached at -20 dB (0.1), so the Kick's
     * reverb is 0.1. */
    const float in[3] = { 0.0001f, 0.001f, 0.01f };
    for (uint16_t t = 0; t < 3; t++) {
        rig_dc(&r, t, 0, in[t]);
        rig_dc(&r, t, 1, in[t]);
        rig_track(&r, t, 2);
    }
    rig_bus(&r, 0, true);
    rig_group(&r, 2, true);
    rig_output(&r, 0, 2);
    rig_output(&r, 1, 2);
    T_SEND(&r, 0, 0, -20.0f);
    struct { bool mk, sk, ms, ss, mg, sg, sr; double want; const char *what; } cases[] = {
        { 0, 0, 0, 0, 0, 0, 0, 1 + 10 + 100 + 0.1, "nothing soloed: everything" },
        { 0, 0, 0, 0, 0, 1, 0, 1 + 10 + 0.1, "solo the group: its members, with their reverb" },
        { 0, 0, 0, 0, 1, 0, 0, 100 + 0.1, "mute the group: its output; the Kick's reverb stays" },
        { 0, 0, 0, 0, 1, 1, 0, 1 + 10 + 0.1, "the group muted and soloed: heard" },
        { 1, 0, 0, 0, 0, 1, 0, 10, "Kick muted in a soloed group stays muted" },
        { 0, 1, 0, 0, 0, 0, 0, 1 + 0.1, "solo the Kick: through its group and the reverb" },
        { 0, 0, 0, 1, 0, 0, 0, 10, "solo the Snare: through its group" },
        { 0, 1, 0, 0, 1, 0, 0, 0.1, "solo the Kick in a muted group: only its reverb" },
        { 0, 0, 0, 0, 0, 0, 1, 0.1, "solo the reverb: the bus and what feeds it" },
        { 0, 0, 0, 0, 0, 1, 1, 1 + 10 + 0.1, "solo the group and the reverb" },
        { 0, 0, 1, 0, 0, 1, 0, 1 + 0.1, "the Snare muted, the group soloed" },
    };
    for (size_t i = 0; i < BM_ARRAY_LEN(cases); i++) {
        T_SET(&r, 0, BM_PARAM_MUTE, cases[i].mk);
        T_SET(&r, 0, BM_PARAM_SOLO, cases[i].sk);
        T_SET(&r, 1, BM_PARAM_MUTE, cases[i].ms);
        T_SET(&r, 1, BM_PARAM_SOLO, cases[i].ss);
        B_SET(&r, 2, BM_PARAM_MUTE, cases[i].mg);
        B_SET(&r, 2, BM_PARAM_SOLO, cases[i].sg);
        B_SET(&r, 0, BM_PARAM_SOLO, cases[i].sr);
        rig_rewind(&r);
        BM_REQUIRE(rig_settle(&r) != UINT32_MAX);
        rig_run(&r, 64);
        const double got = (double)r.out[0][r.pos - 1] * 10000.0;
        if (fabs(got - cases[i].want) > 1e-3) BM_FAIL_("%s: %.4f, expected %.1f", cases[i].what, got, cases[i].want);
        bm_test_checks_++;
    }

    /* A track that joins a soloed group is soloed with it, and silent
     * when it leaves; the others hear of it. */
    for (uint16_t t = 0; t < 2; t++) {
        T_SET(&r, t, BM_PARAM_MUTE, 0.0f);
        T_SET(&r, t, BM_PARAM_SOLO, 0.0f);
    }
    B_SET(&r, 2, BM_PARAM_MUTE, 0.0f);
    B_SET(&r, 0, BM_PARAM_SOLO, 0.0f);
    B_SET(&r, 2, BM_PARAM_SOLO, 1.0f);
    rig_output(&r, 0, BM_NO_GROUP);
    rig_output(&r, 1, BM_NO_GROUP);
    rig_rewind(&r);
    BM_REQUIRE(rig_settle(&r) != UINT32_MAX);
    BM_CHECK(run_last(&r, 64) == 0.0f);                 /* an empty group soloed: silence */
    rig_output(&r, 2, 2);
    rig_rewind(&r);
    BM_REQUIRE(rig_settle(&r) != UINT32_MAX);
    BM_CHECK_NEAR((double)run_last(&r, 64) * 10000.0, 100.0, 1e-3);
    rig_output(&r, 2, BM_NO_GROUP);
    rig_rewind(&r);
    BM_REQUIRE(rig_settle(&r) != UINT32_MAX);
    BM_CHECK(run_last(&r, 64) == 0.0f);
    /* A soloed group that is removed stops soloing. */
    rig_group(&r, 2, false);
    rig_rewind(&r);
    BM_REQUIRE(rig_settle(&r) != UINT32_MAX);
    BM_CHECK_NEAR((double)run_last(&r, 64) * 10000.0, 1 + 10 + 100 + 0.1, 1e-3);
    rig_close(&r);
}

/* Moves and membership changes at random: never a NaN, an infinity or a
 * denormal, and at the end the mix is what a fresh mixer given the same
 * values makes, bit for bit (nothing is kept from the way there). */
static void regroup_setup(rig *r)
{
    for (uint16_t t = 0; t < 8; t++) {
        rig_signal(r, t, 0, BM_DUMMY_SIG_SINE, 0.2f, t);
        rig_track(r, t, 1);
    }
    for (uint16_t k = 0; k < 4; k++) rig_group(r, k, true);
    rig_bus(r, 4, true);
    for (uint16_t t = 0; t < 8; t++) T_SEND(r, t, 4, -12.0f);
}

BM_TEST(random_regrouping_stays_clean)
{
    rig r, ref;
    BM_REQUIRE(rig_open(&r, RATE, 128, 96000));
    BM_REQUIRE(rig_open(&ref, RATE, 128, 96000));
    regroup_setup(&r);
    uint32_t seed = 12345;
    int group_of[8];
    float pan[8], gain[5] = { 0, 0, 0, 0, 0 };
    for (int t = 0; t < 8; t++) {
        group_of[t] = -1;
        pan[t] = 0.0f;
    }
    for (uint32_t step = 0; step < 400; step++) {
        const uint16_t t = (uint16_t)(rig_rand(&seed) % 8);
        const uint32_t what = rig_rand(&seed) % 4;
        if (what < 2) {
            const uint32_t g = rig_rand(&seed) % 5;
            group_of[t] = g == 4 ? -1 : (int)g;
            rig_output(&r, t, g == 4 ? BM_NO_GROUP : g);
        } else if (what == 2) {
            const uint16_t k = (uint16_t)(rig_rand(&seed) % 5);
            gain[k] = rig_randf(&seed, -20.0f, 6.0f);
            B_SET(&r, k, BM_PARAM_GAIN, gain[k]);
        } else {
            pan[t] = rig_randf(&seed, -1.0f, 1.0f);
            T_SET(&r, t, BM_PARAM_PAN, pan[t]);
        }
        rig_run(&r, 128 * (1 + rig_rand(&seed) % 3));
        if (r.pos + 2048 > r.cap) {
            BM_CHECK_EQ_U(rig_bad_samples(r.out[0], r.pos), 0);
            BM_CHECK_EQ_U(rig_bad_samples(r.out[1], r.pos), 0);
            rig_rewind(&r);
        }
    }
    BM_REQUIRE(rig_settle(&r) != UINT32_MAX);

    regroup_setup(&ref);
    for (uint16_t t = 0; t < 8; t++) {
        T_SET(&ref, t, BM_PARAM_PAN, pan[t]);
        rig_output(&ref, t, group_of[t] < 0 ? BM_NO_GROUP : (uint32_t)group_of[t]);
    }
    for (uint16_t k = 0; k < 5; k++) B_SET(&ref, k, BM_PARAM_GAIN, gain[k]);
    BM_REQUIRE(rig_settle(&ref) != UINT32_MAX);

    rig_rewind(&r);
    rig_rewind(&ref);
    rig_run(&r, 8192);
    rig_run(&ref, 8192);
    BM_CHECK(memcmp(r.out[0], ref.out[0], 8192 * sizeof(float)) == 0);
    BM_CHECK(memcmp(r.out[1], ref.out[1], 8192 * sizeof(float)) == 0);
    BM_CHECK(rig_bad_samples(r.out[0], 8192) == 0 && absmax_nonzero(r.out[0], 8192));
    rig_close(&r);
    rig_close(&ref);
}

BM_TEST_MAIN("mixer_groups",
             BM_CASE(a_group_takes_the_main_output_instead_of_the_master),
             BM_CASE(sends_stay_and_nothing_sends_to_a_group),
             BM_CASE(a_groups_inserts_process_the_sum_of_its_members),
             BM_CASE(moving_a_track_crosses_over_without_a_click),
             BM_CASE(a_group_that_goes_sends_its_members_to_the_master),
             BM_CASE(a_slot_changes_its_role_in_place),
             BM_CASE(every_mute_and_solo_combination_with_groups),
             BM_CASE(group_solo_and_mute_at_the_desk),
             BM_CASE(random_regrouping_stays_clean))
