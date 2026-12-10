/*
 * test_mixer_rig.h - a small rig shared by the mixer tests (test_mixer*.c).
 * Header only; include it after bm_test.h.
 *
 * The rig owns one long buffer per track channel (the sources) and two long
 * output buffers, and feeds the mixer block by block the way the engine
 * does.  Everything is addressed by frame, so a test can look at "the
 * sample at frame 3001" whatever the block size was.
 */
#ifndef TEST_MIXER_RIG_H
#define TEST_MIXER_RIG_H

#include "breadmix/bm_audio_dummy.h"
#include "breadmix/bm_mixer.h"

#include <stdlib.h>
#include <string.h>

typedef struct rig {
    bm_mixer   *m;
    uint32_t    rate, block;
    uint32_t    cap;                         /* frames in every buffer */
    uint32_t    pos;                         /* next frame to process */
    float      *src[BM_MAX_TRACKS][2];       /* NULL = silent */
    float      *out[2];
    bool        no_out[2];                   /* hand the mixer NULL instead */
    float      *bout[BM_MAX_BUSES][2];       /* direct out 0; NULL = not connected */
    float      *bout_x[BM_MAX_BUSES][BM_STRIP_OUTPUTS][2];   /* direct outs 1.. ([0] unused) */
    float      *mout[BM_STRIP_OUTPUTS][2];   /* the master's further outputs */
    bm_mix_io   io;
} rig;

static inline bool rig_open(rig *r, uint32_t rate, uint32_t block, uint32_t cap)
{
    memset(r, 0, sizeof *r);
    r->rate = rate;
    r->block = block;
    r->cap = cap;
    bm_mixer_config cfg = { rate, block };
    r->m = bm_mixer_create(&cfg);
    r->out[0] = calloc(cap, sizeof(float));
    r->out[1] = calloc(cap, sizeof(float));
    return r->m && r->out[0] && r->out[1];
}

static inline void rig_close(rig *r)
{
    bm_mixer_destroy(r->m);
    for (uint32_t s = 0; s < BM_MAX_TRACKS; s++)
        for (uint32_t c = 0; c < 2; c++) free(r->src[s][c]);
    for (uint32_t k = 0; k < BM_MAX_BUSES; k++)
        for (uint32_t c = 0; c < 2; c++) {
            free(r->bout[k][c]);
            for (uint32_t j = 0; j < BM_STRIP_OUTPUTS; j++) free(r->bout_x[k][j][c]);
        }
    for (uint32_t j = 0; j < BM_STRIP_OUTPUTS; j++)
        for (uint32_t c = 0; c < 2; c++) free(r->mout[j][c]);
    free(r->out[0]);
    free(r->out[1]);
    memset(r, 0, sizeof *r);
}

static inline float *rig_buf(rig *r, uint32_t slot, uint32_t ch)
{
    if (!r->src[slot][ch]) r->src[slot][ch] = calloc(r->cap, sizeof(float));
    return r->src[slot][ch];
}

/* Connects side `ch` of bus `slot`'s direct out to a buffer of its own. */
static inline float *rig_bout(rig *r, uint32_t slot, uint32_t ch)
{
    if (!r->bout[slot][ch]) r->bout[slot][ch] = calloc(r->cap, sizeof(float));
    return r->bout[slot][ch];
}

/* The same for direct out `j` (0 is rig_bout's), and for the master's
 * further output `j`. */
static inline float *rig_bout_at(rig *r, uint32_t slot, uint32_t j, uint32_t ch)
{
    if (j == 0) return rig_bout(r, slot, ch);
    if (!r->bout_x[slot][j][ch]) r->bout_x[slot][j][ch] = calloc(r->cap, sizeof(float));
    return r->bout_x[slot][j][ch];
}

static inline float *rig_mout(rig *r, uint32_t j, uint32_t ch)
{
    if (!r->mout[j][ch]) r->mout[j][ch] = calloc(r->cap, sizeof(float));
    return r->mout[j][ch];
}

