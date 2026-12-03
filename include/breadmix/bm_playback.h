/*
 * bm_playback.h - playing a recorded take: disk streaming and automation
 * replay.
 *
 * OWNER: phase (g).  Implementation in src/playback/, tests in
 * tests/test_playback*.c.  Phase 1 ships a stub.
 *
 * The signatures marked GLUE are called by src/engine/ and must keep their
 * shape; anything else may be added.
 *
 * Design (docs/ARCHITECTURE.md, "Playback"): a disk thread reads the take's
 * track files ahead of the play position into a lock-free ring; the
 * realtime thread takes one block per cycle from it.  The same thread reads
 * the automation log ahead and pushes each event, stamped with its take
 * frame and the current play epoch, into the engine's timed queue.
 */
#ifndef BREADMIX_BM_PLAYBACK_H
#define BREADMIX_BM_PLAYBACK_H

#include "bm_ctl.h"
#include "bm_model.h"
#include "bm_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct bm_playback bm_playback;

typedef struct bm_playback_config {
    uint32_t sample_rate;
    uint32_t block_frames;
    uint32_t ring_ms;        /* read-ahead; 0 = 2000 */
    /* The engine's timed queue (bm_engine_timed_queue): replayed automation
     * goes here.  This module is its only producer. */
    bm_ctlq *timed_queue;
} bm_playback_config;

typedef struct bm_take_info {
    uint32_t    sample_rate;
    uint8_t     bit_depth;
    bm_frames_t length;          /* frames */
    uint32_t    n_tracks;        /* track files found */
    uint32_t    n_matched;       /* of those, tracks that exist in the model */
    bool        has_automation;
    bool        recovered;       /* carries a RECOVERED marker */
} bm_take_info;

/* What bm_playback_rt_read fills in. */
typedef struct bm_playback_block {
    bm_frames_t take_frame;      /* in: first frame wanted */
    uint32_t    nframes;         /* in */
    /* in: for every track slot two buffers of nframes samples to fill
     * (bufs[slot][0] left / only channel, bufs[slot][1] right). */
    bm_sample_t *(*bufs)[BM_MAX_TRACK_CHANNELS];
    /* out: bit s set = slot s got take audio in this block.  For the other
     * slots the buffers are untouched and the engine plays silence. */
    uint64_t    filled;
    /* out: take_frame + nframes reaches or passes the end of the take. */
    bool        end;
} bm_playback_block;

typedef struct bm_playback_stats {
    bool     open;
    uint64_t underruns;      /* blocks the disk did not deliver in time */
    float    ring_fill;      /* 0..1 */
} bm_playback_stats;

bm_playback *bm_playback_create(const bm_playback_config *cfg);
void bm_playback_destroy(bm_playback *pb);

/*
 * GLUE, control thread, transport stopped.  Opens a take: its track files
 * are matched to the model's tracks by track id (a file whose track is
 * gone is not played; a stereo file plays on a stereo track).  Closes the
 * take that was open.
 */
int bm_playback_open(bm_playback *pb, const char *take_dir, const bm_model *model,
                     bm_take_info *info);

/* GLUE, control thread, transport stopped. */
void bm_playback_close(bm_playback *pb);

/*
 * GLUE, control thread, transport stopped.  Prepares to play from
 * `take_frame`: empties the ring, reads ahead, and has the automation
 * state at that frame followed by the events after it queued, all tagged
 * with `epoch` (bm_ctl.h, BM_CTL_TRANSPORT_PLAY).  Returns when enough is
 * buffered to start without an underrun.
 *
 * The timed queue has ONE producer, this module's reader thread
 * (bm_engine.h).  So locate never pushes to it itself: it tells the reader
 * thread where to go and waits until that thread has queued the state and
 * the first events and filled the ring.
 */
int bm_playback_locate(bm_playback *pb, bm_frames_t take_frame, uint32_t epoch,
                       bool replay_automation);

/*
 * GLUE, RT.  One block of take audio for every matched track.  Never
 * blocks: if the disk has not delivered, nothing is filled, the underrun is
 * counted and the transport keeps running (the position stays true).
 */
void bm_playback_rt_read(bm_playback *pb, bm_playback_block *blk);

/* GLUE, any thread. */
void bm_playback_get_stats(bm_playback *pb, bm_playback_stats *out);

#ifdef __cplusplus
}
#endif

#endif /* BREADMIX_BM_PLAYBACK_H */
