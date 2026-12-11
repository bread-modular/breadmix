/*
 * The ALSA backend on simulated sound cards.
 *
 * alsa_backend.c talks to its devices through a table of PCM operations
 * (src/os/linux/audio/alsa_io.h).  Here that table is implemented by cards
 * that exist only in this file: each has a clock of its own (the monotonic
 * clock, off by some parts per million), a sample format, a buffer that
 * overruns and underruns like a real one, and switches the test can throw:
 * busy, unplugged, xrun now.  The backend's real threads run against them
 * in real time, so this is where the duplex loop, xrun recovery, the
 * multi-card path and losing and regaining a card are tested on a machine
 * with one sound card (and under ThreadSanitizer).
 *
 * What a simulated card captures is a pure function of ITS frame counter:
 *   SIG_COUNTER  channel c, frame g: the 24-bit (or 16-bit) number g + 1000 c
 *                -- exact, so a lost or repeated frame on the master is a
 *                wrong number;
 *   SIG_SINE     a 1 kHz tone -- what goes through the resampler.
 * What it is given to play it checks the same way: the test's callback
 * writes the engine's frame number, and the card counts every sample that
 * does not continue the count.
 */
#include "bm_test.h"

#include "../../../src/os/linux/audio/alsa_io.h"

#include "breadmix/bm_platform.h"
#include "breadmix/bm_util.h"

#include <stdatomic.h>
#include <stdlib.h>

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define SLOW_BUILD 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define SLOW_BUILD 1
#endif
#endif
#ifndef SLOW_BUILD
#define SLOW_BUILD 0
#endif

#define TWO_PI 6.28318530717958647692

/* ------------------------------------------------------------------------
 * Simulated cards
 * --------------------------------------------------------------------- */

enum { SIG_COUNTER = 0, SIG_SINE = 1 };

typedef struct sim_card {
    const char   *id;
    const char   *name;
    uint32_t      in_ch, out_ch;       /* 0 = no such direction */
    bm_pcm_format format;
    double        ppm;                 /* its clock against the monotonic one */
    int           signal;
    uint32_t      max_buffer;          /* frames; 0 = no limit */
    bool          only_48k;

    uint64_t      t0_ns;               /* its frame 0 */
    atomic_bool   busy;                /* another program has it */
    atomic_bool   unplugged;
    atomic_int    xrun_capture;        /* > 0: the next read finds an xrun */
    atomic_int    xrun_playback;       /* > 0: the next write finds an xrun */
    atomic_int    late_us;             /* > 0: every late_every-th wait returns this late */
    int           late_every;
    atomic_int    opens;               /* streams open now */

    /* what its playback side has seen (written by its realtime thread) */
    bool          play_check_sine;     /* true = expect 1 kHz sine on ch 0 instead of counter */
    atomic_uint_fast64_t play_frames;  /* frames written */
    atomic_uint_fast64_t play_breaks;  /* samples that did not continue the count */
    atomic_uint_fast64_t play_nonzero; /* frames with a non-zero sample */
    atomic_uint_fast64_t play_sine_live;
    atomic_uint_fast64_t play_sine_breaks;
    atomic_uint_fast32_t play_sine_peak_bits;
    int32_t       play_last;           /* last counter value seen, channel 0 */
    bool          play_have;
    double        play_y1, play_y2;
    uint64_t      play_sine_run;
} sim_card;

struct alsa_pcm {
    sim_card *card;
    int       stream;
    alsa_hw   hw;
    bool      configured, prepared, running, xrun;
    uint64_t  start_frame;             /* the card's frame counter at start */
    uint64_t  appl;                    /* frames read / written since start */
    unsigned  waits;                   /* waits that found a block ready */
    alsa_pcm *partner;                 /* linked stream */
};

typedef struct sim_world {
    sim_card *cards;
    int       n;
} sim_world;

static double card_rate(const sim_card *c, uint32_t nominal)
{
    return (double)nominal * (1.0 + c->ppm * 1e-6);
}

/* The card's frame counter at a moment. */
static uint64_t card_frames_at(const sim_card *c, uint32_t rate, uint64_t t_ns)
{
    if (t_ns <= c->t0_ns) return 0;
    return (uint64_t)((double)(t_ns - c->t0_ns) * 1e-9 * card_rate(c, rate));
}

static uint64_t card_time_of(const sim_card *c, uint32_t rate, uint64_t frame)
{
    return c->t0_ns + (uint64_t)((double)frame / card_rate(c, rate) * 1e9) + 1;
}

static uint64_t pcm_hw(const alsa_pcm *p)
{
    if (!p->running) return 0;
    return card_frames_at(p->card, p->hw.rate, bm_time_ns()) - p->start_frame;
}

static void pcm_set_xrun(alsa_pcm *p)
{
    p->xrun = true;
    p->running = false;
    if (p->partner) {
        p->partner->xrun = true;
        p->partner->running = false;
    }
}

/* Looks at the buffer: more captured than it holds, or played past what
 * was written, is an xrun. */
static void pcm_check(alsa_pcm *p)
{
    if (!p->running) return;
    const uint64_t hw = pcm_hw(p);
    if (p->stream == ALSA_CAPTURE) {
        if (hw - p->appl > p->hw.buffer) pcm_set_xrun(p);
    } else {
        if (hw > p->appl) pcm_set_xrun(p);
    }
}

static int sim_list(void *ctx, alsa_dev_desc *out, int max)
{
    sim_world *w = ctx;
    int n = 0;
    for (int i = 0; i < w->n; i++) {
        sim_card *c = &w->cards[i];
        if (atomic_load(&c->unplugged)) continue;
        if (n < max) {
            memset(&out[n], 0, sizeof out[n]);
            snprintf(out[n].id, sizeof out[n].id, "%s", c->id);
            snprintf(out[n].name, sizeof out[n].name, "%s", c->name);
            out[n].has_capture = c->in_ch > 0;
            out[n].has_playback = c->out_ch > 0;
        }
        n++;
    }
    return n;
}

static int sim_open(void *ctx, const char *id, int stream, alsa_pcm **out)
{
    sim_world *w = ctx;
    for (int i = 0; i < w->n; i++) {
        sim_card *c = &w->cards[i];
        if (strcmp(c->id, id) != 0) continue;
        if (atomic_load(&c->unplugged)) return BM_ERR_NOT_FOUND;
        if ((stream == ALSA_CAPTURE ? c->in_ch : c->out_ch) == 0) return BM_ERR_NOT_FOUND;
        if (atomic_load(&c->busy)) return BM_ERR_BUSY;
        alsa_pcm *p = calloc(1, sizeof *p);
        if (!p) return BM_ERR_NOMEM;
        p->card = c;
        p->stream = stream;
        atomic_fetch_add(&c->opens, 1);
        *out = p;
        return BM_OK;
    }
    return BM_ERR_NOT_FOUND;
}

static void sim_close(alsa_pcm *p)
{
    if (!p) return;
    if (p->partner) p->partner->partner = NULL;
    atomic_fetch_sub(&p->card->opens, 1);
    free(p);
}

static int sim_caps(alsa_pcm *p, alsa_caps *out)
{
    const sim_card *c = p->card;
    memset(out, 0, sizeof *out);
    out->ch_min = out->ch_max = p->stream == ALSA_CAPTURE ? c->in_ch : c->out_ch;
    if (c->only_48k) {
        out->rates[0] = 48000;
        out->n_rates = 1;
    } else {
        out->rates[0] = 44100;
        out->rates[1] = 48000;
        out->rates[2] = 96000;
        out->n_rates = 3;
    }
    out->formats = 1u << c->format;
    return BM_OK;
}

static int sim_setup(alsa_pcm *p, alsa_hw *hw)
{
    const sim_card *c = p->card;
    alsa_caps caps;
    sim_caps(p, &caps);
    bool rate_ok = false;
    for (uint32_t i = 0; i < caps.n_rates; i++) rate_ok |= caps.rates[i] == hw->rate;
    if (!rate_ok || hw->channels != caps.ch_max) return BM_ERR_UNSUPPORTED;
    uint32_t buffer = 16u * hw->period;
    if (c->max_buffer && buffer > c->max_buffer) buffer = c->max_buffer;
    if (buffer < hw->buffer_min) return BM_ERR_UNSUPPORTED;
    hw->buffer = buffer;
    hw->format = c->format;
    if (hw->queue_frames && hw->queue_frames < buffer)
        hw->wake_frames = buffer - hw->queue_frames;
    p->hw = *hw;
    p->configured = true;
    return BM_OK;
}

static int sim_link(alsa_pcm *cap, alsa_pcm *play)
{
    cap->partner = play;
    play->partner = cap;
    return BM_OK;
}

static int sim_prepare_one(alsa_pcm *p)
{
    if (atomic_load(&p->card->unplugged)) return ALSA_GONE;
    if (!p->configured) return ALSA_GONE;
    p->prepared = true;
    p->running = false;
    p->xrun = false;
    p->appl = 0;
    return 0;
}

