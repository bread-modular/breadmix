/*
 * test_mixer_sidechain.c - external side-chains in the mixer
 * (BM_CTL_INSERT_KEY, bm_processor_vtbl.process_keyed).
 *
 * A probe processor stands in for a compressor: its "detector" is the key
 * (or its own input), and it turns the audio down by exactly the key's
 * level, so every output sample says which key sample it was given.  The
 * probe also logs, frame by frame, the key it heard and whether it was
 * keyed at all.
 */
#include "bm_test.h"
#include "test_mixer_rig.h"

#include "breadmix/bm_insert.h"

#include <math.h>

#define RATE 48000u
#define CAP  24000u
#define SQRT1_2_F 0.70710678118654752440f

static float absmax(const float *b, uint32_t n)
{
    float m = 0.0f;
    for (uint32_t i = 0; i < n; i++)
        if (fabsf(b[i]) > m) m = fabsf(b[i]);
    return m;
}

/* ---- the probe ---------------------------------------------------------- */

typedef struct probe {
    bm_processor base;
    uint32_t pos;                  /* frames it has processed */
    float    key[2][CAP];          /* the key at each frame (0 when not keyed) */
    uint8_t  keyed[CAP];           /* 1: process_keyed, 0: process */
    uint8_t  key_ch[CAP];
    uint32_t calls_keyed, calls_self;
    bool     same_memory;          /* the key was io */
} probe;

/* The gain the probe gives a frame whose detector reads `level`. */
static float duck(float level)
{
    level = fabsf(level);
    return level >= 1.0f ? 0.0f : 1.0f - level;
}

static void probe_run(probe *p, bm_sample_t *const *io, uint32_t channels,
                      const bm_sample_t *const *det, uint32_t det_ch, bool keyed, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) {
        float lvl = fabsf(det[0][i]);
        if (det_ch > 1 && fabsf(det[1][i]) > lvl) lvl = fabsf(det[1][i]);
        const float g = duck(lvl);
        for (uint32_t c = 0; c < channels; c++) io[c][i] *= g;
        if (p->pos < CAP) {
            p->keyed[p->pos] = keyed ? 1 : 0;
            p->key_ch[p->pos] = (uint8_t)det_ch;
            p->key[0][p->pos] = keyed ? det[0][i] : 0.0f;
            p->key[1][p->pos] = keyed && det_ch > 1 ? det[1][i] : 0.0f;
        }
        p->pos++;
    }
}

static void probe_process(bm_processor *bp, bm_sample_t *const *io, uint32_t channels,
                          uint32_t nframes)
{
    probe *p = (probe *)bp;
    p->calls_self++;
    /* Its own detector: a copy of the input before it is changed. */
    float l[BM_MAX_BLOCK], r[BM_MAX_BLOCK];
    memcpy(l, io[0], nframes * sizeof(float));
    memcpy(r, io[channels > 1 ? 1 : 0], nframes * sizeof(float));
    const bm_sample_t *const det[2] = { l, r };
    probe_run(p, io, channels, det, channels, false, nframes);
}

static void probe_process_keyed(bm_processor *bp, bm_sample_t *const *io, uint32_t channels,
                                const bm_sample_t *const *key, uint32_t key_channels,
                                uint32_t nframes)
{
    probe *p = (probe *)bp;
    p->calls_keyed++;
    for (uint32_t c = 0; c < channels; c++)
        for (uint32_t k = 0; k < key_channels; k++)
            if (key[k] == io[c]) p->same_memory = true;
    probe_run(p, io, channels, key, key_channels, true, nframes);
}

static const bm_processor_vtbl probe_vt = {
    .type = "probe",
    .process = probe_process,
    .process_keyed = probe_process_keyed,
};

static probe *probe_new(void)
{
    probe *p = calloc(1, sizeof *p);
    if (p) p->base.vt = &probe_vt;
    return p;
}

/* A plain gain, with no side-chain input. */
typedef struct plain {
    bm_processor base;
    float mul;
    uint32_t calls;
} plain;

static void plain_process(bm_processor *bp, bm_sample_t *const *io, uint32_t channels,
                          uint32_t nframes)
{
    plain *p = (plain *)bp;
    p->calls++;
    for (uint32_t c = 0; c < channels; c++)
        for (uint32_t i = 0; i < nframes; i++) io[c][i] *= p->mul;
}

static const bm_processor_vtbl plain_vt = { .type = "plain", .process = plain_process };

