/*
 * The ALSA backend on a kernel that exists only in this file.
 *
 * test_alsa_sim.c puts simulated cards behind the backend's table of PCM
 * operations, so it never runs alsa_kernel.c: the ioctls, the negotiation
 * of hardware parameters, and what each errno means for a running stream.
 * This file does.  alsa_kernel.c makes its four system calls through a
 * table (alsa_sys, alsa_io.h); here that table is a small kernel:
 *
 *   /dev/snd/controlC<n>, /dev/snd/pcmC<n>D0c|p of cards the test defines,
 *   with the formats, channel counts, rates and period rules it gives them
 *   (HW_REFINE / HW_PARAMS narrow and choose as the kernel does), streams
 *   with the kernel's states that run on the monotonic clock, overrun and
 *   underrun, and capture a count the engine side checks sample for sample;
 *
 *   and switches: a card can be busy, forbidden or unplugged, a stream can
 *   be suspended, and any call can be made to fail with any errno, once,
 *   a number of times, or for good.
 *
 * So this is where the formats and period rules the development machine's
 * cards do not have are met (S24_3LE, S24_LE with dirt in the fourth byte,
 * a card that refuses the block as its period), and where ENODEV, EPIPE,
 * ESTRPIPE, EIO and EBADFD are answered at every call a running stream
 * makes: the card is given up or recovered, a core never spins, and stop()
 * returns.
 */
#define _POSIX_C_SOURCE 200809L

#include "bm_test.h"
#include "bm_test_util.h"
#include "test_recorder_util.h"

#include "../../../src/os/linux/audio/alsa_io.h"

#include "breadmix/bm_app.h"
#include "breadmix/bm_platform.h"
#include "breadmix/bm_util.h"

#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <time.h>

#include <sound/asound.h>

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

/* ------------------------------------------------------------------------
 * The fake kernel
 * --------------------------------------------------------------------- */

/* The calls a fault can be put on. */
enum {
    FK_OPEN, FK_HW_PARAMS, FK_SW_PARAMS, FK_PREPARE, FK_START, FK_DROP,
    FK_STATUS, FK_READ, FK_WRITE, FK_POLL, FK_LINK, FK_N
};

typedef struct fk_card {
    const char *id, *name;
    unsigned in_min, in_max;          /* channels; in_max 0 = no capture */
    unsigned out_min, out_max;
    uint64_t formats;                 /* bit n = SNDRV_PCM_FORMAT n */
    unsigned rates[4];
    unsigned n_rates;
    unsigned period_step;             /* periods are multiples of this */
    unsigned period_min, period_max;
    unsigned buffer_max;
    double   ppm;

    atomic_bool busy, forbidden, gone;
    atomic_int  fault_errno[FK_N];
    atomic_int  fault_left[FK_N];     /* calls still to fail; < 0 = for good */
    atomic_uint_fast64_t calls[FK_N];

    /* what its playback side was given */
    atomic_uint_fast64_t play_frames, play_breaks, play_nonzero;
    atomic_uint_fast64_t play_queue_max;   /* most frames waiting to be played */
    int32_t play_last;
    bool    play_have;
    uint64_t epoch;                   /* capture frames delivered before this start */
} fk_card;

typedef struct fk_file {
    int      kind;                    /* 0 free, 1 control, 2 pcm, 3 text under /proc */
    char     text[512];
    size_t   text_len, text_pos;
    fk_card *card;
    int      stream;
    int      state;                   /* SNDRV_PCM_STATE_* */
    unsigned format, channels, rate, period, buffer;
    uint64_t avail_min, stop_threshold;
    uint64_t start_ns;
    uint64_t appl;                    /* frames read / written since prepare */
    uint64_t hw_stopped;              /* where the card stood when it stopped */
    int      partner;                 /* linked file index, or -1 */
} fk_file;

#define FK_FD_BASE 4000
#define FK_MAX_FD  24

static struct {
    bm_mutex *lock;
    fk_card  *cards;
    int       n_cards;
    fk_file   files[FK_MAX_FD];
    atomic_uint_fast64_t calls;       /* every call into this kernel */
} fk;

static void fk_card_init(fk_card *c, const char *id, const char *name, unsigned in_ch,
                         unsigned out_ch, uint64_t formats)
{
    memset(c, 0, sizeof *c);
    c->id = id;
    c->name = name;
    c->in_min = c->in_max = in_ch;
    c->out_min = c->out_max = out_ch;
    c->formats = formats;
    c->rates[0] = 44100;
    c->rates[1] = 48000;
    c->rates[2] = 96000;
    c->n_rates = 3;
    c->period_step = 1;
    c->period_min = 16;
    c->period_max = 8192;
    c->buffer_max = 65536;
    atomic_init(&c->busy, false);
    atomic_init(&c->forbidden, false);
    atomic_init(&c->gone, false);
    for (int k = 0; k < FK_N; k++) {
        atomic_init(&c->fault_errno[k], 0);
        atomic_init(&c->fault_left[k], 0);
        atomic_init(&c->calls[k], 0);
    }
    atomic_init(&c->play_frames, 0);
    atomic_init(&c->play_breaks, 0);
    atomic_init(&c->play_nonzero, 0);
    atomic_init(&c->play_queue_max, 0);
}

/* The next `count` calls of this kind on the card fail (count < 0: all). */
static void fk_fail(fk_card *c, int kind, int err, int count)
{
    atomic_store(&c->fault_errno[kind], err);
    atomic_store(&c->fault_left[kind], count);
}

/* 0, or the errno this call is to fail with. */
static int fk_fault(fk_card *c, int kind)
{
    atomic_fetch_add(&c->calls[kind], 1);
    int left = atomic_load(&c->fault_left[kind]);
    while (left != 0) {
        if (left < 0) return atomic_load(&c->fault_errno[kind]);
        if (atomic_compare_exchange_weak(&c->fault_left[kind], &left, left - 1))
            return atomic_load(&c->fault_errno[kind]);
    }
    return 0;
}

static int fk_err(int e)
{
    errno = e;
    return -1;
}

static fk_file *fk_get(int fd)
{
    if (fd < FK_FD_BASE || fd >= FK_FD_BASE + FK_MAX_FD) return NULL;
    fk_file *f = &fk.files[fd - FK_FD_BASE];
    return f->kind ? f : NULL;
}

static uint64_t fk_hw(const fk_file *f, uint64_t now)
{
    if (f->state != SNDRV_PCM_STATE_RUNNING) return f->hw_stopped;
    const double rate = (double)f->rate * (1.0 + f->card->ppm * 1e-6);
    return (uint64_t)((double)(now - f->start_ns) * 1e-9 * rate);
}

static void fk_stop_one(fk_file *f, int state, uint64_t now)
{
    if (f->state == SNDRV_PCM_STATE_RUNNING) f->hw_stopped = fk_hw(f, now);
    f->state = state;
}

/* A stream stops, and what is linked to it with it. */
static void fk_stop(fk_file *f, int state, uint64_t now)
{
    fk_stop_one(f, state, now);
    if (f->partner >= 0 && fk.files[f->partner].kind == 2 &&
        fk.files[f->partner].state != SNDRV_PCM_STATE_OPEN)
        fk_stop_one(&fk.files[f->partner], state, now);
}

static uint64_t fk_avail(const fk_file *f, uint64_t now)
{
    const uint64_t hw = fk_hw(f, now);
    if (f->stream == SNDRV_PCM_STREAM_CAPTURE) return hw - f->appl;
    const uint64_t queued = f->appl > hw ? f->appl - hw : 0;
    return f->buffer > queued ? f->buffer - queued : 0;
}

/* Overrun / underrun, as the kernel finds it when it looks at the pointer. */
static void fk_update(fk_file *f, uint64_t now)
{
    if (f->state != SNDRV_PCM_STATE_RUNNING) return;
    const uint64_t hw = fk_hw(f, now);
    const bool xrun = f->stream == SNDRV_PCM_STREAM_CAPTURE ? hw - f->appl >= f->stop_threshold
                                                           : hw >= f->appl;
    if (xrun) fk_stop(f, SNDRV_PCM_STATE_XRUN, now);
}

/* ---- open / close ---- */

/* /proc/asound/card<n>/id and /proc/asound/pcm: readable by everybody. */
static int fk_open_proc(const char *path)
{
    char text[512] = "";
    int card = -1;
    if (sscanf(path, "/proc/asound/card%d/id", &card) == 1) {
        if (card < 0 || card >= fk.n_cards || atomic_load(&fk.cards[card].gone)) return fk_err(ENOENT);
        snprintf(text, sizeof text, "%s\n", fk.cards[card].id);
    } else if (strcmp(path, "/proc/asound/pcm") == 0) {
        size_t n = 0;
        for (int i = 0; i < fk.n_cards; i++) {
            const fk_card *c = &fk.cards[i];
            if (atomic_load(&c->gone)) continue;
            n += (size_t)snprintf(text + n, sizeof text - n, "%02d-00: %s PCM : %s PCM%s%s\n", i,
                                  c->name, c->name, c->out_max ? " : playback 1" : "",
                                  c->in_max ? " : capture 1" : "");
        }
    } else {
        return fk_err(ENOENT);
    }
    bm_mutex_lock(fk.lock);
    int fd = -1;
    for (int i = 0; i < FK_MAX_FD && fd < 0; i++) {
        fk_file *f = &fk.files[i];
        if (f->kind) continue;
        memset(f, 0, sizeof *f);
        f->kind = 3;
        f->partner = -1;
        f->text_len = strlen(text);
        memcpy(f->text, text, f->text_len);
        fd = FK_FD_BASE + i;
    }
    bm_mutex_unlock(fk.lock);
    return fd >= 0 ? fd : fk_err(EMFILE);
}

static long fk_read_text(int fd, void *buf, size_t bytes)
{
    atomic_fetch_add(&fk.calls, 1);
    bm_mutex_lock(fk.lock);
    fk_file *f = fk_get(fd);
    long n = -1;
    if (f && f->kind == 3) {
        size_t k = f->text_len - f->text_pos;
        if (k > bytes) k = bytes;
        if (k > 7) k = 7;                 /* short reads, as a file may give them */
        memcpy(buf, f->text + f->text_pos, k);
        f->text_pos += k;
        n = (long)k;
    }
    bm_mutex_unlock(fk.lock);
    if (n < 0) errno = EBADF;
    return n;
}

