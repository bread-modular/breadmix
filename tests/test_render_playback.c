/*
 * test_render_playback.c - the offline render is what playback plays.
 *
 * A take with automation, cuts (edits.json), an edit of its mix (mix.json)
 * and muted lanes is played through the real thing: the dummy backend in
 * manual pace, the engine, its mixer and bm_playback with its reader
 * thread, given the edits and lane mutes the way bm_app gives them
 * (BM_CTL_TAKE_CLEAR, _TAKE_PARAM, _LANE_MUTE before the play).  The same
 * take is rendered with bm_render from the same place to the end, and the
 * two must be IDENTICAL, bit for bit, except where a play differs by
 * design (test_playback_roundtrip.c explains it): until the mixer has
 * settled after the play started (the take fades in over 10 ms and every
 * gain moves from the controls to the take over 20 ms, longer while
 * changes keep coming within 20 ms of each other).  The render starts from
 * rest, as if the take had been playing all along.
 */
#include "bm_test.h"
#include "bm_test_util.h"
#include "test_render_util.h"

#include "breadmix/bm_audio_dummy.h"
#include "breadmix/bm_engine.h"
#include "breadmix/bm_mixer.h"

#define RATE RT_RATE
#define RAMP (BM_MIX_RAMP_MS * RATE / 1000u)

typedef struct rig {
    bm_audio_backend    *backend;
    bm_engine           *engine;
    bm_mixer            *mixer;
    bm_playback         *pb;
    bm_audio_stream_info info;
    uint32_t             block;
} rig;

static bool push(rig *r, const bm_ctl_msg *m)
{
    return bm_ctlq_push(bm_engine_ctl_queue(r->engine), m);
}

static bool param(rig *r, bm_strip_kind kind, uint16_t slot, bm_param p, uint8_t index, float v)
{
    const bm_ctl_msg m = bm_ctl_param(kind, slot, p, index, v, BM_ORIGIN_INTERNAL);
    return push(r, &m);
}

static void rig_close(rig *r)
{
    if (r->backend) r->backend->vt->destroy(r->backend);
    bm_playback_destroy(r->pb);
    bm_mixer_destroy(r->mixer);
    bm_engine_destroy(r->engine);
    memset(r, 0, sizeof *r);
}

static bool step(rig *r)
{
    return bm_audio_dummy_step(r->backend, 1) == 1;
}

/* The engine with the model's strips, every track listening to the take,
 * the controls where the model has them. */
