/*
 * bm_resample.h - drift-correcting resampler for a second sound card.
 *
 * OWNER: phase (a).  Implementation in src/resample/, tests in
 * tests/test_resample*.c.  Phase 1 ships a stub (silence).  Portable code:
 * the Linux backend uses it now, the Windows backend will.
 *
 * Two sound cards never run at exactly the same rate: "48000 Hz" differs by
 * up to a few hundred parts per million between crystals, about a sample
 * every few seconds.  bm_drift takes what a non-master card captured (on
 * that card's clock) and delivers exactly the number of frames the master
 * asks for each block, by resampling with a ratio that follows the measured
 * drift.  Design: docs/ARCHITECTURE.md, "Drift correction".
 */
#ifndef BREADMIX_BM_RESAMPLE_H
#define BREADMIX_BM_RESAMPLE_H

#include "bm_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- the resampler alone: variable ratio near 1 ------------------------- */

typedef struct bm_resampler bm_resampler;

/* `taps` = filter length per output sample (quality against CPU);
 * 0 = the default.  NULL when out of memory. */
bm_resampler *bm_resampler_create(uint32_t channels, uint32_t taps);
void bm_resampler_destroy(bm_resampler *rs);

/* RT.  Clears the filter history. */
void bm_resampler_reset(bm_resampler *rs);

/* Group delay in input frames. */
uint32_t bm_resampler_latency(bm_resampler *rs);

/*
 * RT.  Produces exactly `out_frames` frames per channel into the planar
 * `out`, reading interleaved frames from `in`.  `ratio` = input frames
 * consumed per output frame (1.0 = same rate; 1.0001 = the input card runs
 * 100 ppm fast), within 0.99 .. 1.01.  Returns the number of input frames
 * consumed (<= in_frames).  If the input runs out, the rest of the output is
 * silence and the return value is in_frames.
 */
uint32_t bm_resampler_process(bm_resampler *rs, double ratio,
                              const bm_sample_t *in, uint32_t in_frames,
                              bm_sample_t *const *out, uint32_t out_frames);

/* ---- the drift corrector: ring + controller + resampler ---------------- */

typedef struct bm_drift bm_drift;

typedef struct bm_drift_config {
    uint32_t channels;
    uint32_t sample_rate;        /* nominal, both sides */
    uint32_t block_frames;       /* frames the master pulls per block */
    uint32_t capture_period;     /* frames the device pushes per period */
    uint32_t target_fill;        /* frames to keep buffered; 0 = automatic */
    uint32_t taps;               /* 0 = default */
} bm_drift_config;

typedef struct bm_drift_stats {
    double   ratio;              /* current input frames per output frame */
    double   drift_ppm;          /* (ratio - 1) * 1e6, smoothed */
    uint32_t fill_frames;        /* frames buffered now */
    uint32_t latency_frames;     /* target fill + resampler delay */
    uint64_t resyncs;            /* underruns / overruns that re-centred it */
    bool     locked;             /* the loop has settled */
} bm_drift_stats;

bm_drift *bm_drift_create(const bm_drift_config *cfg);
void bm_drift_destroy(bm_drift *d);

/*
 * The device's capture thread (realtime): `frames` interleaved frames that
 * were captured at about `time_ns` (bm_time_ns()).  Never blocks; when the
 * buffer is full the frames are dropped and the next pull re-centres.
 */
void bm_drift_push(bm_drift *d, const bm_sample_t *interleaved, uint32_t frames,
                   uint64_t time_ns);

/*
 * The master's audio thread: fills `frames` frames per channel of planar
 * `out`, always.  Silence while the device has not delivered enough (start,
 * unplug); `time_ns` is the block's time stamp.
 */
void bm_drift_pull(bm_drift *d, bm_sample_t *const *out, uint32_t frames,
                   uint64_t time_ns);

/* Any thread. */
void bm_drift_get_stats(bm_drift *d, bm_drift_stats *out);

#ifdef __cplusplus
}
#endif

#endif /* BREADMIX_BM_RESAMPLE_H */
