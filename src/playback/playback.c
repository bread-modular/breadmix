/*
 * playback.c - streaming a take from disk to the realtime thread, and its
 * automation into the engine's timed queue (bm_playback.h).
 *
 * Three kinds of thread meet here:
 *
 *   control   open, close, set_model, locate: under `lock`.
 *   reader    one thread (bm-play), started at create.  It owns the files
 *             while they are open, is the ring's only writer and the timed
 *             queue's only producer.  It holds `lock` except while it reads
 *             from the disk, and says so in `busy`: open and close wait for
 *             it, locate does not.
 *   realtime  bm_playback_rt_read: the ring's only reader.  It sees the take
 *             through fields that are written while the transport is
 *             stopped, and through atomics.
 *
 * The ring carries one record per block:
 *
 *   { u64 take_frame, u32 nframes, u32 flags }  then  n_chans x nframes float32
 *
 * with the channels of every track file one after the other, planar.  A
 * play that starts at frame F consists of the records F, F + block,
 * F + 2 block ...; the realtime thread asks for exactly those, so a record
 * either is the block it wants, or is late and is skipped, or is not there
 * yet.  Nothing is ever shifted, which is what keeps the tracks aligned to
 * each other and to the automation whatever the disk does.
 *
 * A play that loops (bm_playback_set_loop) is counted in its own frames,
 * which go on past the loop's end: the records and the automation are
 * stamped with those, and only the reads from the disk are made at the take
 * frames they stand for (bm_loop_take_frame).  For the realtime thread and
 * the engine a loop is a play that does not end.
 */
#include "breadmix/bm_playback.h"

#include "breadmix/bm_json.h"
#include "breadmix/bm_platform.h"
#include "breadmix/bm_rf64.h"
#include "breadmix/bm_ring.h"
#include "breadmix/bm_util.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PB_MAX_FILES     BM_MAX_TRACKS
#define PB_CHUNK_FRAMES  8192u          /* read from every file at a time */
#define PB_STATE_MAX     2048           /* parameters in a seek's state */
#define PB_IDLE_WAIT_MS  4u             /* reader's nap while the ring is full */
#define PB_TAKE_JSON_MAX (1u << 20)

typedef struct rec_hdr {
    uint64_t frame;
    uint32_t nframes;
    uint32_t flags;
} rec_hdr;

typedef struct pb_file {
    bm_rf64_reader *r;
    uint32_t track_id;
    uint32_t channels;
    uint32_t chan_base;      /* its first channel in a record */
    uint64_t frames;
    char     name[40];
    bool     failed;         /* a read error was logged for it */
    bm_span *cut;            /* deleted stretches (bm_edits_spans) */
    int      n_cuts;
} pb_file;

struct bm_playback {
    bm_playback_config cfg;
    uint32_t block;
    uint32_t ring_frames;        /* read-ahead, a whole number of blocks */
    uint32_t prefill_frames;
    uint32_t tail_frames;
    uint32_t cut_fade;

    bm_mutex  *lock;
    bm_cond   *wake;             /* for the reader */
    bm_cond   *done;             /* from the reader: ready, or no longer busy */
    bm_thread *thread;

    /* ---- under lock ---- */
    bool        quit;
    bool        open;
    bool        busy;            /* the reader is reading from the disk */
    uint32_t    req_seq, done_seq;
    bm_frames_t req_frame;
    bm_frames_t req_loop_start, req_loop_end;   /* bm_playback_set_loop */
    uint32_t    req_epoch;
    bool        req_replay;
    uint64_t    req_ns;
    bool        ready;

    pb_file     file[PB_MAX_FILES];
    uint32_t    n_files;
    uint32_t    n_chans;
    bm_frames_t take_len;
    bm_replay_log *log;

    /* the model's strips by slot, for matching and for the automation */
    uint32_t track_id[BM_MAX_TRACKS];    /* 0 = slot unused */
    uint8_t  track_ch[BM_MAX_TRACKS];
    uint32_t bus_id[BM_MAX_BUSES];

    /* the stream being read (reader thread, under lock) */
    bool        active;
    bm_frames_t origin;          /* where the play started: records are at */
                                 /* origin + k * block                     */
    bm_frames_t pos;             /* next frame to read (of the play's count) */
    bm_frames_t auto_pos;        /* the automation before this frame is queued */
    bm_frames_t loop_start, loop_end;   /* of this play; end 0 = it does not loop */
    bm_frames_t play_end;        /* where the play ends: the take's end, or */
                                 /* BM_FRAME_NOW for one that loops         */
    bm_frames_t auto_shift;      /* the log's frame + this = the play's frame */
    uint32_t    epoch;
    bool        auto_on;
    uint32_t    margin_blocks;   /* how far ahead of the realtime thread to */
                                 /* land after falling behind               */
    bm_auto_event *state;        /* a seek's state, being queued */
    const bm_auto_event *state_src;   /* the one being queued: state or loop_state */
    int         state_n, state_i;
    bm_frames_t state_at;        /* the frame it is queued for */
    bm_auto_event *loop_state;   /* what the loop has changed at its end and */
    int         loop_state_n;    /* is set back to at every new round       */
    uint64_t    loop_cursor;     /* the log's place behind the loop's start  */
    uint64_t    ring_target;     /* bytes of read-ahead to keep */

    /* buffers; allocated at open, kept while they are large enough */
    bm_ring     *ring;
    size_t       ring_bytes_min;
    bm_sample_t *scratch;        /* n_chans x PB_CHUNK_FRAMES */
    size_t       scratch_len;

    /* ---- shared with the realtime thread ---- */
    atomic_bool          rt_open;
    atomic_uint_fast64_t rt_end;         /* play_end, for the realtime thread */
    atomic_int           slot_of[PB_MAX_FILES];   /* track slot or -1 */
    atomic_uint_fast64_t rt_next;        /* the frame it will ask for next */
    atomic_bool          rt_running;     /* it has read since the last locate */
    bool                 rt_gap;         /* RT only: the last block was missing */
    atomic_uint_fast32_t fill_min_bits;

