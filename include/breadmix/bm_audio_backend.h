/*
 * bm_audio_backend.h - the audio device interface.
 *
 * SHARED, FROZEN (phase 1).  Implementations:
 *   src/backend/dummy_audio.c          test signals, no hardware (phase 1)
 *   src/os/linux/audio/                ALSA kernel interface (phase a)
 *   src/os/macos/, src/os/windows/     CoreAudio, WASAPI (later)
 *
 * What a backend gives the engine: ONE stream on ONE clock.
 *
 *   - One device is the clock master.  Its capture and playback run on the
 *     same clock; its period is the engine's block.
 *   - Any number of further devices (up to BM_MAX_DEVICES - 1) contribute
 *     inputs only.  Each has a clock of its own, so the backend passes its
 *     capture through a drift-correcting resampler (bm_resample.h) before
 *     the engine sees it.  On macOS the OS does this (Aggregate Device).
 *   - The engine therefore sees a flat list of input channels, master
 *     device first, then the others in the order they were configured, all
 *     sample-aligned on the master's 64-bit frame counter.
 *
 * The process callback runs on the backend's realtime thread and must obey
 * the realtime rules (docs/ARCHITECTURE.md): no locks, no allocation, no
 * blocking system calls, no file or socket access.
 */
#ifndef BREADMIX_BM_AUDIO_BACKEND_H
#define BREADMIX_BM_AUDIO_BACKEND_H

#include "bm_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- devices ------------------------------------------------------------ */

enum {
    BM_AUDIO_DEV_DEFAULT = 1u << 0,  /* the backend's suggestion for master   */
    BM_AUDIO_DEV_BUSY    = 1u << 1   /* held by another program right now     */
                                     /* (PipeWire, another DAW)               */
};

typedef struct bm_audio_device_info {
    /*
     * Stable id: the same device gets the same id after a replug or reboot
     * wherever the OS allows (ALSA: built from the card's id string, not
     * its number).  Sessions store this.  Example: "alsa:Scarlett18i20:0".
     */
    char     id[BM_ID_LEN];
    char     name[BM_NAME_LEN];      /* for people */
    uint16_t in_channels;            /* 0 = playback only */
    uint16_t out_channels;           /* 0 = capture only */
    uint32_t rates[BM_MAX_RATES];    /* supported sample rates, ascending */
    uint32_t n_rates;
    uint32_t flags;                  /* BM_AUDIO_DEV_* */
} bm_audio_device_info;

/* ---- the stream --------------------------------------------------------- */

enum {
    /*
     * Samples were lost before this block (an xrun on the master device):
     * the frame counter stays continuous, the audio does not.  The engine
     * counts these; while recording, the gap is in the files as it was
     * heard.
     */
    BM_BLOCK_XRUN = 1u << 0
};

/* One block of audio, valid only during the callback. */
typedef struct bm_audio_block {
    bm_frames_t frame;      /* sample clock of the first frame: frames since */
                            /* the stream started, counted on the master     */
    uint64_t    time_ns;    /* bm_time_ns() estimate of when that frame was  */
                            /* captured (the dummy backend in fast mode      */
                            /* gives virtual time: start + frame / rate)     */
    uint32_t    nframes;    /* always the stream's block_frames              */
    uint32_t    flags;      /* BM_BLOCK_* */
    uint32_t    n_in;       /* number of input channels */
    uint32_t    n_out;      /* number of output channels */
    /* in[c] and out[c] are arrays of nframes samples.  The inputs are
     * read-only.  The outputs arrive zeroed; what the callback leaves in
     * them is played by the master device. */
    const bm_sample_t *const *in;
    bm_sample_t *const       *out;
} bm_audio_block;

typedef void (*bm_audio_process_fn)(void *user, const bm_audio_block *block);

typedef struct bm_audio_device_sel {
    char     id[BM_ID_LEN];   /* "" = the backend's default device */
    uint16_t in_channels;     /* how many inputs to open; 0 = all it has */
    uint16_t out_channels;    /* how many outputs to open; 0 = all it has */
} bm_audio_device_sel;

typedef struct bm_audio_config {
    uint32_t sample_rate;     /* 0 = BM_DEFAULT_SAMPLE_RATE */
    uint32_t block_frames;    /* 0 = BM_DEFAULT_BLOCK_FRAMES; <= BM_MAX_BLOCK */
    bm_audio_device_sel master;
    uint32_t n_extra;         /* further devices (inputs and / or outputs) */
    bm_audio_device_sel extra[BM_MAX_DEVICES - 1];
    bm_audio_process_fn process;
    void               *user;
} bm_audio_config;