static bool rig_open(rig *r, const bm_model *m, uint32_t block, uint32_t capture)
{
    memset(r, 0, sizeof *r);
    r->block = block;
    bm_dummy_options opt = { 0 };
    opt.pace = BM_DUMMY_PACE_MANUAL;
    opt.signal = BM_DUMMY_SIG_COUNTER;
    opt.n_devices = 1;
    opt.in_channels[0] = 2;
    opt.capture_frames = capture;
    r->backend = bm_audio_dummy_create(&opt);
    r->engine = bm_engine_create();
    if (!r->backend || !r->engine) return false;
    bm_audio_config cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.sample_rate = RATE;
    cfg.block_frames = block;
    cfg.process = bm_engine_process;
    cfg.user = r->engine;
    if (r->backend->vt->open(r->backend, &cfg, &r->info) != BM_OK) return false;
    bm_mixer_config mc = { RATE, block };
    bm_playback_config pc;
    memset(&pc, 0, sizeof pc);
    pc.sample_rate = RATE;
    pc.block_frames = block;
    pc.timed_queue = bm_engine_timed_queue(r->engine);
    r->mixer = bm_mixer_create(&mc);
    r->pb = bm_playback_create(&pc);
    if (!r->mixer || !r->pb) return false;
    bm_engine_modules mods = { r->mixer, NULL, r->pb, NULL };
    if (bm_engine_prepare(r->engine, &r->info, &mods) != BM_OK) return false;

    bool ok = true;
    for (uint32_t i = 0; i < m->n_buses; i++) {
        bm_ctl_msg c = { 0 };
        c.frame = BM_FRAME_NOW;
        c.type = BM_CTL_BUS_CONFIG;
        c.strip_kind = BM_STRIP_BUS;
        c.strip = m->buses[i].slot;
        c.value.u = 1;
        ok &= push(r, &c);
        const bm_bus_model *b = &m->buses[i];
        ok &= param(r, BM_STRIP_BUS, b->slot, BM_PARAM_GAIN, 0, b->gain_db);
        ok &= param(r, BM_STRIP_BUS, b->slot, BM_PARAM_PAN, 0, b->pan);
        ok &= param(r, BM_STRIP_BUS, b->slot, BM_PARAM_MUTE, 0, b->mute);
        ok &= param(r, BM_STRIP_BUS, b->slot, BM_PARAM_SOLO, 0, b->solo);
    }
    for (uint32_t i = 0; i < m->n_tracks; i++) {
        const bm_track_model *t = &m->tracks[i];
        bm_ctl_msg c = { 0 };
        c.frame = BM_FRAME_NOW;
        c.type = BM_CTL_TRACK_CONFIG;
        c.strip_kind = BM_STRIP_TRACK;
        c.strip = t->slot;
        c.value.u = t->channels;
        c.aux = BM_NO_INPUT | (BM_NO_INPUT << 16);
        ok &= push(r, &c);
        ok &= param(r, BM_STRIP_TRACK, t->slot, BM_PARAM_REC_ARM, 0, 0.0f);
        ok &= param(r, BM_STRIP_TRACK, t->slot, BM_PARAM_SOURCE, 0, 1.0f);
        ok &= param(r, BM_STRIP_TRACK, t->slot, BM_PARAM_TO_MASTER, 0, t->to_master);
        ok &= param(r, BM_STRIP_TRACK, t->slot, BM_PARAM_GAIN, 0, t->gain_db);
        ok &= param(r, BM_STRIP_TRACK, t->slot, BM_PARAM_PAN, 0, t->pan);
        ok &= param(r, BM_STRIP_TRACK, t->slot, BM_PARAM_MUTE, 0, t->mute);
        ok &= param(r, BM_STRIP_TRACK, t->slot, BM_PARAM_SOLO, 0, t->solo);
        for (uint32_t k = 0; k < m->n_buses; k++) {
            const uint16_t bs = m->buses[k].slot;
            ok &= param(r, BM_STRIP_TRACK, t->slot, BM_PARAM_SEND_PRE, (uint8_t)bs, t->sends[bs].pre_fader);
            ok &= param(r, BM_STRIP_TRACK, t->slot, BM_PARAM_SEND, (uint8_t)bs, t->sends[bs].level_db);
        }
    }
    ok &= param(r, BM_STRIP_MASTER, 0, BM_PARAM_GAIN, 0, m->master.gain_db);
    ok &= param(r, BM_STRIP_MASTER, 0, BM_PARAM_MUTE, 0, m->master.mute);
    if (!ok || r->backend->vt->start(r->backend) != BM_OK) return false;
    for (uint32_t i = 0; i < 4800 / block + 2; i++)
        if (!step(r)) return false;
    return true;
}

/* A strip and parameter named by ids, as the engine's slots. */
static bm_ctl_msg by_ids(const bm_model *m, uint8_t kind, uint32_t id, uint8_t p, uint32_t bus_id,
                         float v, bm_ctl_type type, uint32_t aux)
{
    uint16_t slot = 0;
    uint8_t index = 0;
    if (kind == BM_STRIP_TRACK) slot = m->tracks[bm_model_find_track(m, id)].slot;
    if (kind == BM_STRIP_BUS) slot = m->buses[bm_model_find_bus(m, id)].slot;
    if (p == BM_PARAM_SEND) index = (uint8_t)m->buses[bm_model_find_bus(m, bus_id)].slot;
    bm_ctl_msg msg = bm_ctl_param((bm_strip_kind)kind, slot, (bm_param)p, index, v, BM_ORIGIN_INTERNAL);
    msg.type = (uint16_t)type;
    msg.aux = aux;
    return msg;
}