/* An insert that makes a sound of its own: adds a constant. */
static void tail_process(bm_processor *bp, bm_sample_t *const *io, uint32_t channels,
                         uint32_t nframes)
{
    plain *p = (plain *)bp;
    for (uint32_t c = 0; c < channels; c++)
        for (uint32_t i = 0; i < nframes; i++) io[c][i] += p->mul;
}

static const bm_processor_vtbl tail_vt = { .type = "tail", .process = tail_process };

/* ---- messages ----------------------------------------------------------- */

static void *ins_set(rig *r, bm_strip_kind kind, uint16_t strip, uint8_t slot, void *p)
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

static void ins_key(rig *r, bm_strip_kind kind, uint16_t strip, uint8_t slot, uint32_t key)
{
    bm_ctl_msg m;
    memset(&m, 0, sizeof m);
    m.frame = BM_FRAME_NOW;
    m.type = BM_CTL_INSERT_KEY;
    m.strip_kind = (uint8_t)kind;
    m.strip = strip;
    m.index = slot;
    m.value.u = key;
    BM_CHECK(bm_mixer_rt_apply(r->m, &m) == NULL);
}

static void ins_bypass(rig *r, bm_strip_kind kind, uint16_t strip, uint8_t slot, bool on)
{
    bm_ctl_msg m;
    memset(&m, 0, sizeof m);
    m.frame = BM_FRAME_NOW;
    m.type = BM_CTL_INSERT_BYPASS;
    m.strip_kind = (uint8_t)kind;
    m.strip = strip;
    m.index = slot;
    m.value.u = on ? 1u : 0u;
    bm_mixer_rt_apply(r->m, &m);
}

/* A bus slot switched on as a group (BM_BUS_CONFIG_GROUP), and a track's
 * main output to it. */
static void rig_group(rig *r, uint16_t slot)
{
    bm_ctl_msg m;
    memset(&m, 0, sizeof m);
    m.frame = BM_FRAME_NOW;
    m.type = BM_CTL_BUS_CONFIG;
    m.strip_kind = BM_STRIP_BUS;
    m.strip = slot;
    m.value.u = BM_BUS_CONFIG_GROUP;
    bm_mixer_rt_apply(r->m, &m);
}

static void rig_output(rig *r, uint16_t track, uint32_t group_slot)
{
    bm_ctl_msg m;
    memset(&m, 0, sizeof m);
    m.frame = BM_FRAME_NOW;
    m.type = BM_CTL_TRACK_OUTPUT;
    m.strip_kind = BM_STRIP_TRACK;
    m.strip = track;
    m.value.u = group_slot;
    bm_mixer_rt_apply(r->m, &m);
}

/* A kick: a short burst at 1.0 every `period` frames, else silence. */
static void kick(rig *r, uint32_t slot, uint32_t ch, uint32_t period, uint32_t len, float amp)
{
    float *b = rig_buf(r, slot, ch);
    for (uint32_t i = 0; i < r->cap; i++) b[i] = (i % period) < len ? amp : 0.0f;
}

/* A noise source in [-amp, amp]. */
static void noise(rig *r, uint32_t slot, uint32_t ch, float amp, uint32_t seed)
{
    float *b = rig_buf(r, slot, ch);
    uint32_t s = seed;
    for (uint32_t i = 0; i < r->cap; i++) b[i] = rig_randf(&s, -amp, amp);
}

/* ---- tests ---------------------------------------------------------------- */

/*
 * The request: a compressor on the master keyed by the kick.  The kick is
 * not routed anywhere (to_master off, fader at -60, muted): the master
 * still ducks by it, and not one sample of it is heard.
 */
