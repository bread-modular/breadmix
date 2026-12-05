/*
 * Unit tests for the mixer (bm_mixer.h): gains, pan law, sends, buses,
 * mute and solo, ramps, frame-stamped changes, meters, inserts, garbage in.
 *
 * Most tests feed constants: with an input of 1.0 the output IS the gain
 * the signal went through, sample by sample, so a ramp can be read off the
 * output directly.  Where a whole mix has to be checked, `scene_ref` below
 * is a second, independent implementation of the rules of
 * docs/ARCHITECTURE.md section 5 in plain double arithmetic.
 */
#include "bm_test.h"

#include "test_mixer_rig.h"

#include "breadmix/bm_insert.h"

#define RATE 48000u
#define PI   3.14159265358979323846

static float absmax(const float *b, uint32_t n)
{
    float m = 0.0f;
    for (uint32_t i = 0; i < n; i++)
        if (fabsf(b[i]) > m) m = fabsf(b[i]);
    return m;
}

static double rms_of(const float *b, uint32_t n)
{
    double s = 0.0;
    for (uint32_t i = 0; i < n; i++) s += (double)b[i] * (double)b[i];
    return sqrt(s / (double)n);
}

/* The largest step between neighbours in b[from .. to]. */
static double max_step(const float *b, uint32_t from, uint32_t to)
{
    double m = 0.0;
    for (uint32_t i = from + 1; i <= to; i++) {
        const double d = fabs((double)b[i] - (double)b[i - 1]);
        if (d > m) m = d;
    }
    return m;
}

static bool all_equal(const float *b, uint32_t n, float v)
{
    for (uint32_t i = 0; i < n; i++)
        if (b[i] != v) return false;
    return true;
}

/* ------------------------------------------------------------------------
 * The reference mix
 * --------------------------------------------------------------------- */

typedef struct sc_track {
    int    ch;                       /* 0 = unused */
    double gain_db, pan;
    bool   mute, solo, to_master;
    double send_db[BM_MAX_BUSES];
    bool   send_pre[BM_MAX_BUSES];
} sc_track;

typedef struct sc_bus {
    bool   on, mute, solo;
    double gain_db, pan;
} sc_bus;

typedef struct scene {
    sc_track t[BM_MAX_TRACKS];
    sc_bus   b[BM_MAX_BUSES];
    double   master_db;
    bool     master_mute;
} scene;

static void scene_init(scene *s)
{
    memset(s, 0, sizeof *s);
    for (int i = 0; i < BM_MAX_TRACKS; i++) {
        s->t[i].to_master = true;
        for (int k = 0; k < BM_MAX_BUSES; k++) s->t[i].send_db[k] = -60.0;
    }
}

static double ref_gain(double db)
{
    return db <= -60.0 ? 0.0 : pow(10.0, db / 20.0);
}

static void ref_pan(int ch, double pan, double *l, double *r)
{
    if (ch == 1) {
        *l = cos((pan + 1.0) * PI / 4.0);
        *r = sin((pan + 1.0) * PI / 4.0);
        if (pan >= 1.0) *l = 0.0;
        if (pan <= -1.0) *r = 0.0;
    } else {
        *l = pan > 0.0 ? 1.0 - pan : 1.0;
        *r = pan < 0.0 ? 1.0 + pan : 1.0;
    }
}

/* One frame of the mix: x[t][c] in, out[2]; `mag` gets the sum of the
 * magnitudes of everything that was added (the scale for a tolerance). */
static void scene_ref(const scene *s, double x[BM_MAX_TRACKS][2], double out[2], double *mag)
{
    bool any_ts = false, any_bs = false;
    for (int i = 0; i < BM_MAX_TRACKS; i++) any_ts |= s->t[i].ch && s->t[i].solo;
    for (int k = 0; k < BM_MAX_BUSES; k++) any_bs |= s->b[k].on && s->b[k].solo;
    const bool any = any_ts || any_bs;

    double mst[2] = { 0, 0 }, bus[BM_MAX_BUSES][2], m = 0.0;
    memset(bus, 0, sizeof bus);

    for (int i = 0; i < BM_MAX_TRACKS; i++) {
        const sc_track *t = &s->t[i];
        if (!t->ch) continue;
        const double in[2] = { x[i][0], t->ch == 2 ? x[i][1] : x[i][0] };
        const double f = ref_gain(t->gain_db);
        double p[2];
        ref_pan(t->ch, t->pan, &p[0], &p[1]);
        const bool open = !t->mute || t->solo;
        const bool direct = open && (!any || t->solo);
        for (int c = 0; c < 2; c++) {
            const double y = direct ? in[c] * f * p[c] : 0.0;
            if (t->to_master) {
                mst[c] += y;
                m += fabs(y);
            }
            for (int k = 0; k < BM_MAX_BUSES; k++) {
                if (!s->b[k].on) continue;
                const bool pass = open && (!any || t->solo || s->b[k].solo);
                const double sg = pass ? ref_gain(t->send_db[k]) : 0.0;
                const double v = t->send_pre[k]
                    ? in[c] * sg * (t->ch == 1 ? sqrt(0.5) : 1.0)
                    : in[c] * f * p[c] * sg;
                bus[k][c] += v;
            }
        }
    }
    for (int k = 0; k < BM_MAX_BUSES; k++) {
        const sc_bus *b = &s->b[k];
        if (!b->on) continue;
        const bool open = (!b->mute || b->solo) && (!any || b->solo || any_ts);
        double p[2];
        ref_pan(2, b->pan, &p[0], &p[1]);
        for (int c = 0; c < 2; c++) {
            const double y = open ? bus[k][c] * ref_gain(b->gain_db) * p[c] : 0.0;
            mst[c] += y;
            m += fabs(y);
        }
    }
    const double gm = s->master_mute ? 0.0 : ref_gain(s->master_db);
    out[0] = mst[0] * gm;
    out[1] = mst[1] * gm;
    if (mag) *mag = m * gm;
}

/* Sends the whole scene to the mixer, the way bm_app does at start. */
static void scene_push(rig *r, const scene *s)
{
    for (uint16_t k = 0; k < BM_MAX_BUSES; k++) {
        const sc_bus *b = &s->b[k];
        rig_bus(r, k, b->on);
        if (!b->on) continue;
        B_SET(r, k, BM_PARAM_GAIN, (float)b->gain_db);
        B_SET(r, k, BM_PARAM_PAN, (float)b->pan);
        B_SET(r, k, BM_PARAM_MUTE, b->mute);
        B_SET(r, k, BM_PARAM_SOLO, b->solo);
    }
    for (uint16_t i = 0; i < BM_MAX_TRACKS; i++) {
        const sc_track *t = &s->t[i];
        rig_track(r, i, (uint32_t)t->ch);
        if (!t->ch) continue;
        T_SET(r, i, BM_PARAM_GAIN, (float)t->gain_db);
        T_SET(r, i, BM_PARAM_PAN, (float)t->pan);
        T_SET(r, i, BM_PARAM_MUTE, t->mute);
        T_SET(r, i, BM_PARAM_SOLO, t->solo);
        T_SET(r, i, BM_PARAM_TO_MASTER, t->to_master);
        for (uint8_t k = 0; k < BM_MAX_BUSES; k++) {
            T_SEND(r, i, k, (float)t->send_db[k]);
            T_SEND_PRE(r, i, k, t->send_pre[k]);
        }
    }
    M_SET(r, BM_PARAM_GAIN, (float)s->master_db);
    M_SET(r, BM_PARAM_MUTE, s->master_mute);
}

/* The reference for frame `i` of the rig's buffers. */
static void scene_ref_at(const scene *s, const rig *r, uint32_t i, double out[2], double *mag)
{
    static double x[BM_MAX_TRACKS][2];
    for (int t = 0; t < BM_MAX_TRACKS; t++)
        for (int c = 0; c < 2; c++) x[t][c] = r->src[t][c] ? (double)r->src[t][c][i] : 0.0;
    scene_ref(s, x, out, mag);
}

/* ------------------------------------------------------------------------
 * Gains
 * --------------------------------------------------------------------- */

BM_TEST(unity_gain_is_bit_exact)
{
    BM_CHECK(bm_db_to_gain(0.0f) == 1.0f);

    /* A stereo track straight to the master, everything at its default. */
    rig r;
    BM_REQUIRE(rig_open(&r, RATE, 256, 16384));
    rig_signal(&r, 3, 0, BM_DUMMY_SIG_NOISE, 0.9f, 0);
    rig_signal(&r, 3, 1, BM_DUMMY_SIG_COUNTER, 1.0f, 1);
    rig_track(&r, 3, 2);
    BM_REQUIRE(rig_settle(&r) != UINT32_MAX);
    uint32_t p = r.pos;
    rig_run(&r, 4096);
    BM_CHECK(memcmp(r.out[0] + p, r.src[3][0] + p, 4096 * sizeof(float)) == 0);
    BM_CHECK(memcmp(r.out[1] + p, r.src[3][1] + p, 4096 * sizeof(float)) == 0);

    /* The same through a bus instead: send and bus at 0 dB. */
    rig_bus(&r, 5, true);
    T_SEND(&r, 3, 5, 0.0f);
    T_SET(&r, 3, BM_PARAM_TO_MASTER, 0.0f);
    BM_REQUIRE(rig_settle(&r) != UINT32_MAX);
    p = r.pos;
    rig_run(&r, 4096);
    BM_CHECK(memcmp(r.out[0] + p, r.src[3][0] + p, 4096 * sizeof(float)) == 0);
    BM_CHECK(memcmp(r.out[1] + p, r.src[3][1] + p, 4096 * sizeof(float)) == 0);
    rig_close(&r);

    /* A mono track panned hard left: the left output is the input, the
     * right output is silence. */
    BM_REQUIRE(rig_open(&r, RATE, 64, 8192));
    rig_signal(&r, 0, 0, BM_DUMMY_SIG_SINE, 1.0f, 2);
    rig_track(&r, 0, 1);
    T_SET(&r, 0, BM_PARAM_PAN, -1.0f);
    BM_REQUIRE(rig_settle(&r) != UINT32_MAX);
    p = r.pos;
    rig_run(&r, 2048);
    BM_CHECK(memcmp(r.out[0] + p, r.src[0][0] + p, 2048 * sizeof(float)) == 0);
    BM_CHECK(all_equal(r.out[1] + p, 2048, 0.0f));
    rig_close(&r);
}

BM_TEST(gains_are_exact)
{
    static const float dbs[] = { -6.0f, -0.1f, 12.0f, 6.5f, -59.5f, -60.0f, -80.0f, 20.0f, 0.0f };
    rig r;
    BM_REQUIRE(rig_open(&r, RATE, 128, 4096));
    rig_signal(&r, 0, 0, BM_DUMMY_SIG_NOISE, 1.0f, 0);
    rig_signal(&r, 0, 1, BM_DUMMY_SIG_NOISE, 1.0f, 1);
    rig_track(&r, 0, 2);
    rig_bus(&r, 0, true);

    /* which fader: 0 the track's, 1 the bus's (the track reaches the
     * master through the bus only), 2 the master's */
    for (int which = 0; which < 3; which++) {
        T_SET(&r, 0, BM_PARAM_GAIN, 0.0f);
        B_SET(&r, 0, BM_PARAM_GAIN, 0.0f);
        M_SET(&r, BM_PARAM_GAIN, 0.0f);
        T_SET(&r, 0, BM_PARAM_TO_MASTER, which == 1 ? 0.0f : 1.0f);
        T_SEND(&r, 0, 0, which == 1 ? 0.0f : -60.0f);
        for (size_t d = 0; d < BM_ARRAY_LEN(dbs); d++) {
            if (which == 0) T_SET(&r, 0, BM_PARAM_GAIN, dbs[d]);
            if (which == 1) B_SET(&r, 0, BM_PARAM_GAIN, dbs[d]);
            if (which == 2) M_SET(&r, BM_PARAM_GAIN, dbs[d]);
            rig_rewind(&r);
            BM_REQUIRE(rig_settle(&r) != UINT32_MAX);
            const uint32_t p = r.pos;
            rig_run(&r, 256);

            const float db = bm_clampf(dbs[d], BM_GAIN_MIN_DB, BM_GAIN_MAX_DB);
            const float g = bm_db_to_gain(db);
            const double want = db <= -60.0f ? 0.0 : pow(10.0, (double)db / 20.0);
            BM_CHECK_NEAR(g, want, 1e-6 * want);
            if (db <= -60.0f) BM_CHECK(g == 0.0f);      /* the bottom of the fader is off */
            uint32_t wrong = 0;
            for (uint32_t i = p; i < p + 256; i++) {
                if (r.out[0][i] != r.src[0][0][i] * g) wrong++;
                if (r.out[1][i] != r.src[0][1][i] * g) wrong++;
            }
            BM_CHECK_EQ_U(wrong, 0);
        }
    }
    rig_close(&r);
}

