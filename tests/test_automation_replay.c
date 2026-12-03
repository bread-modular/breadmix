/*
 * test_automation_replay.c - a recorded log, replayed through the engine,
 * gives the mix back: the same fader positions in the same blocks and the
 * same output samples, bit for bit.
 *
 * The first pass is a live mix with fader moves while a take records
 * (engine, mixer, capture).  The second plays the same signal as a take and
 * feeds the engine's timed queue from the log the way a player has to: the
 * state at frame 0, then the events.  Playback itself is not linked: this
 * file supplies the one realtime entry point the engine calls.
 */
#include "bm_test.h"
#include "bm_test_util.h"
#include "test_automation_util.h"

#include "breadmix/bm_audio_dummy.h"
#include "breadmix/bm_engine.h"

#define TRACKS  6u
#define RATE    48000u
#define SECONDS 20u
#define SETTLE  2400u              /* frames before the take: the mixer's fade-in is over */

/* ---- the "player" --------------------------------------------------------- */

struct bm_playback {
    uint32_t channel_of_slot[BM_MAX_TRACKS];
};

/* The take is what the first pass recorded: input channel c, from the engine
 * frame at which recording started. */
static bm_frames_t g_rec_start;

void bm_playback_rt_read(bm_playback *pb, bm_playback_block *blk)
{
    (void)pb;
    for (uint32_t s = 0; s < TRACKS; s++) {
        for (uint32_t i = 0; i < blk->nframes; i++)
            blk->bufs[s][0][i] = bm_dummy_sample(BM_DUMMY_SIG_NOISE, 0.25f, RATE, s,
                                                 g_rec_start + blk->take_frame + i);
        blk->filled |= 1ull << s;
    }
    blk->end = false;
}

/* ---- the rig --------------------------------------------------------------- */

typedef struct rig {
    bm_audio_backend    *b;
    bm_engine           *e;
    bm_mixer            *mx;
    bm_automation       *a;
    bm_playback          pb;
    bm_audio_stream_info info;
    uint32_t             frames;         /* delivered so far */
} rig;

static bool push(rig *r, const bm_ctl_msg *m)
{
    return bm_ctlq_push(bm_engine_ctl_queue(r->e), m);
}

static bool step(rig *r, uint32_t blocks)
{
    r->frames += blocks * r->info.block_frames;
    return bm_audio_dummy_step(r->b, blocks) == (int)blocks;
}

static bool transport(rig *r, bm_ctl_type type, uint32_t epoch)
{
    bm_ctl_msg m;
    memset(&m, 0, sizeof m);
    m.frame = BM_FRAME_NOW;
    m.type = (uint16_t)type;
    m.aux = epoch;
    return push(r, &m);
}

static bool rig_open(rig *r, const bm_model *m, uint32_t block, uint32_t capture)
{
    memset(r, 0, sizeof *r);
    bm_dummy_options o;
    memset(&o, 0, sizeof o);
    o.pace = BM_DUMMY_PACE_MANUAL;
    o.signal = BM_DUMMY_SIG_NOISE;
    o.amplitude = 0.25f;
    o.n_devices = 1;
    o.in_channels[0] = TRACKS;
    o.capture_frames = capture;
    r->b = bm_audio_dummy_create(&o);
    r->e = bm_engine_create();
    if (!r->b || !r->e) return false;
    bm_audio_config c;
    memset(&c, 0, sizeof c);
    c.sample_rate = RATE;
    c.block_frames = block;
    c.process = bm_engine_process;
    c.user = r->e;
    if (r->b->vt->open(r->b, &c, &r->info) != BM_OK) return false;
    const bm_mixer_config mc = { RATE, block };
    const bm_automation_config ac = { RATE, 0 };
    r->mx = bm_mixer_create(&mc);
    r->a = bm_automation_create(&ac);
    const bm_engine_modules mods = { r->mx, NULL, &r->pb, r->a };
    if (!r->mx || !r->a || bm_engine_prepare(r->e, &r->info, &mods) != BM_OK) return false;

    bool ok = true;
    for (uint32_t b = 0; b < m->n_buses; b++) {
        bm_ctl_msg x;
        memset(&x, 0, sizeof x);
        x.frame = BM_FRAME_NOW;
        x.type = BM_CTL_BUS_CONFIG;
        x.strip_kind = BM_STRIP_BUS;
        x.strip = m->buses[b].slot;
        x.value.u = 1;
        ok = push(r, &x) && ok;
    }
    for (uint32_t t = 0; t < m->n_tracks; t++) {
        bm_ctl_msg x;
        memset(&x, 0, sizeof x);
        x.frame = BM_FRAME_NOW;
        x.type = BM_CTL_TRACK_CONFIG;
        x.strip = m->tracks[t].slot;
        x.value.u = 1;
        x.aux = t | (uint32_t)BM_NO_INPUT << 16;
        ok = push(r, &x) && ok;
    }
    return ok && r->b->vt->start(r->b) == BM_OK;
}

