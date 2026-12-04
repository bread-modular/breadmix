/*
 * bm_playback.h - playing a recorded take: disk streaming and automation
 * replay.
 *
 * OWNER: phase (g).  Implementation in src/playback/ (playback.c: the
 * stream; replay_log.c: the automation log reader), tests in
 * tests/test_playback*.c.
 *
 * The signatures marked GLUE are called by src/engine/ and must keep their
 * shape; anything else may be added.
 *
 * Design (docs/ARCHITECTURE.md, "Playback"): a reader thread streams the
 * take's track files ahead of the play position into a lock-free ring, in
 * records of one block stamped with their take frame; the realtime thread
 * takes the record of the block it is about to play.  It never touches the
 * disk, never locks and never allocates.  A record that is not there yet is
 * a block of silence and a counted underrun; the position keeps moving, so
 * the audio is in its place again as soon as the reader has caught up.  The
 * same thread reads the automation log ahead and pushes each event, stamped
 * with its take frame and the current play epoch, into the engine's timed
 * queue.
 */
#ifndef BREADMIX_BM_PLAYBACK_H
#define BREADMIX_BM_PLAYBACK_H

#include "bm_automation.h"
#include "bm_ctl.h"
#include "bm_edits.h"
#include "bm_model.h"
#include "bm_rf64.h"
#include "bm_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct bm_playback bm_playback;

/* The last frames of a take are faded out over this time, so a take that
 * was stopped in the middle of a sound does not end with a click. */
#define BM_PLAYBACK_TAIL_MS 10u

/* What was deleted inside a take (bm_edits.h) is silence.  What is left
 * fades out over this time before it and fades in over it behind it. */
#define BM_PLAYBACK_CUT_FADE_MS 5u

typedef struct bm_playback_config {
    uint32_t sample_rate;
    uint32_t block_frames;
    uint32_t ring_ms;        /* read-ahead; 0 = 2000 */
    /* The engine's timed queue (bm_engine_timed_queue): replayed automation
     * goes here.  This module is its only producer.  May be NULL (no
     * automation is replayed). */
    bm_ctlq *timed_queue;
    /* Added by phase (g); 0 = the default. */
    uint32_t prefill_ms;         /* buffered before a play may start; 0 = 60 */
    uint32_t locate_timeout_ms;  /* longest bm_playback_locate waits; 0 = 2000 */
} bm_playback_config;

typedef struct bm_take_info {
    uint32_t    sample_rate;
    uint8_t     bit_depth;
    bm_frames_t length;          /* frames */
    uint32_t    n_tracks;        /* track files found */
    uint32_t    n_matched;       /* of those, tracks that exist in the model */
    bool        has_automation;
    bool        recovered;       /* carries a RECOVERED marker */
    /* Added by phase (g). */
    uint32_t    n_unreadable;    /* track files that are missing (take.json  */
                                 /* names them), are not track files or     */
                                 /* belong to another take: they play as    */
                                 /* silence                                 */
    uint32_t    n_short;         /* track files shorter than the take: the  */
                                 /* missing end plays as silence            */
    char        problem[96];     /* the first such file, for a message; ""  */
    int         edits_error;     /* why edits.json could not be read (then  */
                                 /* the take plays as it was recorded)      */
} bm_take_info;

