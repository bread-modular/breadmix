/*
 * bm_mixer.h - the mixer engine: strips, sends, buses, master, meters.
 *
 * OWNER: phase (b).  Implementation in src/mixer/mixer.c, tests in
 * tests/test_mixer*.c.
 *
 * The signatures marked GLUE are called by src/engine/engine.c on the
 * realtime thread and must keep their shape; anything else may be added.
 *
 * The mixer knows nothing about devices, files or transport.  Each block
 * the engine hands it one source buffer per track channel (live input or
 * recorded take, already chosen) and two output buffers.  The graph
 * (docs/ARCHITECTURE.md, section 5, has every rule):
 *
 *   track t:  in -> inserts -+-> direct gate -> fader -> pan -+-> master sum
 *                            |                                |  (if to_master)
 *                            |               send gate k <----+  post-fader
 *                            +-> send gate k (pre-fader) -+   |  send k
 *                                                         v   v
 *   bus k:    sum of sends k -> inserts -> mute/solo -> fader -> balance
 *                                         --> master sum and its direct outs
 *   group g:  sum of its members' outputs -> (the same as a bus)
 *   master:   sum -> inserts -> mute -> fader --> out_left, out_right
 *
 * - Width: a bus or group is stereo or mono (BM_CTL_BUS_CONFIG, aux).  A
 *   mono one has one channel: what feeds it is taken before the pan (a
 *   mono track at unity, the two sides of a stereo track at half each), a
 *   send after the fader or before it as it is set, a member's main output
 *   after its fader.  Its inserts and its meter have one channel.  Into
 *   the master it is panned like a mono track (constant power).
 * - Outputs: a bus or group plays into the master and, each switched by
 *   BM_CTL_BUS_OUTPUT, to up to BM_STRIP_OUTPUTS direct outs
 *   (bm_mix_io.bus_out): after its fader and, if stereo, its balance (a
 *   mono one's pan does not count there).  Switched off the master it is
 *   not in it: the master's inserts, fader and mute do not reach it.  Its
 *   mute and the solo rules hold as before.  The master plays to out_left
 *   and out_right and, switched the same way, to up to BM_STRIP_OUTPUTS
 *   further outputs (bm_mix_io.master_out): the same signal, after its
 *   inserts, mute and fader.
 *
 * - Groups: a bus slot switched on as a group (BM_BUS_CONFIG_GROUP) takes
 *   no sends; the tracks routed to it (BM_CTL_TRACK_OUTPUT) feed it their
 *   post-fader output (switched by to_master) instead of the master.  A
 *   group is processed like a bus.  Soloing a group solos its members for
 *   the rules below (their sends too), without unmuting a muted member;
 *   muting it closes its own output only.
 *
 * - The source buffers are never written: the mixer copies each one before
 *   the inserts, so what the engine gives the recorder (the same buffers)
 *   is untouched by anything the mixer does.
 * - Pan: constant power for a mono track (L = cos, R = sin of
 *   (pan + 1) * pi / 4; -3 dB at centre), balance for a stereo track and a
 *   bus.
 * - Solo is solo-in-place and additive.  With nothing soloed everything is
 *   heard.  Otherwise a soloed track is heard directly and through every
 *   bus, a soloed bus is heard with everything that feeds it, and nothing
 *   else is: an unsoloed track's direct output is silent, and its send to
 *   bus k passes only if bus k is soloed.  Mute closes every gate of its
 *   strip unless the strip itself is soloed: a muted strip that is soloed
 *   is heard, and is muted again when its solo is cleared.
 * - Every gain coefficient is a per-sample linear ramp from its old to its
 *   new value: BM_MIX_RAMP_MS for fader, pan, send level, send mode and
 *   to_master, BM_MIX_RAMP_FAST_MS for mute and solo.  A strip that is
 *   switched on fades in the same way, a strip switched off fades out.
 * - A change stamped with a frame starts its ramp on exactly that sample,
 *   whatever the block size.
 * - Meters: peak, RMS and clip count of every strip.
 * - Signals below BM_MIX_FLOOR, above BM_MIX_CEIL or not a number are
 *   silence: each strip's input (after its inserts) maps them to 0.  That
 *   keeps denormals and NaN out of the whole graph without touching the
 *   floating-point mode, and changes no sample of a real signal.
 */
#ifndef BREADMIX_BM_MIXER_H
#define BREADMIX_BM_MIXER_H