static void rig_close(rig *r)
{
    if (r->b) r->b->vt->destroy(r->b);
    bm_automation_destroy(r->a);
    bm_mixer_destroy(r->mx);
    bm_engine_destroy(r->e);
}

static uint32_t rnd(uint64_t *s)
{
    *s ^= *s << 13;
    *s ^= *s >> 7;
    *s ^= *s << 17;
    return (uint32_t)(*s >> 32);
}

/* A random move of one automatable parameter, as a message and in the model. */
static bm_ctl_msg random_move(bm_model *m, uint64_t *seed)
{
    const uint32_t what = rnd(seed) % 20;
    const float db = bm_cc_to_db((uint8_t)(rnd(seed) & 0x7F));
    const uint32_t t = rnd(seed) % TRACKS, b = rnd(seed) & 1;
    bm_strip_kind kind = BM_STRIP_TRACK;
    bm_param p = BM_PARAM_GAIN;
    uint32_t at = t, send = 0;
    float v = db;
    if (what < 8) {
        /* a fader */
    } else if (what < 13) {
        p = BM_PARAM_SEND;
        send = m->buses[b].slot;
    } else if (what < 15) {
        p = BM_PARAM_PAN;
        v = (float)(rnd(seed) % 2001) / 1000.0f - 1.0f;
    } else if (what < 16) {
        p = BM_PARAM_MUTE;
        v = (float)(rnd(seed) & 1);
    } else if (what < 17) {
        p = BM_PARAM_SOLO;
        v = (float)(rnd(seed) % 4 == 0);
    } else if (what < 19) {
        kind = BM_STRIP_BUS;
        at = b;
    } else {
        kind = BM_STRIP_MASTER;
        at = 0;
        v = 0.5f * db;
    }
    bm_model_set_param(m, kind, at, p, send, v);
    const uint16_t slot = kind == BM_STRIP_TRACK ? m->tracks[at].slot
                          : kind == BM_STRIP_BUS ? m->buses[at].slot : 0;
    return bm_ctl_param(kind, slot, p, (uint8_t)send, v, BM_ORIGIN_MIDI);
}

/* ---- replay ---------------------------------------------------------------- */

static bool push_event(rig *r, const bm_model *m, const bm_auto_event *e, uint32_t epoch)
{
    bm_ctl_msg x;
    memset(&x, 0, sizeof x);
    x.frame = e->frame;
    x.type = BM_CTL_PARAM;
    x.strip_kind = e->strip_kind;
    x.param = e->param;
    x.origin = BM_ORIGIN_AUTOMATION;
    x.value.f = e->value;
    x.aux = epoch;
    if (e->strip_kind == BM_STRIP_TRACK) x.strip = m->tracks[bm_model_find_track(m, e->strip_id)].slot;
    if (e->strip_kind == BM_STRIP_BUS) x.strip = m->buses[bm_model_find_bus(m, e->strip_id)].slot;
    if (e->param == BM_PARAM_SEND) x.index = (uint8_t)m->buses[bm_model_find_bus(m, e->bus_id)].slot;
    return bm_ctlq_push(bm_engine_timed_queue(r->e), &x);
}