BM_TEST(the_master_ducks_by_a_track_it_never_hears)
{
    rig r;
    BM_REQUIRE(rig_open(&r, RATE, 256, CAP));
    probe *p = probe_new();
    BM_REQUIRE(p);

    rig_track(&r, 0, 1);                       /* kick */
    rig_track(&r, 1, 1);                       /* pad */
    T_SET(&r, 0, BM_PARAM_TO_MASTER, 0.0f);
    T_SET(&r, 0, BM_PARAM_GAIN, BM_GAIN_MIN_DB);
    T_SET(&r, 0, BM_PARAM_MUTE, 1.0f);
    T_SET(&r, 1, BM_PARAM_PAN, -1.0f);         /* pad: left only, exactly 1 */
    kick(&r, 0, 0, 1000, 100, 0.75f);
    rig_dc(&r, 1, 0, 0.5f);
    BM_CHECK(ins_set(&r, BM_STRIP_MASTER, 0, 0, p) == NULL);
    ins_key(&r, BM_STRIP_MASTER, 0, 0, 0);
    BM_CHECK(rig_settle(&r) != UINT32_MAX);

    const uint32_t from = r.pos;
    rig_run(&r, 8000);
    uint32_t wrong = 0, leak = 0, unkeyed = 0;
    for (uint32_t f = from; f < from + 8000; f++) {
        const float k = r.src[0][0][f];
        const float want = 0.5f * duck(k);
        if (r.out[0][f] != want) wrong++;
        if (r.out[1][f] != 0.0f) leak++;              /* the pad is hard left */
        if (!p->keyed[f] || p->key[0][f] != k || p->key_ch[f] != 1) unkeyed++;
    }
    BM_CHECK_EQ_U(wrong, 0);
    BM_CHECK_EQ_U(leak, 0);
    BM_CHECK_EQ_U(unkeyed, 0);
    BM_CHECK(!p->same_memory);
    /* It really ducked: 0.5 x 0.25 during a hit. */
    BM_CHECK(r.out[0][from + (1000 - from % 1000) % 1000 + 50] == 0.125f);

    /* The pad gone silent: the master is silent, hits or not.  The kick
     * reaches the detector only. */
    T_SET(&r, 1, BM_PARAM_MUTE, 1.0f);
    rig_settle(&r);
    const uint32_t q = r.pos;
    rig_run(&r, 4000);
    BM_CHECK(absmax(r.out[0] + q, 4000) == 0.0f);
    BM_CHECK(absmax(r.out[1] + q, 4000) == 0.0f);

    BM_CHECK(ins_set(&r, BM_STRIP_MASTER, 0, 0, NULL) == p);
    free(p);
    rig_close(&r);
}

/* The key is the track after its own inserts and before its mute, fader
 * and pan; a stereo track gives two channels. */
BM_TEST(the_key_is_taken_after_the_tracks_inserts)
{
    rig r;
    BM_REQUIRE(rig_open(&r, RATE, 128, CAP));
    probe *p = probe_new();
    plain half = { { &plain_vt }, 0.5f, 0 };
    BM_REQUIRE(p);

    rig_track(&r, 5, 2);
    noise(&r, 5, 0, 0.9f, 7);
    noise(&r, 5, 1, 0.9f, 8);
    T_SET(&r, 5, BM_PARAM_GAIN, -20.0f);
    T_SET(&r, 5, BM_PARAM_PAN, 0.7f);
    T_SET(&r, 5, BM_PARAM_MUTE, 1.0f);
    BM_CHECK(ins_set(&r, BM_STRIP_TRACK, 5, 1, &half) == NULL);
    BM_CHECK(ins_set(&r, BM_STRIP_MASTER, 0, 3, p) == NULL);
    ins_key(&r, BM_STRIP_MASTER, 0, 3, 5);
    rig_settle(&r);
    const uint32_t from = r.pos;
    rig_run(&r, 3000);
    uint32_t wrong = 0;
    for (uint32_t f = from; f < from + 3000; f++)
        if (p->key_ch[f] != 2 || p->key[0][f] != 0.5f * r.src[5][0][f] ||
            p->key[1][f] != 0.5f * r.src[5][1][f])
            wrong++;
    BM_CHECK_EQ_U(wrong, 0);
    /* Muted, it is not heard; the master only ducks silence. */
    BM_CHECK(absmax(r.out[0] + from, 3000) == 0.0f);

    /* Now mono: one channel of key.  (bm_app gives a track that changes
     * between mono and stereo new processors, after the change.) */
    rig_track(&r, 5, 1);
    BM_CHECK(ins_set(&r, BM_STRIP_TRACK, 5, 1, &half) == &half);
    rig_run(&r, 256);
    const uint32_t g = r.pos;
    rig_run(&r, 500);
    wrong = 0;
    for (uint32_t f = g; f < g + 500; f++)
        if (p->key_ch[f] != 1 || p->key[0][f] != 0.5f * r.src[5][0][f]) wrong++;
    BM_CHECK_EQ_U(wrong, 0);

    ins_set(&r, BM_STRIP_TRACK, 5, 1, NULL);
    ins_set(&r, BM_STRIP_MASTER, 0, 3, NULL);
    free(p);
    rig_close(&r);
}

/*
 * A group (bus) compressor keyed by the kick.  Only the sends reach the
 * bus, the bus reaches the master once, and the kick, sent nowhere, is in
 * none of it.
 */
