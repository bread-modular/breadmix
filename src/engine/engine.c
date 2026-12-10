/*
 * engine.c - the realtime engine (see bm_engine.h).
 *
 * Everything in bm_engine_process and below it runs on the audio thread:
 * no locks, no allocation, no system calls except reading the clock.
 */
#include "breadmix/bm_engine.h"

#include "breadmix/bm_platform.h"
#include "breadmix/bm_ring.h"
#include "breadmix/bm_source_fade.h"
#include "breadmix/bm_util.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#define CTL_QUEUE_LEN   4096   /* a full resync of 64 tracks is ~1600 msgs */
#define TIMED_QUEUE_LEN 8192
#define EVENT_QUEUE_LEN 4096
#define METER_BACKLOG   8      /* snapshots kept for a slow reader */
#define HELD_EVENTS     32     /* must-deliver events waiting for room */

typedef struct rt_track {
    uint8_t  channels;         /* 0 = slot unused */
    uint8_t  source;           /* bm_source */
    bool     armed;
    uint16_t in[2];            /* flat input channel or BM_NO_INPUT */
    /* The source is made gradual (bm_source_fade.h): the live input, the
     * take and the input the track had before its last change each have a
     * gain that moves to 0 or 1.  While none moves the source is one of
     * the buffers itself. */
    uint16_t old_in[2];
    float    g_live, g_take, g_old;
    uint32_t closing;          /* removed: frames its source still comes, */
                               /* while the mixer fades the strip out     */
    bool     fresh;            /* configured in this block: its source    */
                               /* switch is set, not faded                */
} rt_track;

/* What the replay and the user have of one strip (see "the take's values
 * and the user's" below).  One bit and one value per automatable parameter:
 * AUTO_SEND + k is the send to bus k, the others are their bm_param. */
#define AUTO_PARAMS 16
#define AUTO_SEND   8
#define AUTO_ALL    0xFFFFu

typedef struct rt_auto {
    uint16_t held;                /* the mixer has the take's value      */
    uint16_t skip;                /* the replay does not reach it        */
    uint16_t edited;              /* the take's value is edit[], always  */
    uint16_t replayed;            /* take[] is from this play            */
    uint16_t muted;               /* BM_CTL_LANE_MUTE: never held        */
    float    user[AUTO_PARAMS];   /* where the control stands: the mixer */
                                  /* has this one unless it is held      */
    float    edit[AUTO_PARAMS];   /* BM_CTL_TAKE_PARAM                   */
    float    take[AUTO_PARAMS];   /* what the automation said last       */
} rt_auto;

struct bm_engine {
    bm_ctlq *ctl_q;
    bm_ctlq *timed_q;
    bm_ctlq *evt_q;
    bm_ring *meter_ring;

    /* set by prepare, read-only while the stream runs */
    bm_audio_stream_info info;
    bm_engine_modules    mod;
    uint32_t             meter_interval;   /* frames between snapshots */
    uint64_t             period_ns;
    bm_sample_t         *play_mem;
    bm_sample_t         *src_mem;
    uint32_t             fade_frames;      /* bm_source_fade_frames */
    float                fade_step;

    /* ---- realtime thread only ---- */
    rt_track     track[BM_MAX_TRACKS];
    uint16_t     out_left, out_right;
    /* Direct outs of the buses and further outputs of the master: the
     * output channel of each side, or BM_NO_INPUT.  One that is switched
     * off keeps its channels for out_hold frames more (`hold` counts them
     * down), while the mixer fades it. */
    uint16_t     bus_out[BM_MAX_BUSES][BM_STRIP_OUTPUTS][2];
    uint32_t     bus_hold[BM_MAX_BUSES][BM_STRIP_OUTPUTS];
    uint16_t     master_out[BM_STRIP_OUTPUTS][2];
    uint32_t     master_hold[BM_STRIP_OUTPUTS];
    uint32_t     out_hold;                 /* frames of the mixer's longest fade */
    uint8_t      bus_role[BM_MAX_BUSES];   /* BM_BUS_CONFIG_* of the slot, 0 = unused */
    uint32_t     state;                    /* bm_transport_state */
    bm_frames_t  pos;                      /* take frame of the next block */
    uint32_t     epoch;                    /* of the current / last play */
    /* The loop (BM_CTL_TRANSPORT_LOOP): the one for the next play, and the
     * one of the play that runs (end 0 = none).  While a play loops, `pos`
     * counts the play's frames on; rt_take_frame is the take frame. */
    bm_frames_t  loop_next_start, loop_next_end;
    bm_frames_t  loop_start, loop_end;
    bool         stopping;                 /* playing out the fade before a stop */
    uint32_t     stop_left;                /* frames of it left */
    bool         stop_keep;                /* ... and a play follows it */
    rt_auto      auto_track[BM_MAX_TRACKS];
    rt_auto      auto_bus[BM_MAX_BUSES];
    rt_auto      auto_master;
    /* the tracks of the take being recorded, latched at record start */
    uint32_t     rec_n;
    uint8_t      rec_slot[BM_MAX_TRACKS];
    uint8_t      rec_channels[BM_MAX_TRACKS];
    uint16_t     rec_in[BM_MAX_TRACKS][2];
    const bm_sample_t *rec_chans[BM_MAX_TRACKS * BM_MAX_TRACK_CHANNELS];
    bm_sample_t *play_bufs[BM_MAX_TRACKS][BM_MAX_TRACK_CHANNELS];
    bm_sample_t *src_bufs[BM_MAX_TRACKS][BM_MAX_TRACK_CHANNELS];
    bm_mix_io    io;
    uint32_t     meter_count;
    bm_meter_snapshot snap;
    float        load_avg;
    /* events that must not be lost, waiting for room in the event queue */
    bm_ctl_msg   held[HELD_EVENTS];
    uint32_t     held_n;

    /* ---- written by the realtime thread, read by anyone ---- */
    atomic_uint_fast64_t st_frames, st_blocks, st_xruns;
    atomic_uint_fast64_t st_rec_dropped_blocks, st_rec_dropped_frames;
    atomic_uint_fast64_t st_evt_dropped;
    atomic_uint_fast64_t st_transport_frame;
    atomic_uint_fast32_t st_transport_state;
    atomic_uint_fast32_t st_load_bits, st_load_peak_bits;   /* floats */
};

