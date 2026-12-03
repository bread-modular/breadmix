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
    bool forbidden;            /* this user may not open the card's devices */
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
    uint32_t      formats;      /* in: bit n = bm_pcm_format n may be chosen; */
                                /* 0 = any (the hardware tests narrow it)    */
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

/*
 * How the audio thread kept time since start(): for the hardware tests and
 * the backend's own report (logged when the stream stops, and every few
 * minutes at debug level).  Percentiles are the upper edge of a histogram
 * bucket (within 9 %).
 */
typedef struct alsa_timing {
    uint64_t blocks;              /* blocks of the master that went through */
    uint64_t work_mean_ns;        /* a block: read, the engine, write */
    uint64_t work_p50_ns, work_p99_ns, work_p9999_ns, work_max_ns;
    uint64_t gap_p9999_ns;        /* from one block's start to the next's */
    uint64_t gap_max_ns;          /* the longest (not over an xrun)         */
    uint64_t xrun_gap_max_ns;     /* the longest time from a block's start to */
                                  /* the xrun that was found after it          */
    uint64_t backlog_max_frames;  /* most frames waiting beyond the block at a */
                                  /* wake-up (capture masters)                  */
    uint64_t short_writes;        /* blocks the playback buffer had no room for */
} alsa_timing;

/* Any thread; `b` must be an ALSA backend. */
void bm_audio_alsa_get_timing(bm_audio_backend *b, alsa_timing *out);

/* The kernel implementation. */
const alsa_io *bm_alsa_kernel_io(void);

/*
 * The system calls the kernel implementation makes, as the kernel answers
 * them: -1 with errno set on failure.  tests/os/linux/test_alsa_kernel.c
 * puts a kernel of its own here (cards with formats and period rules this
 * machine's cards do not have, and every error at every call); nothing
 * else does.  Set it while no stream is open; NULL = the real ones.
 */
typedef struct alsa_sys {
    int (*open)(const char *path, int flags);
    int (*close)(int fd);
    int (*ioctl)(int fd, unsigned long request, void *arg);
    int (*poll)(int fd, short events, int timeout_ms, short *revents);
    long (*read)(int fd, void *buf, size_t bytes);      /* text under /proc/asound */
} alsa_sys;

void bm_alsa_kernel_set_sys(const alsa_sys *sys);

/* The backend on any implementation (bm_audio_alsa_create uses the
 * kernel's).  `io` must outlive the backend. */
bm_audio_backend *bm_audio_alsa_create_io(const alsa_io *io);

#endif /* BREADMIX_OS_LINUX_ALSA_IO_H */
