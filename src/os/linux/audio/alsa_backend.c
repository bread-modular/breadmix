/*
 * alsa_backend.c - the Linux audio backend (bm_audio_backend.h).
 *
 * Written against alsa_io.h only: no OS header here.  The kernel side is
 * alsa_kernel.c; the tests put simulated cards behind the same table.
 *
 * Threads while a stream runs:
 *
 *   bm-audio   realtime.  The master card's capture is the clock: wait for
 *              one block, read it, pull one block from every other card's
 *              capture drift corrector, call the engine, push one block to
 *              every other card's playback drift corrector, write the block
 *              to the master's playback.
 *   bm-dev<n>  realtime, one per further card.  Wait for a block of that
 *              card; if it captures, read, convert and push into its capture
 *              drift corrector; if it plays, pull from its playback drift
 *              corrector, convert and write.
 *   bm-alsa    normal priority.  The supervisor: closes and re-opens
 *              devices that failed.  The realtime threads never open or
 *              close anything.
 *
 * Who owns a device's streams is the device's `state`:
 *
 *   DEV_RUN     its realtime thread.  On an xrun the thread recovers by
 *               itself (drop, prepare, start).  When the device is gone it
 *               sets DEV_FAILED and never touches the streams again.
 *   DEV_FAILED  the supervisor: closes them, tries to open the device
 *               again a few times a second, and sets DEV_READY when that
 *               worked.
 *   DEV_READY   prepared streams waiting for the realtime thread, which
 *               starts them and sets DEV_RUN.
 *
 * A device that was re-opened is on probation until a block of it has gone
 * through: it counts as present only then, and if none comes it goes back
 * to the supervisor at once, which takes longer over each further try.  So
 * a card that opens but does not work (wedged, no word clock, an error
 * from every call) costs a few milliseconds every two seconds, not a
 * restart per block, and is taken up again when it works.
 *
 * While the MASTER is gone the audio thread keeps the engine going on the
 * monotonic clock, block after block, with the master's inputs silent and
 * its outputs discarded: a recording of the other cards continues, the
 * 64-bit frame counter never stops, and when the card is back the stream
 * resumes.  While another card is gone its drift corrector delivers
 * silence; nothing else notices.
 */
#include "alsa_io.h"

#include "breadmix/bm_platform.h"
#include "breadmix/bm_resample.h"
#include "breadmix/bm_util.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * Silence in the playback buffer at start.  It is the output latency, and
 * it is what the card plays while a block is on its way: the block itself
 * (the card plays one while we work on the next), plus the card's own lead
 * (its FIFO, and the delay between a period boundary and its interrupt:
 * about 1 ms on an HDA codec), plus how late the audio thread may wake.
 * Two blocks, and at least one block + PREFILL_SLACK_US.  With blocks of 64
 * frames two blocks alone (2.7 ms) underran on every period on the
 * development machine's HDA codec.
 */
#define PREFILL_MIN_BLOCKS 2
#ifndef PREFILL_SLACK_US
#define PREFILL_SLACK_US   4000
#endif
/*
 * Without realtime priority the audio thread waits its turn like any other:
 * on the development machine, with a compiler running beside it, it came
 * 4 ms and more late several times in half an hour, and each time the
 * playback buffer ran empty (docs/notes/hardware.md).  So the slack is
 * larger then; the price is output latency, and the status says that the
 * thread is not realtime.
 */
#ifndef PREFILL_SLACK_NORT_US
#define PREFILL_SLACK_NORT_US 12000
#endif
#define WAIT_MS         200    /* realtime threads look at `run` this often */
#define STALL_WAITS     5      /* this many empty waits: restart the stream */
#define STALL_RESTARTS  2      /* master: restarts without a block before it */
                               /* counts as gone (the engine's clock goes on) */
#define FAIL_RESTARTS   8      /* restarts in a row, no block between them, */
                               /* before a card counts as gone              */
#define PROBATION_MS    30     /* a re-opened card has its period and this  */
                               /* long for its first block                  */
#define RETRY_MAX_TICKS 8      /* supervisor: at most this many SUPERVISE_MS */
                               /* between tries at a card that keeps failing */
#define SUPERVISE_MS    250
#define TIMING_LOG_S    300    /* the supervisor logs the timing (debug level) */
#define MAX_LISTED      64
#define MAX_SAMPLE_BYTES 4

enum { DEV_RUN = 0, DEV_FAILED = 1, DEV_READY = 2 };

/*
 * How the audio thread kept time, measured by itself: one writer (that
 * thread: a load and a store, no lock prefix), any reader.  A histogram
 * with TIMING_SUB buckets per octave of nanoseconds is small, costs a few
 * instructions per block and gives a percentile to within 9 %.
 */
#define TIMING_SUB     8u
#define TIMING_OCTAVES 36u               /* up to 2^36 ns = 68 s */
#define TIMING_BUCKETS (TIMING_OCTAVES * TIMING_SUB)

typedef struct timing {
    atomic_uint_fast32_t work[TIMING_BUCKETS];   /* a block: read, engine, write */
    atomic_uint_fast32_t gap[TIMING_BUCKETS];    /* from one block's start to the next's */
    atomic_uint_fast64_t blocks;
    atomic_uint_fast64_t work_sum_ns, work_max_ns;
    atomic_uint_fast64_t gap_max_ns;             /* between two blocks' starts */
    atomic_uint_fast64_t xrun_gap_max_ns;        /* from a block's start to the xrun found after it */
    atomic_uint_fast64_t backlog_max;            /* frames waiting beyond the block at wake-up */
    atomic_uint_fast64_t short_writes;           /* blocks the playback buffer had no room for */
    uint64_t             last_start_ns;          /* the audio thread's own */
} timing;

static uint32_t timing_bucket(uint64_t ns)
{
    uint32_t e = 0;
    while (e + 1 < TIMING_OCTAVES && (ns >> (e + 1)) != 0) e++;
    if (e < 3) return (uint32_t)ns;                        /* 0..7 ns: exact */
    return e * TIMING_SUB + (uint32_t)((ns >> (e - 3)) & (TIMING_SUB - 1));
}

/* The largest value that falls into a bucket. */
static uint64_t timing_bucket_top(uint32_t idx)
{
    const uint32_t e = idx / TIMING_SUB, sub = idx % TIMING_SUB;
    if (e < 3) return idx;
    return ((uint64_t)(TIMING_SUB + sub + 1) << (e - 3)) - 1;
}

static void timing_max(atomic_uint_fast64_t *a, uint64_t v)
{
    if (v > atomic_load_explicit(a, memory_order_relaxed))
        atomic_store_explicit(a, v, memory_order_relaxed);
}

static void timing_reset(timing *t)
{
    for (uint32_t i = 0; i < TIMING_BUCKETS; i++) atomic_store(&t->work[i], 0);
    for (uint32_t i = 0; i < TIMING_BUCKETS; i++) atomic_store(&t->gap[i], 0);
    atomic_store(&t->xrun_gap_max_ns, 0);
    atomic_store(&t->blocks, 0);
    atomic_store(&t->work_sum_ns, 0);
    atomic_store(&t->work_max_ns, 0);
    atomic_store(&t->gap_max_ns, 0);
    atomic_store(&t->backlog_max, 0);
    atomic_store(&t->short_writes, 0);
    t->last_start_ns = 0;
}

static void timing_add(atomic_uint_fast64_t *a, uint64_t v)
{
    atomic_store_explicit(a, atomic_load_explicit(a, memory_order_relaxed) + v,
                          memory_order_relaxed);
}

typedef struct alsa_backend alsa_backend;

typedef struct alsa_dev {
    alsa_backend *owner;
    uint32_t      index;             /* 0 = master */
    char          id[BM_ID_LEN];
    char          name[BM_NAME_LEN];

    /* what was opened; fixed until close */
    bool     want_cap, want_play;
    uint32_t cap_ch, play_ch;        /* channels the streams run with */
    uint32_t in_ch, out_ch;          /* of those, the ones the engine sees */
    uint32_t first_in, first_out;    /* index of its first flat input / output */
    uint32_t prefill_blocks;         /* playback prefill for this device */
    alsa_caps caps_c, caps_p;        /* what the card said at the first open */
    const char *failed;              /* which direction did not open ("capture" ...) */
    bm_audio_device_info cache;      /* for enumerate while we hold it */

    /* the streams: see `state` for who may touch them */
    alsa_pcm *cap, *play;
    alsa_hw   cap_hw, play_hw;
    bool      linked;
    atomic_int  state;
    atomic_bool present;

    /* its realtime thread's own */
    uint8_t     *cap_buf, *play_buf; /* one block in the card's format */
    uint32_t     idle_waits;
    uint32_t     stalls;         /* master: restarts for a stall, no block since */
    uint32_t     fails;          /* restarts since the last block that went through */
    bool         probation;      /* re-opened, no block yet: see the file comment */
    bm_thread   *thread;             /* extra cards only */
    bm_sample_t *fbuf;               /* extra cards: capture block, interleaved */
    bm_drift    *drift;              /* extra cards: capture drift corrector */
    bm_sample_t *play_in_fbuf;       /* audio thread: extra playback block, interleaved */
    bm_sample_t *play_out_buf;       /* extra thread: playback block, planar */
    bm_sample_t *play_out_ptrs[BM_MAX_OUTPUTS];
    bm_drift    *play_drift;         /* extra cards: playback drift corrector */
    atomic_uint_fast64_t restarts;   /* xruns recovered (extra cards) */

    /* the supervisor's own */
    bool     reported_lost;
    uint32_t retry_step, retry_wait;     /* ticks between tries, ticks still to wait */
} alsa_dev;

