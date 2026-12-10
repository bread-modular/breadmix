/*
 * bm_ctl.h - control messages and the lock-free queue that carries them.
 *
 * SHARED, FROZEN (phase 1).  Implemented in src/core/ctl.c, tested in
 * tests/test_ctl.c.
 *
 * The realtime audio thread takes no lock, so nothing may change mixer state
 * behind its back.  Every change travels as one fixed-size bm_ctl_msg
 * through a bm_ctlq (single producer, single consumer) and is applied by the
 * RT thread at the start of a block.  The same message type travels the
 * other way, RT thread to control side, for notifications (BM_EVT_*).
 *
 * The queues of a running engine (see bm_engine.h):
 *
 *   control queue   bm_app (under its lock) -> RT      commands, "now"
 *   timed queue     automation reader       -> RT      replayed parameter
 *                                                      changes stamped with
 *                                                      take frames (a
 *                                                      looping play's own
 *                                                      frames)
 *   event queue     RT -> bm_app                       BM_EVT_* messages
 */
#ifndef BREADMIX_BM_CTL_H
#define BREADMIX_BM_CTL_H

#include "bm_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* BM_CTL_INSERT_KEY: no external key / an external key that is silent. */
#define BM_KEY_SELF   0xFFFFFFFFu
#define BM_KEY_SILENT 0xFFFFFFFEu

