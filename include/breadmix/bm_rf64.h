/*
 * bm_rf64.h - WAV / RF64 files: writer, reader, repair.
 *
 * OWNER: phase (c).  Implementation in src/recorder/, tests in
 * tests/test_rf64*.c.  Phase 1 ships a stub (BM_ERR_NOT_IMPLEMENTED).
 * Used by the recorder (c) and by playback (g).  Not RT-safe: disk threads
 * only.
 *
 * The byte layout is fixed by docs/SESSION_FORMAT.md, "Track files": a
 * 128-byte header (RIFF or RF64, a JUNK chunk that becomes ds64, fmt, the
 * private `bmix` chunk, data) followed by interleaved little-endian PCM.
 * A file starts as plain RIFF/WAVE and is switched to RF64 in place when it
 * passes 4 GiB; every header rewrite leaves a file that is valid as it is.
 */
#ifndef BREADMIX_BM_RF64_H
#define BREADMIX_BM_RF64_H

#include "bm_types.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BM_RF64_HEADER_BYTES 128u

typedef struct bm_wav_format {
    uint32_t sample_rate;
    uint16_t channels;        /* 1 or 2 */
    uint16_t bit_depth;       /* 16 or 24, integer PCM */
} bm_wav_format;

/* The private `bmix` chunk: which take and track a file belongs to, so the
 * recovery pass needs nothing but the file itself. */
typedef struct bm_wav_ident {
    uint32_t track_id;
    uint8_t  take_uuid[16];
    int64_t  start_unix_ms;   /* wall clock at the take's first frame */
} bm_wav_ident;

/* ---- writer ------------------------------------------------------------- */

typedef struct bm_rf64_writer bm_rf64_writer;

/* Creates the file (BM_ERR_EXISTS if it is there) and writes the header. */
int bm_rf64_create(bm_rf64_writer **out, const char *path,
                   const bm_wav_format *fmt, const bm_wav_ident *ident);

/* Appends nframes frames from planar float (bm_float_to_s24 / _s16).
 * Buffered; BM_ERR_NO_SPACE when the disk is full. */
int bm_rf64_write(bm_rf64_writer *w, const bm_sample_t *const *chans, uint32_t nframes);

/* Appends nframes frames of silence. */
int bm_rf64_write_silence(bm_rf64_writer *w, uint64_t nframes);

/* Writes buffered data, rewrites the header with the current sizes and
 * syncs: after this returns, a crash loses nothing written so far. */
int bm_rf64_flush(bm_rf64_writer *w);

/* Frames written so far. */
uint64_t bm_rf64_frames(bm_rf64_writer *w);

/* Flushes and closes.  NULL is allowed. */
int bm_rf64_close(bm_rf64_writer *w);

/* ---- reader ------------------------------------------------------------- */

typedef struct bm_rf64_reader bm_rf64_reader;

/* Opens a RIFF/WAVE or RF64 file written by this module (BM_ERR_FORMAT for
 * anything else).  The out parameters may be NULL. */
int bm_rf64_open(bm_rf64_reader **out, const char *path, bm_wav_format *fmt,
                 bm_wav_ident *ident, uint64_t *frames);

/* Reads up to nframes frames starting at frame `pos` into planar float.
 * Returns the frames read (fewer only at the end of the file) or a negative
 * bm_err. */
int64_t bm_rf64_read(bm_rf64_reader *r, uint64_t pos, bm_sample_t *const *chans,
                     uint32_t nframes);

void bm_rf64_reader_close(bm_rf64_reader *r);

/* ---- repair (the recovery pass) ---------------------------------------- */

/*
 * Makes an unfinished file valid: works out the frame count from the file
 * size (ignoring a partial last frame), cuts it to at most *frames frames
 * (pass UINT64_MAX to keep all), rewrites the header, syncs.  On return
 * *frames is the frame count the file now has.
 */
int bm_rf64_repair(const char *path, uint64_t *frames);

#ifdef __cplusplus
}
#endif

#endif /* BREADMIX_BM_RF64_H */
