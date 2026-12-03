/*
 * autolog_format.h - the bytes of automation.bmal (docs/SESSION_FORMAT.md,
 * section 6), and a reader that yields every record.  Private to
 * src/automation/.
 */
#ifndef BREADMIX_AUTOLOG_FORMAT_H
#define BREADMIX_AUTOLOG_FORMAT_H

#include "breadmix/bm_automation.h"

#include <string.h>

#define BMAL_NAME    "automation.bmal"
#define BMAL_FORMAT  1u
#define BMAL_HEADER  64u
#define BMAL_RECORD  24u
#define BMAL_KEYFRAME_SECONDS 60u

static inline void bmal_put32(uint8_t *p, uint32_t v)
{
    for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i));
}

static inline void bmal_put64(uint8_t *p, uint64_t v)
{
    bmal_put32(p, (uint32_t)v);
    bmal_put32(p + 4, (uint32_t)(v >> 32));
}

static inline uint32_t bmal_get32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static inline uint64_t bmal_get64(const uint8_t *p)
{
    return (uint64_t)bmal_get32(p) | (uint64_t)bmal_get32(p + 4) << 32;
}

static inline void bmal_put_event(uint8_t rec[BMAL_RECORD], const bm_auto_event *e)
{
    uint32_t bits;
    memcpy(&bits, &e->value, sizeof bits);
    bmal_put64(rec, e->frame);
    bmal_put32(rec + 8, e->strip_id);
    rec[12] = e->strip_kind;
    rec[13] = e->param;
    rec[14] = e->flags;
    rec[15] = 0;
    bmal_put32(rec + 16, bits);
    bmal_put32(rec + 20, e->bus_id);
}

static inline void bmal_get_event(const uint8_t *rec, bm_auto_event *e)
{
    const uint32_t bits = bmal_get32(rec + 16);
    e->frame = bmal_get64(rec);
    e->strip_id = bmal_get32(rec + 8);
    e->strip_kind = rec[12];
    e->param = rec[13];
    e->flags = rec[14];
    e->reserved = rec[15];
    memcpy(&e->value, &bits, sizeof e->value);
    e->bus_id = bmal_get32(rec + 20);
}

/* The next record, key frames included: BM_OK or BM_ERR_NOT_FOUND. */
int bmal_next_record(bm_autolog *log, bm_auto_event *out);
/* Back to the first record. */
void bmal_rewind(bm_autolog *log);

#endif /* BREADMIX_AUTOLOG_FORMAT_H */
