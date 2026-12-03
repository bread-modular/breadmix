/*
 * bm_automation.h - automation: capture while recording, the event log on
 * disk, reading it back, the .mid export.
 *
 * OWNER: phase (f).  Implementation in src/automation/, tests in
 * tests/test_automation*.c.  Phase (g) uses the reader below to replay a
 * take.
 *
 * The signatures marked GLUE are called by src/engine/ and must keep their
 * shape; anything else may be added.
 *
 * While a take is recorded, every change of an automatable parameter
 * (bm_param_is_automatable: gain, pan, mute, solo, send level) that the
 * realtime thread applies is stamped with the take frame of the block it
 * took effect in and handed to bm_automation_rt_capture.  The stamp comes
 * from the same counter as the audio that goes to the recorder, so audio
 * and automation cannot drift apart.  A writer thread appends the events to
 * `automation.bmal` (format: docs/SESSION_FORMAT.md, "Automation log").
 */
#ifndef BREADMIX_BM_AUTOMATION_H
#define BREADMIX_BM_AUTOMATION_H

#include "bm_ctl.h"
#include "bm_model.h"
#include "bm_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * One event, as stored: by strip id and bus id, never by slot (slots are a
 * run-time detail).  The members are in file order; the 24-byte record of
 * docs/SESSION_FORMAT.md is this struct written little-endian.
 */
typedef struct bm_auto_event {
    bm_frames_t frame;        /* take frame */
    uint32_t    strip_id;     /* track / bus id; 0 for the master */
    uint8_t     strip_kind;   /* bm_strip_kind */
    uint8_t     param;        /* bm_param */
    uint8_t     flags;        /* BM_AUTO_* */
    uint8_t     reserved;     /* 0 */
    float       value;
    uint32_t    bus_id;       /* for BM_PARAM_SEND: the bus; else 0 */
} bm_auto_event;

enum {
    /* Part of a full snapshot of every parameter (written at frame 0 and
     * then once a minute), so a seek never has to read from the start. */
    BM_AUTO_KEYFRAME = 1u << 0,
    /* Set in every record that was really written: a record of zero bytes
     * (a file that grew but whose data never reached the disk) is thereby
     * recognisably not an event. */
    BM_AUTO_VALID = 1u << 7
};

/* ---- capture (while recording) ----------------------------------------- */

typedef struct bm_automation bm_automation;

typedef struct bm_automation_config {
    uint32_t sample_rate;
    uint32_t queue_events;    /* RT -> writer queue size; 0 = 131072 (4 MiB) */
} bm_automation_config;

bm_automation *bm_automation_create(const bm_automation_config *cfg);
void bm_automation_destroy(bm_automation *a);

/*
 * GLUE, control thread, before the engine is told to record and after
 * bm_recorder_start created `take_dir`.  Creates <take_dir>/automation.bmal
 * with its header (`take_uuid` and `start_unix_ms` are the take's, the same
 * values bm_recorder_start got in its bm_take_spec), writes the value of
 * every automatable parameter in `model` as the key frame at take frame 0
 * and remembers the model's slot -> id tables for the events to come.
 *
 * Durability (docs/SESSION_FORMAT.md, section 2): before it returns BM_OK
 * this function has synced automation.bmal and then the take directory
 * (bm_file_sync, bm_dir_sync).  The recorder did the same for its own
 * files and for takes/; nobody else syncs the log.
 */
int bm_automation_start(bm_automation *a, const char *take_dir, const bm_model *model,
                        const uint8_t take_uuid[16], int64_t start_unix_ms);

/*
 * Control thread, between bm_automation_start and the moment the engine is
 * told to record, with nothing able to change `model` or the control queue
 * until that message has been pushed.  bm_automation_start has written files
 * since it saw the model, and faders may have moved meanwhile: every
 * parameter that differs from the key frame at frame 0 is logged again, as
 * an ordinary event at frame 0.  Does not touch the disk.
 */
void bm_automation_update_start(bm_automation *a, const bm_model *model);

/*
 * GLUE, RT.  A BM_CTL_PARAM message was applied at `take_frame` while
 * recording.  Queues it for the writer; never blocks.  If the queue is full
 * the event is dropped and counted, but the parameter's newest value is
 * remembered and logged as soon as there is room (or at the stop), stamped
 * with the frame at that moment: an overload costs the detail of a move,
 * not its end.
 */
void bm_automation_rt_capture(bm_automation *a, bm_frames_t take_frame,
                              const bm_ctl_msg *msg);

/*
 * GLUE, control thread, after the engine has stopped.  Writes what is
 * queued, drops events at or beyond `take_frames`, syncs and closes the
 * log.  An error means that events were lost (the disk failed or is full);
 * the log is valid up to there all the same.
 */
int bm_automation_stop(bm_automation *a, bm_frames_t take_frames);

/* Events lost because the queue was full or the disk refused them, since
 * create (should stay 0). */
uint64_t bm_automation_dropped(bm_automation *a);

/* Any thread.  How full the queue is, 0..1 (back-pressure for tests that
 * run faster than real time). */
float bm_automation_queue_fill(bm_automation *a);

/* ---- the log: reading --------------------------------------------------- */

typedef struct bm_autolog bm_autolog;

/* Parameters a take can have at most: room for bm_autolog_seek's state. */
#define BM_AUTOLOG_MAX_STATE \
    (BM_MAX_TRACKS * (4 + BM_MAX_BUSES) + BM_MAX_BUSES * 4 + 2)

/* Opens <take_dir>/automation.bmal.  BM_ERR_NOT_FOUND when the take has
 * none, BM_ERR_FORMAT when it is not a log.  One reader per object; any
 * number may read the same file, also while it is being recorded (they see
 * what was there when they opened it). */
int bm_autolog_open(bm_autolog **out, const char *take_dir);
void bm_autolog_close(bm_autolog *log);

/* The sample rate the log's frames count at. */
uint32_t bm_autolog_sample_rate(const bm_autolog *log);

/*
 * Positions the log at `take_frame` and reports the state there: the last
 * value of every parameter at or before that frame, up to `max` events
 * (their `frame` is set to take_frame).  Returns the number of state events
 * or a negative bm_err.  bm_autolog_next then yields the events after
 * take_frame.
 */
int bm_autolog_seek(bm_autolog *log, bm_frames_t take_frame, bm_auto_event *state, int max);

/* The next event in time order: BM_OK, BM_ERR_NOT_FOUND at the end, BM_ERR_IO
 * when the file cannot be read.
 * Key frame events are skipped (they repeat what is already known). */
int bm_autolog_next(bm_autolog *log, bm_auto_event *out);

/* ---- export ------------------------------------------------------------- */

/*
 * GLUE, control thread.  Writes <take_dir>/automation.mid from the log: a
 * Standard MIDI File, one track per strip, controller numbers as in
 * docs/SESSION_FORMAT.md, "MIDI export".  Called on stop, and again by
 * hand for a take that recovery repaired.  `sample_rate` 0 = as the log
 * says.  Replaces the file atomically; memory does not grow with the log.
 *
 * The log holds ids only.  `model` supplies what the file needs besides:
 * the strips' names (track name events) and the order of the buses (which
 * controller a send gets).  A strip of the log that `model` no longer has
 * is exported under the name "track <id>" / "bus <id>"; a send to a bus
 * that `model` no longer has is left out.  `take_number` goes into the
 * file's first text event.
 */
int bm_automation_export_mid(const char *take_dir, uint32_t sample_rate,
                             const bm_model *model, uint32_t take_number);

#ifdef __cplusplus
}
#endif

#endif /* BREADMIX_BM_AUTOMATION_H */