/* Plays the take of `dir` from its start with blocks of `block` frames and
 * compares the output with `live` (the first pass's, from the take's first
 * frame on) once the opening ramps are over. */
static void replay_and_compare(const char *dir, const bm_model *start, const bm_model *end,
                               const float *const live[2], uint32_t frames, uint32_t block)
{
    rig r;
    BM_REQUIRE(rig_open(&r, start, block, SETTLE + frames + 8192));
    for (uint32_t t = 0; t < TRACKS; t++) {
        const bm_ctl_msg x = bm_ctl_param(BM_STRIP_TRACK, start->tracks[t].slot, BM_PARAM_SOURCE, 0,
                                          1.0f, BM_ORIGIN_INTERNAL);
        BM_CHECK(push(&r, &x));
    }
    BM_CHECK(step(&r, (SETTLE + block - 1) / block));

    bm_autolog *log;
    static bm_auto_event st[BM_AUTOLOG_MAX_STATE];
    BM_REQUIRE(bm_autolog_open(&log, dir) == BM_OK);
    const int ns = bm_autolog_seek(log, 0, st, BM_AUTOLOG_MAX_STATE);
    for (int i = 0; i < ns; i++) BM_CHECK(push_event(&r, start, &st[i], 1));
    const uint32_t origin = r.frames;
    BM_CHECK(transport(&r, BM_CTL_TRANSPORT_PLAY, 1));

    /* The log ahead of the engine, the engine's reports behind it. */
    static bm_model replayed;
    replayed = *start;
    bm_auto_event e;
    bool more = bm_autolog_next(log, &e) == BM_OK;
    uint64_t events = 0, late = 0;
    for (uint32_t pos = 0; pos < frames; pos += block) {
        while (more && e.frame < pos + 4 * block) {
            if (!push_event(&r, start, &e, 1)) break;
            events++;
            more = bm_autolog_next(log, &e) == BM_OK;
        }
        BM_CHECK(step(&r, 1));
        bm_ctl_msg ev;
        while (bm_ctlq_pop(bm_engine_event_queue(r.e), &ev)) {
            if (ev.type != BM_EVT_PARAM) continue;
            late += ev.frame != pos;        /* reported in the block it belongs to */
            const int at = ev.strip_kind == BM_STRIP_TRACK ? bm_model_find_track_slot(&replayed, ev.strip)
                           : ev.strip_kind == BM_STRIP_BUS ? bm_model_find_bus_slot(&replayed, ev.strip) : 0;
            bm_model_set_param(&replayed, (bm_strip_kind)ev.strip_kind, (uint32_t)at,
                               (bm_param)ev.param, ev.index, ev.value.f);
        }
    }
    bm_autolog_close(log);
    BM_CHECK_EQ_U(late, 0);
    BM_CHECK_EQ_U(bm_ctlq_dropped(bm_engine_timed_queue(r.e)), 0);

    /* Every fader where the first pass left it. */
    uint64_t wrong = 0;
    for (uint32_t t = 0; t < TRACKS; t++) {
        const bm_track_model *x = &replayed.tracks[t], *y = &end->tracks[t];
        wrong += x->gain_db != y->gain_db || x->pan != y->pan || x->mute != y->mute || x->solo != y->solo;
        for (uint32_t b = 0; b < end->n_buses; b++)
            wrong += x->sends[end->buses[b].slot].level_db != y->sends[end->buses[b].slot].level_db;
    }
    for (uint32_t b = 0; b < end->n_buses; b++)
        wrong += replayed.buses[b].gain_db != end->buses[b].gain_db;
    wrong += replayed.master.gain_db != end->master.gain_db;
    BM_CHECK_EQ_U(wrong, 0);

    /* And every sample, from the end of the opening ramps (20 ms). */
    const uint32_t ramp = 2 * RATE / 50;
    uint64_t differ = 0, loud = 0;
    for (uint32_t c = 0; c < 2; c++) {
        uint32_t have;
        const float *out = bm_audio_dummy_captured(r.b, c, &have);
        BM_REQUIRE(out && have >= origin + frames);
        for (uint32_t i = ramp; i < frames; i++) {
            differ += memcmp(&out[origin + i], &live[c][i], sizeof(float)) != 0;
            loud += live[c][i] != 0.0f;
        }
    }
    printf("   replay with blocks of %u: %llu events, %llu samples compared (%llu not silent), "
           "%llu differ\n", (unsigned)block, (unsigned long long)events,
           (unsigned long long)(2 * (frames - ramp)), (unsigned long long)loud,
           (unsigned long long)differ);
    BM_CHECK_EQ_U(differ, 0);
    BM_CHECK(loud > frames / 2);
    r.b->vt->stop(r.b);
    rig_close(&r);
}

