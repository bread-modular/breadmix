/*
 * engine.c - the realtime engine (see bm_engine.h).
 *
 * Everything in bm_engine_process and below it runs on the audio thread:
 * no locks, no allocation, no system calls except reading the clock.
 */
#include "breadmix/bm_engine.h"

#include "breadmix/bm_platform.h"
#include "breadmix/bm_ring.h"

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
} rt_track;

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

    /* ---- realtime thread only ---- */
    rt_track     track[BM_MAX_TRACKS];
    uint16_t     out_left, out_right;
    uint32_t     state;                    /* bm_transport_state */
    bm_frames_t  pos;                      /* take frame of the next block */
    uint32_t     epoch;                    /* of the current / last play */
    /* the tracks of the take being recorded, latched at record start */
    uint32_t     rec_n;
    uint8_t      rec_slot[BM_MAX_TRACKS];
    uint8_t      rec_channels[BM_MAX_TRACKS];
    uint16_t     rec_in[BM_MAX_TRACKS][2];
    const bm_sample_t *rec_chans[BM_MAX_TRACKS * BM_MAX_TRACK_CHANNELS];
    bm_sample_t *play_bufs[BM_MAX_TRACKS][BM_MAX_TRACK_CHANNELS];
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
    free(e);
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
    bm_sample_t *mem = calloc((size_t)BM_MAX_TRACKS * BM_MAX_TRACK_CHANNELS * n, sizeof *mem);
    if (!mem) return BM_ERR_NOMEM;
    free(e->play_mem);
    e->play_mem = mem;
    for (uint32_t s = 0; s < BM_MAX_TRACKS; s++)
        for (uint32_t c = 0; c < BM_MAX_TRACK_CHANNELS; c++)
            e->play_bufs[s][c] = mem + ((size_t)s * BM_MAX_TRACK_CHANNELS + c) * n;

    e->info = *info;
    if (modules) e->mod = *modules;
    else memset(&e->mod, 0, sizeof e->mod);

    e->meter_interval = info->sample_rate / BM_METER_RATE_HZ;
    if (e->meter_interval < info->block_frames) e->meter_interval = info->block_frames;
    e->period_ns = (uint64_t)info->block_frames * 1000000000ull / info->sample_rate;

    memset(e->track, 0, sizeof e->track);
    for (uint32_t s = 0; s < BM_MAX_TRACKS; s++)
        e->track[s].in[0] = e->track[s].in[1] = BM_NO_INPUT;
    e->out_left = 0;
    e->out_right = 1;
    e->state = BM_TRANSPORT_STOPPED;
    e->pos = 0;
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

static void rt_stop(bm_engine *e, bm_frames_t engine_frame, bool by_itself)
{
    e->state = BM_TRANSPORT_STOPPED;
    rt_transport_event(e, engine_frame, e->pos, by_itself);
}

/* Applies one message before a block is processed.  `engine_frame` is the
 * frame of that block's first sample, e->pos its take frame. */
