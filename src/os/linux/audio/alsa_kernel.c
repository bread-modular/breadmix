/*
 * alsa_kernel.c - the ALSA kernel interface, without alsa-lib.
 *
 * Everything here is an open / ioctl / poll on a device node, with the
 * structures of <sound/asound.h> (the kernel's UAPI header):
 *
 *   /dev/snd/controlC<n>     which cards and PCM devices exist
 *   /dev/snd/pcmC<n>D<d>c|p  one capture / playback stream
 *
 * What alsa-lib would do for us and we do ourselves:
 *
 *   - "any" hardware parameters are all mask bits set and every interval
 *     0..UINT_MAX; HW_REFINE narrows them, HW_PARAMS narrows and then picks
 *     (first access, first format, lowest rate, smallest period, LARGEST
 *     buffer of what is left);
 *   - the stream is opened O_NONBLOCK: a device whose substreams are all
 *     taken (PipeWire) then fails at once with EBUSY instead of waiting,
 *     and reads / writes never block; poll() is the only place we wait;
 *   - frames move with READI_FRAMES / WRITEI_FRAMES (every driver has
 *     them; mmap is optional for a driver and buys nothing at one transfer
 *     per period);
 *   - the stream neither starts nor silences by itself: start threshold =
 *     the boundary; it stops on an xrun: stop threshold = the buffer size;
 *   - time stamps are CLOCK_MONOTONIC, the clock of bm_time_ns().
 *
 * Notes on the ioctls: docs/notes/a-alsa.md.
 */
#define _GNU_SOURCE

#include "alsa_io.h"

#include "breadmix/bm_util.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include <sound/asound.h>

#define MAX_CARDS 32

/* ------------------------------------------------------------------------
 * The system calls (alsa_sys in alsa_io.h): the kernel's, unless a test has
 * put a kernel of its own there.
 * --------------------------------------------------------------------- */

static int real_open(const char *path, int flags)
{
    return open(path, flags);
}

static int real_close(int fd)
{
    return close(fd);
}

static int real_ioctl(int fd, unsigned long req, void *arg)
{
    return ioctl(fd, req, arg);
}

static int real_poll(int fd, short events, int timeout_ms, short *revents)
{
    struct pollfd pfd;
    pfd.fd = fd;
    pfd.events = events;
    pfd.revents = 0;
    int r = poll(&pfd, 1, timeout_ms);
    *revents = pfd.revents;
    return r;
}

static long real_read(int fd, void *buf, size_t bytes)
{
    return (long)read(fd, buf, bytes);
}

static const alsa_sys k_real_sys = { real_open, real_close, real_ioctl, real_poll, real_read };
static const alsa_sys *g_sys = &k_real_sys;

void bm_alsa_kernel_set_sys(const alsa_sys *sys)
{
    g_sys = sys ? sys : &k_real_sys;
}

struct alsa_pcm {
    int fd;
    int stream;
};

/* The four formats, best first, with their kernel numbers. */
static const struct {
    bm_pcm_format fmt;
    int           snd;
} k_formats[] = {
    { BM_PCM_S32_LE, SNDRV_PCM_FORMAT_S32_LE },
    { BM_PCM_S24_LE, SNDRV_PCM_FORMAT_S24_LE },
    { BM_PCM_S24_3LE, SNDRV_PCM_FORMAT_S24_3LE },
    { BM_PCM_S16_LE, SNDRV_PCM_FORMAT_S16_LE },
};

static const uint32_t k_rates[] = { 32000, 44100, 48000, 88200, 96000, 176400, 192000 };

static int err_from_errno(int e)
{
    switch (e) {
    case EBUSY:
    case EAGAIN:  return BM_ERR_BUSY;
    case ENOENT:
    case ENODEV:
    case ENXIO:   return BM_ERR_NOT_FOUND;
    case EACCES:
    case EPERM:   return BM_ERR_ACCESS;
    case ENOMEM:  return BM_ERR_NOMEM;
    case EINVAL:  return BM_ERR_UNSUPPORTED;
    default:      return BM_ERR_IO;
    }
}