static uint32_t float_bits(float f)
{
    uint32_t u;
    memcpy(&u, &f, sizeof u);
    return u;
}

static float bits_float(uint32_t u)
{
    float f;
    memcpy(&f, &u, sizeof f);
    return f;
}

bm_engine *bm_engine_create(void)
{
    bm_engine *e = calloc(1, sizeof *e);
    if (!e) return NULL;
    e->ctl_q = bm_ctlq_create(CTL_QUEUE_LEN);
    e->timed_q = bm_ctlq_create(TIMED_QUEUE_LEN);
    e->evt_q = bm_ctlq_create(EVENT_QUEUE_LEN);
    e->meter_ring = bm_ring_create(METER_BACKLOG * sizeof(bm_meter_snapshot));
    if (!e->ctl_q || !e->timed_q || !e->evt_q || !e->meter_ring) {
        bm_engine_destroy(e);
        return NULL;
    }
    e->out_left = 0;
    e->out_right = 1;
    memset(e->bus_out, 0xFF, sizeof e->bus_out);   /* BM_NO_INPUT */
    memset(e->master_out, 0xFF, sizeof e->master_out);
    bm_mem_touch(e, sizeof *e);     /* calloc touches nothing */
    return e;
}

void bm_engine_destroy(bm_engine *e)
{
    if (!e) return;
    bm_ctlq_destroy(e->ctl_q);
    bm_ctlq_destroy(e->timed_q);
    bm_ctlq_destroy(e->evt_q);
    bm_ring_destroy(e->meter_ring);
    free(e->play_mem);
    free(e->src_mem);
    free(e);
}

/* A strip as the mixer begins it: 0 dB, centre, sends off, nothing held. */
static void rt_auto_reset(rt_auto *a)
{
    memset(a, 0, sizeof *a);
    for (uint32_t k = 0; k < BM_MAX_BUSES; k++) a->user[AUTO_SEND + k] = BM_GAIN_MIN_DB;
}

int bm_engine_prepare(bm_engine *e, const bm_audio_stream_info *info,
                      const bm_engine_modules *modules)
{
    if (!e || !info) return BM_ERR_INVALID;
    if (info->block_frames == 0 || info->block_frames > BM_MAX_BLOCK ||
        info->sample_rate == 0 || info->n_in > BM_MAX_INPUTS ||
        info->n_out > BM_MAX_OUTPUTS)
        return BM_ERR_INVALID;

    const size_t n = info->block_frames;
    /* calloc touches nothing; these are touched below, before the stream
     * starts, by being written. */
    bm_sample_t *mem = malloc((size_t)BM_MAX_TRACKS * BM_MAX_TRACK_CHANNELS * n * sizeof *mem);
    bm_sample_t *smem = malloc((size_t)BM_MAX_TRACKS * BM_MAX_TRACK_CHANNELS * n * sizeof *smem);
    if (!mem || !smem) {
        free(mem);
        free(smem);
        return BM_ERR_NOMEM;
    }
    memset(mem, 0, (size_t)BM_MAX_TRACKS * BM_MAX_TRACK_CHANNELS * n * sizeof *mem);
    memset(smem, 0, (size_t)BM_MAX_TRACKS * BM_MAX_TRACK_CHANNELS * n * sizeof *smem);
    /* (a compiler may make calloc of malloc + memset: see bm_mem_touch) */
    bm_mem_touch(mem, (size_t)BM_MAX_TRACKS * BM_MAX_TRACK_CHANNELS * n * sizeof *mem);
    bm_mem_touch(smem, (size_t)BM_MAX_TRACKS * BM_MAX_TRACK_CHANNELS * n * sizeof *smem);
    free(e->play_mem);
    free(e->src_mem);
    e->play_mem = mem;
    e->src_mem = smem;
    for (uint32_t s = 0; s < BM_MAX_TRACKS; s++)
        for (uint32_t c = 0; c < BM_MAX_TRACK_CHANNELS; c++) {
            e->play_bufs[s][c] = mem + ((size_t)s * BM_MAX_TRACK_CHANNELS + c) * n;
            e->src_bufs[s][c] = smem + ((size_t)s * BM_MAX_TRACK_CHANNELS + c) * n;
        }
    e->fade_frames = bm_source_fade_frames(info->sample_rate);
    e->fade_step = 1.0f / (float)e->fade_frames;

    e->info = *info;
    if (modules) e->mod = *modules;
    else memset(&e->mod, 0, sizeof e->mod);

    e->meter_interval = info->sample_rate / BM_METER_RATE_HZ;
    if (e->meter_interval < info->block_frames) e->meter_interval = info->block_frames;
    e->period_ns = (uint64_t)info->block_frames * 1000000000ull / info->sample_rate;

    memset(e->track, 0, sizeof e->track);
    for (uint32_t s = 0; s < BM_MAX_TRACKS; s++) {
        rt_track *t = &e->track[s];
        t->in[0] = t->in[1] = t->old_in[0] = t->old_in[1] = BM_NO_INPUT;
        t->g_live = 1.0f;
    }
    e->stopping = false;
    e->stop_left = 0;
    e->stop_keep = false;
    for (uint32_t s = 0; s < BM_MAX_TRACKS; s++) rt_auto_reset(&e->auto_track[s]);
    for (uint32_t k = 0; k < BM_MAX_BUSES; k++) rt_auto_reset(&e->auto_bus[k]);
    rt_auto_reset(&e->auto_master);
    e->out_left = 0;
    e->out_right = 1;
    memset(e->bus_out, 0xFF, sizeof e->bus_out);   /* BM_NO_INPUT */
    memset(e->master_out, 0xFF, sizeof e->master_out);
    memset(e->bus_hold, 0, sizeof e->bus_hold);
    memset(e->master_hold, 0, sizeof e->master_hold);
    e->out_hold = (uint32_t)((uint64_t)info->sample_rate * BM_MIX_RAMP_MS / 1000u) + 1;
    memset(e->bus_role, 0, sizeof e->bus_role);
    e->state = BM_TRANSPORT_STOPPED;
    e->pos = 0;
    e->loop_next_start = e->loop_next_end = 0;
    e->loop_start = e->loop_end = 0;
    e->rec_n = 0;
    e->meter_count = 0;
    e->load_avg = 0.0f;
    e->held_n = 0;
    memset(&e->io, 0, sizeof e->io);

    atomic_store(&e->st_frames, 0);
    atomic_store(&e->st_blocks, 0);
    atomic_store(&e->st_xruns, 0);
    atomic_store(&e->st_rec_dropped_blocks, 0);
    atomic_store(&e->st_rec_dropped_frames, 0);
    atomic_store(&e->st_evt_dropped, 0);
    atomic_store(&e->st_transport_frame, 0);
    atomic_store(&e->st_transport_state, BM_TRANSPORT_STOPPED);
    atomic_store(&e->st_load_bits, float_bits(0.0f));
    atomic_store(&e->st_load_peak_bits, float_bits(0.0f));
    return BM_OK;
}