/* A constant: with 1.0 the output IS the gain the signal went through. */
static inline void rig_dc(rig *r, uint32_t slot, uint32_t ch, float value)
{
    float *b = rig_buf(r, slot, ch);
    for (uint32_t i = 0; i < r->cap; i++) b[i] = value;
}

/* One of the dummy backend's signals, on its channel `seed`. */
static inline void rig_signal(rig *r, uint32_t slot, uint32_t ch, bm_dummy_signal sig,
                              float amp, uint32_t seed)
{
    float *b = rig_buf(r, slot, ch);
    for (uint32_t i = 0; i < r->cap; i++) b[i] = bm_dummy_sample(sig, amp, r->rate, seed, i);
}

/* Mixes the next `frames` frames in blocks of r->block (the last one may be
 * shorter). */
static inline void rig_run(rig *r, uint32_t frames)
{
    uint32_t end = r->pos + frames;
    if (end > r->cap) end = r->cap;
    while (r->pos < end) {
        uint32_t n = end - r->pos;
        if (n > r->block) n = r->block;
        r->io.frame = r->pos;
        r->io.nframes = n;
        for (uint32_t s = 0; s < BM_MAX_TRACKS; s++)
            for (uint32_t c = 0; c < 2; c++)
                r->io.track_in[s][c] = r->src[s][c] ? r->src[s][c] + r->pos : NULL;
        r->io.out_left = r->no_out[0] ? NULL : r->out[0] + r->pos;
        r->io.out_right = r->no_out[1] ? NULL : r->out[1] + r->pos;
        for (uint32_t k = 0; k < BM_MAX_BUSES; k++)
            for (uint32_t c = 0; c < 2; c++) {
                r->io.bus_out[k][0][c] = r->bout[k][c] ? r->bout[k][c] + r->pos : NULL;
                for (uint32_t j = 1; j < BM_STRIP_OUTPUTS; j++)
                    r->io.bus_out[k][j][c] = r->bout_x[k][j][c] ? r->bout_x[k][j][c] + r->pos : NULL;
            }
        for (uint32_t j = 0; j < BM_STRIP_OUTPUTS; j++)
            for (uint32_t c = 0; c < 2; c++)
                r->io.master_out[j][c] = r->mout[j][c] ? r->mout[j][c] + r->pos : NULL;
        bm_mixer_rt_process(r->m, &r->io);
        r->pos += n;
    }
}

/* Runs whole blocks until no gain moves any more.  Returns the frames it
 * took, or UINT32_MAX when the buffers ran out first. */
static inline uint32_t rig_settle(rig *r)
{
    const uint32_t from = r->pos;
    while (!bm_mixer_rt_settled(r->m)) {
        if (r->pos + r->block > r->cap) return UINT32_MAX;
        rig_run(r, r->block);
    }
    return r->pos - from;
}

/* Starts again at frame 0 of the buffers with the mixer as it is.  (The
 * mixer's clock then jumps backwards, which only matters to stamped
 * changes: tests that use them do not rewind.) */
static inline void rig_rewind(rig *r)
{
    r->pos = 0;
}

/* ---- messages ---------------------------------------------------------- */

static inline void rig_track(rig *r, uint16_t slot, uint32_t channels)
{
    bm_ctl_msg m;
    memset(&m, 0, sizeof m);
    m.frame = BM_FRAME_NOW;
    m.type = BM_CTL_TRACK_CONFIG;
    m.strip_kind = BM_STRIP_TRACK;
    m.strip = slot;
    m.value.u = channels;
    m.aux = (uint32_t)BM_NO_INPUT | ((uint32_t)BM_NO_INPUT << 16);
    bm_mixer_rt_apply(r->m, &m);
}

static inline void rig_bus(rig *r, uint16_t slot, bool on)
{
    bm_ctl_msg m;
    memset(&m, 0, sizeof m);
    m.frame = BM_FRAME_NOW;
    m.type = BM_CTL_BUS_CONFIG;
    m.strip_kind = BM_STRIP_BUS;
    m.strip = slot;
    m.value.u = on ? 1u : 0u;
    bm_mixer_rt_apply(r->m, &m);
}