static int fk_open(const char *path, int flags)
{
    (void)flags;
    atomic_fetch_add(&fk.calls, 1);
    int card = -1, dev = -1;
    char dir = 0;
    int kind = 0;
    if (strncmp(path, "/proc/asound/", 13) == 0) return fk_open_proc(path);
    if (sscanf(path, "/dev/snd/controlC%d", &card) == 1) kind = 1;
    else if (sscanf(path, "/dev/snd/pcmC%dD%d%c", &card, &dev, &dir) == 3) kind = 2;
    if (!kind || card < 0 || card >= fk.n_cards) return fk_err(ENOENT);
    fk_card *c = &fk.cards[card];
    if (atomic_load(&c->gone)) return fk_err(ENOENT);
    if (atomic_load(&c->forbidden)) return fk_err(EACCES);
    if (kind == 2) {
        if (dev != 0 || (dir != 'c' && dir != 'p')) return fk_err(ENOENT);
        if ((dir == 'c' ? c->in_max : c->out_max) == 0) return fk_err(ENOENT);
        int e = fk_fault(c, FK_OPEN);
        if (e) return fk_err(e);
        if (atomic_load(&c->busy)) return fk_err(EBUSY);
    }
    bm_mutex_lock(fk.lock);
    const int stream = dir == 'p' ? SNDRV_PCM_STREAM_PLAYBACK : SNDRV_PCM_STREAM_CAPTURE;
    int fd = -1;
    bool taken = false;
    /* one substream per direction, like most cards */
    for (int i = 0; i < FK_MAX_FD && kind == 2; i++)
        taken |= fk.files[i].kind == 2 && fk.files[i].card == c && fk.files[i].stream == stream;
    for (int i = 0; i < FK_MAX_FD && fd < 0 && !taken; i++) {
        fk_file *f = &fk.files[i];
        if (f->kind) continue;
        memset(f, 0, sizeof *f);
        f->kind = kind;
        f->card = c;
        f->stream = stream;
        f->state = SNDRV_PCM_STATE_OPEN;
        f->partner = -1;
        fd = FK_FD_BASE + i;
    }
    bm_mutex_unlock(fk.lock);
    if (taken) return fk_err(EBUSY);
    return fd >= 0 ? fd : fk_err(EMFILE);
}

static int fk_close(int fd)
{
    atomic_fetch_add(&fk.calls, 1);
    bm_mutex_lock(fk.lock);
    fk_file *f = fk_get(fd);
    if (f) {
        if (f->kind == 2 && f->partner >= 0) fk.files[f->partner].partner = -1;
        f->kind = 0;
    }
    bm_mutex_unlock(fk.lock);
    return f ? 0 : fk_err(EBADF);
}

static int fk_open_files(const fk_card *c)
{
    int n = 0;
    bm_mutex_lock(fk.lock);
    for (int i = 0; i < FK_MAX_FD; i++)
        if (fk.files[i].kind && fk.files[i].card == c) n++;
    bm_mutex_unlock(fk.lock);
    return n;
}

/* ---- hardware parameters ---- */

static struct snd_interval *fk_iv(struct snd_pcm_hw_params *p, int param)
{
    return &p->intervals[param - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL];
}

static struct snd_mask *fk_mask(struct snd_pcm_hw_params *p, int param)
{
    return &p->masks[param - SNDRV_PCM_HW_PARAM_FIRST_MASK];
}

static bool fk_iv_clip(struct snd_interval *i, unsigned lo, unsigned hi)
{
    unsigned a = i->min + (i->openmin ? 1u : 0u), b = i->max - (i->openmax ? 1u : 0u);
    if (a < lo) a = lo;
    if (b > hi) b = hi;
    i->min = a;
    i->max = b;
    i->openmin = i->openmax = 0;
    i->integer = 1;
    return a <= b;
}

/* What is left of the request on this card; false = nothing. */
static bool fk_refine(const fk_file *f, struct snd_pcm_hw_params *p)
{
    const fk_card *c = f->card;
    const bool cap = f->stream == SNDRV_PCM_STREAM_CAPTURE;

    struct snd_mask *acc = fk_mask(p, SNDRV_PCM_HW_PARAM_ACCESS);
    if (!(acc->bits[0] & (1u << SNDRV_PCM_ACCESS_RW_INTERLEAVED))) return false;
    memset(acc->bits, 0, sizeof acc->bits);
    acc->bits[0] = 1u << SNDRV_PCM_ACCESS_RW_INTERLEAVED;

    struct snd_mask *fm = fk_mask(p, SNDRV_PCM_HW_PARAM_FORMAT);
    const uint32_t lo = fm->bits[0] & (uint32_t)c->formats;
    const uint32_t hi = fm->bits[1] & (uint32_t)(c->formats >> 32);
    memset(fm->bits, 0, sizeof fm->bits);
    fm->bits[0] = lo;
    fm->bits[1] = hi;
    if (!lo && !hi) return false;

    if (!fk_iv_clip(fk_iv(p, SNDRV_PCM_HW_PARAM_CHANNELS), cap ? c->in_min : c->out_min,
                    cap ? c->in_max : c->out_max))
        return false;

    struct snd_interval *r = fk_iv(p, SNDRV_PCM_HW_PARAM_RATE);
    unsigned rmin = UINT_MAX, rmax = 0;
    for (unsigned k = 0; k < c->n_rates; k++) {
        const unsigned v = c->rates[k];
        if (v < r->min + (r->openmin ? 1u : 0u) || v > r->max - (r->openmax ? 1u : 0u)) continue;
        if (v < rmin) rmin = v;
        if (v > rmax) rmax = v;
    }
    if (rmax == 0) return false;
    r->min = rmin;
    r->max = rmax;
    r->openmin = r->openmax = 0;
    r->integer = 1;

    struct snd_interval *ps = fk_iv(p, SNDRV_PCM_HW_PARAM_PERIOD_SIZE);
    if (!fk_iv_clip(ps, c->period_min, c->period_max)) return false;
    ps->min = (ps->min + c->period_step - 1) / c->period_step * c->period_step;
    ps->max = ps->max / c->period_step * c->period_step;
    if (ps->min > ps->max) return false;

    /* a buffer is a whole number of periods, two at least */
    struct snd_interval *bs = fk_iv(p, SNDRV_PCM_HW_PARAM_BUFFER_SIZE);
    if (!fk_iv_clip(bs, 2u * ps->min, c->buffer_max)) return false;
    return true;
}

/* As the kernel chooses: first format, fewest channels, lowest rate,
 * smallest period, largest buffer. */
static int fk_hw_params(fk_file *f, struct snd_pcm_hw_params *p)
{
    if (!fk_refine(f, p)) return fk_err(EINVAL);
    struct snd_mask *fm = fk_mask(p, SNDRV_PCM_HW_PARAM_FORMAT);
    unsigned format = 0;
    while (format < 64 && !((fm->bits[format >> 5] >> (format & 31u)) & 1u)) format++;
    memset(fm->bits, 0, sizeof fm->bits);
    fm->bits[format >> 5] = 1u << (format & 31u);

    struct snd_interval *ch = fk_iv(p, SNDRV_PCM_HW_PARAM_CHANNELS);
    struct snd_interval *r = fk_iv(p, SNDRV_PCM_HW_PARAM_RATE);
    struct snd_interval *ps = fk_iv(p, SNDRV_PCM_HW_PARAM_PERIOD_SIZE);
    struct snd_interval *bs = fk_iv(p, SNDRV_PCM_HW_PARAM_BUFFER_SIZE);
    ch->max = ch->min;
    r->max = r->min;
    ps->max = ps->min;
    const unsigned buffer = bs->max / ps->min * ps->min;
    if (buffer < bs->min || buffer < 2u * ps->min) return fk_err(EINVAL);
    bs->min = bs->max = buffer;

    f->format = format;
    f->channels = ch->min;
    f->rate = r->min;
    f->period = ps->min;
    f->buffer = buffer;
    f->avail_min = f->period;
    f->stop_threshold = buffer;
    f->state = SNDRV_PCM_STATE_SETUP;
    return 0;
}

/* ---- samples ---- */

/* What the card captures: a 24-bit count of its frames (16-bit on a 16-bit
 * card), offset per channel.  The engine side checks it sample for sample. */
static int32_t fk_count(const fk_file *f, uint64_t frame, unsigned ch)
{
    const uint64_t v = frame + 1000ull * ch;
    if (f->format == SNDRV_PCM_FORMAT_S16_LE) return (int32_t)(v & 0xFFFFu) - 0x8000;
    return (int32_t)(v & 0xFFFFFFu) - 0x800000;
}

static unsigned fk_bytes(unsigned format)
{
    return format == SNDRV_PCM_FORMAT_S16_LE ? 2u : format == SNDRV_PCM_FORMAT_S24_3LE ? 3u : 4u;
}

static void fk_put(unsigned format, int32_t v, uint8_t *d)
{
    const uint32_t u = (uint32_t)v;
    switch (format) {
    case SNDRV_PCM_FORMAT_S16_LE:
        d[0] = (uint8_t)u;
        d[1] = (uint8_t)(u >> 8);
        break;
    case SNDRV_PCM_FORMAT_S24_3LE:
        d[0] = (uint8_t)u;
        d[1] = (uint8_t)(u >> 8);
        d[2] = (uint8_t)(u >> 16);
        break;
    case SNDRV_PCM_FORMAT_S24_LE:
        d[0] = (uint8_t)u;
        d[1] = (uint8_t)(u >> 8);
        d[2] = (uint8_t)(u >> 16);
        d[3] = 0x5A;            /* not part of the sample: some cards leave dirt here */
        break;
    default:                    /* S32_LE: the 24 bits on top */
        d[0] = 0;
        d[1] = (uint8_t)u;
        d[2] = (uint8_t)(u >> 8);
        d[3] = (uint8_t)(u >> 16);
        break;
    }
}

static int32_t fk_take(unsigned format, const uint8_t *s)
{
    uint32_t u;
    switch (format) {
    case SNDRV_PCM_FORMAT_S16_LE:
        return (int16_t)(uint16_t)(s[0] | (s[1] << 8));
    case SNDRV_PCM_FORMAT_S24_3LE:
    case SNDRV_PCM_FORMAT_S24_LE:
        u = (uint32_t)s[0] | ((uint32_t)s[1] << 8) | ((uint32_t)s[2] << 16);
        return (int32_t)(u ^ 0x800000u) - 0x800000;
    default:
        u = (uint32_t)s[1] | ((uint32_t)s[2] << 8) | ((uint32_t)s[3] << 16);
        return (int32_t)(u ^ 0x800000u) - 0x800000;
    }
}