BM_TEST(pan_law_is_constant_power)
{
    static const float pans[] = { -1.0f, -0.75f, -0.5f, -0.25f, 0.0f, 0.1f, 0.5f, 0.9f, 1.0f };
    rig r;
    BM_REQUIRE(rig_open(&r, RATE, 64, 4096));
    rig_dc(&r, 0, 0, 1.0f);
    rig_track(&r, 0, 1);

    for (size_t i = 0; i < BM_ARRAY_LEN(pans); i++) {
        const double th = ((double)pans[i] + 1.0) * PI / 4.0;
        T_SET(&r, 0, BM_PARAM_PAN, pans[i]);
        rig_rewind(&r);
        BM_REQUIRE(rig_settle(&r) != UINT32_MAX);
        rig_run(&r, 64);
        const float l = r.out[0][r.pos - 1], rr = r.out[1][r.pos - 1];
        BM_CHECK_NEAR(l, cos(th), 1e-7);
        BM_CHECK_NEAR(rr, sin(th), 1e-7);
        BM_CHECK_NEAR((double)l * l + (double)rr * rr, 1.0, 2e-7);   /* the power */

        float fl, fr;
        bm_mixer_pan_gains(1, pans[i], &fl, &fr);
        BM_CHECK(fl == l && fr == rr);
    }
    /* The ends and the centre are exact. */
    T_SET(&r, 0, BM_PARAM_PAN, -1.0f);
    rig_rewind(&r);
    rig_settle(&r);
    rig_run(&r, 64);
    BM_CHECK(r.out[0][r.pos - 1] == 1.0f && r.out[1][r.pos - 1] == 0.0f);
    T_SET(&r, 0, BM_PARAM_PAN, 7.0f);                    /* limited to +1 */
    rig_rewind(&r);
    rig_settle(&r);
    rig_run(&r, 64);
    BM_CHECK(r.out[0][r.pos - 1] == 0.0f && r.out[1][r.pos - 1] == 1.0f);
    T_SET(&r, 0, BM_PARAM_PAN, 0.0f);
    rig_rewind(&r);
    rig_settle(&r);
    rig_run(&r, 64);
    BM_CHECK(r.out[0][r.pos - 1] == r.out[1][r.pos - 1]);
    BM_CHECK_NEAR(20.0 * log10((double)r.out[0][r.pos - 1]), -3.0103, 1e-4);

    /* Fader and pan multiply. */
    T_SET(&r, 0, BM_PARAM_GAIN, -6.0f);
    T_SET(&r, 0, BM_PARAM_PAN, 0.3f);
    rig_rewind(&r);
    rig_settle(&r);
    rig_run(&r, 64);
    const double g = pow(10.0, -6.0 / 20.0);
    BM_CHECK_NEAR(r.out[0][r.pos - 1], g * cos(1.3 * PI / 4.0), 1e-7);
    BM_CHECK_NEAR(r.out[1][r.pos - 1], g * sin(1.3 * PI / 4.0), 1e-7);
    rig_close(&r);
}

BM_TEST(balance_of_stereo_tracks_and_buses)
{
    static const struct { float pan, l, r; } want[] = {
        { -1.0f, 1.0f, 0.0f }, { -0.5f, 1.0f, 0.5f }, { 0.0f, 1.0f, 1.0f },
        { 0.25f, 0.75f, 1.0f }, { 1.0f, 0.0f, 1.0f },
    };
    rig r;
    BM_REQUIRE(rig_open(&r, RATE, 64, 4096));
    rig_dc(&r, 0, 0, 1.0f);
    rig_dc(&r, 0, 1, 1.0f);
    rig_track(&r, 0, 2);
    rig_bus(&r, 2, true);

    for (int on_bus = 0; on_bus < 2; on_bus++) {
        T_SET(&r, 0, BM_PARAM_PAN, 0.0f);
        T_SET(&r, 0, BM_PARAM_TO_MASTER, on_bus ? 0.0f : 1.0f);
        T_SEND(&r, 0, 2, on_bus ? 0.0f : -60.0f);
        for (size_t i = 0; i < BM_ARRAY_LEN(want); i++) {
            if (on_bus) B_SET(&r, 2, BM_PARAM_PAN, want[i].pan);
            else T_SET(&r, 0, BM_PARAM_PAN, want[i].pan);
            rig_rewind(&r);
            BM_REQUIRE(rig_settle(&r) != UINT32_MAX);
            rig_run(&r, 64);
            BM_CHECK(r.out[0][r.pos - 1] == want[i].l);
            BM_CHECK(r.out[1][r.pos - 1] == want[i].r);
        }
    }
    rig_close(&r);
}

/* ------------------------------------------------------------------------
 * Sends and buses
 * --------------------------------------------------------------------- */

BM_TEST(sends_pre_and_post_fader)
{
    rig r;
    BM_REQUIRE(rig_open(&r, RATE, 64, 4096));
    rig_dc(&r, 0, 0, 1.0f);
    rig_track(&r, 0, 1);
    rig_bus(&r, 0, true);
    rig_bus(&r, 1, true);
    T_SET(&r, 0, BM_PARAM_TO_MASTER, 0.0f);
#define SETTLED_OUT(l, rr)                                  \
    do {                                                    \
        rig_rewind(&r);                                     \
        BM_REQUIRE(rig_settle(&r) != UINT32_MAX);           \
        rig_run(&r, 64);                                    \
        (l) = r.out[0][r.pos - 1];                          \
        (rr) = r.out[1][r.pos - 1];                         \
    } while (0)
    float l, rr;

    /* Sends are off until set: nothing reaches the master. */
    SETTLED_OUT(l, rr);
    BM_CHECK(l == 0.0f && rr == 0.0f);

    /* Post-fader: after the fader and the pan. */
    const double s6 = pow(10.0, -6.0 / 20.0), f10 = pow(10.0, -10.0 / 20.0);
    const double cl = cos(1.3 * PI / 4.0), cr = sin(1.3 * PI / 4.0);
    T_SEND(&r, 0, 0, -6.0f);
    T_SET(&r, 0, BM_PARAM_GAIN, -10.0f);
    T_SET(&r, 0, BM_PARAM_PAN, 0.3f);
    SETTLED_OUT(l, rr);
    BM_CHECK_NEAR(l, s6 * f10 * cl, 1e-7);
    BM_CHECK_NEAR(rr, s6 * f10 * cr, 1e-7);
    T_SET(&r, 0, BM_PARAM_GAIN, -30.0f);                 /* it follows the fader */
    SETTLED_OUT(l, rr);
    BM_CHECK_NEAR(l, s6 * pow(10.0, -30.0 / 20.0) * cl, 1e-8);
    T_SET(&r, 0, BM_PARAM_GAIN, -60.0f);                 /* fader off: send silent */
    SETTLED_OUT(l, rr);
    BM_CHECK(l == 0.0f && rr == 0.0f);

    /* Pre-fader: before the fader, at centre pan, whatever fader and pan
     * say. */
    T_SEND_PRE(&r, 0, 0, 1.0f);
    SETTLED_OUT(l, rr);
    BM_CHECK_NEAR(l, s6 * sqrt(0.5), 1e-7);
    BM_CHECK(l == rr);
    T_SET(&r, 0, BM_PARAM_GAIN, 6.0f);
    T_SET(&r, 0, BM_PARAM_PAN, -1.0f);
    float l2, r2;
    SETTLED_OUT(l2, r2);
    BM_CHECK(l2 == l && r2 == rr);
    /* ... but after the mute. */
    T_SET(&r, 0, BM_PARAM_MUTE, 1.0f);
    SETTLED_OUT(l, rr);
    BM_CHECK(l == 0.0f && rr == 0.0f);
    T_SET(&r, 0, BM_PARAM_MUTE, 0.0f);

    /* The range of a send: +12 dB at the top, off at the bottom. */
    T_SEND(&r, 0, 0, 12.0f);
    SETTLED_OUT(l, rr);
    BM_CHECK_NEAR(l, pow(10.0, 12.0 / 20.0) * sqrt(0.5), 1e-6);
    T_SEND(&r, 0, 0, -60.0f);
    SETTLED_OUT(l, rr);
    BM_CHECK(l == 0.0f && rr == 0.0f);

    /* Two sends, two buses: each has its own level and mode, and the bus
     * fader comes after. */
    T_SET(&r, 0, BM_PARAM_GAIN, -10.0f);
    T_SET(&r, 0, BM_PARAM_PAN, -1.0f);                   /* post-fader: left only */
    T_SEND(&r, 0, 0, -6.0f);                             /* pre */
    T_SEND(&r, 0, 1, -12.0f);                            /* post */
    B_SET(&r, 1, BM_PARAM_GAIN, 6.0f);
    SETTLED_OUT(l, rr);
    const double s12 = pow(10.0, -12.0 / 20.0), b6 = pow(10.0, 6.0 / 20.0);
    BM_CHECK_NEAR(l, s6 * sqrt(0.5) + f10 * s12 * b6, 1e-7);
    BM_CHECK_NEAR(rr, s6 * sqrt(0.5), 1e-7);

    /* A stereo track's pre-fader send is its two channels as they are. */
    rig_dc(&r, 1, 0, 0.5f);
    rig_dc(&r, 1, 1, 0.25f);
    rig_track(&r, 1, 2);
    T_SET(&r, 1, BM_PARAM_TO_MASTER, 0.0f);
    T_SET(&r, 1, BM_PARAM_GAIN, -40.0f);
    T_SET(&r, 1, BM_PARAM_PAN, 1.0f);
    T_SEND(&r, 1, 0, 0.0f);
    T_SEND_PRE(&r, 1, 0, 1.0f);
    T_SET(&r, 0, BM_PARAM_MUTE, 1.0f);
    SETTLED_OUT(l, rr);
    BM_CHECK(l == 0.5f && rr == 0.25f);
#undef SETTLED_OUT
    rig_close(&r);
}

BM_TEST(buses_sum_their_sends)
{
    rig r;
    BM_REQUIRE(rig_open(&r, RATE, 256, 8192));
    scene s;
    scene_init(&s);
    for (int k = 0; k < 3; k++) s.b[k].on = true;
    s.b[0].gain_db = -3.0;
    s.b[1].gain_db = 4.0;
    s.b[1].pan = -0.4;
    s.b[2].gain_db = -9.0;
    s.b[2].pan = 0.7;
    s.master_db = -2.0;
    for (int i = 0; i < 5; i++) {
        sc_track *t = &s.t[i * 3];
        t->ch = 1 + (i & 1);
        t->gain_db = -12.0 + 4.0 * i;
        t->pan = -0.8 + 0.4 * i;
        t->to_master = i != 2;
        t->send_db[0] = -6.0 - i;
        t->send_db[1] = i == 1 ? -60.0 : 2.0 - 3.0 * i;
        t->send_db[2] = -20.0 + 5.0 * i;
        t->send_pre[1] = i >= 3;
        t->send_pre[2] = (i & 1) != 0;
        rig_signal(&r, (uint32_t)i * 3, 0, BM_DUMMY_SIG_NOISE, 0.5f, (uint32_t)i * 2);
        if (t->ch == 2) rig_signal(&r, (uint32_t)i * 3, 1, BM_DUMMY_SIG_SINE, 0.5f, (uint32_t)i * 2 + 1);
    }
    scene_push(&r, &s);
    BM_REQUIRE(rig_settle(&r) != UINT32_MAX);
    const uint32_t p = r.pos;
    rig_run(&r, 1024);
    uint32_t wrong = 0;
    for (uint32_t i = p; i < p + 1024; i++) {
        double want[2], mag;
        scene_ref_at(&s, &r, i, want, &mag);
        for (int c = 0; c < 2; c++)
            if (fabs((double)r.out[c][i] - want[c]) > 1e-6 * (mag + 1e-3)) wrong++;
    }
    BM_CHECK_EQ_U(wrong, 0);
    rig_close(&r);
}

BM_TEST(full_house_64_tracks_8_buses)
{
    rig r;
    BM_REQUIRE(rig_open(&r, RATE, 256, 4096));
    for (int pass = 0; pass < 3; pass++) {
        uint32_t seed = 0xB5EAD000u + (uint32_t)pass;
        scene s;
        scene_init(&s);
        for (int k = 0; k < BM_MAX_BUSES; k++) {
            s.b[k].on = true;
            s.b[k].gain_db = rig_randf(&seed, -20.0f, 6.0f);
            s.b[k].pan = rig_randf(&seed, -1.0f, 1.0f);
            s.b[k].mute = rig_rand(&seed) % 8 == 0;
            s.b[k].solo = pass == 2 && rig_rand(&seed) % 4 == 0;
        }
        for (int i = 0; i < BM_MAX_TRACKS; i++) {
            sc_track *t = &s.t[i];
            t->ch = 1 + (int)(rig_rand(&seed) & 1u);
            t->gain_db = rig_randf(&seed, -40.0f, 6.0f);
            t->pan = rig_randf(&seed, -1.0f, 1.0f);
            t->mute = rig_rand(&seed) % 6 == 0;
            t->solo = pass >= 1 && rig_rand(&seed) % 10 == 0;
            t->to_master = rig_rand(&seed) % 5 != 0;
            for (int k = 0; k < BM_MAX_BUSES; k++) {
                t->send_db[k] = rig_rand(&seed) % 3 ? rig_randf(&seed, -40.0f, 6.0f) : -60.0;
                t->send_pre[k] = (rig_rand(&seed) & 1u) != 0;
            }
            if (pass == 0) {
                rig_signal(&r, (uint32_t)i, 0, BM_DUMMY_SIG_NOISE, 0.25f, (uint32_t)i * 2);
                rig_signal(&r, (uint32_t)i, 1, BM_DUMMY_SIG_NOISE, 0.25f, (uint32_t)i * 2 + 1);
            }
        }
        s.master_db = -6.0;
        scene_push(&r, &s);
        rig_rewind(&r);
        BM_REQUIRE(rig_settle(&r) != UINT32_MAX);
        const uint32_t p = r.pos;
        rig_run(&r, 512);
        uint32_t wrong = 0;
        double loudest = 0.0;
        for (uint32_t i = p; i < p + 512; i++) {
            double want[2], mag;
            scene_ref_at(&s, &r, i, want, &mag);
            for (int c = 0; c < 2; c++) {
                if (fabs((double)r.out[c][i] - want[c]) > 2e-6 * (mag + 1e-3)) wrong++;
                if (fabs(want[c]) > loudest) loudest = fabs(want[c]);
            }
        }
        BM_CHECK_EQ_U(wrong, 0);
        BM_CHECK(loudest > 0.01);                        /* it did test something */
    }
    rig_close(&r);
}

/* ------------------------------------------------------------------------
 * Mute and solo
 * --------------------------------------------------------------------- */

/* Three tracks, two buses, constants in.  Track 0: mono, to the master and
 * post-fader to bus 0.  Track 1: stereo, to the master and pre-fader to
 * bus 1.  Track 2: mono, to both buses only. */