/* What a failed realtime call means for the stream. */
static int rt_from_errno(int e)
{
    switch (e) {
    case EPIPE:      /* xrun */
    case ESTRPIPE:   /* suspended */
    case EBADFD:     /* stopped (a linked stream's xrun, a drop) */
    case EIO:
        return ALSA_XRUN;
    default:         /* ENODEV after an unplug, and anything unexpected */
        return ALSA_GONE;
    }
}

/* ------------------------------------------------------------------------
 * Cards and devices
 * --------------------------------------------------------------------- */

static int open_control(int card)
{
    char path[40];
    snprintf(path, sizeof path, "/dev/snd/controlC%d", card);
    return g_sys->open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
}

static void copy_text(char *dst, size_t dstlen, const unsigned char *src, size_t srclen)
{
    size_t n = 0;
    while (n < srclen && n + 1 < dstlen && src[n]) {
        dst[n] = (char)src[n];
        n++;
    }
    dst[n] = '\0';
}

static bool pcm_exists(int ctl, int device, int stream, struct snd_pcm_info *info)
{
    memset(info, 0, sizeof *info);
    info->device = (unsigned)device;
    info->subdevice = 0;
    info->stream = stream;
    return g_sys->ioctl(ctl, SNDRV_CTL_IOCTL_PCM_INFO, info) == 0;
}

/* A small text file as a string; false when it cannot be read. */
static bool read_text(const char *path, char *buf, size_t len)
{
    int fd = g_sys->open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    size_t n = 0;
    for (;;) {
        long k = g_sys->read(fd, buf + n, len - 1 - n);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) break;
        n += (size_t)k;
        if (n == len - 1) break;
    }
    g_sys->close(fd);
    buf[n] = '\0';
    return n > 0;
}

/* The id of a card whose control device we may not open: /proc/asound says. */
static bool forbidden_card_id(int card, char *id, size_t len)
{
    char path[48];
    snprintf(path, sizeof path, "/proc/asound/card%d/id", card);
    if (!read_text(path, id, len)) return false;
    id[strcspn(id, "\r\n")] = '\0';
    return id[0] != '\0';
}

/*
 * A card this user has no permission for (not in the group `audio`, and no
 * session at the machine that logind gave the devices to: a login over
 * ssh, a service).  Its control device cannot be asked, but /proc/asound
 * is readable by everybody, so the card is listed all the same, marked:
 * "no sound card found" would send the user looking for a missing driver.
 * /proc/asound/pcm has one line per device:
 *     01-00: ALC287 Analog : ALC287 Analog : playback 1 : capture 1
 */
static int list_forbidden(int card, alsa_dev_desc *out, int max, int n)
{
    static atomic_uint warned;
    char card_id[20];
    if (!forbidden_card_id(card, card_id, sizeof card_id)) return 0;
    if (!(atomic_fetch_or(&warned, 1u << card) & (1u << card)))
        bm_log(BM_LOG_WARN,
               "alsa: no permission to open the sound card \"%s\" (/dev/snd/controlC%d): the user "
               "has to be in the group \"audio\" or logged in at the machine itself",
               card_id, card);

    char *text = malloc(8192);
    if (!text) return 0;
    int found = 0;
    if (read_text("/proc/asound/pcm", text, 8192)) {
        for (char *line = text; line && *line;) {
            char *next = strchr(line, '\n');
            if (next) *next++ = '\0';
            int c = -1, dev = -1, used = 0;
            if (sscanf(line, "%d-%d:%n", &c, &dev, &used) == 2 && c == card && used > 0) {
                /* the second field is the device's name */
                char name[40] = "";
                const char *f = strchr(line + used, ':');
                if (f) {
                    f++;
                    while (*f == ' ') f++;
                    size_t len = strcspn(f, ":");
                    while (len && f[len - 1] == ' ') len--;
                    if (len >= sizeof name) len = sizeof name - 1;
                    memcpy(name, f, len);
                    name[len] = '\0';
                }
                if (n + found < max) {
                    alsa_dev_desc *d = &out[n + found];
                    memset(d, 0, sizeof *d);
                    snprintf(d->id, sizeof d->id, "alsa:%s:%d", card_id, dev);
                    char full[96];
                    snprintf(full, sizeof full, "%s: %s", card_id, name);
                    bm_strlcpy(d->name, full, sizeof d->name);
                    d->has_capture = strstr(line + used, ": capture") != NULL;
                    d->has_playback = strstr(line + used, ": playback") != NULL;
                    d->forbidden = true;
                }
                found++;
            }
            line = next;
        }
    }
    free(text);
    return found;
}

