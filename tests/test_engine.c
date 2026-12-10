/*
 * Unit tests for the realtime engine (bm_engine.h).
 *
 * The engine is glue: what matters is WHAT it hands to the modules and in
 * which order.  So this file defines its own versions of the six realtime
 * entry points the engine calls (bm_mixer_rt_*, bm_recorder_rt_write,
 * bm_playback_rt_read, bm_automation_rt_capture).  The linker then takes
 * these "spies" instead of the library's implementations.  That works as
 * long as this file calls nothing else from the mixer, recorder, playback
 * or automation modules, so do not add such calls here: test the modules
 * themselves in their own test files.
 */
#include "bm_test.h"

#include "breadmix/bm_audio_dummy.h"
#include "breadmix/bm_engine.h"
#include "breadmix/bm_platform.h"

#include <stdatomic.h>
#include <stdlib.h>

#define BLOCK 64u
#define RATE  48000u

/* ---- the spies ---------------------------------------------------------- */

typedef struct spy_state {
    /* mixer */
    atomic_uint_fast32_t applied;          /* every message */
    uint32_t    param_msgs;
    bm_ctl_msg  last_param;
    float       has[3][BM_MAX_TRACKS][16]; /* what the mixer was given last: kind, slot, */
                                           /* parameter (8 + bus for a send)             */
    uint32_t    blocks;
    uint32_t    bad_source;                /* a track_in that is not what it should be */
    int         expect[BM_MAX_TRACKS][2];  /* -1 NULL, >=0 live input channel, -2 take, */
                                           /* -3 take, perhaps fading in or out         */
    bool        check_sources;
    void       *retire_next;               /* returned for the next INSERT_SET */
    uint32_t    meter_calls;
    /* recorder */
    uint32_t    rec_calls;
    bm_frames_t rec_next_frame;
    uint32_t    rec_bad;
    uint32_t    rec_chans;
    int         rec_expect_in[8];          /* live input per take channel, -1 = NULL */
    uint32_t    rec_refuse;                /* refuse this many calls */
    /* automation */
    uint32_t    auto_calls;
    bm_frames_t auto_frame[16];
    bm_ctl_msg  auto_msg[16];
    /* playback */
    uint32_t    play_calls;
    bm_frames_t play_next_frame;
    uint32_t    play_bad;
    uint64_t    play_mask;
    bm_frames_t play_length;
    /* the source the mixer was handed for one track channel, sample by sample */
    int         cap_slot;                  /* -1 = none */
    uint32_t    cap_n;
    bool        cap_null[64];              /* per block: it was NULL */
    float       cap[64 * BLOCK];
    /* the block being processed, noted by the test's wrapper */
    const bm_audio_block *blk;
    bm_frames_t blk_frame;                 /* its frame; stays after the block */
} spy_state;

static spy_state spy;

static float take_value(uint32_t slot, uint32_t ch)
{
    return 0.125f * (float)(slot + 1) + 0.01f * (float)ch;
}

/* 1/64 and 1/1024 steps: sums of them and of 0.5 are exact in a float. */
static float bus_mark(uint32_t slot, uint32_t ch)
{
    return 0.015625f * (float)(slot + 1) + 0.0009765625f * (float)ch;
}

/* ... and every further output of the master. */
static float master_mark(uint32_t j, uint32_t ch)
{
    return 1024.0f * (float)(1 + 2 * j + ch);
}

void *bm_mixer_rt_apply(bm_mixer *m, const bm_ctl_msg *msg)
{
    (void)m;
    atomic_fetch_add(&spy.applied, 1);
    if (msg->type == BM_CTL_PARAM) {
        spy.param_msgs++;
        spy.last_param = *msg;
        if (msg->strip_kind < 3 && msg->strip < BM_MAX_TRACKS && msg->param < 8)
            spy.has[msg->strip_kind][msg->strip]
                   [msg->param == BM_PARAM_SEND ? 8 + msg->index : msg->param] = msg->value.f;
    }
    if (msg->type == BM_CTL_INSERT_SET) {
        void *old = spy.retire_next;
        spy.retire_next = NULL;
        return old;
    }
    return NULL;
}

void bm_mixer_rt_process(bm_mixer *m, const bm_mix_io *io)
{
    (void)m;
    spy.blocks++;
    if (spy.check_sources && spy.blk) {
        for (uint32_t s = 0; s < BM_MAX_TRACKS; s++)
            for (uint32_t c = 0; c < 2; c++) {
                const bm_sample_t *src = io->track_in[s][c];
                int want = spy.expect[s][c];
                bool ok;
                if (want == -1) ok = src == NULL;
                else if (want == -2) ok = src && src[0] == take_value(s, c) && src[io->nframes - 1] == take_value(s, c);
                else if (want == -3) ok = src && src[0] > 0.0f && src[0] <= take_value(s, c) &&
                                          src[io->nframes - 1] > 0.0f &&
                                          src[io->nframes - 1] <= take_value(s, c);
                else ok = src == spy.blk->in[want];
                if (!ok) spy.bad_source++;
            }
        if (io->frame != spy.blk->frame || io->nframes != spy.blk->nframes) spy.bad_source++;
    }
    if (spy.cap_slot >= 0 && spy.cap_n + io->nframes <= 64 * BLOCK) {
        const bm_sample_t *src = io->track_in[spy.cap_slot][0];
        spy.cap_null[spy.cap_n / BLOCK] = src == NULL;
        for (uint32_t i = 0; i < io->nframes; i++) spy.cap[spy.cap_n + i] = src ? src[i] : 0.0f;
        spy.cap_n += io->nframes;
    }
    for (uint32_t i = 0; i < io->nframes; i++) {
        if (io->out_left) io->out_left[i] = 0.5f;
        if (io->out_right) io->out_right[i] = 0.25f;
    }
    /* Every direct out it is handed gets a mark of its own, on top; and so
     * does every further output of the master. */
    for (uint32_t j = 0; j < BM_STRIP_OUTPUTS; j++)
        for (uint32_t c = 0; c < 2; c++) {
            for (uint32_t k = 0; k < BM_MAX_BUSES; k++)
                if (io->bus_out[k][j][c])
                    for (uint32_t i = 0; i < io->nframes; i++)
                        io->bus_out[k][j][c][i] += bus_mark(k, c) * (float)(j + 1);
            if (io->master_out[j][c])
                for (uint32_t i = 0; i < io->nframes; i++)
                    io->master_out[j][c][i] += master_mark(j, c);
        }
}

void bm_mixer_rt_collect_meters(bm_mixer *m, bm_meter_snapshot *out)
{
    (void)m;
    spy.meter_calls++;
    memset(out->track_in, 0, sizeof out->track_in);
    memset(out->track_out, 0, sizeof out->track_out);
    memset(out->bus_out, 0, sizeof out->bus_out);
    out->master_out[0] = 0.5f;
    out->master_out[1] = 0.25f;
}

bool bm_recorder_rt_write(bm_recorder *r, bm_frames_t take_frame, uint32_t nframes,
                          const bm_sample_t *const *chans, uint32_t n_chans)
{
    (void)r;
    spy.rec_calls++;
    if (take_frame != spy.rec_next_frame || nframes != BLOCK) spy.rec_bad++;
    spy.rec_next_frame = take_frame + nframes;
    spy.rec_chans = n_chans;
    for (uint32_t k = 0; k < n_chans && k < 8; k++) {
        int want = spy.rec_expect_in[k];
        if (want < 0 ? chans[k] != NULL : chans[k] != spy.blk->in[want]) spy.rec_bad++;
    }
    if (spy.rec_refuse) {
        spy.rec_refuse--;
        return false;
    }
    return true;
}

void bm_automation_rt_capture(bm_automation *a, bm_frames_t take_frame, const bm_ctl_msg *msg)
{
    (void)a;
    if (spy.auto_calls < 16) {
        spy.auto_frame[spy.auto_calls] = take_frame;
        spy.auto_msg[spy.auto_calls] = *msg;
    }
    spy.auto_calls++;
}

void bm_playback_rt_read(bm_playback *pb, bm_playback_block *blk)
{
    (void)pb;
    spy.play_calls++;
    if (blk->take_frame != spy.play_next_frame || blk->nframes != BLOCK) spy.play_bad++;
    spy.play_next_frame = blk->take_frame + blk->nframes;
    for (uint32_t s = 0; s < BM_MAX_TRACKS; s++) {
        if (!((spy.play_mask >> s) & 1u)) continue;
        for (uint32_t c = 0; c < 2; c++)
            for (uint32_t i = 0; i < blk->nframes; i++) blk->bufs[s][c][i] = take_value(s, c);
    }
    blk->filled = spy.play_mask;
    blk->end = blk->take_frame + blk->nframes >= spy.play_length;
}

/* ---- fixture ------------------------------------------------------------ */

typedef struct fixture {
    bm_audio_backend *backend;
    bm_engine        *engine;
} fixture;

/* Notes the block for the spies, then runs the engine. */
static void process_wrapper(void *user, const bm_audio_block *blk)
{
    spy.blk = blk;
    spy.blk_frame = blk->frame;
    bm_engine_process(user, blk);
    spy.blk = NULL;
}

/* Non-NULL module pointers: the spies ignore them, the engine only checks
 * them against NULL. */
static bm_engine_modules fake_modules(void)
{
    static int dummy_object;
    bm_engine_modules m;
    m.mixer = (bm_mixer *)&dummy_object;
    m.recorder = (bm_recorder *)&dummy_object;
    m.playback = (bm_playback *)&dummy_object;
    m.automation = (bm_automation *)&dummy_object;
    return m;
}

static bool fixture_open(fixture *f, const bm_dummy_options *opt, bool with_modules)
{
    memset(&spy, 0, sizeof spy);
    spy.cap_slot = -1;
    for (uint32_t s = 0; s < BM_MAX_TRACKS; s++) spy.expect[s][0] = spy.expect[s][1] = -1;
    for (int k = 0; k < 8; k++) spy.rec_expect_in[k] = -1;

    f->backend = bm_audio_dummy_create(opt);
    f->engine = bm_engine_create();
    if (!f->backend || !f->engine) return false;

    bm_audio_config cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.sample_rate = RATE;
    cfg.block_frames = BLOCK;
    cfg.process = process_wrapper;
    cfg.user = f->engine;
    bm_audio_stream_info info;
    if (f->backend->vt->open(f->backend, &cfg, &info) != BM_OK) return false;

    bm_engine_modules mods = fake_modules();
    if (bm_engine_prepare(f->engine, &info, with_modules ? &mods : NULL) != BM_OK) return false;
    return f->backend->vt->start(f->backend) == BM_OK;
}