/* What bm_playback_rt_read fills in. */
typedef struct bm_playback_block {
    bm_frames_t take_frame;      /* in: first frame wanted (of the play's own */
                                 /* count when it loops: bm_playback_set_loop) */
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
    /* Added by phase (g).  All count from bm_playback_create. */
    uint64_t underrun_frames;    /* the same in frames (they were silence) */
    uint64_t read_errors;        /* reads of a track file that failed: that  */
                                 /* stretch of that track is silence         */
    uint64_t late_records;       /* blocks the reader delivered after their  */
                                 /* time (the other side of an underrun)     */
    uint64_t auto_events;        /* automation messages queued               */
    uint64_t auto_late;          /* of those, queued after their frame had   */
                                 /* been played (applied at once, late)      */
    float    ring_fill_min;      /* lowest fill a block found since the last */
                                 /* locate, once the play had its prefill:   */
                                 /* the reader's headroom.  1 before a play  */
    uint64_t queued_frames;      /* frames waiting in the ring now           */
    bm_frames_t auto_pos;        /* every automation event before this take  */
                                 /* frame is queued (the take's end when it  */
                                 /* has none): what read_pos is for the audio */
    bm_frames_t read_pos;        /* the reader's position: every frame of    */
                                 /* the play before it has been delivered    */
    uint64_t frames_read;        /* frames read from disk, per track file    */
    double   last_locate_ms;     /* time the last locate took until it was   */
                                 /* ready                                    */
} bm_playback_stats;

bm_playback *bm_playback_create(const bm_playback_config *cfg);
void bm_playback_destroy(bm_playback *pb);

/*
 * GLUE, control thread, transport stopped.  Opens a take: its track files
 * are matched to the model's tracks by track id (a file whose track is
 * gone is not played; a stereo file plays on a stereo track, a mono file
 * on a mono track).  Closes the take that was open.
 *
 * BM_ERR_NOT_FOUND when the directory holds no track file that can be
 * read, BM_ERR_STATE for a take that still has its RECORDING marker (it
 * must be repaired first), BM_ERR_UNSUPPORTED when the take's sample rate
 * is not the engine's (v1 does not convert).  A take of which SOME files
 * are missing or damaged opens: those tracks are silent and `info` says
 * how many.  `info` may be NULL.
 */
int bm_playback_open(bm_playback *pb, const char *take_dir, const bm_model *model,
                     bm_take_info *info);

/* GLUE, control thread, transport stopped. */
void bm_playback_close(bm_playback *pb);

/*
 * Control thread, any time.  The strips changed (a track or bus was added,
 * removed or changed between mono and stereo): match the open take's files
 * and its automation to the model again.  A track that was removed stops
 * playing with the next block; its automation stops with the events not
 * yet queued.
 */
void bm_playback_set_model(bm_playback *pb, const bm_model *model);

/*
 * Control thread, any time.  The cuts of the open take are now these
 * (bm_playback_open reads them from the take's edits.json itself).  They
 * hold for what is read from now on: what is in the ring already (up to
 * ring_ms) plays as it was, unless a locate follows.  BM_ERR_NOMEM leaves
 * the cuts as they were.
 */
int bm_playback_set_edits(bm_playback *pb, const bm_edits *edits);

/*
 * Control thread, any time.  The loop of the plays located from now on:
 * once a play that began before `end` reaches it, the frames from `start`
 * to `end` - 1 repeat until the play is stopped (it never ends by itself).
 * `end` beyond the take is its end; end <= start (after that) is no loop.
 * What it comes to for the open take is returned in *eff_start, *eff_end
 * (either may be NULL; 0, 0 for none): the engine has to be given exactly
 * that (BM_CTL_TRANSPORT_LOOP) before it is told to play.
 *
 * A play that loops is counted in its own frames (bm_ctl.h,
 * bm_loop_take_frame): the frame bm_playback_rt_read is asked for, the
 * stamps of the replayed automation and read_pos / auto_pos in the stats
 * go on past the loop's end; the take frame of each is
 * bm_loop_take_frame(frame, *eff_start, *eff_end).  At the loop's end the
 * audio fades out and in again over BM_PLAYBACK_CUT_FADE_MS, and every
 * parameter the loop changes is set back to its value at `start`.
 */
void bm_playback_set_loop(bm_playback *pb, bm_frames_t start, bm_frames_t end,
                          bm_frames_t *eff_start, bm_frames_t *eff_end);