static int kernel_list(void *ctx, alsa_dev_desc *out, int max)
{
    (void)ctx;
    int n = 0;
    for (int card = 0; card < MAX_CARDS; card++) {
        int ctl = open_control(card);
        if (ctl < 0) {
            if (errno == EACCES || errno == EPERM) n += list_forbidden(card, out, max, n);
            continue;
        }
        struct snd_ctl_card_info ci;
        memset(&ci, 0, sizeof ci);
        if (g_sys->ioctl(ctl, SNDRV_CTL_IOCTL_CARD_INFO, &ci) != 0) {
            g_sys->close(ctl);
            continue;
        }
        char card_id[20], card_name[40];
        copy_text(card_id, sizeof card_id, ci.id, sizeof ci.id);
        copy_text(card_name, sizeof card_name, ci.name, sizeof ci.name);

        for (int dev = -1;;) {
            if (g_sys->ioctl(ctl, SNDRV_CTL_IOCTL_PCM_NEXT_DEVICE, &dev) != 0 || dev < 0) break;
            struct snd_pcm_info pi_c, pi_p;
            const bool cap = pcm_exists(ctl, dev, SNDRV_PCM_STREAM_CAPTURE, &pi_c);
            const bool play = pcm_exists(ctl, dev, SNDRV_PCM_STREAM_PLAYBACK, &pi_p);
            if (!cap && !play) continue;
            if (n < max) {
                alsa_dev_desc *d = &out[n];
                memset(d, 0, sizeof *d);
                snprintf(d->id, sizeof d->id, "alsa:%s:%d", card_id, dev);
                char pcm_name[40];
                const struct snd_pcm_info *pi = cap ? &pi_c : &pi_p;
                copy_text(pcm_name, sizeof pcm_name, pi->name, sizeof pi->name);
                char full[96];
                snprintf(full, sizeof full, "%s: %s", card_name, pcm_name);
                bm_strlcpy(d->name, full, sizeof d->name);
                d->has_capture = cap;
                d->has_playback = play;
            }
            n++;
        }
        g_sys->close(ctl);
    }
    return n;
}

/* "alsa:<card id>:<device>" -> card number (looked up now) and device. */
static int resolve_id(const char *id, int *card_out, int *dev_out)
{
    if (strncmp(id, "alsa:", 5) != 0) return BM_ERR_NOT_FOUND;
    const char *card_id = id + 5;
    const char *colon = strrchr(card_id, ':');
    if (!colon || colon == card_id || colon[1] == '\0') return BM_ERR_NOT_FOUND;
    char *end = NULL;
    long dev = strtol(colon + 1, &end, 10);
    if (*end != '\0' || dev < 0 || dev > 255) return BM_ERR_NOT_FOUND;
    const size_t len = (size_t)(colon - card_id);

    int rc = BM_ERR_NOT_FOUND;
    for (int card = 0; card < MAX_CARDS; card++) {
        int ctl = open_control(card);
        if (ctl < 0) {
            /* not ours to ask: is it the card that is meant? */
            char cid[20];
            if ((errno == EACCES || errno == EPERM) && forbidden_card_id(card, cid, sizeof cid) &&
                strlen(cid) == len && memcmp(cid, card_id, len) == 0)
                return BM_ERR_ACCESS;
            continue;
        }
        struct snd_ctl_card_info ci;
        memset(&ci, 0, sizeof ci);
        bool match = false;
        if (g_sys->ioctl(ctl, SNDRV_CTL_IOCTL_CARD_INFO, &ci) == 0) {
            char cid[20];
            copy_text(cid, sizeof cid, ci.id, sizeof ci.id);
            match = strlen(cid) == len && memcmp(cid, card_id, len) == 0;
        }
        g_sys->close(ctl);
        if (match) {
            *card_out = card;
            *dev_out = (int)dev;
            return BM_OK;
        }
    }
    return rc;
}