static void solo_scene(scene *s, rig *r)
{
    scene_init(s);
    s->b[0].on = s->b[1].on = true;
    s->b[0].gain_db = -3.0;
    s->b[1].gain_db = 2.0;
    s->b[1].pan = 0.5;
    s->t[0].ch = 1;
    s->t[0].gain_db = -4.0;
    s->t[0].pan = -0.6;
    s->t[0].send_db[0] = -6.0;
    s->t[1].ch = 2;
    s->t[1].gain_db = 3.0;
    s->t[1].pan = 0.2;
    s->t[1].send_db[1] = -2.0;
    s->t[1].send_pre[1] = true;
    s->t[2].ch = 1;
    s->t[2].to_master = false;
    s->t[2].send_db[0] = 0.0;
    s->t[2].send_db[1] = -9.0;
    s->master_db = -1.0;
    rig_dc(r, 0, 0, 0.11f);
    rig_dc(r, 1, 0, 0.23f);
    rig_dc(r, 1, 1, -0.31f);
    rig_dc(r, 2, 0, 0.47f);
}

BM_TEST(every_mute_and_solo_combination)
{
    rig r;
    BM_REQUIRE(rig_open(&r, RATE, 48, 2048));
    scene s;
    solo_scene(&s, &r);
    scene_push(&r, &s);
    BM_REQUIRE(rig_settle(&r) != UINT32_MAX);
    const uint32_t fast = bm_mixer_ramp_frames(r.m, BM_PARAM_MUTE);
    BM_CHECK_EQ_U(fast, 480);

    uint32_t wrong = 0, not_zero = 0, slow = 0, audible = 0;
    for (uint32_t bits = 0; bits < (1u << 11); bits++) {
        for (uint16_t i = 0; i < 3; i++) {
            s.t[i].mute = (bits >> i) & 1u;
            s.t[i].solo = (bits >> (3 + i)) & 1u;
            T_SET(&r, i, BM_PARAM_MUTE, s.t[i].mute);
            T_SET(&r, i, BM_PARAM_SOLO, s.t[i].solo);
        }
        for (uint16_t k = 0; k < 2; k++) {
            s.b[k].mute = (bits >> (6 + k)) & 1u;
            s.b[k].solo = (bits >> (8 + k)) & 1u;
            B_SET(&r, k, BM_PARAM_MUTE, s.b[k].mute);
            B_SET(&r, k, BM_PARAM_SOLO, s.b[k].solo);
        }
        s.master_mute = (bits >> 10) & 1u;
        M_SET(&r, BM_PARAM_MUTE, s.master_mute);

        /* Every switch is ramped, and done after 10 ms. */
        rig_rewind(&r);
        const uint32_t took = rig_settle(&r);
        if (took > fast) slow++;
        rig_run(&r, 48);

        double want[2];
        scene_ref_at(&s, &r, 0, want, NULL);
        for (int c = 0; c < 2; c++) {
            const float got = r.out[c][r.pos - 1];
            if (fabs((double)got - want[c]) > 1e-6) wrong++;
            if (want[c] == 0.0 && got != 0.0f) not_zero++;       /* silent is silent */
            if (want[c] != 0.0) audible++;
        }
    }
    BM_CHECK_EQ_U(wrong, 0);
    BM_CHECK_EQ_U(not_zero, 0);
    BM_CHECK_EQ_U(slow, 0);
    BM_CHECK(audible > 500);
    rig_close(&r);
}

/* The solo rules in plain numbers, as an engineer would check them at the
 * desk: one source per track, and what arrives at the master. */
BM_TEST(solo_rules)
{
    rig r;
    BM_REQUIRE(rig_open(&r, RATE, 64, 2048));
    /* Tracks A (slot 0) and B (slot 1), stereo so that nothing is scaled by
     * a pan law; A sends to the "reverb" bus 0 at 0 dB, B to bus 0 at 0 dB
     * and to the "delay" bus 1.  All faders at 0 dB.  A = 1, B = 10 at the
     * source, bus 0 passes its sum x 100, bus 1 x 1000: every path to the
     * master has its own decimal place. */
    for (uint16_t t = 0; t < 2; t++) {
        rig_dc(&r, t, 0, t ? 0.010f : 0.001f);
        rig_dc(&r, t, 1, t ? 0.010f : 0.001f);
        rig_track(&r, t, 2);
    }
    rig_bus(&r, 0, true);
    rig_bus(&r, 1, true);
    T_SEND(&r, 0, 0, 0.0f);
    T_SEND(&r, 1, 0, 0.0f);
    T_SEND(&r, 1, 1, 0.0f);
    /* bus gains of 100 and 1000 do not exist (+12 dB is the top), so scale
     * in the test instead: read the paths one at a time with the faders. */
    struct { bool ma, mb, sa, sb, s0, s1; double want; const char *what; } cases[] = {
        /* A direct 1, B direct 10, A>bus0 1, B>bus0 10, B>bus1 10 (x 0.001) */
        { 0, 0, 0, 0, 0, 0, 1 + 10 + 1 + 10 + 10, "nothing soloed: everything" },
        { 0, 0, 1, 0, 0, 0, 1 + 1, "solo A: A direct + A through its bus; B gone everywhere" },
        { 0, 0, 0, 1, 0, 0, 10 + 10 + 10, "solo B: B direct + B through both buses" },
        { 0, 0, 1, 1, 0, 0, 1 + 10 + 1 + 10 + 10, "solo A and B: everything again" },
        { 0, 0, 0, 0, 1, 0, 1 + 10, "solo bus 0: the bus with all that feeds it, no dry tracks" },
        { 0, 0, 0, 0, 0, 1, 10, "solo bus 1: only B feeds it" },
        { 0, 0, 0, 0, 1, 1, 1 + 10 + 10, "solo both buses" },
        { 0, 0, 1, 0, 1, 0, 1 + 1 + 10, "solo A and bus 0: A direct, bus 0 with A and B" },
        { 0, 0, 1, 0, 0, 1, 1 + 1 + 10, "solo A and bus 1: A direct, A in bus 0, B in bus 1" },
        { 1, 0, 1, 0, 0, 0, 1 + 1, "A soloed and muted: the solo wins, A heard, B silenced" },
        { 1, 1, 1, 0, 0, 0, 1 + 1, "A soloed and muted, B muted: only A" },
        { 1, 1, 1, 1, 0, 0, 1 + 10 + 1 + 10 + 10, "both muted and soloed: both heard" },
        { 0, 1, 0, 0, 1, 0, 1, "solo bus 0 with B muted: B does not feed it" },
        { 1, 0, 0, 0, 0, 0, 10 + 10 + 10, "mute A, no solo: A gone from master and bus" },
    };
    for (size_t i = 0; i < BM_ARRAY_LEN(cases); i++) {
        T_SET(&r, 0, BM_PARAM_MUTE, cases[i].ma);
        T_SET(&r, 1, BM_PARAM_MUTE, cases[i].mb);
        T_SET(&r, 0, BM_PARAM_SOLO, cases[i].sa);
        T_SET(&r, 1, BM_PARAM_SOLO, cases[i].sb);
        B_SET(&r, 0, BM_PARAM_SOLO, cases[i].s0);
        B_SET(&r, 1, BM_PARAM_SOLO, cases[i].s1);
        rig_rewind(&r);
        BM_REQUIRE(rig_settle(&r) != UINT32_MAX);
        rig_run(&r, 64);
        const double got = (double)r.out[0][r.pos - 1] * 1000.0;
        if (fabs(got - cases[i].want) > 1e-3) BM_FAIL_("%s: %.4f, expected %.0f", cases[i].what, got, cases[i].want);
        bm_test_checks_++;
        BM_CHECK(r.out[0][r.pos - 1] == r.out[1][r.pos - 1]);
    }

    /* A muted bus that is soloed is heard; when its solo is cleared it is
     * muted again.  The master has no solo, only a mute. */
    for (uint16_t t = 0; t < 2; t++) {
        T_SET(&r, t, BM_PARAM_MUTE, 0.0f);
        T_SET(&r, t, BM_PARAM_SOLO, 0.0f);
    }
    B_SET(&r, 1, BM_PARAM_SOLO, 0.0f);
    B_SET(&r, 0, BM_PARAM_SOLO, 1.0f);
    B_SET(&r, 0, BM_PARAM_MUTE, 1.0f);
    rig_rewind(&r);
    rig_settle(&r);
    rig_run(&r, 64);
    BM_CHECK_NEAR((double)r.out[0][r.pos - 1] * 1000.0, 11.0, 1e-3);
    B_SET(&r, 0, BM_PARAM_SOLO, 0.0f);
    rig_rewind(&r);
    rig_settle(&r);
    rig_run(&r, 64);
    BM_CHECK_NEAR((double)r.out[0][r.pos - 1] * 1000.0, 1.0 + 10.0 + 10.0, 1e-3);  /* A, B direct, B in bus 1 */
    B_SET(&r, 0, BM_PARAM_SOLO, 1.0f);
    M_SET(&r, BM_PARAM_SOLO, 1.0f);                      /* no such thing: ignored */
    B_SET(&r, 0, BM_PARAM_MUTE, 0.0f);
    rig_rewind(&r);
    rig_settle(&r);
    rig_run(&r, 64);
    BM_CHECK_NEAR((double)r.out[0][r.pos - 1] * 1000.0, 11.0, 1e-3);

    /* A soloed strip that is removed stops soloing. */
    B_SET(&r, 0, BM_PARAM_SOLO, 0.0f);
    T_SET(&r, 0, BM_PARAM_SOLO, 1.0f);
    rig_track(&r, 0, 0);
    rig_rewind(&r);
    rig_settle(&r);
    rig_run(&r, 64);
    BM_CHECK_NEAR((double)r.out[0][r.pos - 1] * 1000.0, 30.0, 1e-3);
    rig_close(&r);
}

/* ------------------------------------------------------------------------
 * Ramps
 * --------------------------------------------------------------------- */

/*
 * Checks that out[at .. at + len - 1] is the straight line from `from`
 * (the value of out[at - 1]) to `to`, landing on `to` exactly at its last
 * sample and staying there for `hold` more samples, with no step larger
 * than the line's own.
 */
static void check_ramp(const float *out, uint32_t at, uint32_t len, float from, float to,
                       uint32_t hold, const char *what)
{
    uint32_t off_line = 0, not_held = 0;
    const double step = ((double)to - (double)from) / (double)len;
    for (uint32_t n = 1; n <= len; n++)
        if (fabs((double)out[at + n - 1] - ((double)from + step * n)) > 4e-7 * (1.0 + fabs(from) + fabs(to)))
            off_line++;
    for (uint32_t i = at + len - 1; i < at + len + hold; i++)
        if (out[i] != to) not_held++;
    const double biggest = max_step(out, at - 1, at + len + hold - 1);
    bm_test_checks_ += 4;
    if (out[at - 1] != from) BM_FAIL_("%s: starts at %.9g, expected %.9g", what, (double)out[at - 1], (double)from);
    if (off_line) BM_FAIL_("%s: %u samples off the line", what, off_line);
    if (not_held) BM_FAIL_("%s: %u samples not on the target %.9g", what, not_held, (double)to);
    if (biggest > fabs(step) * 1.001 + 1e-7)
        BM_FAIL_("%s: a step of %.9g, the ramp's own is %.9g", what, biggest, fabs(step));
}