static void wait_for_reader(rig *r, bm_frames_t want)
{
    for (int i = 0; i < 100000; i++) {
        bm_playback_stats st;
        bm_playback_get_stats(r->pb, &st);
        if (st.read_pos >= want) return;
        bm_sleep_ns(50 * 1000);
    }
    BM_FAIL_("the reader did not deliver frame %llu", (unsigned long long)want);
}

static rt_fixture g_f;
static bm_mix_edit g_edits[3];
static bm_lane     g_lanes[2];

static bool make_take(void)
{
    rt_fixture *f = &g_f;
    const bm_frames_t len = 4 * RATE;
    if (!rt_fixture_make(f, "render-pb", 6, len)) return false;
    rt_random_events(f, 4242, 0, len, 2400, -1);
    if (!rt_write_log(f, f->take_dir, NULL)) return false;

    bm_edits e;
    bm_edits_init(&e);
    bool changed;
    uint32_t all[6];
    for (int t = 0; t < 6; t++) all[t] = f->tracks[t].id;
    if (bm_edits_cut(&e, (bm_span){ 50000, 70000 }, &all[2], 1, &changed) != BM_OK ||
        bm_edits_cut(&e, (bm_span){ 100000, 100500 }, all, 6, &changed) != BM_OK ||
        bm_edits_save(f->take_dir, &e) != BM_OK)
        return false;
    bm_edits_free(&e);

    static bm_take_mix mix;
    mix.n = 0;
    g_edits[0] = (bm_mix_edit){ BM_STRIP_TRACK, BM_PARAM_GAIN, all[1], 0, -12.0f };
    g_edits[1] = (bm_mix_edit){ BM_STRIP_BUS, BM_PARAM_MUTE, f->model->buses[1].id, 0, 1.0f };
    g_edits[2] = (bm_mix_edit){ BM_STRIP_TRACK, BM_PARAM_PAN, all[0], 0, 0.75f };  /* lane muted too */
    for (int i = 0; i < 3; i++)
        if (bm_take_mix_set(&mix, g_edits[i].strip_kind, g_edits[i].strip_id, g_edits[i].param,
                            g_edits[i].bus_id, g_edits[i].value) != BM_OK)
            return false;
    g_lanes[0] = (bm_lane){ BM_STRIP_TRACK, BM_PARAM_PAN, all[0], 0 };
    g_lanes[1] = (bm_lane){ BM_STRIP_MASTER, BM_PARAM_GAIN, 0, 0 };
    return bm_take_mix_save(f->take_dir, &mix) == BM_OK;
}

/* Plays from `from` to the end at `block` and renders the same; counts the
 * samples that differ after the mixer settled. */
