/*
 * bm_recorder.h - multi-track recording to disk, and crash recovery.
 *
 * OWNER: phase (c).  Implementation in src/recorder/, tests in
 * tests/test_recorder*.c and tests/test_recover*.c.  Phase 1 ships a stub.
 *
 * The signatures marked GLUE are called by src/engine/ and must keep their
 * shape; anything else may be added.
 *
 * Design (docs/ARCHITECTURE.md, "Recording"): the realtime thread copies
 * each block of the armed tracks' pre-fader input into ONE lock-free ring
 * as one record (a header with the take frame, then the samples); a disk
 * thread turns records into per-track RF64 files, flushes headers and data
 * every few seconds, and writes silence wherever a record is missing, so
 * every file always has the same length and stays aligned to the sample
 * clock whatever the disk does.
 *
 * When the disk fails or fills up the disk thread stops the take by itself:
 * it brings every file to the same length, closes them as valid files and
 * reports the reason in bm_recorder_stats.error.  The realtime thread is
 * never held up; blocks offered after that are refused.
 */
#ifndef BREADMIX_BM_RECORDER_H
#define BREADMIX_BM_RECORDER_H

#include "bm_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct bm_recorder bm_recorder;

typedef struct bm_recorder_config {
    uint32_t sample_rate;
    uint32_t block_frames;
    uint32_t max_channels;       /* most channels a take can have;        */
                                 /* 0 = BM_MAX_TRACKS * 2                 */
    uint32_t ring_ms;            /* audio the ring can hold while the disk */
                                 /* stalls, at max_channels (a take with   */
                                 /* fewer channels has in proportion more  */
                                 /* time); 0 = 4000                        */
    uint32_t flush_interval_ms;  /* header rewrite + sync; 0 = 2000       */
} bm_recorder_config;

/* One recorded track of a take. */
typedef struct bm_take_track {
    uint32_t track_id;           /* file: track-<id, 4 digits>.wav */
    uint8_t  channels;           /* 1 or 2 */
    char     name[BM_NAME_LEN];  /* for take.json only */
} bm_take_track;

/*
 * What to record.  The tracks are in ascending SLOT order, which is the
 * order in which the engine passes their channels to bm_recorder_rt_write
 * (track 0 left, track 0 right, track 1 ...).
 */
typedef struct bm_take_spec {
    char          dir[BM_PATH_LEN];    /* the take directory; must not exist */
    uint8_t       take_uuid[16];
    int64_t       start_unix_ms;       /* wall clock at record start */
    uint32_t      sample_rate;
    uint8_t       bit_depth;           /* 16 or 24 */
    uint32_t      n_tracks;
    bm_take_track tracks[BM_MAX_TRACKS];
} bm_take_spec;

typedef struct bm_recorder_stats {
    bool     active;             /* between start and stop */
    uint64_t frames_written;     /* take frames given to the files, silence */
                                 /* included (up to one flush interval of   */
                                 /* them may not be synced yet); after stop */
                                 /* or an error: the length of the take     */
    uint64_t bytes_written;      /* audio bytes, all files */
    uint64_t dropped_blocks;     /* blocks the ring refused (disk too slow) */
    uint64_t dropped_frames;     /* frames replaced by silence */
    float    ring_fill;          /* 0..1 now */
    float    ring_fill_peak;     /* 0..1 highest since start */
    int      error;              /* BM_OK, or what stopped the disk thread */
                                 /* (BM_ERR_NO_SPACE, BM_ERR_IO)           */
    /* Added by phase (c); everything above is as phase 1 defined it. */
    uint64_t silence_frames;     /* frames of silence the disk thread put   */
                                 /* in for dropped blocks; equals           */
                                 /* dropped_frames once the take has stopped */
    bool     disk_known;         /* the two numbers below are valid */
    uint64_t disk_free_bytes;    /* on the take's volume, at the last flush */
    double   seconds_left;       /* recording time left for THIS take before */
                                 /* it is stopped for lack of space; -1 when */
                                 /* unknown or no take is active             */
} bm_recorder_stats;

/* Control thread.  Allocates the ring (and touches its pages). */
bm_recorder *bm_recorder_create(const bm_recorder_config *cfg);

/* Control thread, transport stopped. */
void bm_recorder_destroy(bm_recorder *r);

/*
 * GLUE, control thread.  Creates the take directory, the RECORDING marker,
 * take.json and one file per track, and starts the disk thread.  Only after
 * this has returned BM_OK does bm_app tell the engine to record.
 *
 * Everything is synced before it returns (each file, the take directory,
 * the directory above it).  When it fails, what it created is removed
 * again.  BM_ERR_EXISTS if the directory is there, BM_ERR_STATE if a take
 * is active, BM_ERR_NO_SPACE if the disk is too full to start.
 */