static int sim_prepare(alsa_pcm *p)
{
    int rc = sim_prepare_one(p);
    if (rc == 0 && p->partner) rc = sim_prepare_one(p->partner);
    return rc;
}

static int sim_start(alsa_pcm *p)
{
    if (atomic_load(&p->card->unplugged)) return ALSA_GONE;
    if (!p->prepared || p->running) return ALSA_XRUN;
    const uint64_t at = card_frames_at(p->card, p->hw.rate, bm_time_ns());
    p->running = true;
    p->start_frame = at;
    if (p->partner && p->partner->prepared) {
        p->partner->running = true;        /* the same sample */
        p->partner->start_frame = at;
    }
    return 0;
}

static int sim_drop(alsa_pcm *p)
{
    if (atomic_load(&p->card->unplugged)) return ALSA_GONE;
    p->running = false;
    p->prepared = false;
    p->xrun = false;
    if (p->partner) {
        p->partner->running = false;
        p->partner->prepared = false;
        p->partner->xrun = false;
    }
    return 0;
}

static int sim_wait(alsa_pcm *p, int timeout_ms)
{
    const sim_card *c = p->card;
    const uint64_t now = bm_time_ns();
    const uint64_t limit = now + (uint64_t)timeout_ms * 1000000ull;
    if (atomic_load(&c->unplugged)) return 1;            /* the transfer will say */
    if (p->xrun || (p->stream == ALSA_CAPTURE && atomic_load(&p->card->xrun_capture) > 0) ||
        (p->stream == ALSA_PLAYBACK && atomic_load(&p->card->xrun_playback) > 0))
        return 1;
    if (!p->running) {
        bm_sleep_until_ns(limit);
        return 0;
    }
    /* the card frame at which wake_frames can be transferred */
    uint64_t ready_frame;
    if (p->stream == ALSA_CAPTURE) {
        ready_frame = p->start_frame + p->appl + p->hw.wake_frames;
    } else {
        const uint64_t need = p->appl + p->hw.wake_frames;
        ready_frame = p->start_frame + (need > p->hw.buffer ? need - p->hw.buffer : 0);
    }
    const uint64_t ready = card_time_of(c, p->hw.rate, ready_frame);
    if (ready > limit) {
        bm_sleep_until_ns(limit);
        return 0;
    }
    /* a thread that the scheduler lets wait: it wakes up after the card
     * was ready */
    const int late_us = atomic_load(&c->late_us);
    if (late_us > 0 && c->late_every > 0 && ++p->waits % (unsigned)c->late_every == 0) {
        bm_sleep_until_ns(ready + (uint64_t)late_us * 1000ull);
        return 1;
    }
    bm_sleep_until_ns(ready);
    return 1;
}

static int32_t counter_value(const sim_card *c, uint64_t frame, uint32_t ch)
{
    const uint64_t v = frame + 1000ull * ch;
    if (c->format == BM_PCM_S16_LE) return (int32_t)(v & 0xFFFFu) - 0x8000;
    return (int32_t)(v & 0xFFFFFFu) - 0x800000;
}

static bm_sample_t card_sample(const sim_card *c, uint32_t rate, uint64_t frame, uint32_t ch)
{
    if (c->signal == SIG_SINE) {
        (void)rate;
        /* 1 kHz at a nominal 48 kHz: 48 frames per cycle, exactly periodic */
        const double ph = TWO_PI * (double)((frame + 12ull * ch) % 48u) / 48.0;
        return (bm_sample_t)(0.5 * sin(ph));
    }
    const int32_t v = counter_value(c, frame, ch);
    return c->format == BM_PCM_S16_LE ? bm_s16_to_float((int16_t)v) : bm_s24_to_float(v);
}

static long sim_read(alsa_pcm *p, void *buf, uint32_t frames)
{
    sim_card *c = p->card;
    if (atomic_load(&c->unplugged)) return ALSA_GONE;
    if (p->stream != ALSA_CAPTURE) return ALSA_GONE;
    int inj = atomic_load(&c->xrun_capture);
    if (inj > 0 && atomic_compare_exchange_strong(&c->xrun_capture, &inj, inj - 1))
        pcm_set_xrun(p);
    pcm_check(p);
    if (p->xrun || !p->running) return ALSA_XRUN;

    const uint64_t avail = pcm_hw(p) - p->appl;
    const uint32_t n = avail < frames ? (uint32_t)avail : frames;
    const uint32_t nb = bm_pcm_sample_bytes(p->hw.format);
    uint8_t *dst = buf;
    for (uint32_t i = 0; i < n; i++)
        for (uint32_t ch = 0; ch < p->hw.channels; ch++) {
            const bm_sample_t s = card_sample(c, p->hw.rate, p->start_frame + p->appl + i, ch);
            bm_pcm_from_float(p->hw.format, &s, 1, dst + ((size_t)i * p->hw.channels + ch) * nb,
                              nb, 1);
        }
    p->appl += n;
    return (long)n;
}

static long sim_write(alsa_pcm *p, const void *buf, uint32_t frames)
{
    sim_card *c = p->card;
    if (atomic_load(&c->unplugged)) return ALSA_GONE;
    if (p->stream != ALSA_PLAYBACK) return ALSA_GONE;
    int inj = atomic_load(&c->xrun_playback);
    if (p->running && inj > 0 && atomic_compare_exchange_strong(&c->xrun_playback, &inj, inj - 1))
        pcm_set_xrun(p);
    pcm_check(p);
    if (p->xrun || !(p->running || p->prepared)) return ALSA_XRUN;

    const uint64_t fill = p->appl - pcm_hw(p);
    const uint64_t space = p->hw.buffer > fill ? p->hw.buffer - fill : 0;
    const uint32_t n = space < frames ? (uint32_t)space : frames;
    const uint32_t nb = bm_pcm_sample_bytes(p->hw.format);
    const uint8_t *src = buf;

    if (c->play_check_sine) {
        const double k2 = 2.0 * cos(TWO_PI * 1000.0 / 48000.0);
        float peak = 0.0f;
        uint64_t breaks = 0, nonzero = 0;
        for (uint32_t i = 0; i < n; i++) {
            bm_sample_t s;
            bm_pcm_to_float(p->hw.format, src + (size_t)i * p->hw.channels * nb, nb, &s, 1, 1);
            const double v = (double)s;
            if (fabsf(s) > peak) peak = fabsf(s);
            if (s != 0.0f) nonzero++;
            if (s == 0.0f && c->play_y1 == 0.0) {
                c->play_sine_run = 0;
            } else {
                if (c->play_sine_run > 2u * frames && fabs(v + c->play_y2 - k2 * c->play_y1) > 4e-3)
                    breaks++;
                c->play_sine_run++;
            }
            c->play_y2 = c->play_y1;
            c->play_y1 = v;
        }
        if (peak > 0.25f) atomic_fetch_add(&c->play_sine_live, 1);
        atomic_fetch_add(&c->play_sine_breaks, breaks);
        atomic_fetch_add(&c->play_nonzero, nonzero);
        uint32_t bits;
        memcpy(&bits, &peak, sizeof bits);
        atomic_store(&c->play_sine_peak_bits, bits);
        atomic_fetch_add(&c->play_frames, n);
        p->appl += n;
        return (long)n;
    }

    /* channel 0 is expected to carry a count (see the file comment);
     * silence restarts the expectation */
    uint64_t breaks = 0, nonzero = 0;
    for (uint32_t i = 0; i < n; i++) {
        bm_sample_t s;
        bm_pcm_to_float(p->hw.format, src + (size_t)i * p->hw.channels * nb, nb, &s, 1, 1);
        const int32_t v = c->format == BM_PCM_S16_LE ? (int32_t)bm_float_to_s16(s)
                                                     : bm_float_to_s24(s);
        if (v == 0) {
            c->play_have = false;
            continue;
        }
        nonzero++;
        if (c->play_have) {
            int32_t want = c->play_last + 1;
            const int32_t top = c->format == BM_PCM_S16_LE ? 0x7FFF : 0x7FFFFF;
            if (want > top) want = -top - 1;
            if (want == 0) want = 1;          /* the count skips 0 (= silence) */
            if (v != want) breaks++;
        }
        c->play_last = v;
        c->play_have = true;
    }
    atomic_fetch_add(&c->play_frames, n);
    atomic_fetch_add(&c->play_breaks, breaks);
    atomic_fetch_add(&c->play_nonzero, nonzero);
    p->appl += n;
    return (long)n;
}

static int sim_status(alsa_pcm *p, alsa_status *out)
{
    if (atomic_load(&p->card->unplugged)) return ALSA_GONE;
    pcm_check(p);
    if (p->xrun) return ALSA_XRUN;
    const uint64_t now = bm_time_ns();
    const uint64_t hw = p->running ? card_frames_at(p->card, p->hw.rate, now) - p->start_frame : 0;
    if (p->stream == ALSA_CAPTURE) {
        out->avail = hw - p->appl;
    } else {
        const uint64_t fill = p->appl > hw ? p->appl - hw : 0;
        out->avail = p->hw.buffer > fill ? p->hw.buffer - fill : 0;
    }
    out->tstamp_ns = now;
    return 0;
}