typedef enum bm_ctl_type {
    BM_CTL_NOP = 0,

    /* ---- commands: control side -> RT -------------------------------- */

    /*
     * Set a strip parameter.
     *   strip_kind, strip   which strip (slot index)
     *   param               bm_param
     *   index               bus slot for BM_PARAM_SEND / BM_PARAM_SEND_PRE
     *   value.f             the value (dB, pan position, or 0 / 1)
     *   origin              bm_origin
     *   frame               BM_FRAME_NOW, or a take frame on the timed queue
     *   aux                 timed queue only: the play epoch (see
     *                       BM_CTL_TRANSPORT_PLAY)
     * While a take plays, a parameter that its automation has set belongs to
     * the take: a command for it is remembered and reaches the mixer when the
     * play ends.
     */
    BM_CTL_PARAM = 1,

    /*
     * Configure a track slot.
     *   strip      track slot
     *   value.u    0 = slot unused, 1 = mono, 2 = stereo
     *   aux        input routing: low 16 bits = flat input channel of the
     *              left (or only) channel, high 16 bits = right channel;
     *              BM_NO_INPUT (0xFFFF) = not connected
     */
    BM_CTL_TRACK_CONFIG = 2,

    /*
     * Configure a bus slot.  strip = bus slot, value.u = 0 unused, 1 used
     * as a bus (BM_BUS_CONFIG_BUS: send k of every track feeds it), 2 used
     * as a group (BM_BUS_CONFIG_GROUP: the main outputs of the tracks routed
     * to it by BM_CTL_TRACK_OUTPUT feed it; no track sends to it).  A slot
     * that is used already changes its role in place.
     *   aux        its width: 1 = mono, 2 (or 0, as before widths) = stereo.
     *              A slot that is used already changes its width in place.
     */
    BM_CTL_BUS_CONFIG = 3,

    /*
     * Where the master goes.  aux: low 16 bits = output channel of master
     * left, high 16 bits = master right (BM_NO_INPUT = none).
     */
    BM_CTL_OUTPUT_CONFIG = 4,

    /*
     * Put a processor into an insert slot (or clear it).
     *   strip_kind, strip   which strip
     *   index               insert slot, 0..BM_MAX_INSERTS-1
     *   data.ptr            bm_processor *, already prepared; NULL = empty
     * The RT thread swaps the pointer and hands the previous processor back
     * in a BM_EVT_INSERT_RETIRED event; the control side destroys it.
     */
    BM_CTL_INSERT_SET = 5,

    /* Bypass an insert slot.  index = slot, value.u = 0 / 1. */
    BM_CTL_INSERT_BYPASS = 6,

    /* Set one parameter of an inserted processor.
     * index = slot, aux = the processor's parameter number, value.f. */
    BM_CTL_INSERT_PARAM = 7,

    /*
     * Where a track's main output (post-fader, post-pan, switched by
     * BM_PARAM_TO_MASTER) goes: the master, or one group.
     *   strip      track slot
     *   value.u    bus slot of a group (BM_BUS_CONFIG_GROUP), or
     *              BM_NO_GROUP = the master
     * Exclusive: the output goes to one place only, and crosses over from
     * the old place to the new one in BM_MIX_RAMP_MS.  Its sends are not
     * affected.  A slot that is not a group in use means the master.  A
     * track switched on by BM_CTL_TRACK_CONFIG starts on the master.
     */
    BM_CTL_TRACK_OUTPUT = 8,

    /*
     * External side-chain (added after v1): what the detector of the
     * processor in an insert slot listens to.
     *   strip_kind, strip   track, bus or master strip
     *   index               insert slot
     *   value.u             a track slot: that track's signal before mute, fader and pan;
     *                       pre-insert for track targets, post-insert for others;
     *                       BM_KEY_SELF: the slot's own input (as before any
     *                       message);
     *                       BM_KEY_SILENT: external, but nothing comes (the
     *                       track it was keyed by is gone)
     * Applies at the next block, to the processor in the slot (one without
     * process_keyed listens to itself whatever this says).
     * BM_CTL_INSERT_SET leaves the slot BM_KEY_SELF: the key is sent after
     * the processor.
     */
    BM_CTL_INSERT_KEY = 9,

    /* Meter watch: aux = watch index; strip_kind/strip/index = target;
     * data.u64 = stream cookie (0 disables the watch). */
    BM_CTL_INSERT_WATCH = 10,

    /*
     * One of the places a bus (or group) or the master plays, switched on
     * or off.  A bus has its way into the master and BM_STRIP_OUTPUTS
     * direct outs, straight to outputs of the sound card, each with a
     * switch of its own; the master has BM_STRIP_OUTPUTS further outputs
     * besides the two of the settings.
     *   strip_kind BM_STRIP_BUS (strip = bus slot) or BM_STRIP_MASTER
     *   index      BM_OUT_MASTER: the bus's way into the master (a bus
     *              only); otherwise which direct out, 0 ..
     *              BM_STRIP_OUTPUTS - 1
     *   value.u    1 = on, 0 = off
     *   aux        a direct out that is on: low 16 bits = output channel
     *              of the left (or only) channel, high 16 bits = of the
     *              right channel (BM_NO_INPUT = none: that side plays
     *              nowhere)
     * The engine keeps the channels, the mixer the switches: one that
     * changes fades in BM_MIX_RAMP_MS, so a bus moved from the master to a
     * direct out crosses over; other channels for a direct out that is on
     * count from the next block.  A bus switched on by BM_CTL_BUS_CONFIG
     * starts on the master with no direct out.
     */
    BM_CTL_BUS_OUTPUT = 11,

    /*
     * Start recording at the next block (take frame 0 = its first frame).
     * The recorder has been started on the control side before this is
     * sent.  Ignored unless the transport is stopped.
     */
    BM_CTL_TRANSPORT_RECORD = 16,

    /*
     * Start playing at the next block.
     *   data.u64   take frame to start from (with a loop: also the first
     *              frame of the play's own count, see BM_CTL_TRANSPORT_LOOP)
     *   aux        play epoch: a number the control side increases on every
     *              play / seek.  Timed-queue messages carry the epoch they
     *              were read for; the RT thread drops those of another
     *              epoch, so a seek never applies stale automation.
     */
    BM_CTL_TRANSPORT_PLAY = 17,

    /*
     * Stop recording or playing at the next block.
     *   aux        1 = another play follows (a seek): the mixer keeps the
     *              take's values until then.  0 = it goes to the values the
     *              controls have; also when the engine is stopped already,
     *              for a seek that was given up
     */
    BM_CTL_TRANSPORT_STOP = 18,

    /*
     * An edit of the take's mix (bm_take_mix.h): the parameter has this
     * value for the whole play, whatever the take's automation says.  Same
     * fields as BM_CTL_PARAM, for a parameter that is automatable.
     *   aux        1 = the edit, 0 = it is taken back: the parameter goes
     *              to where the automation has it by now, or to its control
     *              when the take has none for it
     * Heard at once while a take plays, else from the next play.
     */
    BM_CTL_TAKE_PARAM = 19,

    /* Forget every edit and every muted lane.  Sent with the transport not
     * playing, before the edits and mutes of the take that is to play next. */
    BM_CTL_TAKE_CLEAR = 20,

    /*
     * An automation lane is muted, or no more: while a take plays with its
     * automation, a muted parameter is neither the take's recorded value
     * nor its edit but follows its control, as if the take had no
     * automation for it.  Same fields as BM_CTL_PARAM (value unused), for a
     * parameter that is automatable.
     *   aux        1 = muted, 0 = heard again: at once while a take plays
     * BM_CTL_TAKE_CLEAR unmutes every lane as well.
     */
    BM_CTL_LANE_MUTE = 21,

    /*
     * The loop of the next play (added with loop playback): the take frames
     * from `start` to `end` - 1 repeat once the play reaches `end`.
     *   data.u64   start
     *   value.u    end, high 32 bits;  aux  end, low 32 bits
     * end <= start = no loop.  Taken up by the next BM_CTL_TRANSPORT_PLAY
     * (bm_app sends it right before it, with the loop bm_playback was given
     * for that play); a loop only counts for a play that starts before its
     * end.  The engine keeps counting the play's frames on: replayed
     * automation and the playback ring are stamped with those, and only
     * what it reports (events, stats, meter snapshots) is the take frame.
     */
    BM_CTL_TRANSPORT_LOOP = 22,

    /* ---- events: RT -> control side ----------------------------------- */

    /*
     * An automation event was replayed: the take has this value now, and so
     * has the mixer unless the parameter is edited (BM_CTL_TAKE_PARAM).
     * Same fields as BM_CTL_PARAM; `frame` is the take frame it was applied
     * at.  The control's own value has not changed, so bm_app's model does
     * not follow this.
     */
    BM_EVT_PARAM = 64,

    /*
     * The transport changed state.
     *   value.u    the new bm_transport_state
     *   frame      engine frame of the first block in the new state
     *   data.u64   take frame: 0 at record start, the start position for
     *              play, the take length (frames recorded / position
     *              reached) for stop
     *   aux        1 = stopped by itself (end of take), else 0
     */
    BM_EVT_TRANSPORT = 65,

    /* An insert slot gave up a processor: data.ptr = bm_processor * to
     * destroy (never NULL). */
    BM_EVT_INSERT_RETIRED = 66
} bm_ctl_type;