struct alsa_backend {
    bm_audio_backend base;
    const alsa_io   *io;

    bool                 opened, started;
    bm_audio_config      cfg;
    bm_audio_stream_info info;
    uint32_t             n_dev;
    alsa_dev             dev[BM_MAX_DEVICES];

    uint32_t           late_frames;               /* how late a thread may come: the slack */
    bm_sample_t       *in_buf, *out_buf;          /* planar, one block */
    bm_sample_t       *in_w[BM_MAX_INPUTS];
    const bm_sample_t *in_ptrs[BM_MAX_INPUTS];
    bm_sample_t       *out_ptrs[BM_MAX_OUTPUTS];

    bm_thread *audio_thread, *sup_thread;
    bm_mutex  *sup_mutex;
    bm_cond   *sup_cond;
    bool       sup_stop;                          /* under sup_mutex */
    atomic_bool run;

    /* the audio thread's own */
    uint64_t blocks;
    uint64_t last_time_ns;
    bool     xrun_pending;

    atomic_bool          realtime;
    atomic_uint_fast64_t frames, xruns;
    timing               timing;
};

/* ------------------------------------------------------------------------
 * Opening and closing one device's streams (control thread or supervisor)
 * --------------------------------------------------------------------- */

static void dev_close_streams(alsa_dev *d)
{
    const alsa_io *io = d->owner->io;
    if (d->cap) io->close(d->cap);
    if (d->play) io->close(d->play);
    d->cap = NULL;
    d->play = NULL;
    d->linked = false;
}

/* Opens one stream with `ch` channels, or when the card refuses that count
 * and `fallback_ch` is another, with that. */
static int stream_open(alsa_dev *d, int stream, uint32_t *ch, uint32_t fallback_ch,
                       uint32_t buffer_blocks, alsa_pcm **out, alsa_hw *hw)
{
    const alsa_backend *b = d->owner;
    const alsa_io *io = b->io;
    alsa_pcm *p = NULL;
    int rc = io->open(io->ctx, d->id, stream, &p);
    if (rc != BM_OK) return rc;

    for (int attempt = 0; attempt < 2; attempt++) {
        memset(hw, 0, sizeof *hw);
        hw->rate = b->info.sample_rate;
        hw->channels = attempt == 0 ? *ch : fallback_ch;
        hw->period = b->info.block_frames;
        hw->wake_frames = b->info.block_frames;
        hw->buffer_min = buffer_blocks * b->info.block_frames;
        /* A card without capture is paced by its playback stream.  Waking
         * whenever a block fits would fill the whole (deep) buffer, many
         * blocks of latency: wake when the queue is down to the prefill. */
        if (stream == ALSA_PLAYBACK && !d->want_cap)
            hw->queue_frames = d->prefill_blocks * b->info.block_frames;
        rc = io->setup(p, hw);
        if (rc == BM_OK) {
            *ch = hw->channels;
            *out = p;
            return BM_OK;
        }
        if (rc != BM_ERR_UNSUPPORTED || fallback_ch == *ch || fallback_ch == 0) break;
    }
    io->close(p);
    return rc;
}

/*
 * Opens, configures and prepares the streams of a device whose channel
 * counts are already decided (d->cap_ch / d->play_ch; 0 = to be decided
 * from the card: first open).
 */
static int dev_open_streams(alsa_dev *d, uint32_t want_in, uint32_t want_out)
{
    const alsa_io *io = d->owner->io;
    int rc = BM_OK;

    d->failed = "capture";
    if (d->want_cap) {
        uint32_t ch = d->cap_ch, fallback = 0;
        if (ch == 0) {
            /* first open: ask the card what it has */
            alsa_pcm *probe = NULL;
            rc = io->open(io->ctx, d->id, ALSA_CAPTURE, &probe);
            if (rc != BM_OK) return rc;
            alsa_caps *caps = &d->caps_c;
            rc = io->caps(probe, caps);
            io->close(probe);
            if (rc != BM_OK) return rc;
            if (want_in > caps->ch_max) return BM_ERR_UNSUPPORTED;
            /* a card with 18 inputs runs with 18 even if 2 are wanted */
            ch = want_in ? want_in : caps->ch_max;
            if (ch < caps->ch_min) ch = caps->ch_min;
            if (ch > BM_MAX_INPUTS) ch = BM_MAX_INPUTS;
            fallback = caps->ch_max;
        }
        rc = stream_open(d, ALSA_CAPTURE, &ch, fallback, 2, &d->cap, &d->cap_hw);
        if (rc != BM_OK) return rc;
        if (d->cap_ch == 0) d->cap_ch = ch;
        else if (ch != d->cap_ch) rc = BM_ERR_UNSUPPORTED;   /* not the card it was */
    }
    if (rc == BM_OK) d->failed = "playback";
    if (rc == BM_OK && d->want_play) {
        uint32_t ch = d->play_ch, fallback = 0;
        if (ch == 0) {
            alsa_pcm *probe = NULL;
            rc = io->open(io->ctx, d->id, ALSA_PLAYBACK, &probe);
            alsa_caps *caps = &d->caps_p;
            if (rc == BM_OK) {
                rc = io->caps(probe, caps);
                io->close(probe);
            }
            if (rc == BM_OK && want_out > caps->ch_max) rc = BM_ERR_UNSUPPORTED;
            if (rc == BM_OK) {
                ch = want_out ? want_out : caps->ch_max;
                if (ch < caps->ch_min) ch = caps->ch_min;
                if (ch > BM_MAX_OUTPUTS) ch = BM_MAX_OUTPUTS;
                fallback = caps->ch_max;
            }
        }
        if (rc == BM_OK)
            rc = stream_open(d, ALSA_PLAYBACK, &ch, fallback, d->prefill_blocks + 1,
                             &d->play, &d->play_hw);
        if (rc == BM_OK) {
            if (d->play_ch == 0) d->play_ch = ch;
            else if (ch != d->play_ch) rc = BM_ERR_UNSUPPORTED;
        }
    }
    if (rc == BM_OK) d->failed = NULL;
    if (rc == BM_OK && d->cap && d->play)
        d->linked = io->link(d->cap, d->play) == BM_OK;
    if (rc == BM_OK && d->cap && io->prepare(d->cap) != 0) rc = BM_ERR_IO;
    if (rc == BM_OK && d->play && !d->linked && io->prepare(d->play) != 0) rc = BM_ERR_IO;
    if (rc != BM_OK) dev_close_streams(d);
    return rc;
}

/* ------------------------------------------------------------------------
 * Realtime side: the master
 * --------------------------------------------------------------------- */

static uint64_t frames_ns(uint64_t frames, uint32_t rate)
{
    return frames * 1000000000ull / rate;
}

/* Drop, prepare, fill the playback buffer with prefill_blocks of silence,
 * start.  For the first start, after an xrun and for a re-opened card. */
static int master_restart(alsa_backend *b)
{
    alsa_dev *m = &b->dev[0];
    const alsa_io *io = b->io;
    const uint32_t n = b->info.block_frames;
    int rc;

    if (m->play) (void)io->drop(m->play);
    if (m->cap) (void)io->drop(m->cap);
    if (m->cap && (rc = io->prepare(m->cap)) != 0) return rc;
    if (m->play && (rc = io->prepare(m->play)) != 0) return rc;

    if (m->play) {
        memset(m->play_buf, 0, (size_t)n * m->play_ch * MAX_SAMPLE_BYTES);
        for (uint32_t i = 0; i < m->prefill_blocks; i++) {
            long w = io->write(m->play, m->play_buf, n);
            if (w < 0) return (int)w;
            if (w != (long)n) return ALSA_XRUN;
        }
    }
    if (m->cap && (rc = io->start(m->cap)) != 0) return rc;
    if (m->play && !(m->cap && m->linked) && (rc = io->start(m->play)) != 0) return rc;
    m->idle_waits = 0;
    b->timing.last_start_ns = 0;     /* the gap over a restart is not a wake-up interval */
    return 0;
}

/* One block to the engine: the other cards' inputs, the callback, and the
 * other cards' outputs. */