BM_TEST(a_bus_ducks_once_and_the_key_stays_out)
{
    rig r;
    BM_REQUIRE(rig_open(&r, RATE, 256, CAP));
    probe *p = probe_new();
    BM_REQUIRE(p);
    rig_bus(&r, 0, true);
    rig_bus(&r, 1, true);
    rig_track(&r, 0, 1);                        /* kick: direct to the master only */
    rig_track(&r, 2, 2);                        /* pads: to bus 1 only */
    rig_track(&r, 3, 2);
    for (uint16_t t = 2; t <= 3; t++) {
        T_SET(&r, t, BM_PARAM_TO_MASTER, 0.0f);
        T_SEND(&r, t, 1, 0.0f);
    }
    kick(&r, 0, 0, 700, 60, 0.6f);
    noise(&r, 2, 0, 0.3f, 1);
    noise(&r, 2, 1, 0.3f, 2);
    noise(&r, 3, 0, 0.2f, 3);
    noise(&r, 3, 1, 0.2f, 4);
    BM_CHECK(ins_set(&r, BM_STRIP_BUS, 1, 2, p) == NULL);
    ins_key(&r, BM_STRIP_BUS, 1, 2, 0);
    rig_settle(&r);

    const uint32_t from = r.pos;
    rig_run(&r, 10000);
    const float kick_l = SQRT1_2_F;     /* the kick, centre, constant power */
    uint32_t wrong = 0, worst_at = 0;
    float worst = 0.0f;
    for (uint32_t f = from; f < from + 10000; f++) {
        const float k = r.src[0][0][f];
        const float g = duck(k);
        for (uint32_t s = 0; s < 2; s++) {
            const float bus = (r.src[2][s][f] + r.src[3][s][f]) * g;
            const float want = bus + k * kick_l;
            const float err = fabsf(r.out[s][f] - want);
            if (err > worst) {
                worst = err;
                worst_at = f;
            }
            if (err > 1e-6f) wrong++;
        }
    }
    BM_CHECK_EQ_U(wrong, 0);
    if (wrong) fprintf(stderr, "    worst %g at %u\n", (double)worst, worst_at);

    /* Kick muted: the master is exactly the ducked bus, no trace of the kick. */
    T_SET(&r, 0, BM_PARAM_MUTE, 1.0f);
    rig_settle(&r);
    const uint32_t q = r.pos;
    rig_run(&r, 5000);
    wrong = 0;
    uint32_t ducked = 0;
    for (uint32_t f = q; f < q + 5000; f++) {
        const float g = duck(r.src[0][0][f]);
        if (g < 1.0f) ducked++;
        for (uint32_t s = 0; s < 2; s++)
            if (fabsf(r.out[s][f] - (r.src[2][s][f] + r.src[3][s][f]) * g) > 1e-6f) wrong++;
    }
    BM_CHECK_EQ_U(wrong, 0);
    BM_CHECK(ducked > 0);
    /* The other bus heard nothing (no send, no key). */
    bm_meter_snapshot snap;
    bm_mixer_rt_collect_meters(r.m, &snap);
    BM_CHECK(snap.bus_out[0][0] == 0.0f && snap.bus_out[0][1] == 0.0f);

    ins_set(&r, BM_STRIP_BUS, 1, 2, NULL);
    free(p);
    rig_close(&r);
}

/* The output does not depend on the block size or on where stamped
 * changes cut the blocks: the key and the audio are the same frames. */
static void run_keyed(uint32_t block, float *out_l, float *out_r, probe *p, bool stamps)
{
    rig r;
    if (!rig_open(&r, RATE, block, CAP)) return;
    rig_bus(&r, 0, true);
    rig_track(&r, 0, 1);
    rig_track(&r, 1, 2);
    noise(&r, 0, 0, 0.8f, 11);
    noise(&r, 1, 0, 0.5f, 12);
    noise(&r, 1, 1, 0.5f, 13);
    T_SET(&r, 0, BM_PARAM_TO_MASTER, 0.0f);
    T_SEND(&r, 1, 0, -3.0f);
    ins_set(&r, BM_STRIP_BUS, 0, 0, p);
    ins_key(&r, BM_STRIP_BUS, 0, 0, 0);
    if (stamps) {
        uint32_t s = 99;
        for (uint32_t i = 0; i < 40; i++)
            rig_set_at(&r, 500 + i * 397 + (rig_rand(&s) % 50), BM_STRIP_TRACK, 1,
                       BM_PARAM_GAIN, 0, rig_randf(&s, -12.0f, 0.0f));
    }
    rig_run(&r, CAP);
    memcpy(out_l, r.out[0], CAP * sizeof(float));
    memcpy(out_r, r.out[1], CAP * sizeof(float));
    ins_set(&r, BM_STRIP_BUS, 0, 0, NULL);
    rig_close(&r);
}

