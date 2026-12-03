/*
 * bm_resample.h - drift-correcting resampler for a second sound card.
 *
 * OWNER: phase (a).  Implementation in src/resample/ (resample.c: the
 * interpolator; drift.c: clock tracking, control loop, buffer), tests in
 * tests/test_resample*.c.  Portable code: the Linux backend uses it now,
 * the Windows backend will.
 *
 * Two sound cards never run at exactly the same rate: "48000 Hz" differs by
 * up to a few hundred parts per million between crystals, about a sample
 * every few seconds.  bm_drift takes what a non-master card captured (on
 * that card's clock) and delivers exactly the number of frames the master
 * asks for each block, by resampling with a ratio that follows the measured
 * drift.  Design: docs/ARCHITECTURE.md, "Drift correction"; measurements:
 * docs/notes/a-resampler.md.
 */
#ifndef BREADMIX_BM_RESAMPLE_H
#define BREADMIX_BM_RESAMPLE_H

#include "bm_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- the resampler alone: variable ratio near 1 -------------------------
 *
 * A Kaiser-windowed sinc interpolator: 512 filter phases, linear
 * interpolation between neighbouring phases, cut-off at half the sample
 * rate.  With the default 48 taps at 48 kHz: flat within 0.001 dB to
 * 20 kHz, images below -115 dB.  The read position is a 64-bit fixed-point
 * number (48 fractional bits), so the number of input frames a call uses is
 * exact and predictable (bm_resampler_needed).
 */

#define BM_RESAMPLE_DEFAULT_TAPS 48u
#define BM_RESAMPLE_MIN_TAPS     16u
#define BM_RESAMPLE_MAX_TAPS    128u
#define BM_RESAMPLE_MIN_RATIO    0.99
#define BM_RESAMPLE_MAX_RATIO    1.01

typedef struct bm_resampler bm_resampler;

/* `taps` = filter length per output sample (quality against CPU), rounded
 * up to a multiple of 8 within BM_RESAMPLE_MIN_TAPS..MAX_TAPS; 0 = the
 * default.  NULL when out of memory or channels is 0. */
bm_resampler *bm_resampler_create(uint32_t channels, uint32_t taps);
void bm_resampler_destroy(bm_resampler *rs);

/* RT.  Clears the filter history and the fractional position. */
void bm_resampler_reset(bm_resampler *rs);

/* Group delay in input frames (taps / 2). */
uint32_t bm_resampler_latency(bm_resampler *rs);

/*
 * RT.  Produces exactly `out_frames` frames per channel into the planar
 * `out`, reading interleaved frames from `in`.  `ratio` = input frames
 * consumed per output frame (1.0 = same rate; 1.0001 = the input card runs
 * 100 ppm fast), clamped to BM_RESAMPLE_MIN_RATIO .. MAX_RATIO.  Returns
 * the number of input frames consumed (<= in_frames); with enough input
 * that is exactly bm_resampler_needed().  If the input runs out, the rest
 * of the output is silence, the fractional position is cleared and the
 * return value is in_frames.
 */
uint32_t bm_resampler_process(bm_resampler *rs, double ratio,
                              const bm_sample_t *in, uint32_t in_frames,
                              bm_sample_t *const *out, uint32_t out_frames);

/* RT.  How many input frames the next bm_resampler_process(rs, ratio, ...,
 * out_frames) will consume.  Exact. */
uint32_t bm_resampler_needed(const bm_resampler *rs, double ratio, uint32_t out_frames);

/* RT.  The fractional read position, 0 <= phase < 1: the last output frame
 * was interpolated `latency - phase` frames behind the newest frame
 * consumed.  (frames consumed + phase) grows by exactly `ratio` per output
 * frame. */
double bm_resampler_phase(const bm_resampler *rs);

