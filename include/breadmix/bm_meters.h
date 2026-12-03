/*
 * bm_meters.h - one snapshot of every level meter.
 *
 * SHARED, FROZEN (phase 1).  The mixer fills the peaks, the engine stamps
 * the snapshot and pushes it through a ring about 30 times a second, the
 * server turns it into the binary meter frame of docs/PROTOCOL.md.
 */
#ifndef BREADMIX_BM_METERS_H
#define BREADMIX_BM_METERS_H

#include "bm_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Snapshots per second the engine aims for. */
#define BM_METER_RATE_HZ 30u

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
} bm_meter_snapshot;

#ifdef __cplusplus
}
#endif

#endif /* BREADMIX_BM_METERS_H */
