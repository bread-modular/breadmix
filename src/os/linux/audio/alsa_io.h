/*
 * alsa_io.h - the PCM operations the ALSA backend needs, as a table.
 *
 * Private to src/os/linux/audio/ (phase a).
 *
 *   alsa_kernel.c   the real thing: ioctls on /dev/snd/controlC* and
 *                   /dev/snd/pcmC*D*, straight from <sound/asound.h>.
 *   tests/os/linux/test_alsa_sim.c
 *                   simulated cards with clocks of their own, which can be
 *                   busy, xrun and be unplugged: the backend's threads,
 *                   recovery and multi-card path tested without hardware.
 *
 * alsa_backend.c is written against this table only and includes no OS
 * header.  Everything is in frames and bm_err codes; the three results a
 * realtime thread has to tell apart have codes of their own below.
 */
#ifndef BREADMIX_OS_LINUX_ALSA_IO_H
#define BREADMIX_OS_LINUX_ALSA_IO_H

#include "breadmix/bm_audio_backend.h"

#include "pcm_convert.h"

enum { ALSA_CAPTURE = 0, ALSA_PLAYBACK = 1 };

/* Results of the realtime calls (wait / read / write / start ...). */
enum {
    ALSA_XRUN = -1001,   /* overrun / underrun / suspended: recover with */
                         /* drop + prepare + start                       */
    ALSA_GONE = -1002    /* unplugged or otherwise dead: close and reopen */
};

/* One PCM device of one card, as listed. */
typedef struct alsa_dev_desc {
    char id[BM_ID_LEN];        /* "alsa:<card id>:<device>" */
    char name[BM_NAME_LEN];
    bool has_capture;
    bool has_playback;
} alsa_dev_desc;

/* What an open stream can do. */
typedef struct alsa_caps {
    uint32_t ch_min, ch_max;
    uint32_t rates[BM_MAX_RATES];   /* of the usual ones, ascending */
    uint32_t n_rates;
    uint32_t formats;               /* bit n = bm_pcm_format n is offered */
} alsa_caps;

/* Hardware parameters: asked for, and as set. */
typedef struct alsa_hw {
    uint32_t      rate;         /* in: exact */
    uint32_t      channels;     /* in: exact */
    uint32_t      period;       /* in: wanted wake-up size; out: the card's period */
    uint32_t      buffer_min;   /* in: the buffer must hold this many frames */
    uint32_t      buffer;       /* out: frames */
    bm_pcm_format format;       /* out: the best format the card offers */
    uint32_t      wake_frames;  /* in: wait() returns when this many frames */
                                /* can be read / written (avail_min)       */
    uint32_t      queue_frames; /* in, a playback stream that is the clock: */
                                /* when not 0, wait() returns when no more  */
                                /* than this is queued, however deep the    */
                                /* buffer (out: wake_frames = buffer - it)  */
} alsa_hw;

typedef struct alsa_status {
    uint64_t avail;        /* frames that can be read / written now */
    uint64_t tstamp_ns;    /* bm_time_ns() clock: when `avail` was true; */
                           /* 0 = the driver gave no time stamp          */
} alsa_status;

typedef struct alsa_pcm alsa_pcm;   /* one open stream; defined by the implementation */

typedef struct alsa_io {
    void *ctx;

    /* ---- control thread (may block) ---- */

    /* Fills up to max entries; returns the number of devices (may exceed
     * max) or a negative bm_err. */
    int (*list)(void *ctx, alsa_dev_desc *out, int max);

    /* BM_ERR_BUSY, BM_ERR_NOT_FOUND, BM_ERR_ACCESS, BM_ERR_IO.  The id is
     * looked up afresh each time (a re-plugged card may have a new
     * number). */
    int (*open)(void *ctx, const char *id, int stream, alsa_pcm **out);
    void (*close)(alsa_pcm *p);

    int (*caps)(alsa_pcm *p, alsa_caps *out);

    /* Sets hardware and software parameters.  The stream never starts or
     * stops by itself except on an xrun.  BM_ERR_UNSUPPORTED when the card
     * refuses rate, channels or buffer size. */
    int (*setup)(alsa_pcm *p, alsa_hw *hw);

    /* Makes `play` start and stop together with `cap` (same card).  A
     * failure is not fatal: the backend then starts them one after the
     * other. */
    int (*link)(alsa_pcm *cap, alsa_pcm *play);

    /* ---- any thread that owns the stream; the realtime threads use these.
     * 0 or a count on success, else ALSA_XRUN / ALSA_GONE. ---- */

    int (*prepare)(alsa_pcm *p);
    int (*start)(alsa_pcm *p);
    int (*drop)(alsa_pcm *p);

    /* Waits until wake_frames can be transferred, the stream fails, or the
     * time is up.  1 = look at it now (ready or failed: the transfer will
     * tell), 0 = timeout, ALSA_GONE. */
    int (*wait)(alsa_pcm *p, int timeout_ms);

    /* Never block.  Return the frames transferred, 0..frames. */
    long (*read)(alsa_pcm *p, void *buf, uint32_t frames);
    long (*write)(alsa_pcm *p, const void *buf, uint32_t frames);

    int (*status)(alsa_pcm *p, alsa_status *out);
} alsa_io;

/* The kernel implementation. */
const alsa_io *bm_alsa_kernel_io(void);

/* The backend on any implementation (bm_audio_alsa_create uses the
 * kernel's).  `io` must outlive the backend. */
bm_audio_backend *bm_audio_alsa_create_io(const alsa_io *io);

#endif /* BREADMIX_OS_LINUX_ALSA_IO_H */