BM_TEST(ramps_are_linear_and_land_on_target)
{
    rig r;
    BM_REQUIRE(rig_open(&r, RATE, 64, 32768));
    const uint32_t slow = 960, fast = 480, hold = 200;
    /* Track 0: mono, 1.0 in; track 1: another one to solo against. */
    rig_dc(&r, 0, 0, 1.0f);
    rig_dc(&r, 1, 0, 0.0f);
    rig_track(&r, 0, 1);
    rig_track(&r, 1, 1);
    rig_bus(&r, 0, true);
    T_SET(&r, 0, BM_PARAM_PAN, -1.0f);
    BM_CHECK_EQ_U(bm_mixer_ramp_frames(r.m, BM_PARAM_GAIN), slow);
    BM_CHECK_EQ_U(bm_mixer_ramp_frames(r.m, BM_PARAM_PAN), slow);
    BM_CHECK_EQ_U(bm_mixer_ramp_frames(r.m, BM_PARAM_SEND), slow);
    BM_CHECK_EQ_U(bm_mixer_ramp_frames(r.m, BM_PARAM_MUTE), fast);
    BM_CHECK_EQ_U(bm_mixer_ramp_frames(r.m, BM_PARAM_SOLO), fast);
    BM_REQUIRE(rig_settle(&r) != UINT32_MAX);
    rig_run(&r, 64);

    const float g20 = bm_db_to_gain(-20.0f), g12 = bm_db_to_gain(12.0f);
    uint32_t at;
#define STEP(len_, what_, from_, to_, ch_)                                       \
    do {                                                                         \
        at = r.pos;                                                              \
        rig_run(&r, (len_) + hold + 64);                                         \
        check_ramp(r.out[ch_], at, len_, from_, to_, hold, what_);               \
        BM_CHECK(bm_mixer_rt_settled(r.m));                                      \
    } while (0)

    /* the fader */
    T_SET(&r, 0, BM_PARAM_GAIN, -20.0f);
    STEP(slow, "fader 0 -> -20 dB", 1.0f, g20, 0);
    T_SET(&r, 0, BM_PARAM_GAIN, -60.0f);
    STEP(slow, "fader -> off", g20, 0.0f, 0);
    T_SET(&r, 0, BM_PARAM_GAIN, 12.0f);
    STEP(slow, "fader off -> +12 dB, the largest move there is", 0.0f, g12, 0);
    T_SET(&r, 0, BM_PARAM_GAIN, 0.0f);
    STEP(slow, "fader +12 -> 0 dB", g12, 1.0f, 0);

    /* mute and solo: 10 ms */
    T_SET(&r, 0, BM_PARAM_MUTE, 1.0f);
    STEP(fast, "mute", 1.0f, 0.0f, 0);
    T_SET(&r, 0, BM_PARAM_MUTE, 0.0f);
    STEP(fast, "unmute", 0.0f, 1.0f, 0);
    T_SET(&r, 1, BM_PARAM_SOLO, 1.0f);
    STEP(fast, "another track soloed", 1.0f, 0.0f, 0);
    T_SET(&r, 1, BM_PARAM_SOLO, 0.0f);
    STEP(fast, "solo released", 0.0f, 1.0f, 0);
    B_SET(&r, 0, BM_PARAM_SOLO, 1.0f);
    STEP(fast, "a bus soloed", 1.0f, 0.0f, 0);
    B_SET(&r, 0, BM_PARAM_SOLO, 0.0f);
    STEP(fast, "bus solo released", 0.0f, 1.0f, 0);
    M_SET(&r, BM_PARAM_MUTE, 1.0f);
    STEP(fast, "master mute", 1.0f, 0.0f, 0);
    M_SET(&r, BM_PARAM_MUTE, 0.0f);
    STEP(fast, "master unmute", 0.0f, 1.0f, 0);

    /* pan: both sides move */
    T_SET(&r, 0, BM_PARAM_PAN, 1.0f);
    at = r.pos;
    rig_run(&r, slow + hold + 64);
    check_ramp(r.out[0], at, slow, 1.0f, 0.0f, hold, "pan left -> right, left side");
    check_ramp(r.out[1], at, slow, 0.0f, 1.0f, hold, "pan left -> right, right side");
    T_SET(&r, 0, BM_PARAM_PAN, -1.0f);
    STEP(slow, "pan back", 0.0f, 1.0f, 0);

    /* the master fader, the switch to the master */
    M_SET(&r, BM_PARAM_GAIN, -20.0f);
    STEP(slow, "master fader", 1.0f, g20, 0);
    M_SET(&r, BM_PARAM_GAIN, 0.0f);
    STEP(slow, "master fader back", g20, 1.0f, 0);
    T_SET(&r, 0, BM_PARAM_TO_MASTER, 0.0f);
    STEP(slow, "to_master off", 1.0f, 0.0f, 0);

    /* The track now reaches the master through bus 0 only. */
    T_SEND(&r, 0, 0, 0.0f);
    STEP(slow, "send off -> 0 dB", 0.0f, 1.0f, 0);
    T_SEND(&r, 0, 0, -20.0f);
    STEP(slow, "send level", 1.0f, g20, 0);
    T_SEND_PRE(&r, 0, 0, 1.0f);
    STEP(slow, "send post -> pre (pan law: -3 dB)", g20, g20 * 0.70710678118654752440f, 0);
    T_SEND_PRE(&r, 0, 0, 0.0f);
    T_SEND(&r, 0, 0, 0.0f);
    STEP(slow, "send pre -> post and level together", g20 * 0.70710678118654752440f, 1.0f, 0);
    B_SET(&r, 0, BM_PARAM_GAIN, -20.0f);
    STEP(slow, "bus fader", 1.0f, g20, 0);
    B_SET(&r, 0, BM_PARAM_GAIN, 0.0f);
    STEP(slow, "bus fader back", g20, 1.0f, 0);
    B_SET(&r, 0, BM_PARAM_PAN, 1.0f);
    STEP(slow, "bus balance", 1.0f, 0.0f, 0);
    B_SET(&r, 0, BM_PARAM_PAN, 0.0f);
    STEP(slow, "bus balance back", 0.0f, 1.0f, 0);
    B_SET(&r, 0, BM_PARAM_MUTE, 1.0f);
    STEP(fast, "bus mute", 1.0f, 0.0f, 0);
    B_SET(&r, 0, BM_PARAM_MUTE, 0.0f);
    STEP(fast, "bus unmute", 0.0f, 1.0f, 0);
    T_SET(&r, 1, BM_PARAM_SOLO, 1.0f);
    STEP(fast, "another track soloed: the send closes", 1.0f, 0.0f, 0);
    T_SET(&r, 1, BM_PARAM_SOLO, 0.0f);
    STEP(fast, "and opens", 0.0f, 1.0f, 0);
#undef STEP
    rig_close(&r);
}

BM_TEST(a_ramp_restarts_from_where_it_is)
{
    rig r;
    BM_REQUIRE(rig_open(&r, RATE, 100, 16384));
    rig_dc(&r, 0, 0, 1.0f);
    rig_track(&r, 0, 1);
    T_SET(&r, 0, BM_PARAM_PAN, -1.0f);
    BM_REQUIRE(rig_settle(&r) != UINT32_MAX);
    rig_run(&r, 100);
    const float g20 = bm_db_to_gain(-20.0f), g6 = bm_db_to_gain(6.0f);

    /* A new target 300 samples into a ramp: it turns round where it is. */
    uint32_t a = r.pos;
    T_SET(&r, 0, BM_PARAM_GAIN, -20.0f);
    rig_run(&r, 300);
    const float mid = r.out[0][r.pos - 1];
    BM_CHECK_NEAR(mid, 1.0 + ((double)g20 - 1.0) * 300.0 / 960.0, 1e-6);
    uint32_t b = r.pos;
    T_SET(&r, 0, BM_PARAM_GAIN, 6.0f);
    rig_run(&r, 1300);
    check_ramp(r.out[0], b, 960, mid, g6, 200, "retargeted fader");
    BM_CHECK(max_step(r.out[0], a - 1, r.pos - 1) <= ((double)g6 - mid) / 960.0 * 1.001);

    /* The same target again does not restart anything. */
    a = r.pos;
    T_SET(&r, 0, BM_PARAM_GAIN, -20.0f);
    rig_run(&r, 500);
    T_SET(&r, 0, BM_PARAM_GAIN, -20.0f);
    T_SET(&r, 0, BM_PARAM_PAN, -1.0f);
    rig_run(&r, 700);
    check_ramp(r.out[0], a, 960, g6, g20, 200, "fader with its target repeated");

    /* A mute in the middle of a fader move takes over, with its own time;
     * the unmute goes to where the fader was heading. */
    a = r.pos;
    T_SET(&r, 0, BM_PARAM_GAIN, 0.0f);
    rig_run(&r, 100);
    const float at_mute = r.out[0][r.pos - 1];
    b = r.pos;
    T_SET(&r, 0, BM_PARAM_MUTE, 1.0f);
    rig_run(&r, 700);
    check_ramp(r.out[0], b, 480, at_mute, 0.0f, 200, "mute during a fader move");
    b = r.pos;
    T_SET(&r, 0, BM_PARAM_MUTE, 0.0f);
    rig_run(&r, 700);
    check_ramp(r.out[0], b, 480, 0.0f, 1.0f, 200, "unmute");

    /* A fader moved while muted makes no sound and is there at unmute. */
    T_SET(&r, 0, BM_PARAM_MUTE, 1.0f);
    rig_run(&r, 500);
    T_SET(&r, 0, BM_PARAM_GAIN, 6.0f);
    b = r.pos;
    rig_run(&r, 1000);
    BM_CHECK(all_equal(r.out[0] + b, 1000, 0.0f));
    b = r.pos;
    T_SET(&r, 0, BM_PARAM_MUTE, 0.0f);
    rig_run(&r, 700);
    check_ramp(r.out[0], b, 480, 0.0f, g6, 200, "unmute to the new level");
    rig_close(&r);
}

/* With a real signal: no step in the output is larger than what the signal
 * itself and the ramp can explain. */
BM_TEST(switches_do_not_click)
{
    rig r;
    BM_REQUIRE(rig_open(&r, RATE, 256, 48000));
    rig_signal(&r, 0, 0, BM_DUMMY_SIG_SINE, 0.8f, 3);      /* 275 Hz */
    rig_signal(&r, 1, 0, BM_DUMMY_SIG_SINE, 0.8f, 5);
    rig_track(&r, 0, 1);
    rig_track(&r, 1, 1);
    rig_bus(&r, 0, true);
    T_SEND(&r, 0, 0, -3.0f);
    BM_REQUIRE(rig_settle(&r) != UINT32_MAX);

    /* the steepest the two sines alone can be, with every gain at its top */
    const double sig = max_step(r.src[0][0], 0, 4000) + max_step(r.src[1][0], 0, 4000);
    uint32_t seed = 12345;
    const uint32_t start = r.pos;
    while (r.pos + 256 <= r.cap) {
        const uint16_t t = (uint16_t)(rig_rand(&seed) & 1u);
        switch (rig_rand(&seed) % 9) {
        case 0: T_SET(&r, t, BM_PARAM_MUTE, (float)(rig_rand(&seed) & 1u)); break;
        case 1: T_SET(&r, t, BM_PARAM_SOLO, (float)(rig_rand(&seed) & 1u)); break;
        case 2: T_SET(&r, t, BM_PARAM_GAIN, rig_randf(&seed, -60.0f, 0.0f)); break;
        case 3: T_SET(&r, t, BM_PARAM_PAN, rig_randf(&seed, -1.0f, 1.0f)); break;
        case 4: B_SET(&r, 0, BM_PARAM_MUTE, (float)(rig_rand(&seed) & 1u)); break;
        case 5: B_SET(&r, 0, BM_PARAM_SOLO, (float)(rig_rand(&seed) & 1u)); break;
        case 6: M_SET(&r, BM_PARAM_MUTE, (float)(rig_rand(&seed) & 1u)); break;
        case 7: T_SEND_PRE(&r, t, 0, (float)(rig_rand(&seed) & 1u)); break;
        default: T_SET(&r, t, BM_PARAM_TO_MASTER, (float)(rig_rand(&seed) & 1u)); break;
        }
        rig_run(&r, 256);
    }
    /* Signal slope (two tracks, direct and through the bus, gains <= 1)
     * plus the fastest ramp (10 ms from 0 to 1) on each of those paths at
     * the signal's peak. */
    const double allowed = 2.0 * sig + 4.0 * 0.8 / 480.0;
    BM_CHECK(max_step(r.out[0], start, r.pos - 1) <= allowed);
    BM_CHECK(max_step(r.out[1], start, r.pos - 1) <= allowed);
    BM_CHECK(absmax(r.out[0] + start, r.pos - start) > 0.3f);
    rig_close(&r);
}

/* ------------------------------------------------------------------------
 * Frame-stamped changes
 * --------------------------------------------------------------------- */

typedef struct stamped {
    bm_frames_t   frame;
    bm_strip_kind kind;
    uint16_t      slot;
    bm_param      param;
    uint8_t       index;
    float         value;
} stamped;

/*
 * Runs `total` frames with the changes in ev[] (in frame order).
 * engine_like: each change is handed over at the start of the block that
 * contains its frame, as the engine does; otherwise all of them before the
 * first block, to be kept by the mixer.
 */
static void run_stamped(rig *r, const stamped *ev, uint32_t n_ev, uint32_t total, bool engine_like)
{
    uint32_t next = 0;
    if (!engine_like)
        for (; next < n_ev; next++)
            rig_set_at(r, ev[next].frame, ev[next].kind, ev[next].slot, ev[next].param,
                       ev[next].index, ev[next].value);
    const uint32_t end = r->pos + total;
    while (r->pos < end) {
        uint32_t n = end - r->pos;
        if (n > r->block) n = r->block;
        for (; next < n_ev && ev[next].frame < (bm_frames_t)r->pos + n; next++)
            rig_set_at(r, ev[next].frame, ev[next].kind, ev[next].slot, ev[next].param,
                       ev[next].index, ev[next].value);
        rig_run(r, n);
    }
}

BM_TEST(a_stamped_change_starts_on_its_sample)
{
    static const uint32_t blocks[] = { 64, 100, 128, 256, 480, 512, 1024, 2048, 4096 };
    static const uint32_t rates[] = { 48000, 96000 };

    for (size_t ri = 0; ri < BM_ARRAY_LEN(rates); ri++) {
        const uint32_t rate = rates[ri];
        const uint32_t slow = rate / 50, fast = rate / 100;
        const uint32_t total = 16384;
        const float g6 = bm_db_to_gain(-6.0f), g20 = bm_db_to_gain(-20.0f);
        const stamped ev[] = {
            { 3001, BM_STRIP_TRACK, 0, BM_PARAM_GAIN, 0, -6.0f },
            { 3001 + slow + 777, BM_STRIP_TRACK, 0, BM_PARAM_MUTE, 0, 1.0f },
            { 3001 + slow + 777 + fast + 51, BM_STRIP_TRACK, 0, BM_PARAM_MUTE, 0, 0.0f },
            { 9999, BM_STRIP_TRACK, 0, BM_PARAM_GAIN, 0, -20.0f },
            /* two in one block of any size, and two on the same sample: the
             * later one counts */
            { 10000 + slow, BM_STRIP_MASTER, 0, BM_PARAM_GAIN, 0, -6.0f },
            { 10001 + 2 * slow, BM_STRIP_MASTER, 0, BM_PARAM_GAIN, 0, 3.0f },
            { 10001 + 2 * slow, BM_STRIP_MASTER, 0, BM_PARAM_GAIN, 0, 0.0f },
        };
        float *ref = NULL;

        for (size_t bi = 0; bi < BM_ARRAY_LEN(blocks); bi++)
            for (int engine_like = 0; engine_like < 2; engine_like++) {
                rig r;
                BM_REQUIRE(rig_open(&r, rate, blocks[bi], total + 8192));
                rig_dc(&r, 0, 0, 1.0f);
                rig_track(&r, 0, 1);
                T_SET(&r, 0, BM_PARAM_PAN, -1.0f);
                run_stamped(&r, ev, BM_ARRAY_LEN(ev), total, engine_like != 0);
                BM_CHECK(bm_mixer_rt_settled(r.m));
                BM_CHECK_EQ_U(bm_mixer_timed_overflows(r.m), 0);

                if (!ref) {
                    /* The first run is checked against the numbers ... */
                    const float *o = r.out[0];
                    uint32_t f = 3001;
                    BM_CHECK(o[f - 1] == 1.0f);                   /* the sample before: untouched */
                    BM_CHECK(o[f] != 1.0f);                       /* the stamped one: moving */
                    check_ramp(o, f, slow, 1.0f, g6, 700, "stamped fader");
                    f += slow + 777;
                    check_ramp(o, f, fast, g6, 0.0f, 51, "stamped mute");
                    f += fast + 51;
                    check_ramp(o, f, fast, 0.0f, g6, 100, "stamped unmute");
                    check_ramp(o, 9999, slow, g6, g20, 0, "stamped fader, second");
                    check_ramp(o, 10000 + slow, slow, g20, g20 * g6, 0, "stamped master fader");
                    check_ramp(o, 10001 + 2 * slow, slow, g20 * g6, g20, 200,
                               "two stamped on one sample: the later value");
                    ref = malloc(total * sizeof *ref);
                    BM_REQUIRE(ref != NULL);
                    memcpy(ref, o, total * sizeof *ref);
                } else {
                    /* ... every other block size and way of delivery must
                     * give the same samples, bit for bit. */
                    if (memcmp(ref, r.out[0], total * sizeof *ref) != 0)
                        BM_FAIL_("rate %u, block %u, %s: output differs from block 64", rate,
                                 blocks[bi], engine_like ? "engine-like" : "all at once");
                    bm_test_checks_++;
                }
                rig_close(&r);
            }
        free(ref);
    }
}

