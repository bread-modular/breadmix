/*
 * resample_stub.c - STUB.  Phase (a) replaces this file (and adds others in
 * this directory) with the real resampler and drift corrector.
 * The stub delivers silence so that everything links.
 */
#include "breadmix/bm_resample.h"

#include <stdlib.h>
#include <string.h>

struct bm_resampler {
    uint32_t channels;
};

struct bm_drift {
    bm_drift_config cfg;
};

bm_resampler *bm_resampler_create(uint32_t channels, uint32_t taps)
{
    (void)taps;
    bm_resampler *rs = calloc(1, sizeof *rs);
    if (rs) rs->channels = channels;
    return rs;
}

void bm_resampler_destroy(bm_resampler *rs)
{
    free(rs);
}

void bm_resampler_reset(bm_resampler *rs)
{
    (void)rs;
}

uint32_t bm_resampler_latency(bm_resampler *rs)
{
    (void)rs;
    return 0;
}

uint32_t bm_resampler_process(bm_resampler *rs, double ratio,
                              const bm_sample_t *in, uint32_t in_frames,
                              bm_sample_t *const *out, uint32_t out_frames)
{
    (void)ratio;
    (void)in;
    for (uint32_t c = 0; c < rs->channels; c++)
        memset(out[c], 0, out_frames * sizeof(bm_sample_t));
    return in_frames;
}

bm_drift *bm_drift_create(const bm_drift_config *cfg)
{
    if (!cfg) return NULL;
    bm_drift *d = calloc(1, sizeof *d);
    if (d) d->cfg = *cfg;
    return d;
}

void bm_drift_destroy(bm_drift *d)
{
    free(d);
}

void bm_drift_push(bm_drift *d, const bm_sample_t *interleaved, uint32_t frames,
                   uint64_t time_ns)
{
    (void)d;
    (void)interleaved;
    (void)frames;
    (void)time_ns;
}

void bm_drift_pull(bm_drift *d, bm_sample_t *const *out, uint32_t frames,
                   uint64_t time_ns)
{
    (void)time_ns;
    for (uint32_t c = 0; c < d->cfg.channels; c++)
        memset(out[c], 0, frames * sizeof(bm_sample_t));
}

void bm_drift_get_stats(bm_drift *d, bm_drift_stats *out)
{
    (void)d;
    memset(out, 0, sizeof *out);
    out->ratio = 1.0;
}