/* ---- the stream's calls ---- */

static int fk_xfer_state(const fk_file *f)
{
    switch (f->state) {
    case SNDRV_PCM_STATE_RUNNING:
    case SNDRV_PCM_STATE_PREPARED:  return 0;
    case SNDRV_PCM_STATE_XRUN:      return EPIPE;
    case SNDRV_PCM_STATE_SUSPENDED: return ESTRPIPE;
    default:                        return EBADFD;
    }
}

static int fk_read(fk_file *f, struct snd_xferi *x, uint64_t now)
{
    fk_update(f, now);
    int e = fk_xfer_state(f);
    if (e) return fk_err(e);
    if (f->state != SNDRV_PCM_STATE_RUNNING) return fk_err(EAGAIN);
    const uint64_t avail = fk_avail(f, now);
    const uint64_t n = avail < x->frames ? avail : x->frames;
    if (n == 0) return fk_err(EAGAIN);
    const unsigned nb = fk_bytes(f->format);
    uint8_t *d = x->buf;
    for (uint64_t i = 0; i < n; i++)
        for (unsigned ch = 0; ch < f->channels; ch++)
            fk_put(f->format, fk_count(f, f->card->epoch + f->appl + i, ch),
                   d + (i * f->channels + ch) * nb);
    f->appl += n;
    x->result = (snd_pcm_sframes_t)n;
    return 0;
}

static int fk_write(fk_file *f, struct snd_xferi *x, uint64_t now)
{
    fk_update(f, now);
    int e = fk_xfer_state(f);
    if (e) return fk_err(e);
    const uint64_t space = fk_avail(f, now);
    const uint64_t n = space < x->frames ? space : x->frames;
    if (n == 0) return fk_err(EAGAIN);
    fk_card *c = f->card;
    const unsigned nb = fk_bytes(f->format);
    const uint8_t *s = x->buf;
    uint64_t breaks = 0, nonzero = 0;
    for (uint64_t i = 0; i < n; i++) {
        const int32_t v = fk_take(f->format, s + i * f->channels * nb);
        if (v == 0) {
            c->play_have = false;
            continue;
        }
        nonzero++;
        if (c->play_have) {
            int32_t want = c->play_last + 1;
            const int32_t top = f->format == SNDRV_PCM_FORMAT_S16_LE ? 0x7FFF : 0x7FFFFF;
            if (want > top) want = -top - 1;
            if (want == 0) want = 1;
            if (v != want) breaks++;
        }
        c->play_last = v;
        c->play_have = true;
    }
    atomic_fetch_add(&c->play_frames, n);
    atomic_fetch_add(&c->play_breaks, breaks);
    atomic_fetch_add(&c->play_nonzero, nonzero);
    f->appl += n;
    if (f->state == SNDRV_PCM_STATE_RUNNING) {
        const uint64_t hw = fk_hw(f, now);
        const uint64_t queued = f->appl > hw ? f->appl - hw : 0;
        if (queued > atomic_load(&c->play_queue_max)) atomic_store(&c->play_queue_max, queued);
    }
    x->result = (snd_pcm_sframes_t)n;
    return 0;
}

static void fk_prepare_one(fk_file *f)
{
    if (f->stream == SNDRV_PCM_STREAM_CAPTURE) f->card->epoch += f->appl;
    f->state = SNDRV_PCM_STATE_PREPARED;
    f->appl = 0;
    f->hw_stopped = 0;
}

static int fk_pcm_ioctl(fk_file *f, unsigned long req, void *arg)
{
    fk_card *c = f->card;
    const uint64_t now = bm_time_ns();
    int e;
    fk_file *partner = f->partner >= 0 && fk.files[f->partner].kind == 2 ? &fk.files[f->partner] : NULL;

    switch (req) {
    case SNDRV_PCM_IOCTL_USER_PVERSION:
    case SNDRV_PCM_IOCTL_TTSTAMP:
        return 0;
    case SNDRV_PCM_IOCTL_HW_REFINE:
        return fk_refine(f, arg) ? 0 : fk_err(EINVAL);
    case SNDRV_PCM_IOCTL_HW_PARAMS:
        if ((e = fk_fault(c, FK_HW_PARAMS)) != 0) return fk_err(e);
        return fk_hw_params(f, arg);
    case SNDRV_PCM_IOCTL_HW_FREE:
        f->state = SNDRV_PCM_STATE_OPEN;
        return 0;
    case SNDRV_PCM_IOCTL_SW_PARAMS: {
        if ((e = fk_fault(c, FK_SW_PARAMS)) != 0) return fk_err(e);
        struct snd_pcm_sw_params *sw = arg;
        if (f->state == SNDRV_PCM_STATE_OPEN) return fk_err(EBADFD);
        if (sw->avail_min == 0) return fk_err(EINVAL);
        f->avail_min = sw->avail_min;
        f->stop_threshold = sw->stop_threshold;
        sw->boundary = (snd_pcm_uframes_t)1 << 62;
        return 0;
    }
    case SNDRV_PCM_IOCTL_LINK: {
        if ((e = fk_fault(c, FK_LINK)) != 0) return fk_err(e);
        fk_file *o = fk_get((int)(intptr_t)arg);
        if (!o || o->kind != 2 || o->card != c) return fk_err(EBADFD);
        f->partner = (int)(o - fk.files);
        o->partner = (int)(f - fk.files);
        return 0;
    }
    case SNDRV_PCM_IOCTL_PREPARE:
        if ((e = fk_fault(c, FK_PREPARE)) != 0) return fk_err(e);
        fk_update(f, now);
        if (f->state == SNDRV_PCM_STATE_OPEN) return fk_err(EBADFD);
        if (f->state == SNDRV_PCM_STATE_RUNNING) return fk_err(EBUSY);
        fk_prepare_one(f);
        if (partner && partner->state != SNDRV_PCM_STATE_OPEN) fk_prepare_one(partner);
        return 0;
    case SNDRV_PCM_IOCTL_START:
        if ((e = fk_fault(c, FK_START)) != 0) return fk_err(e);
        if (f->state != SNDRV_PCM_STATE_PREPARED) return fk_err(EBADFD);
        if (partner && partner->state != SNDRV_PCM_STATE_PREPARED) return fk_err(EBADFD);
        f->state = SNDRV_PCM_STATE_RUNNING;
        f->start_ns = now;
        if (partner) {
            partner->state = SNDRV_PCM_STATE_RUNNING;
            partner->start_ns = now;                 /* the same sample */
        }
        return 0;
    case SNDRV_PCM_IOCTL_DROP:
        if ((e = fk_fault(c, FK_DROP)) != 0) return fk_err(e);
        if (f->state == SNDRV_PCM_STATE_OPEN) return fk_err(EBADFD);
        fk_stop(f, SNDRV_PCM_STATE_SETUP, now);
        return 0;
    case SNDRV_PCM_IOCTL_STATUS: {
        if ((e = fk_fault(c, FK_STATUS)) != 0) return fk_err(e);
        fk_update(f, now);
        struct snd_pcm_status *st = arg;
        memset(st, 0, sizeof *st);
        st->state = f->state;
        st->tstamp.tv_sec = (time_t)(now / 1000000000ull);
        st->tstamp.tv_nsec = (long)(now % 1000000000ull);
        st->avail = (snd_pcm_uframes_t)fk_avail(f, now);
        st->hw_ptr = (snd_pcm_uframes_t)fk_hw(f, now);
        st->appl_ptr = (snd_pcm_uframes_t)f->appl;
        return 0;
    }
    case SNDRV_PCM_IOCTL_READI_FRAMES:
        if ((e = fk_fault(c, FK_READ)) != 0) return fk_err(e);
        if (f->stream != SNDRV_PCM_STREAM_CAPTURE) return fk_err(EBADFD);
        return fk_read(f, arg, now);
    case SNDRV_PCM_IOCTL_WRITEI_FRAMES:
        if ((e = fk_fault(c, FK_WRITE)) != 0) return fk_err(e);
        if (f->stream != SNDRV_PCM_STREAM_PLAYBACK) return fk_err(EBADFD);
        return fk_write(f, arg, now);
    default:
        return fk_err(ENOTTY);
    }
}

static int fk_ctl_ioctl(const fk_file *f, unsigned long req, void *arg)
{
    const fk_card *c = f->card;
    switch (req) {
    case SNDRV_CTL_IOCTL_CARD_INFO: {
        struct snd_ctl_card_info *ci = arg;
        memset(ci, 0, sizeof *ci);
        ci->card = (int)(c - fk.cards);
        snprintf((char *)ci->id, sizeof ci->id, "%s", c->id);
        snprintf((char *)ci->name, sizeof ci->name, "%s", c->name);
        return 0;
    }
    case SNDRV_CTL_IOCTL_PCM_NEXT_DEVICE: {
        int *dev = arg;
        *dev = *dev < 0 ? 0 : -1;
        return 0;
    }
    case SNDRV_CTL_IOCTL_PCM_INFO: {
        struct snd_pcm_info *pi = arg;
        if (pi->device != 0) return fk_err(ENXIO);
        const bool cap = pi->stream == SNDRV_PCM_STREAM_CAPTURE;
        if ((cap ? c->in_max : c->out_max) == 0) return fk_err(ENOENT);
        snprintf((char *)pi->name, sizeof pi->name, "%s PCM", c->name);
        return 0;
    }
    default:
        return fk_err(ENOTTY);
    }
}

static int fk_ioctl(int fd, unsigned long req, void *arg)
{
    atomic_fetch_add(&fk.calls, 1);
    bm_mutex_lock(fk.lock);
    fk_file *f = fk_get(fd);
    int r;
    if (!f) r = fk_err(EBADF);
    else if (f->kind == 3) r = fk_err(ENOTTY);
    else if (atomic_load(&f->card->gone)) r = fk_err(ENODEV);   /* every call, after a disconnect */
    else r = f->kind == 1 ? fk_ctl_ioctl(f, req, arg) : fk_pcm_ioctl(f, req, arg);
    const int e = errno;
    bm_mutex_unlock(fk.lock);
    errno = e;
    return r;
}