BM_TEST(block_size_and_stamped_changes_do_not_move_the_key)
{
    static float ref[2][CAP], got[2][CAP];
    const uint32_t blocks[] = { 1, 7, 64, 256, 1000, 4096 };
    for (int stamps = 0; stamps <= 1; stamps++) {
        probe *p0 = probe_new();
        BM_REQUIRE(p0);
        run_keyed(256, ref[0], ref[1], p0, stamps);
        BM_CHECK_EQ_U(p0->pos, CAP);
        BM_CHECK(absmax(ref[0], CAP) > 0.1f);
        for (size_t b = 0; b < sizeof blocks / sizeof blocks[0]; b++) {
            probe *p = probe_new();
            BM_REQUIRE(p);
            run_keyed(blocks[b], got[0], got[1], p, stamps);
            const bool same_out = memcmp(got[0], ref[0], sizeof ref[0]) == 0 &&
                                  memcmp(got[1], ref[1], sizeof ref[1]) == 0;
            const bool same_key = memcmp(p->key[0], p0->key[0], sizeof p->key[0]) == 0;
            BM_CHECK(same_out);
            BM_CHECK(same_key);
            if (!same_out || !same_key)
                fprintf(stderr, "    block %u, stamps %d\n", blocks[b], stamps);
            free(p);
        }
        /* And the key is the kick itself, frame for frame. */
        rig r;
        BM_REQUIRE(rig_open(&r, RATE, 256, CAP));
        noise(&r, 0, 0, 0.8f, 11);
        BM_CHECK(memcmp(p0->key[0], r.src[0][0], CAP * sizeof(float)) == 0);
        rig_close(&r);
        free(p0);
    }
}

/* Off is self; a key that has gone is silence; a new processor starts
 * self-keyed; a key can move from one track to another. */