static void fixture_close(fixture *f)
{
    if (f->backend) f->backend->vt->destroy(f->backend);
    bm_engine_destroy(f->engine);
}

static bm_dummy_options manual_options(void)
{
    bm_dummy_options opt = { 0 };
    opt.pace = BM_DUMMY_PACE_MANUAL;
    opt.signal = BM_DUMMY_SIG_COUNTER;
    opt.capture_frames = BLOCK * 4;
    return opt;
}

static void push(fixture *f, const bm_ctl_msg *m)
{
    BM_CHECK(bm_ctlq_push(bm_engine_ctl_queue(f->engine), m));
}

static void push_track_config(fixture *f, uint16_t slot, uint32_t channels,
                              uint16_t in_l, uint16_t in_r)
{
    bm_ctl_msg m = { 0 };
    m.frame = BM_FRAME_NOW;
    m.type = BM_CTL_TRACK_CONFIG;
    m.strip_kind = BM_STRIP_TRACK;
    m.strip = slot;
    m.value.u = channels;
    m.aux = (uint32_t)in_l | ((uint32_t)in_r << 16);
    push(f, &m);
}

static void push_param(fixture *f, uint16_t slot, bm_param p, float v, bm_origin origin)
{
    bm_ctl_msg m = bm_ctl_param(BM_STRIP_TRACK, slot, p, 0, v, origin);
    push(f, &m);
}

static void push_transport(fixture *f, bm_ctl_type type, bm_frames_t from, uint32_t epoch)
{
    bm_ctl_msg m = { 0 };
    m.frame = BM_FRAME_NOW;
    m.type = (uint16_t)type;
    m.aux = epoch;
    m.data.u64 = from;
    push(f, &m);
}

static bool pop_event(fixture *f, bm_ctl_msg *ev)
{
    return bm_ctlq_pop(bm_engine_event_queue(f->engine), ev);
}

static void step(fixture *f, uint32_t blocks)
{
    BM_CHECK_EQ_I(bm_audio_dummy_step(f->backend, blocks), (int)blocks);
}

/* ---- tests -------------------------------------------------------------- */

BM_TEST(engine_runs_without_modules)
{
    fixture f;
    bm_dummy_options opt = manual_options();
    opt.xrun_every_blocks = 10;
    BM_REQUIRE(fixture_open(&f, &opt, false));

    step(&f, 100);
    bm_engine_stats st;
    bm_engine_get_stats(f.engine, &st);
    BM_CHECK_EQ_U(st.frames, 100 * BLOCK);
    BM_CHECK_EQ_U(st.blocks, 100);
    BM_CHECK_EQ_U(st.xruns, 9);                       /* blocks 10, 20 .. 90 */
    BM_CHECK_EQ_U(st.transport_state, BM_TRANSPORT_STOPPED);
    BM_CHECK_EQ_U(st.rec_dropped_blocks, 0);
    BM_CHECK_EQ_U(st.ctl_dropped, 0);
    BM_CHECK(st.load >= 0.0f);
    BM_CHECK_EQ_U(spy.blocks, 0);                     /* no mixer: not called */

    /* Meter snapshots: one per 1/30 s, i.e. per 25 blocks of 64 at 48 kHz;
     * nobody read them, so the ring kept the first few. */
    bm_meter_snapshot sn;
    int snaps = 0;
    bm_frames_t last = 0;
    while (bm_engine_read_meters(f.engine, &sn)) {
        BM_CHECK(sn.frame > last);
        BM_CHECK_EQ_U(sn.frame % (25 * BLOCK), 0);
        BM_CHECK_EQ_U(sn.transport_state, BM_TRANSPORT_STOPPED);
        BM_CHECK(sn.master_out[0] == 0.0f);
        last = sn.frame;
        snaps++;
    }
    BM_CHECK_EQ_I(snaps, 4);

    /* A processor offered with no mixer comes straight back. */
    int proc;
    bm_ctl_msg m = { 0 };
    m.frame = BM_FRAME_NOW;
    m.type = BM_CTL_INSERT_SET;
    m.strip_kind = BM_STRIP_BUS;
    m.strip = 1;
    m.index = 2;
    m.data.ptr = &proc;
    push(&f, &m);
    /* Transport commands work without modules too; play ends at once. */
    push_transport(&f, BM_CTL_TRANSPORT_PLAY, 500, 1);
    step(&f, 1);
    bm_ctl_msg ev;
    BM_REQUIRE(pop_event(&f, &ev));
    BM_CHECK_EQ_U(ev.type, BM_EVT_INSERT_RETIRED);
    BM_CHECK(ev.data.ptr == &proc);
    BM_CHECK_EQ_U(ev.strip_kind, BM_STRIP_BUS);
    BM_CHECK_EQ_U(ev.index, 2);
    BM_REQUIRE(pop_event(&f, &ev));
    BM_CHECK_EQ_U(ev.type, BM_EVT_TRANSPORT);
    BM_CHECK_EQ_U(ev.value.u, BM_TRANSPORT_PLAYING);
    BM_REQUIRE(pop_event(&f, &ev));
    BM_CHECK_EQ_U(ev.value.u, BM_TRANSPORT_STOPPED);
    BM_CHECK_EQ_U(ev.aux, 1);                         /* stopped by itself */
    BM_CHECK(!pop_event(&f, &ev));
    fixture_close(&f);
}

BM_TEST(engine_routes_sources_and_outputs)
{
    fixture f;
    bm_dummy_options opt = manual_options();
    BM_REQUIRE(fixture_open(&f, &opt, true));

    push_track_config(&f, 0, 1, 3, BM_NO_INPUT);       /* mono from input 3 */
    push_track_config(&f, 5, 2, 6, 7);                 /* stereo from 6, 7 */
    push_track_config(&f, 9, 1, BM_NO_INPUT, BM_NO_INPUT);   /* no input */
    push_track_config(&f, 11, 1, 200, BM_NO_INPUT);    /* input that does not exist */
    spy.expect[0][0] = 3;
    spy.expect[5][0] = 6;
    spy.expect[5][1] = 7;
    spy.check_sources = true;

    /* Master to outputs 1 (left) and 0 (right). */
    bm_ctl_msg m = { 0 };
    m.frame = BM_FRAME_NOW;
    m.type = BM_CTL_OUTPUT_CONFIG;
    m.aux = 1u | (0u << 16);
    push(&f, &m);

    step(&f, 4);
    BM_CHECK_EQ_U(spy.blocks, 4);
    BM_CHECK_EQ_U(spy.bad_source, 0);
    BM_CHECK_EQ_U(atomic_load(&spy.applied), 4);       /* the track configs reached the mixer */

    uint32_t n = 0;
    const bm_sample_t *o0 = bm_audio_dummy_captured(f.backend, 0, &n);
    const bm_sample_t *o1 = bm_audio_dummy_captured(f.backend, 1, NULL);
    BM_REQUIRE(o0 && o1 && n == BLOCK * 4);
    BM_CHECK(o1[0] == 0.5f && o1[n - 1] == 0.5f);      /* left went to output 1 */
    BM_CHECK(o0[0] == 0.25f && o0[n - 1] == 0.25f);

    /* Removing a track empties its slot, after the 10 ms (480 frames, so
     * eight blocks) the mixer takes to fade the strip out: until then its
     * source keeps coming. */
    push_track_config(&f, 5, 0, BM_NO_INPUT, BM_NO_INPUT);
    /* An output that does not exist is simply not connected. */
    m.aux = 1u | (40u << 16);
    push(&f, &m);
    step(&f, 8);
    BM_CHECK_EQ_U(spy.bad_source, 0);
    spy.expect[5][0] = spy.expect[5][1] = -1;
    step(&f, 2);
    BM_CHECK_EQ_U(spy.bad_source, 0);

    /* The mixer's meters end up in the snapshots. */
    step(&f, 25);
    bm_meter_snapshot sn;
    BM_REQUIRE(bm_engine_read_meters(f.engine, &sn));
    BM_CHECK(sn.master_out[0] == 0.5f && sn.master_out[1] == 0.25f);
    BM_CHECK(spy.meter_calls >= 1);
    fixture_close(&f);
}

static void push_bus(fixture *f, uint16_t slot, uint32_t role)
{
    bm_ctl_msg m = { 0 };
    m.frame = BM_FRAME_NOW;
    m.type = BM_CTL_BUS_CONFIG;
    m.strip_kind = BM_STRIP_BUS;
    m.strip = slot;
    m.value.u = role;
    m.aux = 2;
    push(f, &m);
}

/* Output `index` of a bus slot (or of the master) on these channels, or off. */
static void push_output(fixture *f, bm_strip_kind kind, uint16_t slot, uint8_t index, bool on,
                        uint16_t out_l, uint16_t out_r)
{
    bm_ctl_msg m = { 0 };
    m.frame = BM_FRAME_NOW;
    m.type = BM_CTL_BUS_OUTPUT;
    m.strip_kind = (uint8_t)kind;
    m.strip = slot;
    m.index = index;
    m.value.u = on ? 1u : 0u;
    m.aux = (uint32_t)out_l | ((uint32_t)out_r << 16);
    push(f, &m);
}

/* Direct out 0 of a bus slot. */
static void push_bus_output(fixture *f, uint16_t slot, bool direct, uint16_t out_l, uint16_t out_r)
{
    push_output(f, BM_STRIP_BUS, slot, 0, direct, out_l, out_r);
}

/* Blocks enough for an output that was switched off to have faded: the
 * engine keeps its channels that long. */
#define FADE_BLOCKS ((RATE * BM_MIX_RAMP_MS / 1000u) / BLOCK + 2)

/* The value output `ch` had in the block that was stepped last. */
static float out_now(fixture *f, uint32_t ch)
{
    const bm_sample_t *o = bm_audio_dummy_captured(f->backend, ch, NULL);
    return o ? o[spy.blk_frame] : -1.0f;
}