static void deliver(alsa_backend *b, uint64_t time_ns)
{
    const uint32_t n = b->info.block_frames;
    if (time_ns < b->last_time_ns) time_ns = b->last_time_ns;   /* never backwards */
    b->last_time_ns = time_ns;
    const bool xrun = b->xrun_pending;

    for (uint32_t k = 1; k < b->n_dev; k++) {
        alsa_dev *d = &b->dev[k];
        if (!d->drift) continue;
        /* after a break in the master's stream its time stamps start a new
         * line, and the other cards went on capturing meanwhile */
        if (xrun) bm_drift_pull_reset(d->drift);
        bm_drift_pull(d->drift, b->in_w + d->first_in, n, time_ns);
    }
    memset(b->out_buf, 0, (size_t)(b->info.n_out ? b->info.n_out : 1) * n * sizeof(bm_sample_t));

    bm_audio_block blk;
    blk.frame = b->blocks * n;
    blk.time_ns = time_ns;
    blk.nframes = n;
    blk.flags = 0;
    blk.n_in = b->info.n_in;
    blk.n_out = b->info.n_out;
    blk.in = b->in_ptrs;
    blk.out = b->out_ptrs;
    if (xrun) {
        blk.flags |= BM_BLOCK_XRUN;
        b->xrun_pending = false;
    }
    b->cfg.process(b->cfg.user, &blk);

    const uint64_t t_last = time_ns + frames_ns(n, b->info.sample_rate);
    for (uint32_t k = 1; k < b->n_dev; k++) {
        alsa_dev *d = &b->dev[k];
        if (!d->play_drift) continue;
        if (xrun) bm_drift_push_reset(d->play_drift);
        const uint32_t ch = d->out_ch;
        for (uint32_t i = 0; i < n; i++)
            for (uint32_t c = 0; c < ch; c++)
                d->play_in_fbuf[(size_t)i * ch + c] = b->out_ptrs[d->first_out + c][i];
        bm_drift_push(d->play_drift, d->play_in_fbuf, n, t_last);
    }

    b->blocks++;
    atomic_store_explicit(&b->frames, b->blocks * n, memory_order_release);
}

/* How long a realtime thread waits for a block: a card on probation gets
 * its period (or the block, if longer) twice over and PROBATION_MS. */
static int wait_ms(const alsa_dev *d, const alsa_pcm *clk)
{
    if (!d->probation) return WAIT_MS;
    const alsa_backend *b = d->owner;
    uint32_t frames = b->info.block_frames;
    const alsa_hw *hw = clk == d->cap ? &d->cap_hw : &d->play_hw;
    if (hw->period > frames) frames = hw->period;
    return (int)(2000ull * frames / b->info.sample_rate) + PROBATION_MS;
}

/* A block of the device went through: it works. */
static void dev_proven(alsa_dev *d)
{
    d->idle_waits = 0;
    d->stalls = 0;
    d->fails = 0;
    if (d->probation) {
        d->probation = false;
        atomic_store_explicit(&d->present, true, memory_order_relaxed);
    }
}

/* One block's entry in the audio thread's timing. */
static void timing_block(timing *t, uint64_t start_ns, uint64_t end_ns, uint64_t backlog,
                         bool short_write)
{
    const uint64_t work = end_ns - start_ns;
    atomic_uint_fast32_t *slot = &t->work[timing_bucket(work)];
    atomic_store_explicit(slot, atomic_load_explicit(slot, memory_order_relaxed) + 1,
                          memory_order_relaxed);
    timing_add(&t->work_sum_ns, work);
    timing_max(&t->work_max_ns, work);
    if (t->last_start_ns) {
        const uint64_t gap = start_ns - t->last_start_ns;
        slot = &t->gap[timing_bucket(gap)];
        atomic_store_explicit(slot, atomic_load_explicit(slot, memory_order_relaxed) + 1,
                              memory_order_relaxed);
        timing_max(&t->gap_max_ns, gap);
    }
    t->last_start_ns = start_ns;
    timing_max(&t->backlog_max, backlog);
    if (short_write) timing_add(&t->short_writes, 1);
    timing_add(&t->blocks, 1);
}

/* Waits for a block of the master, runs it.  0 = a block went through,
 * 1 = nothing yet, ALSA_XRUN / ALSA_GONE. */
static int master_block(alsa_backend *b)
{
    alsa_dev *m = &b->dev[0];
    const alsa_io *io = b->io;
    const uint32_t n = b->info.block_frames;
    const uint32_t rate = b->info.sample_rate;
    alsa_pcm *clk = m->cap ? m->cap : m->play;

    int w = io->wait(clk, wait_ms(m, clk));
    if (w < 0) return w;
    if (w == 0) {
        if (m->probation) return ALSA_GONE;       /* re-opened, and nothing comes */
        /* a running card always has a block within WAIT_MS */
        if (++m->idle_waits < STALL_WAITS) return 1;
        m->idle_waits = 0;
        /* A restart helps a stream that is stuck.  A card that starts and
         * still delivers nothing (waiting for a word clock that is not
         * there) is as good as gone: the engine must not stand still. */
        return m->stalls++ >= STALL_RESTARTS ? ALSA_GONE : ALSA_XRUN;
    }
    alsa_status st;
    int rc = io->status(clk, &st);
    if (rc != 0) return rc;
    /* Not yet: a wake-up that was not for us (a signal).  For a master
     * without capture "a block" is not "room for a block" (the deep buffer
     * always has that) but the queue being down to the prefill: writing on
     * every wake-up would let the queue, and the output latency, grow. */
    if (st.avail < (m->cap ? n : m->play_hw.wake_frames)) return 1;
    m->idle_waits = 0;
    const uint64_t t_start = bm_time_ns();
    const uint64_t now = st.tstamp_ns ? st.tstamp_ns : t_start;
    bool short_write = false;

    uint64_t t_first;
    if (m->cap) {
        long r = io->read(m->cap, m->cap_buf, n);
        if (r < 0) return (int)r;
        if (r != (long)n) return ALSA_XRUN;
        /* `avail` frames had been captured at `now`; this block is the
         * oldest n of them */
        t_first = now - frames_ns(st.avail, rate);
        const uint32_t nb = bm_pcm_sample_bytes(m->cap_hw.format);
        const size_t frame = (size_t)nb * m->cap_ch;
        for (uint32_t c = 0; c < m->in_ch; c++)
            bm_pcm_to_float(m->cap_hw.format, m->cap_buf + (size_t)c * nb, frame, b->in_w[c], 1, n);
    } else {
        /* playback only: room for a block has just appeared */
        const uint64_t late = st.avail > m->play_hw.wake_frames
                              ? st.avail - m->play_hw.wake_frames : 0;
        const uint64_t off = frames_ns(n + late, rate);
        t_first = now > off ? now - off : 0;
    }

    deliver(b, t_first);

    if (m->play) {
        const uint32_t nb = bm_pcm_sample_bytes(m->play_hw.format);
        const size_t frame = (size_t)nb * m->play_ch;
        for (uint32_t c = 0; c < m->out_ch; c++)
            bm_pcm_from_float(m->play_hw.format, b->out_ptrs[c], 1, m->play_buf + (size_t)c * nb,
                              frame, n);
        long r = io->write(m->play, m->play_buf, n);
        if (r < 0) return (int)r;
        /* r < n: the buffer is full, we are a block ahead of the card (it
         * cannot stay so: capture and playback share a clock).  The rest
         * of this block is not played. */
        short_write = r != (long)n;
    }
    dev_proven(m);
    timing_block(&b->timing, t_start, bm_time_ns(), m->cap ? st.avail - n : 0, short_write);
    return 0;
}

static void audio_thread(void *arg)
{
    alsa_backend *b = arg;
    alsa_dev *m = &b->dev[0];
    const uint32_t n = b->info.block_frames;
    const uint64_t block_ns = frames_ns(n, b->info.sample_rate);
    uint64_t next_ns = bm_time_ns();

    while (atomic_load_explicit(&b->run, memory_order_acquire)) {
        int state = atomic_load_explicit(&m->state, memory_order_acquire);

        if (state == DEV_READY) {
            /* the supervisor has the card open again: on probation until a
             * block of it went through */
            if (master_restart(b) == 0) {
                m->probation = true;
                atomic_store_explicit(&m->state, DEV_RUN, memory_order_release);
                b->xrun_pending = true;      /* its first block follows a gap */
                continue;
            }
            atomic_store_explicit(&m->state, DEV_FAILED, memory_order_release);
            state = DEV_FAILED;
        }

        if (state == DEV_RUN) {
            const bool was_present = !m->probation;
            int rc = master_block(b);
            if (rc == ALSA_XRUN) {
                if (was_present) {
                    atomic_fetch_add_explicit(&b->xruns, 1, memory_order_relaxed);
                    b->xrun_pending = true;
                    /* how late this thread was when the card gave up waiting */
                    if (b->timing.last_start_ns)
                        timing_max(&b->timing.xrun_gap_max_ns, bm_time_ns() - b->timing.last_start_ns);
                }
                /* on probation, or restart after restart without a block:
                 * this card does not work now */
                if (m->probation || ++m->fails > FAIL_RESTARTS || master_restart(b) != 0)
                    rc = ALSA_GONE;
            }
            if (rc == ALSA_GONE) {
                /* The card is gone.  From here on the engine runs on the
                 * monotonic clock; the supervisor gets the streams. */
                m->probation = false;
                atomic_store_explicit(&m->state, DEV_FAILED, memory_order_release);
                if (was_present) {
                    for (uint32_t c = 0; c < m->in_ch; c++)
                        memset(b->in_w[c], 0, n * sizeof(bm_sample_t));
                    atomic_store_explicit(&m->present, false, memory_order_relaxed);
                    atomic_fetch_add_explicit(&b->xruns, 1, memory_order_relaxed);
                    b->xrun_pending = true;
                }
                /* the time spent waiting for a block that did not come is
                 * not made up for: the clock goes on from here */
                next_ns = bm_time_ns();
            }
            continue;
        }

        /* DEV_FAILED: free-running */
        next_ns += block_ns;
        const uint64_t now = bm_time_ns();
        if (now > next_ns + 4 * block_ns) next_ns = now;   /* we were held up: no burst */
        bm_sleep_until_ns(next_ns);
        deliver(b, next_ns - block_ns);
    }
}