static alsa_io sim_io(sim_world *w)
{
    alsa_io io = { w,         sim_list,  sim_open, sim_close, sim_caps,  sim_setup, sim_link,
                   sim_prepare, sim_start, sim_drop, sim_wait,  sim_read, sim_write, sim_status };
    return io;
}

static void card_init(sim_card *c, const char *id, const char *name, uint32_t in_ch,
                      uint32_t out_ch, bm_pcm_format fmt, double ppm, int signal)
{
    bm_log_set_level((bm_log_level)-1);  /* the backend's reports are not the test's output */
    memset(c, 0, sizeof *c);
    c->id = id;
    c->name = name;
    c->in_ch = in_ch;
    c->out_ch = out_ch;
    c->format = fmt;
    c->ppm = ppm;
    c->signal = signal;
    c->t0_ns = bm_time_ns();
    atomic_init(&c->busy, false);
    atomic_init(&c->unplugged, false);
    atomic_init(&c->xrun_capture, 0);
    atomic_init(&c->xrun_playback, 0);
    atomic_init(&c->late_us, 0);
    atomic_init(&c->opens, 0);
    atomic_init(&c->play_frames, 0);
    atomic_init(&c->play_breaks, 0);
    atomic_init(&c->play_nonzero, 0);
    atomic_init(&c->play_sine_live, 0);
    atomic_init(&c->play_sine_breaks, 0);
    atomic_init(&c->play_sine_peak_bits, 0);
}

/* ------------------------------------------------------------------------
 * The "engine": what the test's callback checks and does
 * --------------------------------------------------------------------- */

typedef struct probe {
    uint32_t block;
    bool     master_s16;                /* the master's counter is 16 bits wide */
    uint32_t master_in;                 /* master channels carrying a counter */
    uint32_t sine_ch;                   /* flat index of a resampled input, or ~0 */
    uint32_t out_sine_mask;             /* bit c = write 1 kHz sine on flat output c */

    /* audio thread only */
    uint64_t next_frame;
    uint64_t last_time;
    bool     have_prev;
    bm_sample_t prev[4];
    double   y1, y2;
    uint64_t sine_run;

    /* read by the test while the stream runs */
    atomic_uint_fast64_t blocks, bad_frame, bad_size, time_back, xrun_flags, dirty_out;
    atomic_uint_fast64_t count_breaks;  /* master input frames out of sequence */
    atomic_uint_fast64_t master_silent; /* blocks whose master inputs were all 0 */
    atomic_uint_fast64_t sine_live;     /* blocks in which the resampled channel had signal */
    atomic_uint_fast64_t sine_breaks;   /* its discontinuities */
    atomic_uint_fast32_t sine_peak_bits;
} probe;

static void probe_init(probe *p, uint32_t block, uint32_t master_in, bool s16, uint32_t sine_ch)
{
    memset(p, 0, sizeof *p);
    p->block = block;
    p->master_in = master_in;
    p->master_s16 = s16;
    p->sine_ch = sine_ch;
    atomic_init(&p->blocks, 0);
    atomic_init(&p->bad_frame, 0);
    atomic_init(&p->bad_size, 0);
    atomic_init(&p->time_back, 0);
    atomic_init(&p->xrun_flags, 0);
    atomic_init(&p->dirty_out, 0);
    atomic_init(&p->count_breaks, 0);
    atomic_init(&p->master_silent, 0);
    atomic_init(&p->sine_live, 0);
    atomic_init(&p->sine_breaks, 0);
    atomic_init(&p->sine_peak_bits, 0);
}

static void probe_process(void *user, const bm_audio_block *blk)
{
    probe *p = user;
    const uint32_t n = blk->nframes;
    if (blk->frame != p->next_frame) atomic_fetch_add(&p->bad_frame, 1);
    if (n != p->block) atomic_fetch_add(&p->bad_size, 1);
    if (blk->time_ns < p->last_time) atomic_fetch_add(&p->time_back, 1);
    p->last_time = blk->time_ns;
    p->next_frame = blk->frame + n;
    const bool xrun = (blk->flags & BM_BLOCK_XRUN) != 0;
    if (xrun) {
        atomic_fetch_add(&p->xrun_flags, 1);
        p->have_prev = false;             /* samples were lost: a new sequence */
    }

    /* the master's inputs count */
    if (p->master_in && blk->n_in >= p->master_in) {
        const float scale = p->master_s16 ? BM_S16_SCALE : BM_S24_SCALE;
        const float top = p->master_s16 ? 32767.0f : 8388607.0f;
        uint64_t breaks = 0;
        bool silent = true;
        for (uint32_t c = 0; c < p->master_in && c < 4; c++) {
            const bm_sample_t *x = blk->in[c];
            for (uint32_t i = 0; i < n; i++) {
                if (x[i] != 0.0f) silent = false;
                const bm_sample_t before = i ? x[i - 1] : p->prev[c];
                if (i == 0 && !p->have_prev) continue;
                float want = before * scale + 1.0f;
                if (want > top) want = -top - 1.0f;
                if (x[i] * scale != want) breaks++;
            }
            p->prev[c] = x[n - 1];
        }
        if (silent) {
            atomic_fetch_add(&p->master_silent, 1);
            p->have_prev = false;         /* the card is away */
        } else {
            atomic_fetch_add(&p->count_breaks, breaks);
            p->have_prev = true;
        }
    }

    /* a resampled 1 kHz tone: y[i+1] + y[i-1] = 2 cos(w) y[i] */
    if (p->sine_ch < blk->n_in) {
        const bm_sample_t *y = blk->in[p->sine_ch];
        const double k2 = 2.0 * cos(TWO_PI * 1000.0 / 48000.0);
        float peak = 0.0f;
        uint64_t breaks = 0;
        for (uint32_t i = 0; i < n; i++) {
            const double v = (double)y[i];
            if (fabsf(y[i]) > peak) peak = fabsf(y[i]);
            if (y[i] == 0.0f && p->y1 == 0.0) {
                p->sine_run = 0;                       /* silence: nothing to follow */
            } else {
                /* the first samples after silence are a fade-in */
                if (p->sine_run > 2u * n && fabs(v + p->y2 - k2 * p->y1) > 2e-3) breaks++;
                p->sine_run++;
            }
            p->y2 = p->y1;
            p->y1 = v;
        }
        if (peak > 0.25f) atomic_fetch_add(&p->sine_live, 1);
        atomic_fetch_add(&p->sine_breaks, breaks);
        uint32_t bits;
        memcpy(&bits, &peak, sizeof bits);
        atomic_store(&p->sine_peak_bits, bits);
    }

    /* outputs arrive zeroed; channel 0 gets the engine's frame number as a
     * 24-bit count that skips 0, the others stay silent */
    for (uint32_t c = 0; c < blk->n_out; c++)
        for (uint32_t i = 0; i < n; i++)
            if (blk->out[c][i] != 0.0f) atomic_fetch_add(&p->dirty_out, 1);
    if (blk->n_out) {
        for (uint32_t i = 0; i < n; i++) {
            /* 1 .. 2^23-1, -2^23 .. -1, 1 ...: every value but 0 */
            const uint64_t k = (blk->frame + i) % 0xFFFFFFull;      /* 0 .. 2^24-2 */
            const int32_t v = k < 0x7FFFFFull ? (int32_t)k + 1 : (int32_t)k - 0xFFFFFF;
            blk->out[0][i] = bm_s24_to_float(v);
        }
        for (uint32_t c = 1; c < blk->n_out && c < 32; c++) {
            if (!(p->out_sine_mask & (1u << c))) continue;
            for (uint32_t i = 0; i < n; i++) {
                const double ph = TWO_PI * (double)((blk->frame + i) % 48u) / 48.0;
                blk->out[c][i] = (bm_sample_t)(0.5 * sin(ph));
            }
        }
    }
    atomic_fetch_add(&p->blocks, 1);
}

static bm_audio_config make_cfg(probe *p, uint32_t block, const char *master)
{
    bm_audio_config cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.sample_rate = 48000;
    cfg.block_frames = block;
    snprintf(cfg.master.id, sizeof cfg.master.id, "%s", master);
    cfg.process = probe_process;
    cfg.user = p;
    return cfg;
}

static void add_extra(bm_audio_config *cfg, const char *id, uint16_t in_channels)
{
    snprintf(cfg->extra[cfg->n_extra].id, BM_ID_LEN, "%s", id);
    cfg->extra[cfg->n_extra].in_channels = in_channels;
    cfg->n_extra++;
}

static void no_work(void *arg)
{
    (void)arg;
}

/* Whether a thread of this process gets realtime priority (the backend
 * asks the same way). */
static bool realtime_here(void)
{
    bm_thread *t = bm_thread_create("rt?", BM_PRIO_REALTIME, no_work, NULL);
    if (!t) return false;
    const bool rt = bm_thread_priority(t) == BM_PRIO_REALTIME;
    bm_thread_join(t);
    return rt;
}

static void run_ms(uint32_t ms)
{
    bm_sleep_ns((uint64_t)ms * 1000000ull);
}