/* A whole mix with stamped changes of every kind: the output does not
 * depend on the block size, to the bit. */
BM_TEST(block_size_does_not_change_the_mix)
{
    static const uint32_t blocks[] = { 64, 96, 256, 1000, 2048 };
    enum { TOTAL = 48000, EVENTS = 600 };
    static stamped ev[EVENTS];
    uint32_t seed = 0xC0FFEE;
    bm_frames_t f = 2000;
    for (int i = 0; i < EVENTS; i++) {
        f += rig_rand(&seed) % 120;                       /* often several per block */
        stamped *e = &ev[i];
        e->frame = f;
        e->index = 0;
        const uint32_t what = rig_rand(&seed) % 12;
        if (what < 8) {
            e->kind = BM_STRIP_TRACK;
            e->slot = (uint16_t)(rig_rand(&seed) % 6);
            switch (what) {
            case 0: case 1: e->param = BM_PARAM_GAIN; e->value = rig_randf(&seed, -62.0f, 12.0f); break;
            case 2: e->param = BM_PARAM_PAN; e->value = rig_randf(&seed, -1.0f, 1.0f); break;
            case 3: e->param = BM_PARAM_MUTE; e->value = (float)(rig_rand(&seed) & 1u); break;
            case 4: e->param = BM_PARAM_SOLO; e->value = (float)(rig_rand(&seed) % 4 == 0); break;
            case 5: e->param = BM_PARAM_SEND; e->index = (uint8_t)(rig_rand(&seed) % 3);
                    e->value = rig_randf(&seed, -62.0f, 12.0f); break;
            case 6: e->param = BM_PARAM_SEND_PRE; e->index = (uint8_t)(rig_rand(&seed) % 3);
                    e->value = (float)(rig_rand(&seed) & 1u); break;
            default: e->param = BM_PARAM_TO_MASTER; e->value = (float)(rig_rand(&seed) % 4 != 0); break;
            }
        } else if (what < 11) {
            e->kind = BM_STRIP_BUS;
            e->slot = (uint16_t)(rig_rand(&seed) % 3);
            switch (what) {
            case 8: e->param = BM_PARAM_GAIN; e->value = rig_randf(&seed, -30.0f, 12.0f); break;
            case 9: e->param = BM_PARAM_PAN; e->value = rig_randf(&seed, -1.0f, 1.0f); break;
            default:
                e->param = (rig_rand(&seed) & 1u) ? BM_PARAM_MUTE : BM_PARAM_SOLO;
                e->value = (float)(rig_rand(&seed) % 3 == 0);
                break;
            }
        } else {
            e->kind = BM_STRIP_MASTER;
            e->slot = 0;
            e->param = (rig_rand(&seed) % 4) ? BM_PARAM_GAIN : BM_PARAM_MUTE;
            e->value = e->param == BM_PARAM_GAIN ? rig_randf(&seed, -20.0f, 6.0f)
                                                 : (float)(rig_rand(&seed) & 1u);
        }
    }
    BM_REQUIRE(f < TOTAL - 4000);

    float *ref[2] = { NULL, NULL };
    for (size_t bi = 0; bi < BM_ARRAY_LEN(blocks); bi++) {
        rig r;
        BM_REQUIRE(rig_open(&r, RATE, blocks[bi], TOTAL));
        for (uint16_t t = 0; t < 6; t++) {
            rig_signal(&r, t, 0, BM_DUMMY_SIG_NOISE, 0.5f, t * 2u);
            if (t & 1) rig_signal(&r, t, 1, BM_DUMMY_SIG_SINE, 0.5f, t * 2u + 1u);
            rig_track(&r, t, 1 + (t & 1u));
        }
        for (uint16_t k = 0; k < 3; k++) rig_bus(&r, k, true);
        run_stamped(&r, ev, EVENTS, TOTAL, true);
        BM_CHECK_EQ_U(rig_bad_samples(r.out[0], TOTAL) + rig_bad_samples(r.out[1], TOTAL), 0);
        if (bi == 0) {
            for (int c = 0; c < 2; c++) {
                ref[c] = malloc(TOTAL * sizeof(float));
                BM_REQUIRE(ref[c] != NULL);
                memcpy(ref[c], r.out[c], TOTAL * sizeof(float));
            }
            BM_CHECK(absmax(ref[0], TOTAL) > 0.05f);
        } else {
            BM_CHECK(memcmp(ref[0], r.out[0], TOTAL * sizeof(float)) == 0);
            BM_CHECK(memcmp(ref[1], r.out[1], TOTAL * sizeof(float)) == 0);
        }
        rig_close(&r);
    }
    free(ref[0]);
    free(ref[1]);
}

BM_TEST(stamped_changes_late_early_and_too_many)
{
    rig r;
    BM_REQUIRE(rig_open(&r, RATE, 64, 32768));
    rig_dc(&r, 0, 0, 1.0f);
    rig_track(&r, 0, 1);
    T_SET(&r, 0, BM_PARAM_PAN, -1.0f);
    BM_REQUIRE(rig_settle(&r) != UINT32_MAX);
    rig_run(&r, 64);

    /* A frame that has passed means now: the next block's first sample. */
    uint32_t at = r.pos;
    rig_set_at(&r, 5, BM_STRIP_TRACK, 0, BM_PARAM_MUTE, 0, 1.0f);
    BM_CHECK(!bm_mixer_rt_settled(r.m));
    rig_run(&r, 1024);
    check_ramp(r.out[0], at, 480, 1.0f, 0.0f, 100, "late stamp");
    at = r.pos;
    rig_set_at(&r, r.pos, BM_STRIP_TRACK, 0, BM_PARAM_MUTE, 0, 0.0f);   /* exactly the next frame */
    rig_run(&r, 1024);
    check_ramp(r.out[0], at, 480, 0.0f, 1.0f, 100, "stamp on the block's first frame");

    /* Changes handed over out of order are applied in frame order. */
    at = r.pos;
    rig_set_at(&r, at + 2000, BM_STRIP_TRACK, 0, BM_PARAM_GAIN, 0, 0.0f);
    rig_set_at(&r, at + 300, BM_STRIP_TRACK, 0, BM_PARAM_GAIN, 0, -20.0f);
    BM_CHECK(!bm_mixer_rt_settled(r.m));                 /* waiting counts as not settled */
    rig_run(&r, 4096);
    check_ramp(r.out[0], at + 300, 960, 1.0f, bm_db_to_gain(-20.0f), 700, "second handed, first due");
    check_ramp(r.out[0], at + 2000, 960, bm_db_to_gain(-20.0f), 1.0f, 100, "first handed, second due");
    BM_CHECK(bm_mixer_rt_settled(r.m));

    /* On the same frame the order of arrival counts, also when the first
     * one has waited a block and the second comes when its frame is the
     * very next one, and also against a change that says "now". */
    at = r.pos;
    rig_set_at(&r, at + 64, BM_STRIP_TRACK, 0, BM_PARAM_GAIN, 0, -20.0f);
    rig_run(&r, 64);
    rig_set_at(&r, at + 64, BM_STRIP_TRACK, 0, BM_PARAM_GAIN, 0, -6.0f);
    rig_run(&r, 2048);
    BM_CHECK(r.out[0][r.pos - 1] == bm_db_to_gain(-6.0f));
    at = r.pos;
    rig_set_at(&r, at + 64, BM_STRIP_TRACK, 0, BM_PARAM_GAIN, 0, -20.0f);
    rig_run(&r, 64);
    T_SET(&r, 0, BM_PARAM_GAIN, 0.0f);
    rig_run(&r, 2048);
    BM_CHECK(r.out[0][r.pos - 1] == 1.0f);
    BM_CHECK(bm_mixer_rt_settled(r.m));

    /* More waiting than the mixer holds: the one that is due first is
     * applied early and counted; none is lost and the order stays. */
    at = r.pos;
    for (uint32_t i = 0; i < BM_MIX_MAX_TIMED; i++)
        rig_set_at(&r, at + 1000 + i, BM_STRIP_TRACK, 0, BM_PARAM_GAIN, 0, -30.0f + 0.01f * (float)i);
    BM_CHECK_EQ_U(bm_mixer_timed_overflows(r.m), 0);
    rig_set_at(&r, at + 5000, BM_STRIP_TRACK, 0, BM_PARAM_PAN, 0, 1.0f);
    BM_CHECK_EQ_U(bm_mixer_timed_overflows(r.m), 1);
    rig_run(&r, 64);
    BM_CHECK(r.out[0][at + 63] < 0.95f);                 /* the first fader move started now */
    BM_CHECK(all_equal(r.out[1] + at, 64, 0.0f));        /* the pan has not */
    rig_run(&r, 5000);
    BM_CHECK(r.out[1][at + 4999] == 0.0f);               /* ... until its frame */
    BM_CHECK(r.out[1][at + 5000] > 0.0f);
    rig_run(&r, 2048);
    BM_CHECK(bm_mixer_rt_settled(r.m));
    const float last = bm_db_to_gain(-30.0f + 0.01f * (float)(BM_MIX_MAX_TIMED - 1));
    BM_CHECK(r.out[1][r.pos - 1] == last);               /* panned right, at the last level */
    BM_CHECK(r.out[0][r.pos - 1] == 0.0f);
    rig_close(&r);
}

/* ------------------------------------------------------------------------
 * Meters
 * --------------------------------------------------------------------- */