BM_TEST(engine_routes_direct_outs)
{
    fixture f;
    bm_dummy_options opt = manual_options();
    opt.out_channels = 4;
    opt.capture_frames = BLOCK * 256;
    BM_REQUIRE(fixture_open(&f, &opt, true));

    /* Nothing is a direct out until a bus is switched to one. */
    push_bus(&f, 1, BM_BUS_CONFIG_BUS);
    push_bus(&f, 2, BM_BUS_CONFIG_GROUP);
    step(&f, 1);
    BM_CHECK(out_now(&f, 0) == 0.5f && out_now(&f, 1) == 0.25f);
    BM_CHECK(out_now(&f, 2) == 0.0f && out_now(&f, 3) == 0.0f);

    /* Bus 2 on outputs 2 and 3; the message reaches the mixer as well. */
    const unsigned applied = atomic_load(&spy.applied);
    push_bus_output(&f, 2, true, 2, 3);
    step(&f, 1);
    BM_CHECK_EQ_U(atomic_load(&spy.applied), applied + 1);
    BM_CHECK(out_now(&f, 2) == bus_mark(2, 0) && out_now(&f, 3) == bus_mark(2, 1));
    BM_CHECK(out_now(&f, 0) == 0.5f && out_now(&f, 1) == 0.25f);

    /* Bus 1 mono on the master's left output: on top of the master.  Its
     * other side, and an output the card does not have, go nowhere. */
    push_bus_output(&f, 1, true, 0, BM_NO_INPUT);
    step(&f, 1);
    BM_CHECK(out_now(&f, 0) == 0.5f + bus_mark(1, 0) && out_now(&f, 1) == 0.25f);
    push_bus_output(&f, 1, true, 40, 3);
    step(&f, 1);
    BM_CHECK(out_now(&f, 0) == 0.5f);
    BM_CHECK(out_now(&f, 3) == bus_mark(2, 1) + bus_mark(1, 1));

    /* A second direct out of bus 2, on the master's own outputs: each of
     * a bus's outputs has its channels. */
    push_output(&f, BM_STRIP_BUS, 2, 1, true, 1, 0);
    step(&f, 1);
    BM_CHECK(out_now(&f, 1) == 0.25f + 2.0f * bus_mark(2, 0));
    BM_CHECK(out_now(&f, 0) == 0.5f + 2.0f * bus_mark(2, 1));
    BM_CHECK(out_now(&f, 2) == bus_mark(2, 0));                 /* the first plays on */
    push_output(&f, BM_STRIP_BUS, 2, 1, false, BM_NO_INPUT, BM_NO_INPUT);
    step(&f, FADE_BLOCKS);
    BM_CHECK(out_now(&f, 0) == 0.5f && out_now(&f, 1) == 0.25f);
    /* an output a bus does not have, and its way into the master, are no channels */
    push_output(&f, BM_STRIP_BUS, 2, BM_STRIP_OUTPUTS, true, 0, 1);
    push_output(&f, BM_STRIP_BUS, 2, BM_OUT_MASTER, false, 0, 1);
    step(&f, 1);
    BM_CHECK(out_now(&f, 0) == 0.5f && out_now(&f, 1) == 0.25f);

    /* Switched off: the channels stay while the mixer fades it, then they
     * are forgotten. */
    push_bus_output(&f, 2, false, 2, 3);
    step(&f, 1);
    BM_CHECK(out_now(&f, 2) == bus_mark(2, 0));
    step(&f, FADE_BLOCKS);
    BM_CHECK(out_now(&f, 2) == 0.0f && out_now(&f, 3) == bus_mark(1, 1));
    /* switched on again meanwhile, it stays */
    push_bus_output(&f, 2, true, 2, 3);
    push_bus_output(&f, 2, false, 2, 3);
    push_bus_output(&f, 2, true, 2, BM_NO_INPUT);
    step(&f, FADE_BLOCKS);
    BM_CHECK(out_now(&f, 2) == bus_mark(2, 0));
    push_bus_output(&f, 2, false, 0, 0);
    /* A slot that is given up has no direct out once it has faded, nor
     * has its next bus. */
    push_bus(&f, 1, 0);
    step(&f, FADE_BLOCKS);
    BM_CHECK(out_now(&f, 3) == 0.0f);
    push_bus(&f, 1, BM_BUS_CONFIG_BUS);
    step(&f, 1);
    for (uint32_t c = 2; c < 4; c++) BM_CHECK(out_now(&f, c) == 0.0f);

    /* The master's further outputs: on top of whatever is there, each
     * with channels of its own. */
    push_output(&f, BM_STRIP_MASTER, 0, 0, true, 2, 3);
    push_output(&f, BM_STRIP_MASTER, 0, 2, true, 3, 0);
    step(&f, 1);
    BM_CHECK(out_now(&f, 2) == master_mark(0, 0));
    BM_CHECK(out_now(&f, 3) == master_mark(0, 1) + master_mark(2, 0));
    BM_CHECK(out_now(&f, 0) == 0.5f + master_mark(2, 1) && out_now(&f, 1) == 0.25f);
    push_output(&f, BM_STRIP_MASTER, 0, 0, false, 0, 0);
    push_output(&f, BM_STRIP_MASTER, 0, 2, false, 0, 0);
    step(&f, FADE_BLOCKS);
    for (uint32_t c = 2; c < 4; c++) BM_CHECK(out_now(&f, c) == 0.0f);
    BM_CHECK(out_now(&f, 0) == 0.5f);

    /* A new stream starts without any. */
    push_bus_output(&f, 2, true, 2, 3);
    step(&f, 1);
    BM_CHECK(out_now(&f, 2) == bus_mark(2, 0));
    fixture_close(&f);
    BM_REQUIRE(fixture_open(&f, &opt, true));
    step(&f, 1);
    BM_CHECK(out_now(&f, 0) == 0.5f && out_now(&f, 2) == 0.0f && out_now(&f, 3) == 0.0f);
    fixture_close(&f);
}

BM_TEST(engine_records_armed_tracks_with_automation)
{
    fixture f;
    bm_dummy_options opt = manual_options();
    BM_REQUIRE(fixture_open(&f, &opt, true));

    push_track_config(&f, 2, 1, 4, BM_NO_INPUT);       /* armed, mono */
    push_track_config(&f, 3, 1, 5, BM_NO_INPUT);       /* not armed */
    push_track_config(&f, 7, 2, 0, 1);                 /* armed, stereo */
    push_track_config(&f, 8, 1, BM_NO_INPUT, BM_NO_INPUT);   /* armed, no input */
    push_param(&f, 2, BM_PARAM_REC_ARM, 1.0f, BM_ORIGIN_INTERNAL);
    push_param(&f, 7, BM_PARAM_REC_ARM, 1.0f, BM_ORIGIN_INTERNAL);
    push_param(&f, 8, BM_PARAM_REC_ARM, 1.0f, BM_ORIGIN_INTERNAL);
    /* Take channel order: ascending slot, left before right. */
    spy.rec_expect_in[0] = 4;
    spy.rec_expect_in[1] = 0;
    spy.rec_expect_in[2] = 1;
    spy.rec_expect_in[3] = -1;                         /* silence is recorded */

    step(&f, 3);                                       /* stopped: nothing recorded */
    BM_CHECK_EQ_U(spy.rec_calls, 0);
    /* A fader move while stopped is not automation. */
    push_param(&f, 2, BM_PARAM_GAIN, -3.0f, BM_ORIGIN_UI);
    step(&f, 1);
    BM_CHECK_EQ_U(spy.auto_calls, 0);

    push_transport(&f, BM_CTL_TRANSPORT_RECORD, 0, 0);
    step(&f, 10);
    bm_ctl_msg ev;
    BM_REQUIRE(pop_event(&f, &ev));
    BM_CHECK_EQ_U(ev.type, BM_EVT_TRANSPORT);
    BM_CHECK_EQ_U(ev.value.u, BM_TRANSPORT_RECORDING);
    BM_CHECK_EQ_U(ev.frame, 4 * BLOCK);                /* engine frame of its first block */
    BM_CHECK_EQ_U(ev.data.u64, 0);                     /* take frame 0 */
    BM_CHECK_EQ_U(spy.rec_calls, 10);
    BM_CHECK_EQ_U(spy.rec_chans, 4);
    BM_CHECK_EQ_U(spy.rec_bad, 0);                     /* frames 0, 64, ..., right inputs */

    /* Changes during the take are captured with the take frame of the
     * block they take effect in: the block after the 10 recorded so far. */
    push_param(&f, 2, BM_PARAM_GAIN, -6.0f, BM_ORIGIN_UI);
    push_param(&f, 7, BM_PARAM_MUTE, 1.0f, BM_ORIGIN_MIDI);
    push_param(&f, 2, BM_PARAM_SOURCE, 0.0f, BM_ORIGIN_UI);      /* not automatable */
    push_param(&f, 3, BM_PARAM_REC_ARM, 1.0f, BM_ORIGIN_UI);     /* too late for this take */
    step(&f, 1);
    BM_REQUIRE(spy.auto_calls == 2);
    BM_CHECK_EQ_U(spy.auto_frame[0], 10 * BLOCK);
    BM_CHECK_EQ_U(spy.auto_frame[1], 10 * BLOCK);
    BM_CHECK_EQ_U(spy.auto_msg[0].param, BM_PARAM_GAIN);
    BM_CHECK_NEAR(spy.auto_msg[0].value.f, -6.0, 0);
    BM_CHECK_EQ_U(spy.auto_msg[1].param, BM_PARAM_MUTE);
    BM_CHECK_EQ_U(spy.auto_msg[1].origin, BM_ORIGIN_MIDI);
    BM_CHECK_EQ_U(spy.rec_chans, 4);                   /* the take's tracks are latched */

    /* No overdubbing: record and play are ignored while recording. */
    push_transport(&f, BM_CTL_TRANSPORT_RECORD, 0, 0);
    push_transport(&f, BM_CTL_TRANSPORT_PLAY, 0, 1);
    /* The disk falls behind for two blocks. */
    spy.rec_refuse = 2;
    step(&f, 5);
    BM_CHECK(!pop_event(&f, &ev));
    BM_CHECK_EQ_U(spy.play_calls, 0);
    BM_CHECK_EQ_U(spy.rec_bad, 0);                     /* take frames stay continuous */
    bm_engine_stats st;
    bm_engine_get_stats(f.engine, &st);
    BM_CHECK_EQ_U(st.rec_dropped_blocks, 2);
    BM_CHECK_EQ_U(st.rec_dropped_frames, 2 * BLOCK);
    BM_CHECK_EQ_U(st.transport_state, BM_TRANSPORT_RECORDING);
    BM_CHECK_EQ_U(st.transport_frame, 16 * BLOCK);

    push_transport(&f, BM_CTL_TRANSPORT_STOP, 0, 0);
    step(&f, 3);
    BM_REQUIRE(pop_event(&f, &ev));
    BM_CHECK_EQ_U(ev.value.u, BM_TRANSPORT_STOPPED);
    BM_CHECK_EQ_U(ev.data.u64, 16 * BLOCK);            /* the take's length */
    BM_CHECK_EQ_U(ev.aux, 0);
    BM_CHECK_EQ_U(spy.rec_calls, 16);                  /* nothing after the stop */
    push_transport(&f, BM_CTL_TRANSPORT_STOP, 0, 0);   /* stopping twice: no event */
    step(&f, 1);
    BM_CHECK(!pop_event(&f, &ev));

    /* The next take includes the track armed meanwhile. */
    spy.rec_next_frame = 0;
    spy.rec_expect_in[1] = 5;
    spy.rec_expect_in[2] = 0;
    spy.rec_expect_in[3] = 1;
    spy.rec_expect_in[4] = -1;
    push_transport(&f, BM_CTL_TRANSPORT_RECORD, 0, 0);
    step(&f, 2);
    BM_CHECK_EQ_U(spy.rec_chans, 5);
    BM_CHECK_EQ_U(spy.rec_bad, 0);
    fixture_close(&f);
}