static void rt_apply(bm_engine *e, const bm_ctl_msg *m, bm_frames_t engine_frame)
{
    switch (m->type) {
    case BM_CTL_PARAM:
        if (m->strip_kind == BM_STRIP_TRACK && m->strip < BM_MAX_TRACKS) {
            /* The two track parameters that are the engine's own. */
            if (m->param == BM_PARAM_SOURCE)
                e->track[m->strip].source = m->value.f >= 0.5f ? BM_SOURCE_TAKE : BM_SOURCE_LIVE;
            else if (m->param == BM_PARAM_REC_ARM)
                e->track[m->strip].armed = m->value.f >= 0.5f;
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

        /* A replayed change did not come through bm_app: tell it. */
        if (m->origin == BM_ORIGIN_AUTOMATION) {
            bm_ctl_msg ev = *m;
            ev.type = BM_EVT_PARAM;
            ev.frame = e->pos;
            rt_event(e, &ev);
        }
        break;

    case BM_CTL_TRACK_CONFIG:
        if (m->strip < BM_MAX_TRACKS) {
            rt_track *t = &e->track[m->strip];
            t->channels = m->value.u <= BM_MAX_TRACK_CHANNELS ? (uint8_t)m->value.u : 0;
            t->in[0] = (uint16_t)(m->aux & 0xFFFFu);
            t->in[1] = (uint16_t)(m->aux >> 16);
            if (t->channels == 0) {
                t->source = BM_SOURCE_LIVE;
                t->armed = false;
            }
        }
        if (e->mod.mixer) bm_mixer_rt_apply(e->mod.mixer, m);
        break;

    case BM_CTL_OUTPUT_CONFIG:
        e->out_left = (uint16_t)(m->aux & 0xFFFFu);
        e->out_right = (uint16_t)(m->aux >> 16);
        break;

    case BM_CTL_BUS_CONFIG:
    case BM_CTL_INSERT_BYPASS:
    case BM_CTL_INSERT_PARAM:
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
        e->rec_n = 0;
        for (uint32_t s = 0; s < BM_MAX_TRACKS; s++) {
            const rt_track *t = &e->track[s];
            if (t->channels == 0 || !t->armed) continue;
            e->rec_slot[e->rec_n] = (uint8_t)s;
            e->rec_channels[e->rec_n] = t->channels;
            e->rec_in[e->rec_n][0] = t->in[0];
            e->rec_in[e->rec_n][1] = t->in[1];
            e->rec_n++;
        }
        e->state = BM_TRANSPORT_RECORDING;
        e->pos = 0;
        rt_transport_event(e, engine_frame, 0, false);
        break;

    case BM_CTL_TRANSPORT_PLAY:
        if (e->state == BM_TRANSPORT_RECORDING) break;
        e->state = BM_TRANSPORT_PLAYING;
        e->pos = m->data.u64;
        e->epoch = m->aux;
        rt_transport_event(e, engine_frame, e->pos, false);
        break;

    case BM_CTL_TRANSPORT_STOP:
        if (e->state != BM_TRANSPORT_STOPPED) rt_stop(e, engine_frame, false);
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
    while ((head = bm_ctlq_peek(e->timed_q)) != NULL) {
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
        m.origin = BM_ORIGIN_AUTOMATION;
        rt_apply(e, &m, engine_frame);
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
    bm_ctl_msg m;
    while (bm_ctlq_pop(e->ctl_q, &m)) rt_apply(e, &m, blk->frame);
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

    /* 3. Every track's source: live input, take, or silence. */
    bm_mix_io *io = &e->io;
    io->frame = blk->frame;
    io->nframes = n;
    for (uint32_t s = 0; s < BM_MAX_TRACKS; s++) {
        const rt_track *t = &e->track[s];
        for (uint32_t c = 0; c < BM_MAX_TRACK_CHANNELS; c++) {
            const bm_sample_t *src = NULL;
            if (c < t->channels) {
                if (t->source == BM_SOURCE_TAKE) {
                    if ((filled >> s) & 1u) src = e->play_bufs[s][c];
                } else if (t->in[c] < blk->n_in) {
                    src = blk->in[t->in[c]];
                }
            }
            io->track_in[s][c] = src;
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
    if (e->mod.mixer) bm_mixer_rt_process(e->mod.mixer, io);

    /* 6. The transport moves on; a take that ended stops itself. */
    if (e->state != BM_TRANSPORT_STOPPED) e->pos += n;
    if (e->state == BM_TRANSPORT_PLAYING && take_ended) rt_stop(e, blk->frame + n, true);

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
        }
        sn->frame = blk->frame + n;
        sn->transport_state = e->state;
        sn->transport_frame = e->state == BM_TRANSPORT_STOPPED ? 0 : e->pos;
        sn->reserved = 0;
        /* Full ring = nobody is watching: drop the snapshot. */
        (void)bm_ring_write(e->meter_ring, sn, sizeof *sn);
    }

    /* 8. Numbers for the status display. */
    atomic_store_explicit(&e->st_frames, blk->frame + n, memory_order_relaxed);
    atomic_fetch_add_explicit(&e->st_blocks, 1, memory_order_relaxed);
    atomic_store_explicit(&e->st_transport_state, e->state, memory_order_relaxed);
    atomic_store_explicit(&e->st_transport_frame, e->pos, memory_order_relaxed);

    const float load = e->period_ns ? (float)(bm_time_ns() - t0) / (float)e->period_ns : 0.0f;
    e->load_avg += 0.05f * (load - e->load_avg);
    atomic_store_explicit(&e->st_load_bits, float_bits(e->load_avg), memory_order_relaxed);
    if (load > bits_float((uint32_t)atomic_load_explicit(&e->st_load_peak_bits, memory_order_relaxed)))
        atomic_store_explicit(&e->st_load_peak_bits, float_bits(load), memory_order_relaxed);
}
