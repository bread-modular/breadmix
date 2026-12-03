/*
 * bm_mixer.h - the mixer engine: strips, sends, buses, master, meters.
 *
 * OWNER: phase (b).  Implementation in src/mixer/, tests in
 * tests/test_mixer*.c.  Phase 1 ships a stub (silent outputs).
 *
 * The signatures marked GLUE are called by src/engine/engine.c on the
 * realtime thread and must keep their shape; anything else may be added.
 *
 * The mixer knows nothing about devices, files or transport.  Each block
 * the engine hands it one source buffer per track channel (live input or
 * recorded take, already chosen) and two output buffers.  The graph:
 *
 *   track t:  in -> inserts -> mute/solo -> fader -> pan --+--> master sum
 *                                   |                      |   (if to_master)
 *                                   +- pre-fader send k    +--> post-fader
 *                                      (after mute)             send k
 *                                                 sends k --> bus k sum
 *   bus k:    sum -> inserts -> mute/solo -> fader -> balance --> master sum
 *   master:   sum -> inserts -> mute -> fader --> out_left, out_right
 *
 * Details that phase (b) implements and docs/ARCHITECTURE.md specifies:
 * constant-power pan (-3 dB centre) for mono tracks, balance for stereo;
 * solo-in-place among tracks and, separately, among buses; every gain
 * change is ramped (no zipper noise, no clicks on mute); peaks for the
 * meters.
 */
#ifndef BREADMIX_BM_MIXER_H
#define BREADMIX_BM_MIXER_H

#include "bm_ctl.h"
#include "bm_meters.h"
#include "bm_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct bm_mixer bm_mixer;

typedef struct bm_mixer_config {
    uint32_t sample_rate;
    uint32_t block_frames;     /* every process call has exactly this many */
} bm_mixer_config;

/* One block of work for the mixer. */
typedef struct bm_mix_io {
    bm_frames_t frame;         /* engine frame of the first sample */
    uint32_t    nframes;
    /*
     * The source of every track slot: track_in[slot][0] is the left or only
     * channel, [slot][1] the right channel of a stereo track.  NULL = that
     * channel is silent this block (no input connected, take not playing).
     * Read-only; unused slots are NULL.
     */
    const bm_sample_t *track_in[BM_MAX_TRACKS][BM_MAX_TRACK_CHANNELS];
    /*
     * Where the master goes: two buffers of nframes samples, zeroed by the
     * backend.  Either may be NULL (output not connected).
     */
    bm_sample_t *out_left;
    bm_sample_t *out_right;
} bm_mix_io;

/* Control thread.  Allocates every strip up to the BM_MAX_* limits; all
 * strips start unused.  NULL when out of memory. */
bm_mixer *bm_mixer_create(const bm_mixer_config *cfg);

/* Control thread, with the audio stream stopped.  Does not destroy inserted
 * processors: the engine's owner retires them first. */
void bm_mixer_destroy(bm_mixer *m);

/*
 * GLUE, RT.  Applies one control message at a block boundary:
 * BM_CTL_PARAM, BM_CTL_TRACK_CONFIG, BM_CTL_BUS_CONFIG, BM_CTL_INSERT_SET,
 * BM_CTL_INSERT_BYPASS, BM_CTL_INSERT_PARAM.  Other types, parameters the
 * mixer does not use (BM_PARAM_SOURCE, BM_PARAM_REC_ARM) and out-of-range
 * slots are ignored.
 *
 * Returns NULL, or for BM_CTL_INSERT_SET the processor that left the slot
 * (the engine sends it back to the control side to be destroyed).
 */
void *bm_mixer_rt_apply(bm_mixer *m, const bm_ctl_msg *msg);

/* GLUE, RT.  Mixes one block. */
void bm_mixer_rt_process(bm_mixer *m, const bm_mix_io *io);

/*
 * GLUE, RT.  Copies the peaks gathered since the previous call into `out`
 * (the four peak arrays only; the engine fills the rest) and restarts them.
 */
void bm_mixer_rt_collect_meters(bm_mixer *m, bm_meter_snapshot *out);

#ifdef __cplusplus
}
#endif

#endif /* BREADMIX_BM_MIXER_H */