#include "bm_ctl.h"
#include "bm_meters.h"
#include "bm_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Ramp times (docs/ARCHITECTURE.md, section 5). */
#define BM_MIX_RAMP_MS       20u    /* fader, pan, send, send mode, to_master */
#define BM_MIX_RAMP_FAST_MS  10u    /* mute, solo, strip switched on or off */

/* What counts as a signal (see the top of this file). */
#define BM_MIX_FLOOR  1e-15f        /* -300 dBFS */
#define BM_MIX_CEIL   1e9f          /* +180 dBFS */

/* Frame-stamped changes the mixer can hold for blocks to come. */
#define BM_MIX_MAX_TIMED 1024u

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
    /*
     * Where direct out j of bus slot k goes: bus_out[k][j][0] its left or
     * only channel, [k][j][1] the right channel of a stereo bus; nframes
     * samples each, NULL = not connected.  Used only while that direct out
     * is switched on (BM_CTL_BUS_OUTPUT).  The bus is ADDED to what is
     * there, after the master has been written: several buses and the
     * master may share a buffer.
     */
    bm_sample_t *bus_out[BM_MAX_BUSES][BM_STRIP_OUTPUTS][2];
    /*
     * Where further output j of the master goes, left and right; used
     * while it is switched on, and ADDED like a direct out, after out_left
     * and out_right have been written.
     */
    bm_sample_t *master_out[BM_STRIP_OUTPUTS][2];
} bm_mix_io;

/* Control thread.  Allocates every strip up to the BM_MAX_* limits and
 * touches the memory; all strips start unused, the master at 0 dB.  NULL
 * when out of memory, for a block size of 0 or above BM_MAX_BLOCK, or for a
 * sample rate of 0. */
bm_mixer *bm_mixer_create(const bm_mixer_config *cfg);

/* Control thread, with the audio stream stopped.  Does not destroy inserted
 * processors: the engine's owner retires them first. */
void bm_mixer_destroy(bm_mixer *m);

/*
 * GLUE, RT.  Applies one control message: BM_CTL_PARAM,
 * BM_CTL_TRACK_CONFIG, BM_CTL_BUS_CONFIG, BM_CTL_TRACK_OUTPUT,
 * BM_CTL_BUS_OUTPUT, BM_CTL_INSERT_SET, BM_CTL_INSERT_BYPASS, BM_CTL_INSERT_PARAM,
 * BM_CTL_INSERT_KEY.  Other types, parameters the
 * mixer does not use (BM_PARAM_SOURCE, BM_PARAM_REC_ARM), parameters of a
 * strip that is switched off and out-of-range slots are ignored.
 *
 * When.  Everything but a stamped BM_CTL_PARAM applies at the first sample
 * of the next block.  A BM_CTL_PARAM whose `frame` is not BM_FRAME_NOW is
 * stamped with an ENGINE frame (the timeline of bm_mix_io.frame; the
 * engine converts the take frames of its timed queue): the ramp to the new
 * value starts on exactly that sample, so the sample before it still has
 * the old gain.  A frame that has already passed means "now".  A frame
 * beyond the next block is kept until its block comes.  Parameter changes
 * always happen in frame order and, on the same frame, in the order they
 * were handed over ("now" being the first frame of the next block).  Up to
 * BM_MIX_MAX_TIMED changes can wait; when one more comes, the one that is
 * due first is applied early and counted (bm_mixer_timed_overflows).
 * Values are limited to their ranges (bm_param_clamp).
 *
 * Strips.  A track or bus switched on by its CONFIG message starts with
 * the model's defaults (0 dB, centre, not muted, not soloed, to master,
 * sends off and post-fader) and fades in from silence; the parameter
 * messages that follow it in the same block set its real values before a
 * sample is heard, and no gain is ever above its target on the way (a
 * strip that starts muted, turned down or not routed to the master is not
 * heard fading in; for the same reason the master itself starts silent
 * and opens in BM_MIX_RAMP_MS, and a track's to_master switch is thrown
 * without a ramp while nothing comes out of the track).  A CONFIG that
 * repeats what the slot already is (the controller re-sends it when only
 * the input routing changes) changes nothing; one that gives a bus slot in
 * use another role (bus / group) changes it in place.  Switching a strip off fades
 * it out as long as its source keeps coming (the engine withdraws a
 * removed track's source in the same block, so in the daemon a removed
 * track ends at the block boundary; a removed bus does fade).  A bus that
 * has gone takes every track's send to its slot with it; the members of a
 * group that has gone, or is no group any more, cross over to the master
 * (BM_MIX_RAMP_FAST_MS) while it fades.  A track's output moved to another
 * place (BM_CTL_TRACK_OUTPUT) crosses over in BM_MIX_RAMP_MS, and so does a
 * bus between the master and a direct out: every output switched on or
 * off fades in that time (BM_CTL_BUS_OUTPUT; a bus switched on starts on
 * the master, and one from which nothing comes is switched unheard; the
 * same for the master's further outputs).  A track changed
 * between mono and stereo keeps its values; its gains move to the other
 * pan law on a ramp, but the signal itself changes with the block.  A bus
 * changed between mono and stereo keeps its values as well, and changes
 * with the block altogether: its signal and, at once, the gains into it
 * and out of it, so that what was in the centre stays where it was.
 *
 * Inserts.  BM_CTL_INSERT_SET puts a prepared processor (bm_insert.h) into
 * a slot of a track, bus or the master, whether the strip is on or not;
 * BM_CTL_INSERT_BYPASS and _PARAM reach the processor in the slot.  Slots
 * run in order, in place, for every segment of a block (so with nframes
 * from 1 to block_frames), on silence as well while the strip is on (an
 * effect's tail), never while it is off.  The master gives its
 * processors 2 channels.  A track or a bus gives them its own count, and
 * runs a processor only while the strip has the channel count it had when
 * the processor was put in: one that was there before a change between
 * mono and stereo is left out until it is replaced (bm_app sends the new
 * ones after the CONFIG, in the same group).  Switching a strip on or off does
 * not touch its slots: whoever removes a strip empties them.  The output
 * of the inserts is sanitised like every strip input (see the top).
 *
 * Side-chains.  BM_CTL_INSERT_KEY keys any insert slot by a track slot: in every segment the processor's process_keyed
 * gets, besides the slot's own input, the track's signal of the same frames
 * before the track's mute, fader and pan; pre-inserts for track targets,
 * post-inserts for bus and master targets (the
 * track's channel count; silence while the slot holds no track or the
 * track has nothing to give).  The key is listened to only: it reaches no
 * sum, no meter and no output.  BM_KEY_SILENT keys it by silence,
 * BM_KEY_SELF (the state after BM_CTL_INSERT_SET) lets the processor
 * listen to its own input, and so does a processor without process_keyed.
 * A key outlives a track switched off and on in its slot (the controller
 * keeps it in step), a strip switched off and on, and a bypass.  Tracks
 * cannot be keyed.
 *
 * Returns NULL, or for BM_CTL_INSERT_SET the processor that left the slot
 * (the engine sends it back to the control side to be destroyed; for a
 * strip or slot that does not exist that is the processor in the message).
 */
