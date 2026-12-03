/*
 * pcm_convert.c - see pcm_convert.h.  Bytes are read and written one by
 * one, so the code does not depend on the host's byte order or alignment
 * (the compilers turn the little-endian cases into plain loads and stores).
 */
#include "pcm_convert.h"

#define S32_SCALE 2147483648.0   /* 2^31 */

uint32_t bm_pcm_sample_bytes(bm_pcm_format fmt)
{
    switch (fmt) {
    case BM_PCM_S16_LE:  return 2;
    case BM_PCM_S24_3LE: return 3;
    case BM_PCM_S24_LE:  return 4;
    case BM_PCM_S32_LE:  return 4;
    default:             return 0;
    }
}

const char *bm_pcm_format_name(bm_pcm_format fmt)
{
    switch (fmt) {
    case BM_PCM_S16_LE:  return "S16_LE";
    case BM_PCM_S24_3LE: return "S24_3LE";
    case BM_PCM_S24_LE:  return "S24_LE";
    case BM_PCM_S32_LE:  return "S32_LE";
    default:             return "?";
    }
}

/* 24 bits in the low three bytes of a word, sign in bit 23. */
static inline int32_t sext24(uint32_t u)
{
    u &= 0xFFFFFFu;
    return (int32_t)(u ^ 0x800000u) - 0x800000;
}

void bm_pcm_to_float(bm_pcm_format fmt, const void *src, size_t src_stride,
                     bm_sample_t *dst, size_t dst_stride, size_t n)
{
    const uint8_t *s = src;

    switch (fmt) {
    case BM_PCM_S16_LE:
        for (size_t i = 0; i < n; i++, s += src_stride, dst += dst_stride) {
            uint16_t u = (uint16_t)(s[0] | (uint16_t)(s[1] << 8));
            *dst = bm_s16_to_float((int16_t)u);
        }
        break;
    case BM_PCM_S24_3LE:
    case BM_PCM_S24_LE:      /* the fourth byte is not part of the sample */
        for (size_t i = 0; i < n; i++, s += src_stride, dst += dst_stride) {
            uint32_t u = (uint32_t)s[0] | ((uint32_t)s[1] << 8) | ((uint32_t)s[2] << 16);
            *dst = bm_s24_to_float(sext24(u));
        }
        break;
    case BM_PCM_S32_LE:
        for (size_t i = 0; i < n; i++, s += src_stride, dst += dst_stride) {
            uint32_t u = (uint32_t)s[0] | ((uint32_t)s[1] << 8) | ((uint32_t)s[2] << 16) |
                         ((uint32_t)s[3] << 24);
            /* exact for 24 significant bits; anything below is rounded to
             * the float's 24-bit mantissa */
            *dst = (bm_sample_t)((double)(int32_t)u * (1.0 / S32_SCALE));
        }
        break;
    default:
        for (size_t i = 0; i < n; i++, dst += dst_stride) *dst = 0.0f;
        break;
    }
}

static inline int32_t float_to_s32(bm_sample_t f)
{
    const double v = (double)f * S32_SCALE;
    if (!(v > -2147483648.0)) return INT32_MIN;   /* also NaN */
    if (v > 2147483647.0) return INT32_MAX;
    return (int32_t)lrint(v);
}

void bm_pcm_from_float(bm_pcm_format fmt, const bm_sample_t *src, size_t src_stride,
                       void *dst, size_t dst_stride, size_t n)
{
    uint8_t *d = dst;

    switch (fmt) {
    case BM_PCM_S16_LE:
        for (size_t i = 0; i < n; i++, src += src_stride, d += dst_stride) {
            uint16_t u = (uint16_t)bm_float_to_s16(*src);
            d[0] = (uint8_t)u;
            d[1] = (uint8_t)(u >> 8);
        }
        break;
    case BM_PCM_S24_3LE:
        for (size_t i = 0; i < n; i++, src += src_stride, d += dst_stride) {
            uint32_t u = (uint32_t)bm_float_to_s24(*src);
            d[0] = (uint8_t)u;
            d[1] = (uint8_t)(u >> 8);
            d[2] = (uint8_t)(u >> 16);
        }
        break;
    case BM_PCM_S24_LE:
        for (size_t i = 0; i < n; i++, src += src_stride, d += dst_stride) {
            uint32_t u = (uint32_t)bm_float_to_s24(*src);   /* sign-extended */
            d[0] = (uint8_t)u;
            d[1] = (uint8_t)(u >> 8);
            d[2] = (uint8_t)(u >> 16);
            d[3] = (uint8_t)(u >> 24);
        }
        break;
    case BM_PCM_S32_LE:
        for (size_t i = 0; i < n; i++, src += src_stride, d += dst_stride) {
            uint32_t u = (uint32_t)float_to_s32(*src);
            d[0] = (uint8_t)u;
            d[1] = (uint8_t)(u >> 8);
            d[2] = (uint8_t)(u >> 16);
            d[3] = (uint8_t)(u >> 24);
        }
        break;
    default:
        break;
    }
}