/* Waits until cond() or the time is up; returns whether it came true. */
#define WAIT_FOR(cond, ms)                                           \
    do {                                                             \
        const uint64_t until_ = bm_time_ns() + (uint64_t)(ms) * 1000000ull; \
        while (!(cond) && bm_time_ns() < until_) run_ms(5);          \
    } while (0)

/* ------------------------------------------------------------------------
 * Tests
 * --------------------------------------------------------------------- */

BM_TEST(sim_enumerate)
{
    sim_card cards[4];
    card_init(&cards[0], "alsa:HDMI:3", "Graphics: HDMI 0", 0, 8, BM_PCM_S16_LE, 0, SIG_COUNTER);
    card_init(&cards[1], "alsa:Busy:0", "Taken: Analog", 2, 2, BM_PCM_S16_LE, 0, SIG_COUNTER);
    card_init(&cards[2], "alsa:USB:0", "Interface: USB Audio", 18, 20, BM_PCM_S24_3LE, 0, SIG_COUNTER);
    card_init(&cards[3], "alsa:Mic:0", "Microphone: USB Audio", 1, 0, BM_PCM_S16_LE, 0, SIG_COUNTER);
    cards[3].only_48k = true;
    atomic_store(&cards[1].busy, true);
    sim_world w = { cards, 4 };
    alsa_io io = sim_io(&w);

    BM_CHECK(bm_audio_alsa_create_io(NULL) == NULL);
    bm_audio_backend *b = bm_audio_alsa_create_io(&io);
    BM_REQUIRE(b != NULL);
    BM_CHECK_STR(b->vt->name, "alsa");

    bm_audio_device_info dev[8];
    BM_CHECK_EQ_I(b->vt->enumerate(b, dev, 8), 4);
    BM_CHECK_STR(dev[0].id, "alsa:HDMI:3");
    BM_CHECK_EQ_I(dev[0].in_channels, 0);
    BM_CHECK_EQ_I(dev[0].out_channels, 8);
    BM_CHECK_EQ_U(dev[0].flags, 0);

    BM_CHECK_STR(dev[1].id, "alsa:Busy:0");
    BM_CHECK(dev[1].flags & BM_AUDIO_DEV_BUSY);
    BM_CHECK(!(dev[1].flags & BM_AUDIO_DEV_DEFAULT));

    BM_CHECK_STR(dev[2].id, "alsa:USB:0");
    BM_CHECK_STR(dev[2].name, "Interface: USB Audio");
    BM_CHECK_EQ_I(dev[2].in_channels, 18);
    BM_CHECK_EQ_I(dev[2].out_channels, 20);
    BM_CHECK_EQ_U(dev[2].n_rates, 3);
    BM_CHECK_EQ_U(dev[2].rates[1], 48000);
    /* the first free device with inputs and outputs is the suggestion */
    BM_CHECK_EQ_U(dev[2].flags, BM_AUDIO_DEV_DEFAULT);

    BM_CHECK_EQ_I(dev[3].in_channels, 1);
    BM_CHECK_EQ_I(dev[3].out_channels, 0);
    BM_CHECK_EQ_U(dev[3].n_rates, 1);

    /* fewer entries than devices: the count is still the whole number */
    BM_CHECK_EQ_I(b->vt->enumerate(b, dev, 2), 4);
    /* enumeration leaves nothing open */
    for (int i = 0; i < 4; i++) BM_CHECK_EQ_I(atomic_load(&cards[i].opens), 0);

    /* a card that is unplugged is not listed */
    atomic_store(&cards[3].unplugged, true);
    BM_CHECK_EQ_I(b->vt->enumerate(b, dev, 8), 3);
    b->vt->destroy(b);
}

BM_TEST(sim_open_errors)
{
    sim_card cards[4];
    card_init(&cards[0], "alsa:A:0", "A", 2, 2, BM_PCM_S32_LE, 0, SIG_COUNTER);
    card_init(&cards[1], "alsa:B:0", "B", 4, 0, BM_PCM_S16_LE, 0, SIG_COUNTER);
    card_init(&cards[2], "alsa:Out:0", "Out", 0, 2, BM_PCM_S16_LE, 0, SIG_COUNTER);
    card_init(&cards[3], "alsa:Small:0", "Small", 2, 2, BM_PCM_S16_LE, 0, SIG_COUNTER);
    cards[3].max_buffer = 300;
    sim_world w = { cards, 4 };
    alsa_io io = sim_io(&w);
    bm_audio_backend *b = bm_audio_alsa_create_io(&io);
    BM_REQUIRE(b != NULL);
    probe p;
    probe_init(&p, 256, 0, false, ~0u);
    bm_audio_stream_info info;

    BM_CHECK_EQ_I(b->vt->start(b), BM_ERR_STATE);
    BM_CHECK_EQ_I(b->vt->stop(b), BM_OK);
    BM_CHECK_EQ_I(b->vt->open(b, NULL, &info), BM_ERR_INVALID);

    bm_audio_config cfg = make_cfg(&p, 256, "alsa:Nowhere:0");
    BM_CHECK_EQ_I(b->vt->open(b, &cfg, &info), BM_ERR_NOT_FOUND);

    cfg = make_cfg(&p, 256, "alsa:A:0");
    cfg.process = NULL;
    BM_CHECK_EQ_I(b->vt->open(b, &cfg, &info), BM_ERR_INVALID);

    cfg = make_cfg(&p, BM_MAX_BLOCK + 1, "alsa:A:0");
    BM_CHECK_EQ_I(b->vt->open(b, &cfg, &info), BM_ERR_INVALID);

    /* held by another program */
    atomic_store(&cards[0].busy, true);
    cfg = make_cfg(&p, 256, "alsa:A:0");
    BM_CHECK_EQ_I(b->vt->open(b, &cfg, &info), BM_ERR_BUSY);
    atomic_store(&cards[0].busy, false);

    /* a rate the card does not have */
    cfg.sample_rate = 22050;
    BM_CHECK_EQ_I(b->vt->open(b, &cfg, &info), BM_ERR_UNSUPPORTED);
    cfg.sample_rate = 48000;

    /* more channels than it has */
    cfg.master.in_channels = 3;
    BM_CHECK_EQ_I(b->vt->open(b, &cfg, &info), BM_ERR_UNSUPPORTED);
    cfg.master.in_channels = 0;
    cfg.master.out_channels = 5;
    BM_CHECK_EQ_I(b->vt->open(b, &cfg, &info), BM_ERR_UNSUPPORTED);
    cfg.master.out_channels = 0;

    /* a buffer too small for the block */
    cfg = make_cfg(&p, 256, "alsa:Small:0");
    BM_CHECK_EQ_I(b->vt->open(b, &cfg, &info), BM_ERR_UNSUPPORTED);

    /* further cards: unknown, the master again, bad channel requests, busy */
    cfg = make_cfg(&p, 256, "alsa:A:0");
    add_extra(&cfg, "alsa:Nowhere:0", 0);
    BM_CHECK_EQ_I(b->vt->open(b, &cfg, &info), BM_ERR_NOT_FOUND);
    cfg.n_extra = 0;
    add_extra(&cfg, "alsa:A:0", 0);
    BM_CHECK_EQ_I(b->vt->open(b, &cfg, &info), BM_ERR_INVALID);
    cfg.n_extra = 0;
    add_extra(&cfg, "", 0);
    BM_CHECK_EQ_I(b->vt->open(b, &cfg, &info), BM_ERR_INVALID);
    cfg.n_extra = 0;
    add_extra(&cfg, "alsa:Out:0", 1);          /* playback-only card asked for inputs */
    BM_CHECK_EQ_I(b->vt->open(b, &cfg, &info), BM_ERR_UNSUPPORTED);
    cfg.n_extra = 0;
    add_extra(&cfg, "alsa:Out:0", 0);
    cfg.extra[0].out_channels = 5;             /* more outputs than it has */
    BM_CHECK_EQ_I(b->vt->open(b, &cfg, &info), BM_ERR_UNSUPPORTED);
    cfg.n_extra = 0;
    add_extra(&cfg, "alsa:B:0", 0);
    cfg.extra[0].out_channels = 1;             /* capture-only card asked for outputs */
    BM_CHECK_EQ_I(b->vt->open(b, &cfg, &info), BM_ERR_UNSUPPORTED);
    cfg.extra[0].out_channels = 0;
    atomic_store(&cards[1].busy, true);
    BM_CHECK_EQ_I(b->vt->open(b, &cfg, &info), BM_ERR_BUSY);
    atomic_store(&cards[1].busy, false);
    cfg.n_extra = BM_MAX_DEVICES;
    BM_CHECK_EQ_I(b->vt->open(b, &cfg, &info), BM_ERR_INVALID);

    /* every failure released what it had opened */
    for (int i = 0; i < 4; i++) BM_CHECK_EQ_I(atomic_load(&cards[i].opens), 0);

    /* output-only extra card opens and maps its outputs after the master's */
    cfg = make_cfg(&p, 256, "alsa:A:0");
    add_extra(&cfg, "alsa:Out:0", 0);
    BM_CHECK_EQ_I(b->vt->open(b, &cfg, &info), BM_OK);
    BM_CHECK_EQ_U(info.n_devices, 2);
    BM_CHECK_EQ_U(info.n_in, 2);
    BM_CHECK_EQ_U(info.n_out, 4);
    BM_CHECK_EQ_U(info.out_map[0].device, 0);
    BM_CHECK_EQ_U(info.out_map[0].channel, 0);
    BM_CHECK_EQ_U(info.out_map[2].device, 1);
    BM_CHECK_EQ_U(info.out_map[2].channel, 0);
    BM_CHECK_EQ_U(info.out_map[3].device, 1);
    BM_CHECK_EQ_U(info.out_map[3].channel, 1);
    BM_CHECK_EQ_U(info.in_latency_frames[1], 0);
    BM_CHECK(info.out_latency_frames[1] > info.out_latency_frames[0]);
    b->vt->close(b);
    for (int i = 0; i < 4; i++) BM_CHECK_EQ_I(atomic_load(&cards[i].opens), 0);

    /* and then master + capture-only extra opens */
    cfg = make_cfg(&p, 256, "alsa:A:0");
    add_extra(&cfg, "alsa:B:0", 0);
    BM_CHECK_EQ_I(b->vt->open(b, &cfg, &info), BM_OK);
    BM_CHECK_EQ_I(b->vt->open(b, &cfg, &info), BM_ERR_STATE);
    BM_CHECK_EQ_U(info.sample_rate, 48000);
    BM_CHECK_EQ_U(info.block_frames, 256);
    BM_CHECK_EQ_U(info.n_in, 6);
    BM_CHECK_EQ_U(info.n_out, 2);
    BM_CHECK_EQ_U(info.n_devices, 2);
    BM_CHECK_STR(info.device_ids[0], "alsa:A:0");
    BM_CHECK_STR(info.device_ids[1], "alsa:B:0");
    BM_CHECK_EQ_U(info.in_map[1].device, 0);
    BM_CHECK_EQ_U(info.in_map[1].channel, 1);
    BM_CHECK_EQ_U(info.in_map[2].device, 1);
    BM_CHECK_EQ_U(info.in_map[2].channel, 0);
    BM_CHECK_EQ_U(info.in_map[5].channel, 3);
    BM_CHECK_EQ_U(info.in_latency_frames[0], 256);
    /* the other card: its buffer (256 + 256 + 128, or + 576 for the 12 ms
     * without realtime priority) and the filter (24) */
    BM_CHECK_EQ_U(info.in_latency_frames[1], realtime_here() ? 664 : 1112);
    /* the prefill: a block and 4 ms, or 12 ms where this process gets no
     * realtime priority, in whole blocks */
    BM_CHECK_EQ_U(info.out_latency_frames[0], realtime_here() ? 512 : 1024);

    /* while we hold them they are listed as ours, not as busy */
    bm_audio_device_info dev[8];
    BM_CHECK_EQ_I(b->vt->enumerate(b, dev, 8), 4);
    BM_CHECK_EQ_U(dev[0].flags & BM_AUDIO_DEV_BUSY, 0);
    BM_CHECK_EQ_I(dev[0].in_channels, 2);
    BM_CHECK_EQ_U(dev[1].flags & BM_AUDIO_DEV_BUSY, 0);
    BM_CHECK_EQ_I(dev[1].in_channels, 4);

    bm_audio_stats st;
    b->vt->get_stats(b, &st);
    BM_CHECK_EQ_U(st.n_devices, 2);
    BM_CHECK(st.dev[0].present && st.dev[1].present);
    BM_CHECK_EQ_U(st.frames, 0);

    b->vt->close(b);
    for (int i = 0; i < 4; i++) BM_CHECK_EQ_I(atomic_load(&cards[i].opens), 0);
    b->vt->get_stats(b, &st);
    BM_CHECK_EQ_U(st.n_devices, 0);
    b->vt->destroy(b);
}