BM_TEST(meters_match_the_signal)
{
    rig r;
    BM_REQUIRE(rig_open(&r, RATE, 256, 32768));
    /* track 2: mono sine, hard left, -6 dB, also to bus 1;
     * track 5: stereo, loud enough to clip, to the master. */
    rig_signal(&r, 2, 0, BM_DUMMY_SIG_SINE, 0.5f, 4);
    rig_signal(&r, 5, 0, BM_DUMMY_SIG_NOISE, 1.0f, 8);
    rig_signal(&r, 5, 1, BM_DUMMY_SIG_NOISE, 1.0f, 9);
    for (uint32_t i = 0; i < r.cap; i++) {
        r.src[5][0][i] *= 1.4f;
        r.src[5][1][i] *= 0.3f;
    }
    rig_track(&r, 2, 1);
    rig_track(&r, 5, 2);
    rig_bus(&r, 1, true);
    T_SET(&r, 2, BM_PARAM_PAN, -1.0f);
    T_SET(&r, 2, BM_PARAM_GAIN, -6.0f);
    T_SEND(&r, 2, 1, 0.0f);
    T_SEND_PRE(&r, 2, 1, 1.0f);
    B_SET(&r, 1, BM_PARAM_GAIN, 3.0f);
    T_SET(&r, 5, BM_PARAM_GAIN, -3.0f);
    M_SET(&r, BM_PARAM_GAIN, -1.5f);
    BM_REQUIRE(rig_settle(&r) != UINT32_MAX);

    bm_meter_snapshot *sn = malloc(sizeof *sn);
    BM_REQUIRE(sn != NULL);
    bm_mixer_rt_collect_meters(r.m, sn);                 /* forget the fade-in */

    static const uint32_t spans[] = { 256, 1792, 5 * 256 };   /* one block, 7, 5 */
    for (size_t k = 0; k < BM_ARRAY_LEN(spans); k++) {
        const uint32_t p = r.pos, n = spans[k];
        rig_run(&r, n);
        memset(sn, 0xA5, sizeof *sn);
        bm_mixer_rt_collect_meters(r.m, sn);

        /* inputs: what comes in, whatever the faders do */
        BM_CHECK(sn->track_in[2][0] == absmax(r.src[2][0] + p, n));
        BM_CHECK_NEAR(sn->track_in_rms[2][0], rms_of(r.src[2][0] + p, n), 1e-6);
        BM_CHECK(sn->track_in[2][1] == 0.0f && sn->track_in_rms[2][1] == 0.0f);   /* mono */
        BM_CHECK(sn->track_in[5][0] == absmax(r.src[5][0] + p, n));
        BM_CHECK(sn->track_in[5][1] == absmax(r.src[5][1] + p, n));
        BM_CHECK_NEAR(sn->track_in_rms[5][0], rms_of(r.src[5][0] + p, n), 2e-6);
        BM_CHECK_NEAR(sn->track_in_rms[5][1], rms_of(r.src[5][1] + p, n), 1e-6);

        /* clip detection: the samples beyond full scale, counted */
        uint32_t over_in = 0, over_out = 0, over_mst = 0;
        const float g3 = bm_db_to_gain(-3.0f);
        for (uint32_t i = p; i < p + n; i++) {
            over_in += fabsf(r.src[5][0][i]) > 1.0f;
            over_out += fabsf(r.src[5][0][i] * g3) > 1.0f;
            over_mst += fabsf(r.out[0][i]) > 1.0f;
        }
        BM_CHECK(over_in > 0);
        BM_CHECK_EQ_U(sn->track_in_clip[5][0], over_in);
        BM_CHECK_EQ_U(sn->track_in_clip[5][1], 0);
        BM_CHECK_EQ_U(sn->track_in_clip[2][0], 0);
        BM_CHECK_EQ_U(sn->track_out_clip[5][0], over_out);
        BM_CHECK((sn->track_in_clip[5][0] > 0) == (sn->track_in[5][0] > 1.0f));
        BM_CHECK_EQ_U(sn->master_out_clip[0], over_mst);

        /* outputs: after fader and pan */
        const float g6 = bm_db_to_gain(-6.0f);
        BM_CHECK(sn->track_out[2][0] == absmax(r.src[2][0] + p, n) * g6);
        BM_CHECK(sn->track_out[2][1] == 0.0f);           /* panned hard left */
        BM_CHECK_NEAR(sn->track_out_rms[2][0], rms_of(r.src[2][0] + p, n) * g6, 1e-6);
        BM_CHECK(sn->track_out[5][0] == absmax(r.src[5][0] + p, n) * g3);
        BM_CHECK_NEAR(sn->track_out_rms[5][1], rms_of(r.src[5][1] + p, n) * g3, 1e-6);

        /* the bus: track 2 pre-fader at centre, then the bus fader */
        const double b = sqrt(0.5) * pow(10.0, 3.0 / 20.0);
        BM_CHECK_NEAR(sn->bus_out[1][0], absmax(r.src[2][0] + p, n) * b, 1e-6);
        BM_CHECK_NEAR(sn->bus_out[1][1], absmax(r.src[2][0] + p, n) * b, 1e-6);
        BM_CHECK_NEAR(sn->bus_out_rms[1][0], rms_of(r.src[2][0] + p, n) * b, 1e-6);
        BM_CHECK_EQ_U(sn->bus_out_clip[1][0], 0);

        /* the master: what is in the output buffers */
        for (int c = 0; c < 2; c++) {
            BM_CHECK(sn->master_out[c] == absmax(r.out[c] + p, n));
            BM_CHECK_NEAR(sn->master_out_rms[c], rms_of(r.out[c] + p, n), 2e-6);
        }

        /* strips that do not exist read zero */
        BM_CHECK(sn->track_in[0][0] == 0.0f && sn->track_out[0][0] == 0.0f);
        BM_CHECK(sn->track_out_rms[63][1] == 0.0f && sn->track_out_clip[63][1] == 0);
        BM_CHECK(sn->bus_out[0][0] == 0.0f && sn->bus_out_rms[7][1] == 0.0f);
    }

    /* Collecting restarts them. */
    bm_mixer_rt_collect_meters(r.m, sn);
    BM_CHECK(sn->track_in[2][0] == 0.0f && sn->track_in_rms[2][0] == 0.0f);
    BM_CHECK(sn->master_out[0] == 0.0f && sn->master_out_rms[0] == 0.0f);
    BM_CHECK_EQ_U(sn->track_in_clip[5][0], 0);

    /* A muted track still shows its input, and nothing at its output. */
    T_SET(&r, 5, BM_PARAM_MUTE, 1.0f);
    BM_REQUIRE(rig_settle(&r) != UINT32_MAX);
    bm_mixer_rt_collect_meters(r.m, sn);
    uint32_t p = r.pos;
    rig_run(&r, 512);
    bm_mixer_rt_collect_meters(r.m, sn);
    BM_CHECK(sn->track_in[5][0] == absmax(r.src[5][0] + p, 512));
    BM_CHECK(sn->track_out[5][0] == 0.0f && sn->track_out_rms[5][0] == 0.0f);

    /* A full-scale sine: peak 1, RMS 0.7071 (the dummy's sine is a close
     * approximation of one). */
    rig_signal(&r, 2, 0, BM_DUMMY_SIG_SINE, 1.0f, 0);
    bm_mixer_rt_collect_meters(r.m, sn);
    p = r.pos;
    rig_run(&r, 9600);                                   /* 22 periods of 110 Hz */
    bm_mixer_rt_collect_meters(r.m, sn);
    BM_CHECK_NEAR(sn->track_in[2][0], 1.0, 1e-3);
    BM_CHECK_NEAR(sn->track_in_rms[2][0], sqrt(0.5), 2e-3);
    BM_CHECK_EQ_U(sn->track_in_clip[2][0], 0);           /* full scale is not beyond it */

    /* The meters work without outputs connected. */
    r.no_out[0] = r.no_out[1] = true;
    p = r.pos;
    rig_run(&r, 256);
    bm_mixer_rt_collect_meters(r.m, sn);
    BM_CHECK(sn->master_out[0] > 0.1f);
    free(sn);
    rig_close(&r);
}

/* ------------------------------------------------------------------------
 * Inserts and the recording tap
 * --------------------------------------------------------------------- */

typedef struct tproc {
    bm_processor base;
    float    mul, add;
    bool     garbage;              /* writes NaN, Inf and denormals */
    uint32_t calls, frames, channels;
    uint32_t denormals_in;         /* samples it was handed that were denormal */
} tproc;

static void tproc_process(bm_processor *p, bm_sample_t *const *io, uint32_t channels,
                          uint32_t nframes)
{
    tproc *t = (tproc *)p;
    t->calls++;
    t->frames += nframes;
    t->channels = channels;
    for (uint32_t c = 0; c < channels; c++)
        for (uint32_t i = 0; i < nframes; i++) {
            if (fpclassify(io[c][i]) == FP_SUBNORMAL) t->denormals_in++;
            io[c][i] = io[c][i] * t->mul + t->add;
            if (t->garbage) io[c][i] = (i % 3 == 0) ? NAN : (i % 3 == 1) ? INFINITY : 1e-41f;
        }
}

static void tproc_set_param(bm_processor *p, uint32_t param, float value)
{
    tproc *t = (tproc *)p;
    if (param == 0) t->mul = value;
    if (param == 1) t->add = value;
}

static const bm_processor_vtbl tproc_vt = {
    "test", NULL, NULL, tproc_process, tproc_set_param, NULL, NULL, NULL, NULL,
};

static void tproc_init(tproc *t, float mul, float add)
{
    memset(t, 0, sizeof *t);
    t->base.vt = &tproc_vt;
    t->mul = mul;
    t->add = add;
}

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

static void insert_ctl(rig *r, bm_ctl_type type, bm_strip_kind kind, uint16_t strip,
                       uint8_t slot, uint32_t aux, float f, uint32_t u)
{
    bm_ctl_msg m;
    memset(&m, 0, sizeof m);
    m.frame = BM_FRAME_NOW;
    m.type = (uint16_t)type;
    m.strip_kind = (uint8_t)kind;
    m.strip = strip;
    m.index = slot;
    m.aux = aux;
    if (type == BM_CTL_INSERT_PARAM) m.value.f = f;
    else m.value.u = u;
    bm_mixer_rt_apply(r->m, &m);
}

BM_TEST(insert_chains_sit_where_the_graph_says)
{
    rig r;
    BM_REQUIRE(rig_open(&r, RATE, 64, 8192));
    rig_dc(&r, 0, 0, 0.25f);
    rig_track(&r, 0, 1);                                 /* mono */
    rig_dc(&r, 1, 0, 0.0f);
    rig_dc(&r, 1, 1, 0.0f);
    rig_track(&r, 1, 2);                                 /* stereo, silent */
    rig_bus(&r, 0, true);
    T_SET(&r, 0, BM_PARAM_PAN, -1.0f);
    T_SET(&r, 0, BM_PARAM_GAIN, -6.0f);
    const float g6 = bm_db_to_gain(-6.0f);
    BM_REQUIRE(rig_settle(&r) != UINT32_MAX);
#define OUT_L() (rig_run(&r, 64), r.out[0][r.pos - 1])

    /* Track: after the source, before the fader.  "+ 0.5" then "x g" is
     * not the same as "x g" then "+ 0.5". */
    tproc a, b, c, d;
    tproc_init(&a, 1.0f, 0.5f);
    BM_CHECK(insert_set(&r, BM_STRIP_TRACK, 0, 1, &a) == NULL);
    BM_CHECK(OUT_L() == (0.25f + 0.5f) * g6);
    BM_CHECK_EQ_U(a.channels, 1);

    /* The input meter is before the inserts, the output meter after. */
    bm_meter_snapshot *sn = malloc(sizeof *sn);
    BM_REQUIRE(sn != NULL);
    bm_mixer_rt_collect_meters(r.m, sn);
    rig_run(&r, 64);
    bm_mixer_rt_collect_meters(r.m, sn);
    BM_CHECK(sn->track_in[0][0] == 0.25f);
    BM_CHECK(sn->track_out[0][0] == 0.75f * g6);
    free(sn);

    /* Trim scales the source, not the processor output; raw metering stays raw. */
    T_SET(&r, 0, BM_PARAM_TRIM, 12.0f);
    BM_REQUIRE(rig_settle(&r) != UINT32_MAX);
    BM_CHECK_NEAR(OUT_L(), (0.25f * bm_db_to_gain(12.0f) + 0.5f) * g6, 1e-6);
    bm_meter_snapshot *raw = malloc(sizeof *raw);
    BM_REQUIRE(raw != NULL);
    bm_mixer_rt_collect_meters(r.m, raw);
    BM_CHECK(raw->track_in[0][0] == 0.25f);
    free(raw);
    T_SET(&r, 0, BM_PARAM_TRIM, 0.0f);
    BM_REQUIRE(rig_settle(&r) != UINT32_MAX);

    /* The mute comes after the inserts: a muted track is silent whatever
     * its inserts produce. */
    T_SET(&r, 0, BM_PARAM_MUTE, 1.0f);
    rig_settle(&r);
    BM_CHECK(OUT_L() == 0.0f);
    T_SET(&r, 0, BM_PARAM_MUTE, 0.0f);
    rig_settle(&r);

    /* Parameter, bypass, replace, clear. */
    insert_ctl(&r, BM_CTL_INSERT_PARAM, BM_STRIP_TRACK, 0, 1, 0, 2.0f, 0);
    BM_CHECK(OUT_L() == (0.25f * 2.0f + 0.5f) * g6);
    insert_ctl(&r, BM_CTL_INSERT_BYPASS, BM_STRIP_TRACK, 0, 1, 0, 0, 1);
    BM_CHECK(OUT_L() == 0.25f * g6);
    insert_ctl(&r, BM_CTL_INSERT_BYPASS, BM_STRIP_TRACK, 0, 1, 0, 0, 0);
    BM_CHECK(OUT_L() == 1.0f * g6);
    tproc_init(&b, 4.0f, 0.0f);
    BM_CHECK(insert_set(&r, BM_STRIP_TRACK, 0, 1, &b) == &a);     /* the old one comes back */
    BM_CHECK(OUT_L() == 1.0f * g6);
    /* slots run in order: slot 0 before slot 1 */
    tproc_init(&a, 1.0f, 0.25f);
    BM_CHECK(insert_set(&r, BM_STRIP_TRACK, 0, 0, &a) == NULL);
    BM_CHECK(OUT_L() == (0.25f + 0.25f) * 4.0f * g6);
    BM_CHECK(insert_set(&r, BM_STRIP_TRACK, 0, 0, NULL) == &a);
    BM_CHECK(insert_set(&r, BM_STRIP_TRACK, 0, 1, NULL) == &b);
    BM_CHECK(OUT_L() == 0.25f * g6);

    /* A strip or a slot that does not exist gives the processor back. */
    BM_CHECK(insert_set(&r, BM_STRIP_TRACK, BM_MAX_TRACKS, 0, &a) == &a);
    BM_CHECK(insert_set(&r, BM_STRIP_BUS, BM_MAX_BUSES, 0, &a) == &a);
    BM_CHECK(insert_set(&r, BM_STRIP_TRACK, 0, BM_MAX_INSERTS, &a) == &a);
    BM_CHECK(insert_set(&r, (bm_strip_kind)9, 0, 0, &a) == &a);

    /* Bus: after the sum of the sends, before the bus fader.  The track
     * reaches the master through the bus only. */
    T_SET(&r, 0, BM_PARAM_TO_MASTER, 0.0f);
    T_SET(&r, 0, BM_PARAM_GAIN, 0.0f);
    T_SEND(&r, 0, 0, 0.0f);
    B_SET(&r, 0, BM_PARAM_GAIN, -6.0f);
    rig_settle(&r);
    tproc_init(&c, 1.0f, 0.5f);
    BM_CHECK(insert_set(&r, BM_STRIP_BUS, 0, 3, &c) == NULL);
    BM_CHECK(OUT_L() == (0.25f + 0.5f) * g6);
    BM_CHECK_EQ_U(c.channels, 2);
    BM_CHECK(r.out[1][r.pos - 1] == 0.5f * g6);          /* the right side has the insert too */

    /* Master: after the sum, before the master fader. */
    B_SET(&r, 0, BM_PARAM_GAIN, 0.0f);
    M_SET(&r, BM_PARAM_GAIN, -6.0f);
    rig_settle(&r);
    tproc_init(&d, 2.0f, 0.125f);
    BM_CHECK(insert_set(&r, BM_STRIP_MASTER, 0, 0, &d) == NULL);
    BM_CHECK(OUT_L() == ((0.25f + 0.5f) * 2.0f + 0.125f) * g6);
    BM_CHECK_EQ_U(d.channels, 2);

    /* Every strip that is switched on runs its chain on every frame, once:
     * also a track whose input is silent or not connected (an effect may
     * have a tail). */
    tproc e;
    tproc_init(&e, 1.0f, 0.0f);
    tproc_init(&a, 1.0f, 0.0f);
    BM_CHECK(insert_set(&r, BM_STRIP_TRACK, 1, 0, &e) == NULL);
    BM_CHECK(insert_set(&r, BM_STRIP_TRACK, 0, 0, &a) == NULL);
    free(r.src[1][1]);
    r.src[1][1] = NULL;                                  /* right channel not connected */
    c.frames = d.frames = 0;
    const uint32_t p = r.pos;
    rig_set_at(&r, p + 77, BM_STRIP_TRACK, 0, BM_PARAM_GAIN, 0, -3.0f);   /* cuts a block in two */
    rig_run(&r, 640);
    BM_CHECK_EQ_U(a.frames, 640);
    BM_CHECK_EQ_U(e.frames, 640);
    BM_CHECK_EQ_U(e.channels, 2);
    BM_CHECK_EQ_U(c.frames, 640);
    BM_CHECK_EQ_U(d.frames, 640);
#undef OUT_L
    rig_close(&r);
}