/* ------------------------------------------------------------------------
 * Realtime side: a further card
 * --------------------------------------------------------------------- */

static int extra_restart(alsa_dev *d)
{
    const alsa_backend *b = d->owner;
    const alsa_io *io = b->io;
    const uint32_t n = b->info.block_frames;
    int rc;

    if (d->play) (void)io->drop(d->play);
    if (d->cap) (void)io->drop(d->cap);
    if (d->cap && (rc = io->prepare(d->cap)) != 0) return rc;
    if (d->play && (rc = io->prepare(d->play)) != 0) return rc;

    if (d->play) {
        memset(d->play_buf, 0, (size_t)n * d->play_ch * MAX_SAMPLE_BYTES);
        for (uint32_t i = 0; i < d->prefill_blocks; i++) {
            long w = io->write(d->play, d->play_buf, n);
            if (w < 0) return (int)w;
            if (w != (long)n) return ALSA_XRUN;
        }
    }
    if (d->cap && (rc = io->start(d->cap)) != 0) return rc;
    if (d->play && !(d->cap && d->linked) && (rc = io->start(d->play)) != 0) return rc;
    d->idle_waits = 0;
    return 0;
}

static int extra_block(alsa_dev *d)
{
    const alsa_backend *b = d->owner;
    const alsa_io *io = b->io;
    const uint32_t n = b->info.block_frames;
    const uint32_t rate = b->info.sample_rate;
    alsa_pcm *clk = d->cap ? d->cap : d->play;

    int w = io->wait(clk, wait_ms(d, clk));
    if (w < 0) return w;
    if (w == 0) {
        if (d->probation) return ALSA_GONE;
        if (++d->idle_waits >= STALL_WAITS) return ALSA_XRUN;
        return 1;
    }
    alsa_status st;
    int rc = io->status(clk, &st);
    if (rc != 0) return rc;
    if (st.avail < (d->cap ? n : d->play_hw.wake_frames)) return 1;
    d->idle_waits = 0;
    const uint64_t now = st.tstamp_ns ? st.tstamp_ns : bm_time_ns();

    uint64_t t_first;
    if (d->cap) {
        long r = io->read(d->cap, d->cap_buf, n);
        if (r < 0) return (int)r;
        if (r != (long)n) return ALSA_XRUN;

        const uint64_t off = frames_ns(st.avail, rate);
        t_first = now > off ? now - off : 0;
        if (d->drift) {
            const uint32_t nb = bm_pcm_sample_bytes(d->cap_hw.format);
            const size_t frame = (size_t)nb * d->cap_ch;
            for (uint32_t c = 0; c < d->in_ch; c++)
                bm_pcm_to_float(d->cap_hw.format, d->cap_buf + (size_t)c * nb, frame, d->fbuf + c,
                                d->in_ch, n);

            /* `avail` frames had been captured at `now`; the last frame of this
             * block is avail - n frames older than that */
            const uint64_t t_last = now - frames_ns(st.avail - n, rate);
            bm_drift_push(d->drift, d->fbuf, n, t_last);
        }
    } else {
        const uint64_t late = st.avail > d->play_hw.wake_frames
                              ? st.avail - d->play_hw.wake_frames : 0;
        const uint64_t off = frames_ns(n + late, rate);
        t_first = now > off ? now - off : 0;
    }

    if (d->play) {
        if (d->play_drift) {
            bm_drift_pull(d->play_drift, d->play_out_ptrs, n, t_first);
            const uint32_t nb = bm_pcm_sample_bytes(d->play_hw.format);
            const size_t frame = (size_t)nb * d->play_ch;
            for (uint32_t c = 0; c < d->out_ch; c++)
                bm_pcm_from_float(d->play_hw.format, d->play_out_ptrs[c], 1,
                                  d->play_buf + (size_t)c * nb, frame, n);
        }
        long r = io->write(d->play, d->play_buf, n);
        if (r < 0) return (int)r;
    }
    dev_proven(d);
    return 0;
}

static void extra_thread(void *arg)
{
    alsa_dev *d = arg;
    alsa_backend *b = d->owner;

    while (atomic_load_explicit(&b->run, memory_order_acquire)) {
        int state = atomic_load_explicit(&d->state, memory_order_acquire);

        if (state == DEV_READY) {
            if (extra_restart(d) == 0) {
                if (d->drift) bm_drift_push_reset(d->drift);
                if (d->play_drift) bm_drift_pull_reset(d->play_drift);
                d->probation = true;         /* present when a block came */
                atomic_store_explicit(&d->state, DEV_RUN, memory_order_release);
                continue;
            }
            atomic_store_explicit(&d->state, DEV_FAILED, memory_order_release);
            state = DEV_FAILED;
        }

        if (state == DEV_RUN) {
            int rc = extra_block(d);
            if (rc == ALSA_XRUN) {
                /* its own xrun: the master does not hear of it, the drift
                 * corrector does (silence, one resync) */
                atomic_fetch_add_explicit(&d->restarts, 1, memory_order_relaxed);
                if (d->drift) bm_drift_push_reset(d->drift);
                if (d->play_drift) bm_drift_pull_reset(d->play_drift);
                if (d->probation || ++d->fails > FAIL_RESTARTS || extra_restart(d) != 0)
                    rc = ALSA_GONE;
            }
            if (rc == ALSA_GONE) {
                if (d->drift) bm_drift_push_reset(d->drift);
                if (d->play_drift) bm_drift_pull_reset(d->play_drift);
                d->probation = false;
                atomic_store_explicit(&d->present, false, memory_order_relaxed);
                atomic_store_explicit(&d->state, DEV_FAILED, memory_order_release);
            }
            continue;
        }

        bm_sleep_ns(20u * 1000u * 1000u);   /* gone: wait for the supervisor */
    }
}

/* ------------------------------------------------------------------------
 * The supervisor
 * --------------------------------------------------------------------- */

static void supervise(alsa_backend *b)
{
    for (uint32_t k = 0; k < b->n_dev; k++) {
        alsa_dev *d = &b->dev[k];
        if (atomic_load_explicit(&d->state, memory_order_acquire) != DEV_FAILED) {
            /* back when a block of it went through, not when it opened */
            if (d->reported_lost && atomic_load_explicit(&d->present, memory_order_relaxed)) {
                bm_log(BM_LOG_INFO, "alsa: %s is back", d->id);
                d->reported_lost = false;
                d->retry_step = 0;
            }
            continue;
        }

        if (d->cap || d->play) dev_close_streams(d);
        if (!d->reported_lost) {
            const char *role = k == 0 ? "clock master"
                             : d->want_cap && d->want_play ? "extra card"
                             : d->want_cap ? "input card" : "output card";
            bm_log(BM_LOG_WARN, "alsa: %s (%s) stopped responding; waiting for it to come back",
                   d->id, role);
            d->reported_lost = true;
        }
        if (d->retry_wait > 0) {
            d->retry_wait--;
            continue;
        }
        if (dev_open_streams(d, d->in_ch, d->out_ch) == BM_OK) {
            /* If it fails again, the next try is later: a card that opens
             * but does not work is not hammered. */
            d->retry_step = d->retry_step ? 2 * d->retry_step : 1;
            if (d->retry_step > RETRY_MAX_TICKS) d->retry_step = RETRY_MAX_TICKS;
            d->retry_wait = d->retry_step - 1;
            atomic_store_explicit(&d->state, DEV_READY, memory_order_release);
        }
    }
}

/* The upper edge of the smallest bucket with at least the share `q` of the
 * histogram's entries at or below it. */
static uint64_t timing_quantile(const atomic_uint_fast32_t *h, double q)
{
    uint64_t total = 0, seen = 0;
    for (uint32_t i = 0; i < TIMING_BUCKETS; i++)
        total += atomic_load_explicit(&h[i], memory_order_relaxed);
    if (!total) return 0;
    const uint64_t want = (uint64_t)((double)total * q + 0.999999);
    for (uint32_t i = 0; i < TIMING_BUCKETS; i++) {
        seen += atomic_load_explicit(&h[i], memory_order_relaxed);
        if (seen >= want) return timing_bucket_top(i);
    }
    return timing_bucket_top(TIMING_BUCKETS - 1);
}