void *bm_mixer_rt_apply(bm_mixer *m, const bm_ctl_msg *msg);

/* GLUE, RT.  Mixes one block.  No locks, no allocation, no system calls. */
void bm_mixer_rt_process(bm_mixer *m, const bm_mix_io *io);

/*
 * GLUE, RT.  Copies the levels gathered since the previous call into `out`
 * (the peak, RMS and clip arrays only; the engine fills the rest) and
 * restarts them.  Unused strips, the right input channel of a mono
 * track and the right channel of a mono bus read 0.
 */
void bm_mixer_rt_collect_meters(bm_mixer *m, bm_meter_snapshot *out);

/*
 * The length in frames of the ramp a change of `param` starts at this
 * mixer's sample rate: BM_MIX_RAMP_FAST_MS for BM_PARAM_MUTE and
 * BM_PARAM_SOLO, BM_MIX_RAMP_MS for the others.  The n-th sample after the
 * change (n = 1 .. length) has the gain old + (new - old) * n / length; the
 * last one is the new value exactly.  Any thread.
 */
uint32_t bm_mixer_ramp_frames(const bm_mixer *m, bm_param param);

/*
 * RT (or any thread while the stream is stopped).  True when no gain is
 * moving and no stamped change is waiting: the next block is mixed with
 * constant gains.
 */
bool bm_mixer_rt_settled(const bm_mixer *m);

/* RT (or any thread while the stream is stopped).  Stamped changes that
 * were applied early because BM_MIX_MAX_TIMED of them were waiting. */
uint64_t bm_mixer_timed_overflows(const bm_mixer *m);

/*
 * The pan law, for anyone who needs the same numbers (tests, a UI that
 * draws them): the gains a strip's pan position gives its left and right
 * side.  channels == 1: constant power; otherwise balance.  Pure function.
 * A bus follows the same two laws as a track.
 */
void bm_mixer_pan_gains(uint32_t channels, float pan, float *left, float *right);

#ifdef __cplusplus
}
#endif

#endif /* BREADMIX_BM_MIXER_H */
