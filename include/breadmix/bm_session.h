/*
 * bm_session.h - session directories: session.json save / load, listing
 * sessions and takes.
 *
 * OWNER: phase (d).  Implementation in src/session/, tests in
 * tests/test_session*.c.  Phase 1 ships a stub.
 *
 * The signatures marked GLUE are called by src/engine/app.c and must keep
 * their shape; anything else may be added.
 *
 * These are functions of (directory, bm_model): they hold no state and do
 * no locking; bm_app calls them with its lock held.  On-disk layout:
 * docs/SESSION_FORMAT.md.
 */
#ifndef BREADMIX_BM_SESSION_H
#define BREADMIX_BM_SESSION_H

#include "bm_model.h"
#include "bm_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * GLUE.  Creates a new session directory (it must not exist or must be
 * empty) with a takes/ subdirectory and writes session.json from `model`.
 */
int bm_session_create(const char *session_dir, const bm_model *model);

/* GLUE. Creates a clone named by the snapshot under `root` (which must
 * already exist). `name` is a single validated path component. The snapshot
 * supplies the clone's model and display name; `source_dir` is the open
 * session. The caller keeps its take files stable if including takes. No
 * existing destination is replaced; session.json is published last. */
int bm_session_clone(const char *root, const char *name, const char *source_dir,
                     const bm_model *snapshot, bool include_takes);

/*
 * GLUE.  Writes <session_dir>/session.json from `model`, atomically
 * (bm_fs_write_atomic); the previous file is kept as session.json.bak.
 */
int bm_session_save(const char *session_dir, const bm_model *model);

/*
 * GLUE.  Reads session.json into `model` (which is initialised first, so
 * members the file lacks get their defaults).  Sets model->session_dir and
 * session_name.  BM_ERR_NOT_FOUND when there is no session there,
 * BM_ERR_FORMAT when the file is not a session or of a newer major format.
 */
int bm_session_load(const char *session_dir, bm_model *model);

typedef struct bm_session_entry {
    char    name[BM_NAME_LEN];
    char    dir[BM_PATH_LEN];
    int64_t mtime_ms;             /* of session.json */
} bm_session_entry;

/* GLUE.  The sessions directly under `root`, newest first.  Returns the
 * number found (which may exceed max) or a negative bm_err. */
int bm_session_list(const char *root, bm_session_entry *out, int max);

typedef struct bm_take_entry {
    uint32_t    number;           /* takes/0001 -> 1 */
    char        name[BM_NAME_LEN]; /* optional display name, not a path */
    char        dir[BM_PATH_LEN];
    int64_t     start_unix_ms;
    bm_frames_t length;           /* frames; 0 if unknown */
    uint32_t    sample_rate;
    uint32_t    n_tracks;
    bool        recording;        /* RECORDING marker: unfinished */
    bool        recovered;        /* RECOVERED marker */
} bm_take_entry;

/*
 * GLUE.  The takes of a session in ascending number.  Returns the number
 * found (which may exceed max) or a negative bm_err.
 *
 * A take's length is not in take.json (docs/SESSION_FORMAT.md): it is the
 * frame count of its track files.  This function gets it by calling
 * bm_rf64_open (bm_rf64.h, phase c) on the take's first track file and
 * reports `length` 0 when that fails for any reason, including
 * BM_ERR_NOT_IMPLEMENTED while phase c's reader is still a stub; this
 * module's own tests must accept 0 until then.
 */
int bm_session_list_takes(const char *session_dir, bm_take_entry *out, int max);

/* Saves the display name of a finished take without changing its recording. */
int bm_session_take_rename(const char *take_dir, const char *name);

/* The ids of the tracks a take recorded, as its take.json has them.
 * Returns the number found (which may exceed max) or BM_ERR_FORMAT. */
int bm_session_take_tracks(const char *take_dir, uint32_t *ids, int max);
/* UUID from take.json; false (and empty output) for legacy/invalid metadata. */
bool bm_session_take_uuid(const char *take_dir, char out[33]);

/*
 * Deletes a take, in two steps.  _discard renames its directory to one that
 * is not a take any more (its path goes to `trash`): that is done at once,
 * and whole or not at all.  _remove then deletes the files in it, which for
 * a long take can take a while.  BM_ERR_NOT_FOUND when there is no such
 * take.  The caller has made sure that nobody records or plays it.
 */
int bm_session_take_discard(const char *session_dir, uint32_t number, char *trash, size_t trash_len);
int bm_session_trash_remove(const char *trash);
/* What a crash between the two left over. */
void bm_session_trash_empty(const char *session_dir);

#ifdef __cplusplus
}
#endif

#endif /* BREADMIX_BM_SESSION_H */