/* Full duplex on one card: every captured frame reaches the engine in
 * order, every frame the engine writes reaches the card in order, the
 * frame counter and the time stamps run on. */
static void duplex_case(bm_pcm_format fmt, uint32_t block, uint16_t want_in)
{
    sim_card cards[1];
    card_init(&cards[0], "alsa:Main:0", "Main", 4, 2, fmt, 35.0, SIG_COUNTER);
    sim_world w = { cards, 1 };
    alsa_io io = sim_io(&w);
    bm_audio_backend *b = bm_audio_alsa_create_io(&io);
    BM_REQUIRE(b != NULL);
    probe p;
    const uint32_t in = want_in ? want_in : 4;
    probe_init(&p, block, in, fmt == BM_PCM_S16_LE, ~0u);

    bm_audio_config cfg = make_cfg(&p, block, "");      /* the default device */
    cfg.master.in_channels = want_in;
    bm_audio_stream_info info;
    BM_REQUIRE(b->vt->open(b, &cfg, &info) == BM_OK);
    BM_CHECK_STR(info.device_ids[0], "alsa:Main:0");
    BM_CHECK_EQ_U(info.n_in, in);
    BM_CHECK_EQ_U(info.n_out, 2);
    BM_REQUIRE(b->vt->start(b) == BM_OK);
    BM_CHECK_EQ_I(b->vt->start(b), BM_ERR_STATE);

    const uint32_t ms = SLOW_BUILD ? 500 : 800;
    run_ms(ms);
    BM_CHECK_EQ_I(b->vt->stop(b), BM_OK);
    bm_audio_stats st;
    b->vt->get_stats(b, &st);

    const uint64_t blocks = atomic_load(&p.blocks);
    /* about ms of audio; a busy machine may have cost an xrun, not more */
    BM_CHECK(blocks * block > (uint64_t)(ms - 300) * 48);
    BM_CHECK(blocks * block < (uint64_t)(ms + 300) * 48);
    BM_CHECK_EQ_U(st.frames, blocks * block);
    BM_CHECK_EQ_U(atomic_load(&p.bad_frame), 0);
    BM_CHECK_EQ_U(atomic_load(&p.bad_size), 0);
    BM_CHECK_EQ_U(atomic_load(&p.time_back), 0);
    BM_CHECK_EQ_U(atomic_load(&p.dirty_out), 0);
    /* a flag says "samples were lost before this block", once, however
     * many xruns that took */
    BM_CHECK(atomic_load(&p.xrun_flags) <= st.xruns);
    BM_CHECK((atomic_load(&p.xrun_flags) == 0) == (st.xruns == 0));
    BM_CHECK(st.xruns <= 3);
    /* between xruns nothing is lost or repeated, in either direction */
    BM_CHECK_EQ_U(atomic_load(&p.count_breaks), 0);
    BM_CHECK_EQ_U(atomic_load(&p.master_silent), 0);
    if (fmt != BM_PCM_S16_LE) {
        /* (a 16-bit card rounds the 24-bit count: nothing to compare) */
        BM_CHECK(atomic_load(&cards[0].play_breaks) <= st.xruns);
        BM_CHECK(atomic_load(&cards[0].play_nonzero) > (uint64_t)(ms - 300) * 48);
    }
    /* the card was given the prefill and one block per block */
    BM_CHECK(atomic_load(&cards[0].play_frames) >= blocks * block);
    BM_CHECK(st.dev[0].present);

    /* stop, start: the count begins again at 0 */
    p.next_frame = 0;
    p.have_prev = false;
    p.last_time = 0;
    BM_REQUIRE(b->vt->start(b) == BM_OK);
    run_ms(150);
    b->vt->stop(b);
    BM_CHECK_EQ_U(atomic_load(&p.bad_frame), 0);
    BM_CHECK(atomic_load(&p.blocks) > blocks);

    b->vt->close(b);
    BM_CHECK_EQ_I(atomic_load(&cards[0].opens), 0);
    b->vt->destroy(b);
}

BM_TEST(sim_duplex_s32)
{
    duplex_case(BM_PCM_S32_LE, 256, 0);
}

BM_TEST(sim_duplex_s24_3le)
{
    duplex_case(BM_PCM_S24_3LE, 128, 2);      /* 2 of the card's 4 inputs */
}

BM_TEST(sim_duplex_s24_le)
{
    duplex_case(BM_PCM_S24_LE, 480, 0);
}

BM_TEST(sim_duplex_s16)
{
    duplex_case(BM_PCM_S16_LE, 256, 0);
}