static void push_timed(fixture *f, bm_frames_t frame, uint32_t epoch, float value)
{
    bm_ctl_msg m = bm_ctl_param(BM_STRIP_TRACK, 4, BM_PARAM_GAIN, 0, value, BM_ORIGIN_INTERNAL);
    m.frame = frame;
    m.aux = epoch;
    BM_CHECK(bm_ctlq_push(bm_engine_timed_queue(f->engine), &m));
}

BM_TEST(engine_plays_take_and_replays_automation)
{
    fixture f;
    bm_dummy_options opt = manual_options();
    BM_REQUIRE(fixture_open(&f, &opt, true));
    bm_ctlq *timed = bm_engine_timed_queue(f.engine);

    push_track_config(&f, 4, 2, 0, 1);                 /* will play the take */
    push_track_config(&f, 6, 1, 2, BM_NO_INPUT);       /* stays live */
    push_track_config(&f, 10, 1, 3, BM_NO_INPUT);      /* take source, but no file */
    push_param(&f, 4, BM_PARAM_SOURCE, 1.0f, BM_ORIGIN_UI);
    push_param(&f, 10, BM_PARAM_SOURCE, 1.0f, BM_ORIGIN_UI);
    spy.check_sources = true;
    spy.expect[6][0] = 2;                              /* slot 4, 10: silent while stopped */
    step(&f, 2);
    BM_CHECK_EQ_U(spy.bad_source, 0);
    BM_CHECK_EQ_U(spy.play_calls, 0);

    /* The reader pre-rolls: a stale event of an earlier play, then the
     * state at the start position and what follows, for epoch 7. */
    push_timed(&f, 0, 6, -99.0f);
    push_timed(&f, 1000, 7, -10.0f);
    push_timed(&f, 1300, 7, -20.0f);
    push_timed(&f, 90000, 7, -30.0f);
    step(&f, 1);
    BM_CHECK_EQ_U(bm_ctlq_count(timed), 4);            /* stopped: kept for the play to come */

    spy.play_mask = 1ull << 4;
    spy.play_length = 1000 + 20 * BLOCK;
    spy.play_next_frame = 1000;
    spy.expect[4][0] = spy.expect[4][1] = -3;          /* the take fades in: 480 frames, 8 blocks */
    uint32_t params_before = spy.param_msgs;
    push_transport(&f, BM_CTL_TRANSPORT_PLAY, 1000, 7);
    step(&f, 1);

    bm_ctl_msg ev;
    BM_REQUIRE(pop_event(&f, &ev));
    BM_CHECK_EQ_U(ev.type, BM_EVT_TRANSPORT);
    BM_CHECK_EQ_U(ev.value.u, BM_TRANSPORT_PLAYING);
    BM_CHECK_EQ_U(ev.data.u64, 1000);
    /* The stale event was dropped; the one stamped 1000 was applied in the
     * first block, as automation, and reported. */
    BM_CHECK_EQ_U(spy.param_msgs, params_before + 1);
    BM_CHECK_NEAR(spy.last_param.value.f, -10.0, 0);
    BM_CHECK_EQ_U(spy.last_param.origin, BM_ORIGIN_AUTOMATION);
    /* The mixer gets it stamped with the ENGINE frame of its sample: take
     * frame 1000 is the first sample of the play's first block. */
    const bm_frames_t play_start = spy.blk_frame;
    BM_CHECK_EQ_U(spy.last_param.frame, play_start);
    BM_REQUIRE(pop_event(&f, &ev));
    BM_CHECK_EQ_U(ev.type, BM_EVT_PARAM);
    BM_CHECK_EQ_U(ev.strip, 4);
    BM_CHECK_NEAR(ev.value.f, -10.0, 0);
    BM_CHECK_EQ_U(ev.frame, 1000);
    BM_CHECK_EQ_U(bm_ctlq_count(timed), 2);

    /* Frame 1300 lies in the block that starts at 1000 + 4 * 64 = 1256. */
    step(&f, 3);
    BM_CHECK(!pop_event(&f, &ev));
    step(&f, 1);
    BM_REQUIRE(pop_event(&f, &ev));
    BM_CHECK_EQ_U(ev.type, BM_EVT_PARAM);
    BM_CHECK_NEAR(ev.value.f, -20.0, 0);
    BM_CHECK_EQ_U(ev.frame, 1256);
    /* ... 44 samples into it, and that is where the mixer is told to
     * start the change. */
    BM_CHECK_EQ_U(spy.blk_frame, play_start + 4 * BLOCK);
    BM_CHECK_EQ_U(spy.last_param.frame, play_start + 300);
    BM_CHECK_EQ_U(spy.auto_calls, 0);                  /* replay is never re-captured */

    /* The take ends after 20 blocks: the transport stops by itself.  From
     * its ninth block on the take is handed over as it is. */
    step(&f, 3);
    spy.expect[4][0] = spy.expect[4][1] = -2;
    step(&f, 12);
    BM_REQUIRE(pop_event(&f, &ev));
    BM_CHECK_EQ_U(ev.type, BM_EVT_TRANSPORT);
    BM_CHECK_EQ_U(ev.value.u, BM_TRANSPORT_STOPPED);
    BM_CHECK_EQ_U(ev.aux, 1);
    BM_CHECK_EQ_U(ev.data.u64, 1000 + 20 * BLOCK);
    BM_CHECK_EQ_U(spy.play_calls, 20);
    BM_CHECK_EQ_U(spy.play_bad, 0);                    /* positions continuous from 1000 */
    BM_CHECK_EQ_U(spy.bad_source, 0);                  /* slot 4 got the take, 6 stayed live, */
                                                       /* 10 (no file) was silent */

    /* Stopped: the take tracks are silent again and the event that was
     * never reached (frame 90000) is thrown away. */
    spy.expect[4][0] = spy.expect[4][1] = -1;
    step(&f, 2);
    BM_CHECK_EQ_U(spy.bad_source, 0);
    BM_CHECK_EQ_U(bm_ctlq_count(timed), 0);
    BM_CHECK_EQ_U(spy.play_calls, 20);

    /* Seek = a new epoch.  Recording is refused while playing. */
    push_timed(&f, 64, 8, -40.0f);
    spy.play_next_frame = 0;
    spy.play_length = 1000000;
    spy.expect[4][0] = spy.expect[4][1] = -3;
    push_transport(&f, BM_CTL_TRANSPORT_PLAY, 0, 8);
    push_transport(&f, BM_CTL_TRANSPORT_RECORD, 0, 0);
    step(&f, 2);
    BM_REQUIRE(pop_event(&f, &ev));
    BM_CHECK_EQ_U(ev.value.u, BM_TRANSPORT_PLAYING);
    BM_REQUIRE(pop_event(&f, &ev));
    BM_CHECK_EQ_U(ev.type, BM_EVT_PARAM);
    BM_CHECK_NEAR(ev.value.f, -40.0, 0);
    BM_CHECK_EQ_U(ev.frame, 64);
    BM_CHECK(!pop_event(&f, &ev));
    BM_CHECK_EQ_U(spy.rec_calls, 0);

    bm_meter_snapshot sn;
    step(&f, 30);
    bool saw_playing = false;
    while (bm_engine_read_meters(f.engine, &sn))
        if (sn.transport_state == BM_TRANSPORT_PLAYING && sn.transport_frame > 0) saw_playing = true;
    BM_CHECK(saw_playing);
    fixture_close(&f);
}

/* What the dummy backend puts into an input channel (the counter signal). */
static float in_value(uint32_t channel, bm_frames_t frame)
{
    return bm_dummy_sample(BM_DUMMY_SIG_COUNTER, 0.0f, RATE, channel, frame);
}

#define FADE 480u    /* 10 ms at 48 kHz: 7.5 blocks of 64 */

