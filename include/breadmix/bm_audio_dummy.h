/*
 * bm_audio_dummy.h - the dummy audio backend: deterministic test signals in,
 * outputs discarded or captured, real-time or as fast as the CPU goes.
 *
 * Phase 1.  Implemented in src/backend/dummy_audio.c, tested in
 * tests/test_dummy.c.  It is how every other module is tested without
 * hardware, and how hours of session are soak-tested in minutes.
 */
#ifndef BREADMIX_BM_AUDIO_DUMMY_H
#define BREADMIX_BM_AUDIO_DUMMY_H

#include "bm_audio_backend.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum bm_dummy_pace {
    /* A realtime-priority thread delivers one block per block period, like
     * a sound card. */
    BM_DUMMY_PACE_REALTIME = 0,
    /* A normal thread delivers blocks back to back: an 8 hour session in
     * minutes.  See `throttle`. */
    BM_DUMMY_PACE_FAST = 1,
    /* No thread: blocks are delivered by bm_audio_dummy_step on the
     * caller's thread.  For unit tests that must be exactly repeatable. */
    BM_DUMMY_PACE_MANUAL = 2
} bm_dummy_pace;

typedef enum bm_dummy_signal {
    /* Channel c carries a sine of (110 + 55 c) Hz.  (A parabolic
     * approximation in pure integer / float arithmetic: the same bits on
     * every machine, 0.1 % distortion.) */
    BM_DUMMY_SIG_SINE = 0,
    /* Channel c, frame n carries the 24-bit number (n + 1000003 c) mod 2^24
     * as a full-scale sawtooth.  Every sample is an exact 24-bit value, so
     * a 24-bit recording can be checked bit for bit and a lost or shifted
     * block shows up as a wrong number. */
    BM_DUMMY_SIG_COUNTER = 1,
    /* Pseudo-random samples, a pure function of (channel, frame). */
    BM_DUMMY_SIG_NOISE = 2,
    /* One full-scale sample at every whole second, silence between. */
    BM_DUMMY_SIG_IMPULSE = 3,
    BM_DUMMY_SIG_SILENCE = 4
} bm_dummy_signal;

typedef struct bm_dummy_options {
    bm_dummy_pace   pace;
    bm_dummy_signal signal;
    float           amplitude;          /* sine / noise peak; 0 = 0.5 */

    /* The devices it pretends to have: "dummy:0" (the default master, with
     * outputs) ... "dummy:<n-1>".  0 devices = one device, 8 in, 2 out. */
    uint32_t n_devices;                         /* <= BM_MAX_DEVICES */
    uint16_t in_channels[BM_MAX_DEVICES];       /* per device */
    uint16_t out_channels;                      /* default for dummy:0; 0 = 2 */
    uint16_t dev_out_channels[BM_MAX_DEVICES];  /* per device; 0 = out_channels for 0, else 0 */

    /* Stop delivering blocks after this many frames (rounded up to whole
     * blocks); 0 = run until stop().  bm_audio_dummy_wait returns then. */
    uint64_t total_frames;

    /* Keep the first `capture_frames` frames of every output channel for
     * bm_audio_dummy_captured; 0 = discard the output. */
    uint32_t capture_frames;

    /* Set BM_BLOCK_XRUN on every k-th block (0 = never), to test xrun
     * accounting. */
    uint32_t xrun_every_blocks;

    /*
     * Fast mode only.  Called on the backend's thread before each block,
     * outside the process callback; while it returns false the backend
     * sleeps a millisecond and asks again.  This is the back-pressure that
     * lets a soak test run as fast as the DISK allows: return false while
     * the recorder's ring is more than half full.  NULL = never wait.
     */
    bool (*throttle)(void *user);
    void *throttle_user;
} bm_dummy_options;

/* Options NULL = all defaults (real-time pace, sine, 8 in, 2 out). */
bm_audio_backend *bm_audio_dummy_create(const bm_dummy_options *opt);

/*
 * The value the dummy backend puts in flat input channel `channel` at frame
 * `frame`.  A pure function: tests call it to check what was recorded or
 * mixed, sample for sample.
 */
bm_sample_t bm_dummy_sample(bm_dummy_signal signal, float amplitude,
                            uint32_t sample_rate, uint32_t channel,
                            bm_frames_t frame);

/* Manual pace: delivers `nblocks` blocks on the calling thread.  Returns
 * the number delivered (fewer when total_frames is reached) or a negative
 * bm_err (BM_ERR_STATE unless opened, started and in manual pace). */
int bm_audio_dummy_step(bm_audio_backend *b, uint32_t nblocks);

/* Real-time and fast pace: waits until total_frames have been delivered.
 * BM_OK, or BM_ERR_TIMEOUT after timeout_ms (0 = wait without limit; then
 * also returns when the stream is stopped). */
int bm_audio_dummy_wait(bm_audio_backend *b, uint32_t timeout_ms);

/* Whether a stream with total_frames has delivered them all. */
bool bm_audio_dummy_finished(bm_audio_backend *b);

/* The captured frames of one output channel (see capture_frames).  Valid
 * until close; read it only while the stream is stopped or finished. */
const bm_sample_t *bm_audio_dummy_captured(bm_audio_backend *b, uint32_t out_channel,
                                           uint32_t *nframes);

/* Peak absolute sample each output channel has seen since start.  Any
 * thread, also while the stream runs. */
float bm_audio_dummy_output_peak(bm_audio_backend *b, uint32_t out_channel);

/* Test hooks: simulate unplugging / replugging a dummy device or marking it
 * busy / rate-limited.  Safe to call at any time. */
void bm_audio_dummy_set_present(bm_audio_backend *b, uint32_t dev_index, bool present);
void bm_audio_dummy_set_flags(bm_audio_backend *b, uint32_t dev_index, uint32_t flags);

#ifdef __cplusplus
}
#endif

#endif /* BREADMIX_BM_AUDIO_DUMMY_H */