BM_TEST(self_silent_and_moving_keys)
{
    rig r;
    BM_REQUIRE(rig_open(&r, RATE, 64, CAP));
    probe *p = probe_new();
    BM_REQUIRE(p);
    rig_track(&r, 0, 1);
    rig_track(&r, 1, 1);
    rig_track(&r, 2, 1);
    rig_dc(&r, 0, 0, 0.25f);                    /* key a */
    rig_dc(&r, 1, 0, 0.5f);                     /* key b */
    rig_dc(&r, 2, 0, 0.125f);                   /* the music */
    T_SET(&r, 0, BM_PARAM_TO_MASTER, 0.0f);
    T_SET(&r, 1, BM_PARAM_TO_MASTER, 0.0f);
    T_SET(&r, 2, BM_PARAM_PAN, -1.0f);
    ins_set(&r, BM_STRIP_MASTER, 0, 1, p);
    rig_settle(&r);

    /* Never keyed: it listens to itself. */
    uint32_t f = r.pos;
    rig_run(&r, 64);
    BM_CHECK(p->keyed[f] == 0 && p->calls_keyed == 0);
    BM_CHECK(r.out[0][f] == 0.125f * duck(0.125f));

    ins_key(&r, BM_STRIP_MASTER, 0, 1, 0);
    f = r.pos;
    rig_run(&r, 64);
    BM_CHECK(p->keyed[f] == 1 && p->key[0][f] == 0.25f);
    BM_CHECK(r.out[0][f] == 0.125f * duck(0.25f));

    /* Moved to track 1: track 0 keys nothing any more. */
    ins_key(&r, BM_STRIP_MASTER, 0, 1, 1);
    f = r.pos;
    rig_run(&r, 64);
    BM_CHECK(p->key[0][f] == 0.5f && p->key[0][f + 63] == 0.5f);

    /* The switch off: itself again. */
    ins_key(&r, BM_STRIP_MASTER, 0, 1, BM_KEY_SELF);
    f = r.pos;
    rig_run(&r, 64);
    BM_CHECK(p->keyed[f] == 0);
    BM_CHECK(r.out[0][f] == 0.125f * duck(0.125f));

    /* Its track gone: silence, so no ducking at all (not itself). */
    ins_key(&r, BM_STRIP_MASTER, 0, 1, BM_KEY_SILENT);
    f = r.pos;
    rig_run(&r, 64);
    BM_CHECK(p->keyed[f] == 1 && p->key[0][f] == 0.0f);
    BM_CHECK(r.out[0][f] == 0.125f);

    /* Keyed by a slot whose track is switched off: silence too, and its
     * key comes back when a track is switched on there. */
    ins_key(&r, BM_STRIP_MASTER, 0, 1, 1);
    rig_track(&r, 1, 0);
    rig_run(&r, 2048);
    f = r.pos;
    rig_run(&r, 64);
    BM_CHECK(p->keyed[f] == 1 && p->key[0][f] == 0.0f && p->key[0][f + 63] == 0.0f);
    BM_CHECK(r.out[0][f] == 0.125f);
    rig_track(&r, 1, 1);
    f = r.pos;
    rig_run(&r, 64);
    BM_CHECK(p->key[0][f] == 0.5f);

    /* A source that is silent with no insert to make a sound: silence. */
    float *const kept = r.src[1][0];
    r.src[1][0] = NULL;
    f = r.pos;
    rig_run(&r, 64);
    BM_CHECK(p->keyed[f] == 1 && p->key[0][f] == 0.0f);
    /* ... but an insert's own sound is part of the key. */
    plain tail = { { &tail_vt }, 0.375f, 0 };
    ins_set(&r, BM_STRIP_TRACK, 1, 0, &tail);
    f = r.pos;
    rig_run(&r, 64);
    BM_CHECK(p->key[0][f] == 0.375f);
    ins_set(&r, BM_STRIP_TRACK, 1, 0, NULL);
    r.src[1][0] = kept;                        /* rig_close frees it */

    /* A new processor in the slot starts by listening to itself. */
    probe *p2 = probe_new();
    BM_REQUIRE(p2);
    BM_CHECK(ins_set(&r, BM_STRIP_MASTER, 0, 1, p2) == p);
    f = r.pos;
    rig_run(&r, 64);
    BM_CHECK(p2->calls_keyed == 0 && p2->calls_self > 0);

    /* Bypassed, it is not run at all; back, it is keyed again. */
    ins_key(&r, BM_STRIP_MASTER, 0, 1, 0);
    ins_bypass(&r, BM_STRIP_MASTER, 0, 1, true);
    const uint32_t calls = p2->calls_keyed;
    rig_run(&r, 64);
    BM_CHECK_EQ_U(p2->calls_keyed, calls);
    ins_bypass(&r, BM_STRIP_MASTER, 0, 1, false);
    rig_run(&r, 64);
    BM_CHECK(p2->calls_keyed > calls);

    ins_set(&r, BM_STRIP_MASTER, 0, 1, NULL);
    free(p);
    free(p2);
    rig_close(&r);
}

/* One track can key several slots, and several tracks several slots. */
BM_TEST(several_keys_at_once)
{
    rig r;
    BM_REQUIRE(rig_open(&r, RATE, 256, CAP));
    probe *pr[4];
    for (int i = 0; i < 4; i++) {
        pr[i] = probe_new();
        BM_REQUIRE(pr[i]);
    }
    for (uint16_t k = 0; k < BM_MAX_BUSES; k++) rig_bus(&r, k, true);
    rig_track(&r, 10, 1);
    rig_track(&r, 63, 2);
    noise(&r, 10, 0, 0.5f, 21);
    noise(&r, 63, 0, 0.5f, 22);
    noise(&r, 63, 1, 0.5f, 23);
    ins_set(&r, BM_STRIP_BUS, 7, 3, pr[0]);
    ins_set(&r, BM_STRIP_BUS, 0, 0, pr[1]);
    ins_set(&r, BM_STRIP_MASTER, 0, 0, pr[2]);
    ins_set(&r, BM_STRIP_MASTER, 0, 3, pr[3]);
    ins_key(&r, BM_STRIP_BUS, 7, 3, 10);
    ins_key(&r, BM_STRIP_BUS, 0, 0, 63);
    ins_key(&r, BM_STRIP_MASTER, 0, 0, 10);
    ins_key(&r, BM_STRIP_MASTER, 0, 3, 63);
    const uint32_t from = r.pos;
    rig_run(&r, 2000);
    uint32_t wrong = 0;
    for (uint32_t f = from; f < from + 2000; f++) {
        if (pr[0]->key[0][f] != r.src[10][0][f] || pr[2]->key[0][f] != r.src[10][0][f]) wrong++;
        for (int i = 1; i < 4; i += 2)
            if (pr[i]->key[0][f] != r.src[63][0][f] || pr[i]->key[1][f] != r.src[63][1][f])
                wrong++;
    }
    BM_CHECK_EQ_U(wrong, 0);
    ins_set(&r, BM_STRIP_BUS, 7, 3, NULL);
    ins_set(&r, BM_STRIP_BUS, 0, 0, NULL);
    ins_set(&r, BM_STRIP_MASTER, 0, 0, NULL);
    ins_set(&r, BM_STRIP_MASTER, 0, 3, NULL);
    for (int i = 0; i < 4; i++) free(pr[i]);
    rig_close(&r);
}

