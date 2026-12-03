/*
 * test_automation_rig.h - a take with constant controller movement on 51
 * parameters, as a pure function of the event number: dummy MIDI backend
 * (bytes) -> mapping -> engine -> recorder and automation log.  Shared by
 * the kill -9 test and the 8 hour run.  Include after bm_test.h,
 * bm_test_util.h, test_automation_util.h, test_recorder_util.h and
 * test_recorder_engine.h.
 *
 * The test steps the blocks itself.  Every parameter moves about
 * 100 times a second: with 51 of them, 27.2 events a block of 256 frames.
 */
#ifndef BM_TEST_AUTOMATION_RIG_H
#define BM_TEST_AUTOMATION_RIG_H

#include "breadmix/bm_midi.h"

#define RIG_PARAMS      51u       /* 16 faders, 32 sends, 2 buses, the master */
#define RIG_MOVES_X10  272u       /* moves per 10 blocks */
#define RIG_TRACKS      16u

static inline uint64_t rig_moves_before(uint64_t block)
{
    return block * RIG_MOVES_X10 / 10;
}

/* The block in which event number i is made. */
static inline uint64_t rig_block_of(uint64_t i)
{
    return ((i + 1) * 10 + RIG_MOVES_X10 - 1) / RIG_MOVES_X10 - 1;
}

/* A sweep up and down the whole range, each parameter at its own phase. */
static inline uint8_t rig_cc_value(uint64_t i)
{
    const uint32_t p = (uint32_t)(i % RIG_PARAMS);
    const uint32_t x = (uint32_t)((i / RIG_PARAMS + p * 5u) % 254u);
    return (uint8_t)(x < 127 ? x : 254 - x);
}

typedef struct arig {
    rec_engine       x;
    bm_model         model;
    bm_midi_backend *midi;
    bm_midi_control *mc;
    bm_automation   *a;
    uint64_t         block;         /* next block */
    uint64_t         full;          /* moves the control queue did not take */
} arig;

static inline void arig_set(void *user, const bm_midi_mapping *m, float value)
{
    arig *r = user;
    const uint32_t p = m->cc;
    bm_strip_kind kind = p < 48 ? BM_STRIP_TRACK : p < 50 ? BM_STRIP_BUS : BM_STRIP_MASTER;
    uint16_t slot = 0;
    uint8_t send = 0;
    if (p < 16) slot = r->model.tracks[p].slot;
    else if (p < 48) {
        slot = r->model.tracks[(p - 16) / 2].slot;
        send = (uint8_t)r->model.buses[(p - 16) & 1].slot;
    } else if (p < 50) slot = r->model.buses[p - 48].slot;
    const bm_ctl_msg msg = bm_ctl_param(kind, slot, (bm_param)m->param, send, value, BM_ORIGIN_MIDI);
    if (!bm_ctlq_push(bm_engine_ctl_queue(r->x.engine), &msg)) r->full++;
}

static inline void arig_learned(void *user, const bm_midi_mapping *m)
{
    (void)user;
    (void)m;
}

/* Engine, recorder and automation for 16 mono tracks, stepped by hand. */
static inline bool arig_open(arig *r, uint32_t ring_ms, uint32_t flush_ms)
{
    memset(r, 0, sizeof *r);
    at_model(&r->model, RIG_TRACKS);
    if (!rec_engine_open(&r->x, RIG_TRACKS, 0, BM_DUMMY_PACE_MANUAL, 0, ring_ms, flush_ms)) return false;
    const bm_automation_config ac = { r->x.info.sample_rate, 0 };
    r->a = bm_automation_create(&ac);
    /* Prepared again with the log added; what open() queued stays queued. */
    const bm_engine_modules mods = { NULL, r->x.rec, NULL, r->a };
    r->midi = bm_midi_dummy_create();
    const bm_midi_sink sink = { r, arig_set, arig_learned, NULL };
    r->mc = bm_midi_control_create(r->midi, &sink);
    if (!r->a || !r->midi || !r->mc || bm_engine_prepare(r->x.engine, &r->x.info, &mods) != BM_OK)
        return false;
    bm_midi_mapping map[RIG_PARAMS];
    memset(map, 0, sizeof map);
    for (uint32_t p = 0; p < RIG_PARAMS; p++) {
        map[p].cc = (uint8_t)p;
        map[p].param = p >= 16 && p < 48 ? BM_PARAM_SEND : BM_PARAM_GAIN;
        map[p].strip_kind = p < 48 ? BM_STRIP_TRACK : p < 50 ? BM_STRIP_BUS : BM_STRIP_MASTER;
        map[p].index = p >= 16 && p < 48 ? (uint8_t)((p - 16) & 1) : 0;
    }
    return bm_midi_control_set_mappings(r->mc, map, RIG_PARAMS) == BM_OK &&
           bm_midi_control_start(r->mc) == BM_OK && r->x.backend->vt->start(r->x.backend) == BM_OK;
}

static inline void arig_close(arig *r)
{
    bm_midi_control_destroy(r->mc);
    if (r->midi) r->midi->vt->destroy(r->midi);
    rec_engine_close(&r->x);
    bm_automation_destroy(r->a);
}

/* Starts recorder and log in `dir`; the next step is take frame 0. */
static inline int arig_record(arig *r, const char *dir)
{
    bm_take_spec spec;
    rec_engine_spec(&r->x, &spec, dir, 24);
    int rc = bm_recorder_start(r->x.rec, &spec);
    if (rc == BM_OK) rc = bm_automation_start(r->a, dir, &r->model, spec.take_uuid, spec.start_unix_ms);
    if (rc == BM_OK && !rec_engine_transport(&r->x, BM_CTL_TRANSPORT_RECORD)) rc = BM_ERR_FULL;
    return rc;
}

/* The moves of one block, as bytes with running status; then the block. */
static inline bool arig_step(arig *r)
{
    uint8_t bytes[1 + 64 * 2];
    size_t n = 0;
    const uint64_t end = rig_moves_before(r->block + 1);
    bytes[n++] = 0xB0;
    for (uint64_t i = rig_moves_before(r->block); i < end; i++) {
        bytes[n++] = (uint8_t)(i % RIG_PARAMS);
        bytes[n++] = rig_cc_value(i);
    }
    if (bm_midi_dummy_inject(r->midi, 0, bytes, n) != BM_OK) return false;
    r->block++;
    return bm_audio_dummy_step(r->x.backend, 1) == 1;
}

/* Whether event e is event number i of the rig. */
static inline bool arig_is_event(const arig *r, uint64_t i, const bm_auto_event *e)
{
    const uint32_t p = (uint32_t)(i % RIG_PARAMS);
    const uint32_t id = p < 16 ? r->model.tracks[p].id : p < 48 ? r->model.tracks[(p - 16) / 2].id
                        : p < 50 ? r->model.buses[p - 48].id : 0;
    const uint32_t bus = p >= 16 && p < 48 ? r->model.buses[(p - 16) & 1].id : 0;
    return e->frame == rig_block_of(i) * 256 && e->strip_id == id && e->bus_id == bus &&
           e->param == (p >= 16 && p < 48 ? BM_PARAM_SEND : BM_PARAM_GAIN) &&
           e->value == bm_cc_to_db(rig_cc_value(i));
}

#endif /* BM_TEST_AUTOMATION_RIG_H */