static int fk_poll(int fd, short events, int timeout_ms, short *revents)
{
    atomic_fetch_add(&fk.calls, 1);
    const uint64_t until = bm_time_ns() + (uint64_t)(timeout_ms < 0 ? 0 : timeout_ms) * 1000000ull;
    *revents = 0;
    for (;;) {
        uint64_t wait_ns = 2000000;                       /* look again every 2 ms */
        bm_mutex_lock(fk.lock);
        fk_file *f = fk_get(fd);
        if (!f || f->kind != 2) {
            bm_mutex_unlock(fk.lock);
            *revents = POLLNVAL;
            return 1;
        }
        const uint64_t now = bm_time_ns();
        short got = 0;
        int e = 0;
        if (atomic_load(&f->card->gone)) got = POLLERR | POLLNVAL;
        else if ((e = fk_fault(f->card, FK_POLL)) != 0) {
            if (e == ENODEV) got = POLLERR | POLLNVAL;
        } else {
            fk_update(f, now);
            if (f->state != SNDRV_PCM_STATE_RUNNING && f->state != SNDRV_PCM_STATE_PREPARED) {
                got = (short)(events | POLLERR);
            } else {
                const uint64_t avail = fk_avail(f, now);
                if (avail >= f->avail_min &&
                    !(f->stream == SNDRV_PCM_STREAM_CAPTURE && f->state != SNDRV_PCM_STATE_RUNNING)) {
                    got = events;
                } else if (f->state == SNDRV_PCM_STATE_RUNNING) {
                    const uint64_t need = f->avail_min - avail;
                    const uint64_t ns = need * 1000000000ull / f->rate + 1000;
                    if (ns < wait_ns) wait_ns = ns;
                }
            }
        }
        bm_mutex_unlock(fk.lock);
        if (e && !got) {
            errno = e;                                    /* EINTR and the like */
            return -1;
        }
        if (got) {
            *revents = got;
            return 1;
        }
        const uint64_t t = bm_time_ns();
        if (t >= until) return 0;
        if (t + wait_ns > until) wait_ns = until - t;
        bm_sleep_ns(wait_ns);
    }
}

static const alsa_sys k_fake_sys = { fk_open, fk_close, fk_ioctl, fk_poll, fk_read_text };

static void fk_boot(fk_card *cards, int n)
{
    bm_log_set_level((bm_log_level)-1); /* the backend's reports are not the test's output */
    if (!fk.lock) fk.lock = bm_mutex_create();
    fk.cards = cards;
    fk.n_cards = n;
    memset(fk.files, 0, sizeof fk.files);
    atomic_store(&fk.calls, 0);
    bm_alsa_kernel_set_sys(&k_fake_sys);
}

/* Suspend and resume of the machine, as a stream sees it afterwards. */
static void fk_suspend(fk_card *c)
{
    bm_mutex_lock(fk.lock);
    const uint64_t now = bm_time_ns();
    for (int i = 0; i < FK_MAX_FD; i++) {
        fk_file *f = &fk.files[i];
        if (f->kind == 2 && f->card == c && f->state == SNDRV_PCM_STATE_RUNNING)
            fk_stop_one(f, SNDRV_PCM_STATE_SUSPENDED, now);
    }
    bm_mutex_unlock(fk.lock);
}

#define FMT(x) (1ull << SNDRV_PCM_FORMAT_##x)

/* ------------------------------------------------------------------------
 * The engine's side
 * --------------------------------------------------------------------- */

typedef struct probe {
    uint32_t block;
    uint32_t n_count;                   /* master inputs carrying the count */
    bool     s16;

    uint64_t next_frame;
    bool     have_prev;
    bm_sample_t prev[4];

    atomic_uint_fast64_t blocks, bad_frame, xrun_flags, count_breaks, silent_blocks;
} probe;

static void probe_init(probe *p, uint32_t block, uint32_t n_count, bool s16)
{
    memset(p, 0, sizeof *p);
    p->block = block;
    p->n_count = n_count;
    p->s16 = s16;
    atomic_init(&p->blocks, 0);
    atomic_init(&p->bad_frame, 0);
    atomic_init(&p->xrun_flags, 0);
    atomic_init(&p->count_breaks, 0);
    atomic_init(&p->silent_blocks, 0);
}