/* What the timing says so far (alsa_io.h).  Any thread. */
void bm_audio_alsa_get_timing(bm_audio_backend *base, alsa_timing *out)
{
    alsa_backend *b = (alsa_backend *)base;
    const timing *t = &b->timing;
    memset(out, 0, sizeof *out);
    uint64_t total = 0;
    for (uint32_t i = 0; i < TIMING_BUCKETS; i++)
        total += atomic_load_explicit(&t->work[i], memory_order_relaxed);
    out->blocks = total;
    out->work_max_ns = atomic_load_explicit(&t->work_max_ns, memory_order_relaxed);
    out->work_mean_ns = total ? atomic_load_explicit(&t->work_sum_ns, memory_order_relaxed) / total : 0;
    out->gap_max_ns = atomic_load_explicit(&t->gap_max_ns, memory_order_relaxed);
    out->xrun_gap_max_ns = atomic_load_explicit(&t->xrun_gap_max_ns, memory_order_relaxed);
    out->backlog_max_frames = atomic_load_explicit(&t->backlog_max, memory_order_relaxed);
    out->short_writes = atomic_load_explicit(&t->short_writes, memory_order_relaxed);
    out->work_p50_ns = timing_quantile(t->work, 0.5);
    out->work_p99_ns = timing_quantile(t->work, 0.99);
    out->work_p9999_ns = timing_quantile(t->work, 0.9999);
    out->gap_p9999_ns = timing_quantile(t->gap, 0.9999);
    if (out->work_p50_ns > out->work_max_ns) out->work_p50_ns = out->work_max_ns;
    if (out->work_p99_ns > out->work_max_ns) out->work_p99_ns = out->work_max_ns;
    if (out->work_p9999_ns > out->work_max_ns) out->work_p9999_ns = out->work_max_ns;
    if (out->gap_p9999_ns > out->gap_max_ns) out->gap_p9999_ns = out->gap_max_ns;
}

static void timing_log(alsa_backend *b, bm_log_level level)
{
    alsa_timing t;
    bm_audio_alsa_get_timing(&b->base, &t);
    if (t.blocks == 0) return;
    const double block_us = 1e6 * (double)b->info.block_frames / (double)b->info.sample_rate;
    bm_log(level,
           "alsa: %llu blocks of %.0f us: block time mean %.1f us, median %.1f, 99 %% %.1f, "
           "99.99 %% %.1f, worst %.1f us; from block to block 99.99 %% %.2f ms, longest %.2f ms; "
           "most frames waiting at a wake-up %llu beyond the block; %llu short writes; "
           "xruns %llu (found up to %.2f ms after the block before)",
           (unsigned long long)t.blocks, block_us, (double)t.work_mean_ns / 1e3,
           (double)t.work_p50_ns / 1e3, (double)t.work_p99_ns / 1e3,
           (double)t.work_p9999_ns / 1e3, (double)t.work_max_ns / 1e3,
           (double)t.gap_p9999_ns / 1e6, (double)t.gap_max_ns / 1e6,
           (unsigned long long)t.backlog_max_frames, (unsigned long long)t.short_writes,
           (unsigned long long)atomic_load_explicit(&b->xruns, memory_order_relaxed),
           (double)t.xrun_gap_max_ns / 1e6);
}

static void supervisor_thread(void *arg)
{
    alsa_backend *b = arg;
    uint32_t ticks = 0;
    bm_mutex_lock(b->sup_mutex);
    while (!b->sup_stop) {
        bm_cond_wait_ms(b->sup_cond, b->sup_mutex, SUPERVISE_MS);
        if (b->sup_stop) break;
        bm_mutex_unlock(b->sup_mutex);
        supervise(b);
        if (++ticks % (TIMING_LOG_S * 1000u / SUPERVISE_MS) == 0) timing_log(b, BM_LOG_DEBUG);
        bm_mutex_lock(b->sup_mutex);
    }
    bm_mutex_unlock(b->sup_mutex);
}

/* ------------------------------------------------------------------------
 * Enumeration
 * --------------------------------------------------------------------- */

/* Opens one direction of a device just to ask what it can do. */
static int probe_stream(const alsa_io *io, const char *id, int stream, alsa_caps *caps)
{
    alsa_pcm *p = NULL;
    int rc = io->open(io->ctx, id, stream, &p);
    if (rc != BM_OK) return rc;
    rc = io->caps(p, caps);
    io->close(p);
    return rc;
}

/* The rates both directions can do (o may be NULL: one direction only). */
static void common_rates(bm_audio_device_info *di, const alsa_caps *a, const alsa_caps *o)
{
    di->n_rates = 0;
    for (uint32_t i = 0; i < a->n_rates && di->n_rates < BM_MAX_RATES; i++) {
        bool both = o == NULL;
        for (uint32_t j = 0; o && j < o->n_rates; j++) both |= o->rates[j] == a->rates[i];
        if (both) di->rates[di->n_rates++] = a->rates[i];
    }
}

static void probe_device(const alsa_io *io, const alsa_dev_desc *desc, bm_audio_device_info *di)
{
    memset(di, 0, sizeof *di);
    bm_strlcpy(di->id, desc->id, sizeof di->id);
    bm_strlcpy(di->name, desc->name, sizeof di->name);

    alsa_caps cc, pc;
    memset(&cc, 0, sizeof cc);
    memset(&pc, 0, sizeof pc);
    int rc_c = !desc->has_capture ? BM_ERR_NOT_FOUND
               : desc->forbidden  ? BM_ERR_ACCESS
                                  : probe_stream(io, desc->id, ALSA_CAPTURE, &cc);
    int rc_p = !desc->has_playback ? BM_ERR_NOT_FOUND
               : desc->forbidden   ? BM_ERR_ACCESS
                                   : probe_stream(io, desc->id, ALSA_PLAYBACK, &pc);
    /* The device list has one flag for "opening it will fail"; why is in
     * the name when another program is not the reason, as the MIDI ports
     * say it. */
    if (rc_c == BM_ERR_ACCESS || rc_p == BM_ERR_ACCESS) {
        static const char remark[] = " (no permission)";
        char full[BM_NAME_LEN];
        /* a long name is cut, not the remark */
        snprintf(full, sizeof full, "%.*s%s", (int)(sizeof full - sizeof remark), di->name, remark);
        bm_strlcpy(di->name, full, sizeof di->name);
    }

    if (rc_c == BM_OK) di->in_channels = (uint16_t)(cc.ch_max > BM_MAX_INPUTS ? BM_MAX_INPUTS : cc.ch_max);
    if (rc_p == BM_OK) di->out_channels = (uint16_t)(pc.ch_max > BM_MAX_OUTPUTS ? BM_MAX_OUTPUTS : pc.ch_max);
    if ((desc->has_capture && rc_c != BM_OK) || (desc->has_playback && rc_p != BM_OK)) {
        /* Held by another program (or not ours to open): it cannot be
         * asked.  Listed as busy; a direction it has but we could not see
         * is given as stereo, the least any card has, so that it does not
         * look like a device without inputs or outputs. */
        di->flags |= BM_AUDIO_DEV_BUSY;
        if (desc->has_capture && rc_c != BM_OK) di->in_channels = 2;
        if (desc->has_playback && rc_p != BM_OK) di->out_channels = 2;
    }

    if (rc_c == BM_OK || rc_p == BM_OK)
        common_rates(di, rc_c == BM_OK ? &cc : &pc, (rc_c == BM_OK && rc_p == BM_OK) ? &pc : NULL);
}

static alsa_dev *find_open_dev(alsa_backend *b, const char *id)
{
    if (!b->opened) return NULL;
    for (uint32_t k = 0; k < b->n_dev; k++)
        if (strcmp(b->dev[k].id, id) == 0) return &b->dev[k];
    return NULL;
}

/* The backend's suggestion for the clock master: the first device that is
 * free and has inputs and outputs, else the first with inputs, else the
 * first. */
static int pick_default(const bm_audio_device_info *di, int n)
{
    for (int pass = 0; pass < 3; pass++)
        for (int i = 0; i < n; i++) {
            const bool is_free = !(di[i].flags & BM_AUDIO_DEV_BUSY);
            if (pass == 0 && is_free && di[i].in_channels && di[i].out_channels) return i;
            if (pass == 1 && is_free && di[i].in_channels) return i;
            if (pass == 2) return i;
        }
    return -1;
}

static int alsa_enumerate(bm_audio_backend *base, bm_audio_device_info *out, int max)
{
    alsa_backend *b = (alsa_backend *)base;
    alsa_dev_desc *list = calloc(MAX_LISTED, sizeof *list);
    bm_audio_device_info *all = calloc(MAX_LISTED, sizeof *all);
    if (!list || !all) {
        free(list);
        free(all);
        return BM_ERR_NOMEM;
    }
    int n = b->io->list(b->io->ctx, list, MAX_LISTED);
    if (n > MAX_LISTED) n = MAX_LISTED;
    for (int i = 0; i < n; i++) {
        alsa_dev *own = find_open_dev(b, list[i].id);
        if (own) all[i] = own->cache;           /* ours: not "busy" */
        else probe_device(b->io, &list[i], &all[i]);
        all[i].flags &= ~(uint32_t)BM_AUDIO_DEV_DEFAULT;
    }
    if (n > 0) {
        int def = pick_default(all, n);
        if (def >= 0) all[def].flags |= BM_AUDIO_DEV_DEFAULT;
        for (int i = 0; i < n && i < max; i++) out[i] = all[i];
    }
    free(list);
    free(all);
    return n;
}

