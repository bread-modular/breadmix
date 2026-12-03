/*
 * peaks.h - the peak cache of one track file: min/max pairs at three
 * resolutions, built from the track file itself (docs/SESSION_FORMAT.md,
 * "Peak cache").  Private to src/arrange/ and its tests.
 *
 * Nothing here knows the recorder.  A track file that is still being
 * recorded is read like any other file, up to the frames the OS already has
 * (the recorder hands over its samples four times per flush interval), so
 * the recorder neither does anything for the cache nor can be harmed by it.
 */
#ifndef BM_ARRANGE_PEAKS_H
#define BM_ARRANGE_PEAKS_H

#include "breadmix/bm_platform.h"
#include "breadmix/bm_types.h"

#define BM_PK_LEVELS     3u
#define BM_PK_HEADER     64u
#define BM_PK_FORMAT     1u
/* Level L holds one min/max pair per channel per 2^BM_PK_SHIFT(L) frames:
 * 256, 4096, 65536. */
#define BM_PK_SHIFT(L)   (8u + 4u * (uint32_t)(L))
#define BM_PK_MAX_K      30u
#define BM_PK_MAX_COLS   4096u

/* A column without audio (beyond what is known): min > max. */
#define BM_PK_NONE_MIN   INT16_MAX
#define BM_PK_NONE_MAX   INT16_MIN

/* ---- the track file ------------------------------------------------------ */

typedef struct bm_pk_audio {
    bm_file *f;
    uint32_t sample_rate;
    uint32_t track_id;
    uint16_t channels;       /* 1 or 2 */
    uint16_t bytes;          /* per sample: 2 or 3 */
    uint32_t frame_bytes;
    uint8_t  uuid[16];
} bm_pk_audio;

int  bm_pk_audio_open(bm_pk_audio *a, const char *path);
void bm_pk_audio_close(bm_pk_audio *a);
/* Whole frames the file holds, going by its size (the header of a file that
 * is being recorded is behind).  Negative bm_err on failure. */
int64_t bm_pk_audio_frames(const bm_pk_audio *a);

/* ---- building -------------------------------------------------------------- */

typedef struct bm_pk_builder bm_pk_builder;

/* Opens the track file and starts a new cache `base`.p0 .p1 .p2 (replacing
 * what is there), which is marked incomplete until bm_pk_finish. */
int  bm_pk_begin(bm_pk_builder **out, const char *audio_path, const char *base);

/*
 * Takes in audio up to take frame `upto` (which the file must already hold),
 * at most about max_bytes of it.  Returns the frames taken in, 0 when there
 * is nothing left to do, or a negative bm_err (the cache is then useless).
 * Finished bins are in the OS when it returns.
 */
int64_t bm_pk_feed(bm_pk_builder *b, uint64_t upto, size_t max_bytes);

/* Frames taken in so far, and the bins of each level that a reader may use. */
uint64_t bm_pk_frames(const bm_pk_builder *b);
void     bm_pk_bins(const bm_pk_builder *b, uint64_t bins[BM_PK_LEVELS]);
const bm_pk_audio *bm_pk_source(const bm_pk_builder *b);

/*
 * The take is `total` frames long and complete.  Takes in what is missing,
 * goes back if the file was cut shorter than what was already taken in,
 * writes the last, partial bins, syncs, and marks the cache complete.
 * `total` frames must be in the file.
 */
int  bm_pk_finish(bm_pk_builder *b, uint64_t total);

/* Without bm_pk_finish before it the cache stays incomplete (and is built
 * anew by whoever opens the take next).  NULL is allowed. */
void bm_pk_end(bm_pk_builder *b);

/* ---- using it ---------------------------------------------------------------- */

/* Whether `base` is a complete cache of exactly this track file at `frames`
 * frames. */
bool bm_pk_valid(const char *base, const bm_pk_audio *a, uint64_t frames);

/* Whether the files of the cache are there (not whether they are good). */
bool bm_pk_present(const char *base);

/* What a query needs; a plain value, so it can be copied under a lock and
 * used without it. */
typedef struct bm_pk_view {
    char     audio[BM_PATH_LEN];
    char     base[BM_PATH_LEN];
    uint16_t channels;
    bool     complete;                /* the cache; then bins include the last, partial ones */
    uint64_t frames;                  /* the take's length (complete), else what is cached */
    uint64_t bins[BM_PK_LEVELS];
} bm_pk_view;

/*
 * Fills out[n][channels][2] with the min / max of n columns of 2^k frames,
 * the first of which starts at frame first * 2^k.  A column is the exact
 * min / max of its frames: from the cache for k >= 8, from the audio itself
 * for k < 8 (at most n * 128 frames are read).  Columns beyond the known
 * audio are BM_PK_NONE.  A column whose range is only partly known is the
 * min / max of the known part.  `known` (may be NULL) gets the number of
 * frames that were taken into account, from frame 0.
 */
int bm_pk_query(const bm_pk_view *v, uint32_t k, uint64_t first, uint32_t n,
                int16_t *out, uint64_t *known);

/* The 16-bit value a 24-bit (or 16-bit) sample counts as: the min is rounded
 * down, the max up, so a peak is never smaller in the cache than it is. */
int16_t bm_pk_floor16(int32_t v, uint16_t bytes);
int16_t bm_pk_ceil16(int32_t v, uint16_t bytes);

#endif /* BM_ARRANGE_PEAKS_H */
