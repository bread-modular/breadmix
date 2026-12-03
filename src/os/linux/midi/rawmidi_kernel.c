/*
 * rawmidi_kernel.c - the ALSA kernel interface for raw MIDI input, without
 * alsa-lib: the control device describes a card's MIDI devices, the node
 * /dev/snd/midiC<card>D<device> delivers the bytes.
 */
#define _GNU_SOURCE   /* O_CLOEXEC, pipe2 */

#include "rawmidi.h"

#include "breadmix/bm_util.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include <sound/asound.h>

/* Bytes the kernel keeps for a late MIDI thread.  DIN speed is 3 kB/s; USB
 * controllers can be much faster for a moment.  The driver's default is
 * 4 KiB. */
#define INPUT_BUFFER (64u * 1024u)

static int open_control(int card)
{
    char path[64];
    snprintf(path, sizeof path, "/dev/snd/controlC%d", card);
    return open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
}

/* Kernel strings are unsigned char and not always terminated; a longer one
 * is cut. */
static void kstr(char *dst, size_t dstlen, const unsigned char *src, size_t srclen)
{
    size_t n = 0;
    while (n < srclen && n + 1 < dstlen && src[n]) n++;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static bool k_describe(void *user, int card, int device, rawmidi_desc *out)
{
    (void)user;
    memset(out, 0, sizeof *out);
    const int ctl = open_control(card);
    if (ctl < 0) return false;

    struct snd_ctl_card_info ci;
    struct snd_rawmidi_info ri;
    memset(&ci, 0, sizeof ci);
    memset(&ri, 0, sizeof ri);
    ri.device = (unsigned)device;
    ri.stream = SNDRV_RAWMIDI_STREAM_INPUT;
    bool ok = ioctl(ctl, SNDRV_CTL_IOCTL_CARD_INFO, &ci) == 0;
    if (ok) {
        kstr(out->card_id, sizeof out->card_id, ci.id, sizeof ci.id);
        /* ENOENT: the device exists and has no input. */
        if (ioctl(ctl, SNDRV_CTL_IOCTL_RAWMIDI_INFO, &ri) == 0)
            out->n_sub = ri.subdevices_count > RAWMIDI_MAX_SUBDEVICES
                             ? RAWMIDI_MAX_SUBDEVICES : (int)ri.subdevices_count;
        else if (errno != ENOENT)
            ok = false;
    }
    for (int s = 0; ok && s < out->n_sub; s++) {
        struct snd_rawmidi_info si;
        memset(&si, 0, sizeof si);
        si.device = (unsigned)device;
        si.subdevice = (unsigned)s;
        si.stream = SNDRV_RAWMIDI_STREAM_INPUT;
        if (ioctl(ctl, SNDRV_CTL_IOCTL_RAWMIDI_INFO, &si) != 0) si = ri;
#ifdef SNDRV_RAWMIDI_INFO_STREAM_INACTIVE
        /* A MIDI 2.0 device shows 16 sockets, most of them without a cable. */
        if (out->n_sub > 1 && (si.flags & SNDRV_RAWMIDI_INFO_STREAM_INACTIVE)) continue;
#endif
        /* A box with several sockets has a name for each ("MIDISPORT MIDI
         * 2"); with one socket the device's own name is the better one. */
        if (out->n_sub > 1 && si.subname[0])
            kstr(out->name[s], sizeof out->name[s], si.subname, sizeof si.subname);
        else if (si.name[0])
            kstr(out->name[s], sizeof out->name[s], si.name, sizeof si.name);
        else
            kstr(out->name[s], sizeof out->name[s], ci.name, sizeof ci.name);
    }
    close(ctl);
    return ok;
}

static int k_open_input(void *user, int card, int device, int sub)
{
    (void)user;
    /* Which subdevice open() gets is chosen through the control device, by
     * this thread, which has to keep it open until then. */
    const int ctl = open_control(card);
    if (ctl >= 0) (void)ioctl(ctl, SNDRV_CTL_IOCTL_RAWMIDI_PREFER_SUBDEVICE, &sub);

    char path[64];
    snprintf(path, sizeof path, "/dev/snd/midiC%dD%d", card, device);
    /* O_NONBLOCK: without it open() waits until the other program that has
     * the device closes it. */
    const int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    const int err = errno;
    if (ctl >= 0) close(ctl);
    if (fd < 0) return -(err == EAGAIN ? EBUSY : err);

    struct snd_rawmidi_info info;
    memset(&info, 0, sizeof info);
    info.stream = SNDRV_RAWMIDI_STREAM_INPUT;
    if (ioctl(fd, SNDRV_RAWMIDI_IOCTL_INFO, &info) == 0 && info.subdevice != (unsigned)sub) {
        /* The one asked for is taken and the kernel gave us another. */
        close(fd);
        return -EBUSY;
    }
    struct snd_rawmidi_params p;
    memset(&p, 0, sizeof p);
    p.stream = SNDRV_RAWMIDI_STREAM_INPUT;
    p.buffer_size = INPUT_BUFFER;
    p.avail_min = 1;
    p.no_active_sensing = 1;
    (void)ioctl(fd, SNDRV_RAWMIDI_IOCTL_PARAMS, &p);   /* refused: the default buffer stays */
    return fd;
}

static uint64_t k_overruns(void *user, int fd)
{
    (void)user;
    struct snd_rawmidi_status st;
    memset(&st, 0, sizeof st);
    st.stream = SNDRV_RAWMIDI_STREAM_INPUT;
    return ioctl(fd, SNDRV_RAWMIDI_IOCTL_STATUS, &st) == 0 ? st.xruns : 0;
}

const rawmidi_kernel rawmidi_linux = {
    "/dev/snd", NULL, k_describe, k_open_input, k_overruns, 50, 2000,
};