bm_ctlq *bm_engine_ctl_queue(bm_engine *e)
{
    return e->ctl_q;
}

bm_ctlq *bm_engine_timed_queue(bm_engine *e)
{
    return e->timed_q;
}

bm_ctlq *bm_engine_event_queue(bm_engine *e)
{
    return e->evt_q;
}

bool bm_engine_read_meters(bm_engine *e, bm_meter_snapshot *out)
{
    return bm_ring_read(e->meter_ring, out, sizeof *out);
}

void bm_engine_get_stats(bm_engine *e, bm_engine_stats *out)
{
    memset(out, 0, sizeof *out);
    out->frames = atomic_load_explicit(&e->st_frames, memory_order_relaxed);
    out->blocks = atomic_load_explicit(&e->st_blocks, memory_order_relaxed);
    out->xruns = atomic_load_explicit(&e->st_xruns, memory_order_relaxed);
    out->rec_dropped_blocks = atomic_load_explicit(&e->st_rec_dropped_blocks, memory_order_relaxed);
    out->rec_dropped_frames = atomic_load_explicit(&e->st_rec_dropped_frames, memory_order_relaxed);
    out->ctl_dropped = bm_ctlq_dropped(e->ctl_q);
    out->timed_dropped = bm_ctlq_dropped(e->timed_q);
    out->evt_dropped = atomic_load_explicit(&e->st_evt_dropped, memory_order_relaxed);
    out->load = bits_float((uint32_t)atomic_load_explicit(&e->st_load_bits, memory_order_relaxed));
    out->load_peak = bits_float((uint32_t)atomic_load_explicit(
        &e->st_load_peak_bits, memory_order_relaxed));
    out->transport_state = (uint32_t)atomic_load_explicit(&e->st_transport_state, memory_order_relaxed);
    out->transport_frame = atomic_load_explicit(&e->st_transport_frame, memory_order_relaxed);
}

/* A peak that lands between the caller's read and this reset is lost; for
 * a display that is fine. */
void bm_engine_reset_load_peak(bm_engine *e)
{
    atomic_store_explicit(&e->st_load_peak_bits, float_bits(0.0f), memory_order_relaxed);
}

/* ------------------------------------------------------------------------
 * Realtime thread
 * --------------------------------------------------------------------- */

/* Where in the take the transport is: what is reported, as opposed to
 * `pos`, which a looping play counts on with. */
static bm_frames_t rt_take_frame(const bm_engine *e)
{
    return bm_loop_take_frame(e->pos, e->loop_start, e->loop_end);
}

/* An event the control side can do without (a replayed parameter change):
 * dropped and counted when the event queue is full. */
static void rt_event(bm_engine *e, const bm_ctl_msg *ev)
{
    if (!bm_ctlq_push(e->evt_q, ev))
        atomic_fetch_add_explicit(&e->st_evt_dropped, 1, memory_order_relaxed);
}

/* Delivers the held events, oldest first, as far as the queue has room. */
static void rt_flush_held(bm_engine *e)
{
    uint32_t done = 0;
    while (done < e->held_n && bm_ctlq_push(e->evt_q, &e->held[done])) done++;
    if (done == 0) return;
    e->held_n -= done;
    memmove(e->held, e->held + done, e->held_n * sizeof e->held[0]);
}

uint32_t bm_engine_flush_events(bm_engine *e)
{
    rt_flush_held(e);
    return e->held_n;
}

/*
 * An event the control side must get: a transport change (bm_app's state
 * follows it) or a retired insert processor (it owns memory).  When the
 * event queue is full the event is held here and delivered by a later
 * block, after the events held before it.  Only when HELD_EVENTS of them
 * are waiting, which means nobody has read the queue for a long time, is
 * one lost and counted.
 */
static void rt_event_must(bm_engine *e, const bm_ctl_msg *ev)
{
    if (e->held_n == 0 && bm_ctlq_push(e->evt_q, ev)) return;
    if (e->held_n < HELD_EVENTS) {
        e->held[e->held_n++] = *ev;
        return;
    }
    atomic_fetch_add_explicit(&e->st_evt_dropped, 1, memory_order_relaxed);
}

static void rt_transport_event(bm_engine *e, bm_frames_t engine_frame,
                               bm_frames_t take_frame, bool by_itself)
{
    bm_ctl_msg ev;
    memset(&ev, 0, sizeof ev);
    ev.type = BM_EVT_TRANSPORT;
    ev.frame = engine_frame;
    ev.value.u = e->state;
    ev.aux = by_itself ? 1u : 0u;
    ev.data.u64 = take_frame;
    rt_event_must(e, &ev);
}

