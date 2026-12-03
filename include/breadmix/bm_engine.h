/*
 * bm_engine.h - the realtime engine: what happens in one audio block.
 *
 * GLUE (phase 1; phase h owns it afterwards).  Implementation in
 * src/engine/engine.c, tests in tests/test_engine.c.
 *
 * The engine is the audio backend's process callback.  It owns no audio
 * algorithm: it drains the control queues, picks every track's source,
 * feeds the recorder, calls the mixer, gathers the meters and keeps the
 * transport, calling the modules' RT entry points in a fixed order
 * (docs/ARCHITECTURE.md, "One block").  A module that is NULL is skipped,
 * which is how the modules are tested one at a time.
 *
 * Threads: bm_engine_process runs on the audio thread.  Everything else
 * here is for control threads; the queues say who may use which end.
 */
#ifndef BREADMIX_BM_ENGINE_H
#define BREADMIX_BM_ENGINE_H

#include "bm_audio_backend.h"
#include "bm_automation.h"
#include "bm_ctl.h"
#include "bm_meters.h"
#include "bm_mixer.h"
#include "bm_playback.h"
#include "bm_recorder.h"
#include "bm_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct bm_engine bm_engine;

/* The modules the engine drives.  Not owned.  Any may be NULL. */
typedef struct bm_engine_modules {
    bm_mixer      *mixer;
    bm_recorder   *recorder;
    bm_playback   *playback;
    bm_automation *automation;
} bm_engine_modules;

typedef struct bm_engine_stats {
    uint64_t frames;               /* engine frames processed */
    uint64_t blocks;
    uint64_t xruns;                /* blocks flagged BM_BLOCK_XRUN */
    uint64_t rec_dropped_blocks;   /* blocks the recorder's ring refused */
    uint64_t rec_dropped_frames;
    uint64_t ctl_dropped;          /* commands refused: control queue full */
    uint64_t timed_dropped;        /* the same for the timed queue */
    uint64_t evt_dropped;          /* events lost: event queue full.  Only */
                                   /* BM_EVT_PARAM can be lost this way;   */
                                   /* transport and insert-retired events  */
                                   /* are held and delivered later.        */
    float    load;                 /* time in the callback / block period, */
                                   /* smoothed (meaningless in fast mode)  */
    float    load_peak;            /* highest since the last            */
                                   /* bm_engine_reset_load_peak         */
    uint32_t transport_state;      /* bm_transport_state */
    bm_frames_t transport_frame;   /* take frame; where it stopped if stopped */
} bm_engine_stats;

/* Creates the engine and its queues.  NULL when out of memory. */
bm_engine *bm_engine_create(void);

/* Stream stopped.  Does not destroy the modules. */
void bm_engine_destroy(bm_engine *e);

/*
 * Stream stopped (after the backend's open, before its start).  Tells the
 * engine the stream's shape and the modules to drive, allocates scratch
 * buffers, and resets the realtime state: every track slot unused, master
 * on outputs 0 and 1, transport stopped.  The caller then queues the
 * configuration (BM_CTL_TRACK_CONFIG, ...), which is applied in the first
 * block.
 */
int bm_engine_prepare(bm_engine *e, const bm_audio_stream_info *info,
                      const bm_engine_modules *modules);

/* The backend callback: pass it as bm_audio_config.process with the engine
 * as `user`.  Realtime thread. */
void bm_engine_process(void *engine, const bm_audio_block *block);

/*
 * The queues (bm_ctl.h):
 *   control queue  commands applied at the next block.  ONE producer at a
 *                  time: bm_app pushes under its lock.
 *   timed queue    BM_CTL_PARAM messages stamped with a take frame and, in
 *                  `aux`, the play epoch; applied in the block that
 *                  contains the frame.  ONE producer: the playback module's
 *                  reader thread.
 *   event queue    BM_EVT_* from the realtime thread.  ONE consumer.
 */
bm_ctlq *bm_engine_ctl_queue(bm_engine *e);
bm_ctlq *bm_engine_timed_queue(bm_engine *e);
bm_ctlq *bm_engine_event_queue(bm_engine *e);

/*
 * The oldest meter snapshot not read yet (about BM_METER_RATE_HZ per
 * second are produced; when nobody reads, new ones are discarded).  ONE
 * consumer.  Returns false when there is none.
 */
bool bm_engine_read_meters(bm_engine *e, bm_meter_snapshot *out);

/* Any thread. */
void bm_engine_get_stats(bm_engine *e, bm_engine_stats *out);

/* Any thread.  Restarts `load_peak`.  The one reader that reports the peak
 * (bm_app_get_status) calls it after bm_engine_get_stats; other readers of
 * the stats leave the peak alone. */
void bm_engine_reset_load_peak(bm_engine *e);

/*
 * Stream stopped (after the backend's stop).  Moves the events the realtime
 * thread was still holding (see `evt_dropped`) into the event queue, so the
 * consumer's next read sees them.  Returns how many could not be moved
 * because the queue is full: read the queue and call again.
 */
uint32_t bm_engine_flush_events(bm_engine *e);

#ifdef __cplusplus
}
#endif

#endif /* BREADMIX_BM_ENGINE_H */