BM_TEST(engine_fades_between_sources)
{
    fixture f;
    bm_dummy_options opt = manual_options();
    BM_REQUIRE(fixture_open(&f, &opt, true));
    push_track_config(&f, 4, 1, 2, BM_NO_INPUT);
    spy.play_mask = 1ull << 4;
    spy.play_length = 100000 * BLOCK;
    step(&f, 2);

    /* Playing, the track on its live input: the input buffer itself. */
    push_transport(&f, BM_CTL_TRANSPORT_PLAY, 0, 1);
    spy.check_sources = true;
    spy.expect[4][0] = 2;
    step(&f, 2);
    BM_CHECK_EQ_U(spy.bad_source, 0);
    spy.check_sources = false;

    /* The source switch is thrown: input and take cross over 480 samples,
     * in a straight line, starting with the block the change arrives in. */
    push_param(&f, 4, BM_PARAM_SOURCE, 1.0f, BM_ORIGIN_UI);
    spy.cap_slot = 4;
    step(&f, 9);
    const bm_frames_t t0 = spy.blk_frame - 8 * BLOCK;      /* engine frame of the first captured sample */
    const float take = take_value(4, 0);
    uint32_t bad = 0;
    for (uint32_t i = 0; i < 9 * BLOCK; i++) {
        const float g = i + 1 >= FADE ? 1.0f : (float)(i + 1) / (float)FADE;
        const float want = in_value(2, t0 + i) * (1.0f - g) + take * g;
        if (fabsf(spy.cap[i] - want) > 2e-6f) bad++;
    }
    BM_CHECK_EQ_U(bad, 0);
    BM_CHECK(spy.cap[8 * BLOCK] == take);                /* after the fade: exact again */
    /* No step between two samples that the signals themselves do not have. */
    for (uint32_t i = 1; i < 9 * BLOCK; i++)
        BM_CHECK(fabsf(spy.cap[i] - spy.cap[i - 1]) < 0.02f);

    /* And back, started in the middle of nothing: the other way round. */
    spy.cap_n = 0;
    push_param(&f, 4, BM_PARAM_SOURCE, 0.0f, BM_ORIGIN_UI);
    step(&f, 9);
    const bm_frames_t t1 = spy.blk_frame - 8 * BLOCK;
    bad = 0;
    for (uint32_t i = 0; i < 9 * BLOCK; i++) {
        const float g = i + 1 >= FADE ? 1.0f : (float)(i + 1) / (float)FADE;
        const float want = in_value(2, t1 + i) * g + take * (1.0f - g);
        if (fabsf(spy.cap[i] - want) > 2e-6f) bad++;
    }
    BM_CHECK_EQ_U(bad, 0);
    BM_CHECK(spy.cap[9 * BLOCK - 1] == in_value(2, t1 + 9 * BLOCK - 1));

    /* Another input: the old one fades out as the new one fades in. */
    spy.cap_n = 0;
    push_track_config(&f, 4, 1, 5, BM_NO_INPUT);
    step(&f, 9);
    const bm_frames_t t2 = spy.blk_frame - 8 * BLOCK;
    bad = 0;
    for (uint32_t i = 0; i < 9 * BLOCK; i++) {
        const float g = i + 1 >= FADE ? 1.0f : (float)(i + 1) / (float)FADE;
        const float want = in_value(5, t2 + i) * g + in_value(2, t2 + i) * (1.0f - g);
        if (fabsf(spy.cap[i] - want) > 2e-6f) bad++;
    }
    BM_CHECK_EQ_U(bad, 0);
    spy.cap_slot = -1;
    spy.check_sources = true;
    spy.expect[4][0] = 5;                                /* the new input's own buffer */
    step(&f, 2);
    BM_CHECK_EQ_U(spy.bad_source, 0);

    /* Repeating the same configuration (the controller does) fades nothing. */
    push_track_config(&f, 4, 1, 5, BM_NO_INPUT);
    step(&f, 2);
    BM_CHECK_EQ_U(spy.bad_source, 0);
    fixture_close(&f);
}

BM_TEST(engine_stop_waits_for_the_fade)
{
    fixture f;
    bm_dummy_options opt = manual_options();
    BM_REQUIRE(fixture_open(&f, &opt, true));
    push_track_config(&f, 4, 1, 2, BM_NO_INPUT);
    push_param(&f, 4, BM_PARAM_SOURCE, 1.0f, BM_ORIGIN_INTERNAL);
    spy.play_mask = 1ull << 4;
    spy.play_length = 100000 * BLOCK;
    spy.cap_slot = 4;
    step(&f, 2);
    BM_CHECK(spy.cap_null[0] && spy.cap_null[1]);        /* a take track is silent while stopped: */
                                                         /* its input is not faded out first      */
    /* A play starts with a fade-in of 480 samples from its first sample. */
    spy.cap_n = 0;
    push_transport(&f, BM_CTL_TRANSPORT_PLAY, 6400, 3);
    step(&f, 10);
    bm_ctl_msg ev;
    BM_REQUIRE(pop_event(&f, &ev));
    BM_CHECK_EQ_U(ev.value.u, BM_TRANSPORT_PLAYING);
    const float take = take_value(4, 0);
    uint32_t bad = 0;
    for (uint32_t i = 0; i < 10 * BLOCK; i++) {
        const float g = i + 1 >= FADE ? 1.0f : (float)(i + 1) / (float)FADE;
        if (fabsf(spy.cap[i] - take * g) > 1e-6f) bad++;
    }
    BM_CHECK_EQ_U(bad, 0);
    BM_CHECK(spy.cap[10 * BLOCK - 1] == take);

    /* Stop: the transport runs on for the fade-out (eight blocks of 64 for
     * 480 samples), then stops and says where. */
    spy.cap_n = 0;
    push_transport(&f, BM_CTL_TRANSPORT_STOP, 0, 0);
    push_transport(&f, BM_CTL_TRANSPORT_STOP, 0, 0);     /* a second one changes nothing */
    step(&f, 7);
    BM_CHECK(!pop_event(&f, &ev));
    BM_CHECK_EQ_U(spy.play_calls, 17);
    step(&f, 1);
    BM_REQUIRE(pop_event(&f, &ev));
    BM_CHECK_EQ_U(ev.type, BM_EVT_TRANSPORT);
    BM_CHECK_EQ_U(ev.value.u, BM_TRANSPORT_STOPPED);
    BM_CHECK_EQ_U(ev.aux, 0);
    BM_CHECK_EQ_U(ev.data.u64, 6400 + 18 * BLOCK);
    BM_CHECK(!pop_event(&f, &ev));
    bad = 0;
    for (uint32_t i = 0; i < 8 * BLOCK; i++) {
        const float g = i + 1 >= FADE ? 0.0f : 1.0f - (float)(i + 1) / (float)FADE;
        if (fabsf(spy.cap[i] - take * g) > 1e-6f) bad++;
    }
    BM_CHECK_EQ_U(bad, 0);
    step(&f, 2);
    BM_CHECK_EQ_U(spy.play_calls, 18);                   /* stopped: the take is not read */
    BM_CHECK(spy.cap_null[9]);

    /* The take ends while the stop is fading: one event, the answer to the
     * stop (not "by itself"). */
    spy.play_next_frame = 0;
    spy.play_length = 20 * BLOCK;
    push_transport(&f, BM_CTL_TRANSPORT_PLAY, 0, 4);
    step(&f, 17);
    BM_REQUIRE(pop_event(&f, &ev));
    push_transport(&f, BM_CTL_TRANSPORT_STOP, 0, 0);
    step(&f, 6);
    BM_REQUIRE(pop_event(&f, &ev));
    BM_CHECK_EQ_U(ev.value.u, BM_TRANSPORT_STOPPED);
    BM_CHECK_EQ_U(ev.aux, 0);
    BM_CHECK_EQ_U(ev.data.u64, 20 * BLOCK);
    BM_CHECK(!pop_event(&f, &ev));

    /* With no take track to be heard there is nothing to fade: at once. */
    push_param(&f, 4, BM_PARAM_SOURCE, 0.0f, BM_ORIGIN_UI);
    step(&f, 10);
    spy.play_next_frame = 0;
    spy.play_length = 100000 * BLOCK;
    push_transport(&f, BM_CTL_TRANSPORT_PLAY, 0, 5);
    step(&f, 3);
    BM_REQUIRE(pop_event(&f, &ev));
    push_transport(&f, BM_CTL_TRANSPORT_STOP, 0, 0);
    step(&f, 1);
    BM_REQUIRE(pop_event(&f, &ev));
    BM_CHECK_EQ_U(ev.value.u, BM_TRANSPORT_STOPPED);
    BM_CHECK_EQ_U(ev.data.u64, 3 * BLOCK);
    fixture_close(&f);
}

static void push_timed_param(fixture *f, bm_strip_kind kind, uint16_t slot, bm_param p,
                             uint8_t index, bm_frames_t frame, uint32_t epoch, float value)
{
    bm_ctl_msg m = bm_ctl_param(kind, slot, p, index, value, BM_ORIGIN_INTERNAL);
    m.frame = frame;
    m.aux = epoch;
    BM_CHECK(bm_ctlq_push(bm_engine_timed_queue(f->engine), &m));
}

/* on: 1 = the edit, 0 = taken back, 2 = all of them forgotten */
static void push_edit(fixture *f, bm_strip_kind kind, uint16_t slot, bm_param p, uint8_t index,
                      float value, uint32_t on)
{
    bm_ctl_msg m = bm_ctl_param(kind, slot, p, index, value, BM_ORIGIN_INTERNAL);
    m.type = on == 2 ? BM_CTL_TAKE_CLEAR : BM_CTL_TAKE_PARAM;
    m.aux = on;
    push(f, &m);
}

/* Counts the replayed changes the engine reported since the last call. */
static uint32_t count_param_events(fixture *f, float *last)
{
    uint32_t n = 0;
    bm_ctl_msg ev;
    while (pop_event(f, &ev))
        if (ev.type == BM_EVT_PARAM) {
            n++;
            if (last) *last = ev.value.f;
        }
    return n;
}

#define TRK BM_STRIP_TRACK
#define HAS(slot, param) spy.has[BM_STRIP_TRACK][slot][param]
#define SEND(bus) (8 + (bus))

BM_TEST(engine_keeps_the_takes_bus_when_it_is_configured_again)
{
    fixture f;
    bm_dummy_options opt = manual_options();
    BM_REQUIRE(fixture_open(&f, &opt, true));
    push_track_config(&f, 4, 1, 2, BM_NO_INPUT);
    push_bus(&f, 3, BM_BUS_CONFIG_BUS);
    spy.play_length = 100000 * BLOCK;
    step(&f, 1);
    push_timed_param(&f, BM_STRIP_BUS, 3, BM_PARAM_GAIN, 0, 0, 1, -10.0f);
    push_timed_param(&f, TRK, 4, BM_PARAM_SEND, 3, 0, 1, -11.0f);
    push_transport(&f, BM_CTL_TRANSPORT_PLAY, 0, 1);
    step(&f, 1);
    BM_CHECK_EQ_U(count_param_events(&f, NULL), 2);
    BM_CHECK_NEAR(spy.has[BM_STRIP_BUS][3][BM_PARAM_GAIN], -10.0, 0);

    /* The same bus again (another width, another output: bm_app sends its
     * configuration again): it is still the take's, with the sends to it. */
    push_bus(&f, 3, BM_BUS_CONFIG_BUS);
    push_bus_output(&f, 3, true, 0, 1);
    bm_ctl_msg m = bm_ctl_param(BM_STRIP_BUS, 3, BM_PARAM_GAIN, 0, -1.0f, BM_ORIGIN_UI);
    push(&f, &m);
    push_timed_param(&f, BM_STRIP_BUS, 3, BM_PARAM_GAIN, 0, 3 * BLOCK, 1, -20.0f);
    push_timed_param(&f, TRK, 4, BM_PARAM_SEND, 3, 3 * BLOCK, 1, -21.0f);
    step(&f, 1);
    BM_CHECK_NEAR(spy.has[BM_STRIP_BUS][3][BM_PARAM_GAIN], -10.0, 0);   /* held: the hand waits */
    step(&f, 3);
    BM_CHECK_EQ_U(count_param_events(&f, NULL), 2);
    BM_CHECK_NEAR(spy.has[BM_STRIP_BUS][3][BM_PARAM_GAIN], -20.0, 0);
    BM_CHECK_NEAR(HAS(4, SEND(3)), -21.0, 0);

    /* Another role in the slot is another strip: not the take's any more. */
    push_bus(&f, 3, BM_BUS_CONFIG_GROUP);
    push_timed_param(&f, BM_STRIP_BUS, 3, BM_PARAM_GAIN, 0, 8 * BLOCK, 1, -30.0f);
    step(&f, 6);
    BM_CHECK_EQ_U(count_param_events(&f, NULL), 0);
    fixture_close(&f);
}