/* ---- the take's values and the user's ------------------------------------
 *
 * While a take plays with its automation, the mixer runs on the take's
 * values and the controls stay the user's.  The first replayed change of a
 * parameter (a play begins with one for every parameter of the take) makes
 * the take hold it: from then on a move by hand, by page or by controller,
 * is only remembered in rt_auto.user.  When the play ends, every held
 * parameter goes to where its control stands by then.  What the take has no
 * automation for is never held and follows the hand at once.
 *
 * An edit of the take's mix is held from the first sample of the play on,
 * with its own value; the replay of that parameter goes on unheard, so that
 * an edit that is taken back leads to where the automation is by then.
 *
 * A muted lane (BM_CTL_LANE_MUTE) is never held: its parameter follows the
 * hand as if the take had no automation for it.  Its replay goes on unheard,
 * so that a lane that is heard again goes to where the automation is.
 *
 * A strip that appears in a slot during a play has no part in the take:
 * what is still queued for the slot is skipped until the next play.
 */

/* The parameter's place in rt_auto, -1 for one that is not automated. */
static int rt_auto_index(const bm_ctl_msg *m)
{
    if (!bm_param_is_automatable((bm_param)m->param)) return -1;
    if (m->param == BM_PARAM_SEND) return m->index < BM_MAX_BUSES ? AUTO_SEND + m->index : -1;
    return m->param;
}

static rt_auto *rt_auto_of(bm_engine *e, const bm_ctl_msg *m)
{
    switch (m->strip_kind) {
    case BM_STRIP_TRACK:  return m->strip < BM_MAX_TRACKS ? &e->auto_track[m->strip] : NULL;
    case BM_STRIP_BUS:    return m->strip < BM_MAX_BUSES ? &e->auto_bus[m->strip] : NULL;
    case BM_STRIP_MASTER: return &e->auto_master;
    default:              return NULL;
    }
}

/* Parameter i of a strip has this value in the mixer from this block on. */
static void rt_auto_put(bm_engine *e, bm_strip_kind kind, uint16_t slot, int i, float value)
{
    const bool send = i >= AUTO_SEND;
    const bm_ctl_msg m = bm_ctl_param(kind, slot, send ? BM_PARAM_SEND : (bm_param)i,
                                      send ? (uint8_t)(i - AUTO_SEND) : 0, value,
                                      BM_ORIGIN_INTERNAL);
    if (e->mod.mixer) bm_mixer_rt_apply(e->mod.mixer, &m);
}

static void rt_give_back_strip(bm_engine *e, bm_strip_kind kind, uint16_t slot, rt_auto *a)
{
    for (int i = 0; a->held && i < AUTO_PARAMS; i++) {
        if (!(a->held & (1u << i))) continue;
        a->held &= (uint16_t)~(1u << i);
        rt_auto_put(e, kind, slot, i, a->user[i]);
    }
}

/* The mixer goes to where the controls stand. */
static void rt_give_back(bm_engine *e)
{
    for (uint16_t s = 0; s < BM_MAX_TRACKS; s++)
        rt_give_back_strip(e, BM_STRIP_TRACK, s, &e->auto_track[s]);
    for (uint16_t k = 0; k < BM_MAX_BUSES; k++)
        rt_give_back_strip(e, BM_STRIP_BUS, k, &e->auto_bus[k]);
    rt_give_back_strip(e, BM_STRIP_MASTER, 0, &e->auto_master);
}

/* A play begins: nothing of the one before it counts any more, except the
 * edits, which the control side has sent for this one. */
static void rt_auto_begin(bm_engine *e, bm_strip_kind kind, uint16_t slot, rt_auto *a)
{
    a->skip = 0;
    a->replayed = 0;
    for (int i = 0; a->edited && i < AUTO_PARAMS; i++) {
        if (!(a->edited & (1u << i)) || (a->muted & (1u << i))) continue;
        a->held |= (uint16_t)(1u << i);
        rt_auto_put(e, kind, slot, i, a->edit[i]);
    }
}

static void rt_take_param(bm_engine *e, const bm_ctl_msg *m)
{
    const int i = rt_auto_index(m);
    rt_auto *a = i >= 0 ? rt_auto_of(e, m) : NULL;
    if (!a) return;
    const uint16_t bit = (uint16_t)(1u << i);
    const bool playing = e->state == BM_TRANSPORT_PLAYING;
    if (m->aux) {
        a->edited |= bit;
        a->edit[i] = m->value.f;
        if (!playing || (a->muted & bit)) return;
        a->held |= bit;
        rt_auto_put(e, (bm_strip_kind)m->strip_kind, m->strip, i, a->edit[i]);
    } else if (a->edited & bit) {
        a->edited &= (uint16_t)~bit;
        if (!playing || (a->muted & bit)) return;
        const bool take = (a->replayed & bit) != 0;
        if (!take) a->held &= (uint16_t)~bit;
        rt_auto_put(e, (bm_strip_kind)m->strip_kind, m->strip, i, take ? a->take[i] : a->user[i]);
    }
}

static void rt_lane_mute(bm_engine *e, const bm_ctl_msg *m)
{
    const int i = rt_auto_index(m);
    rt_auto *a = i >= 0 ? rt_auto_of(e, m) : NULL;
    if (!a) return;
    const uint16_t bit = (uint16_t)(1u << i);
    const bool playing = e->state == BM_TRANSPORT_PLAYING;
    const bm_strip_kind kind = (bm_strip_kind)m->strip_kind;
    if (m->aux) {
        if (a->muted & bit) return;
        a->muted |= bit;
        if (!(a->held & bit)) return;
        a->held &= (uint16_t)~bit;
        rt_auto_put(e, kind, m->strip, i, a->user[i]);
    } else {
        if (!(a->muted & bit)) return;
        a->muted &= (uint16_t)~bit;
        if (!playing || (a->skip & bit)) return;
        if (a->edited & bit) {
            a->held |= bit;
            rt_auto_put(e, kind, m->strip, i, a->edit[i]);
        } else if (a->replayed & bit) {
            a->held |= bit;
            rt_auto_put(e, kind, m->strip, i, a->take[i]);
        }
    }
}

static void rt_stop(bm_engine *e, bm_frames_t engine_frame, bool by_itself)
{
    /* Between the two halves of a seek the mixer keeps the take's values:
     * the user's would be heard for a moment at every seek. */
    if (by_itself || !e->stop_keep) rt_give_back(e);
    e->state = BM_TRANSPORT_STOPPED;
    e->stopping = false;
    e->stop_left = 0;
    e->stop_keep = false;
    rt_transport_event(e, engine_frame, rt_take_frame(e), by_itself);
}