static void compare(uint32_t block, bm_frames_t from)
{
    rt_fixture *f = &g_f;
    const bm_model *m = f->model;
    rig r;
    BM_REQUIRE(rig_open(&r, m, block, (uint32_t)(f->len - from) + 30000));
    bm_take_info ti;
    BM_REQUIRE(bm_playback_open(r.pb, f->take_dir, m, &ti) == BM_OK);
    BM_CHECK_EQ_U(ti.n_matched, 6);

    /* What bm_app sends before the order to play. */
    bm_ctl_msg c = { 0 };
    c.frame = BM_FRAME_NOW;
    c.type = BM_CTL_TAKE_CLEAR;
    BM_REQUIRE(push(&r, &c));
    for (int i = 0; i < 3; i++) {
        c = by_ids(m, g_edits[i].strip_kind, g_edits[i].strip_id, g_edits[i].param, g_edits[i].bus_id,
                   g_edits[i].value, BM_CTL_TAKE_PARAM, 1);
        BM_REQUIRE(push(&r, &c));
    }
    for (int i = 0; i < 2; i++) {
        c = by_ids(m, g_lanes[i].strip_kind, g_lanes[i].strip_id, g_lanes[i].param, g_lanes[i].bus_id,
                   0.0f, BM_CTL_LANE_MUTE, 1);
        BM_REQUIRE(push(&r, &c));
    }
    const uint32_t epoch = 7;
    BM_REQUIRE(bm_playback_locate(r.pb, from, epoch, true) == BM_OK);
    c = (bm_ctl_msg){ 0 };
    c.frame = BM_FRAME_NOW;
    c.type = BM_CTL_TRANSPORT_PLAY;
    c.aux = epoch;
    c.data.u64 = from;
    BM_REQUIRE(push(&r, &c));

    bm_ctl_msg started = { 0 }, stopped = { 0 };
    bool have_start = false, ended = false;
    bm_frames_t pos = from;
    for (uint64_t i = 0; i < f->len / block + 100 && !ended; i++) {
        wait_for_reader(&r, pos + block < f->len ? pos + block : f->len);
        BM_REQUIRE(step(&r));
        pos += block;
        bm_ctl_msg ev;
        bm_ctlq *q = bm_engine_event_queue(r.engine);
        while (bm_ctlq_pop(q, &ev)) {
            if (ev.type != BM_EVT_TRANSPORT) continue;
            if (ev.value.u == BM_TRANSPORT_PLAYING) {
                started = ev;
                have_start = true;
            } else if (ev.value.u == BM_TRANSPORT_STOPPED) {
                stopped = ev;
                ended = true;
            }
        }
    }
    BM_REQUIRE(have_start && ended);
    BM_CHECK_EQ_U(stopped.aux, 1);                   /* by itself, at the end */
    bm_playback_stats st;
    bm_playback_get_stats(r.pb, &st);
    BM_CHECK_EQ_U(st.underruns, 0);
    BM_CHECK_EQ_U(st.auto_late, 0);

    bm_render_spec spec = rt_spec(f, BM_RENDER_MASTER, 0, from, BM_FRAME_NOW);
    spec.muted = g_lanes;
    spec.n_muted = 2;
    bm_render_info info;
    int rc;
    float *out = rt_render(&spec, 3000, &info, &rc);
    BM_REQUIRE(out != NULL);
    BM_CHECK_EQ_I(info.mix_error, BM_OK);
    BM_CHECK_EQ_I(info.edits_error, BM_OK);

    /* When the play has settled. */
    bm_frames_t settled = from + RAMP;
    for (uint32_t i = 0; i < f->n_ev; i++)
        if (f->ev[i].frame > from && f->ev[i].frame < settled) settled = f->ev[i].frame + RAMP;

    uint32_t n = 0;
    const bm_sample_t *l = bm_audio_dummy_captured(r.backend, 0, &n);
    const bm_sample_t *rr = bm_audio_dummy_captured(r.backend, 1, NULL);
    BM_REQUIRE(l && rr && started.frame + (f->len - from) <= n);
    uint64_t compared = 0, differ = 0, before = 0;
    float peak = 0.0f, worst_before = 0.0f;
    for (bm_frames_t p = from; p < f->len; p++) {
        const size_t at = (size_t)(started.frame + (p - from));
        const float *o = out + 2 * (p - from);
        if (p < settled) {
            before += o[0] != l[at] || o[1] != rr[at];
            worst_before = fmaxf(worst_before, fmaxf(fabsf(o[0] - l[at]), fabsf(o[1] - rr[at])));
            continue;
        }
        compared++;
        differ += o[0] != l[at] || o[1] != rr[at];
        peak = fmaxf(peak, fabsf(o[0]));
    }
    BM_CHECK(peak > 0.01f);
    BM_CHECK(compared > (f->len - from) - 4 * RAMP);
    BM_CHECK_EQ_U(differ, 0);
    printf("   block %4u from %6llu: %llu frames x 2 compared with the play, %llu differ; before "
           "the play settled (%.0f ms) %llu differ, by %.3g at most\n",
           (unsigned)block, (unsigned long long)from, (unsigned long long)compared,
           (unsigned long long)differ, (double)(settled - from) * 1000.0 / RATE,
           (unsigned long long)before, (double)worst_before);
    free(out);
    rig_close(&r);
}

BM_TEST(the_render_is_what_playback_plays)
{
    BM_REQUIRE(make_take());
    compare(256, 0);
    compare(100, 61234);
    compare(1000, 150001);
}

BM_TEST(cleanup)
{
    rt_fixture_free(&g_f);
}

BM_TEST_MAIN("render-playback",
             BM_CASE(the_render_is_what_playback_plays),
             BM_CASE(cleanup))