BM_TEST(the_mix_comes_back)
{
    char dir[512];
    BM_REQUIRE(bm_test_tmpdir(dir, sizeof dir, "replay"));
    static bm_model start, now;
    at_model(&start, TRACKS);
    const uint32_t block = 256, frames = SECONDS * RATE / block * block;
    uint64_t seed = 99;

    rig r;
    BM_REQUIRE(rig_open(&r, &start, block, SETTLE + frames + 8192));
    now = start;
    for (int i = 0; i < 40; i++) {                /* not the default state */
        const bm_ctl_msg m = random_move(&now, &seed);
        BM_CHECK(push(&r, &m));
    }
    BM_CHECK(step(&r, 1 + SETTLE / block));
    BM_REQUIRE(bm_automation_start(r.a, dir, &now, k_uuid, 0) == BM_OK);
    BM_CHECK(transport(&r, BM_CTL_TRANSPORT_RECORD, 0));
    g_rec_start = r.frames;
    uint32_t moves = 0;
    for (uint32_t pos = 0; pos < frames; pos += block) {
        for (uint32_t k = rnd(&seed) % 4; k > 0; k--, moves++) {
            const bm_ctl_msg m = random_move(&now, &seed);
            BM_CHECK(push(&r, &m));
        }
        BM_CHECK(step(&r, 1));
        bm_ctl_msg ev;
        while (bm_ctlq_pop(bm_engine_event_queue(r.e), &ev)) {
        }
    }
    BM_CHECK_EQ_I(bm_automation_stop(r.a, frames), BM_OK);
    BM_CHECK_EQ_U(bm_automation_dropped(r.a), 0);
    r.b->vt->stop(r.b);
    float *live[2];
    for (uint32_t c = 0; c < 2; c++) {
        uint32_t have;
        const float *out = bm_audio_dummy_captured(r.b, c, &have);
        live[c] = malloc(frames * sizeof(float));
        BM_REQUIRE(out && live[c] && have >= g_rec_start + frames);
        memcpy(live[c], out + g_rec_start, frames * sizeof(float));
    }
    rig_close(&r);
    printf("   %u s recorded with %u moves\n", (unsigned)SECONDS, (unsigned)moves);

    const float *const l[2] = { live[0], live[1] };
    replay_and_compare(dir, &start, &now, l, frames, 256);
    replay_and_compare(dir, &start, &now, l, frames, 64);
    replay_and_compare(dir, &start, &now, l, frames, 1024);
    free(live[0]);
    free(live[1]);
    bm_test_rmtree(dir);
}

BM_TEST_MAIN("replay", BM_CASE(the_mix_comes_back))