/* The track in a slot is no more: its routing and its fades go. */
static void rt_track_clear(rt_track *t)
{
    t->channels = 0;
    t->source = BM_SOURCE_LIVE;
    t->armed = false;
    t->in[0] = t->in[1] = t->old_in[0] = t->old_in[1] = BM_NO_INPUT;
    t->g_live = 1.0f;
    t->g_take = t->g_old = 0.0f;
    t->closing = 0;
    t->fresh = false;
}

/* True while a take track is still to be heard: a stop waits for the fade. */
static bool rt_take_audible(const bm_engine *e)
{
    for (uint32_t s = 0; s < BM_MAX_TRACKS; s++)
        if (e->track[s].channels && e->track[s].g_take > 0.0f) return true;
    return false;
}

/* A replayed change did not come through bm_app: tell it. */
static void rt_report_replayed(bm_engine *e, const bm_ctl_msg *m)
{
    bm_ctl_msg ev = *m;
    ev.type = BM_EVT_PARAM;
    ev.frame = rt_take_frame(e);
    rt_event(e, &ev);
}

/* Applies one message before a block is processed.  `engine_frame` is the
 * frame of that block's first sample, e->pos its take frame (in a play
 * that loops: the play's own count, which the timed queue is stamped with). */
/* A direct out (or a further output of the master) is switched off: its
 * channels go when the mixer has faded it.  One that is off already, or
 * on its way, stays as it is. */
static void rt_out_release(const bm_engine *e, const uint16_t out[2], uint32_t *hold)
{
    if (*hold == 0 && (out[0] != BM_NO_INPUT || out[1] != BM_NO_INPUT)) *hold = e->out_hold;
}

/* `n` frames were mixed: the outputs that have faded give up their
 * channels. */
static void rt_out_age(uint16_t out[2], uint32_t *hold, uint32_t n)
{
    if (*hold == 0) return;
    if (*hold > n) {
        *hold -= n;
    } else {
        *hold = 0;
        out[0] = out[1] = BM_NO_INPUT;
    }
}