/* Cards with one direction only can be the master too. */
BM_TEST(sim_one_direction_masters)
{
    sim_card cards[2];
    card_init(&cards[0], "alsa:In:0", "In", 2, 0, BM_PCM_S24_3LE, 0, SIG_COUNTER);
    card_init(&cards[1], "alsa:Out:0", "Out", 0, 2, BM_PCM_S32_LE, 0, SIG_COUNTER);
    sim_world w = { cards, 2 };
    alsa_io io = sim_io(&w);

    for (int which = 0; which < 2; which++) {
        bm_audio_backend *b = bm_audio_alsa_create_io(&io);
        BM_REQUIRE(b != NULL);
        probe p;
        probe_init(&p, 256, which == 0 ? 2 : 0, false, ~0u);
        bm_audio_config cfg = make_cfg(&p, 256, cards[which].id);
        bm_audio_stream_info info;
        BM_REQUIRE(b->vt->open(b, &cfg, &info) == BM_OK);
        BM_CHECK_EQ_U(info.n_in, which == 0 ? 2 : 0);
        BM_CHECK_EQ_U(info.n_out, which == 0 ? 0 : 2);
        BM_REQUIRE(b->vt->start(b) == BM_OK);
        run_ms(400);
        b->vt->stop(b);
        BM_CHECK(atomic_load(&p.blocks) > 20);
        BM_CHECK_EQ_U(atomic_load(&p.bad_frame), 0);
        BM_CHECK_EQ_U(atomic_load(&p.count_breaks), 0);
        if (which == 1) BM_CHECK(atomic_load(&cards[1].play_breaks) <= 3);
        b->vt->destroy(b);
    }
}

/* An xrun on the master: recovered, counted, flagged on the next block,
 * and the frame counter does not notice. */
BM_TEST(sim_master_xrun_recovers)
{
    sim_card cards[1];
    card_init(&cards[0], "alsa:Main:0", "Main", 2, 2, BM_PCM_S32_LE, 0, SIG_COUNTER);
    sim_world w = { cards, 1 };
    alsa_io io = sim_io(&w);
    bm_audio_backend *b = bm_audio_alsa_create_io(&io);
    BM_REQUIRE(b != NULL);
    probe p;
    probe_init(&p, 256, 2, false, ~0u);
    bm_audio_config cfg = make_cfg(&p, 256, "alsa:Main:0");
    BM_REQUIRE(b->vt->open(b, &cfg, NULL) == BM_OK);
    BM_REQUIRE(b->vt->start(b) == BM_OK);
    run_ms(200);

    bm_audio_stats st;
    b->vt->get_stats(b, &st);
    const uint64_t xruns_before = st.xruns;
    atomic_store(&cards[0].xrun_capture, 3);          /* three in a row */
    WAIT_FOR(atomic_load(&cards[0].xrun_capture) == 0, 2000);
    const uint64_t blocks_then = atomic_load(&p.blocks);
    run_ms(300);
    b->vt->stop(b);
    b->vt->get_stats(b, &st);

    BM_CHECK(st.xruns >= xruns_before + 3);
    BM_CHECK(atomic_load(&p.xrun_flags) >= 1 && atomic_load(&p.xrun_flags) <= st.xruns);
    BM_CHECK(atomic_load(&p.blocks) > blocks_then + 20);      /* it went on */
    BM_CHECK_EQ_U(atomic_load(&p.bad_frame), 0);              /* frame counter continuous */
    BM_CHECK_EQ_U(atomic_load(&p.time_back), 0);
    BM_CHECK_EQ_U(atomic_load(&p.count_breaks), 0);           /* in order between xruns */
    BM_CHECK_EQ_U(st.frames, atomic_load(&p.blocks) * 256);
    BM_CHECK(st.dev[0].present);
    b->vt->destroy(b);
}

/*
 * Threads that come late.  Without realtime priority the audio thread and
 * the capture thread of a further card wait their turn like any other
 * thread; on the development machine, with a compiler running, that was
 * 4 ms and more several times in half an hour for the one (and the
 * loudspeakers' buffer ran empty each time) and every few seconds for the
 * other (and its drift corrector started again each time).  So the backend
 * keeps 12 ms in hand when it gets no realtime priority, and 4 ms when it
 * does.  Here both threads come two thirds of that late, every 17th and
 * every 23rd block: nothing may run empty.
 */
BM_TEST(sim_late_threads)
{
    sim_card cards[2];
    card_init(&cards[0], "alsa:Main:0", "Main", 2, 2, BM_PCM_S32_LE, 0.0, SIG_COUNTER);
    card_init(&cards[1], "alsa:Second:0", "Second", 2, 0, BM_PCM_S32_LE, 60.0, SIG_SINE);
    cards[0].late_every = 17;
    cards[1].late_every = 23;
    sim_world w = { cards, 2 };
    alsa_io io = sim_io(&w);
    bm_audio_backend *b = bm_audio_alsa_create_io(&io);
    BM_REQUIRE(b != NULL);
    probe p;
    probe_init(&p, 256, 2, false, 3);
    bm_audio_config cfg = make_cfg(&p, 256, "alsa:Main:0");
    add_extra(&cfg, "alsa:Second:0", 2);
    BM_REQUIRE(b->vt->open(b, &cfg, NULL) == BM_OK);
    BM_REQUIRE(b->vt->start(b) == BM_OK);
    run_ms(1500);                                     /* the corrector has locked */
    bm_audio_stats st;
    b->vt->get_stats(b, &st);
    const uint64_t xruns0 = st.xruns, resyncs0 = st.dev[1].resyncs;
    const uint64_t breaks0 = atomic_load(&p.sine_breaks);
    const uint64_t play_breaks0 = atomic_load(&cards[0].play_breaks);

    const int late_us = realtime_here() ? 2700 : 8000;
    atomic_store(&cards[0].late_us, late_us);
    atomic_store(&cards[1].late_us, late_us);
    run_ms(2500);
    atomic_store(&cards[0].late_us, 0);
    atomic_store(&cards[1].late_us, 0);
    run_ms(200);
    b->vt->stop(b);
    b->vt->get_stats(b, &st);
    printf("   both threads %.1f ms late every 17th and 23rd block for 2.5 s: xruns %llu, "
           "resyncs %llu, breaks in the second card's tone %llu\n", late_us / 1000.0,
           (unsigned long long)(st.xruns - xruns0),
           (unsigned long long)(st.dev[1].resyncs - resyncs0),
           (unsigned long long)(atomic_load(&p.sine_breaks) - breaks0));
    BM_CHECK_EQ_U(st.xruns, xruns0);
    BM_CHECK_EQ_U(st.dev[1].resyncs, resyncs0);
    BM_CHECK_EQ_U(atomic_load(&p.sine_breaks), breaks0);
    BM_CHECK_EQ_U(atomic_load(&cards[0].play_breaks), play_breaks0);
    BM_CHECK_EQ_U(atomic_load(&p.count_breaks), 0);
    BM_CHECK_EQ_U(atomic_load(&p.bad_frame), 0);
    b->vt->destroy(b);
}

/*
 * Two cards.  The second runs 400 ppm faster than the master; its tone
 * arrives resampled on the master's timeline, the drift is measured, and
 * then it has an xrun of its own, is unplugged and comes back -- none of
 * which the master notices.
 */
