/*
 * bm_export.h - audio files made from a take: the master, every track's
 * stem, or one track, over the whole take or an exact range of frames, as
 * WAV (16 or 24 bit; RF64 past 4 GiB) or MP3 (LAME, when it is installed).
 *
 * OWNER: the export (src/export/, tests/test_export*.c).  The server
 * (src/server/export_routes.c) turns its commands and routes into these
 * calls (docs/PROTOCOL.md, section 10); the files are made by the offline
 * renderer (bm_render.h) through a bm_export_source.
 *
 * One thread of its own ("bm-export", normal priority) does all the work:
 * rendering, encoding, writing.  Nothing here runs on, waits for or locks
 * anything of the realtime thread, the recorder or bm_app: the mix it
 * renders is a copy taken when the export is asked for
 * (bm_export_snapshot).  Memory is fixed per job, whatever the length of
 * the take (docs/ARCHITECTURE.md, section 19).
 *
 * Files go to <session>/exports/<name>/, a directory that is first written
 * as <session>/exports/.<name>.part/ and renamed when every file in it is
 * complete and synced: a directory without the leading dot is a finished
 * export, and a crash or a failure leaves no half file under a final name.
 * Names are made here, never taken from a client.
 */
#ifndef BREADMIX_BM_EXPORT_H
#define BREADMIX_BM_EXPORT_H

#include "bm_app.h"   /* bm_model, bm_take_values, bm_lane: the types only */
#include "bm_types.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BM_EXPORT_MAX_JOBS   32u    /* remembered: queued, running, ended */
#define BM_EXPORT_MAX_QUEUED  8u    /* waiting at once; more: BM_ERR_FULL */
#define BM_EXPORT_MAX_FILES  (BM_MAX_TRACKS + 1u)
#define BM_EXPORT_CHUNK      4096u  /* frames rendered and written at a time */
#define BM_EXPORT_NAME_LEN   96u
/* Kept free on the disk beside what an export will write, so that an
 * export never takes the room a recording needs. */
#define BM_EXPORT_RESERVE    (1ull << 30)

typedef enum bm_export_format {
    BM_EXPORT_WAV = 0,
    BM_EXPORT_MP3 = 1
} bm_export_format;

typedef enum bm_export_what {
    BM_EXPORT_MASTER = 0,     /* one file: the master as playback plays it */
    BM_EXPORT_STEMS  = 1,     /* one file per track of the take (and the master
                               * too with `with_master`) */
    BM_EXPORT_TRACK  = 2      /* one file: the stem of `track_id` */
} bm_export_what;

typedef enum bm_export_state {
    BM_EXPORT_QUEUED = 0,
    BM_EXPORT_RUNNING,
    BM_EXPORT_DONE,
    BM_EXPORT_FAILED,
    BM_EXPORT_CANCELLED
} bm_export_state;

/* The mix as playback would hear it at the moment of the request. */
typedef struct bm_export_snapshot {
    bm_model       model;
    bm_take_values take_mix;      /* bm_app_get_take_mix; its edits count only
                                   * when take_mix.take is the exported take */
    bm_lane        muted[BM_LANES_MAX];
    uint32_t       n_muted;
    bool           automation;    /* bm_transport_info.automation_replay */
} bm_export_snapshot;

typedef struct bm_export_request {
    char        session_dir[BM_PATH_LEN];   /* absolute */
    uint32_t    take;
    uint32_t    sample_rate;      /* of the take */
    uint8_t     what;             /* bm_export_what */
    bool        with_master;      /* BM_EXPORT_STEMS: the master as well */
    uint32_t    track_id;         /* BM_EXPORT_TRACK */
    bm_frames_t from, to;         /* take frames [from, to), from < to */
    uint8_t     format;           /* bm_export_format */
    uint8_t     bits;             /* WAV: 16 (dithered) or 24 */
    uint16_t    kbps;             /* MP3: 128, 160, 192, 256 or 320 (CBR) */
    /* The tracks of the take (BM_EXPORT_STEMS), and the names their files
     * get: from the model, "" for a track that is not in it any more. */
    uint32_t    n_tracks;
    uint32_t    track_ids[BM_MAX_TRACKS];
    char        track_names[BM_MAX_TRACKS][BM_NAME_LEN];
} bm_export_request;

/* ---- where the audio comes from ---------------------------------------------
 *
 * One `open` per file, all read in step, BM_EXPORT_CHUNK frames at a time.
 * `read` returns frames (> 0), 0 at the end, a negative bm_err on failure;
 * stereo float, interleaved, unclamped.  The default source is the offline
 * renderer (bm_export_render_source); tests give their own.
 */
typedef struct bm_export_target {
    uint8_t  kind;                /* 0: the master, 1: a track's stem */
    uint32_t track_id;
} bm_export_target;