static void rt_apply(bm_engine *e, const bm_ctl_msg *m, bm_frames_t engine_frame)
{
    switch (m->type) {
    case BM_CTL_PARAM:
        if (m->strip_kind == BM_STRIP_TRACK && m->strip < BM_MAX_TRACKS) {
            /* The two track parameters that are the engine's own. */
            if (m->param == BM_PARAM_SOURCE) {
                rt_track *t = &e->track[m->strip];
                t->source = m->value.f >= 0.5f ? BM_SOURCE_TAKE : BM_SOURCE_LIVE;
                /* The values a new track arrives with are where it starts
                 * (the mixer fades the strip in), not a move to fade. */
                if (t->fresh) t->g_live = t->source == BM_SOURCE_LIVE ? 1.0f : 0.0f;
            }
            else if (m->param == BM_PARAM_REC_ARM)
                e->track[m->strip].armed = m->value.f >= 0.5f;
        }
        /* Where a control stands is remembered; the mixer hears of it when
         * the take does not hold the parameter (see rt_auto_index). */
        if (m->origin != BM_ORIGIN_AUTOMATION) {
            const int i = rt_auto_index(m);
            rt_auto *a = i >= 0 ? rt_auto_of(e, m) : NULL;
            if (a) {
                a->user[i] = m->value.f;
                if (a->held & (1u << i)) break;
            }
        }
        if (e->mod.mixer) {
            if (m->frame == BM_FRAME_NOW) {
                bm_mixer_rt_apply(e->mod.mixer, m);
            } else {
                /* A replayed change carries its take frame.  The mixer
                 * works on engine frames: hand it the engine frame of the
                 * same sample, so the change starts there and not at the
                 * block boundary.  One that is late starts now. */
                bm_ctl_msg at = *m;
                at.frame = engine_frame + (m->frame > e->pos ? m->frame - e->pos : 0);
                bm_mixer_rt_apply(e->mod.mixer, &at);
            }
        }

        /* Same counter as the audio handed to the recorder below. */
        if (e->state == BM_TRANSPORT_RECORDING && e->mod.automation &&
            m->origin != BM_ORIGIN_AUTOMATION && bm_param_is_automatable((bm_param)m->param))
            bm_automation_rt_capture(e->mod.automation, e->pos, m);

        if (m->origin == BM_ORIGIN_AUTOMATION) rt_report_replayed(e, m);
        break;

    case BM_CTL_TRACK_CONFIG:
        if (m->strip < BM_MAX_TRACKS) {
            rt_track *t = &e->track[m->strip];
            const uint8_t ch = m->value.u <= BM_MAX_TRACK_CHANNELS ? (uint8_t)m->value.u : 0;
            const uint16_t in0 = (uint16_t)(m->aux & 0xFFFFu), in1 = (uint16_t)(m->aux >> 16);
            if (ch == 0) {
                /* Removed.  The mixer fades the strip out; its source keeps
                 * coming until that is done, then the slot is empty. */
                if (t->channels && !t->closing) {
                    t->closing = e->fade_frames;
                    t->armed = false;
                }
            } else if (t->channels == 0 || t->closing) {
                /* A new track in the slot (the mixer fades it in).  It has
                 * no part in a take that is playing. */
                rt_track_clear(t);
                t->channels = ch;
                t->in[0] = in0;
                t->in[1] = in1;
                t->fresh = true;
                rt_auto_reset(&e->auto_track[m->strip]);
                e->auto_track[m->strip].skip = AUTO_ALL;
            } else {
                /* Another input or channel count: the old input fades out
                 * as the new one fades in. */
                if (in0 != t->in[0] || in1 != t->in[1] || ch != t->channels) {
                    t->old_in[0] = t->in[0];
                    t->old_in[1] = t->channels > 1 ? t->in[1] : BM_NO_INPUT;
                    t->g_old = t->g_live;
                    t->g_live = 0.0f;
                }
                t->channels = ch;
                t->in[0] = in0;
                t->in[1] = in1;
            }
        }
        if (e->mod.mixer) bm_mixer_rt_apply(e->mod.mixer, m);
        break;

    case BM_CTL_OUTPUT_CONFIG:
        e->out_left = (uint16_t)(m->aux & 0xFFFFu);
        e->out_right = (uint16_t)(m->aux >> 16);
        break;

    case BM_CTL_BUS_CONFIG:
        /* A bus that appears during a play is not the take's bus, and the
         * sends to it are not the take's sends.  One that is there already
         * and only changes its width stays the take's. */
        if (m->strip < BM_MAX_BUSES && m->value.u && e->bus_role[m->strip] != (uint8_t)m->value.u) {
            const uint16_t send = (uint16_t)(1u << (AUTO_SEND + m->strip));
            rt_auto_reset(&e->auto_bus[m->strip]);
            e->auto_bus[m->strip].skip = AUTO_ALL;
            for (uint32_t s = 0; s < BM_MAX_TRACKS; s++) {
                e->auto_track[s].held &= (uint16_t)~send;
                e->auto_track[s].edited &= (uint16_t)~send;
                e->auto_track[s].replayed &= (uint16_t)~send;
                e->auto_track[s].skip |= send;
            }
        }
        if (m->strip < BM_MAX_BUSES) {
            e->bus_role[m->strip] = (uint8_t)m->value.u;
            /* A slot that is given up has no direct out once it has faded. */
            for (uint32_t j = 0; !m->value.u && j < BM_STRIP_OUTPUTS; j++)
                rt_out_release(e, e->bus_out[m->strip][j], &e->bus_hold[m->strip][j]);
        }
        if (e->mod.mixer) bm_mixer_rt_apply(e->mod.mixer, m);
        break;

    case BM_CTL_BUS_OUTPUT:
        /* The channels are the engine's, the switches are the mixer's. */
        if (m->index < BM_STRIP_OUTPUTS) {
            uint16_t *out = NULL;
            uint32_t *hold = NULL;
            if (m->strip_kind == BM_STRIP_MASTER) {
                out = e->master_out[m->index];
                hold = &e->master_hold[m->index];
            } else if (m->strip_kind == BM_STRIP_BUS && m->strip < BM_MAX_BUSES) {
                out = e->bus_out[m->strip][m->index];
                hold = &e->bus_hold[m->strip][m->index];
            }
            if (out && m->value.u) {
                out[0] = (uint16_t)(m->aux & 0xFFFFu);
                out[1] = (uint16_t)(m->aux >> 16);
                *hold = 0;
            } else if (out) {
                rt_out_release(e, out, hold);
            }
        }
        if (e->mod.mixer) bm_mixer_rt_apply(e->mod.mixer, m);
        break;

    case BM_CTL_INSERT_WATCH:
    case BM_CTL_INSERT_BYPASS:
    case BM_CTL_INSERT_PARAM:
    case BM_CTL_TRACK_OUTPUT:          /* the mixer's alone */
    case BM_CTL_INSERT_KEY:
        if (e->mod.mixer) bm_mixer_rt_apply(e->mod.mixer, m);
        break;

    case BM_CTL_INSERT_SET: {
        /* Without a mixer nobody can host the processor: give it back. */
        void *retired = e->mod.mixer ? bm_mixer_rt_apply(e->mod.mixer, m) : m->data.ptr;
        if (retired) {
            bm_ctl_msg ev;
            memset(&ev, 0, sizeof ev);
            ev.type = BM_EVT_INSERT_RETIRED;
            ev.frame = engine_frame;
            ev.strip_kind = m->strip_kind;
            ev.strip = m->strip;
            ev.index = m->index;
            ev.data.ptr = retired;
            rt_event_must(e, &ev);
        }
        break;
    }

    case BM_CTL_TRANSPORT_RECORD:
        if (e->state != BM_TRANSPORT_STOPPED) break;   /* no overdubbing */
        rt_give_back(e);               /* a take begins with the user's mix */
        e->rec_n = 0;
        for (uint32_t s = 0; s < BM_MAX_TRACKS; s++) {
            const rt_track *t = &e->track[s];
            if (t->channels == 0 || t->closing || !t->armed) continue;
            e->rec_slot[e->rec_n] = (uint8_t)s;
            e->rec_channels[e->rec_n] = t->channels;
            e->rec_in[e->rec_n][0] = t->in[0];
            e->rec_in[e->rec_n][1] = t->in[1];
            e->rec_n++;
        }
        e->state = BM_TRANSPORT_RECORDING;
        e->pos = 0;
        e->loop_start = e->loop_end = 0;
        rt_transport_event(e, engine_frame, 0, false);
        break;

    case BM_CTL_TRANSPORT_PLAY:
        if (e->state == BM_TRANSPORT_RECORDING) break;
        e->state = BM_TRANSPORT_PLAYING;
        e->stopping = false;
        e->stop_keep = false;
        e->pos = m->data.u64;
        e->epoch = m->aux;
        /* The loop counts when the play begins before its end. */
        e->loop_start = e->loop_end = 0;
        if (e->loop_next_end > e->loop_next_start && e->pos < e->loop_next_end) {
            e->loop_start = e->loop_next_start;
            e->loop_end = e->loop_next_end;
        }
        /* What the play before this one held is the user's again, unless
         * this one has it too: the take's values of the new place come from
         * the timed queue in this same block, before a sample is mixed. */
        rt_give_back(e);
        for (uint16_t s = 0; s < BM_MAX_TRACKS; s++)
            rt_auto_begin(e, BM_STRIP_TRACK, s, &e->auto_track[s]);
        for (uint16_t k = 0; k < BM_MAX_BUSES; k++)
            rt_auto_begin(e, BM_STRIP_BUS, k, &e->auto_bus[k]);
        rt_auto_begin(e, BM_STRIP_MASTER, 0, &e->auto_master);
        rt_transport_event(e, engine_frame, e->pos, false);
        break;

    case BM_CTL_TRANSPORT_STOP:
        if (e->state == BM_TRANSPORT_STOPPED) {
            /* The play that was to follow does not come after all. */
            if (!m->aux) rt_give_back(e);
            break;
        }
        e->stop_keep = m->aux != 0;
        /* A recording ends on the block: its length is exact.  A play ends
         * when the take tracks have faded out (bm_source_fade.h); the
         * transport runs on for those few milliseconds. */
        if (e->state == BM_TRANSPORT_PLAYING && rt_take_audible(e)) {
            if (!e->stopping) {
                e->stopping = true;
                e->stop_left = e->fade_frames;
            }
        } else {
            rt_stop(e, engine_frame, false);
        }
        break;

    case BM_CTL_TAKE_PARAM:
        rt_take_param(e, m);
        break;

    case BM_CTL_TRANSPORT_LOOP:
        /* For the next play; the one that runs keeps its own. */
        e->loop_next_start = m->data.u64;
        e->loop_next_end = ((bm_frames_t)m->value.u << 32) | m->aux;
        break;

    case BM_CTL_TAKE_CLEAR:
        for (uint32_t s = 0; s < BM_MAX_TRACKS; s++) e->auto_track[s].edited = e->auto_track[s].muted = 0;
        for (uint32_t k = 0; k < BM_MAX_BUSES; k++) e->auto_bus[k].edited = e->auto_bus[k].muted = 0;
        e->auto_master.edited = e->auto_master.muted = 0;
        break;

    case BM_CTL_LANE_MUTE:
        rt_lane_mute(e, m);
        break;

    default:
        break;
    }
}

