/*
 * bm_transport.h - the transport: stopped, playing, recording, and every
 * way from one to another.
 *
 * OWNER: phase (g).  Implementation in src/transport/transport.c, tests in
 * tests/test_transport.c.
 *
 * This is the ONE place where the transport's states and transitions are
 * defined.  It is pure logic: no lock, no thread, no clock, no disk, no
 * queue.  bm_app owns one bm_tp, calls into it with its mutex held, and
 * carries out what it asks for; the unit test drives the same code against
 * a simulated engine with random commands.
 *
 * Why it is more than three states.  The control side does not switch the
 * transport, it asks the realtime thread to, and learns a block later (or
 * much later) that it happened.  Meanwhile more commands arrive, from
 * several browser tabs and MIDI, and the engine may have stopped by itself
 * at the end of a take.  So the transport is kept as three separate things:
 *
 *   engine     what the realtime thread is doing, as its events have told;
 *   in flight  the one command that was sent and is not yet confirmed.
 *              There is never more than one: nothing is sent while one is
 *              in flight, so the engine's answer is never ambiguous;
 *   wanted     what the user asked for last: stopped, recording, or
 *              playing from a position.
 *
 * Commands only change what is wanted (or are refused).  bm_tp_next then
 * names the one thing to do now to bring the engine there, and the engine's
 * events move things on.  Any order of commands therefore ends with the
 * engine doing what was asked last, and what is shown to the user
 * (bm_tp_shown) never contradicts what the engine will be doing.
 *
 * The rules, complete:
 *
 *   engine     wanted                      bm_tp_next
 *   ---------  --------------------------  ------------------------------
 *   any        (a command is in flight)    nothing: wait for the event
 *   recording  recording                   nothing
 *   recording  stopped                     STOP
 *   playing    playing, this position      nothing
 *   playing    anything else               STOP (a seek is stop, locate,
 *                                          play: the reader's ring may only
 *                                          be refilled while nobody reads)
 *   stopped    stopped                     nothing
 *   stopped    recording                   RECORD
 *   stopped    playing, not located        LOCATE (a new play epoch)
 *   stopped    playing, locate begun       WAIT (is the disk ready?)
 *   stopped    playing, located            PLAY
 *
 *   command    refused (BM_ERR_STATE) when ...       else wanted becomes
 *   ---------  ------------------------------------  --------------------
 *   record     anything is wanted, in flight or      recording
 *              running: only from a full stop
 *   play       recording (no overdubbing)            playing from there
 *   seek       recording                             playing from there if
 *                                                    playing was wanted;
 *                                                    else only the
 *                                                    position moves
 *   stop       never                                 stopped
 *
 *   event                          effect
 *   -----------------------------  -----------------------------------------
 *   recording / playing            confirms the command in flight
 *   stopped, by command            confirms STOP; after a recording the take
 *                                  is to be finished (bm_tp_result)
 *   stopped, by itself (the take   the engine is stopped; a STOP in flight
 *   ended)                         will find it so and is forgotten; if
 *                                  this play was still wanted, stopped is
 *                                  wanted now and the position rewinds
 */
#ifndef BREADMIX_BM_TRANSPORT_H
#define BREADMIX_BM_TRANSPORT_H

#include "bm_session.h"
#include "bm_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum bm_tp_do {
    BM_TP_NOTHING = 0,
    BM_TP_STOP,        /* send BM_CTL_TRANSPORT_STOP; then bm_tp_sent */
    BM_TP_RECORD,      /* send BM_CTL_TRANSPORT_RECORD; then bm_tp_sent */
    BM_TP_LOCATE,      /* open `take` if it is not the open one and start a */
                       /* locate at `frame` for `epoch`; then bm_tp_located */
    BM_TP_WAIT,        /* look whether the locate is ready; then bm_tp_ready */
    BM_TP_PLAY         /* send BM_CTL_TRANSPORT_PLAY(frame, epoch); then    */
                       /* bm_tp_sent                                        */
} bm_tp_do;

typedef struct bm_tp_step {
    bm_tp_do    what;
    uint32_t    take;
    bm_frames_t frame;
    uint32_t    epoch;
} bm_tp_step;

/* What an engine event means for the owner. */
typedef struct bm_tp_result {
    bool        finish_take;   /* a recording ended: close its files */
    bm_frames_t take_frames;   /* its length, as the engine counted */
    bool        play_ended;    /* the wanted play reached the end of its take */
    bool        changed;       /* what bm_tp_shown / bm_tp_position say changed */
} bm_tp_result;