/*
 * GLUE, control thread, transport stopped.  Prepares to play from
 * `take_frame`: empties the ring, reads ahead, and has the automation
 * state at that frame followed by the events after it queued, all tagged
 * with `epoch` (bm_ctl.h, BM_CTL_TRANSPORT_PLAY).  Returns BM_OK when
 * enough is buffered to start without an underrun, BM_ERR_TIMEOUT when the
 * disk did not deliver that within `locate_timeout_ms` (the reader goes
 * on; a play started now begins with silence), BM_ERR_STATE when no take
 * is open.
 *
 * The timed queue has ONE producer, this module's reader thread
 * (bm_engine.h).  So locate never pushes to it itself: it tells the reader
 * thread where to go and waits until that thread has queued the state and
 * the first events and filled the ring.
 *
 * It is bm_playback_locate_begin followed by bm_playback_wait_ready.
 */
int bm_playback_locate(bm_playback *pb, bm_frames_t take_frame, uint32_t epoch,
                       bool replay_automation);

/*
 * The two halves, for a caller that must not wait for the disk (bm_app
 * holds its lock).  bm_playback_locate_begin only leaves the request for
 * the reader thread and returns.  bm_playback_wait_ready waits up to
 * `timeout_ms` (0 = just look) and tells whether the last request is ready
 * to play.  A position at or beyond the end of the take is ready at once.
 */
int bm_playback_locate_begin(bm_playback *pb, bm_frames_t take_frame, uint32_t epoch,
                             bool replay_automation);
bool bm_playback_wait_ready(bm_playback *pb, uint32_t timeout_ms);

/*
 * Whether the reader thread has taken up the last request of
 * bm_playback_locate_begin: it has emptied the ring for the new place and
 * will not do so again until the next request.  Only then may the engine
 * be told to play, ready or not: the ring is emptied by the reader thread,
 * which must not happen under a realtime thread that reads it.  (A reader
 * that is held up in a read for the place before comes to the request when
 * that read returns.)  Also true when no take is open.
 */
bool bm_playback_locate_taken(bm_playback *pb);

/*
 * GLUE, RT.  One block of take audio for every matched track.  Never
 * blocks: if the disk has not delivered, nothing is filled, the underrun is
 * counted and the transport keeps running (the position stays true).
 */
void bm_playback_rt_read(bm_playback *pb, bm_playback_block *blk);

/* GLUE, any thread. */
void bm_playback_get_stats(bm_playback *pb, bm_playback_stats *out);

/* ------------------------------------------------------------------------
 * Shared with offline rendering (bm_render.h).
 *
 * The take's files as bm_playback_open finds them, and the fades it puts on
 * them, so that a take rendered offline is the take as it plays.  Implemented
 * in src/playback/take_files.c.
 * --------------------------------------------------------------------- */

typedef struct bm_take_file {
    bm_rf64_reader *r;
    uint32_t        track_id;
    uint32_t        channels;    /* 1 or 2 */
    uint64_t        frames;
    char            name[40];    /* "track-0007.wav" */
} bm_take_file;

typedef struct bm_take_files {
    bm_take_file file[BM_MAX_TRACKS];   /* in the order of their names */
    uint32_t     n;
    uint32_t     n_chans;
    bm_frames_t  length;         /* of the longest file: the take's length */
    uint32_t     sample_rate;
} bm_take_files;

/*
 * Any thread.  Opens the readable track files of a take, as
 * bm_playback_open does (take.json first, then the directory; files of
 * another take are left out).  `sample_rate` 0: the first file's rate is
 * the take's.  BM_ERR_NOT_FOUND (no such directory, or no track file),
 * BM_ERR_STATE (RECORDING marker), BM_ERR_UNSUPPORTED (a file of another
 * rate), BM_ERR_FORMAT (none of the files can be read), BM_ERR_NOMEM.
 * `info` (may be NULL) gets sample_rate, bit_depth, length, n_tracks,
 * recovered, n_unreadable, n_short and problem; the rest is 0.  On error
 * nothing is open.
 */
int bm_take_files_open(bm_take_files *tf, const char *take_dir, uint32_t sample_rate,
                       bm_take_info *info);
void bm_take_files_close(bm_take_files *tf);     /* leaves it empty */