BM_TEST(sim_two_cards)
{
    sim_card cards[2];
    card_init(&cards[0], "alsa:Main:0", "Main", 2, 2, BM_PCM_S32_LE, -150.0, SIG_COUNTER);
    card_init(&cards[1], "alsa:Second:0", "Second", 3, 0, BM_PCM_S24_3LE, 250.0, SIG_SINE);
    sim_world w = { cards, 2 };
    alsa_io io = sim_io(&w);
    bm_audio_backend *b = bm_audio_alsa_create_io(&io);
    BM_REQUIRE(b != NULL);
    probe p;
    probe_init(&p, 256, 2, false, 3);       /* flat input 3 = the second card's channel 1 */
    bm_audio_config cfg = make_cfg(&p, 256, "alsa:Main:0");
    add_extra(&cfg, "alsa:Second:0", 2);    /* 2 of its 3 inputs */
    bm_audio_stream_info info;
    BM_REQUIRE(b->vt->open(b, &cfg, &info) == BM_OK);
    BM_CHECK_EQ_U(info.n_in, 4);
    BM_CHECK_EQ_U(info.in_map[3].device, 1);
    BM_CHECK_EQ_U(info.in_map[3].channel, 1);
    BM_REQUIRE(b->vt->start(b) == BM_OK);

    /* ---- lock ---- */
    bm_audio_stats st;
    run_ms(SLOW_BUILD ? 4000 : 3500);
    b->vt->get_stats(b, &st);
    printf("   two simulated cards (second +400 ppm): after 3.5 s drift %.0f ppm, "
           "buffer %u frames, resyncs %llu, master xruns %llu\n",
           st.dev[1].drift_ppm, (unsigned)st.dev[1].buffer_frames,
           (unsigned long long)st.dev[1].resyncs, (unsigned long long)st.xruns);
    BM_CHECK(st.dev[0].present && st.dev[1].present);
    BM_CHECK_NEAR(st.dev[0].drift_ppm, 0.0, 0.0);
    /* the loop has had 3 seconds: near the 400 ppm, not yet on it */
    BM_CHECK(st.dev[1].drift_ppm > 200.0 && st.dev[1].drift_ppm < 600.0);
    /* at most its target: 640 frames, or 1088 without realtime priority */
    BM_CHECK(st.dev[1].buffer_frames > 0 &&
             st.dev[1].buffer_frames < (realtime_here() ? 1024u : 1472u));
    BM_CHECK(st.dev[1].resyncs <= 3 + st.xruns);
    BM_CHECK(atomic_load(&p.sine_live) > 300);
    float peak;
    uint32_t bits = (uint32_t)atomic_load(&p.sine_peak_bits);
    memcpy(&peak, &bits, sizeof peak);
    BM_CHECK_NEAR(peak, 0.5, 0.01);
    /* the tone is whole except where the corrector re-centred */
    BM_CHECK(atomic_load(&p.sine_breaks) <= 4 * (st.dev[1].resyncs + st.xruns));
    BM_CHECK_EQ_U(atomic_load(&p.count_breaks), 0);

    /* ---- the second card has an xrun ---- */
    const uint64_t master_xruns = st.xruns;
    const uint64_t resyncs_a = st.dev[1].resyncs;
    atomic_store(&cards[1].xrun_capture, 1);
    WAIT_FOR(atomic_load(&cards[1].xrun_capture) == 0, 2000);
    run_ms(500);
    b->vt->get_stats(b, &st);
    BM_CHECK(st.dev[1].resyncs >= resyncs_a + 1);
    BM_CHECK(st.dev[1].present);

    /* ---- it is unplugged ---- */
    atomic_store(&cards[1].unplugged, true);
    WAIT_FOR((b->vt->get_stats(b, &st), !st.dev[1].present), 2000);
    BM_CHECK(!st.dev[1].present);
    run_ms(300);
    uint64_t live = atomic_load(&p.sine_live);
    run_ms(300);
    BM_CHECK_EQ_U(atomic_load(&p.sine_live), live);        /* silent */
    bits = (uint32_t)atomic_load(&p.sine_peak_bits);
    memcpy(&peak, &bits, sizeof peak);
    BM_CHECK(peak == 0.0f);
    /* the supervisor has let go of it */
    WAIT_FOR(atomic_load(&cards[1].opens) == 0, 2000);
    BM_CHECK_EQ_I(atomic_load(&cards[1].opens), 0);
    b->vt->get_stats(b, &st);
    BM_CHECK(st.dev[0].present);

    /* ---- and plugged in again ---- */
    atomic_store(&cards[1].unplugged, false);
    WAIT_FOR((b->vt->get_stats(b, &st), st.dev[1].present), 3000);
    BM_CHECK(st.dev[1].present);
    live = atomic_load(&p.sine_live);
    WAIT_FOR(atomic_load(&p.sine_live) > live + 50, 3000);
    BM_CHECK(atomic_load(&p.sine_live) > live + 50);       /* the tone is back */

    b->vt->stop(b);
    b->vt->get_stats(b, &st);
    printf("   ... after an xrun, an unplug and a replug of the second card: resyncs %llu, "
           "master xruns %llu\n",
           (unsigned long long)st.dev[1].resyncs, (unsigned long long)st.xruns);
    /* the master: nothing lost, no gap in its count beyond its own xruns */
    BM_CHECK_EQ_U(atomic_load(&p.bad_frame), 0);
    BM_CHECK_EQ_U(atomic_load(&p.count_breaks), 0);
    BM_CHECK_EQ_U(atomic_load(&p.master_silent), 0);
    BM_CHECK(atomic_load(&p.xrun_flags) <= st.xruns);
    BM_CHECK(st.xruns <= master_xruns + 3);
    b->vt->close(b);
    BM_CHECK_EQ_I(atomic_load(&cards[0].opens), 0);
    BM_CHECK_EQ_I(atomic_load(&cards[1].opens), 0);
    b->vt->destroy(b);
}

/* The clock master itself is unplugged: the engine keeps running (the
 * other card is still heard and can still be recorded), and the stream
 * resumes when the master is back. */
BM_TEST(sim_master_unplug_replug)
{
    sim_card cards[2];
    card_init(&cards[0], "alsa:Main:0", "Main", 2, 2, BM_PCM_S24_LE, 0.0, SIG_COUNTER);
    card_init(&cards[1], "alsa:Second:0", "Second", 1, 0, BM_PCM_S16_LE, 100.0, SIG_SINE);
    sim_world w = { cards, 2 };
    alsa_io io = sim_io(&w);
    bm_audio_backend *b = bm_audio_alsa_create_io(&io);
    BM_REQUIRE(b != NULL);
    probe p;
    probe_init(&p, 256, 2, false, 2);
    bm_audio_config cfg = make_cfg(&p, 256, "alsa:Main:0");
    add_extra(&cfg, "alsa:Second:0", 0);
    BM_REQUIRE(b->vt->open(b, &cfg, NULL) == BM_OK);
    BM_REQUIRE(b->vt->start(b) == BM_OK);
    run_ms(1000);

    bm_audio_stats st;
    atomic_store(&cards[0].unplugged, true);
    WAIT_FOR((b->vt->get_stats(b, &st), !st.dev[0].present), 2000);
    BM_CHECK(!st.dev[0].present);
    BM_CHECK(st.dev[1].present);
    BM_CHECK(st.xruns >= 1);

    /* the engine's clock goes on at the nominal rate */
    const uint64_t frames_a = st.frames;
    const uint64_t silent_a = atomic_load(&p.master_silent);
    run_ms(1000);
    b->vt->get_stats(b, &st);
    BM_CHECK(st.frames > frames_a + 40000 && st.frames < frames_a + 56000);
    BM_CHECK(atomic_load(&p.master_silent) > silent_a + 150);
    /* and the other card is still coming through, on that clock */
    const uint64_t live = atomic_load(&p.sine_live);
    run_ms(SLOW_BUILD ? 1500 : 800);
    BM_CHECK(atomic_load(&p.sine_live) > live + 50);
    WAIT_FOR(atomic_load(&cards[0].opens) == 0, 2000);
    BM_CHECK_EQ_I(atomic_load(&cards[0].opens), 0);

    /* back */
    atomic_store(&cards[0].unplugged, false);
    WAIT_FOR((b->vt->get_stats(b, &st), st.dev[0].present), 3000);
    BM_CHECK(st.dev[0].present);
    const uint64_t silent_b = atomic_load(&p.master_silent);
    const uint64_t played_b = atomic_load(&cards[0].play_nonzero);
    run_ms(500);
    BM_CHECK(atomic_load(&p.master_silent) <= silent_b + 2);   /* its inputs are live */
    BM_CHECK(atomic_load(&cards[0].play_nonzero) > played_b + 10000);

    b->vt->stop(b);
    b->vt->get_stats(b, &st);
    BM_CHECK_EQ_U(atomic_load(&p.bad_frame), 0);       /* one frame counter throughout */
    BM_CHECK_EQ_U(atomic_load(&p.time_back), 0);
    BM_CHECK_EQ_U(atomic_load(&p.count_breaks), 0);
    BM_CHECK_EQ_U(st.frames, atomic_load(&p.blocks) * 256);
    b->vt->destroy(b);
    BM_CHECK_EQ_I(atomic_load(&cards[0].opens), 0);
    BM_CHECK_EQ_I(atomic_load(&cards[1].opens), 0);
}

/* A master that is not there at start() is an error; a further card that
 * is not there is waited for. */
BM_TEST(sim_start_without_a_card)
{
    sim_card cards[2];
    card_init(&cards[0], "alsa:Main:0", "Main", 2, 2, BM_PCM_S32_LE, 0.0, SIG_COUNTER);
    card_init(&cards[1], "alsa:Second:0", "Second", 2, 0, BM_PCM_S32_LE, 0.0, SIG_SINE);
    sim_world w = { cards, 2 };
    alsa_io io = sim_io(&w);
    bm_audio_backend *b = bm_audio_alsa_create_io(&io);
    BM_REQUIRE(b != NULL);
    probe p;
    probe_init(&p, 256, 2, false, 2);
    bm_audio_config cfg = make_cfg(&p, 256, "alsa:Main:0");
    add_extra(&cfg, "alsa:Second:0", 0);
    BM_REQUIRE(b->vt->open(b, &cfg, NULL) == BM_OK);

    atomic_store(&cards[0].unplugged, true);
    BM_CHECK_EQ_I(b->vt->start(b), BM_ERR_NOT_FOUND);
    BM_CHECK_EQ_U(atomic_load(&p.blocks), 0);
    atomic_store(&cards[0].unplugged, false);

    /* run, lose the second card, stop: start again without it */
    BM_REQUIRE(b->vt->start(b) == BM_OK);
    run_ms(300);
    atomic_store(&cards[1].unplugged, true);
    bm_audio_stats st;
    WAIT_FOR((b->vt->get_stats(b, &st), !st.dev[1].present), 2000);
    b->vt->stop(b);
    p.next_frame = 0;
    p.have_prev = false;
    p.last_time = 0;
    BM_REQUIRE(b->vt->start(b) == BM_OK);
    run_ms(300);
    b->vt->get_stats(b, &st);
    BM_CHECK(!st.dev[1].present);
    BM_CHECK(st.dev[0].present);
    BM_CHECK(st.frames > 4800);
    atomic_store(&cards[1].unplugged, false);
    WAIT_FOR((b->vt->get_stats(b, &st), st.dev[1].present), 3000);
    BM_CHECK(st.dev[1].present);
    b->vt->stop(b);
    BM_CHECK_EQ_U(atomic_load(&p.bad_frame), 0);
    b->vt->destroy(b);
}