    atomic_uint_fast64_t st_underruns, st_underrun_frames, st_late;
    atomic_uint_fast64_t st_read_errors, st_auto_events, st_auto_late, st_frames_read;
    atomic_uint_fast64_t st_locate_us;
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

static size_t rec_bytes(const bm_playback *pb, uint32_t nframes)
{
    return sizeof(rec_hdr) + (size_t)pb->n_chans * nframes * sizeof(bm_sample_t);
}

/* ------------------------------------------------------------------------
 * The model's strips
 * --------------------------------------------------------------------- */

static void match_model_locked(bm_playback *pb, const bm_model *model)
{
    memset(pb->track_id, 0, sizeof pb->track_id);
    memset(pb->track_ch, 0, sizeof pb->track_ch);
    memset(pb->bus_id, 0, sizeof pb->bus_id);
    if (model) {
        for (uint32_t i = 0; i < model->n_tracks && i < BM_MAX_TRACKS; i++) {
            const bm_track_model *t = &model->tracks[i];
            if (t->slot >= BM_MAX_TRACKS) continue;
            pb->track_id[t->slot] = t->id;
            pb->track_ch[t->slot] = t->channels;
        }
        for (uint32_t i = 0; i < model->n_buses && i < BM_MAX_BUSES; i++)
            if (model->buses[i].slot < BM_MAX_BUSES)
                pb->bus_id[model->buses[i].slot] = model->buses[i].id;
    }
    for (uint32_t f = 0; f < PB_MAX_FILES; f++) {
        int slot = -1;
        if (f < pb->n_files)
            for (uint32_t s = 0; s < BM_MAX_TRACKS; s++)
                if (pb->track_id[s] != 0 && pb->track_id[s] == pb->file[f].track_id &&
                    pb->track_ch[s] == pb->file[f].channels) {
                    slot = (int)s;
                    break;
                }
        atomic_store_explicit(&pb->slot_of[f], slot, memory_order_release);
    }
}

static int track_slot_locked(const bm_playback *pb, uint32_t id)
{
    if (id == 0) return -1;
    for (uint32_t s = 0; s < BM_MAX_TRACKS; s++)
        if (pb->track_id[s] == id) return (int)s;
    return -1;
}

static int bus_slot_locked(const bm_playback *pb, uint32_t id)
{
    if (id == 0) return -1;
    for (uint32_t s = 0; s < BM_MAX_BUSES; s++)
        if (pb->bus_id[s] == id) return (int)s;
    return -1;
}

/* An event of the log as a message for the timed queue.  False for an
 * event that has no strip to go to (it was removed since) or that is not
 * one this version replays. */
static bool event_to_msg_locked(const bm_playback *pb, const bm_auto_event *ev, bm_ctl_msg *m)
{
    if (!(ev->value == ev->value)) return false;                  /* NaN */
    int slot = 0, index = 0;
    const bm_param p = (bm_param)ev->param;
    switch (ev->strip_kind) {
    case BM_STRIP_TRACK:
        if (!bm_param_is_automatable(p)) return false;
        slot = track_slot_locked(pb, ev->strip_id);
        if (slot < 0) return false;
        if (p == BM_PARAM_SEND) {
            index = bus_slot_locked(pb, ev->bus_id);
            if (index < 0) return false;
        }
        break;
    case BM_STRIP_BUS:
        if (p != BM_PARAM_GAIN && p != BM_PARAM_PAN && p != BM_PARAM_MUTE && p != BM_PARAM_SOLO)
            return false;
        slot = bus_slot_locked(pb, ev->strip_id);
        if (slot < 0) return false;
        break;
    case BM_STRIP_MASTER:
        if (p != BM_PARAM_GAIN && p != BM_PARAM_MUTE) return false;
        break;
    default:
        return false;
    }
    *m = bm_ctl_param((bm_strip_kind)ev->strip_kind, (uint16_t)slot, p, (uint8_t)index,
                      ev->value, BM_ORIGIN_AUTOMATION);
    m->frame = ev->frame;
    m->aux = pb->epoch;
    return true;
}

/* ------------------------------------------------------------------------
 * The reader thread
 * --------------------------------------------------------------------- */

static bool timed_has_room(bm_playback *pb)
{
    bm_ctlq *q = pb->cfg.timed_queue;
    return bm_ctlq_count(q) + 1 < bm_ctlq_capacity(q);
}

static void push_timed_locked(bm_playback *pb, const bm_ctl_msg *m)
{
    if (!bm_ctlq_push(pb->cfg.timed_queue, m)) return;   /* cannot be: room was seen */
    atomic_fetch_add_explicit(&pb->st_auto_events, 1, memory_order_relaxed);
    if (atomic_load_explicit(&pb->rt_running, memory_order_acquire) &&
        m->frame < atomic_load_explicit(&pb->rt_next, memory_order_acquire))
        atomic_fetch_add_explicit(&pb->st_auto_late, 1, memory_order_relaxed);
}

/*
 * Queues the automation that belongs before `horizon` (a frame of the
 * play's count): first what is left of the state at the start position,
 * then the events in file order.  In a play that loops, every round of the
 * loop begins with the values the loop changed going back to its start,
 * and then the loop's events again.  Stops when the queue is full; the next
 * round goes on.  Returns true when everything before the horizon is
 * queued.
 */
static bool push_automation_locked(bm_playback *pb, bm_frames_t horizon)
{
    if (!pb->auto_on) return true;
    const bool looping = pb->loop_end > pb->loop_start;
    for (;;) {
        while (pb->state_i < pb->state_n) {
            bm_ctl_msg m;
            if (event_to_msg_locked(pb, &pb->state_src[pb->state_i], &m)) {
                if (!timed_has_room(pb)) {
                    pb->auto_pos = pb->state_at;
                    return false;
                }
                m.frame = pb->state_at;
                push_timed_locked(pb, &m);
            }
            pb->state_i++;
        }
        for (;;) {
            bm_auto_event ev;
            int rc = bm_replay_log_peek(pb->log, &ev);
            if (rc != BM_OK && rc != BM_ERR_NOT_FOUND) {
                bm_log(BM_LOG_WARN, "playback: reading the automation log failed: %s",
                       bm_strerror(rc));
                pb->auto_on = false;
                pb->auto_pos = pb->play_end;
                return true;
            }
            if (!looping && rc != BM_OK) {
                pb->auto_pos = pb->take_len;          /* the log has no more */
                return true;
            }
            if (looping && (rc != BM_OK || ev.frame >= pb->loop_end)) {
                /* This round of the loop is queued; the next begins where
                 * it ends. */
                const bm_frames_t wrap = pb->loop_end + pb->auto_shift;
                if (wrap >= horizon) {
                    if (horizon > pb->auto_pos) pb->auto_pos = horizon;
                    return true;
                }
                pb->auto_shift = wrap - pb->loop_start;
                pb->state_src = pb->loop_state;
                pb->state_n = pb->loop_state_n;
                pb->state_i = 0;
                pb->state_at = wrap;
                bm_replay_log_rewind(pb->log, pb->loop_cursor);
                break;
            }
            const bm_frames_t at = ev.frame + pb->auto_shift;
            if (at >= horizon) {
                if (horizon > pb->auto_pos) pb->auto_pos = horizon;
                return true;
            }
            bm_ctl_msg m;
            /* Events at or past the end of the audio are never reached. */
            if (ev.frame < pb->take_len && event_to_msg_locked(pb, &ev, &m)) {
                if (!timed_has_room(pb)) {
                    pb->auto_pos = at;
                    return false;
                }
                m.frame = at;
                push_timed_locked(pb, &m);
            }
            bm_replay_log_advance(pb->log);
        }
    }
}

static uint64_t queued_frames(bm_playback *pb)
{
    const size_t per = rec_bytes(pb, pb->block);
    return per ? (uint64_t)(bm_ring_read_avail(pb->ring) / per) * pb->block : 0;
}

static void check_ready_locked(bm_playback *pb)
{
    if (pb->ready || !pb->active || pb->done_seq != pb->req_seq) return;
    if (pb->auto_on && pb->state_i < pb->state_n) return;
    const bm_frames_t left = pb->play_end > pb->origin ? pb->play_end - pb->origin : 0;
    uint64_t need = pb->prefill_frames;
    if (need > left) need = left;
    /* Whole blocks are queued; the last one of a take may be shorter. */
    if (pb->pos < pb->play_end && queued_frames(pb) + pb->block <= need) return;
    pb->ready = true;
    atomic_store_explicit(&pb->st_locate_us, (bm_time_ns() - pb->req_ns) / 1000u,
                          memory_order_relaxed);
    bm_cond_broadcast(pb->done);
}

/* The loop asked for, as it can be for the open take. */
static void effective_loop_locked(const bm_playback *pb, bm_frames_t *start, bm_frames_t *end)
{
    bm_frames_t ls = pb->req_loop_start, le = pb->req_loop_end;
    if (le > pb->take_len) le = pb->take_len;
    if (le <= ls) ls = le = 0;
    *start = ls;
    *end = le;
}

static bool same_target(const bm_auto_event *x, const bm_auto_event *y)
{
    return x->strip_kind == y->strip_kind && x->strip_id == y->strip_id && x->param == y->param &&
           x->bus_id == y->bus_id;
}

/*
 * What a round of the loop begins with: the value at `ls` of every
 * parameter that has another one at the loop's last frame, so that is all
 * that changes at its end.  Leaves the log right behind `ls`, which is
 * where every round goes on (loop_cursor).  The reader thread, without the
 * lock (busy).  Returns 0 or a negative bm_err.
 */
static int loop_state_read(bm_playback *pb, bm_frames_t ls, bm_frames_t le)
{
    /* pb->state is free until the start's own state is read into it. */
    int n_end = bm_replay_log_seek(pb->log, le - 1, pb->state, PB_STATE_MAX, NULL);
    if (n_end < 0) return n_end;
    int n = bm_replay_log_seek(pb->log, ls, pb->loop_state, PB_STATE_MAX, NULL);
    if (n < 0) return n;
    const uint64_t cursor = bm_replay_log_tell(pb->log);
    int kept = 0;
    for (int i = 0; i < n; i++) {
        const bm_auto_event *at_start = &pb->loop_state[i];
        bool same = false;
        for (int j = 0; j < n_end && !same; j++)
            if (same_target(at_start, &pb->state[j]))
                same = memcmp(&at_start->value, &pb->state[j].value, sizeof at_start->value) == 0;
        if (!same) pb->loop_state[kept++] = *at_start;
    }
    /* The reader thread's own, like the state: nobody else looks. */
    pb->loop_state_n = kept;
    pb->loop_cursor = cursor;
    return 0;
}

/* Takes up the newest locate request. */
static void reader_locate_locked(bm_playback *pb)
{
    for (;;) {
        const uint32_t seq = pb->req_seq;
        pb->done_seq = seq;
        pb->active = pb->open;
        if (!pb->active) return;

        pb->origin = pb->pos = pb->req_frame;
        pb->epoch = pb->req_epoch;
        pb->margin_blocks = 4;
        pb->state_n = pb->state_i = 0;
        pb->state_src = pb->state;
        pb->state_at = pb->origin;
        pb->loop_state_n = 0;
        pb->loop_cursor = 0;
        pb->auto_shift = 0;
        pb->auto_on = pb->req_replay && pb->log && pb->cfg.timed_queue;
        pb->auto_pos = pb->origin;
        /* A loop counts for a play that begins before its end. */
        pb->loop_start = pb->loop_end = 0;
        bm_frames_t ls = 0, le = 0;
        effective_loop_locked(pb, &ls, &le);
        if (le > ls && pb->origin < le) {
            pb->loop_start = ls;
            pb->loop_end = le;
        }
        pb->play_end = pb->loop_end ? BM_FRAME_NOW : pb->take_len;
        atomic_store_explicit(&pb->rt_end, pb->play_end, memory_order_release);

        /* The realtime thread is not reading: the transport is stopped, and
         * it is not told to play before this request has been taken up
         * (bm_playback_locate_taken). */
        bm_ring_reset(pb->ring);
        atomic_store_explicit(&pb->rt_running, false, memory_order_release);
        atomic_store_explicit(&pb->rt_next, pb->pos, memory_order_release);
        atomic_store_explicit(&pb->fill_min_bits, float_bits(1.0f), memory_order_relaxed);

        if (pb->auto_on) {
            const bm_frames_t at = pb->pos;
            const bm_frames_t from = pb->loop_start, to = pb->loop_end;
            pb->busy = true;
            bm_mutex_unlock(pb->lock);
            int n = 0;
            if (to > from) n = loop_state_read(pb, from, to);
            if (n >= 0) n = bm_replay_log_seek(pb->log, at, pb->state, PB_STATE_MAX, NULL);
            bm_mutex_lock(pb->lock);
            pb->busy = false;
            bm_cond_broadcast(pb->done);
            if (n < 0) {
                bm_log(BM_LOG_WARN, "playback: the automation log cannot be read: %s",
                       bm_strerror(n));
                pb->auto_on = false;
            } else {
                pb->state_n = n;
            }
        }
        if (pb->req_seq == seq || pb->quit) return;
        /* Another request came while the log was read: that one counts. */
    }
}

/* Reads `n` frames at take frame `at` from every file into the scratch
 * buffer, from its frame `off` on.  The lock is not held.  What a file does
 * not have is silence. */
static void read_chunk(bm_playback *pb, bm_frames_t at, uint32_t n, uint32_t off)
{
    for (uint32_t f = 0; f < pb->n_files; f++) {
        pb_file *pf = &pb->file[f];
        bm_sample_t *chans[BM_MAX_TRACK_CHANNELS] = { 0 };
        for (uint32_t c = 0; c < pf->channels; c++)
            chans[c] = pb->scratch + (size_t)(pf->chan_base + c) * PB_CHUNK_FRAMES + off;

        int64_t got = at < pf->frames ? bm_rf64_read(pf->r, at, chans, n) : 0;
        if (got < 0) {
            atomic_fetch_add_explicit(&pb->st_read_errors, 1, memory_order_relaxed);
            if (!pf->failed) {
                pf->failed = true;
                bm_log(BM_LOG_WARN, "playback: reading %s failed at frame %llu: %s", pf->name,
                       (unsigned long long)at, bm_strerror((int)got));
            }
            got = 0;
        }
        for (uint32_t c = 0; c < pf->channels; c++)
            if ((uint32_t)got < n)
                memset(chans[c] + got, 0, (size_t)(n - (uint32_t)got) * sizeof(bm_sample_t));
    }
    atomic_fetch_add_explicit(&pb->st_frames_read, n, memory_order_relaxed);
}

/*
 * What was deleted is silence, with a short fade on either side of it.  The
 * fades depend on the frame alone, so they are the same wherever the play
 * began and however it was read.  Memory only, so it is done with the lock
 * held, after the disk: the cuts are the ones that hold now.
 */
static void apply_cuts_locked(bm_playback *pb, bm_frames_t at, uint32_t n, uint32_t off)
{
    const uint32_t F = pb->cut_fade;
    const bm_frames_t end = at + n;
    for (uint32_t f = 0; f < pb->n_files; f++) {
        const pb_file *pf = &pb->file[f];
        for (int i = 0; i < pf->n_cuts; i++) {
            const bm_span cut = pf->cut[i];
            if (cut.to + F <= at) continue;
            const bm_frames_t head = cut.from > F ? cut.from - F : 0;   /* the fade-out begins */
            if (head >= end) break;                                     /* ascending order */
            for (uint32_t c = 0; c < pf->channels; c++) {
                bm_sample_t *s = pb->scratch + (size_t)(pf->chan_base + c) * PB_CHUNK_FRAMES + off;
                for (bm_frames_t p = head > at ? head : at; p < cut.from && p < end; p++)
                    s[p - at] *= (float)(cut.from - p) / (float)(F + 1u);
                if (cut.from < end && cut.to > at) {
                    const bm_frames_t a = cut.from > at ? cut.from : at;
                    const bm_frames_t b = cut.to < end ? cut.to : end;
                    memset(s + (a - at), 0, (size_t)(b - a) * sizeof *s);
                }
                for (bm_frames_t p = cut.to > at ? cut.to : at; p < cut.to + F && p < end; p++)
                    s[p - at] *= (float)(p - cut.to + 1u) / (float)(F + 1u);
            }
        }
    }
}

/*
 * The seam of a loop: the audio fades out before the loop's end and, once
 * the play has come round, in again behind its start, as at a cut.  `at` is
 * the take frame of the stretch of `n` frames at `off` in the scratch
 * buffer, `wrapped` whether it is a round after the first.
 */
static void apply_loop_fades_locked(bm_playback *pb, bm_frames_t at, uint32_t n, uint32_t off,
                                    bool wrapped)
{
    const uint32_t F = pb->cut_fade;
    const bm_frames_t ls = pb->loop_start, le = pb->loop_end, end = at + n;
    const bm_frames_t out_from = le > ls + F ? le - F : ls;
    const bm_frames_t in_to = ls + F < le ? ls + F : le;
    for (uint32_t c = 0; c < pb->n_chans; c++) {
        bm_sample_t *s = pb->scratch + (size_t)c * PB_CHUNK_FRAMES + off;
        for (bm_frames_t p = out_from > at ? out_from : at; p < le && p < end; p++)
            s[p - at] *= (float)(le - p) / (float)(F + 1u);
        if (wrapped)
            for (bm_frames_t p = ls > at ? ls : at; p < in_to && p < end; p++)
                s[p - at] *= (float)(p - ls + 1u) / (float)(F + 1u);
    }
}

/* The take frame of the play's frame `p`, and in *run how many frames
 * from there on follow each other in the take. */
static bm_frames_t take_at(const bm_playback *pb, bm_frames_t p, bm_frames_t *run)
{
    if (pb->loop_end <= pb->loop_start) {
        *run = BM_FRAME_NOW;
        return p;
    }
    const bm_frames_t t = bm_loop_take_frame(p, pb->loop_start, pb->loop_end);
    *run = pb->loop_end - t;
    return t;
}

/* One round of streaming.  Returns false when there is nothing to do until
 * the realtime thread has taken something (or a request comes). */
static bool reader_stream_locked(bm_playback *pb)
{
    /* The automation runs ahead as far as the audio does. */
    push_automation_locked(pb, pb->pos);
    check_ready_locked(pb);
    if (pb->pos >= pb->play_end) return false;

    /* Fallen behind (the disk stalled and the ring ran empty)?  Then what
     * would be read next is already in the past.  Go to the first block the
     * realtime thread can still use, a little ahead of where it is. */
    if (atomic_load_explicit(&pb->rt_running, memory_order_acquire)) {
        const bm_frames_t rt = atomic_load_explicit(&pb->rt_next, memory_order_acquire);
        if (rt > pb->pos) {
            const bm_frames_t target = rt + (bm_frames_t)pb->margin_blocks * pb->block;
            const bm_frames_t k = (target - pb->origin + pb->block - 1) / pb->block;
            pb->pos = pb->origin + k * pb->block;
            if (pb->margin_blocks < pb->ring_frames / pb->block) pb->margin_blocks *= 2;
            if (pb->pos >= pb->play_end) {
                pb->pos = pb->play_end;
                return true;
            }
        }
    }

    /* Room for the chunk?  The first one after a locate is small, so that a
     * play can start soon; after that the reads are large. */
    bm_frames_t left = pb->play_end - pb->pos;
    uint32_t n = PB_CHUNK_FRAMES;
    const uint64_t have = queued_frames(pb);
    if (have < pb->prefill_frames) {
        n = pb->prefill_frames + pb->block;
        if (n > PB_CHUNK_FRAMES) n = PB_CHUNK_FRAMES;
    }
    n -= n % pb->block;
    if (n == 0) n = pb->block;
    if (n > left) n = (uint32_t)left;
    const size_t need = (size_t)(n / pb->block) * rec_bytes(pb, pb->block) +
                        (n % pb->block ? rec_bytes(pb, n % pb->block) : 0);
    const size_t used = bm_ring_read_avail(pb->ring);
    if (used + need > pb->ring_target && used > 0) return false;

    const bm_frames_t at = pb->pos;
    const uint32_t seq = pb->req_seq;
    pb->busy = true;
    bm_mutex_unlock(pb->lock);
    /* In pieces where the play comes round the loop.  (The loop is the
     * reader's own: it changes with a locate, which this one would see.) */
    for (uint32_t off = 0; off < n;) {
        bm_frames_t run;
        const bm_frames_t t = take_at(pb, at + off, &run);
        const uint32_t m = run < n - off ? (uint32_t)run : n - off;
        read_chunk(pb, t, m, off);
        off += m;
    }
    bm_mutex_lock(pb->lock);
    pb->busy = false;
    bm_cond_broadcast(pb->done);
    if (pb->req_seq != seq || !pb->active || pb->quit) return true;   /* overtaken */
    for (uint32_t off = 0; off < n;) {
        bm_frames_t run;
        const bm_frames_t t = take_at(pb, at + off, &run);
        const uint32_t m = run < n - off ? (uint32_t)run : n - off;
        apply_cuts_locked(pb, t, m, off);
        if (pb->loop_end > pb->loop_start)
            apply_loop_fades_locked(pb, t, m, off, at + off >= pb->loop_end);
        off += m;
    }

    /* Into the ring, block by block.  A block the realtime thread has
     * already passed is not worth writing. */
    bool late = false;
    for (uint32_t off = 0; off < n; off += pb->block) {
        const uint32_t nb = n - off < pb->block ? n - off : pb->block;
        const bm_frames_t frame = at + off;
        if (atomic_load_explicit(&pb->rt_running, memory_order_acquire) &&
            frame + nb <= atomic_load_explicit(&pb->rt_next, memory_order_acquire)) {
            late = true;
            atomic_fetch_add_explicit(&pb->st_late, 1, memory_order_relaxed);
            continue;
        }
        rec_hdr h = { frame, nb, 0 };
        bm_ring_tx tx;
        if (!bm_ring_wtx_begin(pb->ring, &tx, rec_bytes(pb, nb))) break;   /* cannot be */
        bm_ring_wtx_put(pb->ring, &tx, &h, sizeof h);
        for (uint32_t c = 0; c < pb->n_chans; c++)
            bm_ring_wtx_put(pb->ring, &tx, pb->scratch + (size_t)c * PB_CHUNK_FRAMES + off,
                            (size_t)nb * sizeof(bm_sample_t));
        bm_ring_wtx_commit(pb->ring, &tx);
    }
    pb->pos = at + n;
    if (!late) pb->margin_blocks = 4;
    push_automation_locked(pb, pb->pos);
    check_ready_locked(pb);
    return true;
}

static void reader_main(void *arg)
{
    bm_playback *pb = arg;
    bm_mutex_lock(pb->lock);
    while (!pb->quit) {
        if (pb->req_seq != pb->done_seq) {
            reader_locate_locked(pb);
            continue;
        }
        if (!pb->active || !pb->open) {
            bm_cond_wait(pb->wake, pb->lock);
            continue;
        }
        if (!reader_stream_locked(pb)) bm_cond_wait_ms(pb->wake, pb->lock, PB_IDLE_WAIT_MS);
    }
    bm_mutex_unlock(pb->lock);
}

/* ------------------------------------------------------------------------
 * Create / destroy
 * --------------------------------------------------------------------- */

bm_playback *bm_playback_create(const bm_playback_config *cfg)
{
    if (!cfg || cfg->sample_rate == 0 || cfg->block_frames == 0 ||
        cfg->block_frames > BM_MAX_BLOCK)
        return NULL;
    bm_playback *pb = calloc(1, sizeof *pb);
    if (!pb) return NULL;
    pb->cfg = *cfg;
    pb->block = cfg->block_frames;

    const uint64_t rate = cfg->sample_rate;
    uint64_t ring = (uint64_t)(cfg->ring_ms ? cfg->ring_ms : 2000u) * rate / 1000u;
    uint64_t prefill = (uint64_t)(cfg->prefill_ms ? cfg->prefill_ms : 60u) * rate / 1000u;
    /* At least four blocks buffered before a play starts, and a ring that
     * holds that, a chunk being read and some more. */
    if (prefill < 4ull * pb->block) prefill = 4ull * pb->block;
    prefill = (prefill + pb->block - 1) / pb->block * pb->block;
    if (prefill > PB_CHUNK_FRAMES) prefill = PB_CHUNK_FRAMES / pb->block * pb->block;
    if (prefill == 0) prefill = pb->block;
    if (ring < prefill + 2ull * PB_CHUNK_FRAMES) ring = prefill + 2ull * PB_CHUNK_FRAMES;
    ring = (ring + pb->block - 1) / pb->block * pb->block;
    pb->ring_frames = (uint32_t)ring;
    pb->prefill_frames = (uint32_t)prefill;
    pb->tail_frames = (uint32_t)((uint64_t)BM_PLAYBACK_TAIL_MS * rate / 1000u);
    if (pb->tail_frames == 0) pb->tail_frames = 1;
    pb->cut_fade = (uint32_t)((uint64_t)BM_PLAYBACK_CUT_FADE_MS * rate / 1000u);
    if (pb->cfg.locate_timeout_ms == 0) pb->cfg.locate_timeout_ms = 2000;

    for (uint32_t f = 0; f < PB_MAX_FILES; f++) atomic_init(&pb->slot_of[f], -1);
    atomic_init(&pb->fill_min_bits, float_bits(1.0f));

    pb->lock = bm_mutex_create();
    pb->wake = bm_cond_create();
    pb->done = bm_cond_create();
    pb->state = malloc((size_t)PB_STATE_MAX * sizeof *pb->state);
    pb->loop_state = malloc((size_t)PB_STATE_MAX * sizeof *pb->loop_state);
    /* calloc touches nothing, and bm_playback_rt_read uses this.  Before
     * the reader thread exists: it writes here too. */
    bm_mem_touch(pb, sizeof *pb);
    if (pb->lock && pb->wake && pb->done && pb->state && pb->loop_state)
        pb->thread = bm_thread_create("bm-play", BM_PRIO_HIGH, reader_main, pb);
    if (!pb->thread) {
        bm_playback_destroy(pb);
        return NULL;
    }
    return pb;
}

static void close_files_locked(bm_playback *pb)
{
    for (uint32_t f = 0; f < pb->n_files; f++) {
        bm_rf64_reader_close(pb->file[f].r);
        free(pb->file[f].cut);
    }
    memset(pb->file, 0, sizeof pb->file);
    pb->n_files = 0;
    pb->n_chans = 0;
    pb->take_len = 0;
    bm_replay_log_close(pb->log);
    pb->log = NULL;
}

void bm_playback_destroy(bm_playback *pb)
{
    if (!pb) return;
    if (pb->thread) {
        bm_mutex_lock(pb->lock);
        pb->quit = true;
        bm_cond_broadcast(pb->wake);
        bm_mutex_unlock(pb->lock);
        bm_thread_join(pb->thread);
    }
    close_files_locked(pb);
    bm_ring_destroy(pb->ring);
    free(pb->scratch);
    free(pb->state);
    free(pb->loop_state);
    if (pb->done) bm_cond_destroy(pb->done);
    if (pb->wake) bm_cond_destroy(pb->wake);
    if (pb->lock) bm_mutex_destroy(pb->lock);
    free(pb);
}

/* ------------------------------------------------------------------------
 * Opening a take
 * --------------------------------------------------------------------- */

typedef struct cand {
    char     name[40];
    uint32_t id;             /* from take.json; 0 = found in the directory */
} cand;

typedef struct cand_list {
    cand     c[PB_MAX_FILES];
    uint32_t n;
    uint32_t dropped;
} cand_list;

static bool is_track_name(const char *name)
{
    const size_t len = strlen(name);
    if (len < 11 || len >= sizeof ((cand *)0)->name) return false;
    if (strncmp(name, "track-", 6) != 0 || strcmp(name + len - 4, ".wav") != 0) return false;
    for (size_t i = 6; i < len - 4; i++)
        if (name[i] < '0' || name[i] > '9') return false;
    return true;
}

static bool cand_add(cand_list *l, const char *name, uint32_t id)
{
    for (uint32_t i = 0; i < l->n; i++)
        if (strcmp(l->c[i].name, name) == 0) return true;
    if (l->n == PB_MAX_FILES) {
        l->dropped++;
        return false;
    }
    bm_strlcpy(l->c[l->n].name, name, sizeof l->c[l->n].name);
    l->c[l->n].id = id;
    l->n++;
    return true;
}

static bool list_cb(void *user, const char *name, bool is_dir)
{
    if (!is_dir && is_track_name(name)) cand_add(user, name, 0);
    return true;
}

static int cand_cmp(const void *a, const void *b)
{
    const cand *x = a, *y = b;
    /* Numerically, which for these names is: shorter first, then by text. */
    const size_t lx = strlen(x->name), ly = strlen(y->name);
    if (lx != ly) return lx < ly ? -1 : 1;
    return strcmp(x->name, y->name);
}

static bool hex16(const char *s, uint8_t out[16])
{
    if (!s || strlen(s) != 32) return false;
    for (int i = 0; i < 32; i++) {
        const char ch = s[i];
        int v = ch >= '0' && ch <= '9' ? ch - '0' : ch >= 'a' && ch <= 'f' ? ch - 'a' + 10 : -1;
        if (v < 0) return false;
        out[i / 2] = (uint8_t)(i % 2 ? out[i / 2] | v : v << 4);
    }
    return true;
}

/* What take.json says the take holds.  A take without it, or with one that
 * cannot be read, is played from the files that are there. */
static void read_take_json(const char *dir, cand_list *l, uint8_t uuid[16], bool *have_uuid)
{
    char path[BM_PATH_LEN];
    char *text = NULL;
    size_t len = 0;
    if (!bm_path_join(path, sizeof path, dir, "take.json") ||
        bm_fs_read_all(path, &text, &len, PB_TAKE_JSON_MAX) != BM_OK)
        return;
    bm_json *v = bm_json_parse(text, len, NULL, 0);
    free(text);
    if (!v) return;
    *have_uuid = hex16(bm_json_str(bm_json_get(v, "uuid"), NULL), uuid);
    const bm_json *tracks = bm_json_get(v, "tracks");
    for (size_t i = 0; i < bm_json_len(tracks); i++) {
        const bm_json *t = bm_json_at(tracks, i);
        int64_t id = 0;
        if (!bm_json_int(bm_json_get(t, "id"), 1, UINT32_MAX, &id)) continue;
        const char *file = bm_json_str(bm_json_get(t, "file"), NULL);
        char name[40];
        if (!file || !is_track_name(file)) {
            snprintf(name, sizeof name, "track-%04u.wav", (unsigned)id);
            file = name;
        }
        cand_add(l, file, (uint32_t)id);
    }
    bm_json_free(v);
}

static void note_problem(bm_take_info *info, const char *name, const char *what)
{
    if (info->problem[0] == '\0') snprintf(info->problem, sizeof info->problem, "%s %s", name, what);
}

static bool ensure_buffers_locked(bm_playback *pb)
{
    const size_t per = rec_bytes(pb, pb->block);
    const size_t want = (size_t)(pb->ring_frames / pb->block) * per;
    pb->ring_target = want;
    if (!pb->ring || pb->ring_bytes_min < want) {
        bm_ring_destroy(pb->ring);
        /* One record more than the target, so a record always fits when the
         * reader has seen room for it. */
        pb->ring = bm_ring_create(want + per);
        pb->ring_bytes_min = pb->ring ? want : 0;
        if (!pb->ring) return false;
    } else {
        bm_ring_reset(pb->ring);
    }
    const size_t slen = (size_t)(pb->n_chans ? pb->n_chans : 1) * PB_CHUNK_FRAMES;
    if (!pb->scratch || pb->scratch_len < slen) {
        free(pb->scratch);
        pb->scratch = calloc(slen, sizeof *pb->scratch);
        pb->scratch_len = pb->scratch ? slen : 0;
        if (!pb->scratch) return false;
    }
    return true;
}

static int set_edits_locked(bm_playback *pb, const bm_edits *edits)
{
    bm_span *cut[PB_MAX_FILES] = { 0 };
    int n[PB_MAX_FILES] = { 0 };
    for (uint32_t f = 0; f < pb->n_files; f++) {
        n[f] = bm_edits_spans(edits, pb->file[f].track_id, &cut[f]);
        if (n[f] >= 0) continue;
        while (f-- > 0) free(cut[f]);
        return BM_ERR_NOMEM;
    }
    for (uint32_t f = 0; f < pb->n_files; f++) {
        free(pb->file[f].cut);
        pb->file[f].cut = cut[f];
        pb->file[f].n_cuts = n[f];
    }
    return BM_OK;
}

/* Waits until the reader is not in the disk and will not go there. */
static void park_reader_locked(bm_playback *pb)
{
    pb->active = false;
    pb->done_seq = pb->req_seq;       /* a pending request is void */
    pb->ready = false;
    while (pb->busy) bm_cond_wait(pb->done, pb->lock);
}

static void close_locked(bm_playback *pb)
{
    atomic_store_explicit(&pb->rt_open, false, memory_order_release);
    park_reader_locked(pb);
    pb->open = false;
    close_files_locked(pb);
    match_model_locked(pb, NULL);
}

int bm_playback_open(bm_playback *pb, const char *take_dir, const bm_model *model,
                     bm_take_info *info_out)
{
    bm_take_info info;
    memset(&info, 0, sizeof info);
    if (info_out) *info_out = info;
    if (!pb || !take_dir) return BM_ERR_INVALID;

    bm_mutex_lock(pb->lock);
    close_locked(pb);

    char path[BM_PATH_LEN];
    int rc = BM_OK;
    bm_fs_info fi;
    if (bm_fs_stat(take_dir, &fi) != BM_OK || !fi.is_dir) rc = BM_ERR_NOT_FOUND;
    /* An unfinished take is repaired before it is played (SESSION_FORMAT 9). */
    if (rc == BM_OK && bm_path_join(path, sizeof path, take_dir, "RECORDING") &&
        bm_fs_stat(path, NULL) == BM_OK)
        rc = BM_ERR_STATE;
    if (rc != BM_OK) {
        bm_mutex_unlock(pb->lock);
        return rc;
    }
    info.recovered = bm_path_join(path, sizeof path, take_dir, "RECOVERED") &&
                     bm_fs_stat(path, NULL) == BM_OK;

    cand_list *cl = calloc(1, sizeof *cl);
    if (!cl) {
        bm_mutex_unlock(pb->lock);
        return BM_ERR_NOMEM;
    }
    uint8_t uuid[16] = { 0 };
    bool have_uuid = false;
    read_take_json(take_dir, cl, uuid, &have_uuid);
    bm_fs_list(take_dir, list_cb, cl);
    qsort(cl->c, cl->n, sizeof cl->c[0], cand_cmp);

    bool other_rate = false;
    for (uint32_t i = 0; i < cl->n && rc == BM_OK; i++) {
        const cand *c = &cl->c[i];
        pb_file *pf = &pb->file[pb->n_files];
        bm_wav_format fmt;
        bm_wav_ident ident;
        uint64_t frames = 0;
        bm_rf64_reader *r = NULL;
        int orc = bm_path_join(path, sizeof path, take_dir, c->name)
                      ? bm_rf64_open(&r, path, &fmt, &ident, &frames) : BM_ERR_INVALID;
        if (orc == BM_ERR_NOMEM) {
            rc = orc;
            break;
        }
        if (orc != BM_OK) {
            info.n_unreadable++;
            note_problem(&info, c->name, orc == BM_ERR_NOT_FOUND ? "is missing" : "cannot be read");
            continue;
        }
        if (!have_uuid) {
            memcpy(uuid, ident.take_uuid, 16);
            have_uuid = true;
        }
        if (memcmp(uuid, ident.take_uuid, 16) != 0 || (c->id && c->id != ident.track_id)) {
            bm_rf64_reader_close(r);
            info.n_unreadable++;
            note_problem(&info, c->name, "belongs to another take");
            continue;
        }
        if (fmt.sample_rate != pb->cfg.sample_rate) {
            other_rate = true;
            info.sample_rate = fmt.sample_rate;
            bm_rf64_reader_close(r);
            continue;
        }
        pf->r = r;
        pf->track_id = ident.track_id;
        pf->channels = fmt.channels;
        pf->frames = frames;
        pf->chan_base = pb->n_chans;
        bm_strlcpy(pf->name, c->name, sizeof pf->name);
        pb->n_chans += fmt.channels;
        pb->n_files++;
        if (frames > pb->take_len) pb->take_len = frames;
        info.sample_rate = fmt.sample_rate;
        info.bit_depth = (uint8_t)fmt.bit_depth;
    }
    if (rc == BM_OK && cl->dropped)
        bm_log(BM_LOG_WARN, "playback: %s has more than %d track files; %u are not played",
               take_dir, PB_MAX_FILES, (unsigned)cl->dropped);
    const uint32_t n_cand = cl->n;
    free(cl);

    if (rc == BM_OK && other_rate) rc = BM_ERR_UNSUPPORTED;
    if (rc == BM_OK && pb->n_files == 0) rc = n_cand ? BM_ERR_FORMAT : BM_ERR_NOT_FOUND;
    if (rc == BM_OK && !ensure_buffers_locked(pb)) rc = BM_ERR_NOMEM;
    if (rc != BM_OK) {
        close_files_locked(pb);
        bm_mutex_unlock(pb->lock);
        if (info_out) {
            info_out->sample_rate = info.sample_rate;
            info_out->n_unreadable = info.n_unreadable;
            memcpy(info_out->problem, info.problem, sizeof info.problem);
        }
        return rc;
    }

    for (uint32_t f = 0; f < pb->n_files; f++)
        if (pb->file[f].frames < pb->take_len) {
            info.n_short++;
            note_problem(&info, pb->file[f].name, "is shorter than the take");
        }

    bm_edits edits;
    info.edits_error = bm_edits_load(take_dir, &edits);
    if (info.edits_error == BM_OK) info.edits_error = set_edits_locked(pb, &edits);
    bm_edits_free(&edits);

    int lrc = bm_replay_log_open(&pb->log, take_dir);
    if (lrc != BM_OK) {
        pb->log = NULL;
        if (lrc != BM_ERR_NOT_FOUND)
            bm_log(BM_LOG_WARN, "playback: %s: the automation log is not usable: %s", take_dir,
                   bm_strerror(lrc));
    }

    match_model_locked(pb, model);
    info.length = pb->take_len;
    info.n_tracks = pb->n_files;
    for (uint32_t f = 0; f < pb->n_files; f++)
        if (atomic_load(&pb->slot_of[f]) >= 0) info.n_matched++;
    info.has_automation = pb->log != NULL;

    pb->open = true;
    atomic_store_explicit(&pb->rt_end, pb->take_len, memory_order_release);
    atomic_store_explicit(&pb->rt_next, 0, memory_order_release);
    atomic_store_explicit(&pb->rt_running, false, memory_order_release);
    atomic_store_explicit(&pb->rt_open, true, memory_order_release);
    bm_mutex_unlock(pb->lock);
    if (info_out) *info_out = info;
    return BM_OK;
}

void bm_playback_close(bm_playback *pb)
{
    if (!pb) return;
    bm_mutex_lock(pb->lock);
    close_locked(pb);
    bm_mutex_unlock(pb->lock);
}

void bm_playback_set_model(bm_playback *pb, const bm_model *model)
{
    if (!pb) return;
    bm_mutex_lock(pb->lock);
    match_model_locked(pb, model);
    bm_mutex_unlock(pb->lock);
}

int bm_playback_set_edits(bm_playback *pb, const bm_edits *edits)
{
    if (!pb) return BM_ERR_INVALID;
    bm_mutex_lock(pb->lock);
    const int rc = set_edits_locked(pb, edits);
    bm_mutex_unlock(pb->lock);
    return rc;
}

/* ------------------------------------------------------------------------
 * Locate
 * --------------------------------------------------------------------- */

void bm_playback_set_loop(bm_playback *pb, bm_frames_t start, bm_frames_t end,
                          bm_frames_t *eff_start, bm_frames_t *eff_end)
{
    bm_frames_t ls = 0, le = 0;
    if (pb) {
        bm_mutex_lock(pb->lock);
        pb->req_loop_start = start;
        pb->req_loop_end = end;
        effective_loop_locked(pb, &ls, &le);
        bm_mutex_unlock(pb->lock);
    }
    if (eff_start) *eff_start = ls;
    if (eff_end) *eff_end = le;
}

int bm_playback_locate_begin(bm_playback *pb, bm_frames_t take_frame, uint32_t epoch,
                             bool replay_automation)
{
    if (!pb) return BM_ERR_INVALID;
    bm_mutex_lock(pb->lock);
    if (!pb->open) {
        bm_mutex_unlock(pb->lock);
        return BM_ERR_STATE;
    }
    pb->req_frame = take_frame > pb->take_len ? pb->take_len : take_frame;
    pb->req_epoch = epoch;
    pb->req_replay = replay_automation;
    pb->req_ns = bm_time_ns();
    pb->req_seq++;
    pb->ready = false;
    bm_cond_broadcast(pb->wake);
    bm_mutex_unlock(pb->lock);
    return BM_OK;
}

bool bm_playback_wait_ready(bm_playback *pb, uint32_t timeout_ms)
{
    if (!pb) return false;
    const uint64_t deadline = bm_time_ns() + (uint64_t)timeout_ms * 1000000u;
    bm_mutex_lock(pb->lock);
    for (;;) {
        if (!pb->open || (pb->ready && pb->done_seq == pb->req_seq)) break;
        const uint64_t now = bm_time_ns();
        if (now >= deadline) break;
        uint64_t ms = (deadline - now + 999999u) / 1000000u;
        bm_cond_wait_ms(pb->done, pb->lock, (uint32_t)(ms > 50 ? 50 : ms));
    }
    const bool ready = pb->open && pb->ready && pb->done_seq == pb->req_seq;
    bm_mutex_unlock(pb->lock);
    return ready;
}

bool bm_playback_locate_taken(bm_playback *pb)
{
    if (!pb) return true;
    bm_mutex_lock(pb->lock);
    const bool taken = !pb->open || pb->done_seq == pb->req_seq;
    bm_mutex_unlock(pb->lock);
    return taken;
}

int bm_playback_locate(bm_playback *pb, bm_frames_t take_frame, uint32_t epoch,
                       bool replay_automation)
{
    int rc = bm_playback_locate_begin(pb, take_frame, epoch, replay_automation);
    if (rc != BM_OK) return rc;
    return bm_playback_wait_ready(pb, pb->cfg.locate_timeout_ms) ? BM_OK : BM_ERR_TIMEOUT;
}

/* ------------------------------------------------------------------------
 * The realtime thread
 * --------------------------------------------------------------------- */

void bm_playback_rt_read(bm_playback *pb, bm_playback_block *blk)
{
    blk->filled = 0;
    blk->end = true;
    if (!pb || !atomic_load_explicit(&pb->rt_open, memory_order_acquire)) return;

    const bm_frames_t pos = blk->take_frame;
    const uint32_t n = blk->nframes;
    /* The end of the play: of the take, or never for one that loops. */
    const bm_frames_t len = atomic_load_explicit(&pb->rt_end, memory_order_acquire);
    if (pos >= len) return;
    blk->end = len - pos <= n;

    atomic_store_explicit(&pb->rt_next, pos + n, memory_order_release);
    atomic_store_explicit(&pb->rt_running, true, memory_order_release);

    /* The reader's headroom: what was waiting when this block was due. */
    const float fill = pb->ring_target
                           ? (float)bm_ring_read_avail(pb->ring) / (float)pb->ring_target : 0.0f;
    if (fill < bits_float((uint32_t)atomic_load_explicit(&pb->fill_min_bits, memory_order_relaxed)))
        atomic_store_explicit(&pb->fill_min_bits, float_bits(fill), memory_order_relaxed);

    rec_hdr h;
    for (;;) {
        if (!bm_ring_peek(pb->ring, &h, sizeof h)) goto missing;
        if (h.frame == pos && h.nframes <= n) break;
        if (h.frame >= pos + n) goto missing;          /* a block still to come */
        /* Late, or not one of this play's blocks: drop it. */
        bm_ring_skip(pb->ring, rec_bytes(pb, h.nframes));
    }

    {
        bm_ring_tx tx;
        if (!bm_ring_rtx_begin(pb->ring, &tx, rec_bytes(pb, h.nframes))) goto missing;
        bm_ring_rtx_get(pb->ring, &tx, NULL, sizeof h);
        const size_t bytes = (size_t)h.nframes * sizeof(bm_sample_t);
        uint64_t filled = 0;
        for (uint32_t f = 0; f < pb->n_files; f++) {
            const int slot = atomic_load_explicit(&pb->slot_of[f], memory_order_acquire);
            for (uint32_t c = 0; c < pb->file[f].channels; c++) {
                bm_sample_t *dst = slot >= 0 && c < BM_MAX_TRACK_CHANNELS ? blk->bufs[slot][c] : NULL;
                bm_ring_rtx_get(pb->ring, &tx, dst, bytes);
                if (!dst) continue;
                if (h.nframes < n)
                    memset(dst + h.nframes, 0, (size_t)(n - h.nframes) * sizeof(bm_sample_t));
                /* The end of the take fades out; a block after a gap fades in. */
                if (len - pos < (bm_frames_t)n + pb->tail_frames) {
                    const float step = 1.0f / (float)pb->tail_frames;
                    for (uint32_t i = 0; i < h.nframes; i++) {
                        const bm_frames_t to_end = len - (pos + i);
                        if (to_end < pb->tail_frames) dst[i] *= (float)to_end * step;
                    }
                }
                if (pb->rt_gap) {
                    const float step = 1.0f / (float)n;
                    for (uint32_t i = 0; i < h.nframes; i++) dst[i] *= (float)(i + 1) * step;
                }
            }
            if (slot >= 0) filled |= 1ull << slot;
        }
        bm_ring_rtx_commit(pb->ring, &tx);
        blk->filled = filled;
        pb->rt_gap = false;
    }
    return;

missing:
    pb->rt_gap = true;
    atomic_fetch_add_explicit(&pb->st_underruns, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&pb->st_underrun_frames, len - pos < n ? len - pos : n,
                              memory_order_relaxed);
}

/* ------------------------------------------------------------------------
 * Statistics
 * --------------------------------------------------------------------- */

void bm_playback_get_stats(bm_playback *pb, bm_playback_stats *out)
{
    memset(out, 0, sizeof *out);
    out->ring_fill_min = 1.0f;
    if (!pb) return;
    bm_mutex_lock(pb->lock);
    out->open = pb->open;
    if (pb->open && pb->ring_target) {
        float fill = (float)bm_ring_read_avail(pb->ring) / (float)pb->ring_target;
        out->ring_fill = fill > 1.0f ? 1.0f : fill;
        out->queued_frames = queued_frames(pb);
    }
    out->read_pos = pb->active ? pb->pos : 0;
    out->auto_pos = !pb->active ? 0 : pb->auto_on ? pb->auto_pos : pb->play_end;
    bm_mutex_unlock(pb->lock);
    out->underruns = atomic_load_explicit(&pb->st_underruns, memory_order_relaxed);
    out->underrun_frames = atomic_load_explicit(&pb->st_underrun_frames, memory_order_relaxed);
    out->read_errors = atomic_load_explicit(&pb->st_read_errors, memory_order_relaxed);
    out->late_records = atomic_load_explicit(&pb->st_late, memory_order_relaxed);
    out->auto_events = atomic_load_explicit(&pb->st_auto_events, memory_order_relaxed);
    out->auto_late = atomic_load_explicit(&pb->st_auto_late, memory_order_relaxed);
    out->frames_read = atomic_load_explicit(&pb->st_frames_read, memory_order_relaxed);
    out->ring_fill_min = bits_float((uint32_t)atomic_load_explicit(&pb->fill_min_bits,
                                                                   memory_order_relaxed));
    out->last_locate_ms = (double)atomic_load_explicit(&pb->st_locate_us, memory_order_relaxed) /
                          1000.0;
}
