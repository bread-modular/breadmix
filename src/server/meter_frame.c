/* meter_frame.c - see meter_frame.h. */
#include "meter_frame.h"

#include <string.h>

void bm_meter_layout_from_model(bm_meter_layout *l, const bm_model *m)
{
    memset(l, 0, sizeof *l);
    l->rev = m->revision;
    l->n_tracks = m->n_tracks;
    l->n_buses = m->n_buses;
    for (uint32_t i = 0; i < m->n_tracks; i++) {
        l->tracks[i].slot = (uint8_t)m->tracks[i].slot;
        l->tracks[i].channels = m->tracks[i].channels;
    }
    for (uint32_t i = 0; i < m->n_buses; i++) l->bus_slots[i] = (uint8_t)m->buses[i].slot;
}

int16_t bm_meter_level(float peak)
{
    if (!(peak > 0.0f)) return INT16_MIN;       /* also NaN */
    if (peak > 1e6f) return 2400;
    long cdb = lrintf(2000.0f * log10f(peak));
    if (cdb < -12000) return INT16_MIN;
    return cdb > 2400 ? 2400 : (int16_t)cdb;
}

void bm_meter_merge(bm_meter_snapshot *into, const bm_meter_snapshot *from)
{
    bm_meter_snapshot s = *from;
#define BM_MERGE(field, n)                                                   \
    for (size_t i = 0; i < (n); i++)                                         \
        for (int c = 0; c < 2; c++)                                          \
            if (into->field[i][c] > s.field[i][c]) s.field[i][c] = into->field[i][c]
    BM_MERGE(track_in, BM_MAX_TRACKS);
    BM_MERGE(track_out, BM_MAX_TRACKS);
    BM_MERGE(bus_out, BM_MAX_BUSES);
#undef BM_MERGE
    for (int c = 0; c < 2; c++)
        if (into->master_out[c] > s.master_out[c]) s.master_out[c] = into->master_out[c];
    for (uint32_t i = 0; i < BM_INSERT_METER_WATCHES; i++) {
        bm_insert_meter_sample *dst = &s.insert[i];
        const bm_insert_meter_sample *src = &into->insert[i];
        if (!dst->stream || dst->stream != src->stream) continue;
        if (src->meter.input > dst->meter.input) dst->meter.input = src->meter.input;
        if (src->meter.output > dst->meter.output) dst->meter.output = src->meter.output;
        if (src->meter.detector > dst->meter.detector) dst->meter.detector = src->meter.detector;
        if (src->meter.min_gain < dst->meter.min_gain) dst->meter.min_gain = src->meter.min_gain;
    }
    *into = s;
}

static uint8_t *put_le(uint8_t *p, uint64_t v, int bytes)
{
    for (int i = 0; i < bytes; i++) *p++ = (uint8_t)(v >> (8 * i));
    return p;
}

static uint8_t *put_level(uint8_t *p, float peak)
{
    return put_le(p, (uint16_t)bm_meter_level(peak), 2);
}

size_t bm_meter_frame(uint8_t out[BM_METER_FRAME_MAX], const bm_meter_layout *l,
                      const bm_meter_snapshot *s)
{
    uint8_t *p = out;
    *p++ = 1;   /* type: meters */
    *p++ = 1;   /* version */
    p = put_le(p, s->transport_state & 3u, 2);
    p = put_le(p, l->rev, 4);
    p = put_le(p, l->n_tracks, 2);
    p = put_le(p, l->n_buses, 2);
    p = put_le(p, 0, 4);
    p = put_le(p, s->frame, 8);
    p = put_le(p, s->transport_state == BM_TRANSPORT_STOPPED ? 0 : s->transport_frame, 8);
    for (uint32_t i = 0; i < l->n_tracks; i++) {
        const unsigned slot = l->tracks[i].slot;
        p = put_level(p, s->track_in[slot][0]);
        p = put_level(p, l->tracks[i].channels == 2 ? s->track_in[slot][1] : 0.0f);
        p = put_level(p, s->track_out[slot][0]);
        p = put_level(p, s->track_out[slot][1]);
    }
    for (uint32_t i = 0; i < l->n_buses; i++) {
        p = put_level(p, s->bus_out[l->bus_slots[i]][0]);
        p = put_level(p, s->bus_out[l->bus_slots[i]][1]);
    }
    p = put_level(p, s->master_out[0]);
    p = put_level(p, s->master_out[1]);
    return (size_t)(p - out);
}