/* Extra playback-only card (headphone DAC) and extra full-duplex card running
 * alongside the master on independent clocks: drift-corrected output playback,
 * duplex I/O, xrun recovery, unplug and replug without disturbing the master
 * or shifting other devices' output channels. */
BM_TEST(sim_extra_output_and_duplex)
{
    sim_card cards[3];
    card_init(&cards[0], "alsa:Main:0", "Main", 2, 2, BM_PCM_S32_LE, -150.0, SIG_COUNTER);
    card_init(&cards[1], "alsa:Phones:0", "Phones DAC", 0, 2, BM_PCM_S32_LE, 250.0, SIG_COUNTER);
    card_init(&cards[2], "alsa:Extra:0", "Extra Duplex", 2, 2, BM_PCM_S24_3LE, -50.0, SIG_SINE);
    cards[1].play_check_sine = true;
    cards[2].play_check_sine = true;
    sim_world w = { cards, 3 };
    alsa_io io = sim_io(&w);
    bm_audio_backend *b = bm_audio_alsa_create_io(&io);
    BM_REQUIRE(b != NULL);

    probe p;
    probe_init(&p, 256, 2, false, 2); /* flat input 2 = cards[2] ch 0 (1 kHz sine) */
    /* flat out 2 = cards[1] ch 0, flat out 4 = cards[2] ch 0 */
    p.out_sine_mask = (1u << 2) | (1u << 4);
    bm_audio_config cfg = make_cfg(&p, 256, "alsa:Main:0");
    add_extra(&cfg, "alsa:Phones:0", 0);
    add_extra(&cfg, "alsa:Extra:0", 0);
    bm_audio_stream_info info;
    BM_REQUIRE(b->vt->open(b, &cfg, &info) == BM_OK);
    BM_CHECK_EQ_U(info.n_devices, 3);
    BM_CHECK_EQ_U(info.n_in, 4);
    BM_CHECK_EQ_U(info.n_out, 6);
    BM_CHECK_EQ_U(info.in_map[2].device, 2);
    BM_CHECK_EQ_U(info.in_map[2].channel, 0);
    BM_CHECK_EQ_U(info.out_map[0].device, 0);
    BM_CHECK_EQ_U(info.out_map[0].channel, 0);
    BM_CHECK_EQ_U(info.out_map[2].device, 1);
    BM_CHECK_EQ_U(info.out_map[2].channel, 0);
    BM_CHECK_EQ_U(info.out_map[3].device, 1);
    BM_CHECK_EQ_U(info.out_map[3].channel, 1);
    BM_CHECK_EQ_U(info.out_map[4].device, 2);
    BM_CHECK_EQ_U(info.out_map[4].channel, 0);
    BM_CHECK_EQ_U(info.out_map[5].device, 2);
    BM_CHECK_EQ_U(info.out_map[5].channel, 1);
    BM_CHECK_EQ_U(info.in_latency_frames[1], 0);
    BM_CHECK(info.out_latency_frames[1] > info.out_latency_frames[0]);
    BM_CHECK(info.in_latency_frames[2] > 0);
    BM_CHECK(info.out_latency_frames[2] > info.out_latency_frames[0]);

    /* while open, enumerate reports real output counts and none busy */
    bm_audio_device_info dev[8];
    BM_CHECK_EQ_I(b->vt->enumerate(b, dev, 8), 3);
    for (int i = 0; i < 3; i++) BM_CHECK_EQ_U(dev[i].flags & BM_AUDIO_DEV_BUSY, 0);
    BM_CHECK_EQ_I(dev[1].in_channels, 0);
    BM_CHECK_EQ_I(dev[1].out_channels, 2);
    BM_CHECK_EQ_I(dev[2].in_channels, 2);
    BM_CHECK_EQ_I(dev[2].out_channels, 2);

    BM_REQUIRE(b->vt->start(b) == BM_OK);
    run_ms(SLOW_BUILD ? 4000 : 3500);

    bm_audio_stats st;
    b->vt->get_stats(b, &st);
    printf("   extra output (+400 ppm): drift %.0f ppm, buffer %u, resyncs %llu, breaks %llu; "
           "extra duplex (+100 ppm): resyncs %llu, out breaks %llu\n",
           st.dev[1].drift_ppm, (unsigned)st.dev[1].buffer_frames,
           (unsigned long long)st.dev[1].resyncs,
           (unsigned long long)atomic_load(&cards[1].play_sine_breaks),
           (unsigned long long)st.dev[2].resyncs,
           (unsigned long long)atomic_load(&cards[2].play_sine_breaks));
    BM_CHECK(st.dev[0].present && st.dev[1].present && st.dev[2].present);
    BM_CHECK(st.dev[1].drift_ppm > 200.0 && st.dev[1].drift_ppm < 600.0);
    BM_CHECK(st.dev[1].resyncs <= 3 + st.xruns);
    BM_CHECK(atomic_load(&cards[1].play_sine_live) > 250);
    BM_CHECK(atomic_load(&cards[2].play_sine_live) > 250);
    BM_CHECK(atomic_load(&p.sine_live) > 250);
    float peak = 0.0f;
    uint32_t bits = (uint32_t)atomic_load(&cards[1].play_sine_peak_bits);
    memcpy(&peak, &bits, sizeof peak);
    BM_CHECK_NEAR(peak, 0.5, 0.02);
    bits = (uint32_t)atomic_load(&cards[2].play_sine_peak_bits);
    memcpy(&peak, &bits, sizeof peak);
    BM_CHECK_NEAR(peak, 0.5, 0.02);
    BM_CHECK(atomic_load(&cards[1].play_sine_breaks) <= 4 * (st.dev[1].resyncs + st.xruns));
    BM_CHECK(atomic_load(&cards[2].play_sine_breaks) <= 4 * (st.dev[2].resyncs + st.xruns));
    BM_CHECK_EQ_U(atomic_load(&p.count_breaks), 0);

    /* playback xrun on the output-only extra recovers without bothering master */
    const uint64_t master_xruns = st.xruns;
    const uint64_t resyncs_before = st.dev[1].resyncs;
    atomic_store(&cards[1].xrun_playback, 1);
    WAIT_FOR(atomic_load(&cards[1].xrun_playback) == 0, 2000);
    run_ms(500);
    b->vt->get_stats(b, &st);
    BM_CHECK(st.dev[1].resyncs >= resyncs_before + 1);
    BM_CHECK(st.dev[1].present);

    /* unplug the headphone DAC: master and duplex extra keep running */
    atomic_store(&cards[1].unplugged, true);
    WAIT_FOR((b->vt->get_stats(b, &st), !st.dev[1].present), 2000);
    BM_CHECK(!st.dev[1].present);
    BM_CHECK(st.dev[0].present && st.dev[2].present);
    WAIT_FOR(atomic_load(&cards[1].opens) == 0, 2000);
    BM_CHECK_EQ_I(atomic_load(&cards[1].opens), 0);
    const uint64_t extra_live = atomic_load(&cards[2].play_sine_live);
    run_ms(400);
    BM_CHECK(atomic_load(&cards[2].play_sine_live) > extra_live + 20);

    /* replug the headphone DAC: playback resumes */
    atomic_store(&cards[1].unplugged, false);
    WAIT_FOR((b->vt->get_stats(b, &st), st.dev[1].present), 3000);
    BM_CHECK(st.dev[1].present);
    const uint64_t phones_live = atomic_load(&cards[1].play_sine_live);
    WAIT_FOR(atomic_load(&cards[1].play_sine_live) > phones_live + 40, 3000);
    BM_CHECK(atomic_load(&cards[1].play_sine_live) > phones_live + 40);

    b->vt->stop(b);
    b->vt->get_stats(b, &st);
    BM_CHECK_EQ_U(atomic_load(&p.bad_frame), 0);
    BM_CHECK_EQ_U(atomic_load(&p.count_breaks), 0);
    BM_CHECK(st.xruns <= master_xruns + 3);
    b->vt->close(b);
    for (int i = 0; i < 3; i++) BM_CHECK_EQ_I(atomic_load(&cards[i].opens), 0);
    b->vt->destroy(b);
}

BM_TEST_MAIN("alsa-sim",
             BM_CASE(sim_enumerate),
             BM_CASE(sim_open_errors),
             BM_CASE(sim_duplex_s32),
             BM_CASE(sim_duplex_s24_3le),
             BM_CASE(sim_duplex_s24_le),
             BM_CASE(sim_duplex_s16),
             BM_CASE(sim_one_direction_masters),
             BM_CASE(sim_master_xrun_recovers),
             BM_CASE(sim_late_threads),
             BM_CASE(sim_two_cards),
             BM_CASE(sim_master_unplug_replug),
             BM_CASE(sim_start_without_a_card),
             BM_CASE(sim_extra_output_and_duplex))