typedef struct bm_export_source {
    void   *user;
    int     (*open)(void *user, const bm_export_request *rq, const bm_export_snapshot *snap,
                    bm_export_target target, void **handle, char *why, size_t why_len);
    int64_t (*read)(void *handle, float *stereo, uint32_t max_frames);
    void    (*close)(void *handle);
} bm_export_source;

/* The renderer of bm_render.h; when this build has none, every open fails
 * with BM_ERR_UNSUPPORTED. */
const bm_export_source *bm_export_render_source(void);
bool bm_export_have_renderer(void);

/* ---- the module ----------------------------------------------------------- */

typedef struct bm_export bm_export;

typedef struct bm_export_config {
    const bm_export_source *source;   /* NULL: bm_export_render_source() */
    /* The LAME library: NULL looks in the usual places (libmp3lame.so.0,
     * libmp3lame.0.dylib, Homebrew and MacPorts), "" means no MP3. */
    const char *mp3_lib;
    uint64_t    reserve_bytes;        /* 0: BM_EXPORT_RESERVE */
    /* Writing speed while a take is being recorded (bytes a second, 0:
     * 16 MiB/s), so that the recorder keeps the disk. */
    uint64_t    recording_rate;
} bm_export_config;

/* Starts the thread.  NULL when out of memory or no thread. */
bm_export *bm_export_create(const bm_export_config *cfg);
/* Cancels what runs (its files are removed), forgets the rest, joins. */
void bm_export_destroy(bm_export *e);

typedef struct bm_export_caps {
    bool renderer;                /* the build has the offline renderer */
    bool mp3;                     /* LAME was found */
    char mp3_version[32];         /* its version, "" without */
} bm_export_caps;
void bm_export_get_caps(bm_export *e, bm_export_caps *out);

/*
 * Queues an export; the request and the snapshot are copied.  `id` (never
 * 0, never reused while the process lives) names it from then on.
 * BM_ERR_INVALID: a request that makes no sense (range, bits, kbps, what);
 * BM_ERR_UNSUPPORTED: MP3 without LAME, or no renderer; BM_ERR_FULL: too
 * many waiting; BM_ERR_NOMEM.
 */
int bm_export_submit(bm_export *e, const bm_export_request *rq, const bm_export_snapshot *snap,
                     uint32_t *id);

/* Stops a queued or running export; its files are removed.  BM_ERR_NOT_FOUND:
 * no such export; BM_ERR_STATE: it has ended already. */
int bm_export_cancel(bm_export *e, uint32_t id);

/* Cancels it if needed, removes its files from the disk and forgets it.
 * BM_ERR_NOT_FOUND: no such export. */
int bm_export_delete(bm_export *e, uint32_t id);

/* Changes whenever anything that bm_export_list shows changes (progress at
 * most a few times a second). */
uint32_t bm_export_revision(bm_export *e);

/* A take is being recorded: write slowly (bm_export_config.recording_rate). */
void bm_export_set_recording(bm_export *e, bool recording);

typedef struct bm_export_file_info {
    char     name[BM_EXPORT_NAME_LEN];   /* [A-Za-z0-9._-], no leading dot */
    uint8_t  kind;                       /* bm_export_target.kind */
    uint32_t track_id;
    uint64_t bytes;                      /* once done */
    uint64_t clipped;                    /* samples beyond full scale */
    float    peak;                       /* highest |sample|, 1.0 = full scale */
} bm_export_file_info;

typedef struct bm_export_info {
    uint32_t          id;
    uint8_t           state;             /* bm_export_state */
    int               err;               /* BM_EXPORT_FAILED: a bm_err */
    char              error[160];        /* BM_EXPORT_FAILED: why, in English */
    double            progress;          /* 0..1 */
    int64_t           created_ms;        /* wall clock */
    bm_export_request rq;                /* as asked for (track_names left out) */
    char              dir[BM_PATH_LEN];  /* the final directory */
    uint32_t          n_files;
    bm_export_file_info files[BM_EXPORT_MAX_FILES];
} bm_export_info;

/* The exports of one session (NULL: all), oldest first, at most `max`.
 * Returns how many there are (may exceed max). */
int bm_export_list(bm_export *e, const char *session_dir, bm_export_info *out, int max);

/*
 * The path of a finished file, for a download: `name` must be one of the
 * export's files, and the export of the given session and done.
 * BM_ERR_NOT_FOUND otherwise.  `format` gets its bm_export_format.
 */
int bm_export_file_path(bm_export *e, const char *session_dir, uint32_t id, const char *name,
                        char *path, size_t path_len, uint8_t *format);

/* Short names, for messages: "master", "stems", "track"; "wav", "mp3";
 * "queued", "running", "done", "failed", "cancelled". */
const char *bm_export_what_name(uint8_t what);
const char *bm_export_format_name(uint8_t format);
const char *bm_export_state_name(uint8_t state);

#ifdef __cplusplus
}
#endif

#endif /* BREADMIX_BM_EXPORT_H */