/* ------------------------------------------------------------------------
 * open / start / stop / close
 * --------------------------------------------------------------------- */

static void free_stream(alsa_backend *b)
{
    for (uint32_t k = 0; k < BM_MAX_DEVICES; k++) {
        alsa_dev *d = &b->dev[k];
        if (d->owner) dev_close_streams(d);
        bm_drift_destroy(d->drift);
        bm_drift_destroy(d->play_drift);
        free(d->cap_buf);
        free(d->play_buf);
        free(d->fbuf);
        free(d->play_in_fbuf);
        free(d->play_out_buf);
        memset(d, 0, sizeof *d);
        atomic_init(&d->state, DEV_FAILED);
        atomic_init(&d->present, false);
        atomic_init(&d->restarts, 0);
    }
    free(b->in_buf);
    free(b->out_buf);
    b->in_buf = NULL;
    b->out_buf = NULL;
    b->n_dev = 0;
    b->opened = false;
    memset(&b->info, 0, sizeof b->info);
}

/* Whether a thread of this process gets realtime priority when it asks:
 * tried with a thread that does nothing. */
static void no_work(void *arg)
{
    (void)arg;
}

static bool realtime_available(void)
{
    bm_thread *t = bm_thread_create("bm-rtprobe", BM_PRIO_REALTIME, no_work, NULL);
    if (!t) return false;
    const bool rt = bm_thread_priority(t) == BM_PRIO_REALTIME;
    bm_thread_join(t);
    return rt;
}

/* Writes to every page of a buffer the realtime threads will use, so that
 * none of them is first mapped while audio runs. */
static void touch_pages(void *mem, size_t bytes)
{
    volatile unsigned char *p = mem;
    for (size_t i = 0; i < bytes; i += 1024) p[i] = 0;
    if (bytes) p[bytes - 1] = 0;
}

static bm_drift *make_cap_drift(const alsa_backend *b, const alsa_dev *d)
{
    bm_drift_config dc;
    memset(&dc, 0, sizeof dc);
    dc.channels = d->in_ch;
    dc.sample_rate = b->info.sample_rate;
    dc.block_frames = b->info.block_frames;
    /* the capture thread pushes blocks, but they arrive a period of the
     * card at a time when that is longer */
    dc.capture_period = b->info.block_frames;
    if (d->cap_hw.period > dc.capture_period) dc.capture_period = d->cap_hw.period;
    /* The corrector keeps half a period (2 ms at least) for a capture
     * thread that comes late.  Without realtime priority that is not
     * enough: with a compiler running beside it the card's buffer ran dry
     * every few seconds on the development machine.  The same slack as the
     * playback prefill has then; it is latency of this card's inputs. */
    if (b->late_frames > dc.capture_period / 2u)
        dc.target_fill = b->info.block_frames + dc.capture_period + b->late_frames;
    return bm_drift_create(&dc);
}

static bm_drift *make_play_drift(const alsa_backend *b, const alsa_dev *d)
{
    const alsa_dev *m = &b->dev[0];
    bm_drift_config dc;
    memset(&dc, 0, sizeof dc);
    dc.channels = d->out_ch;
    dc.sample_rate = b->info.sample_rate;
    dc.block_frames = b->info.block_frames;
    dc.capture_period = b->info.block_frames;
    if (m->cap && m->cap_hw.period > dc.capture_period) dc.capture_period = m->cap_hw.period;
    if (m->play && m->play_hw.period > dc.capture_period) dc.capture_period = m->play_hw.period;
    if (d->cap && d->cap_hw.period > dc.capture_period) dc.capture_period = d->cap_hw.period;
    if (d->play && d->play_hw.period > dc.capture_period) dc.capture_period = d->play_hw.period;
    if (b->late_frames > dc.capture_period / 2u)
        dc.target_fill = b->info.block_frames + dc.capture_period + b->late_frames;
    return bm_drift_create(&dc);
}

/* Why the stream could not be opened, for the log: the error code that
 * goes to the page says what, this says which card, which side and what
 * the user can do. */
static void log_open_failure(const alsa_backend *b, const alsa_dev *d, int rc)
{
    const char *side = d->failed ? d->failed : "stream";
    const alsa_caps *caps = d->failed && d->failed[0] == 'p' ? &d->caps_p : &d->caps_c;
    char rates[96] = "";
    switch (rc) {
    case BM_ERR_BUSY:
        bm_log(BM_LOG_ERROR,
               "alsa: %s (%s): its %s is in use by another program. If that is the desktop's "
               "sound server (PipeWire, PulseAudio), stop what plays or records there, or switch "
               "the card's profile to \"Off\" in its mixer (pavucontrol; with PipeWire also: "
               "wpctl status, then wpctl set-profile <card number> 0)",
               d->id, d->name, side);
        break;
    case BM_ERR_ACCESS:
        bm_log(BM_LOG_ERROR,
               "alsa: %s (%s): no permission to open its %s device: the user has to be in the "
               "group \"audio\" or logged in at the machine itself",
               d->id, d->name, side);
        break;
    case BM_ERR_UNSUPPORTED:
        for (uint32_t i = 0; i < caps->n_rates; i++) {
            char one[16];
            snprintf(one, sizeof one, "%s%u", i ? ", " : "", (unsigned)caps->rates[i]);
            if (strlen(rates) + strlen(one) < sizeof rates) memcpy(rates + strlen(rates), one, strlen(one) + 1);
        }
        bm_log(BM_LOG_ERROR,
               "alsa: %s (%s): its %s side cannot run at %u Hz in blocks of %u with the channels "
               "asked for (it has %u to %u channels; rates: %s)",
               d->id, d->name, side, (unsigned)b->info.sample_rate, (unsigned)b->info.block_frames,
               (unsigned)caps->ch_min, (unsigned)caps->ch_max, rates[0] ? rates : "none we can use");
        break;
    case BM_ERR_NOT_FOUND:
        bm_log(BM_LOG_ERROR, "alsa: %s is not there (unplugged?)", d->id);
        break;
    default:
        bm_log(BM_LOG_ERROR, "alsa: %s (%s): opening its %s failed: %s", d->id, d->name, side,
               bm_strerror(rc));
        break;
    }
}

static const char *fmt_or_none(const alsa_dev *d, bool cap)
{
    if (cap) return d->cap ? bm_pcm_format_name(d->cap_hw.format) : "-";
    return d->play ? bm_pcm_format_name(d->play_hw.format) : "-";
}

