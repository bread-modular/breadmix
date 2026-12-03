/*
 * Unit tests for the sample format conversion of the Linux audio backend
 * (src/os/linux/audio/pcm_convert.c): S16_LE, S24_3LE, S24_LE, S32_LE to
 * and from the engine's float.
 */
#include "bm_test.h"

#include "../../../src/os/linux/audio/pcm_convert.h"

#include <stdint.h>
#include <stdlib.h>

static uint32_t lcg(uint32_t *s)
{
    *s = *s * 1664525u + 1013904223u;
    return *s;
}

BM_TEST(convert_names_and_sizes)
{
    BM_CHECK_EQ_U(bm_pcm_sample_bytes(BM_PCM_S16_LE), 2);
    BM_CHECK_EQ_U(bm_pcm_sample_bytes(BM_PCM_S24_3LE), 3);
    BM_CHECK_EQ_U(bm_pcm_sample_bytes(BM_PCM_S24_LE), 4);
    BM_CHECK_EQ_U(bm_pcm_sample_bytes(BM_PCM_S32_LE), 4);
    BM_CHECK_EQ_U(bm_pcm_sample_bytes(BM_PCM_FORMAT_COUNT), 0);
    BM_CHECK_STR(bm_pcm_format_name(BM_PCM_S24_3LE), "S24_3LE");
    BM_CHECK_STR(bm_pcm_format_name(BM_PCM_S32_LE), "S32_LE");
}

/* Known byte patterns, so the byte order and the sign are right. */
BM_TEST(convert_known_values)
{
    bm_sample_t f[4];

    static const uint8_t s16[] = { 0x00, 0x00, 0xFF, 0x7F, 0x00, 0x80, 0x00, 0x40 };
    bm_pcm_to_float(BM_PCM_S16_LE, s16, 2, f, 1, 4);
    BM_CHECK(f[0] == 0.0f);
    BM_CHECK(f[1] == 32767.0f / 32768.0f);
    BM_CHECK(f[2] == -1.0f);
    BM_CHECK(f[3] == 0.5f);

    static const uint8_t s24_3[] = { 0x00, 0x00, 0x00, 0xFF, 0xFF, 0x7F,
                                     0x00, 0x00, 0x80, 0x01, 0x00, 0x00 };
    bm_pcm_to_float(BM_PCM_S24_3LE, s24_3, 3, f, 1, 4);
    BM_CHECK(f[0] == 0.0f);
    BM_CHECK(f[1] == 8388607.0f / 8388608.0f);
    BM_CHECK(f[2] == -1.0f);
    BM_CHECK(f[3] == 1.0f / 8388608.0f);

    /* S24_LE: whatever the card leaves in the top byte is not the sample */
    static const uint8_t s24[] = { 0x00, 0x00, 0x40, 0x00, 0x00, 0x00, 0x40, 0xFF,
                                   0x00, 0x00, 0xC0, 0xFF, 0x00, 0x00, 0xC0, 0x00 };
    bm_pcm_to_float(BM_PCM_S24_LE, s24, 4, f, 1, 4);
    BM_CHECK(f[0] == 0.5f);
    BM_CHECK(f[1] == 0.5f);
    BM_CHECK(f[2] == -0.5f);
    BM_CHECK(f[3] == -0.5f);

    static const uint8_t s32[] = { 0x00, 0x00, 0x00, 0x40, 0x00, 0x00, 0x00, 0x80,
                                   0x00, 0x01, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0x7F };
    bm_pcm_to_float(BM_PCM_S32_LE, s32, 4, f, 1, 4);
    BM_CHECK(f[0] == 0.5f);
    BM_CHECK(f[1] == -1.0f);
    BM_CHECK(f[2] == 1.0f / 8388608.0f);               /* 24-bit LSB, on top */
    BM_CHECK(f[3] == 8388607.0f / 8388608.0f);

    /* and out again */
    uint8_t o[16];
    static const bm_sample_t g[4] = { 0.5f, -1.0f, 1.0f / 8388608.0f, -1.0f / 32768.0f };
    bm_pcm_from_float(BM_PCM_S16_LE, g, 1, o, 2, 4);
    static const uint8_t e16[] = { 0x00, 0x40, 0x00, 0x80, 0x00, 0x00, 0xFF, 0xFF };
    BM_CHECK(memcmp(o, e16, 8) == 0);
    bm_pcm_from_float(BM_PCM_S24_3LE, g, 1, o, 3, 4);
    static const uint8_t e24_3[] = { 0x00, 0x00, 0x40, 0x00, 0x00, 0x80,
                                     0x01, 0x00, 0x00, 0x00, 0xFF, 0xFF };
    BM_CHECK(memcmp(o, e24_3, 12) == 0);
    bm_pcm_from_float(BM_PCM_S24_LE, g, 1, o, 4, 4);
    static const uint8_t e24[] = { 0x00, 0x00, 0x40, 0x00, 0x00, 0x00, 0x80, 0xFF,
                                   0x01, 0x00, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0xFF };
    BM_CHECK(memcmp(o, e24, 16) == 0);
    bm_pcm_from_float(BM_PCM_S32_LE, g, 1, o, 4, 4);
    static const uint8_t e32[] = { 0x00, 0x00, 0x00, 0x40, 0x00, 0x00, 0x00, 0x80,
                                   0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0xFF, 0xFF };
    BM_CHECK(memcmp(o, e32, 16) == 0);
}