/*
 * Replayed automation.  A message is due when its take frame lies before
 * the end of this block.  The epoch separates the plays: messages of the
 * current epoch are applied while playing and are leftovers once stopped;
 * messages of another epoch are leftovers while playing and, while
 * stopped, the pre-roll of the play that is about to start (bm_playback
 * queues them before bm_app sends BM_CTL_TRANSPORT_PLAY), so they stay.
 */
static void rt_drain_timed(bm_engine *e, bm_frames_t engine_frame, uint32_t nframes)
{
    const bm_ctl_msg *head;
    /* What is there now: the reader thread reads seconds ahead, so nothing
     * that is due in this block arrives during it, and a reader that goes
     * on pushing cannot keep this thread here. */
    for (uint32_t waiting = bm_ctlq_count(e->timed_q);
         waiting > 0 && (head = bm_ctlq_peek(e->timed_q)) != NULL; waiting--) {
        const bool playing = e->state == BM_TRANSPORT_PLAYING;
        if (head->aux != e->epoch) {
            if (!playing) break;
            bm_ctlq_discard(e->timed_q);
            continue;
        }
        if (!playing) {
            bm_ctlq_discard(e->timed_q);
            continue;
        }
        if (head->frame != BM_FRAME_NOW && head->frame >= e->pos + nframes) break;

        bm_ctl_msg m = *head;
        bm_ctlq_discard(e->timed_q);
        if (m.type != BM_CTL_PARAM) continue;   /* nothing else is timed */
        const int i = rt_auto_index(&m);
        rt_auto *a = i >= 0 ? rt_auto_of(e, &m) : NULL;
        if (!a || (a->skip & (1u << i))) continue;   /* not the take's */
        a->replayed |= (uint16_t)(1u << i);
        a->take[i] = m.value.f;
        m.origin = BM_ORIGIN_AUTOMATION;
        if (a->muted & (1u << i)) { rt_report_replayed(e, &m); continue; }
        a->held |= (uint16_t)(1u << i);
        if (a->edited & (1u << i)) rt_report_replayed(e, &m);
        else rt_apply(e, &m, engine_frame);
    }
}