/* The fades, in frames, at this rate: of a take's end
 * (BM_PLAYBACK_TAIL_MS, at least 1) and on either side of a cut
 * (BM_PLAYBACK_CUT_FADE_MS). */
uint32_t bm_playback_tail_frames(uint32_t sample_rate);
uint32_t bm_playback_cut_fade_frames(uint32_t sample_rate);

/*
 * Any thread, RT-safe.  `s` holds `n` samples of one channel from take
 * frame `at`.  _cuts silences the cuts (bm_edits_spans: ascending, not
 * touching) with `fade` frames of fade-out before and fade-in after each;
 * _tail fades out the last `tail_frames` frames before `end`.  Both depend
 * on the frame alone, never on where a read began.
 */
void bm_playback_fade_cuts(bm_sample_t *s, bm_frames_t at, uint32_t n, const bm_span *cut,
                           int n_cuts, uint32_t fade);
void bm_playback_fade_tail(bm_sample_t *s, bm_frames_t at, uint32_t n, bm_frames_t end,
                           uint32_t tail_frames);

/* ------------------------------------------------------------------------
 * The automation log, as playback reads it (src/playback/replay_log.c).
 *
 * Written against docs/SESSION_FORMAT.md, section 6, and nothing else: it
 * shares no code with the module that writes the log.  Not thread-safe: one
 * thread at a time per log.
 * --------------------------------------------------------------------- */

typedef struct bm_replay_log bm_replay_log;

typedef struct bm_replay_seek_info {
    uint64_t first_record;   /* where the scan began (index of a record) */
    uint64_t scanned;        /* records read to build the state          */
    uint64_t probes;         /* records looked at by the binary searches */
    bool     from_keyframe;  /* the scan began at a key frame group      */
} bm_replay_seek_info;

/* Opens <take_dir>/automation.bmal.  BM_ERR_NOT_FOUND when the take has
 * none, BM_ERR_FORMAT when it is not a log or of a later format. */
int bm_replay_log_open(bm_replay_log **out, const char *take_dir);
void bm_replay_log_close(bm_replay_log *log);   /* NULL is allowed */

/* Valid records in the log, and its key frame interval in frames. */
uint64_t bm_replay_log_records(const bm_replay_log *log);
uint32_t bm_replay_log_interval(const bm_replay_log *log);

/*
 * The state at `take_frame`: the last value of every parameter that has a
 * record at or before that frame, one event each, up to `max` (their
 * `frame` is set to take_frame, their flags to BM_AUTO_VALID), in the
 * order the parameters first appear in the log.  Returns their number or a
 * negative bm_err.  The log is then positioned on the first record after
 * take_frame.
 *
 * It does not read the log from its start: the place is found by binary
 * search (records have one size and are in frame order) and the scan
 * begins at the last key frame group at or before the frame, which holds
 * every parameter.  With the writer's key frame once a minute that is at
 * most a minute of events, whatever the length of the take.  A log without
 * key frames where they should be is still read correctly, from further
 * back.  `info` (may be NULL) tells what it cost.
 */
int bm_replay_log_seek(bm_replay_log *log, bm_frames_t take_frame,
                       bm_auto_event *state, int max, bm_replay_seek_info *info);

/* The next event in file order without consuming it: BM_OK, or
 * BM_ERR_NOT_FOUND at the end, or another bm_err.  Key frame records are
 * passed over: they repeat what the reader already knows. */
int bm_replay_log_peek(bm_replay_log *log, bm_auto_event *out);
/* Consumes the event bm_replay_log_peek showed. */
void bm_replay_log_advance(bm_replay_log *log);

/* Where the next bm_replay_log_peek reads, and going back there: a loop
 * plays the same stretch of the log again without searching for it. */
uint64_t bm_replay_log_tell(const bm_replay_log *log);
void bm_replay_log_rewind(bm_replay_log *log, uint64_t place);

#ifdef __cplusplus
}
#endif

#endif /* BREADMIX_BM_PLAYBACK_H */
