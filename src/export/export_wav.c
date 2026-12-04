/*
 * export_wav.c - WAV files of an export, through the recorder's RF64 writer
 * (bm_rf64.h): plain RIFF/WAVE, switched to RF64 in place past 4 GiB, the
 * layout of docs/SESSION_FORMAT.md 5.1 with an empty `bmix` chunk (track 0,
 * no take id), which other programs skip like any unknown chunk.
 *
 * 16 bit: TPDF dither of one LSB peak (two uniform values summed) before
 * the rounding, from a fixed seed, so that an export made twice is the same
 * file.  24 bit: rounded, no dither.  Samples beyond full scale are clipped
 * by the conversion (bm_float_to_s16 / _s24); export.c counts them first.
 */
#include "export_private.h"

#include "breadmix/bm_rf64.h"

#include <stdlib.h>
#include <string.h>

typedef struct wav_writer {
    bm_export_writer base;
    bm_rf64_writer  *rf;
    uint8_t          bits;
    uint32_t         seed;
    float            l[BM_EXPORT_CHUNK], r[BM_EXPORT_CHUNK];
} wav_writer;

/* Uniform in [-0.5, 0.5) LSB of 16 bit. */
static inline float noise(uint32_t *s)
{
    *s = *s * 1664525u + 1013904223u;
    return ((float)(*s >> 8) * (1.0f / 16777216.0f) - 0.5f) * (1.0f / BM_S16_SCALE);
}

static int wav_write(bm_export_writer *bw, const float *stereo, uint32_t frames)
{
    wav_writer *w = (wav_writer *)bw;
    while (frames > 0) {
        const uint32_t n = frames < BM_EXPORT_CHUNK ? frames : BM_EXPORT_CHUNK;
        for (uint32_t i = 0; i < n; i++) {
            float a = stereo[2 * i], b = stereo[2 * i + 1];
            if (w->bits == 16) {
                a += noise(&w->seed) + noise(&w->seed);
                b += noise(&w->seed) + noise(&w->seed);
            }
            w->l[i] = a;
            w->r[i] = b;
        }
        const bm_sample_t *chans[2] = { w->l, w->r };
        int rc = bm_rf64_write(w->rf, chans, n);
        if (rc != BM_OK) return rc;
        stereo += 2 * n;
        frames -= n;
    }
    return BM_OK;
}

static int wav_close(bm_export_writer *bw, bool keep, uint64_t *bytes)
{
    wav_writer *w = (wav_writer *)bw;
    const uint64_t frames = bm_rf64_frames(w->rf);
    int rc = keep ? bm_rf64_close(w->rf) : bm_rf64_close_at(w->rf, 0);
    if (bytes) {
        uint64_t data = frames * 2u * (w->bits / 8u);
        *bytes = BM_RF64_HEADER_BYTES + data + (data & 1u);
    }
    free(w);
    return rc;
}

static const bm_export_writer_ops wav_ops = { wav_write, wav_close };

int bm_export_wav_open(bm_export_writer **out, const char *path, uint32_t sample_rate,
                       uint8_t bits)
{
    *out = NULL;
    if (bits != 16 && bits != 24) return BM_ERR_INVALID;
    wav_writer *w = calloc(1, sizeof *w);
    if (!w) return BM_ERR_NOMEM;
    w->base.ops = &wav_ops;
    w->bits = bits;
    w->seed = 0x2545F491u;
    bm_wav_format fmt = { sample_rate, 2, bits };
    bm_wav_ident ident;
    memset(&ident, 0, sizeof ident);
    int rc = bm_rf64_create(&w->rf, path, &fmt, &ident);
    if (rc != BM_OK) {
        free(w);
        return rc;
    }
    *out = &w->base;
    return BM_OK;
}

uint64_t bm_export_estimate(uint8_t format, uint8_t bits, uint16_t kbps, uint32_t sample_rate,
                            uint64_t frames)
{
    if (format == BM_EXPORT_MP3) {
        /* CBR: kbps x seconds, plus a frame of slack per second and the
         * tag; resampling changes the frames, not the bytes a second. */
        const uint64_t seconds = sample_rate ? frames / sample_rate + 1u : 1u;
        return seconds * ((uint64_t)kbps * 1000u / 8u + 1500u) + 65536u;
    }
    return BM_RF64_HEADER_BYTES + frames * 2u * (bits / 8u) + 1u;
}