int bm_recorder_start(bm_recorder *r, const bm_take_spec *spec);

/*
 * GLUE, RT.  One block: `nframes` frames starting at `take_frame`, for
 * `n_chans` channels in take order.  chans[c] may be NULL (track without an
 * input): silence is recorded.  Returns false when the ring had no room;
 * the block is then counted as dropped and the disk thread fills the gap
 * with silence.  Never blocks.
 */
bool bm_recorder_rt_write(bm_recorder *r, bm_frames_t take_frame, uint32_t nframes,
                          const bm_sample_t *const *chans, uint32_t n_chans);

/*
 * GLUE, control thread, after the engine has reported that it stopped.
 * Writes what is left in the ring, pads every file with silence to exactly
 * `take_frames` frames (the length the engine counted), finalises the
 * headers, removes the RECORDING marker and stops the disk thread.
 *
 * If the take was stopped early by an error (bm_recorder_stats.error) that
 * error is returned; the files are then valid at the length
 * bm_recorder_stats.frames_written, shorter than take_frames, and the
 * marker is removed all the same.  Only when closing the files itself
 * failed does the marker stay, so that the recovery pass repairs the take
 * the next time the session is opened.
 */
int bm_recorder_stop(bm_recorder *r, bm_frames_t take_frames);

/*
 * Control thread.  For a take that bm_recorder_start made and that was then
 * not recorded after all (the automation log could not be started, the
 * engine could not be told): ends it and removes its directory with
 * everything in it, so that no take of zero frames stays in the session.
 * Only for a take that received no audio; bm_recorder_start made the
 * directory, so nothing older can be in it.
 */
int bm_recorder_cancel(bm_recorder *r);

/* GLUE, any thread. */
void bm_recorder_get_stats(bm_recorder *r, bm_recorder_stats *out);

/* ---- disk space ---------------------------------------------------------- */

/*
 * A take is never allowed to fill the disk.  At every flush the disk thread
 * looks at the free space of the take's volume; when less than the RESERVE
 * is left it stops the take while there is still room to do it properly:
 * everything it has taken from the ring is written, the files are closed
 * complete and equal in length, and bm_recorder_stats.error becomes
 * BM_ERR_NO_SPACE.
 * bm_recorder_start refuses (BM_ERR_NO_SPACE) when the reserve is not free
 * to begin with.
 *
 * The default reserve is 64 MiB plus ten seconds of the take.
 */
uint64_t bm_recorder_default_reserve(uint32_t sample_rate, uint32_t bit_depth,
                                     uint32_t channels);

/* Control thread, no take active.  Sets the reserve for the takes that
 * follow; 0 = the default again.  (Tests use small values.) */
void bm_recorder_set_disk_reserve(bm_recorder *r, uint64_t bytes);

/*
 * How long a take of `channels` channels could record into `dir` (or, when
 * it does not exist yet, the nearest directory above it that does) before
 * it would be stopped: (free bytes - default reserve) / bytes per second.
 * For the status display before a take starts; during a take use
 * bm_recorder_stats.seconds_left.  Either out parameter may be NULL.
 */
int bm_recorder_time_left(const char *dir, uint32_t sample_rate, uint32_t bit_depth,
                          uint32_t channels, uint64_t *free_bytes, double *seconds);

/* ---- recovery ----------------------------------------------------------- */

typedef struct bm_recover_report {
    uint32_t takes_scanned;
    uint32_t takes_repaired;     /* had a RECORDING marker */
    uint32_t files_repaired;
    uint32_t files_failed;       /* could not be repaired (listed in the log) */
    uint64_t frames_kept;        /* length of the last repaired take */
} bm_recover_report;

/*
 * Repairs one take that was cut short by a crash or power loss (it still
 * has its RECORDING marker): brings every track file to the common length,
 * rewrites their headers, cuts the automation log to that length, replaces
 * the marker by RECOVERED.  A take without the marker is left untouched.
 * Steps: docs/SESSION_FORMAT.md, "Recovery".
 */
int bm_recover_take(const char *take_dir, bm_recover_report *report);

/* GLUE.  Runs bm_recover_take on every take of a session; called when a
 * session is opened and at daemon start. */
int bm_recover_session(const char *session_dir, bm_recover_report *report);

#ifdef __cplusplus
}
#endif

#endif /* BREADMIX_BM_RECORDER_H */
