/*
 * bm_meters.h - one snapshot of every level meter.
 *
 * SHARED, FROZEN (phase 1; phase b appended the RMS and clip fields).  The
 * mixer fills the levels, the engine stamps the snapshot and pushes it
 * through a ring about 30 times a second, the server turns it into the
 * binary meter frame of docs/PROTOCOL.md (version 1 of that frame carries
 * the peaks only).
 */
#ifndef BREADMIX_BM_METERS_H
#define BREADMIX_BM_METERS_H

#include "bm_insert.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Snapshots per second the engine aims for. */
#define BM_METER_RATE_HZ 30u
#define BM_INSERT_METER_WATCHES 8u

/* Combine windows of the same insert stream, preserving independent extrema. */
static inline void bm_dynamics_meter_merge(bm_dynamics_meter *d, const bm_dynamics_meter *s)
{
    if (s->spectrum.ready) {
        if (!d->spectrum.ready) d->spectrum = s->spectrum;
        else for (unsigned t = 0; t < 2; t++) for (unsigned k = 0; k < BM_SPECTRUM_BINS; k++)
            if (s->spectrum.level[t][k] > d->spectrum.level[t][k])
                d->spectrum.level[t][k] = s->spectrum.level[t][k];
    }
    if (s->input > d->input) d->input = s->input;
    if (s->output > d->output) d->output = s->output;
    if (s->detector > d->detector) d->detector = s->detector;
    if (s->min_gain < d->min_gain) d->min_gain = s->min_gain;
    for (unsigned k = 0; k < 3; k++)
        if (s->band_gr_db[k] > d->band_gr_db[k]) d->band_gr_db[k] = s->band_gr_db[k];
}

typedef struct bm_insert_meter_sample {
    uint64_t stream;                /* 0 when no samples were measured */
    bm_dynamics_meter meter;
} bm_insert_meter_sample;

/*
 * Peaks are linear absolute sample values (1.0 = full scale; above 1.0 the
 * signal would clip a 24-bit file or the converter), the largest since the
 * previous snapshot.  Arrays are indexed by slot; unused slots and the
 * right channel of a mono track are 0.
 */
typedef struct bm_meter_snapshot {
    bm_frames_t frame;             /* engine frame after the last block */
    bm_frames_t transport_frame;   /* take frame; 0 while stopped */
    uint32_t    transport_state;   /* bm_transport_state */
    uint32_t    reserved;
    /* The track's source before inserts and fader: the level that is (or
     * would be) recorded. */
    float track_in[BM_MAX_TRACKS][2];
    /* The track after mute, fader and pan: what it sends to the master. */
    float track_out[BM_MAX_TRACKS][2];
    float bus_out[BM_MAX_BUSES][2];     /* after the bus fader */
    float master_out[2];                /* after the master fader */

    /*
     * RMS at the same four places, same layout: the square root of the
     * mean of the squared samples over the frames processed since the
     * previous snapshot (linear, a full-scale sine reads 0.7071).
     */
    float track_in_rms[BM_MAX_TRACKS][2];
    float track_out_rms[BM_MAX_TRACKS][2];
    float bus_out_rms[BM_MAX_BUSES][2];
    float master_out_rms[2];

    /*
     * Clip detection at the same four places: how many samples since the
     * previous snapshot were beyond full scale (|x| > 1.0).  Not zero
     * exactly when the peak is above 1.0.
     */
    uint32_t track_in_clip[BM_MAX_TRACKS][2];
    uint32_t track_out_clip[BM_MAX_TRACKS][2];
    uint32_t bus_out_clip[BM_MAX_BUSES][2];
    uint32_t master_out_clip[2];
    bm_insert_meter_sample insert[BM_INSERT_METER_WATCHES];
} bm_meter_snapshot;

#ifdef __cplusplus
}
#endif

#endif /* BREADMIX_BM_METERS_H */