/* A bus or group (role BM_BUS_CONFIG_*) of 1 or 2 channels. */
static inline void rig_bus_wide(rig *r, uint16_t slot, uint32_t role, uint32_t channels)
{
    bm_ctl_msg m;
    memset(&m, 0, sizeof m);
    m.frame = BM_FRAME_NOW;
    m.type = BM_CTL_BUS_CONFIG;
    m.strip_kind = BM_STRIP_BUS;
    m.strip = slot;
    m.value.u = role;
    m.aux = channels;
    bm_mixer_rt_apply(r->m, &m);
}

/* One output of a strip on or off: `index` BM_OUT_MASTER (a bus's way into
 * the master) or which direct out; kind BM_STRIP_MASTER: which of the
 * master's further outputs. */
static inline void rig_output_switch(rig *r, bm_strip_kind kind, uint16_t slot, uint8_t index, bool on)
{
    bm_ctl_msg m;
    memset(&m, 0, sizeof m);
    m.frame = BM_FRAME_NOW;
    m.type = BM_CTL_BUS_OUTPUT;
    m.strip_kind = (uint8_t)kind;
    m.strip = slot;
    m.index = index;
    m.value.u = on ? 1u : 0u;
    bm_mixer_rt_apply(r->m, &m);
}

/* Where the bus plays: its direct out 0 alone, or the master alone. */
static inline void rig_bus_direct(rig *r, uint16_t slot, bool direct)
{
    rig_output_switch(r, BM_STRIP_BUS, slot, BM_OUT_MASTER, !direct);
    rig_output_switch(r, BM_STRIP_BUS, slot, 0, direct);
}

/* A parameter change at the next block. */
static inline void rig_set(rig *r, bm_strip_kind kind, uint16_t slot, bm_param p,
                           uint8_t index, float v)
{
    bm_ctl_msg m = bm_ctl_param(kind, slot, p, index, v, BM_ORIGIN_UI);
    bm_mixer_rt_apply(r->m, &m);
}

/* A parameter change stamped with a frame. */
static inline void rig_set_at(rig *r, bm_frames_t frame, bm_strip_kind kind, uint16_t slot,
                              bm_param p, uint8_t index, float v)
{
    bm_ctl_msg m = bm_ctl_param(kind, slot, p, index, v, BM_ORIGIN_AUTOMATION);
    m.frame = frame;
    bm_mixer_rt_apply(r->m, &m);
}

#define T_SET(r, slot, p, v)        rig_set(r, BM_STRIP_TRACK, slot, p, 0, v)
#define T_SEND(r, slot, bus, v)     rig_set(r, BM_STRIP_TRACK, slot, BM_PARAM_SEND, bus, v)
#define T_SEND_PRE(r, slot, bus, v) rig_set(r, BM_STRIP_TRACK, slot, BM_PARAM_SEND_PRE, bus, v)
#define B_SET(r, slot, p, v)        rig_set(r, BM_STRIP_BUS, slot, p, 0, v)
#define M_SET(r, p, v)              rig_set(r, BM_STRIP_MASTER, 0, p, 0, v)

/* ---- small things ------------------------------------------------------ */

/* xorshift32: the same sequence everywhere. */
static inline uint32_t rig_rand(uint32_t *state)
{
    uint32_t x = *state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    return *state = x;
}

/* Uniform in [lo, hi]. */
static inline float rig_randf(uint32_t *state, float lo, float hi)
{
    return lo + (hi - lo) * (float)(rig_rand(state) >> 8) / 16777215.0f;
}

/* Samples of b[0..n) that are NaN, infinite or denormal. */
static inline uint32_t rig_bad_samples(const float *b, uint32_t n)
{
    uint32_t bad = 0;
    for (uint32_t i = 0; i < n; i++) {
        const int c = fpclassify(b[i]);
        if (c != FP_NORMAL && c != FP_ZERO) bad++;
    }
    return bad;
}

#endif /* TEST_MIXER_RIG_H */
