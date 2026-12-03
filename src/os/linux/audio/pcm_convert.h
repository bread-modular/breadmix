/*
 * pcm_convert.h - sound card sample formats <-> the engine's float.
 *
 * Private to the Linux audio backend (phase a), but plain C without any OS
 * header: move it next to the resampler when another backend needs it.
 *
 * One scale for every format (bm_types.h, "PCM conversion"): an integer
 * sample of b bits is float * 2^(b-1).  A 24-bit sample therefore goes
 * card -> float -> card (or -> 24-bit file) without changing a bit, in any
 * of the three 24-bit capable formats, and a 16-bit one likewise.
 */
#ifndef BREADMIX_OS_LINUX_PCM_CONVERT_H
#define BREADMIX_OS_LINUX_PCM_CONVERT_H

#include "breadmix/bm_types.h"

typedef enum bm_pcm_format {
    BM_PCM_S16_LE  = 0,   /* 2 bytes */
    BM_PCM_S24_3LE = 1,   /* 3 bytes, packed */
    BM_PCM_S24_LE  = 2,   /* 4 bytes, the sample in the low three */
    BM_PCM_S32_LE  = 3,   /* 4 bytes; 24-bit cards put their bits on top */
    BM_PCM_FORMAT_COUNT
} bm_pcm_format;

/* Bytes per sample: 2, 3, 4, 4. */
uint32_t bm_pcm_sample_bytes(bm_pcm_format fmt);

/* "S16_LE", ... */
const char *bm_pcm_format_name(bm_pcm_format fmt);

/*
 * n samples from `src` (one every src_stride bytes) to `dst` (one every
 * dst_stride floats).  With src pointing at channel c of an interleaved
 * buffer and src_stride = the frame size, this de-interleaves that channel.
 * RT-safe.
 */
void bm_pcm_to_float(bm_pcm_format fmt, const void *src, size_t src_stride,
                     bm_sample_t *dst, size_t dst_stride, size_t n);

/*
 * The other way.  Values beyond full scale are clipped, NaN becomes the
 * most negative value (as bm_float_to_s24 does); rounding is to nearest.
 * RT-safe.
 */
void bm_pcm_from_float(bm_pcm_format fmt, const bm_sample_t *src, size_t src_stride,
                       void *dst, size_t dst_stride, size_t n);

#endif /* BREADMIX_OS_LINUX_PCM_CONVERT_H */