BM_TEST(engine_take_holds_its_parameters_until_the_stop)
{
    fixture f;
    bm_dummy_options opt = manual_options();
    BM_REQUIRE(fixture_open(&f, &opt, true));
    push_track_config(&f, 4, 1, 2, BM_NO_INPUT);
    push_track_config(&f, 6, 1, 3, BM_NO_INPUT);
    push_param(&f, 4, BM_PARAM_GAIN, -3.0f, BM_ORIGIN_UI);
    push_param(&f, 4, BM_PARAM_SOLO, 1.0f, BM_ORIGIN_UI);
    spy.play_length = 100000 * BLOCK;
    step(&f, 1);

    push_timed_param(&f, TRK, 4, BM_PARAM_GAIN, 0, 0, 1, -10.0f);
    push_timed_param(&f, TRK, 4, BM_PARAM_MUTE, 0, 0, 1, 0.0f);
    push_timed_param(&f, TRK, 4, BM_PARAM_SOLO, 0, 0, 1, 0.0f);
    push_timed_param(&f, TRK, 4, BM_PARAM_SEND, 2, 0, 1, -11.0f);
    push_timed_param(&f, BM_STRIP_MASTER, 0, BM_PARAM_GAIN, 0, 0, 1, -12.0f);
    push_transport(&f, BM_CTL_TRANSPORT_PLAY, 0, 1);
    step(&f, 1);
    BM_CHECK_EQ_U(count_param_events(&f, NULL), 5);
    BM_CHECK_NEAR(HAS(4, BM_PARAM_GAIN), -10.0, 0);
    BM_CHECK_NEAR(HAS(4, BM_PARAM_SOLO), 0.0, 0);

    /* The user moves what the take holds, by page and by controller: none
     * of it reaches the mixer, and the replay goes on with all of it. */
    uint32_t before = spy.param_msgs;
    push_param(&f, 4, BM_PARAM_GAIN, -1.0f, BM_ORIGIN_UI);
    push_param(&f, 4, BM_PARAM_MUTE, 1.0f, BM_ORIGIN_MIDI);
    bm_ctl_msg m = bm_ctl_param(TRK, 4, BM_PARAM_SEND, 2, -5.0f, BM_ORIGIN_MIDI);
    push(&f, &m);
    m = bm_ctl_param(BM_STRIP_MASTER, 0, BM_PARAM_GAIN, 0, -6.0f, BM_ORIGIN_UI);
    push(&f, &m);
    step(&f, 1);
    BM_CHECK_EQ_U(spy.param_msgs, before);
    push_timed_param(&f, TRK, 4, BM_PARAM_GAIN, 0, 2 * BLOCK, 1, -20.0f);
    push_timed_param(&f, TRK, 4, BM_PARAM_SEND, 2, 2 * BLOCK, 1, -21.0f);
    step(&f, 2);
    BM_CHECK_EQ_U(count_param_events(&f, NULL), 2);
    BM_CHECK_NEAR(HAS(4, BM_PARAM_GAIN), -20.0, 0);
    BM_CHECK_NEAR(HAS(4, SEND(2)), -21.0, 0);

    /* What the take has no automation for follows the hand at once. */
    push_param(&f, 6, BM_PARAM_GAIN, -2.0f, BM_ORIGIN_UI);
    push_param(&f, 4, BM_PARAM_TO_MASTER, 0.0f, BM_ORIGIN_UI);
    step(&f, 1);
    BM_CHECK_EQ_U(spy.param_msgs, before + 2 + 2);
    BM_CHECK_NEAR(HAS(6, BM_PARAM_GAIN), -2.0, 0);

    /* A track that appears during the play is not the take's: the replay
     * does not reach its slot, and the user does. */
    push_track_config(&f, 9, 1, 1, BM_NO_INPUT);
    push_timed_param(&f, TRK, 9, BM_PARAM_GAIN, 0, 5 * BLOCK, 1, -31.0f);
    step(&f, 3);
    push_param(&f, 9, BM_PARAM_GAIN, -7.0f, BM_ORIGIN_UI);
    step(&f, 1);
    BM_CHECK_EQ_U(count_param_events(&f, NULL), 0);
    BM_CHECK_NEAR(HAS(9, BM_PARAM_GAIN), -7.0, 0);

    /* Nor is a bus that takes the slot of one the take had, with the sends
     * to it. */
    memset(&m, 0, sizeof m);
    m.frame = BM_FRAME_NOW;
    m.type = BM_CTL_BUS_CONFIG;
    m.strip_kind = BM_STRIP_BUS;
    m.strip = 2;
    m.value.u = 1;
    push(&f, &m);
    m = bm_ctl_param(TRK, 4, BM_PARAM_SEND, 2, -60.0f, BM_ORIGIN_INTERNAL);
    push(&f, &m);
    push_timed_param(&f, TRK, 4, BM_PARAM_SEND, 2, 9 * BLOCK, 1, -32.0f);
    push_timed_param(&f, BM_STRIP_BUS, 2, BM_PARAM_GAIN, 0, 9 * BLOCK, 1, -33.0f);
    step(&f, 3);
    BM_CHECK_EQ_U(count_param_events(&f, NULL), 0);
    BM_CHECK_NEAR(HAS(4, SEND(2)), -60.0, 0);

    /* Stop: the mixer goes to where the controls stand now, moved during
     * the play or not. */
    push_transport(&f, BM_CTL_TRANSPORT_STOP, 0, 0);
    step(&f, 1);
    BM_CHECK_NEAR(HAS(4, BM_PARAM_GAIN), -1.0, 0);
    BM_CHECK_NEAR(HAS(4, BM_PARAM_MUTE), 1.0, 0);
    BM_CHECK_NEAR(HAS(4, BM_PARAM_SOLO), 1.0, 0);
    BM_CHECK_NEAR(HAS(9, BM_PARAM_GAIN), -7.0, 0);
    BM_CHECK_NEAR(spy.has[BM_STRIP_MASTER][0][BM_PARAM_GAIN], -6.0, 0);
    before = spy.param_msgs;
    push_param(&f, 4, BM_PARAM_GAIN, -4.0f, BM_ORIGIN_MIDI);      /* and follows them again */
    step(&f, 1);
    BM_CHECK_EQ_U(spy.param_msgs, before + 1);
    BM_CHECK_NEAR(HAS(4, BM_PARAM_GAIN), -4.0, 0);

    /* The take ends by itself: the same. */
    count_param_events(&f, NULL);
    push_timed_param(&f, TRK, 4, BM_PARAM_GAIN, 0, 0, 2, -40.0f);
    push_timed_param(&f, TRK, 9, BM_PARAM_GAIN, 0, 0, 2, -42.0f);
    spy.play_next_frame = 0;
    spy.play_length = 4 * BLOCK;
    push_transport(&f, BM_CTL_TRANSPORT_PLAY, 0, 2);
    step(&f, 1);
    BM_CHECK_EQ_U(count_param_events(&f, NULL), 2);
    BM_CHECK_NEAR(HAS(4, BM_PARAM_GAIN), -40.0, 0);
    step(&f, 3);
    BM_CHECK_NEAR(HAS(4, BM_PARAM_GAIN), -4.0, 0);
    BM_CHECK_NEAR(HAS(9, BM_PARAM_GAIN), -7.0, 0);
    fixture_close(&f);
}

/* A seek is a stop and a play: in between the mixer keeps the take's values
 * (aux of BM_CTL_TRANSPORT_STOP), and gets the user's when no play comes. */
BM_TEST(engine_keeps_the_take_over_a_seek)
{
    fixture f;
    bm_dummy_options opt = manual_options();
    BM_REQUIRE(fixture_open(&f, &opt, true));
    push_track_config(&f, 4, 1, 2, BM_NO_INPUT);
    push_param(&f, 4, BM_PARAM_GAIN, -3.0f, BM_ORIGIN_UI);
    push_param(&f, 4, BM_PARAM_PAN, 0.25f, BM_ORIGIN_UI);
    spy.play_length = 100000 * BLOCK;
    push_timed_param(&f, TRK, 4, BM_PARAM_GAIN, 0, 0, 1, -10.0f);
    push_timed_param(&f, TRK, 4, BM_PARAM_PAN, 0, 0, 1, -0.5f);
    push_transport(&f, BM_CTL_TRANSPORT_PLAY, 0, 1);
    step(&f, 2);

    const uint32_t before = spy.param_msgs;
    push_transport(&f, BM_CTL_TRANSPORT_STOP, 0, 1);
    step(&f, 2);
    push_param(&f, 4, BM_PARAM_GAIN, -2.0f, BM_ORIGIN_MIDI);
    step(&f, 2);
    BM_CHECK_EQ_U(spy.param_msgs, before);

    /* The new place has a gain and no pan: the pan is the user's. */
    push_timed_param(&f, TRK, 4, BM_PARAM_GAIN, 0, 640, 2, -15.0f);
    spy.play_next_frame = 640;
    push_transport(&f, BM_CTL_TRANSPORT_PLAY, 640, 2);
    step(&f, 1);
    BM_CHECK_NEAR(HAS(4, BM_PARAM_GAIN), -15.0, 0);
    BM_CHECK_NEAR(HAS(4, BM_PARAM_PAN), 0.25, 0);

    /* The next seek is given up. */
    push_transport(&f, BM_CTL_TRANSPORT_STOP, 0, 1);
    step(&f, 2);
    BM_CHECK_NEAR(HAS(4, BM_PARAM_GAIN), -15.0, 0);
    push_transport(&f, BM_CTL_TRANSPORT_STOP, 0, 0);
    step(&f, 1);
    BM_CHECK_NEAR(HAS(4, BM_PARAM_GAIN), -2.0, 0);
    fixture_close(&f);
}