static int kernel_open(void *ctx, const char *id, int stream, alsa_pcm **out)
{
    (void)ctx;
    int card, dev;
    int rc = resolve_id(id, &card, &dev);
    if (rc != BM_OK) return rc;

    char path[48];
    snprintf(path, sizeof path, "/dev/snd/pcmC%dD%d%c", card, dev,
             stream == ALSA_CAPTURE ? 'c' : 'p');
    int fd = g_sys->open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return err_from_errno(errno);

    /* Tell the kernel which version of the interface we speak (it then
     * uses the current layouts), and that time stamps are monotonic. */
    int ver = SNDRV_PCM_VERSION;
    (void)g_sys->ioctl(fd, SNDRV_PCM_IOCTL_USER_PVERSION, &ver);
    int tt = SNDRV_PCM_TSTAMP_TYPE_MONOTONIC;
    (void)g_sys->ioctl(fd, SNDRV_PCM_IOCTL_TTSTAMP, &tt);

    alsa_pcm *p = calloc(1, sizeof *p);
    if (!p) {
        g_sys->close(fd);
        return BM_ERR_NOMEM;
    }
    p->fd = fd;
    p->stream = stream;
    *out = p;
    return BM_OK;
}

static void kernel_close(alsa_pcm *p)
{
    if (!p) return;
    g_sys->close(p->fd);
    free(p);
}

/* ------------------------------------------------------------------------
 * Hardware parameters
 * --------------------------------------------------------------------- */

static struct snd_mask *hw_mask(struct snd_pcm_hw_params *p, int param)
{
    return &p->masks[param - SNDRV_PCM_HW_PARAM_FIRST_MASK];
}

static struct snd_interval *hw_interval(struct snd_pcm_hw_params *p, int param)
{
    return &p->intervals[param - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL];
}

/* Every configuration: what the kernel narrows down from. */
static void hw_any(struct snd_pcm_hw_params *p)
{
    memset(p, 0, sizeof *p);
    for (int k = SNDRV_PCM_HW_PARAM_FIRST_MASK; k <= SNDRV_PCM_HW_PARAM_LAST_MASK; k++)
        memset(hw_mask(p, k)->bits, 0xFF, sizeof hw_mask(p, k)->bits);
    for (int k = SNDRV_PCM_HW_PARAM_FIRST_INTERVAL; k <= SNDRV_PCM_HW_PARAM_LAST_INTERVAL; k++) {
        hw_interval(p, k)->min = 0;
        hw_interval(p, k)->max = UINT_MAX;
    }
    p->rmask = ~0u;
    p->info = ~0u;
}

static void hw_set_mask(struct snd_pcm_hw_params *p, int param, unsigned value)
{
    struct snd_mask *m = hw_mask(p, param);
    memset(m->bits, 0, sizeof m->bits);
    m->bits[value >> 5] = 1u << (value & 31u);
}

static bool hw_mask_has(struct snd_pcm_hw_params *p, int param, unsigned value)
{
    return (hw_mask(p, param)->bits[value >> 5] >> (value & 31u)) & 1u;
}

static void hw_set_range(struct snd_pcm_hw_params *p, int param, unsigned lo, unsigned hi)
{
    struct snd_interval *i = hw_interval(p, param);
    memset(i, 0, sizeof *i);
    i->min = lo;
    i->max = hi;
    i->integer = 1;
}