/* What cannot be keyed is left alone, and a processor with no side-chain
 * input just goes on listening to itself. */
BM_TEST(track_and_bus_keys_hear_their_taps_in_either_track_order)
{
    for (uint16_t source = 0; source < 2; source++) {
        const uint16_t target = 1 - source;
        rig r;
        BM_REQUIRE(rig_open(&r, RATE, 127, CAP));
        probe *pre = probe_new(), *post = probe_new();
        plain half = { { &plain_vt }, 0.5f, 0 };
        BM_REQUIRE(pre && post);
        rig_track(&r, source, 2);
        rig_track(&r, target, 1);
        rig_bus(&r, 0, true);
        noise(&r, source, 0, 0.5f, 27);
        noise(&r, source, 1, 0.7f, 28);
        rig_dc(&r, target, 0, 0.25f);
        T_SET(&r, source, BM_PARAM_MUTE, 1.0f);
        T_SET(&r, source, BM_PARAM_TRIM, -6.0f);
        ins_set(&r, BM_STRIP_TRACK, source, 0, &half);
        ins_set(&r, BM_STRIP_TRACK, target, 0, pre);
        ins_set(&r, BM_STRIP_BUS, 0, 0, post);
        ins_key(&r, BM_STRIP_TRACK, target, 0, source);
        ins_key(&r, BM_STRIP_BUS, 0, 0, source);
        rig_settle(&r);
        const uint32_t from = r.pos;
        rig_run(&r, 1001);
        uint32_t wrong = 0;
        for (uint32_t f = from; f < r.pos; f++) {
            if (!pre->keyed[f] || !post->keyed[f] || pre->key_ch[f] != 2 || post->key_ch[f] != 2) wrong++;
            for (uint32_t c = 0; c < 2; c++)
                if (fabsf(pre->key[c][f] - r.src[source][c][f] * powf(10.0f, -6.0f / 20.0f)) > 1e-6f ||
                    post->key[c][f] != pre->key[c][f] * 0.5f) wrong++;
        }
        BM_CHECK_EQ_U(wrong, 0);
        BM_CHECK(!pre->same_memory && !post->same_memory);
        BM_CHECK_EQ_U(pre->pos, r.pos);
        BM_CHECK_EQ_U(half.calls, pre->calls_keyed);
        ins_key(&r, BM_STRIP_TRACK, target, 0, BM_KEY_SELF);
        rig_run(&r, 127);
        BM_CHECK(!pre->keyed[r.pos - 1] && post->keyed[r.pos - 1]);
        ins_set(&r, BM_STRIP_TRACK, source, 0, NULL);
        ins_set(&r, BM_STRIP_TRACK, target, 0, NULL);
        ins_set(&r, BM_STRIP_BUS, 0, 0, NULL);
        free(pre); free(post);
        rig_close(&r);
    }
}

