/*
 * export_private.h - what the files of src/export/ share:
 *
 *   export.c         the jobs, the thread, the directories
 *   export_wav.c     WAV / RF64 files (through bm_rf64.h), 16-bit dither
 *   export_mp3.c     MP3 files through LAME, loaded with bm_dl_open
 *   export_render.c  bm_export_render_source: the offline renderer
 *
 * A writer takes interleaved stereo float, BM_EXPORT_CHUNK frames or fewer
 * at a time, and writes to a file that is complete and synced after a
 * successful close.
 */
#ifndef BM_EXPORT_PRIVATE_H
#define BM_EXPORT_PRIVATE_H

#include "breadmix/bm_export.h"

#include <stddef.h>
#include <stdint.h>

typedef struct bm_export_writer bm_export_writer;

/* ---- export_wav.c ---------------------------------------------------------- */

/* bits 16 (TPDF dither, the same noise for the same file every time) or 24. */
int bm_export_wav_open(bm_export_writer **out, const char *path, uint32_t sample_rate,
                       uint8_t bits);

/* ---- export_mp3.c ---------------------------------------------------------- */

typedef struct bm_lame bm_lame;

/* NULL: not found (or "" was asked for).  `version` gets LAME's. */
bm_lame *bm_lame_load(const char *path, char *version, size_t version_len);
void bm_lame_unload(bm_lame *l);
/* Constant bit rate, joint stereo.  Above 48 kHz the file is resampled to
 * 48000 (44100 for the 44.1 kHz family): MP3 has no higher rates. */
int bm_export_mp3_open(bm_export_writer **out, bm_lame *l, const char *path,
                       uint32_t sample_rate, uint16_t kbps);
/* The sample rate an MP3 of this input gets. */
uint32_t bm_export_mp3_rate(uint32_t sample_rate);

/* ---- either ------------------------------------------------------------------ */

typedef struct bm_export_writer_ops {
    int  (*write)(bm_export_writer *w, const float *stereo, uint32_t frames);
    /* keep: complete and sync the file; else just close it (the caller
     * removes it).  Frees the writer either way. */
    int  (*close)(bm_export_writer *w, bool keep, uint64_t *bytes);
} bm_export_writer_ops;

struct bm_export_writer {
    const bm_export_writer_ops *ops;
};

static inline int bm_export_writer_write(bm_export_writer *w, const float *stereo, uint32_t n)
{
    return w->ops->write(w, stereo, n);
}

static inline int bm_export_writer_close(bm_export_writer *w, bool keep, uint64_t *bytes)
{
    return w ? w->ops->close(w, keep, bytes) : BM_OK;
}

/* Bytes a file of `frames` stereo frames will take, a little more for MP3
 * (for the free space check before an export starts). */
uint64_t bm_export_estimate(uint8_t format, uint8_t bits, uint16_t kbps, uint32_t sample_rate,
                            uint64_t frames);

#endif /* BM_EXPORT_PRIVATE_H */