/* Every 16-bit value, and every 24-bit value in each 24-bit capable format,
 * survives card -> float -> card. */
BM_TEST(convert_round_trip_is_bit_exact)
{
    enum { N = 1 << 16 };
    uint8_t *in = malloc(N * 4), *out = malloc(N * 4);
    bm_sample_t *f = malloc(N * sizeof *f);
    BM_REQUIRE(in && out && f);

    for (uint32_t i = 0; i < N; i++) {
        in[2 * i] = (uint8_t)i;
        in[2 * i + 1] = (uint8_t)(i >> 8);
    }
    bm_pcm_to_float(BM_PCM_S16_LE, in, 2, f, 1, N);
    bm_pcm_from_float(BM_PCM_S16_LE, f, 1, out, 2, N);
    BM_CHECK(memcmp(in, out, N * 2) == 0);

    /* all 2^24 values, 2^16 at a time */
    uint32_t bad3 = 0, bad4 = 0, bad32 = 0, bad_cross = 0;
    for (uint32_t hi = 0; hi < 256; hi++) {
        for (uint32_t i = 0; i < N; i++) {
            uint32_t v = (hi << 16) | i;
            in[3 * i] = (uint8_t)v;
            in[3 * i + 1] = (uint8_t)(v >> 8);
            in[3 * i + 2] = (uint8_t)(v >> 16);
        }
        bm_pcm_to_float(BM_PCM_S24_3LE, in, 3, f, 1, N);
        bm_pcm_from_float(BM_PCM_S24_3LE, f, 1, out, 3, N);
        if (memcmp(in, out, N * 3) != 0) bad3++;

        /* the same samples written as S24_LE and as S32_LE (left-justified)
         * and read back give the same floats */
        bm_pcm_from_float(BM_PCM_S24_LE, f, 1, out, 4, N);
        for (uint32_t i = 0; i < N && !bad4; i++) {
            uint32_t v = (hi << 16) | i;
            uint8_t top = (v & 0x800000u) ? 0xFF : 0x00;
            if (out[4 * i] != (uint8_t)v || out[4 * i + 1] != (uint8_t)(v >> 8) ||
                out[4 * i + 2] != (uint8_t)(v >> 16) || out[4 * i + 3] != top)
                bad4++;
        }
        bm_pcm_from_float(BM_PCM_S32_LE, f, 1, out, 4, N);
        for (uint32_t i = 0; i < N && !bad32; i++) {
            uint32_t v = (hi << 16) | i;
            if (out[4 * i] != 0 || out[4 * i + 1] != (uint8_t)v ||
                out[4 * i + 2] != (uint8_t)(v >> 8) || out[4 * i + 3] != (uint8_t)(v >> 16))
                bad32++;
        }
        bm_sample_t *g = malloc(N * sizeof *g);
        bm_pcm_to_float(BM_PCM_S32_LE, out, 4, g, 1, N);
        if (memcmp(f, g, N * sizeof *g) != 0) bad_cross++;
        free(g);
    }
    BM_CHECK_EQ_U(bad3, 0);
    BM_CHECK_EQ_U(bad4, 0);
    BM_CHECK_EQ_U(bad32, 0);
    BM_CHECK_EQ_U(bad_cross, 0);
    free(in);
    free(out);
    free(f);
}

