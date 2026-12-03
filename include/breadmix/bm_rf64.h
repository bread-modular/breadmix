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

/* ---- the header ---------------------------------------------------------- */

/*
 * Builds the 128 header bytes for a file of `frames` frames.  The file is
 * RF64 when its RIFF size no longer fits in 32 bits, or when `rf64` says it
 * already was (a file never goes back to plain WAV while it is written).
 */
void bm_rf64_build_header(uint8_t out[BM_RF64_HEADER_BYTES], const bm_wav_format *fmt,
                          const bm_wav_ident *ident, uint64_t frames, bool rf64);

/*
 * Checks 128 bytes against the layout of SESSION_FORMAT.md 5.1 and takes
 * them apart.  BM_ERR_FORMAT when they are not such a header (wrong magic,
 * impossible fmt, unknown bmix version).  `frames` is what the header's
 * size fields say, which is behind the file while a take is recorded.  The
 * out parameters may be NULL.
 */
int bm_rf64_parse_header(const uint8_t in[BM_RF64_HEADER_BYTES], bm_wav_format *fmt,
                         bm_wav_ident *ident, uint64_t *frames, bool *rf64);

/* ---- writer ------------------------------------------------------------- */

typedef struct bm_rf64_writer bm_rf64_writer;

/*
 * Creates the file (BM_ERR_EXISTS if it is there) and writes the header.
 * Samples are collected in a buffer of BM_RF64_BUFFER_BYTES and written in
 * chunks of that size (or at every flush), each at its own offset, so many
 * files can grow side by side without scattering small writes.
 */
int bm_rf64_create(bm_rf64_writer **out, const char *path,
                   const bm_wav_format *fmt, const bm_wav_ident *ident);

#define BM_RF64_BUFFER_BYTES (1u << 20)

/*
 * Appends nframes frames from planar float (bm_float_to_s24 / _s16).
 * chans[c] may be NULL: silence.  Buffered; BM_ERR_NO_SPACE when the disk
 * is full.  After an error the writer accepts no more audio (every call
 * returns that error); bm_rf64_frames_on_disk tells what the file holds and
 * bm_rf64_close_at makes it a valid file of that length or less.
 */
int bm_rf64_write(bm_rf64_writer *w, const bm_sample_t *const *chans, uint32_t nframes);

/*
 * Appends nframes frames of silence.  A long run is not written at all: the
 * file is extended (bm_file_truncate), which costs no disk time and, on a
 * file system with holes, no disk space.
 */
int bm_rf64_write_silence(bm_rf64_writer *w, uint64_t nframes);

/* Hands the buffered samples to the OS (no header rewrite, no sync). */
int bm_rf64_drain(bm_rf64_writer *w);

/* Writes buffered data, rewrites the header with the current sizes and
 * syncs: after this returns, a crash loses nothing written so far. */
int bm_rf64_flush(bm_rf64_writer *w);

/* Frames accepted so far (buffered ones included). */
uint64_t bm_rf64_frames(bm_rf64_writer *w);

/* Frames the OS has taken (the file is at least that long).  Equal to
 * bm_rf64_frames after a successful drain or flush. */
uint64_t bm_rf64_frames_on_disk(bm_rf64_writer *w);

/* Flushes and closes: the file ends with its pad byte if it needs one and
 * the header describes all of it.  NULL is allowed.  The writer is freed
 * whatever the result. */
int bm_rf64_close(bm_rf64_writer *w);

/*
 * Like bm_rf64_close, but the file gets exactly `frames` frames, which must
 * not be more than bm_rf64_frames: anything after them is cut off.  This is
 * how the recorder gives every file of a take the same length after a
 * write error, when the files got differently far.  Works after an error
 * as long as frames <= bm_rf64_frames_on_disk.
 */
int bm_rf64_close_at(bm_rf64_writer *w, uint64_t frames);

/* ---- reader ------------------------------------------------------------- */

typedef struct bm_rf64_reader bm_rf64_reader;

/* Opens a RIFF/WAVE or RF64 file written by this module (BM_ERR_FORMAT for
 * anything else).  The out parameters may be NULL.  `frames` is the count
 * in the header, limited to what the file really holds. */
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
 * Looks at an unfinished file without changing it: BM_ERR_FORMAT unless it
 * starts with a header of ours; else the format, the ident and the number
 * of whole frames the file holds going by its SIZE (the header's own size
 * fields are up to one flush interval old and are ignored).  The out
 * parameters may be NULL.
 */
int bm_rf64_probe(const char *path, bm_wav_format *fmt, bm_wav_ident *ident,
                  uint64_t *frames);

/*
 * Makes an unfinished file valid: works out the frame count from the file
 * size (ignoring a partial last frame), cuts it to at most *frames frames
 * (pass UINT64_MAX to keep all), appends the pad byte if needed, rewrites
 * the header, syncs.  On return *frames is the frame count the file now
 * has.  Can be interrupted at any point and run again.
 */
int bm_rf64_repair(const char *path, uint64_t *frames);

#ifdef __cplusplus
}
#endif

#endif /* BREADMIX_BM_RF64_H */