static int alsa_open(bm_audio_backend *base, const bm_audio_config *cfg,
                     bm_audio_stream_info *info)
{
    alsa_backend *b = (alsa_backend *)base;
    if (!cfg || !cfg->process) return BM_ERR_INVALID;
    if (b->opened) return BM_ERR_STATE;
    if (cfg->n_extra > BM_MAX_DEVICES - 1) return BM_ERR_INVALID;

    const uint32_t rate = cfg->sample_rate ? cfg->sample_rate : BM_DEFAULT_SAMPLE_RATE;
    const uint32_t block = cfg->block_frames ? cfg->block_frames : BM_DEFAULT_BLOCK_FRAMES;
    if (block > BM_MAX_BLOCK || block < 16) return BM_ERR_INVALID;

    /* what is there */
    alsa_dev_desc *list = calloc(MAX_LISTED, sizeof *list);
    if (!list) return BM_ERR_NOMEM;
    int n_list = b->io->list(b->io->ctx, list, MAX_LISTED);
    if (n_list > MAX_LISTED) n_list = MAX_LISTED;
    if (n_list <= 0) {
        free(list);
        return n_list < 0 ? n_list : BM_ERR_NOT_FOUND;
    }

    char master_id[BM_ID_LEN];
    bm_strlcpy(master_id, cfg->master.id, sizeof master_id);
    if (master_id[0] == '\0') {
        /* the default: what enumerate marks */
        bm_audio_device_info *all = calloc(MAX_LISTED, sizeof *all);
        if (!all) {
            free(list);
            return BM_ERR_NOMEM;
        }
        for (int i = 0; i < n_list; i++) probe_device(b->io, &list[i], &all[i]);
        int def = pick_default(all, n_list);
        bm_strlcpy(master_id, all[def].id, sizeof master_id);
        free(all);
    }

    b->cfg = *cfg;
    b->info.sample_rate = rate;
    b->info.block_frames = block;
    const bool rt = realtime_available();
    const uint32_t slack =
        (uint32_t)((uint64_t)rate * (rt ? PREFILL_SLACK_US : PREFILL_SLACK_NORT_US) / 1000000u);
    b->late_frames = rt ? 0 : slack;
    uint32_t base_prefill = (block + slack + block - 1) / block;
    if (base_prefill < PREFILL_MIN_BLOCKS) base_prefill = PREFILL_MIN_BLOCKS;

    int rc = BM_OK;
    uint32_t n_in = 0, n_out = 0;
    for (uint32_t k = 0; k <= cfg->n_extra && rc == BM_OK; k++) {
        const bm_audio_device_sel *sel = k == 0 ? &cfg->master : &cfg->extra[k - 1];
        const char *id = k == 0 ? master_id : sel->id;
        alsa_dev *d = &b->dev[k];

        const alsa_dev_desc *desc = NULL;
        for (int i = 0; i < n_list; i++)
            if (strcmp(list[i].id, id) == 0) desc = &list[i];
        if (!desc) {
            rc = id[0] ? BM_ERR_NOT_FOUND : BM_ERR_INVALID;
            if (id[0]) bm_log(BM_LOG_ERROR, "alsa: %s is not there (unplugged?)", id);
            break;
        }
        for (uint32_t j = 0; j < k; j++)
            if (strcmp(b->dev[j].id, id) == 0) rc = BM_ERR_INVALID;   /* twice the same card */
        if (rc != BM_OK) break;

        d->owner = b;
        d->index = k;
        bm_strlcpy(d->id, desc->id, sizeof d->id);
        bm_strlcpy(d->name, desc->name, sizeof d->name);
        if ((sel->in_channels && !desc->has_capture) ||
            (sel->out_channels && !desc->has_playback)) {
            rc = BM_ERR_UNSUPPORTED;
            break;
        }
        d->want_cap = desc->has_capture;
        d->want_play = desc->has_playback && (sel->out_channels > 0 || n_out < BM_MAX_OUTPUTS);
        if (!d->want_cap && !d->want_play) {
            rc = BM_ERR_UNSUPPORTED;
            break;
        }
        d->prefill_blocks = base_prefill;
        b->n_dev = k + 1;

        rc = dev_open_streams(d, sel->in_channels, sel->out_channels);
        if (rc != BM_OK) {
            log_open_failure(b, d, rc);
            break;
        }
        /* A card whose period is longer than the block hands over
         * several blocks at once: the prefill has to last that long. */
        uint32_t longest = block;
        if (d->cap && d->cap_hw.period > longest) longest = d->cap_hw.period;
        if (d->play && d->play_hw.period > longest) longest = d->play_hw.period;
        const uint32_t need = (longest + slack + block - 1) / block;
        if (need > d->prefill_blocks) d->prefill_blocks = need;
        if (d->play && d->play_hw.buffer < (d->prefill_blocks + 1) * block) {
            rc = BM_ERR_UNSUPPORTED;
            break;
        }

        d->in_ch = d->cap ? (sel->in_channels ? sel->in_channels : d->cap_ch) : 0;
        if (d->in_ch > d->cap_ch) d->in_ch = d->cap_ch;
        if (n_in + d->in_ch > BM_MAX_INPUTS) {
            rc = BM_ERR_UNSUPPORTED;
            break;
        }
        d->first_in = n_in;
        n_in += d->in_ch;

        d->out_ch = d->play ? (sel->out_channels ? sel->out_channels : d->play_ch) : 0;
        if (d->out_ch > d->play_ch) d->out_ch = d->play_ch;
        if (sel->out_channels && n_out + d->out_ch > BM_MAX_OUTPUTS) {
            rc = BM_ERR_UNSUPPORTED;
            break;
        }
        /* a card with more runs with all of them; the rest stay silent */
        if (d->out_ch > BM_MAX_OUTPUTS - n_out) d->out_ch = BM_MAX_OUTPUTS - n_out;
        if (!d->in_ch && !d->out_ch) {
            rc = BM_ERR_UNSUPPORTED;
            break;
        }
        d->first_out = n_out;
        n_out += d->out_ch;

        /* what enumerate says about this device while we hold it */
        memset(&d->cache, 0, sizeof d->cache);
        bm_strlcpy(d->cache.id, d->id, sizeof d->cache.id);
        bm_strlcpy(d->cache.name, d->name, sizeof d->cache.name);
        d->cache.in_channels = (uint16_t)d->cap_ch;
        d->cache.out_channels = (uint16_t)(d->play ? d->play_ch : (desc->has_playback ? 2 : 0));
        if (d->cap) common_rates(&d->cache, &d->caps_c, d->play ? &d->caps_p : NULL);
        else common_rates(&d->cache, &d->caps_p, NULL);

        d->cap_buf = d->cap ? calloc((size_t)block * d->cap_ch, MAX_SAMPLE_BYTES) : NULL;
        d->play_buf = d->play ? calloc((size_t)block * d->play_ch, MAX_SAMPLE_BYTES) : NULL;
        if ((d->cap && !d->cap_buf) || (d->play && !d->play_buf)) rc = BM_ERR_NOMEM;
        if (rc == BM_OK && d->cap) touch_pages(d->cap_buf, (size_t)block * d->cap_ch * MAX_SAMPLE_BYTES);
        if (rc == BM_OK && d->play) touch_pages(d->play_buf, (size_t)block * d->play_ch * MAX_SAMPLE_BYTES);
        if (rc == BM_OK && k > 0 && d->in_ch > 0) {
            d->fbuf = calloc((size_t)block * d->in_ch, sizeof(bm_sample_t));
            d->drift = make_cap_drift(b, d);
            if (!d->fbuf || !d->drift) rc = BM_ERR_NOMEM;
            else touch_pages(d->fbuf, (size_t)block * d->in_ch * sizeof(bm_sample_t));
        }
        if (rc == BM_OK && k > 0 && d->out_ch > 0) {
            d->play_in_fbuf = calloc((size_t)block * d->out_ch, sizeof(bm_sample_t));
            d->play_out_buf = calloc((size_t)block * d->out_ch, sizeof(bm_sample_t));
            d->play_drift = make_play_drift(b, d);
            if (!d->play_in_fbuf || !d->play_out_buf || !d->play_drift) {
                rc = BM_ERR_NOMEM;
            } else {
                touch_pages(d->play_in_fbuf, (size_t)block * d->out_ch * sizeof(bm_sample_t));
                touch_pages(d->play_out_buf, (size_t)block * d->out_ch * sizeof(bm_sample_t));
                for (uint32_t c = 0; c < d->out_ch; c++)
                    d->play_out_ptrs[c] = d->play_out_buf + (size_t)c * block;
            }
        }
    }
    free(list);

    if (rc == BM_OK && !b->dev[0].cap && !b->dev[0].play) rc = BM_ERR_UNSUPPORTED;
    if (rc != BM_OK) {
        free_stream(b);
        return rc;
    }

    /* the stream as the engine sees it */
    bm_audio_stream_info *si = &b->info;
    si->n_in = n_in;
    si->n_out = n_out;
    si->n_devices = b->n_dev;
    for (uint32_t k = 0; k < b->n_dev; k++) {
        const alsa_dev *d = &b->dev[k];
        bm_strlcpy(si->device_ids[k], d->id, sizeof si->device_ids[k]);
        for (uint32_t c = 0; c < d->in_ch; c++) {
            si->in_map[d->first_in + c].device = (uint8_t)k;
            si->in_map[d->first_in + c].channel = (uint16_t)c;
        }
        for (uint32_t c = 0; c < d->out_ch; c++) {
            si->out_map[d->first_out + c].device = (uint8_t)k;
            si->out_map[d->first_out + c].channel = (uint16_t)c;
        }
        if (k == 0) {
            si->in_latency_frames[0] = d->cap ? block : 0;
            si->out_latency_frames[0] = d->play ? d->prefill_blocks * block : 0;
        } else {
            if (d->drift) {
                bm_drift_stats ds;
                bm_drift_get_stats(d->drift, &ds);
                si->in_latency_frames[k] = ds.latency_frames;
            }
            if (d->play_drift) {
                bm_drift_stats ds;
                bm_drift_get_stats(d->play_drift, &ds);
                si->out_latency_frames[k] = d->prefill_blocks * block + ds.latency_frames;
            }
        }
        bm_log(BM_LOG_INFO, "alsa: %s %s: %u in (%s, of %u), %u out (%s, of %u), %u Hz, "
               "period %u, buffer %u%s",
               k == 0 ? "master" : "extra ", d->id, (unsigned)d->in_ch, fmt_or_none(d, true),
               (unsigned)d->cap_ch, (unsigned)d->out_ch, fmt_or_none(d, false),
               (unsigned)d->play_ch, (unsigned)rate,
               (unsigned)(d->cap ? d->cap_hw.period : d->play_hw.period),
               (unsigned)(d->cap ? d->cap_hw.buffer : d->play_hw.buffer),
               d->cap && d->play ? (d->linked ? ", linked" : ", not linked") : "");
    }

    b->in_buf = calloc((size_t)(n_in ? n_in : 1) * block, sizeof(bm_sample_t));
    b->out_buf = calloc((size_t)(si->n_out ? si->n_out : 1) * block, sizeof(bm_sample_t));
    if (!b->in_buf || !b->out_buf) {
        free_stream(b);
        return BM_ERR_NOMEM;
    }
    touch_pages(b->in_buf, (size_t)(n_in ? n_in : 1) * block * sizeof(bm_sample_t));
    touch_pages(b->out_buf, (size_t)(si->n_out ? si->n_out : 1) * block * sizeof(bm_sample_t));
    for (uint32_t c = 0; c < n_in; c++) {
        b->in_w[c] = b->in_buf + (size_t)c * block;
        b->in_ptrs[c] = b->in_w[c];
    }
    for (uint32_t c = 0; c < si->n_out; c++) b->out_ptrs[c] = b->out_buf + (size_t)c * block;

    b->opened = true;
    if (info) *info = *si;
    return BM_OK;
}