/* Beyond full scale: clipped, never wrapped; NaN is not a loud click. */
BM_TEST(convert_clips)
{
    static const bm_sample_t f[] = { 1.0f, 1.5f, 1e30f, -1.0f, -1.5f, -1e30f, 0.99999999f };
    uint8_t o[7 * 4];
    int32_t v[7];

    bm_pcm_from_float(BM_PCM_S16_LE, f, 1, o, 2, 7);
    for (int i = 0; i < 7; i++) v[i] = (int16_t)(uint16_t)(o[2 * i] | (o[2 * i + 1] << 8));
    BM_CHECK_EQ_I(v[0], 32767);
    BM_CHECK_EQ_I(v[1], 32767);
    BM_CHECK_EQ_I(v[2], 32767);
    BM_CHECK_EQ_I(v[3], -32768);
    BM_CHECK_EQ_I(v[4], -32768);
    BM_CHECK_EQ_I(v[5], -32768);

    bm_pcm_from_float(BM_PCM_S24_3LE, f, 1, o, 3, 7);
    for (int i = 0; i < 7; i++) {
        uint32_t u = (uint32_t)o[3 * i] | ((uint32_t)o[3 * i + 1] << 8) |
                     ((uint32_t)o[3 * i + 2] << 16);
        v[i] = (int32_t)(u ^ 0x800000u) - 0x800000;
    }
    BM_CHECK_EQ_I(v[0], 8388607);
    BM_CHECK_EQ_I(v[2], 8388607);
    BM_CHECK_EQ_I(v[3], -8388608);
    BM_CHECK_EQ_I(v[5], -8388608);

    bm_pcm_from_float(BM_PCM_S32_LE, f, 1, o, 4, 7);
    for (int i = 0; i < 7; i++)
        v[i] = (int32_t)((uint32_t)o[4 * i] | ((uint32_t)o[4 * i + 1] << 8) |
                         ((uint32_t)o[4 * i + 2] << 16) | ((uint32_t)o[4 * i + 3] << 24));
    BM_CHECK_EQ_I(v[0], INT32_MAX);
    BM_CHECK_EQ_I(v[1], INT32_MAX);
    BM_CHECK_EQ_I(v[2], INT32_MAX);
    BM_CHECK_EQ_I(v[3], INT32_MIN);
    BM_CHECK_EQ_I(v[4], INT32_MIN);
    BM_CHECK_EQ_I(v[5], INT32_MIN);

    const bm_sample_t nan_in[1] = { NAN };
    for (int fmt = 0; fmt < BM_PCM_FORMAT_COUNT; fmt++) {
        memset(o, 0x55, sizeof o);
        bm_pcm_from_float((bm_pcm_format)fmt, nan_in, 1, o, 4, 1);
        uint32_t nb = bm_pcm_sample_bytes((bm_pcm_format)fmt);
        bm_sample_t back;
        bm_pcm_to_float((bm_pcm_format)fmt, o, nb, &back, 1, 1);
        BM_CHECK(back == -1.0f);
    }
}

/* Rounding to nearest, and symmetric: a quiet signal does not get a DC
 * offset from the conversion. */
BM_TEST(convert_rounds_to_nearest)
{
    uint8_t o[4];
    const bm_sample_t lsb16 = 1.0f / 32768.0f;
    const bm_sample_t in[4] = { 0.4f * lsb16, 0.6f * lsb16, -0.4f * lsb16, -0.6f * lsb16 };
    static const int16_t want[4] = { 0, 1, 0, -1 };
    for (int i = 0; i < 4; i++) {
        bm_pcm_from_float(BM_PCM_S16_LE, &in[i], 1, o, 2, 1);
        BM_CHECK_EQ_I((int16_t)(uint16_t)(o[0] | (o[1] << 8)), want[i]);
    }
}

/* Strides: channels are picked out of, and put into, interleaved frames,
 * and nothing else in the frame is touched. */
BM_TEST(convert_interleaving)
{
    enum { CH = 3, N = 100 };
    uint32_t seed = 1;
    for (int fmt = 0; fmt < BM_PCM_FORMAT_COUNT; fmt++) {
        const uint32_t nb = bm_pcm_sample_bytes((bm_pcm_format)fmt);
        const size_t frame = (size_t)nb * CH;
        uint8_t dev[N * CH * 4], back[N * CH * 4];
        bm_sample_t planar[CH][N], inter[N * CH];

        /* random 16-bit-exact samples in every format's own layout */
        bm_sample_t src[N * CH];
        for (uint32_t i = 0; i < N * CH; i++)
            src[i] = (bm_sample_t)(int16_t)(lcg(&seed) >> 16) / 32768.0f;
        bm_pcm_from_float((bm_pcm_format)fmt, src, 1, dev, nb, N * CH);

        /* device -> planar, channel by channel */
        for (uint32_t c = 0; c < CH; c++)
            bm_pcm_to_float((bm_pcm_format)fmt, dev + c * nb, frame, planar[c], 1, N);
        uint32_t bad = 0;
        for (uint32_t i = 0; i < N; i++)
            for (uint32_t c = 0; c < CH; c++)
                if (planar[c][i] != src[i * CH + c]) bad++;
        BM_CHECK_EQ_U(bad, 0);

        /* device -> interleaved float (what a second card's thread does) */
        for (uint32_t c = 0; c < CH; c++)
            bm_pcm_to_float((bm_pcm_format)fmt, dev + c * nb, frame, inter + c, CH, N);
        BM_CHECK(memcmp(inter, src, sizeof src) == 0);

        /* planar -> device; only channel 1 written: the rest stays */
        memset(back, 0xAA, sizeof back);
        bm_pcm_from_float((bm_pcm_format)fmt, planar[1], 1, back + nb, frame, N);
        for (uint32_t i = 0; i < N; i++) {
            if (memcmp(back + i * frame + nb, dev + i * frame + nb, fmt == BM_PCM_S24_LE ? 3 : nb))
                bad++;
            for (uint32_t b = 0; b < nb; b++)
                if (back[i * frame + b] != 0xAA || back[i * frame + 2 * nb + b] != 0xAA) bad++;
        }
        BM_CHECK_EQ_U(bad, 0);
    }
}

BM_TEST_MAIN("alsa-conv",
             BM_CASE(convert_names_and_sizes),
             BM_CASE(convert_known_values),
             BM_CASE(convert_round_trip_is_bit_exact),
             BM_CASE(convert_clips),
             BM_CASE(convert_rounds_to_nearest),
             BM_CASE(convert_interleaving))