static int hw_refine(int fd, struct snd_pcm_hw_params *p)
{
    p->rmask = ~0u;
    return g_sys->ioctl(fd, SNDRV_PCM_IOCTL_HW_REFINE, p) == 0 ? 0 : -errno;
}

static void hw_base(struct snd_pcm_hw_params *p)
{
    hw_any(p);
    hw_set_mask(p, SNDRV_PCM_HW_PARAM_ACCESS, SNDRV_PCM_ACCESS_RW_INTERLEAVED);
}

static int kernel_caps(alsa_pcm *pcm, alsa_caps *out)
{
    memset(out, 0, sizeof *out);
    struct snd_pcm_hw_params p;
    hw_base(&p);
    int rc = hw_refine(pcm->fd, &p);
    if (rc != 0) return err_from_errno(-rc);

    const struct snd_interval *ch = hw_interval(&p, SNDRV_PCM_HW_PARAM_CHANNELS);
    out->ch_min = ch->min + (ch->openmin ? 1u : 0u);
    out->ch_max = ch->max - (ch->openmax ? 1u : 0u);
    for (size_t i = 0; i < BM_ARRAY_LEN(k_formats); i++)
        if (hw_mask_has(&p, SNDRV_PCM_HW_PARAM_FORMAT, (unsigned)k_formats[i].snd))
            out->formats |= 1u << k_formats[i].fmt;

    /* a rate is offered if the space is not empty with the rate fixed and a
     * format we can convert */
    for (size_t r = 0; r < BM_ARRAY_LEN(k_rates) && out->n_rates < BM_MAX_RATES; r++) {
        bool ok = false;
        for (size_t i = 0; i < BM_ARRAY_LEN(k_formats) && !ok; i++) {
            if (!(out->formats & (1u << k_formats[i].fmt))) continue;
            hw_base(&p);
            hw_set_mask(&p, SNDRV_PCM_HW_PARAM_FORMAT, (unsigned)k_formats[i].snd);
            hw_set_range(&p, SNDRV_PCM_HW_PARAM_RATE, k_rates[r], k_rates[r]);
            ok = hw_refine(pcm->fd, &p) == 0;
        }
        if (ok) out->rates[out->n_rates++] = k_rates[r];
    }
    return out->formats ? BM_OK : BM_ERR_UNSUPPORTED;
}

/* The fixed part of a request. */
static void hw_request(struct snd_pcm_hw_params *p, int snd_format, const alsa_hw *hw)
{
    hw_base(p);
    hw_set_mask(p, SNDRV_PCM_HW_PARAM_FORMAT, (unsigned)snd_format);
    hw_set_range(p, SNDRV_PCM_HW_PARAM_CHANNELS, hw->channels, hw->channels);
    hw_set_range(p, SNDRV_PCM_HW_PARAM_RATE, hw->rate, hw->rate);
    /* a deep buffer costs no latency (we transfer as soon as a period is
     * there) and is the time a late thread has before the card overruns */
    unsigned hi = 16u * hw->period;
    if (hi < hw->buffer_min) hi = hw->buffer_min;
    hw_set_range(p, SNDRV_PCM_HW_PARAM_BUFFER_SIZE, hw->buffer_min, hi);
}

static int hw_commit(int fd, struct snd_pcm_hw_params *p)
{
    p->rmask = ~0u;
    return g_sys->ioctl(fd, SNDRV_PCM_IOCTL_HW_PARAMS, p) == 0 ? 0 : -errno;
}

/* Tries one format; the period exactly as wanted, else the largest the
 * card has below it, else whatever it picks. */