static int rt_to_err(int rc)
{
    return rc == 0 ? BM_OK : rc == ALSA_GONE ? BM_ERR_NOT_FOUND : BM_ERR_IO;
}

static int alsa_stop(bm_audio_backend *base);

static int alsa_start(bm_audio_backend *base)
{
    alsa_backend *b = (alsa_backend *)base;
    if (!b->opened || b->started) return BM_ERR_STATE;
    alsa_dev *m = &b->dev[0];

    /* a device lost during the previous run: try once more now */
    for (uint32_t k = 0; k < b->n_dev; k++) {
        alsa_dev *d = &b->dev[k];
        d->reported_lost = false;
        d->retry_step = d->retry_wait = 0;
        d->idle_waits = d->stalls = d->fails = 0;
        d->probation = false;
        if (!d->cap && !d->play) {
            int rc = dev_open_streams(d, d->in_ch, d->out_ch);
            if (rc != BM_OK && k == 0) return rc;
        }
    }

    b->blocks = 0;
    b->last_time_ns = 0;
    b->xrun_pending = false;
    timing_reset(&b->timing);
    atomic_store(&b->frames, 0);
    atomic_store(&b->xruns, 0);
    atomic_store(&b->realtime, false);
    memset(b->in_buf, 0, (size_t)(b->info.n_in ? b->info.n_in : 1) * b->info.block_frames *
                             sizeof(bm_sample_t));

    /* fresh drift correctors: nothing of an earlier run in them */
    for (uint32_t k = 1; k < b->n_dev; k++) {
        alsa_dev *d = &b->dev[k];
        if (d->in_ch > 0) {
            bm_drift *fresh = make_cap_drift(b, d);
            if (!fresh) return BM_ERR_NOMEM;
            bm_drift_destroy(d->drift);
            d->drift = fresh;
        }
        if (d->out_ch > 0) {
            bm_drift *fresh = make_play_drift(b, d);
            if (!fresh) return BM_ERR_NOMEM;
            bm_drift_destroy(d->play_drift);
            d->play_drift = fresh;
        }
        atomic_store(&d->restarts, 0);
        const bool have = d->cap != NULL || d->play != NULL;
        atomic_store(&d->present, have);
        atomic_store(&d->state, have ? DEV_READY : DEV_FAILED);
    }

    /* the master starts here, so that a failure is an answer to start() */
    int rc = rt_to_err(master_restart(b));
    if (rc != BM_OK) return rc;
    atomic_store(&m->present, true);
    atomic_store(&m->state, DEV_RUN);

    atomic_store(&b->run, true);
    b->sup_stop = false;
    b->started = true;
    b->sup_thread = bm_thread_create("bm-alsa", BM_PRIO_NORMAL, supervisor_thread, b);
    bool ok = b->sup_thread != NULL;
    for (uint32_t k = 1; k < b->n_dev && ok; k++) {
        char name[24];
        snprintf(name, sizeof name, "bm-dev%u", (unsigned)k);
        b->dev[k].thread = bm_thread_create(name, BM_PRIO_REALTIME, extra_thread, &b->dev[k]);
        ok = b->dev[k].thread != NULL;
    }
    if (ok) {
        b->audio_thread = bm_thread_create("bm-audio", BM_PRIO_REALTIME, audio_thread, b);
        ok = b->audio_thread != NULL;
    }
    if (!ok) {
        alsa_stop(base);
        return BM_ERR;
    }
    atomic_store(&b->realtime, bm_thread_priority(b->audio_thread) == BM_PRIO_REALTIME);
    return BM_OK;
}

static int alsa_stop(bm_audio_backend *base)
{
    alsa_backend *b = (alsa_backend *)base;
    if (!b->started) return BM_OK;

    atomic_store_explicit(&b->run, false, memory_order_release);
    bm_thread_join(b->audio_thread);
    b->audio_thread = NULL;
    for (uint32_t k = 1; k < b->n_dev; k++) {
        bm_thread_join(b->dev[k].thread);
        b->dev[k].thread = NULL;
    }
    bm_mutex_lock(b->sup_mutex);
    b->sup_stop = true;
    bm_cond_signal(b->sup_cond);
    bm_mutex_unlock(b->sup_mutex);
    bm_thread_join(b->sup_thread);
    b->sup_thread = NULL;
    timing_log(b, BM_LOG_INFO);

    /* every thread is gone: the streams are ours again */
    for (uint32_t k = 0; k < b->n_dev; k++) {
        alsa_dev *d = &b->dev[k];
        if (atomic_load(&d->state) == DEV_FAILED) {
            dev_close_streams(d);       /* what the supervisor had not got to */
        } else {
            if (d->play) (void)b->io->drop(d->play);
            if (d->cap) (void)b->io->drop(d->cap);
        }
    }
    b->started = false;
    return BM_OK;
}

static void alsa_close(bm_audio_backend *base)
{
    alsa_backend *b = (alsa_backend *)base;
    alsa_stop(base);
    if (b->opened) free_stream(b);
}

static void alsa_get_stats(bm_audio_backend *base, bm_audio_stats *out)
{
    alsa_backend *b = (alsa_backend *)base;
    memset(out, 0, sizeof *out);
    out->frames = atomic_load_explicit(&b->frames, memory_order_acquire);
    out->xruns = atomic_load_explicit(&b->xruns, memory_order_relaxed);
    out->realtime = atomic_load_explicit(&b->realtime, memory_order_relaxed);
    if (!b->opened) return;
    out->n_devices = b->n_dev;
    for (uint32_t k = 0; k < b->n_dev; k++) {
        alsa_dev *d = &b->dev[k];
        out->dev[k].present = b->started
                                  ? atomic_load_explicit(&d->present, memory_order_relaxed)
                                  : (d->cap || d->play);
        if (k > 0) {
            if (d->drift) {
                bm_drift_stats ds;
                bm_drift_get_stats(d->drift, &ds);
                out->dev[k].drift_ppm = ds.drift_ppm;
                out->dev[k].resyncs = ds.resyncs;
                out->dev[k].buffer_frames = ds.fill_frames;
            }
            if (d->play_drift) {
                bm_drift_stats pds;
                bm_drift_get_stats(d->play_drift, &pds);
                if (!d->drift) {
                    /* play_drift tracks master/extra; negate for extra vs master */
                    out->dev[k].drift_ppm = -pds.drift_ppm;
                    out->dev[k].buffer_frames = pds.fill_frames;
                }
                out->dev[k].resyncs += pds.resyncs;
            }
        }
    }
}

static void alsa_destroy(bm_audio_backend *base)
{
    alsa_backend *b = (alsa_backend *)base;
    alsa_close(base);
    bm_cond_destroy(b->sup_cond);
    bm_mutex_destroy(b->sup_mutex);
    free(b);
}

static const bm_audio_backend_vtbl k_alsa_vtbl = {
    "alsa",
    alsa_enumerate,
    alsa_open,
    alsa_start,
    alsa_stop,
    alsa_close,
    alsa_get_stats,
    alsa_destroy,
};

bm_audio_backend *bm_audio_alsa_create_io(const alsa_io *io)
{
    if (!io) return NULL;
    alsa_backend *b = calloc(1, sizeof *b);
    if (!b) return NULL;
    b->base.vt = &k_alsa_vtbl;
    b->io = io;
    b->sup_mutex = bm_mutex_create();
    b->sup_cond = bm_cond_create();
    if (!b->sup_mutex || !b->sup_cond) {
        bm_cond_destroy(b->sup_cond);
        bm_mutex_destroy(b->sup_mutex);
        free(b);
        return NULL;
    }
    for (uint32_t k = 0; k < BM_MAX_DEVICES; k++) {
        atomic_init(&b->dev[k].state, DEV_FAILED);
        atomic_init(&b->dev[k].present, false);
        atomic_init(&b->dev[k].restarts, 0);
    }
    atomic_init(&b->run, false);
    atomic_init(&b->realtime, false);
    atomic_init(&b->frames, 0);
    atomic_init(&b->xruns, 0);
    return &b->base;
}

bm_audio_backend *bm_audio_alsa_create(void)
{
    return bm_audio_alsa_create_io(bm_alsa_kernel_io());
}