typedef struct bm_tp {
    uint8_t     engine;        /* bm_transport_state */
    uint8_t     in_flight;     /* bm_tp_do: STOP, RECORD or PLAY; 0 = none */
    uint8_t     want;          /* bm_transport_state */
    uint8_t     locate;        /* 0 none, 1 begun, 2 ready */
    bool        pos_from_engine;   /* the position is where the engine stops */
    uint32_t    serial;        /* of the wanted play target */
    uint32_t    take;          /* the position: wanted play target, or where */
    bm_frames_t frame;         /* the transport stands                       */
    uint32_t    locate_serial; /* the target the locate was made for */
    uint32_t    play_serial;   /* the target the engine plays / was sent */
    uint32_t    play_take;
    uint32_t    epoch;
} bm_tp;

/* Everything stopped, position (0, 0).  Also after the engine restarted. */
void bm_tp_init(bm_tp *t);

/* ---- commands: BM_OK or BM_ERR_STATE --------------------------------- */

int bm_tp_record(bm_tp *t);
int bm_tp_play(bm_tp *t, uint32_t take, bm_frames_t frame);
int bm_tp_seek(bm_tp *t, uint32_t take, bm_frames_t frame);
int bm_tp_stop(bm_tp *t);

/* ---- carrying it out ---------------------------------------------------- */

/* The one thing to do now.  Call it again after reporting how that went,
 * until it says BM_TP_NOTHING, a send fails or the locate is not ready. */
void bm_tp_next(const bm_tp *t, bm_tp_step *step);

/* After BM_TP_STOP / _RECORD / _PLAY: whether the command got into the
 * queue.  If not, nothing changes and bm_tp_next asks for it again; a
 * RECORD that cannot be sent is given up (stopped is wanted). */
void bm_tp_sent(bm_tp *t, const bm_tp_step *step, bool ok);

/* After BM_TP_LOCATE: BM_OK when the locate was begun.  An error (the take
 * cannot be opened) ends the wish to play: stopped is wanted. */
void bm_tp_located(bm_tp *t, const bm_tp_step *step, int rc);

/* After BM_TP_WAIT: whether the disk is ready (or the owner will not wait
 * any longer). */
void bm_tp_ready(bm_tp *t, bool ready);

/* An event of the engine (BM_EVT_TRANSPORT): its new state, the take frame
 * it carries and whether the engine stopped by itself. */
void bm_tp_event(bm_tp *t, bm_transport_state state, bm_frames_t take_frame,
                 bool by_itself, bm_tp_result *out);

/*
 * The engine's state read from the engine itself, for the case that an
 * event was lost (its queue overflowed for a long time): takes `state` as
 * the truth and forgets the command in flight.  Like an event otherwise.
 */
void bm_tp_resync(bm_tp *t, bm_transport_state state, bm_frames_t take_frame,
                  bm_tp_result *out);

/* ---- what to show ----------------------------------------------------- */

/* The state for the user: recording while a recording runs, is being
 * started or is being stopped; else what is wanted. */
bm_transport_state bm_tp_shown(const bm_tp *t);

/* True when the engine is doing what is wanted and nothing is under way. */
bool bm_tp_settled(const bm_tp *t);

/* True when everything is stopped and nothing else is wanted: the only
 * state from which a recording, a session change or an engine restart may
 * begin. */
bool bm_tp_idle(const bm_tp *t);

/* True when the engine is playing the wanted target: its own position is
 * the transport's.  (Else the position is t->take, t->frame.) */
bool bm_tp_engine_has_position(const bm_tp *t);

/* ------------------------------------------------------------------------
 * The session timeline
 *
 * Takes are recorded one after the other, each starting at its own frame 0.
 * The timeline lays them out on one axis, each at the place in time at
 * which it was recorded (docs/SESSION_FORMAT.md, "The session timeline"):
 * the first take starts at 0, a later one at the wall-clock distance of
 * its start from the first take's start, converted to frames, and never
 * before the end of the take before it.  Positions and lengths are in
 * frames of `sample_rate`; a take of another rate takes the room its
 * duration needs.
 * --------------------------------------------------------------------- */

/* The start of each take (in the order given: ascending number).  Returns
 * the end of the timeline: the end of the last take. */
bm_frames_t bm_timeline_layout(const bm_take_entry *takes, int n, uint32_t sample_rate,
                               bm_frames_t *starts);

/* The same for one more take that starts at `start_unix_ms` (the one about
 * to be recorded), given the layout of the others: where it will begin. */
bm_frames_t bm_timeline_next_start(const bm_take_entry *takes, int n, uint32_t sample_rate,
                                   int64_t start_unix_ms);

/* A take's length in frames of `sample_rate`. */
bm_frames_t bm_timeline_length(const bm_take_entry *take, uint32_t sample_rate);

#ifdef __cplusplus
}
#endif

#endif /* BREADMIX_BM_TRANSPORT_H */