/* Edits of the take's mix: heard from the first sample of the play in place
 * of the automation, at once when they come during it, and the automation
 * is back, where it is by then, when they are taken back. */
BM_TEST(engine_edits_of_the_take)
{
    fixture f;
    bm_dummy_options opt = manual_options();
    BM_REQUIRE(fixture_open(&f, &opt, true));
    push_track_config(&f, 4, 1, 2, BM_NO_INPUT);
    push_track_config(&f, 6, 1, 3, BM_NO_INPUT);
    push_param(&f, 4, BM_PARAM_GAIN, -3.0f, BM_ORIGIN_UI);
    push_param(&f, 6, BM_PARAM_GAIN, -4.0f, BM_ORIGIN_UI);
    spy.play_length = 100000 * BLOCK;
    step(&f, 1);

    /* Stopped: nothing is heard of an edit. */
    const uint32_t before = spy.param_msgs;
    push_edit(&f, TRK, 4, BM_PARAM_GAIN, 0, -10.0f, 1);
    push_edit(&f, TRK, 4, BM_PARAM_SEND, 2, -11.0f, 1);
    push_edit(&f, BM_STRIP_MASTER, 0, BM_PARAM_GAIN, 0, -12.0f, 1);
    push_edit(&f, TRK, 4, BM_PARAM_REC_ARM, 0, 1.0f, 1);        /* not the take's */
    step(&f, 2);
    BM_CHECK_EQ_U(spy.param_msgs, before);

    /* Play: the edits, and what is not edited from the automation. */
    push_timed_param(&f, TRK, 4, BM_PARAM_GAIN, 0, 0, 1, -20.0f);
    push_timed_param(&f, TRK, 4, BM_PARAM_PAN, 0, 0, 1, 0.5f);
    push_transport(&f, BM_CTL_TRANSPORT_PLAY, 0, 1);
    step(&f, 1);
    BM_CHECK_EQ_U(count_param_events(&f, NULL), 2);             /* the automation is told all the same */
    BM_CHECK_NEAR(HAS(4, BM_PARAM_GAIN), -10.0, 0);
    BM_CHECK_NEAR(HAS(4, BM_PARAM_PAN), 0.5, 0);
    BM_CHECK_NEAR(HAS(4, SEND(2)), -11.0, 0);
    BM_CHECK_NEAR(spy.has[BM_STRIP_MASTER][0][BM_PARAM_GAIN], -12.0, 0);

    /* The automation goes on unheard, the user's control too. */
    float last = 0.0f;
    push_timed_param(&f, TRK, 4, BM_PARAM_GAIN, 0, BLOCK, 1, -25.0f);
    push_param(&f, 4, BM_PARAM_GAIN, -1.0f, BM_ORIGIN_MIDI);
    step(&f, 2);
    BM_CHECK_EQ_U(count_param_events(&f, &last), 1);
    BM_CHECK_NEAR(last, -25.0, 0);
    BM_CHECK_NEAR(HAS(4, BM_PARAM_GAIN), -10.0, 0);

    /* During the play: at once.  Taken back: the automation as it is by
     * now, or the control where the take has none. */
    push_edit(&f, TRK, 6, BM_PARAM_GAIN, 0, -13.0f, 1);
    push_edit(&f, TRK, 4, BM_PARAM_GAIN, 0, -14.0f, 1);
    step(&f, 1);
    BM_CHECK_NEAR(HAS(6, BM_PARAM_GAIN), -13.0, 0);
    BM_CHECK_NEAR(HAS(4, BM_PARAM_GAIN), -14.0, 0);
    push_edit(&f, TRK, 6, BM_PARAM_GAIN, 0, 0.0f, 0);
    push_edit(&f, TRK, 4, BM_PARAM_GAIN, 0, 0.0f, 0);
    push_edit(&f, TRK, 4, BM_PARAM_MUTE, 0, 0.0f, 0);           /* was not edited */
    step(&f, 1);
    BM_CHECK_NEAR(HAS(6, BM_PARAM_GAIN), -4.0, 0);
    BM_CHECK_NEAR(HAS(4, BM_PARAM_GAIN), -25.0, 0);
    push_timed_param(&f, TRK, 4, BM_PARAM_GAIN, 0, 5 * BLOCK, 1, -26.0f);
    push_param(&f, 6, BM_PARAM_GAIN, -5.0f, BM_ORIGIN_UI);
    step(&f, 2);
    BM_CHECK_NEAR(HAS(4, BM_PARAM_GAIN), -26.0, 0);
    BM_CHECK_NEAR(HAS(6, BM_PARAM_GAIN), -5.0, 0);

    /* Over a seek they stay; after the stop the mixer is the user's. */
    push_transport(&f, BM_CTL_TRANSPORT_STOP, 0, 1);
    step(&f, 2);
    BM_CHECK_NEAR(HAS(4, SEND(2)), -11.0, 0);
    spy.play_next_frame = 640;
    push_transport(&f, BM_CTL_TRANSPORT_PLAY, 640, 2);
    step(&f, 1);
    BM_CHECK_NEAR(HAS(4, SEND(2)), -11.0, 0);
    BM_CHECK_NEAR(HAS(4, BM_PARAM_GAIN), -1.0, 0);
    push_transport(&f, BM_CTL_TRANSPORT_STOP, 0, 0);
    step(&f, 2);
    BM_CHECK_NEAR(HAS(4, SEND(2)), BM_GAIN_MIN_DB, 0);
    BM_CHECK_NEAR(spy.has[BM_STRIP_MASTER][0][BM_PARAM_GAIN], 0.0, 0);

    /* Cleared: the next play has none. */
    push_edit(&f, TRK, 0, BM_PARAM_GAIN, 0, 0.0f, 2);
    spy.play_next_frame = 0;
    push_transport(&f, BM_CTL_TRANSPORT_PLAY, 0, 3);
    step(&f, 1);
    BM_CHECK_NEAR(HAS(4, SEND(2)), BM_GAIN_MIN_DB, 0);
    fixture_close(&f);
}

BM_TEST(engine_insert_handover)
{
    fixture f;
    bm_dummy_options opt = manual_options();
    BM_REQUIRE(fixture_open(&f, &opt, true));

    int new_proc, old_proc;
    bm_ctl_msg m = { 0 };
    m.frame = BM_FRAME_NOW;
    m.type = BM_CTL_INSERT_SET;
    m.strip_kind = BM_STRIP_TRACK;
    m.strip = 3;
    m.index = 1;
    m.data.ptr = &new_proc;

    /* Empty slot: nothing to retire. */
    push(&f, &m);
    step(&f, 1);
    bm_ctl_msg ev;
    BM_CHECK(!pop_event(&f, &ev));

    /* Occupied slot: the old processor travels back to be destroyed. */
    spy.retire_next = &old_proc;
    push(&f, &m);
    step(&f, 1);
    BM_REQUIRE(pop_event(&f, &ev));
    BM_CHECK_EQ_U(ev.type, BM_EVT_INSERT_RETIRED);
    BM_CHECK(ev.data.ptr == &old_proc);
    BM_CHECK_EQ_U(ev.strip, 3);
    BM_CHECK_EQ_U(ev.index, 1);
    fixture_close(&f);
}

/* Transport changes and retired processors reach the control side even when
 * the event queue is full when they happen. */
BM_TEST(engine_holds_events_that_must_arrive)
{
    fixture f;
    bm_dummy_options opt = manual_options();
    BM_REQUIRE(fixture_open(&f, &opt, true));
    bm_ctlq *evq = bm_engine_event_queue(f.engine);
    const uint32_t cap = bm_ctlq_capacity(evq);

    /* Nobody reads: the queue fills up (the stream is stepped by hand, so
     * this thread is the queue's only producer right now). */
    bm_ctl_msg filler = { 0 };
    filler.type = BM_EVT_PARAM;
    uint32_t fillers = 0;
    while (bm_ctlq_push(evq, &filler)) fillers++;
    BM_CHECK_EQ_U(fillers, cap);
    const uint64_t refused = bm_ctlq_dropped(evq);    /* the push that found it full */

    /* A processor is retired and a play starts and ends at once. */
    int new_proc, old_proc;
    bm_ctl_msg m = { 0 };
    m.frame = BM_FRAME_NOW;
    m.type = BM_CTL_INSERT_SET;
    m.strip_kind = BM_STRIP_TRACK;
    m.strip = 3;
    m.index = 1;
    m.data.ptr = &new_proc;
    spy.retire_next = &old_proc;
    push(&f, &m);
    spy.play_length = 0;
    push_transport(&f, BM_CTL_TRANSPORT_PLAY, 0, 1);
    step(&f, 3);

    bm_engine_stats st;
    bm_engine_get_stats(f.engine, &st);
    BM_CHECK_EQ_U(st.evt_dropped, 0);                 /* held, not lost */
    BM_CHECK_EQ_U(st.transport_state, BM_TRANSPORT_STOPPED);
    BM_CHECK(bm_ctlq_dropped(evq) > refused);         /* the queue did refuse them */

    /* The reader catches up; the next block delivers them, in order. */
    bm_ctl_msg ev;
    uint32_t got = 0;
    while (pop_event(&f, &ev)) {
        BM_CHECK_EQ_U(ev.type, BM_EVT_PARAM);
        got++;
    }
    BM_CHECK_EQ_U(got, cap);
    step(&f, 1);
    BM_REQUIRE(pop_event(&f, &ev));
    BM_CHECK_EQ_U(ev.type, BM_EVT_INSERT_RETIRED);
    BM_CHECK(ev.data.ptr == &old_proc);
    BM_REQUIRE(pop_event(&f, &ev));
    BM_CHECK_EQ_U(ev.type, BM_EVT_TRANSPORT);
    BM_CHECK_EQ_U(ev.value.u, BM_TRANSPORT_PLAYING);
    BM_REQUIRE(pop_event(&f, &ev));
    BM_CHECK_EQ_U(ev.type, BM_EVT_TRANSPORT);
    BM_CHECK_EQ_U(ev.value.u, BM_TRANSPORT_STOPPED);
    BM_CHECK(!pop_event(&f, &ev));

    /* The stream stops with an event still held: bm_engine_flush_events
     * hands it over once there is room. */
    while (bm_ctlq_push(evq, &filler)) { }
    spy.retire_next = &new_proc;
    m.data.ptr = &old_proc;
    push(&f, &m);
    step(&f, 1);
    BM_CHECK_EQ_I(f.backend->vt->stop(f.backend), BM_OK);
    BM_CHECK_EQ_U(bm_engine_flush_events(f.engine), 1);   /* still no room */
    BM_REQUIRE(pop_event(&f, &ev));
    BM_CHECK_EQ_U(bm_engine_flush_events(f.engine), 0);
    void *retired = NULL;
    while (pop_event(&f, &ev))
        if (ev.type == BM_EVT_INSERT_RETIRED) retired = ev.data.ptr;
    BM_CHECK(retired == &new_proc);
    bm_engine_get_stats(f.engine, &st);
    BM_CHECK_EQ_U(st.evt_dropped, 0);
    fixture_close(&f);
}

