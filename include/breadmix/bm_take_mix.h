/*
 * bm_take_mix.h - what the user changed in the mix of a recorded take.
 *
 * A take is heard with the faders, pans, sends, mutes and solos of its
 * automation log.  The log is what happened and is never written again; a
 * change made afterwards ("this track is muted in this take") is an edit: a
 * value that one parameter has for the whole take, in place of what the log
 * says.  The edits of a take are in its directory (takes/NNNN/mix.json,
 * docs/SESSION_FORMAT.md); without the file the take sounds as recorded.
 *
 * Plain data and functions: no state, no locking.  src/session/take_mix.c.
 */
#ifndef BREADMIX_BM_TAKE_MIX_H
#define BREADMIX_BM_TAKE_MIX_H

#include "bm_types.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BM_TAKE_MIX_FILE "mix.json"
/* Every parameter of a full mixer (64 tracks with 12, 8 buses with 4, the
 * master's 2) is 802; the rest is for strips that have been removed. */
#define BM_TAKE_MIX_MAX  2048u

typedef struct bm_mix_edit {
    uint8_t  strip_kind;      /* bm_strip_kind */
    uint8_t  param;           /* bm_param, one that is automatable */
    uint32_t strip_id;        /* 0 for the master */
    uint32_t bus_id;          /* BM_PARAM_SEND: the bus; else 0 */
    float    value;
} bm_mix_edit;

typedef struct bm_take_mix {
    uint32_t    n;
    bm_mix_edit edit[BM_TAKE_MIX_MAX];
} bm_take_mix;

/* The edit of a parameter, or NULL. */
const bm_mix_edit *bm_take_mix_find(const bm_take_mix *m, uint8_t strip_kind, uint32_t strip_id,
                                    uint8_t param, uint32_t bus_id);

/* Makes or changes an edit (the value is clamped).  BM_ERR_INVALID when the
 * strip has no such parameter or it is not one the log holds, BM_ERR_FULL
 * when there is no room. */
int bm_take_mix_set(bm_take_mix *m, uint8_t strip_kind, uint32_t strip_id, uint8_t param,
                    uint32_t bus_id, float value);

/* Takes an edit back; false when there was none. */
bool bm_take_mix_unset(bm_take_mix *m, uint8_t strip_kind, uint32_t strip_id, uint8_t param,
                       uint32_t bus_id);

/* Reads the take's edits.  No file is BM_OK and no edits.  After an error
 * there are none either.  Entries this version does not know are left out. */
int bm_take_mix_load(const char *take_dir, bm_take_mix *out);

/* Writes them, atomically; with no edits the file is removed. */
int bm_take_mix_save(const char *take_dir, const bm_take_mix *m);

#ifdef __cplusplus
}
#endif

#endif /* BREADMIX_BM_TAKE_MIX_H */