/* One control message.  Plain data, 32 bytes on 64-bit targets. */
typedef struct bm_ctl_msg {
    bm_frames_t frame;        /* when: BM_FRAME_NOW or a take frame */
    uint16_t    type;         /* bm_ctl_type */
    uint8_t     strip_kind;   /* bm_strip_kind */
    uint8_t     param;        /* bm_param */
    uint16_t    strip;        /* slot index */
    uint8_t     index;        /* send / insert slot */
    uint8_t     origin;       /* bm_origin */
    union {
        float    f;
        int32_t  i;
        uint32_t u;
    } value;
    uint32_t aux;
    union {
        void    *ptr;
        uint64_t u64;
    } data;
} bm_ctl_msg;

/* BM_CTL_BUS_CONFIG: what a used slot is (value.u). */
#define BM_BUS_CONFIG_BUS   1u
#define BM_BUS_CONFIG_GROUP 2u

/* BM_CTL_BUS_OUTPUT: `index` of a bus's way into the master. */
#define BM_OUT_MASTER 0xFFu

/* BM_CTL_TRACK_OUTPUT: the track's main output goes to the master. */
#define BM_NO_GROUP 0xFFFFu

/* Builds a BM_CTL_PARAM message that applies at the next block. */
static inline bm_ctl_msg bm_ctl_param(bm_strip_kind kind, uint16_t slot,
                                      bm_param param, uint8_t index,
                                      float value, bm_origin origin)
{
    bm_ctl_msg m = { 0 };
    m.frame = BM_FRAME_NOW;
    m.type = BM_CTL_PARAM;
    m.strip_kind = (uint8_t)kind;
    m.param = (uint8_t)param;
    m.strip = slot;
    m.index = index;
    m.origin = (uint8_t)origin;
    m.value.f = value;
    return m;
}