void bm_engine_process(void *engine, const bm_audio_block *blk)
{
    bm_engine *e = engine;
    const uint64_t t0 = bm_time_ns();
    const uint32_t n = blk->nframes;

    if (blk->flags & BM_BLOCK_XRUN)
        atomic_fetch_add_explicit(&e->st_xruns, 1, memory_order_relaxed);

    /* 0. Events an earlier block could not deliver. */
    if (e->held_n) rt_flush_held(e);

    /* 1. Commands from the control side, then replayed automation. */
    /* What is there now, and no more: a control thread that goes on
     * pushing cannot keep this thread here, and a group that was pushed as
     * one (bm_ctlq_push_n: a strip's configuration with its values) is
     * applied in one block or in the next, never split over two. */
    bm_ctl_msg m;
    for (uint32_t waiting = bm_ctlq_count(e->ctl_q); waiting > 0 && bm_ctlq_pop(e->ctl_q, &m); waiting--)
        rt_apply(e, &m, blk->frame);
    rt_drain_timed(e, blk->frame, n);

    /* 2. The take, if one is playing. */
    uint64_t filled = 0;
    bool take_ended = false;
    if (e->state == BM_TRANSPORT_PLAYING) {
        if (e->mod.playback) {
            bm_playback_block pb;
            pb.take_frame = e->pos;
            pb.nframes = n;
            pb.bufs = e->play_bufs;
            pb.filled = 0;
            pb.end = false;
            bm_playback_rt_read(e->mod.playback, &pb);
            filled = pb.filled;
            take_ended = pb.end;
        } else {
            take_ended = true;
        }
    }

    /* 3. Every track's source: live input, take, or silence; and the short
     * fades between them (bm_source_fade.h). */
    bm_mix_io *io = &e->io;
    io->frame = blk->frame;
    io->nframes = n;
    const bool take_on = e->state == BM_TRANSPORT_PLAYING && !e->stopping;
    for (uint32_t s = 0; s < BM_MAX_TRACKS; s++) {
        rt_track *t = &e->track[s];
        if (t->channels == 0) {
            io->track_in[s][0] = io->track_in[s][1] = NULL;
            continue;
        }
        const float to_live = t->source == BM_SOURCE_LIVE ? 1.0f : 0.0f;
        const float to_take = t->source == BM_SOURCE_TAKE && take_on ? 1.0f : 0.0f;
        const bool have_take = ((filled >> s) & 1u) != 0;
        const bool steady = t->g_live == to_live && t->g_take == to_take && t->g_old == 0.0f;
        for (uint32_t c = 0; c < BM_MAX_TRACK_CHANNELS; c++) {
            const bm_sample_t *src = NULL;
            if (c < t->channels) {
                const bm_sample_t *live = t->in[c] < blk->n_in ? blk->in[t->in[c]] : NULL;
                const bm_sample_t *take = have_take ? e->play_bufs[s][c] : NULL;
                if (steady) {
                    src = to_live != 0.0f ? live : (to_take != 0.0f ? take : NULL);
                } else {
                    const bm_fade_part parts[3] = {
                        { live, t->g_live, to_live },
                        { take, t->g_take, to_take },
                        { t->old_in[c] < blk->n_in ? blk->in[t->old_in[c]] : NULL, t->g_old, 0.0f },
                    };
                    if (bm_fade_mix(e->src_bufs[s][c], n, parts, 3, e->fade_step))
                        src = e->src_bufs[s][c];
                }
            }
            io->track_in[s][c] = src;
        }
        t->fresh = false;
        if (!steady) {
            t->g_live = bm_fade_gain_after(t->g_live, to_live, e->fade_step, n);
            t->g_take = bm_fade_gain_after(t->g_take, to_take, e->fade_step, n);
            t->g_old = bm_fade_gain_after(t->g_old, 0.0f, e->fade_step, n);
        }
    }

    /* 4. Recording: the armed tracks' live inputs, pre-everything. */
    if (e->state == BM_TRANSPORT_RECORDING) {
        uint32_t k = 0;
        for (uint32_t i = 0; i < e->rec_n; i++)
            for (uint32_t c = 0; c < e->rec_channels[i]; c++) {
                uint16_t in = e->rec_in[i][c];
                e->rec_chans[k++] = in < blk->n_in ? blk->in[in] : NULL;
            }
        if (e->mod.recorder &&
            !bm_recorder_rt_write(e->mod.recorder, e->pos, n, e->rec_chans, k)) {
            atomic_fetch_add_explicit(&e->st_rec_dropped_blocks, 1, memory_order_relaxed);
            atomic_fetch_add_explicit(&e->st_rec_dropped_frames, n, memory_order_relaxed);
        }
    }

    /* 5. The mix. */
    io->out_left = e->out_left < blk->n_out ? blk->out[e->out_left] : NULL;
    io->out_right = e->out_right < blk->n_out ? blk->out[e->out_right] : NULL;
    for (uint32_t j = 0; j < BM_STRIP_OUTPUTS; j++) {
        for (uint32_t c = 0; c < 2; c++) {
            const uint16_t mo = e->master_out[j][c];
            io->master_out[j][c] = mo < blk->n_out ? blk->out[mo] : NULL;
            for (uint32_t k = 0; k < BM_MAX_BUSES; k++) {
                const uint16_t bo = e->bus_out[k][j][c];
                io->bus_out[k][j][c] = bo < blk->n_out ? blk->out[bo] : NULL;
            }
        }
    }
    if (e->mod.mixer) bm_mixer_rt_process(e->mod.mixer, io);
    for (uint32_t j = 0; j < BM_STRIP_OUTPUTS; j++) {
        rt_out_age(e->master_out[j], &e->master_hold[j], n);
        for (uint32_t k = 0; k < BM_MAX_BUSES; k++) rt_out_age(e->bus_out[k][j], &e->bus_hold[k][j], n);
    }

    /* 6. The transport moves on; a take that ended stops itself, and a
     * stop that was waiting for its fade is carried out. */
    if (e->state != BM_TRANSPORT_STOPPED) e->pos += n;
    if (e->state == BM_TRANSPORT_PLAYING) {
        if (e->stopping) e->stop_left = e->stop_left > n ? e->stop_left - n : 0;
        if (take_ended || (e->stopping && e->stop_left == 0))
            rt_stop(e, blk->frame + n, !e->stopping);
    }
    /* Removed tracks whose fade-out is over leave their slots. */
    for (uint32_t s = 0; s < BM_MAX_TRACKS; s++) {
        rt_track *t = &e->track[s];
        if (!t->closing) continue;
        if (t->closing > n) t->closing -= n;
        else rt_track_clear(t);
    }

    /* 7. Meters, about BM_METER_RATE_HZ times a second. */
    e->meter_count += n;
    if (e->meter_count >= e->meter_interval) {
        e->meter_count %= e->meter_interval;   /* keep the remainder: the rate holds */
        bm_meter_snapshot *sn = &e->snap;
        if (e->mod.mixer) {
            bm_mixer_rt_collect_meters(e->mod.mixer, sn);
        } else {
            memset(sn->track_in, 0, sizeof sn->track_in);
            memset(sn->track_out, 0, sizeof sn->track_out);
            memset(sn->bus_out, 0, sizeof sn->bus_out);
            memset(sn->master_out, 0, sizeof sn->master_out);
            memset(sn->insert, 0, sizeof sn->insert);
        }
        sn->frame = blk->frame + n;
        sn->transport_state = e->state;
        sn->transport_frame = e->state == BM_TRANSPORT_STOPPED ? 0 : rt_take_frame(e);
        sn->reserved = 0;
        /* Full ring = nobody is watching: drop the snapshot. */
        (void)bm_ring_write(e->meter_ring, sn, sizeof *sn);
    }

    /* 8. Numbers for the status display. */
    atomic_store_explicit(&e->st_frames, blk->frame + n, memory_order_relaxed);
    atomic_fetch_add_explicit(&e->st_blocks, 1, memory_order_relaxed);
    atomic_store_explicit(&e->st_transport_state, e->state, memory_order_relaxed);
    atomic_store_explicit(&e->st_transport_frame, rt_take_frame(e), memory_order_relaxed);

    const float load = e->period_ns ? (float)(bm_time_ns() - t0) / (float)e->period_ns : 0.0f;
    e->load_avg += 0.05f * (load - e->load_avg);
    atomic_store_explicit(&e->st_load_bits, float_bits(e->load_avg), memory_order_relaxed);
    if (load > bits_float((uint32_t)atomic_load_explicit(&e->st_load_peak_bits, memory_order_relaxed)))
        atomic_store_explicit(&e->st_load_peak_bits, float_bits(load), memory_order_relaxed);
}