/* What the engine gives the recorder is the buffer it gives the mixer.
 * Nothing the mixer does may change a sample of it. */
BM_TEST(sources_are_never_written)
{
    rig r;
    BM_REQUIRE(rig_open(&r, RATE, 128, 24000));
    float *copy[4][2];
    tproc proc[4 + 2 + 1];
    for (uint16_t t = 0; t < 4; t++) {
        for (uint32_t ch = 0; ch < 2; ch++) {
            rig_signal(&r, t, ch, BM_DUMMY_SIG_COUNTER, 1.0f, t * 2u + ch);
            copy[t][ch] = malloc(r.cap * sizeof(float));
            BM_REQUIRE(copy[t][ch] != NULL);
            memcpy(copy[t][ch], r.src[t][ch], r.cap * sizeof(float));
        }
        rig_track(&r, t, 1 + (t & 1u));
        tproc_init(&proc[t], 3.0f, 0.25f);
        insert_set(&r, BM_STRIP_TRACK, t, (uint8_t)(t % BM_MAX_INSERTS), &proc[t]);
    }
    for (uint16_t k = 0; k < 2; k++) {
        rig_bus(&r, k, true);
        tproc_init(&proc[4 + k], 0.5f, -0.1f);
        insert_set(&r, BM_STRIP_BUS, k, 0, &proc[4 + k]);
    }
    tproc_init(&proc[6], 0.9f, 0.0f);
    insert_set(&r, BM_STRIP_MASTER, 0, 2, &proc[6]);

    uint32_t seed = 99;
    while (r.pos + 128 <= r.cap) {
        const uint16_t t = (uint16_t)(rig_rand(&seed) % 4);
        const uint8_t k = (uint8_t)(rig_rand(&seed) % 2);
        T_SET(&r, t, BM_PARAM_GAIN, rig_randf(&seed, -60.0f, 12.0f));
        T_SET(&r, t, BM_PARAM_PAN, rig_randf(&seed, -1.0f, 1.0f));
        T_SET(&r, t, BM_PARAM_MUTE, (float)(rig_rand(&seed) % 5 == 0));
        T_SET(&r, t, BM_PARAM_SOLO, (float)(rig_rand(&seed) % 7 == 0));
        T_SEND(&r, t, k, rig_randf(&seed, -60.0f, 12.0f));
        T_SEND_PRE(&r, t, k, (float)(rig_rand(&seed) & 1u));
        rig_set_at(&r, r.pos + rig_rand(&seed) % 128, BM_STRIP_TRACK, t, BM_PARAM_GAIN, 0, -10.0f);
        rig_run(&r, 128);
    }
    BM_CHECK(absmax(r.out[0], r.pos) > 0.1f);
    for (uint16_t t = 0; t < 4; t++)
        for (uint32_t ch = 0; ch < 2; ch++) {
            BM_CHECK(memcmp(copy[t][ch], r.src[t][ch], r.cap * sizeof(float)) == 0);
            free(copy[t][ch]);
        }
    rig_close(&r);
}

/* ------------------------------------------------------------------------
 * What is not a signal
 * --------------------------------------------------------------------- */

BM_TEST(garbage_and_denormals_become_silence)
{
    rig r;
    BM_REQUIRE(rig_open(&r, RATE, 256, 16384));
    /* track 0, hard left: a clean signal.
     * track 1, hard right: everything that is not one. */
    rig_signal(&r, 0, 0, BM_DUMMY_SIG_NOISE, 0.7f, 0);
    float *junk = rig_buf(&r, 1, 0);
    static const float kinds[] = { 1e-39f, -1e-44f, 1e-20f, -3e-16f, 2e9f, -1e30f };
    for (uint32_t i = 0; i < r.cap; i++) {
        switch (i % 9) {
        case 6: junk[i] = NAN; break;
        case 7: junk[i] = INFINITY; break;
        case 8: junk[i] = -INFINITY; break;
        default: junk[i] = kinds[i % 9]; break;
        }
    }
    BM_CHECK(fpclassify(junk[0]) == FP_SUBNORMAL);
    rig_track(&r, 0, 1);
    rig_track(&r, 1, 1);
    rig_bus(&r, 0, true);
    T_SET(&r, 0, BM_PARAM_PAN, -1.0f);
    T_SET(&r, 1, BM_PARAM_PAN, 1.0f);
    T_SEND(&r, 1, 0, 6.0f);
    T_SET(&r, 1, BM_PARAM_GAIN, 12.0f);
    BM_REQUIRE(rig_settle(&r) != UINT32_MAX);
    bm_meter_snapshot *sn = malloc(sizeof *sn);
    BM_REQUIRE(sn != NULL);
    bm_mixer_rt_collect_meters(r.m, sn);
    uint32_t p = r.pos;
    rig_run(&r, 4096);
    bm_mixer_rt_collect_meters(r.m, sn);
    BM_CHECK(memcmp(r.out[0] + p, r.src[0][0] + p, 4096 * sizeof(float)) == 0);   /* untouched */
    BM_CHECK(all_equal(r.out[1] + p, 4096, 0.0f));
    BM_CHECK(sn->track_in[1][0] == 0.0f && sn->track_in_rms[1][0] == 0.0f);
    BM_CHECK(sn->track_out[1][1] == 0.0f && sn->bus_out[0][1] == 0.0f);
    BM_CHECK_EQ_U(sn->track_in_clip[1][0], 0);
    BM_CHECK(sn->master_out[0] == absmax(r.src[0][0] + p, 4096));

    /* The limits themselves are signals. */
    for (uint32_t i = 0; i < r.cap; i++) junk[i] = (i & 1u) ? BM_MIX_FLOOR : -BM_MIX_CEIL / 4.0f;
    T_SET(&r, 1, BM_PARAM_GAIN, 0.0f);
    T_SEND(&r, 1, 0, -60.0f);
    BM_REQUIRE(rig_settle(&r) != UINT32_MAX);
    p = r.pos & ~1u;
    rig_run(&r, 512);
    BM_CHECK(r.out[1][p + 1] == BM_MIX_FLOOR);
    BM_CHECK(r.out[1][p] == -BM_MIX_CEIL / 4.0f);

    /* A tail that decays through the denormals, with every gain as small
     * as it gets and ramps on top: the mixer never produces a denormal,
     * NaN or Inf, anywhere. */
    float v = 0.9f;
    for (uint32_t i = 0; i < r.cap; i++) {
        junk[i] = (i & 1u) ? v : -v;
        v *= 0.985f;                                     /* denormal after ~5900 samples */
    }
    BM_CHECK(fpclassify(junk[r.cap - 1]) != FP_NORMAL);
    rig_rewind(&r);
    T_SET(&r, 0, BM_PARAM_MUTE, 1.0f);
    T_SET(&r, 1, BM_PARAM_GAIN, -59.99f);
    T_SET(&r, 1, BM_PARAM_PAN, 0.9999999f);
    T_SEND(&r, 1, 0, -59.99f);
    B_SET(&r, 0, BM_PARAM_GAIN, -59.99f);
    B_SET(&r, 0, BM_PARAM_PAN, -0.9999999f);
    M_SET(&r, BM_PARAM_GAIN, -59.99f);
    uint32_t bad = 0, seed = 7;
    while (r.pos + 256 <= r.cap) {
        if (rig_rand(&seed) % 4 == 0) T_SET(&r, 1, BM_PARAM_MUTE, (float)(rig_rand(&seed) & 1u));
        if (rig_rand(&seed) % 4 == 0) B_SET(&r, 0, BM_PARAM_MUTE, (float)(rig_rand(&seed) & 1u));
        if (rig_rand(&seed) % 4 == 0) T_SET(&r, 1, BM_PARAM_PAN, rig_randf(&seed, 0.99f, 1.0f));
        p = r.pos;
        rig_run(&r, 256);
        bm_mixer_rt_collect_meters(r.m, sn);
        bad += rig_bad_samples(r.out[0] + p, 256) + rig_bad_samples(r.out[1] + p, 256);
        bad += rig_bad_samples(&sn->track_in[0][0], BM_MAX_TRACKS * 2);
        bad += rig_bad_samples(&sn->track_out[0][0], BM_MAX_TRACKS * 2);
        bad += rig_bad_samples(&sn->track_in_rms[0][0], BM_MAX_TRACKS * 2);
        bad += rig_bad_samples(&sn->track_out_rms[0][0], BM_MAX_TRACKS * 2);
        bad += rig_bad_samples(&sn->bus_out[0][0], BM_MAX_BUSES * 2);
        bad += rig_bad_samples(&sn->bus_out_rms[0][0], BM_MAX_BUSES * 2);
        bad += rig_bad_samples(sn->master_out, 2) + rig_bad_samples(sn->master_out_rms, 2);
    }
    BM_CHECK_EQ_U(bad, 0);
    BM_CHECK(all_equal(r.out[0] + r.cap - 4096, 4096, 0.0f));   /* the tail's end: silence */

    /* An insert that writes garbage does not reach the output either. */
    tproc bad_proc;
    tproc_init(&bad_proc, 1.0f, 0.0f);
    bad_proc.garbage = true;
    insert_set(&r, BM_STRIP_TRACK, 1, 0, &bad_proc);
    T_SET(&r, 0, BM_PARAM_MUTE, 0.0f);
    T_SET(&r, 1, BM_PARAM_MUTE, 0.0f);
    T_SET(&r, 1, BM_PARAM_GAIN, 0.0f);
    T_SET(&r, 1, BM_PARAM_PAN, 0.0f);
    M_SET(&r, BM_PARAM_GAIN, 0.0f);
    rig_rewind(&r);
    BM_REQUIRE(rig_settle(&r) != UINT32_MAX);
    p = r.pos;
    rig_run(&r, 1024);
    BM_CHECK(bad_proc.calls > 0);
    BM_CHECK(memcmp(r.out[0] + p, r.src[0][0] + p, 1024 * sizeof(float)) == 0);
    BM_CHECK(all_equal(r.out[1] + p, 1024, 0.0f));
    free(sn);
    rig_close(&r);
}

/* A gain restarted again and again just before its ramp reaches zero must
 * not sink into the denormals (each restart would begin 1/480 lower than
 * the one before).  The output would not show it, the master's input
 * does: a spy sits in the master's insert chain and in a bus's. */
BM_TEST(restarted_ramps_do_not_sink_into_denormals)
{
    rig r;
    BM_REQUIRE(rig_open(&r, RATE, 64, 48000));
    rig_dc(&r, 0, 0, 0.5f);
    rig_track(&r, 0, 1);
    rig_bus(&r, 0, true);
    T_SEND(&r, 0, 0, 0.0f);
    tproc spy_master, spy_bus;
    tproc_init(&spy_master, 1.0f, 0.0f);
    tproc_init(&spy_bus, 1.0f, 0.0f);
    insert_set(&r, BM_STRIP_MASTER, 0, 0, &spy_master);
    insert_set(&r, BM_STRIP_BUS, 0, 0, &spy_bus);
    BM_REQUIRE(rig_settle(&r) != UINT32_MAX);

    /* stamped: mute, then unmute + mute on the last sample before silence,
     * forty times over */
    const bm_frames_t f = r.pos + 100;
    rig_set_at(&r, f, BM_STRIP_TRACK, 0, BM_PARAM_MUTE, 0, 1.0f);
    for (uint32_t j = 1; j <= 40; j++) {
        rig_run(&r, 479);
        rig_set_at(&r, f + 479u * j, BM_STRIP_TRACK, 0, BM_PARAM_MUTE, 0, 0.0f);
        rig_set_at(&r, f + 479u * j, BM_STRIP_TRACK, 0, BM_PARAM_MUTE, 0, 1.0f);
    }
    rig_run(&r, 2048);
    BM_CHECK(bm_mixer_rt_settled(r.m));
    BM_CHECK(r.out[0][r.pos - 1] == 0.0f);

    /* unstamped: the same with whole blocks, the fader and the master */
    T_SET(&r, 0, BM_PARAM_MUTE, 0.0f);
    rig_settle(&r);
    for (uint32_t j = 0; j < 60; j++) {
        T_SET(&r, 0, BM_PARAM_GAIN, 0.0f);
        T_SET(&r, 0, BM_PARAM_GAIN, -60.0f);
        M_SET(&r, BM_PARAM_MUTE, 0.0f);
        M_SET(&r, BM_PARAM_MUTE, 1.0f);
        rig_run(&r, j % 2 ? 448 : 896);
    }
    rig_run(&r, 2048);
    BM_CHECK(spy_master.frames > 20000);
    BM_CHECK_EQ_U(spy_master.denormals_in, 0);
    BM_CHECK_EQ_U(spy_bus.denormals_in, 0);
    BM_CHECK_EQ_U(rig_bad_samples(r.out[0], r.pos) + rig_bad_samples(r.out[1], r.pos), 0);
    rig_close(&r);
}

/* What the first block hears is the session, not the defaults on their way
 * to it: a strip that starts with its level down, muted or not routed to
 * the master is never louder than it should be while it fades in. */