/* The load peak is restarted by bm_engine_reset_load_peak only: readers of
 * the statistics do not take it away from each other. */
BM_TEST(engine_load_peak_is_reset_explicitly)
{
    fixture f;
    bm_dummy_options opt = manual_options();
    BM_REQUIRE(fixture_open(&f, &opt, false));
    step(&f, 20);
    bm_engine_stats a, b;
    bm_engine_get_stats(f.engine, &a);
    bm_engine_get_stats(f.engine, &b);
    BM_CHECK(a.load_peak > 0.0f);
    BM_CHECK(b.load_peak == a.load_peak);
    bm_engine_reset_load_peak(f.engine);
    bm_engine_get_stats(f.engine, &b);
    BM_CHECK(b.load_peak == 0.0f);
    fixture_close(&f);
}

/* A control thread and the audio thread at full speed: every command is
 * applied exactly once.  (Run under `make tsan` this is the data race test
 * of the queues and the statistics.) */
BM_TEST(engine_commands_from_another_thread)
{
    fixture f;
    bm_dummy_options opt = { 0 };
    opt.pace = BM_DUMMY_PACE_FAST;
    BM_REQUIRE(fixture_open(&f, &opt, true));

    const uint32_t total = 50000;
    bm_ctlq *q = bm_engine_ctl_queue(f.engine);
    bm_engine_stats st;
    bm_meter_snapshot sn;
    for (uint32_t i = 0; i < total;) {
        bm_ctl_msg m = bm_ctl_param(BM_STRIP_TRACK, (uint16_t)(i % BM_MAX_TRACKS), BM_PARAM_GAIN,
                                    0, -(float)(i % 60), BM_ORIGIN_UI);
        if (bm_ctlq_push(q, &m)) i++;
        else bm_sleep_ns(100 * 1000);
        if ((i & 1023) == 0) {
            bm_engine_get_stats(f.engine, &st);
            while (bm_engine_read_meters(f.engine, &sn)) {
            }
        }
    }
    for (int i = 0; i < 5000 && atomic_load(&spy.applied) < total; i++) bm_sleep_ns(1000 * 1000);
    BM_CHECK_EQ_I(f.backend->vt->stop(f.backend), BM_OK);
    BM_CHECK_EQ_U(atomic_load(&spy.applied), total);
    BM_CHECK_EQ_U(bm_ctlq_count(q), 0);
    bm_engine_get_stats(f.engine, &st);
    BM_CHECK(st.blocks > 0);
    BM_CHECK_EQ_U(st.frames, st.blocks * BLOCK);
    fixture_close(&f);
}

BM_TEST(engine_prepare_validates)
{
    bm_engine *e = bm_engine_create();
    BM_REQUIRE(e != NULL);
    bm_audio_stream_info info;
    memset(&info, 0, sizeof info);
    BM_CHECK_EQ_I(bm_engine_prepare(e, NULL, NULL), BM_ERR_INVALID);
    BM_CHECK_EQ_I(bm_engine_prepare(e, &info, NULL), BM_ERR_INVALID);   /* no rate, no block */
    info.sample_rate = RATE;
    info.block_frames = BM_MAX_BLOCK + 1;
    BM_CHECK_EQ_I(bm_engine_prepare(e, &info, NULL), BM_ERR_INVALID);
    info.block_frames = BM_MAX_BLOCK;
    info.n_in = 2;
    info.n_out = 2;
    BM_CHECK_EQ_I(bm_engine_prepare(e, &info, NULL), BM_OK);
    BM_CHECK_EQ_I(bm_engine_prepare(e, &info, NULL), BM_OK);            /* again: no leak */
    BM_CHECK(bm_engine_ctl_queue(e) != NULL);
    BM_CHECK(bm_engine_timed_queue(e) != NULL);
    BM_CHECK(bm_engine_event_queue(e) != NULL);
    bm_engine_destroy(e);
    bm_engine_destroy(NULL);
}

/* A play that loops counts its own frames on (the playback and the timed
 * queue are asked for those) and reports the take frame they stand for. */
BM_TEST(engine_reports_take_frames_of_a_loop)
{
    fixture f;
    bm_dummy_options opt = manual_options();
    BM_REQUIRE(fixture_open(&f, &opt, true));
    push_track_config(&f, 4, 1, 2, BM_NO_INPUT);
    push_param(&f, 4, BM_PARAM_SOURCE, 1.0f, BM_ORIGIN_INTERNAL);
    spy.play_mask = 1ull << 4;
    spy.play_length = BM_FRAME_NOW;                     /* a loop never ends */
    step(&f, 1);

    /* Loop 1000 .. 1000 + 10 blocks + 7, the play from 900. */
    const bm_frames_t ls = 1000, le = 1000 + 10 * BLOCK + 7;
    bm_ctl_msg two[2] = { bm_ctl_loop(ls, le), { 0 } };
    two[1].frame = BM_FRAME_NOW;
    two[1].type = BM_CTL_TRANSPORT_PLAY;
    two[1].aux = 3;
    two[1].data.u64 = 900;
    BM_REQUIRE(bm_ctlq_push_n(bm_engine_ctl_queue(f.engine), two, 2));
    /* The replayed change of the play's frame le + 70 is the second round's
     * take frame ls + 70, and is reported so. */
    push_timed(&f, le + 70, 3, -12.0f);
    spy.play_next_frame = 900;
    step(&f, 1);
    bm_ctl_msg ev;
    BM_REQUIRE(pop_event(&f, &ev));
    BM_CHECK_EQ_U(ev.value.u, BM_TRANSPORT_PLAYING);
    BM_CHECK_EQ_U(ev.data.u64, 900);

    uint64_t wrong = 0;
    bool reported = false;
    for (uint32_t b = 1; b < 60; b++) {
        step(&f, 1);
        const bm_frames_t p = 900 + (bm_frames_t)(b + 1) * BLOCK;   /* the next block's frame */
        bm_engine_stats st;
        bm_engine_get_stats(f.engine, &st);
        if (st.transport_frame != bm_loop_take_frame(p, ls, le)) wrong++;
        if (st.transport_frame < ls && p >= le) wrong++;
        while (pop_event(&f, &ev)) {
            BM_CHECK_EQ_U(ev.type, BM_EVT_PARAM);
            BM_CHECK_EQ_U(ev.frame, bm_loop_take_frame(900 + (bm_frames_t)b * BLOCK, ls, le));
            BM_CHECK(ev.frame >= ls && ev.frame <= ls + 70);
            reported = true;
        }
    }
    BM_CHECK_EQ_U(wrong, 0);
    BM_CHECK(reported);
    BM_CHECK_EQ_U(spy.play_bad, 0);                     /* the play's own count, continuous */
    bm_meter_snapshot sn, last;
    bool any = false;
    while (bm_engine_read_meters(f.engine, &sn)) { last = sn; any = true; }
    BM_REQUIRE(any);
    BM_CHECK(last.transport_frame >= ls && last.transport_frame < le);

    /* The stop reports where in the loop the play was. */
    push_transport(&f, BM_CTL_TRANSPORT_STOP, 0, 0);
    step(&f, 12);
    BM_REQUIRE(pop_event(&f, &ev));
    BM_CHECK_EQ_U(ev.value.u, BM_TRANSPORT_STOPPED);
    BM_CHECK(ev.data.u64 >= ls && ev.data.u64 < le);

    /* A play that begins at or after the loop's end does not loop. */
    spy.play_next_frame = le;
    push_transport(&f, BM_CTL_TRANSPORT_PLAY, le, 4);
    step(&f, 30);
    bm_engine_stats st;
    bm_engine_get_stats(f.engine, &st);
    BM_CHECK_EQ_U(st.transport_frame, le + 30 * BLOCK);
    push_transport(&f, BM_CTL_TRANSPORT_STOP, 0, 0);
    step(&f, 12);
    /* Nor one after the loop was taken away. */
    bm_ctl_msg none = bm_ctl_loop(0, 0);
    push(&f, &none);
    spy.play_next_frame = 0;
    push_transport(&f, BM_CTL_TRANSPORT_PLAY, 0, 5);
    step(&f, 30);
    bm_engine_get_stats(f.engine, &st);
    BM_CHECK_EQ_U(st.transport_frame, 30 * BLOCK);
    BM_CHECK_EQ_U(spy.play_bad, 0);
    fixture_close(&f);
}

BM_TEST_MAIN("engine",
             BM_CASE(engine_prepare_validates),
             BM_CASE(engine_runs_without_modules),
             BM_CASE(engine_routes_sources_and_outputs),
             BM_CASE(engine_routes_direct_outs),
             BM_CASE(engine_keeps_the_takes_bus_when_it_is_configured_again),
             BM_CASE(engine_records_armed_tracks_with_automation),
             BM_CASE(engine_plays_take_and_replays_automation),
             BM_CASE(engine_reports_take_frames_of_a_loop),
             BM_CASE(engine_fades_between_sources), BM_CASE(engine_stop_waits_for_the_fade),
             BM_CASE(engine_take_holds_its_parameters_until_the_stop),
             BM_CASE(engine_keeps_the_take_over_a_seek),
             BM_CASE(engine_edits_of_the_take),
             BM_CASE(engine_insert_handover),
             BM_CASE(engine_holds_events_that_must_arrive),
             BM_CASE(engine_load_peak_is_reset_explicitly),
             BM_CASE(engine_commands_from_another_thread))