/* What the backend actually opened. */
typedef struct bm_audio_stream_info {
    uint32_t sample_rate;
    uint32_t block_frames;
    uint32_t n_in;                       /* <= BM_MAX_INPUTS */
    uint32_t n_out;                      /* <= BM_MAX_OUTPUTS */
    uint32_t n_devices;                  /* 1 + extras that were opened */
    char     device_ids[BM_MAX_DEVICES][BM_ID_LEN];   /* [0] = master */
    /* For each flat input channel: which device (index into device_ids)
     * and which channel of that device. */
    struct {
        uint8_t  device;
        uint16_t channel;
    } in_map[BM_MAX_INPUTS];
    /* For each flat output channel: which device (index into device_ids)
     * and which channel of that device. */
    struct {
        uint8_t  device;
        uint16_t channel;
    } out_map[BM_MAX_OUTPUTS];
    /* Frames between the converter and the callback, per device (for an
     * extra device this includes the resampler and its buffer). */
    uint32_t in_latency_frames[BM_MAX_DEVICES];
    uint32_t out_latency_frames[BM_MAX_DEVICES];
} bm_audio_stream_info;

typedef struct bm_audio_device_stats {
    bool     present;        /* false after an unplug: its inputs are silent */
    double   drift_ppm;      /* its clock against the master's (0 for master) */
    uint64_t resyncs;        /* times the drift buffer ran dry or over and    */
                             /* was re-centred (audible on that device only)  */
    uint32_t buffer_frames;  /* current fill of the drift buffer */
} bm_audio_device_stats;

typedef struct bm_audio_stats {
    uint64_t frames;         /* frames delivered to the callback */
    uint64_t xruns;          /* master device overruns / underruns */
    bool     realtime;       /* the audio thread runs with RT priority */
    uint32_t n_devices;
    bm_audio_device_stats dev[BM_MAX_DEVICES];
} bm_audio_stats;

/* ---- the backend object -------------------------------------------------
 *
 * Life cycle:  create -> [enumerate] -> open -> start -> stop -> close ->
 *              (open again ...) -> destroy.
 * All functions except the callback are called from one control thread at
 * a time (bm_app holds its lock) and may block.
 */
typedef struct bm_audio_backend bm_audio_backend;

typedef struct bm_audio_backend_vtbl {
    const char *name;   /* "dummy", "alsa", "coreaudio", "wasapi" */

    /* Fills up to `max` entries; returns the number of devices found
     * (which may be larger than max) or a negative bm_err.  Allowed in any
     * state. */
    int (*enumerate)(bm_audio_backend *b, bm_audio_device_info *out, int max);

    /* Opens the devices and reports what was opened.  The callback is not
     * called before start.  Errors: BM_ERR_BUSY (another program holds the
     * device), BM_ERR_NOT_FOUND, BM_ERR_UNSUPPORTED (rate, channels). */
    int (*open)(bm_audio_backend *b, const bm_audio_config *cfg,
                bm_audio_stream_info *info);

    /* Starts the realtime thread; the first block has frame 0. */
    int (*start)(bm_audio_backend *b);

    /* Stops it; when stop returns the callback is not running and will not
     * be called again until the next start. */
    int (*stop)(bm_audio_backend *b);

    /* Releases the devices.  Implies stop. */
    void (*close)(bm_audio_backend *b);

    /* May be called from any thread while the stream runs. */
    void (*get_stats)(bm_audio_backend *b, bm_audio_stats *out);

    /* Implies close. */
    void (*destroy)(bm_audio_backend *b);
} bm_audio_backend_vtbl;

/* Every backend struct starts with this. */
struct bm_audio_backend {
    const bm_audio_backend_vtbl *vt;
};

/*
 * Creates a backend by name: "dummy", or the native one of this OS ("alsa"
 * on Linux, "coreaudio" on macOS). NULL when the name is unknown here or
 * the backend is not built yet. The dummy backend is created with default
 * options; use bm_audio_dummy_create (bm_audio_dummy.h) to choose them.
 */
bm_audio_backend *bm_audio_backend_create(const char *name);

/* The native backend's name on this OS ("alsa", "coreaudio", "wasapi"). */
const char *bm_audio_backend_native_name(void);

/* Linux, phase a (src/os/linux/audio/).  NULL until it is implemented. */
bm_audio_backend *bm_audio_alsa_create(void);

/* macOS (src/os/macos/audio/), when built. */
bm_audio_backend *bm_audio_coreaudio_create(void);

#ifdef __cplusplus
}
#endif

#endif /* BREADMIX_BM_AUDIO_BACKEND_H */