BM_TEST(nothing_leaks_while_strips_fade_in)
{
    const float g40 = bm_db_to_gain(-40.0f);
    /* what is sent before the first block, and the most the master may
     * show in the first 100 ms (the input is 1.0 on both channels) */
    for (int scene_no = 0; scene_no < 9; scene_no++) {
        rig r;
        BM_REQUIRE(rig_open(&r, RATE, 256, 8192));
        rig_dc(&r, 0, 0, 1.0f);
        rig_dc(&r, 0, 1, 1.0f);
        if (scene_no == 8) {
            /* the same at run time: a track added to a running mixer */
            rig_run(&r, 2048);
            BM_CHECK(bm_mixer_rt_settled(r.m));
        }
        rig_bus(&r, 0, true);
        rig_track(&r, 0, 2);
        float limit = 0.0f;
        const char *what = "";
        switch (scene_no) {
        case 0: what = "master at -40 dB"; M_SET(&r, BM_PARAM_GAIN, -40.0f); limit = g40; break;
        case 1: what = "master muted"; M_SET(&r, BM_PARAM_MUTE, 1.0f); break;
        case 2: what = "track not to the master"; T_SET(&r, 0, BM_PARAM_TO_MASTER, 0.0f); break;
        case 3: what = "track at -40 dB"; T_SET(&r, 0, BM_PARAM_GAIN, -40.0f); limit = g40; break;
        case 4: what = "track muted"; T_SET(&r, 0, BM_PARAM_MUTE, 1.0f); break;
        case 5:
            what = "through a bus at -40 dB";
            T_SET(&r, 0, BM_PARAM_TO_MASTER, 0.0f);
            T_SEND(&r, 0, 0, 0.0f);
            B_SET(&r, 0, BM_PARAM_GAIN, -40.0f);
            limit = g40;
            break;
        case 6:
            what = "through a muted bus";
            T_SET(&r, 0, BM_PARAM_TO_MASTER, 0.0f);
            T_SEND(&r, 0, 0, 0.0f);
            B_SET(&r, 0, BM_PARAM_MUTE, 1.0f);
            break;
        case 7:
            what = "another strip soloed";
            T_SEND(&r, 0, 0, 0.0f);
            rig_track(&r, 1, 1);
            T_SET(&r, 1, BM_PARAM_SOLO, 1.0f);
            break;
        default:
            what = "track added later, not to the master";
            T_SET(&r, 0, BM_PARAM_TO_MASTER, 0.0f);
            break;
        }
        const uint32_t from = r.pos;
        rig_run(&r, 4800);
        const float loudest = absmax(r.out[0] + from, 4800) > absmax(r.out[1] + from, 4800)
            ? absmax(r.out[0] + from, 4800) : absmax(r.out[1] + from, 4800);
        if (loudest > limit) BM_FAIL_("%s: %.6f was heard, the most allowed is %.6f", what, (double)loudest, (double)limit);
        bm_test_checks_++;
        BM_CHECK(r.out[0][r.pos - 1] == limit);          /* and it ends where it belongs */
        rig_close(&r);
    }
}

/* ------------------------------------------------------------------------
 * Strips coming and going, odd calls
 * --------------------------------------------------------------------- */

BM_TEST(strips_fade_in_and_out)
{
    rig r;
    BM_REQUIRE(rig_open(&r, RATE, 64, 16384));
    rig_dc(&r, 0, 0, 1.0f);
    rig_dc(&r, 0, 1, 1.0f);
    /* A new mixer: no strip, silence; its master opens in 20 ms. */
    BM_CHECK(!bm_mixer_rt_settled(r.m));
    rig_run(&r, 1024);
    BM_CHECK(all_equal(r.out[0], 1024, 0.0f));
    BM_CHECK(bm_mixer_rt_settled(r.m));

    /* Switched on: from silence to the defaults (0 dB, centre, to the
     * master) in 10 ms. */
    uint32_t at = r.pos;
    rig_track(&r, 0, 2);
    rig_run(&r, 1024);
    check_ramp(r.out[0], at, 480, 0.0f, 1.0f, 400, "track switched on");
    check_ramp(r.out[1], at, 480, 0.0f, 1.0f, 400, "track switched on, right");

    /* The same configuration again (bm_app re-sends it when the input
     * routing changes) changes nothing. */
    at = r.pos;
    rig_track(&r, 0, 2);
    BM_CHECK(bm_mixer_rt_settled(r.m));
    rig_run(&r, 256);
    BM_CHECK(all_equal(r.out[0] + at, 256, 1.0f));

    /* Stereo -> mono keeps the values and takes the other pan law. */
    T_SET(&r, 0, BM_PARAM_GAIN, -6.0f);
    T_SET(&r, 0, BM_PARAM_PAN, 0.5f);
    rig_settle(&r);
    rig_track(&r, 0, 1);
    rig_settle(&r);
    rig_run(&r, 64);
    BM_CHECK_NEAR(r.out[0][r.pos - 1], pow(10.0, -0.3) * cos(1.5 * PI / 4.0), 1e-7);
    BM_CHECK_NEAR(r.out[1][r.pos - 1], pow(10.0, -0.3) * sin(1.5 * PI / 4.0), 1e-7);

    /* Switched off: fades out, then ignores parameters; switched on again
     * it is a new strip with the defaults. */
    T_SET(&r, 0, BM_PARAM_PAN, -1.0f);
    rig_settle(&r);
    rig_run(&r, 64);
    const float before = r.out[0][r.pos - 1];
    at = r.pos;
    rig_track(&r, 0, 0);
    rig_run(&r, 1024);
    check_ramp(r.out[0], at, 480, before, 0.0f, 400, "track switched off");
    BM_CHECK(bm_mixer_rt_settled(r.m));
    T_SET(&r, 0, BM_PARAM_GAIN, 12.0f);
    T_SET(&r, 0, BM_PARAM_MUTE, 1.0f);
    rig_run(&r, 64);
    BM_CHECK(r.out[0][r.pos - 1] == 0.0f);
    at = r.pos;
    rig_track(&r, 0, 2);
    rig_run(&r, 1024);
    check_ramp(r.out[0], at, 480, 0.0f, 1.0f, 400, "track switched on again");
    rig_track(&r, 0, 3);                                 /* no such channel count: off */
    rig_settle(&r);
    rig_run(&r, 64);
    BM_CHECK(r.out[0][r.pos - 1] == 0.0f);
    rig_track(&r, 0, 2);
    rig_settle(&r);

    /* A bus: on, off (fades, and takes the sends to it along), on again. */
    T_SET(&r, 0, BM_PARAM_TO_MASTER, 0.0f);
    rig_settle(&r);
    rig_bus(&r, 4, true);
    rig_settle(&r);
    rig_run(&r, 64);
    BM_CHECK(r.out[0][r.pos - 1] == 0.0f);
    at = r.pos;
    T_SEND(&r, 0, 4, 0.0f);
    rig_run(&r, 1280);
    check_ramp(r.out[0], at, 960, 0.0f, 1.0f, 200, "send to a new bus");
    at = r.pos;
    rig_bus(&r, 4, false);
    rig_run(&r, 1024);
    check_ramp(r.out[0], at, 480, 1.0f, 0.0f, 400, "bus switched off");
    BM_CHECK(bm_mixer_rt_settled(r.m));
    at = r.pos;
    rig_bus(&r, 4, true);
    rig_run(&r, 1024);
    BM_CHECK(all_equal(r.out[0] + at, 1024, 0.0f));      /* the old send is gone */
    T_SEND(&r, 0, 4, 0.0f);
    rig_settle(&r);
    rig_run(&r, 64);
    BM_CHECK(r.out[0][r.pos - 1] == 1.0f);

    /* A send set while its bus does not exist yet is there when the bus
     * comes (the order of the controller's messages does not matter). */
    T_SEND(&r, 0, 6, -6.0f);
    rig_settle(&r);
    rig_run(&r, 64);
    BM_CHECK(r.out[0][r.pos - 1] == 1.0f);
    rig_bus(&r, 6, true);
    rig_settle(&r);
    rig_run(&r, 64);
    BM_CHECK_NEAR(r.out[0][r.pos - 1], 1.0 + pow(10.0, -0.3), 1e-6);
    rig_close(&r);
}

BM_TEST(odd_calls_are_harmless)
{
    bm_mixer_config bad = { RATE, 0 };
    BM_CHECK(bm_mixer_create(NULL) == NULL);
    BM_CHECK(bm_mixer_create(&bad) == NULL);
    bad.block_frames = BM_MAX_BLOCK + 1;
    BM_CHECK(bm_mixer_create(&bad) == NULL);
    bad.block_frames = 64;
    bad.sample_rate = 0;
    BM_CHECK(bm_mixer_create(&bad) == NULL);
    bm_mixer_destroy(NULL);

    /* A call with more frames than the block the mixer was made for, and
     * one with none, give the same samples as whole blocks. */
    rig a, b;
    BM_REQUIRE(rig_open(&a, RATE, 64, 8192));
    BM_REQUIRE(rig_open(&b, RATE, 64, 8192));
    rig *both[2] = { &a, &b };
    for (int i = 0; i < 2; i++) {
        rig *r = both[i];
        rig_signal(r, 1, 0, BM_DUMMY_SIG_NOISE, 0.5f, 0);
        rig_signal(r, 1, 1, BM_DUMMY_SIG_NOISE, 0.5f, 1);
        rig_track(r, 1, 2);
        rig_bus(r, 0, true);
        T_SEND(r, 1, 0, -6.0f);
        T_SET(r, 1, BM_PARAM_PAN, 0.4f);
        rig_set_at(r, 1234, BM_STRIP_TRACK, 1, BM_PARAM_GAIN, 0, -12.0f);
    }
    rig_run(&a, 4096);
    b.block = 1000;                                      /* the mixer still thinks 64 */
    rig_run(&b, 3000);
    b.io.nframes = 0;
    b.io.frame = b.pos;
    bm_mixer_rt_process(b.m, &b.io);
    rig_run(&b, 1096);
    BM_CHECK(memcmp(a.out[0], b.out[0], 4096 * sizeof(float)) == 0);
    BM_CHECK(memcmp(a.out[1], b.out[1], 4096 * sizeof(float)) == 0);
    BM_CHECK(absmax(a.out[0], 4096) > 0.1f);

    /* One output not connected: the other is the same as before. */
    rig_rewind(&b);
    b.block = 64;
    b.no_out[1] = true;
    memset(b.out[0], 0, 4096 * sizeof(float));
    memset(b.out[1], 0, 4096 * sizeof(float));
    rig_rewind(&a);
    rig_run(&a, 1024);
    rig_run(&b, 1024);
    BM_CHECK(memcmp(a.out[0], b.out[0], 1024 * sizeof(float)) == 0);
    BM_CHECK(all_equal(b.out[1], 1024, 0.0f));           /* never written */

    /* Messages for strips, sends and parameters that do not exist. */
    rig_set(&a, BM_STRIP_TRACK, BM_MAX_TRACKS, BM_PARAM_GAIN, 0, 0.0f);
    rig_set(&a, BM_STRIP_TRACK, 0xFFFF, BM_PARAM_MUTE, 0, 1.0f);
    rig_set(&a, BM_STRIP_BUS, BM_MAX_BUSES, BM_PARAM_GAIN, 0, 0.0f);
    rig_set(&a, BM_STRIP_TRACK, 1, BM_PARAM_SEND, BM_MAX_BUSES, 0.0f);
    rig_set(&a, BM_STRIP_TRACK, 1, BM_PARAM_SEND_PRE, 200, 1.0f);
    rig_set(&a, BM_STRIP_TRACK, 1, BM_PARAM_SOURCE, 0, 1.0f);       /* the engine's */
    rig_set(&a, BM_STRIP_TRACK, 1, BM_PARAM_REC_ARM, 0, 1.0f);
    rig_set(&a, BM_STRIP_TRACK, 1, (bm_param)77, 0, 1.0f);
    rig_set(&a, (bm_strip_kind)9, 0, BM_PARAM_GAIN, 0, -20.0f);
    rig_set(&a, BM_STRIP_BUS, 0, BM_PARAM_SEND, 0, 0.0f);           /* a bus has no sends */
    rig_set(&a, BM_STRIP_TRACK, 5, BM_PARAM_GAIN, 0, -20.0f);       /* a slot that is off */
    rig_track(&a, BM_MAX_TRACKS, 1);
    rig_bus(&a, BM_MAX_BUSES, true);
    bm_ctl_msg m;
    memset(&m, 0, sizeof m);
    m.type = BM_CTL_TRANSPORT_PLAY;                      /* not the mixer's */
    BM_CHECK(bm_mixer_rt_apply(a.m, &m) == NULL);
    m.type = BM_CTL_OUTPUT_CONFIG;
    BM_CHECK(bm_mixer_rt_apply(a.m, &m) == NULL);
    BM_CHECK(bm_mixer_rt_settled(a.m));                  /* none of it moved a gain */
    /* A value that is not a number is a 0 (bm_param_clamp), not a NaN in
     * the mix. */
    T_SET(&a, 1, BM_PARAM_PAN, NAN);
    T_SET(&a, 1, BM_PARAM_GAIN, NAN);
    rig_settle(&a);
    const uint32_t p = a.pos;
    rig_run(&a, 256);
    BM_CHECK_EQ_U(rig_bad_samples(a.out[0] + p, 256) + rig_bad_samples(a.out[1] + p, 256), 0);
    BM_CHECK(absmax(a.out[0] + p, 256) > 0.1f);
    rig_close(&a);
    rig_close(&b);
}

BM_TEST_MAIN("mixer",
             BM_CASE(unity_gain_is_bit_exact),
             BM_CASE(gains_are_exact),
             BM_CASE(pan_law_is_constant_power),
             BM_CASE(balance_of_stereo_tracks_and_buses),
             BM_CASE(sends_pre_and_post_fader),
             BM_CASE(buses_sum_their_sends),
             BM_CASE(full_house_64_tracks_8_buses),
             BM_CASE(every_mute_and_solo_combination),
             BM_CASE(solo_rules),
             BM_CASE(ramps_are_linear_and_land_on_target),
             BM_CASE(a_ramp_restarts_from_where_it_is),
             BM_CASE(switches_do_not_click),
             BM_CASE(a_stamped_change_starts_on_its_sample),
             BM_CASE(block_size_does_not_change_the_mix),
             BM_CASE(stamped_changes_late_early_and_too_many),
             BM_CASE(meters_match_the_signal),
             BM_CASE(insert_chains_sit_where_the_graph_says),
             BM_CASE(sources_are_never_written),
             BM_CASE(garbage_and_denormals_become_silence),
             BM_CASE(restarted_ramps_do_not_sink_into_denormals),
             BM_CASE(nothing_leaks_while_strips_fade_in),
             BM_CASE(strips_fade_in_and_out),
             BM_CASE(odd_calls_are_harmless))