static int hw_try_format(int fd, int snd_format, const alsa_hw *hw, struct snd_pcm_hw_params *p)
{
    /* 1: period = the block */
    hw_request(p, snd_format, hw);
    hw_set_range(p, SNDRV_PCM_HW_PARAM_PERIOD_SIZE, hw->period, hw->period);
    int rc = hw_commit(fd, p);
    if (rc == 0) return 0;
    if (rc != -EINVAL) return rc;

    /* 2: the largest period not above the block */
    unsigned lo = hw->period / 8u;
    if (lo < 16u) lo = 16u;
    if (lo < hw->period) {
        hw_request(p, snd_format, hw);
        hw_set_range(p, SNDRV_PCM_HW_PARAM_PERIOD_SIZE, lo, hw->period);
        if (hw_refine(fd, p) == 0) {
            const struct snd_interval *pi = hw_interval(p, SNDRV_PCM_HW_PARAM_PERIOD_SIZE);
            const unsigned best = pi->max - (pi->openmax ? 1u : 0u);
            hw_request(p, snd_format, hw);
            hw_set_range(p, SNDRV_PCM_HW_PARAM_PERIOD_SIZE, best, best);
            if (hw_commit(fd, p) == 0) return 0;
            hw_request(p, snd_format, hw);
            hw_set_range(p, SNDRV_PCM_HW_PARAM_PERIOD_SIZE, lo, hw->period);
            if (hw_commit(fd, p) == 0) return 0;
        }
    }

    /* 3: any period */
    hw_request(p, snd_format, hw);
    return hw_commit(fd, p);
}

static int kernel_setup(alsa_pcm *pcm, alsa_hw *hw)
{
    if (hw->channels == 0 || hw->rate == 0 || hw->period == 0) return BM_ERR_INVALID;

    struct snd_pcm_hw_params p;
    int rc = -EINVAL;
    size_t f = 0;
    for (; f < BM_ARRAY_LEN(k_formats); f++) {
        if (hw->formats && !(hw->formats & (1u << k_formats[f].fmt))) continue;
        rc = hw_try_format(pcm->fd, k_formats[f].snd, hw, &p);
        if (rc == 0) break;
        if (rc != -EINVAL) return err_from_errno(-rc);
    }
    if (rc != 0) return BM_ERR_UNSUPPORTED;

    const unsigned period = hw_interval(&p, SNDRV_PCM_HW_PARAM_PERIOD_SIZE)->min;
    const unsigned buffer = hw_interval(&p, SNDRV_PCM_HW_PARAM_BUFFER_SIZE)->min;
    const unsigned rate = hw_interval(&p, SNDRV_PCM_HW_PARAM_RATE)->min;
    if (rate != hw->rate || buffer < hw->buffer_min || period == 0) {
        (void)g_sys->ioctl(pcm->fd, SNDRV_PCM_IOCTL_HW_FREE, NULL);
        return BM_ERR_UNSUPPORTED;
    }

    /* Software parameters.  The first call only tells us the boundary (the
     * value at which the kernel's frame pointers wrap), which is what
     * "never" means for the start threshold. */
    if (hw->queue_frames && hw->queue_frames < buffer)
        hw->wake_frames = buffer - hw->queue_frames;
    struct snd_pcm_sw_params sw;
    memset(&sw, 0, sizeof sw);
    sw.proto = SNDRV_PCM_VERSION;
    sw.tstamp_mode = SNDRV_PCM_TSTAMP_ENABLE;
    sw.tstamp_type = SNDRV_PCM_TSTAMP_TYPE_MONOTONIC;
    sw.period_step = 1;
    sw.avail_min = hw->wake_frames ? hw->wake_frames : period;
    sw.start_threshold = LONG_MAX;
    sw.stop_threshold = buffer;
    sw.silence_threshold = 0;
    sw.silence_size = 0;
    if (g_sys->ioctl(pcm->fd, SNDRV_PCM_IOCTL_SW_PARAMS, &sw) != 0) return err_from_errno(errno);
    if (sw.boundary != 0) {
        sw.start_threshold = sw.boundary;
        if (g_sys->ioctl(pcm->fd, SNDRV_PCM_IOCTL_SW_PARAMS, &sw) != 0) return err_from_errno(errno);
    }

    hw->period = period;
    hw->buffer = buffer;
    hw->format = k_formats[f].fmt;
    return BM_OK;
}