BM_TEST(odd_keys_are_ignored)
{
    rig r;
    BM_REQUIRE(rig_open(&r, RATE, 64, CAP));
    plain g = { { &plain_vt }, 0.5f, 0 };
    rig_track(&r, 0, 1);
    rig_track(&r, 1, 1);
    rig_dc(&r, 0, 0, 1.0f);
    rig_dc(&r, 1, 0, 0.5f);
    T_SET(&r, 0, BM_PARAM_PAN, -1.0f);
    T_SET(&r, 1, BM_PARAM_TO_MASTER, 0.0f);

    /* No side-chain input: the key changes nothing. */
    ins_set(&r, BM_STRIP_MASTER, 0, 0, &g);
    ins_key(&r, BM_STRIP_MASTER, 0, 0, 1);
    rig_settle(&r);
    const uint32_t f = r.pos;
    rig_run(&r, 64);
    BM_CHECK(r.out[0][f] == 0.5f);
    BM_CHECK(g.calls > 0);

    /* Out of range: nothing happens, nothing breaks. */
    ins_key(&r, BM_STRIP_MASTER, 0, BM_MAX_INSERTS, 1);
    ins_key(&r, BM_STRIP_BUS, BM_MAX_BUSES, 0, 1);
    ins_key(&r, (bm_strip_kind)9, 0, 0, 1);
    ins_key(&r, BM_STRIP_MASTER, 0, 0, BM_MAX_TRACKS);
    ins_key(&r, BM_STRIP_MASTER, 0, 0, 0xFFFFu);
    rig_run(&r, 64);
    BM_CHECK(r.out[0][r.pos - 1] == 0.5f);
    BM_CHECK(ins_set(&r, BM_STRIP_MASTER, 0, 0, NULL) == &g);
    BM_CHECK(bm_mixer_rt_settled(r.m));
    rig_close(&r);
}

/*
 * A group track's compressor keyed by the kick.  The kick is a member of
 * another group (the drums) and the music a member of this one: each
 * member reaches the master once, through its group only; the key is the
 * kick before its fader, whatever group it is in.
 */
BM_TEST(a_group_ducks_by_a_member_of_another_group)
{
    rig r;
    BM_REQUIRE(rig_open(&r, RATE, 128, CAP));
    probe *p = probe_new();
    BM_REQUIRE(p);
    rig_group(&r, 4);                          /* the drums */
    rig_group(&r, 5);                          /* the music */
    rig_track(&r, 0, 1);                       /* kick, in the drums */
    rig_track(&r, 1, 2);                       /* keys, in the music */
    rig_output(&r, 0, 4);
    rig_output(&r, 1, 5);
    T_SET(&r, 0, BM_PARAM_PAN, -1.0f);         /* the kick: left only, exactly */
    T_SET(&r, 0, BM_PARAM_GAIN, -6.0f);
    kick(&r, 0, 0, 900, 90, 0.5f);
    noise(&r, 1, 0, 0.25f, 31);
    noise(&r, 1, 1, 0.25f, 32);
    BM_CHECK(ins_set(&r, BM_STRIP_BUS, 5, 0, p) == NULL);
    ins_key(&r, BM_STRIP_BUS, 5, 0, 0);
    BM_REQUIRE(rig_settle(&r) != UINT32_MAX);

    const float g6 = bm_db_to_gain(-6.0f);
    const uint32_t from = r.pos;
    rig_run(&r, 9000);
    uint32_t wrong = 0, ducked = 0;
    for (uint32_t f = from; f < from + 9000; f++) {
        const float k = r.src[0][0][f];
        const float g = duck(k);                 /* the key: before the fader */
        if (g < 1.0f) ducked++;
        if (p->key[0][f] != k) wrong++;
        /* left: the kick once (through the drums), the music once, ducked */
        const float want_l = k * g6 + r.src[1][0][f] * g;
        const float want_r = r.src[1][1][f] * g;
        if (fabsf(r.out[0][f] - want_l) > 1e-6f || fabsf(r.out[1][f] - want_r) > 1e-6f) wrong++;
    }
    BM_CHECK_EQ_U(wrong, 0);
    BM_CHECK(ducked > 0);

    /* The kick moved into the music group: the key does not change. */
    rig_output(&r, 0, 5);
    rig_run(&r, 2048);
    const uint32_t q = r.pos;
    rig_run(&r, 2000);
    wrong = 0;
    for (uint32_t f = q; f < q + 2000; f++) wrong += p->key[0][f] != r.src[0][0][f];
    BM_CHECK_EQ_U(wrong, 0);

    ins_set(&r, BM_STRIP_BUS, 5, 0, NULL);
    free(p);
    rig_close(&r);
}

BM_TEST_MAIN("mixer_sidechain",
             BM_CASE(the_master_ducks_by_a_track_it_never_hears),
             BM_CASE(the_key_is_taken_after_the_tracks_inserts),
             BM_CASE(track_and_bus_keys_hear_their_taps_in_either_track_order),
             BM_CASE(a_bus_ducks_once_and_the_key_stays_out),
             BM_CASE(a_group_ducks_by_a_member_of_another_group),
             BM_CASE(block_size_and_stamped_changes_do_not_move_the_key),
             BM_CASE(self_silent_and_moving_keys),
             BM_CASE(several_keys_at_once),
             BM_CASE(odd_keys_are_ignored))
