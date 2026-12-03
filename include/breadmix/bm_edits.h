/*
 * bm_edits.h - what was deleted inside a take.
 *
 * Deleting a stretch of a take does not touch its track files.  It is
 * written down in the take's edits.json (docs/SESSION_FORMAT.md, section
 * 12) as a list of cuts, and whoever shows or plays the take leaves the
 * cuts out: playback is silent there (bm_playback.h), the arrangement view
 * shows a gap (bm_arrange.h).  Undo takes the last cut back, redo does it
 * again; both survive a restart because the list is in the file.
 *
 * Plain data and functions of it: no state, no locking, no thread.
 * Implementation in src/session/take_edits.c, tests in tests/test_edits.c.
 */
#ifndef BREADMIX_BM_EDITS_H
#define BREADMIX_BM_EDITS_H

#include "bm_model.h"
#include "bm_types.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BM_EDITS_FILE "edits.json"
#define BM_EDITS_MAX  4096u             /* cuts in one take, undone ones too */

/* Take frames from .. to - 1. */
typedef struct bm_span {
    bm_frames_t from, to;
} bm_span;

/* One thing the user did. */
typedef struct bm_cut {
    bm_span  span;
    uint32_t n_tracks;
    uint32_t track[BM_MAX_TRACKS];      /* track ids */
} bm_cut;

typedef struct bm_edits {
    bm_cut  *cut;                       /* oldest first */
    uint32_t n;
    uint32_t applied;                   /* the first `applied` are in force, */
                                        /* the rest were undone              */
} bm_edits;

/* { 0 } is a valid empty list too. */
void bm_edits_init(bm_edits *e);
void bm_edits_free(bm_edits *e);        /* leaves an empty list */
bool bm_edits_copy(bm_edits *dst, const bm_edits *src);     /* dst: empty */
bool bm_edits_equal(const bm_edits *a, const bm_edits *b);

/*
 * Reads <take_dir>/edits.json.  A take without one has no cuts: BM_OK.
 * BM_ERR_FORMAT when it is damaged or of a newer format, or another error;
 * `out` is empty then.
 */
int bm_edits_load(const char *take_dir, bm_edits *out);
/* Writes it, atomically. */
int bm_edits_save(const char *take_dir, const bm_edits *e);

/*
 * Cuts [from, to) out of `n` tracks.  What was undone can not be redone
 * after that.  *changed is false, and nothing was added, when all of it was
 * cut already.  BM_ERR_INVALID for an empty span or no track, BM_ERR_FULL
 * at BM_EDITS_MAX cuts.
 */
int bm_edits_cut(bm_edits *e, bm_span span, const uint32_t *tracks, uint32_t n, bool *changed);
/* False when there is nothing to undo / redo. */
bool bm_edits_undo(bm_edits *e);
bool bm_edits_redo(bm_edits *e);

/*
 * What is missing from one track: in ascending order, neither touching nor
 * overlapping.  Returns their number, with *out to be freed by the caller
 * (NULL when there is none), or BM_ERR_NOMEM.
 */
int bm_edits_spans(const bm_edits *e, uint32_t track_id, bm_span **out);

#ifdef __cplusplus
}
#endif

#endif /* BREADMIX_BM_EDITS_H */