/* ---- the drift corrector: ring + clock tracking + control loop ----------
 *
 *   capture thread:  bm_drift_push(frames, time)  ->  ring (interleaved)
 *   audio thread:    bm_drift_pull(block, time)   <-  resampler <- ring
 *
 * Both sides give a time stamp with their frames.  Each (frame count, time)
 * sequence goes through a delay-locked loop, which gives two smooth clock
 * lines; their difference at the moment of a pull is the fill of the buffer
 * as a continuous number (the raw fill jumps by a whole period whenever
 * either side runs).  A PI controller on that fill sets the resampling
 * ratio.  Its bandwidth starts wide (lock within seconds) and narrows to
 * 0.03 Hz while the loop stays locked.
 */

typedef struct bm_drift bm_drift;

typedef struct bm_drift_config {
    uint32_t channels;
    uint32_t sample_rate;        /* nominal, both sides */
    uint32_t block_frames;       /* frames the master pulls per block */
    uint32_t capture_period;     /* frames the device pushes per period */
    /* Frames to keep buffered: the smoothed fill at the moment a block is
     * pulled, before the pull.  0 = automatic: block_frames +
     * capture_period + a margin of max(capture_period / 2, 2 ms) for late
     * wake-ups of the capture thread.  Never below block_frames +
     * capture_period. */
    uint32_t target_fill;
    uint32_t taps;               /* 0 = default */
    /* Largest correction, parts per million; 0 = 1000.  At most 9000. */
    uint32_t max_ppm;
} bm_drift_config;

typedef struct bm_drift_stats {
    double   ratio;              /* current input frames per output frame */
    double   drift_ppm;          /* the card's clock against the master's:  */
                                 /* (ratio - 1) * 1e6, smoothed             */
    uint32_t fill_frames;        /* frames buffered now */
    uint32_t latency_frames;     /* target fill + resampler delay */
    uint64_t resyncs;            /* underruns / overruns that re-centred it */
    bool     locked;             /* the loop has settled */

    /* Bookkeeping, for tests and diagnosis.  At rest
     *   frames_pushed == frames_resampled + frames_skipped + fill_frames. */
    double   fill_error;         /* smoothed fill minus target, frames */
    uint64_t frames_pushed;      /* accepted into the ring */
    uint64_t frames_dropped;     /* refused by a full ring */
    uint64_t frames_resampled;   /* consumed by the resampler */
    uint64_t frames_skipped;     /* thrown away when re-centring */
    uint64_t frames_out;         /* frames delivered while running (not silence) */
} bm_drift_stats;

/* NULL when out of memory or the configuration is unusable (no channels,
 * zero rate or block). */
bm_drift *bm_drift_create(const bm_drift_config *cfg);
void bm_drift_destroy(bm_drift *d);

/*
 * The device's capture thread (realtime): `frames` interleaved frames.
 * `time_ns` (bm_time_ns()) is the moment the LAST of these frames was
 * captured; the time the thread was woken is good enough, a time stamp from
 * the driver is better.  Never blocks; when the buffer is full the frames
 * are dropped and the next pull re-centres.
 */
void bm_drift_push(bm_drift *d, const bm_sample_t *interleaved, uint32_t frames,
                   uint64_t time_ns);

/*
 * The capture thread, after a break in the device's stream (xrun recovered,
 * device re-opened): what follows is not continuous with what was pushed
 * before.  The clock estimate starts again and the next pull re-centres.
 */
void bm_drift_push_reset(bm_drift *d);

/*
 * The master's audio thread, before a pull that follows a break in the
 * master's own stream (xrun recovered, card re-opened, the switch to and
 * from the free-running clock): the block times start a new line, and the
 * device went on capturing meanwhile.  That pull re-centres, so the break
 * does not stay in the buffer as extra delay.
 */
void bm_drift_pull_reset(bm_drift *d);

/*
 * The master's audio thread: fills `frames` frames per channel of planar
 * `out`, always.  Silence while the device has not delivered enough (start,
 * unplug, re-centring).  `time_ns` is the block's time stamp: the moment
 * its FIRST frame was captured by the master (bm_audio_block.time_ns).
 */
void bm_drift_pull(bm_drift *d, bm_sample_t *const *out, uint32_t frames,
                   uint64_t time_ns);

/* Any thread. */
void bm_drift_get_stats(bm_drift *d, bm_drift_stats *out);

#ifdef __cplusplus
}
#endif

#endif /* BREADMIX_BM_RESAMPLE_H */
