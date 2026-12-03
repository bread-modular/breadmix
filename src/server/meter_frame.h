/*
 * meter_frame.h - the binary meter frame of docs/PROTOCOL.md, section 6.
 * Private to phase (d).
 */
#ifndef BM_SERVER_METER_FRAME_H
#define BM_SERVER_METER_FRAME_H

#include "breadmix/bm_meters.h"
#include "breadmix/bm_model.h"

#define BM_METER_FRAME_MAX (36 + 8 * BM_MAX_TRACKS + 4 * BM_MAX_BUSES)

/* Which strip is where: taken from the model a `state` was made from. */
typedef struct bm_meter_layout {
    uint32_t rev;
    uint32_t n_tracks, n_buses;
    struct {
        uint8_t slot, channels;
    } tracks[BM_MAX_TRACKS];
    uint8_t bus_slots[BM_MAX_BUSES];
} bm_meter_layout;

void bm_meter_layout_from_model(bm_meter_layout *l, const bm_model *m);

/* Linear peak to hundredths of a dB; -32768 for silence. */
int16_t bm_meter_level(float peak);

/* Adds `from` to what is waiting in `into`: the newest position, the
 * highest peaks. */
void bm_meter_merge(bm_meter_snapshot *into, const bm_meter_snapshot *from);

/* Returns the frame's length. */
size_t bm_meter_frame(uint8_t out[BM_METER_FRAME_MAX], const bm_meter_layout *l,
                      const bm_meter_snapshot *s);

#endif /* BM_SERVER_METER_FRAME_H */