static void probe_process(void *user, const bm_audio_block *blk)
{
    probe *p = user;
    const uint32_t n = blk->nframes;
    if (blk->frame != p->next_frame || n != p->block) atomic_fetch_add(&p->bad_frame, 1);
    p->next_frame = blk->frame + n;
    if (blk->flags & BM_BLOCK_XRUN) {
        atomic_fetch_add(&p->xrun_flags, 1);
        p->have_prev = false;
    }
    if (p->n_count && blk->n_in >= p->n_count) {
        const float scale = p->s16 ? BM_S16_SCALE : BM_S24_SCALE;
        const float top = p->s16 ? 32767.0f : 8388607.0f;
        uint64_t breaks = 0;
        bool silent = true;
        for (uint32_t c = 0; c < p->n_count && c < 4; c++) {
            const bm_sample_t *x = blk->in[c];
            for (uint32_t i = 0; i < n; i++) {
                if (x[i] != 0.0f) silent = false;
                if (i == 0 && !p->have_prev) continue;
                float want = (i ? x[i - 1] : p->prev[c]) * scale + 1.0f;
                if (want > top) want = -top - 1.0f;
                if (x[i] * scale != want) breaks++;
            }
            p->prev[c] = x[n - 1];
        }
        if (silent) {
            atomic_fetch_add(&p->silent_blocks, 1);
            p->have_prev = false;
        } else {
            atomic_fetch_add(&p->count_breaks, breaks);
            p->have_prev = true;
        }
    }
    /* output channel 0: the engine's frame number as a 24-bit count that
     * skips 0 (silence) */
    if (blk->n_out)
        for (uint32_t i = 0; i < n; i++) {
            if (p->s16) {
                const uint64_t k = (blk->frame + i) % 0xFFFFull;
                blk->out[0][i] = bm_s16_to_float((int16_t)(k < 0x7FFFull ? (int)k + 1 : (int)k - 0xFFFF));
            } else {
                const uint64_t k = (blk->frame + i) % 0xFFFFFFull;
                blk->out[0][i] = bm_s24_to_float(k < 0x7FFFFFull ? (int32_t)k + 1 : (int32_t)k - 0xFFFFFF);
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

/* CPU time of the whole process so far. */
static uint64_t process_cpu_ns(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void run_ms(uint32_t ms)
{
    bm_sleep_ns((uint64_t)ms * 1000000ull);
}

#define WAIT_FOR(cond, ms)                                                  \
    do {                                                                    \
        const uint64_t until_ = bm_time_ns() + (uint64_t)(ms) * 1000000ull; \
        while (!(cond) && bm_time_ns() < until_) run_ms(5);                 \
    } while (0)

static bool present(bm_audio_backend *b, uint32_t k)
{
    bm_audio_stats st;
    b->vt->get_stats(b, &st);
    return st.dev[k].present;
}

static uint64_t xruns(bm_audio_backend *b)
{
    bm_audio_stats st;
    b->vt->get_stats(b, &st);
    return st.xruns;
}

/* ------------------------------------------------------------------------
 * Tests
 * --------------------------------------------------------------------- */

/* Cards, their names and ids, what they can do; one busy, one forbidden. */
BM_TEST(kernel_enumerate)
{
    fk_card cards[4];
    fk_card_init(&cards[0], "Duo", "Fake Duo", 2, 2, FMT(S16_LE) | FMT(S32_LE));
    fk_card_init(&cards[1], "Eight", "Fake Eight", 8, 0, FMT(S24_3LE));
    fk_card_init(&cards[2], "Taken", "Fake Taken", 4, 4, FMT(S32_LE));
    /* its name fills the field: the remark must still be read */
    fk_card_init(&cards[3], "Shut", "Fake Shut With A Long Name Indeed", 2, 2, FMT(S32_LE));
    cards[0].out_min = 2;
    cards[0].out_max = 6;
    cards[1].n_rates = 2;                        /* 44100 and 48000 only */
    atomic_store(&cards[2].busy, true);
    fk_boot(cards, 4);

    bm_audio_backend *b = bm_audio_alsa_create();
    BM_REQUIRE(b != NULL);
    bm_audio_device_info di[8];
    int n = b->vt->enumerate(b, di, 8);
    BM_REQUIRE(n == 4);
    BM_CHECK(strcmp(di[0].id, "alsa:Duo:0") == 0);
    BM_CHECK(strcmp(di[0].name, "Fake Duo: Fake Duo PCM") == 0);
    BM_CHECK_EQ_U(di[0].in_channels, 2);
    BM_CHECK_EQ_U(di[0].out_channels, 6);
    BM_CHECK_EQ_U(di[0].n_rates, 3);
    BM_CHECK((di[0].flags & BM_AUDIO_DEV_DEFAULT) != 0);
    BM_CHECK((di[0].flags & BM_AUDIO_DEV_BUSY) == 0);
    BM_CHECK_EQ_U(di[1].in_channels, 8);
    BM_CHECK_EQ_U(di[1].out_channels, 0);
    BM_CHECK_EQ_U(di[1].n_rates, 2);
    BM_CHECK((di[2].flags & BM_AUDIO_DEV_BUSY) != 0);
    BM_CHECK(strstr(di[2].name, "no permission") == NULL);

    /* a card this user may not open says so in its name: "busy" alone
     * would send the user looking for another program */
    atomic_store(&cards[3].forbidden, true);
    n = b->vt->enumerate(b, di, 8);
    BM_REQUIRE(n == 4);
    BM_CHECK(strcmp(di[3].id, "alsa:Shut:0") == 0);
    BM_CHECK((di[3].flags & BM_AUDIO_DEV_BUSY) != 0);
    BM_CHECK(strstr(di[3].name, "(no permission)") != NULL);

    /* and opening them gives the errors the page has words for */
    probe p;
    probe_init(&p, 256, 0, false);
    bm_audio_config cfg = make_cfg(&p, 256, "alsa:Taken:0");
    BM_CHECK_EQ_I(b->vt->open(b, &cfg, NULL), BM_ERR_BUSY);
    cfg = make_cfg(&p, 256, "alsa:Shut:0");
    BM_CHECK_EQ_I(b->vt->open(b, &cfg, NULL), BM_ERR_ACCESS);
    cfg = make_cfg(&p, 256, "alsa:Nowhere:0");
    BM_CHECK_EQ_I(b->vt->open(b, &cfg, NULL), BM_ERR_NOT_FOUND);
    cfg = make_cfg(&p, 256, "alsa:Eight:0");
    cfg.sample_rate = 96000;
    BM_CHECK_EQ_I(b->vt->open(b, &cfg, NULL), BM_ERR_UNSUPPORTED);
    for (int i = 0; i < 4; i++) BM_CHECK_EQ_I(fk_open_files(&cards[i]), 0);
    b->vt->destroy(b);
}

/* One card in one format, full duplex: every sample of the count arrives
 * in order, and what is played is what the engine wrote. */
static void format_case(uint64_t formats, bm_pcm_format expect, uint32_t block)
{
    fk_card cards[1];
    fk_card_init(&cards[0], "F", "Fake", 2, 2, formats);
    fk_boot(cards, 1);
    bm_audio_backend *b = bm_audio_alsa_create();
    BM_REQUIRE(b != NULL);
    probe p;
    probe_init(&p, block, 2, expect == BM_PCM_S16_LE);
    bm_audio_config cfg = make_cfg(&p, block, "alsa:F:0");
    bm_audio_stream_info info;
    BM_REQUIRE(b->vt->open(b, &cfg, &info) == BM_OK);
    BM_CHECK_EQ_U(info.n_in, 2);
    BM_CHECK_EQ_U(info.n_out, 2);
    BM_REQUIRE(b->vt->start(b) == BM_OK);
    run_ms(SLOW_BUILD ? 700 : 400);
    b->vt->stop(b);

    unsigned kernel_format = 99;
    bm_mutex_lock(fk.lock);
    for (int i = 0; i < FK_MAX_FD; i++)
        if (fk.files[i].kind == 2) kernel_format = fk.files[i].format;
    bm_mutex_unlock(fk.lock);
    static const unsigned k_snd[BM_PCM_FORMAT_COUNT] = { SNDRV_PCM_FORMAT_S16_LE, SNDRV_PCM_FORMAT_S24_3LE,
                                                         SNDRV_PCM_FORMAT_S24_LE, SNDRV_PCM_FORMAT_S32_LE };
    BM_CHECK_EQ_U(kernel_format, k_snd[expect]);
    BM_CHECK(atomic_load(&p.blocks) > 20);
    BM_CHECK_EQ_U(atomic_load(&p.bad_frame), 0);
    BM_CHECK_EQ_U(atomic_load(&p.count_breaks), 0);
    BM_CHECK_EQ_U(atomic_load(&p.silent_blocks), 0);
    if (!SLOW_BUILD) BM_CHECK_EQ_U(xruns(b), 0);
    BM_CHECK(atomic_load(&cards[0].play_nonzero) > 20u * block);
    BM_CHECK(atomic_load(&cards[0].play_breaks) <= 2 * xruns(b));
    b->vt->destroy(b);
    BM_CHECK_EQ_I(fk_open_files(&cards[0]), 0);
}

BM_TEST(kernel_formats)
{
    format_case(FMT(S16_LE), BM_PCM_S16_LE, 256);
    format_case(FMT(S24_3LE), BM_PCM_S24_3LE, 256);         /* USB cards: three bytes */
    format_case(FMT(S24_LE), BM_PCM_S24_LE, 128);           /* four bytes, the top one dirt */
    format_case(FMT(S32_LE), BM_PCM_S32_LE, 256);
    /* of several, the widest; a format we do not speak is not in the way */
    format_case(FMT(S16_LE) | FMT(S24_3LE) | FMT(S32_LE) | FMT(FLOAT_LE), BM_PCM_S32_LE, 256);
    format_case(FMT(S16_LE) | FMT(S24_3LE) | FMT(S8), BM_PCM_S24_3LE, 256);
}

/* Cards that do not take the block as their period. */
BM_TEST(kernel_period_rules)
{
    static const struct {
        unsigned step, min, max, block, expect;
    } k_cases[] = {
        { 48, 48, 4800, 256, 240 },     /* whole milliseconds only: the largest below the block */
        { 1, 512, 8192, 256, 512 },     /* nothing as short as the block: its shortest */
        { 441, 441, 4410, 256, 441 },   /* nor anything below it */
        { 1, 16, 8192, 1024, 1024 },    /* no rule: the block */
    };
    for (size_t k = 0; k < BM_ARRAY_LEN(k_cases); k++) {
        fk_card cards[1];
        fk_card_init(&cards[0], "P", "Fake", 2, 2, FMT(S32_LE));
        cards[0].period_step = k_cases[k].step;
        cards[0].period_min = k_cases[k].min;
        cards[0].period_max = k_cases[k].max;
        fk_boot(cards, 1);
        bm_audio_backend *b = bm_audio_alsa_create();
        BM_REQUIRE(b != NULL);
        probe p;
        probe_init(&p, k_cases[k].block, 2, false);
        bm_audio_config cfg = make_cfg(&p, k_cases[k].block, "alsa:P:0");
        bm_audio_stream_info info;
        BM_REQUIRE(b->vt->open(b, &cfg, &info) == BM_OK);
        unsigned period = 0;
        bm_mutex_lock(fk.lock);
        for (int i = 0; i < FK_MAX_FD; i++)
            if (fk.files[i].kind == 2 && fk.files[i].stream == SNDRV_PCM_STREAM_CAPTURE)
                period = fk.files[i].period;
        bm_mutex_unlock(fk.lock);
        BM_CHECK_EQ_U(period, k_cases[k].expect);
        /* the engine gets its blocks whatever the card's period is */
        BM_CHECK_EQ_U(info.block_frames, k_cases[k].block);
        BM_REQUIRE(b->vt->start(b) == BM_OK);
        run_ms(SLOW_BUILD ? 700 : 400);
        b->vt->stop(b);
        BM_CHECK(atomic_load(&p.blocks) > 10);
        BM_CHECK_EQ_U(atomic_load(&p.bad_frame), 0);
        BM_CHECK_EQ_U(atomic_load(&p.count_breaks), 0);
        if (!SLOW_BUILD) BM_CHECK_EQ_U(xruns(b), 0);
        b->vt->destroy(b);
    }
}

typedef struct rig {
    fk_card cards[1];
    bm_audio_backend *b;
    probe p;
} rig;

static bool rig_start(rig *r)
{
    fk_card_init(&r->cards[0], "M", "Fake Main", 2, 2, FMT(S32_LE));
    fk_boot(r->cards, 1);
    r->b = bm_audio_alsa_create();
    if (!r->b) return false;
    probe_init(&r->p, 256, 2, false);
    bm_audio_config cfg = make_cfg(&r->p, 256, "alsa:M:0");
    if (r->b->vt->open(r->b, &cfg, NULL) != BM_OK) return false;
    if (r->b->vt->start(r->b) != BM_OK) return false;
    run_ms(150);
    return atomic_load(&r->p.blocks) > 5;
}

/* stop() must return, whatever state the card is in. */
static void rig_stop(rig *r)
{
    const uint64_t t0 = bm_time_ns();
    r->b->vt->stop(r->b);
    const double ms = (double)(bm_time_ns() - t0) / 1e6;
    if (ms > 600.0) printf("   stop took %.0f ms\n", ms);
    BM_CHECK(ms < (SLOW_BUILD ? 3000.0 : 1000.0));
    BM_CHECK_EQ_U(atomic_load(&r->p.bad_frame), 0);
    r->b->vt->destroy(r->b);
    BM_CHECK_EQ_I(fk_open_files(&r->cards[0]), 0);
}

/* Errors a running stream recovers from in place: the card stays, an xrun
 * is counted and flagged, the count goes on in order afterwards. */
BM_TEST(kernel_errors_recovered)
{
    static const struct {
        int kind, err;
        const char *what;
    } k_cases[] = {
        { FK_READ, EPIPE, "EPIPE from read" },       { FK_READ, ESTRPIPE, "ESTRPIPE from read" },
        { FK_READ, EIO, "EIO from read" },           { FK_READ, EBADFD, "EBADFD from read" },
        { FK_WRITE, EPIPE, "EPIPE from write" },     { FK_WRITE, EIO, "EIO from write" },
        { FK_STATUS, EPIPE, "EPIPE from status" },   { FK_STATUS, EIO, "EIO from status" },
        { FK_POLL, EINTR, "EINTR from poll" },
    };
    for (size_t k = 0; k < BM_ARRAY_LEN(k_cases); k++) {
        rig r;
        BM_REQUIRE(rig_start(&r));
        const uint64_t x0 = xruns(r.b);
        fk_fail(&r.cards[0], k_cases[k].kind, k_cases[k].err, 3);
        WAIT_FOR(atomic_load(&r.cards[0].fault_left[k_cases[k].kind]) == 0, 2000);
        BM_CHECK_EQ_I(atomic_load(&r.cards[0].fault_left[k_cases[k].kind]), 0);
        const uint64_t blocks = atomic_load(&r.p.blocks);
        run_ms(300);
        if (!present(r.b, 0)) BM_FAIL_("%s: the card was given up", k_cases[k].what);
        if (atomic_load(&r.p.blocks) < blocks + 20) BM_FAIL_("%s: the stream did not go on", k_cases[k].what);
        if (k_cases[k].err == EINTR) {
            /* a signal is nothing: no xrun, and not a step towards "stalled" */
            if (!SLOW_BUILD) BM_CHECK_EQ_U(xruns(r.b), x0);
        } else {
            if (xruns(r.b) < x0 + 1) BM_FAIL_("%s: no xrun counted", k_cases[k].what);
            BM_CHECK(atomic_load(&r.p.xrun_flags) >= 1);
        }
        BM_CHECK_EQ_U(atomic_load(&r.p.count_breaks), 0);
        rig_stop(&r);
    }

    /* the machine was suspended: both streams are SUSPENDED when it wakes */
    rig r;
    BM_REQUIRE(rig_start(&r));
    const uint64_t x0 = xruns(r.b);
    fk_suspend(&r.cards[0]);
    const uint64_t blocks = atomic_load(&r.p.blocks);
    run_ms(400);
    BM_CHECK(present(r.b, 0));
    BM_CHECK(atomic_load(&r.p.blocks) > blocks + 20);
    BM_CHECK(xruns(r.b) >= x0 + 1);
    BM_CHECK_EQ_U(atomic_load(&r.p.count_breaks), 0);
    rig_stop(&r);
}

/* ENODEV, wherever it first shows: the card is given up at once, the
 * engine's clock goes on, nothing spins, and the card is taken up again
 * when it is back. */
BM_TEST(kernel_unplug_at_every_call)
{
    static const struct {
        int kind;
        const char *what;
    } k_cases[] = {
        { FK_READ, "read" },   { FK_WRITE, "write" },     { FK_STATUS, "status" },
        { FK_POLL, "poll" },   { -1, "every call at once (a real unplug)" },
    };
    for (size_t k = 0; k < BM_ARRAY_LEN(k_cases); k++) {
        rig r;
        BM_REQUIRE(rig_start(&r));
        fk_card *c = &r.cards[0];

        /* the first call of this kind says ENODEV; by the time the backend
         * makes its next call the whole card is gone, as on a real unplug */
        if (k_cases[k].kind >= 0) {
            fk_fail(c, k_cases[k].kind, ENODEV, 1);
            WAIT_FOR(atomic_load(&c->fault_left[k_cases[k].kind]) == 0, 2000);
        }
        atomic_store(&c->gone, true);
        WAIT_FOR(!present(r.b, 0), 2000);
        if (present(r.b, 0)) BM_FAIL_("ENODEV from %s: the card still counts as present", k_cases[k].what);
        WAIT_FOR(fk_open_files(c) == 0, 2000);
        BM_CHECK_EQ_I(fk_open_files(c), 0);

        /* gone: the engine runs on at the nominal rate, on silence ... */
        bm_audio_stats st;
        r.b->vt->get_stats(r.b, &st);
        const uint64_t frames = st.frames, silent = atomic_load(&r.p.silent_blocks);
        const uint64_t calls = atomic_load(&fk.calls), cpu = process_cpu_ns();
        run_ms(1000);
        r.b->vt->get_stats(r.b, &st);
        BM_CHECK(st.frames > frames + 40000 && st.frames < frames + 56000);
        BM_CHECK(atomic_load(&r.p.silent_blocks) > silent + 150);
        /* ... and nobody spins: a few calls a second (the supervisor looking
         * for the card), a few milliseconds of CPU */
        const uint64_t calls_s = atomic_load(&fk.calls) - calls;
        const double cpu_ms = (double)(process_cpu_ns() - cpu) / 1e6;
        if (calls_s > 200) BM_FAIL_("ENODEV from %s: %llu calls in a second with the card gone",
                                    k_cases[k].what, (unsigned long long)calls_s);
        if (!SLOW_BUILD && cpu_ms > 150.0)
            BM_FAIL_("ENODEV from %s: %.0f ms of CPU in a second with the card gone", k_cases[k].what, cpu_ms);

        /* back */
        atomic_store(&c->gone, false);
        WAIT_FOR(present(r.b, 0), 3000);
        if (!present(r.b, 0)) BM_FAIL_("ENODEV from %s: the card was not taken up again", k_cases[k].what);
        const uint64_t blocks = atomic_load(&r.p.blocks), quiet = atomic_load(&r.p.silent_blocks);
        run_ms(300);
        BM_CHECK(atomic_load(&r.p.blocks) > blocks + 20);
        BM_CHECK(atomic_load(&r.p.silent_blocks) <= quiet + 2);
        BM_CHECK_EQ_U(atomic_load(&r.p.count_breaks), 0);
        rig_stop(&r);
    }

    /* stop() while the card is away */
    rig r;
    BM_REQUIRE(rig_start(&r));
    atomic_store(&r.cards[0].gone, true);
    WAIT_FOR(!present(r.b, 0), 2000);
    BM_CHECK(!present(r.b, 0));
    rig_stop(&r);
}

/* A card that answers every call with an error and never delivers a block
 * again is not restarted block after block for ever: after a few restarts
 * in a row it counts as gone (the supervisor closes and re-opens it, a few
 * times a second), the engine's clock goes on, and when the card works
 * again the stream is back. */
BM_TEST(kernel_error_storm)
{
    static const struct {
        int kind, err;
        const char *what;
    } k_cases[] = {
        { FK_READ, EIO, "EIO from every read" },
        { FK_READ, EPIPE, "EPIPE from every read" },
        { FK_STATUS, ESTRPIPE, "ESTRPIPE from every status" },
        { FK_START, EIO, "EIO from every start" },
        { FK_PREPARE, EIO, "EIO from every prepare" },
        { FK_WRITE, EBADFD, "EBADFD from every write" },
    };
    for (size_t k = 0; k < BM_ARRAY_LEN(k_cases); k++) {
        rig r;
        BM_REQUIRE(rig_start(&r));
        fk_card *c = &r.cards[0];
        fk_fail(c, k_cases[k].kind, k_cases[k].err, -1);
        run_ms(500);                                   /* the storm settles */

        bm_audio_stats st;
        r.b->vt->get_stats(r.b, &st);
        const uint64_t frames = st.frames, x0 = st.xruns;
        const uint64_t calls = atomic_load(&fk.calls), cpu = process_cpu_ns();
        run_ms(1000);
        r.b->vt->get_stats(r.b, &st);
        const uint64_t calls_s = atomic_load(&fk.calls) - calls;
        const double cpu_ms = (double)(process_cpu_ns() - cpu) / 1e6;
        /* the engine's clock went on */
        if (!(st.frames > frames + 38000 && st.frames < frames + 58000))
            BM_FAIL_("%s: %llu frames in a second", k_cases[k].what, (unsigned long long)(st.frames - frames));
        /* not a restart for every block (187 a second), let alone a spin */
        if (st.xruns - x0 > 40)
            BM_FAIL_("%s: %llu xruns counted in a second", k_cases[k].what, (unsigned long long)(st.xruns - x0));
        if (calls_s > 1500)
            BM_FAIL_("%s: %llu calls in a second", k_cases[k].what, (unsigned long long)calls_s);
        if (!SLOW_BUILD && cpu_ms > 150.0)
            BM_FAIL_("%s: %.0f ms of CPU in a second", k_cases[k].what, cpu_ms);

        /* the card works again */
        fk_fail(c, k_cases[k].kind, 0, 0);
        WAIT_FOR(present(r.b, 0), 3000);
        if (!present(r.b, 0)) BM_FAIL_("%s: the card was not taken up again", k_cases[k].what);
        const uint64_t blocks = atomic_load(&r.p.blocks), quiet = atomic_load(&r.p.silent_blocks);
        run_ms(400);
        BM_CHECK(atomic_load(&r.p.blocks) > blocks + 30);
        if (atomic_load(&r.p.silent_blocks) > quiet + 20)
            BM_FAIL_("%s: silence after the card worked again", k_cases[k].what);
        BM_CHECK_EQ_U(atomic_load(&r.p.count_breaks), 0);
        rig_stop(&r);
    }
}

/* A master without capture is paced by its playback queue: it writes a
 * block when the queue is down to the prefill.  Wake-ups that are not that
 * (signals; forty of them here) must not make it write: each would leave a
 * block more in the queue for good, which is output latency. */
BM_TEST(kernel_playback_master_wakeups)
{
    fk_card cards[1];
    fk_card_init(&cards[0], "O", "Fake Out", 0, 8, FMT(S32_LE));
    cards[0].out_min = 2;
    fk_boot(cards, 1);
    bm_audio_backend *b = bm_audio_alsa_create();
    BM_REQUIRE(b != NULL);
    probe p;
    probe_init(&p, 256, 0, false);
    bm_audio_config cfg = make_cfg(&p, 256, "alsa:O:0");
    bm_audio_stream_info info;
    BM_REQUIRE(b->vt->open(b, &cfg, &info) == BM_OK);
    BM_CHECK_EQ_U(info.n_in, 0);
    BM_CHECK_EQ_U(info.n_out, 8);
    BM_REQUIRE(b->vt->start(b) == BM_OK);
    run_ms(300);
    const uint64_t calm = atomic_load(&cards[0].play_queue_max);
    /* the queue: the prefill, and the block just written */
    BM_CHECK(calm <= info.out_latency_frames[0] + 256u);
    for (int burst = 0; burst < 8; burst++) {
        fk_fail(&cards[0], FK_POLL, EINTR, 5);
        run_ms(40);
    }
    run_ms(200);
    b->vt->stop(b);
    const uint64_t after = atomic_load(&cards[0].play_queue_max);
    if (after > info.out_latency_frames[0] + 256u + 64u)
        BM_FAIL_("the playback queue grew to %llu frames (prefill %u)", (unsigned long long)after,
                 (unsigned)info.out_latency_frames[0]);
    BM_CHECK(atomic_load(&p.blocks) > 100);
    BM_CHECK_EQ_U(atomic_load(&p.bad_frame), 0);
    if (!SLOW_BUILD) BM_CHECK_EQ_U(xruns(b), 0);
    BM_CHECK(atomic_load(&cards[0].play_breaks) <= 2 * xruns(b));
    b->vt->destroy(b);
}

/* Errors while the streams are being set up are answers to open(), and
 * leave nothing open. */
BM_TEST(kernel_setup_errors)
{
    static const struct {
        int kind, err, expect;
    } k_cases[] = {
        { FK_OPEN, EBUSY, BM_ERR_BUSY },         { FK_OPEN, EAGAIN, BM_ERR_BUSY },
        { FK_OPEN, EACCES, BM_ERR_ACCESS },      { FK_OPEN, ENODEV, BM_ERR_NOT_FOUND },
        { FK_HW_PARAMS, ENODEV, BM_ERR_NOT_FOUND }, { FK_HW_PARAMS, ENOMEM, BM_ERR_NOMEM },
        { FK_SW_PARAMS, EIO, BM_ERR_IO },        { FK_PREPARE, ENODEV, BM_ERR_IO },
    };
    for (size_t k = 0; k < BM_ARRAY_LEN(k_cases); k++) {
        fk_card cards[1];
        fk_card_init(&cards[0], "M", "Fake Main", 2, 2, FMT(S32_LE));
        fk_boot(cards, 1);
        bm_audio_backend *b = bm_audio_alsa_create();
        BM_REQUIRE(b != NULL);
        probe p;
        probe_init(&p, 256, 2, false);
        bm_audio_config cfg = make_cfg(&p, 256, "alsa:M:0");
        fk_fail(&cards[0], k_cases[k].kind, k_cases[k].err, -1);
        BM_CHECK_EQ_I(b->vt->open(b, &cfg, NULL), k_cases[k].expect);
        BM_CHECK_EQ_I(fk_open_files(&cards[0]), 0);
        /* and with the fault gone the same backend opens it */
        fk_fail(&cards[0], k_cases[k].kind, 0, 0);
        BM_CHECK_EQ_I(b->vt->open(b, &cfg, NULL), BM_OK);
        b->vt->destroy(b);
        BM_CHECK_EQ_I(fk_open_files(&cards[0]), 0);
    }

    /* a card that cannot link its streams still runs: started one after
     * the other */
    fk_card cards[1];
    fk_card_init(&cards[0], "M", "Fake Main", 2, 2, FMT(S32_LE));
    fk_boot(cards, 1);
    fk_fail(&cards[0], FK_LINK, EINVAL, -1);
    bm_audio_backend *b = bm_audio_alsa_create();
    BM_REQUIRE(b != NULL);
    probe p;
    probe_init(&p, 256, 2, false);
    bm_audio_config cfg = make_cfg(&p, 256, "alsa:M:0");
    BM_REQUIRE(b->vt->open(b, &cfg, NULL) == BM_OK);
    BM_REQUIRE(b->vt->start(b) == BM_OK);
    run_ms(400);
    b->vt->stop(b);
    BM_CHECK(atomic_load(&p.blocks) > 20);
    BM_CHECK_EQ_U(atomic_load(&p.count_breaks), 0);
    if (!SLOW_BUILD) BM_CHECK_EQ_U(xruns(b), 0);
    b->vt->destroy(b);
}

/* ------------------------------------------------------------------------
 * The whole daemon side on the fake kernel: bm_app, the engine, the recorder
 * --------------------------------------------------------------------- */

typedef struct take_rig {
    fk_card cards[2];
    char    root[BM_PATH_LEN], session[BM_PATH_LEN];
    bm_audio_backend *audio;
    bm_app *app;
    uint32_t id[4];
    int  n_lost, n_back, n_error;
    char lost_text[2][200];
} take_rig;

static void take_poll(take_rig *r)
{
    bm_app_event ev[32];
    int n;
    while ((n = bm_app_poll(r->app, ev, 32)) > 0)
        for (int i = 0; i < n; i++) {
            if (ev[i].type != BM_APP_EVT_NOTICE) continue;
            if (strstr(ev[i].text, "stopped responding")) {
                if (r->n_lost < 2) bm_strlcpy(r->lost_text[r->n_lost], ev[i].text, sizeof r->lost_text[0]);
                r->n_lost++;
            } else if (strstr(ev[i].text, "is back")) {
                r->n_back++;
            } else if (ev[i].level == BM_LOG_ERROR) {
                r->n_error++;
            }
        }
    bm_meter_snapshot snap;
    while (bm_app_read_meters(r->app, &snap)) {
    }
}

/* Lets the daemon run for a while, as its server thread would. */
static void take_run(take_rig *r, uint32_t ms)
{
    const uint64_t until = bm_time_ns() + (uint64_t)ms * 1000000ull;
    while (bm_time_ns() < until) {
        take_poll(r);
        run_ms(10);
    }
}

/* Two cards (the second on a clock of its own), two tracks on each, armed,
 * the engine running and a take being recorded. */
static bool take_start(take_rig *r)
{
    memset(r, 0, sizeof *r);
    fk_card_init(&r->cards[0], "M", "Fake Main", 2, 2, FMT(S32_LE));
    fk_card_init(&r->cards[1], "S", "Fake Second", 2, 0, FMT(S24_3LE));
    r->cards[1].ppm = 200.0;
    fk_boot(r->cards, 2);
    bm_log_set_level((bm_log_level)-1);
    if (!bm_test_tmpdir(r->root, sizeof r->root, "alsatake")) return false;
    r->audio = bm_audio_alsa_create();
    bm_app_config cfg = { r->audio, NULL, r->root, NULL };
    r->app = bm_app_create(&cfg);
    if (!r->audio || !r->app) return false;
    if (bm_app_session_new(r->app, "s", 48000, 24) != BM_OK) return false;
    if (!bm_path_join(r->session, sizeof r->session, r->root, "s")) return false;

    bm_model *m = malloc(sizeof *m);
    if (!m) return false;
    bm_app_get_model(r->app, m);
    bm_settings set = m->settings;
    free(m);
    set.sample_rate = 48000;
    set.block_frames = 256;
    set.n_devices = 2;
    memset(set.devices, 0, sizeof set.devices);
    bm_strlcpy(set.devices[0].id, "alsa:M:0", sizeof set.devices[0].id);
    bm_strlcpy(set.devices[1].id, "alsa:S:0", sizeof set.devices[1].id);
    bm_strlcpy(set.clock_master, "alsa:M:0", sizeof set.clock_master);
    if (bm_app_set_settings(r->app, &set) != BM_OK) return false;
    for (int i = 0; i < 4; i++) {
        bm_input_ref in;
        memset(&in, 0, sizeof in);
        bm_strlcpy(in.device, i < 2 ? "alsa:M:0" : "alsa:S:0", sizeof in.device);
        in.channel = (uint16_t)(i % 2);
        if (bm_app_track_add(r->app, NULL, 1, &in, &r->id[i]) != BM_OK) return false;
        bm_app_set_param(r->app, BM_STRIP_TRACK, r->id[i], BM_PARAM_REC_ARM, 0, 1.0f, BM_ORIGIN_UI, 0);
    }
    if (bm_app_engine_start(r->app) != BM_OK) return false;
    take_run(r, 300);
    if (bm_app_record(r->app) != BM_OK) return false;
    take_run(r, 100);
    bm_transport_info ti;
    bm_app_get_transport(r->app, &ti);
    return ti.state == BM_TRANSPORT_RECORDING && ti.recording_take == 1;
}

static bool file_exists(const char *dir, const char *name)
{
    char path[BM_PATH_LEN];
    if (!bm_path_join(path, sizeof path, dir, name)) return false;
    FILE *f = fopen(path, "rb");
    if (f) fclose(f);
    return f != NULL;
}

/* The take's files after it ended: all there, well-formed, of one length;
 * returns that length.  `silent_tail[i]`: track i must end in silence (its
 * card was away at the end). */
static uint64_t take_check(take_rig *r, const bool silent_tail[4])
{
    char dir[BM_PATH_LEN];
    take_path(dir, sizeof dir, r->session, 1);
    BM_CHECK(!file_exists(dir, "RECORDING"));           /* finished, not left for recovery */
    BM_CHECK(file_exists(dir, "take.json"));
    uint64_t frames = 0;
    for (int i = 0; i < 4; i++) {
        char path[BM_PATH_LEN];
        track_path(path, sizeof path, dir, r->id[i]);
        wavchk w;
        if (!wavchk_open(&w, path)) {
            BM_FAIL_("track %d: %s", i, w.err);
            continue;
        }
        BM_CHECK_EQ_U(w.rate, 48000);
        BM_CHECK_EQ_U(w.bits, 24);
        if (i == 0) frames = w.frames;
        BM_CHECK_EQ_U(w.frames, frames);
        /* the first tenth of a second is the card, the last is what the
         * caller says */
        uint8_t raw[4800 * 3];
        uint64_t nonzero_head = 0, nonzero_tail = 0;
        if (w.frames >= 9600 && wavchk_read_raw(&w, 0, raw, 4800))
            for (int k = 0; k < 4800; k++) nonzero_head += wavchk_sample(&w, raw + 3 * k, 0) != 0;
        if (w.frames >= 9600 && wavchk_read_raw(&w, w.frames - 4800, raw, 4800))
            for (int k = 0; k < 4800; k++) nonzero_tail += wavchk_sample(&w, raw + 3 * k, 0) != 0;
        if (nonzero_head < 4000) BM_FAIL_("track %d: nothing recorded at its start", i);
        if (silent_tail[i] && nonzero_tail != 0) BM_FAIL_("track %d: not silent at its end", i);
        if (!silent_tail[i] && nonzero_tail < 4000) BM_FAIL_("track %d: silent at its end", i);

        /* a master track is the card's count: in order wherever it is not
         * silence, but for the places where the stream broke */
        if (i < 2 && w.frames) {
            uint8_t *all = malloc((size_t)w.frames * 3);
            uint64_t breaks = 0, runs = 0;
            if (all && wavchk_read_raw(&w, 0, all, (size_t)w.frames)) {
                int32_t prev = 0;
                for (uint64_t k = 0; k < w.frames; k++) {
                    const int32_t v = wavchk_sample(&w, all + 3 * k, 0);
                    if (k && v != 0 && prev != 0 && v != prev + 1 && !(prev == 0x7FFFFF && v == -0x800000))
                        breaks++;
                    if (v != 0 && (k == 0 || prev == 0)) runs++;
                    prev = v;
                }
            }
            free(all);
            if (breaks > 4) BM_FAIL_("track %d: the count breaks in %llu places", i, (unsigned long long)breaks);
            (void)runs;
        }
        wavchk_close(&w);
    }
    return frames;
}

static void take_end(take_rig *r)
{
    const uint64_t t0 = bm_time_ns();
    bm_app_destroy(r->app);
    r->audio->vt->destroy(r->audio);
    const double ms = (double)(bm_time_ns() - t0) / 1e6;
    if (ms > 1500.0) printf("   shutting down took %.0f ms\n", ms);
    BM_CHECK(ms < (SLOW_BUILD ? 8000.0 : 3000.0));
    BM_CHECK_EQ_I(fk_open_files(&r->cards[0]), 0);
    BM_CHECK_EQ_I(fk_open_files(&r->cards[1]), 0);
    bm_test_rmtree(r->root);
    bm_log_set_level((bm_log_level)-1);
}

/*
 * Cards are unplugged while a take is recorded: first the further card (it
 * comes back), then the clock master (it stays away).  The user is told
 * each time, the take goes on over both, it is stopped with the master
 * still away, and its files are complete, of one length, with silence
 * where a card was missing.
 */
BM_TEST(kernel_take_while_cards_go)
{
    take_rig r;
    BM_REQUIRE(take_start(&r));
    const uint64_t t0 = bm_time_ns();
    take_run(&r, 800);

    /* the second card goes ... */
    atomic_store(&r.cards[1].gone, true);
    take_run(&r, 800);
    BM_CHECK_EQ_I(r.n_lost, 1);
    BM_CHECK(strstr(r.lost_text[0], "alsa:S:0") != NULL);
    BM_CHECK(strstr(r.lost_text[0], "the take goes on") != NULL);
    bm_status st;
    bm_app_get_status(r.app, &st);
    BM_CHECK(st.audio.dev[0].present && !st.audio.dev[1].present);
    BM_CHECK(st.rec.active);

    /* ... and comes back */
    atomic_store(&r.cards[1].gone, false);
    take_run(&r, 1500);
    BM_CHECK_EQ_I(r.n_back, 1);
    bm_app_get_status(r.app, &st);
    BM_CHECK(st.audio.dev[1].present);

    /* the clock master goes, and stays away */
    atomic_store(&r.cards[0].gone, true);
    take_run(&r, 1000);
    BM_CHECK_EQ_I(r.n_lost, 2);
    BM_CHECK(strstr(r.lost_text[1], "alsa:M:0") != NULL);
    BM_CHECK(strstr(r.lost_text[1], "clock master") != NULL);
    bm_app_get_status(r.app, &st);
    BM_CHECK(!st.audio.dev[0].present && st.audio.dev[1].present);
    BM_CHECK(st.rec.active);                         /* the take goes on */
    BM_CHECK_EQ_I(st.rec.error, BM_OK);

    /* stopped by the user, with the master still away */
    const double seconds = (double)(bm_time_ns() - t0) / 1e9;
    BM_CHECK_EQ_I(bm_app_stop(r.app), BM_OK);
    bm_transport_info ti;
    const uint64_t until = bm_time_ns() + 5000000000ull;
    do {
        take_run(&r, 20);
        bm_app_get_transport(r.app, &ti);
    } while ((ti.state != BM_TRANSPORT_STOPPED || ti.recording_take != 0) && bm_time_ns() < until);
    BM_CHECK_EQ_U(ti.state, BM_TRANSPORT_STOPPED);
    BM_CHECK_EQ_U(ti.recording_take, 0);
    take_run(&r, 200);
    BM_CHECK_EQ_I(r.n_error, 0);

    static const bool k_tail[4] = { true, true, false, false };   /* master away, second card there */
    const uint64_t frames = take_check(&r, k_tail);
    /* the take's length is the time it ran: the clock went on without the master */
    printf("   a take over the loss of both cards: %.2f s recorded in %.2f s\n",
           (double)frames / 48000.0, seconds);
    BM_CHECK((double)frames / 48000.0 > seconds - 0.3 && (double)frames / 48000.0 < seconds + 0.3);
    take_end(&r);
}

/* The daemon is shut down while a take is recorded and the clock master is
 * away: it does not hang, and the take is finished, not left for recovery. */
BM_TEST(kernel_shutdown_while_master_gone)
{
    take_rig r;
    BM_REQUIRE(take_start(&r));
    take_run(&r, 600);
    atomic_store(&r.cards[0].gone, true);
    take_run(&r, 600);
    BM_CHECK_EQ_I(r.n_lost, 1);

    char root[BM_PATH_LEN], session[BM_PATH_LEN];
    bm_strlcpy(root, r.root, sizeof root);
    bm_strlcpy(session, r.session, sizeof session);
    const uint64_t t0 = bm_time_ns();
    bm_app_destroy(r.app);
    r.audio->vt->destroy(r.audio);
    const double ms = (double)(bm_time_ns() - t0) / 1e6;
    BM_CHECK(ms < (SLOW_BUILD ? 8000.0 : 3000.0));
    r.app = NULL;

    static const bool k_tail[4] = { true, true, false, false };
    const uint64_t frames = take_check(&r, k_tail);
    BM_CHECK(frames > 48000 / 2);
    BM_CHECK_EQ_I(fk_open_files(&r.cards[0]), 0);
    BM_CHECK_EQ_I(fk_open_files(&r.cards[1]), 0);
    bm_test_rmtree(root);
    bm_log_set_level((bm_log_level)-1);
}

/* Multi-device output routing and resilient clock failover on the ALSA kernel
 * backend: master (capture+playback) + extra output-only DAC (headphones).
 * Live audio routes to the extra DAC; unplugging the master promotes the DAC
 * to fallback clock master; replugging restores the preferred clock master. */
BM_TEST(kernel_multi_output_and_resilient_clock)
{
    fk_card cards[2];
    fk_card_init(&cards[0], "Eurorack", "Eurorack IO", 2, 2, FMT(S32_LE));
    fk_card_init(&cards[1], "Phones", "Headphone DAC", 0, 2, FMT(S32_LE));
    cards[1].ppm = 150.0;
    fk_boot(cards, 2);
    bm_log_set_level((bm_log_level)-1);

    char root[BM_PATH_LEN];
    BM_REQUIRE(bm_test_tmpdir(root, sizeof root, "alsamulti"));
    bm_audio_backend *audio = bm_audio_alsa_create();
    bm_app_config cfg = { audio, NULL, root, NULL };
    bm_app *app = bm_app_create(&cfg);
    BM_REQUIRE(audio && app);

    bm_model *m = malloc(sizeof *m);
    BM_REQUIRE(m != NULL);
    bm_app_get_model(app, m);
    bm_settings set = m->settings;
    free(m);
    set.sample_rate = 48000;
    set.block_frames = 256;
    set.n_devices = 2;
    memset(set.devices, 0, sizeof set.devices);
    bm_strlcpy(set.devices[0].id, "alsa:Eurorack:0", sizeof set.devices[0].id);
    bm_strlcpy(set.devices[1].id, "alsa:Phones:0", sizeof set.devices[1].id);
    bm_strlcpy(set.clock_master, "alsa:Eurorack:0", sizeof set.clock_master);
    BM_REQUIRE(bm_app_set_settings(app, &set) == BM_OK);

    /* Route Master exclusively to the extra output-only DAC (alsa:Phones:0). */
    bm_output_ref mout;
    bm_output_ref_set_lr(&mout, "alsa:Phones:0", 0, 1);
    BM_REQUIRE(bm_app_master_set_outputs(app, &mout, 1) == BM_OK);

    bm_input_ref in = { "alsa:Eurorack:0", 0 };
    uint32_t tid = 0;
    BM_REQUIRE(bm_app_track_add(app, "Mod", 1, &in, &tid) == BM_OK);
    BM_REQUIRE(bm_app_engine_start(app) == BM_OK);

    bm_audio_stream_info info;
    bm_app_engine_state es;
    bm_app_get_stream_info(app, &info);
    bm_app_get_engine_state(app, &es);
    BM_CHECK_EQ_U(info.n_devices, 2);
    BM_CHECK_EQ_U(info.n_in, 2);
    BM_CHECK_EQ_U(info.n_out, 4);
    BM_CHECK_STR(es.active_clock_master, "alsa:Eurorack:0");
    BM_CHECK_EQ_U(es.devices[0].status, BM_DEV_ACTIVE);
    BM_CHECK_EQ_U(es.devices[0].role, BM_DEV_ROLE_MASTER);
    BM_CHECK_EQ_U(es.devices[1].status, BM_DEV_ACTIVE);
    BM_CHECK_EQ_U(es.devices[1].role, BM_DEV_ROLE_EXTRA);
    BM_CHECK_EQ_U(es.devices[1].open_out, 2);
    BM_CHECK(es.devices[1].out_latency_frames > es.devices[0].out_latency_frames);

    /* Wait for live audio from Eurorack input to flow out through Phones DAC. */
    bm_app_event ev[32];
    const uint64_t wait_audio = bm_time_ns() + 2000000000ull;
    while (atomic_load(&cards[1].play_nonzero) < 2000 && bm_time_ns() < wait_audio) {
        while (bm_app_poll(app, ev, 32) > 0) {}
        run_ms(10);
    }
    BM_CHECK(atomic_load(&cards[1].play_nonzero) >= 2000);
    BM_CHECK_EQ_U(atomic_load(&cards[0].play_nonzero), 0);

    /* Unplug Eurorack while stopped -> Phones DAC promoted to fallback master. */
    atomic_store(&cards[0].gone, true);
    const uint64_t wait_failover = bm_time_ns() + 4000000000ull;
    while (bm_time_ns() < wait_failover) {
        while (bm_app_poll(app, ev, 32) > 0) {}
        bm_app_get_engine_state(app, &es);
        if (strcmp(es.active_clock_master, "alsa:Phones:0") == 0) break;
        run_ms(20);
    }
    bm_app_get_engine_state(app, &es);
    BM_CHECK_STR(es.active_clock_master, "alsa:Phones:0");
    BM_CHECK_EQ_U(es.devices[0].status, BM_DEV_OFFLINE);
    BM_CHECK_EQ_U(es.devices[1].status, BM_DEV_ACTIVE);
    BM_CHECK_EQ_U(es.devices[1].role, BM_DEV_ROLE_FALLBACK_MASTER);

    /* Replug Eurorack -> automatically reconnects as preferred clock master. */
    atomic_store(&cards[0].gone, false);
    bm_app_devices_changed(app);
    const uint64_t wait_return = bm_time_ns() + 4000000000ull;
    while (bm_time_ns() < wait_return) {
        while (bm_app_poll(app, ev, 32) > 0) {}
        bm_app_get_engine_state(app, &es);
        if (strcmp(es.active_clock_master, "alsa:Eurorack:0") == 0) break;
        run_ms(20);
    }
    bm_app_get_engine_state(app, &es);
    BM_CHECK_STR(es.active_clock_master, "alsa:Eurorack:0");
    BM_CHECK_EQ_U(es.devices[0].status, BM_DEV_ACTIVE);
    BM_CHECK_EQ_U(es.devices[0].role, BM_DEV_ROLE_MASTER);
    BM_CHECK_EQ_U(es.devices[1].status, BM_DEV_ACTIVE);
    BM_CHECK_EQ_U(es.devices[1].role, BM_DEV_ROLE_EXTRA);

    bm_app_destroy(app);
    audio->vt->destroy(audio);
    BM_CHECK_EQ_I(fk_open_files(&cards[0]), 0);
    BM_CHECK_EQ_I(fk_open_files(&cards[1]), 0);
    bm_test_rmtree(root);
    bm_log_set_level((bm_log_level)-1);
}

BM_TEST_MAIN("alsa-kernel",
             BM_CASE(kernel_enumerate),
             BM_CASE(kernel_formats),
             BM_CASE(kernel_period_rules),
             BM_CASE(kernel_errors_recovered),
             BM_CASE(kernel_unplug_at_every_call),
             BM_CASE(kernel_error_storm),
             BM_CASE(kernel_playback_master_wakeups),
             BM_CASE(kernel_setup_errors),
             BM_CASE(kernel_take_while_cards_go),
             BM_CASE(kernel_shutdown_while_master_gone),
             BM_CASE(kernel_multi_output_and_resilient_clock))