static int kernel_link(alsa_pcm *cap, alsa_pcm *play)
{
    /* this ioctl's argument is the other stream's descriptor itself */
    return g_sys->ioctl(cap->fd, SNDRV_PCM_IOCTL_LINK, (void *)(intptr_t)play->fd) == 0
               ? BM_OK
               : err_from_errno(errno);
}

/* ------------------------------------------------------------------------
 * The running stream
 * --------------------------------------------------------------------- */

static int simple_ioctl(alsa_pcm *p, unsigned long req)
{
    for (;;) {
        if (g_sys->ioctl(p->fd, req, NULL) == 0) return 0;
        if (errno != EINTR) return rt_from_errno(errno);
    }
}

static int kernel_prepare(alsa_pcm *p)
{
    return simple_ioctl(p, SNDRV_PCM_IOCTL_PREPARE);
}

static int kernel_start(alsa_pcm *p)
{
    return simple_ioctl(p, SNDRV_PCM_IOCTL_START);
}

static int kernel_drop(alsa_pcm *p)
{
    return simple_ioctl(p, SNDRV_PCM_IOCTL_DROP);
}

static int kernel_wait(alsa_pcm *p, int timeout_ms)
{
    short revents = 0;
    int r = g_sys->poll(p->fd, p->stream == ALSA_CAPTURE ? POLLIN : POLLOUT, timeout_ms, &revents);
    if (r == 0) return 0;
    /* a signal: not a timeout (five of those in a row mean a stalled card);
     * the status that follows says whether there is a block */
    if (r < 0) return errno == EINTR ? 1 : ALSA_GONE;
    if (revents & POLLNVAL) return ALSA_GONE;
    /* POLLERR too: the stream is in xrun or was unplugged, and the
     * transfer that follows says which */
    return 1;
}

static long kernel_xfer(alsa_pcm *p, unsigned long req, void *buf, uint32_t frames)
{
    for (;;) {
        struct snd_xferi x;
        x.result = 0;
        x.buf = buf;
        x.frames = frames;
        if (g_sys->ioctl(p->fd, req, &x) == 0) return (long)x.result;
        if (errno == EAGAIN) return 0;
        if (errno != EINTR) return rt_from_errno(errno);
    }
}

static long kernel_read(alsa_pcm *p, void *buf, uint32_t frames)
{
    return kernel_xfer(p, SNDRV_PCM_IOCTL_READI_FRAMES, buf, frames);
}

static long kernel_write(alsa_pcm *p, const void *buf, uint32_t frames)
{
    /* the ioctl takes a void *; the kernel only reads from it */
    union {
        const void *c;
        void       *v;
    } u;
    u.c = buf;
    return kernel_xfer(p, SNDRV_PCM_IOCTL_WRITEI_FRAMES, u.v, frames);
}

static int kernel_status(alsa_pcm *p, alsa_status *out)
{
    struct snd_pcm_status st;
    memset(&st, 0, sizeof st);
    if (g_sys->ioctl(p->fd, SNDRV_PCM_IOCTL_STATUS, &st) != 0) return rt_from_errno(errno);
    switch (st.state) {
    case SNDRV_PCM_STATE_RUNNING:
    case SNDRV_PCM_STATE_PREPARED:
        break;
    case SNDRV_PCM_STATE_DISCONNECTED:
        return ALSA_GONE;
    default:
        return ALSA_XRUN;
    }
    out->avail = (uint64_t)st.avail;
    out->tstamp_ns = (uint64_t)st.tstamp.tv_sec * 1000000000ull + (uint64_t)st.tstamp.tv_nsec;
    return 0;
}

static const alsa_io k_kernel_io = {
    NULL,
    kernel_list,
    kernel_open,
    kernel_close,
    kernel_caps,
    kernel_setup,
    kernel_link,
    kernel_prepare,
    kernel_start,
    kernel_drop,
    kernel_wait,
    kernel_read,
    kernel_write,
    kernel_status,
};

const alsa_io *bm_alsa_kernel_io(void)
{
    return &k_kernel_io;
}