/* Builds a BM_CTL_TRANSPORT_LOOP message (end <= start: no loop). */
static inline bm_ctl_msg bm_ctl_loop(bm_frames_t start, bm_frames_t end)
{
    bm_ctl_msg m = { 0 };
    m.frame = BM_FRAME_NOW;
    m.type = BM_CTL_TRANSPORT_LOOP;
    m.data.u64 = start;
    m.value.u = (uint32_t)(end >> 32);
    m.aux = (uint32_t)end;
    return m;
}

/*
 * The take frame of frame `p` of a play's own count, for a play with the
 * loop `start` .. `end` (end <= start: none) that began before `end`: the
 * same frame up to the loop's end, and then round and round the loop.  The
 * one rule the engine (what it reports) and bm_playback (what it reads)
 * share.
 */
static inline bm_frames_t bm_loop_take_frame(bm_frames_t p, bm_frames_t start, bm_frames_t end)
{
    if (end <= start || p < end) return p;
    return start + (p - end) % (end - start);
}

/* ------------------------------------------------------------------------
 * bm_ctlq: SPSC queue of bm_ctl_msg
 *
 * One producer thread, one consumer thread, no locks, no allocation after
 * create.  When several control threads feed one queue they must serialise
 * themselves with a mutex (bm_app does); the consumer side never waits.
 * --------------------------------------------------------------------- */

typedef struct bm_ctlq bm_ctlq;

/* Creates a queue for at least `min_capacity` messages (rounded up to a
 * power of two).  NULL when out of memory.  Not RT-safe. */
bm_ctlq *bm_ctlq_create(uint32_t min_capacity);

/* NULL is allowed.  Not RT-safe. */
void bm_ctlq_destroy(bm_ctlq *q);

/* Producer.  Returns false, and counts a drop, when the queue is full. */
bool bm_ctlq_push(bm_ctlq *q, const bm_ctl_msg *msg);

/*
 * Producer.  All `n` messages or none: they become visible to the consumer
 * together, so a consumer that takes what it finds at one moment (as the
 * engine does at the start of a block) never sees a part of the group.
 * Returns false, and counts n drops, when there is not room for all.
 */
bool bm_ctlq_push_n(bm_ctlq *q, const bm_ctl_msg *msgs, uint32_t n);

/* Consumer.  Returns false when the queue is empty. */
bool bm_ctlq_pop(bm_ctlq *q, bm_ctl_msg *out);

/*
 * Consumer.  The oldest message without removing it, or NULL when empty.
 * The pointer is valid until the next bm_ctlq_pop / bm_ctlq_discard.
 */
const bm_ctl_msg *bm_ctlq_peek(bm_ctlq *q);

/* Consumer.  Removes the oldest message (after a peek).  No-op if empty. */
void bm_ctlq_discard(bm_ctlq *q);

/* Any thread.  Messages waiting (may be out of date at once). */
uint32_t bm_ctlq_count(bm_ctlq *q);

uint32_t bm_ctlq_capacity(bm_ctlq *q);

/* Any thread.  Pushes refused because the queue was full, since create. */
uint64_t bm_ctlq_dropped(bm_ctlq *q);

#ifdef __cplusplus
}
#endif

#endif /* BREADMIX_BM_CTL_H */
