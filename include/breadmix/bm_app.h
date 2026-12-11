/*
 * bm_app.h - the controller: everything the daemon does, minus the web
 * server and main().
 *
 * GLUE (phase 1; phase h owns it afterwards).  Implementation in
 * src/engine/app.c, tests in tests/test_app.c.
 *
 * bm_app owns the session model (bm_model.h), the engine and the modules,
 * and is the ONLY way the control side changes anything:
 *
 *   server (phase d) ---+
 *   MIDI   (phase f) ---+--> bm_app_* --> model  (under one mutex)
 *                                    \--> control queue --> realtime thread
 *
 * Every function here may be called from any control thread (never from the
 * realtime audio thread); bm_app serialises them.  Changes are reported
 * back as events, which ONE consumer (the server) collects with
 * bm_app_poll and turns into protocol messages.
 *
 * Strips are addressed by id (bm_model.h); bm_app translates to slots.
 *
 * Phase 1 status: the model, parameters, strips, the engine life cycle,
 * events and status work and are tested.  Transport, sessions and MIDI
 * learn are wired to the modules' entry points and so return
 * BM_ERR_NOT_IMPLEMENTED until phases c, d, f and g replace the stubs; the
 * sequences they run are written down in docs/ARCHITECTURE.md
 * ("Orchestration").
 */
#ifndef BREADMIX_BM_APP_H
#define BREADMIX_BM_APP_H

#include "bm_audio_backend.h"
#include "bm_engine.h"
#include "bm_insert.h"
#include "bm_meters.h"
#include "bm_midi_backend.h"
#include "bm_model.h"
#include "bm_playback.h"
#include "bm_recorder.h"
#include "bm_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct bm_app bm_app;

typedef struct bm_app_config {
    bm_audio_backend *audio;         /* required; not owned */
    bm_midi_backend  *midi;          /* may be NULL; not owned */
    const char       *sessions_root; /* where sessions live by default; */
                                     /* NULL = the one in root_file, or */
                                     /* else "<home>/BreadMix" */
    const char       *root_file;     /* remembers the sessions root chosen */
                                     /* with bm_app_set_sessions_root     */
                                     /* across restarts; NULL = nowhere   */
} bm_app_config;

/* Creates the controller with an empty default model (bm_model_init) and
 * the engine stopped.  NULL when out of memory or `audio` is NULL. */
bm_app *bm_app_create(const bm_app_config *cfg);

/* Stops the engine (finishing a take in progress) and frees everything.
 * NULL is allowed. */
void bm_app_destroy(bm_app *app);

/* ---- devices and the engine -------------------------------------------- */

/* Like the backends' enumerate: fills up to max, returns the count. */
int bm_app_list_audio_devices(bm_app *app, bm_audio_device_info *out, int max);
int bm_app_list_midi_ports(bm_app *app, bm_midi_port_info *out, int max);

/*
 * Any thread but the audio thread.  Queues BM_APP_EVT_DEVICES.  The MIDI
 * module's ports_changed reaches it through bm_app's sink; a backend or a
 * test that learns of a device change by other means calls it directly.
 * The audio backends have no hot-plug notification in v1: an audio device
 * plugged in later shows up at the next enumeration (PROTOCOL: `devices.get`).
 */
void bm_app_devices_changed(bm_app *app);

/*
 * Opens the devices named in the model's settings, creates the mixer,
 * recorder, playback and automation modules for the stream that was
 * opened, sends the whole model to the realtime side and starts the
 * stream.  Errors are the backend's (BM_ERR_BUSY, BM_ERR_NOT_FOUND,
 * BM_ERR_UNSUPPORTED); BM_ERR_STATE if it is running.
 */
int bm_app_engine_start(bm_app *app);

/* Stops the stream and releases the devices.  A take being recorded is
 * finished first.  OK if it was not running. */
int bm_app_engine_stop(bm_app *app);

bool bm_app_engine_running(bm_app *app);

/* What the backend opened (valid while the engine runs; else zeroed). */
void bm_app_get_stream_info(bm_app *app, bm_audio_stream_info *out);

typedef enum bm_device_status {
    BM_DEV_STOPPED       = 0,  /* engine not running */
    BM_DEV_ACTIVE        = 1,  /* open in the running stream */
    BM_DEV_OFFLINE       = 2,  /* not currently detected by the OS */
    BM_DEV_BUSY          = 3,  /* held by another application */
    BM_DEV_RATE_MISMATCH = 4,  /* present, but cannot run at session sample_rate */
    BM_DEV_UNSUPPORTED   = 5   /* present, but incompatible with current config */
} bm_device_status;

typedef enum bm_device_role {
    BM_DEV_ROLE_NONE            = 0,
    BM_DEV_ROLE_MASTER          = 1,  /* preferred clock master, driving clock */
    BM_DEV_ROLE_FALLBACK_MASTER = 2,  /* promoted temporary clock master */
    BM_DEV_ROLE_EXTRA           = 3   /* active secondary interface */
} bm_device_role;

typedef struct bm_app_device_state {
    char     id[BM_ID_LEN];
    char     name[BM_NAME_LEN];
    uint16_t open_in;
    uint16_t open_out;
    uint8_t  status;               /* bm_device_status */
    uint8_t  role;                 /* bm_device_role */
    uint32_t in_latency_frames;
    uint32_t out_latency_frames;
} bm_app_device_state;

typedef struct bm_app_engine_state {
    uint32_t n_devices;
    bm_app_device_state devices[BM_MAX_DEVICES];
    char     active_clock_master[BM_ID_LEN]; /* "" if stopped or software idle clock */
    bool     reconnect_pending;              /* returned/lost device waiting for transport stop */
} bm_app_engine_state;

void bm_app_get_engine_state(bm_app *app, bm_app_engine_state *out);

/*
 * Replaces the audio settings.  Transport must be stopped (BM_ERR_STATE).
 * If the engine runs it is restarted with the new settings; if that fails
 * the old settings are restored and restarted, and the error returned.
 */
int bm_app_set_settings(bm_app *app, const bm_settings *settings);

/* ---- the model ---------------------------------------------------------- */

/* A copy of the whole model, consistent at one moment. */
void bm_app_get_model(bm_app *app, bm_model *out);

/* ---- strips ---------------------------------------------------------------
 * Not while recording (BM_ERR_STATE).  Each success raises the model's
 * revision and queues a BM_APP_EVT_STATE.
 */

/* name NULL = "Track <n>"; input NULL = not connected. */
int bm_app_track_add(bm_app *app, const char *name, uint8_t channels,
                     const bm_input_ref *input, uint32_t *id_out);
int bm_app_track_remove(bm_app *app, uint32_t id);
/* Changes any of name (NULL = keep), channels (0 = keep), input (NULL =
 * keep). */
int bm_app_track_configure(bm_app *app, uint32_t id, const char *name,
                           uint8_t channels, const bm_input_ref *input);
/* Moves a track to position new_index in the display order. */
int bm_app_track_move(bm_app *app, uint32_t id, uint32_t new_index);

int bm_app_bus_add(bm_app *app, const char *name, uint32_t *id_out);
/* Also removes a group (as bm_app_group_remove). */
int bm_app_bus_remove(bm_app *app, uint32_t id);
/* Also renames a group. */
int bm_app_bus_rename(bm_app *app, uint32_t id, const char *name);
/*
 * What bm_app_bus_change changes of a bus (or group); zero it and set
 * `role` to BM_BUS_ROLE_KEEP for "nothing".
 */
#define BM_BUS_ROLE_KEEP (-1)
typedef struct bm_bus_change {
    const char *name;             /* NULL = keep */
    uint8_t     channels;         /* its width, 1 or 2; 0 = keep */
    int8_t      role;             /* BM_BUS_ROLE_KEEP, or BM_BUS_ROLE_BUS (a send */
                                  /* bus) / BM_BUS_ROLE_MIX (a mix bus)           */
    bool        set_outputs;      /* false = keep where it plays */
    const bm_output_ref *outputs; /* its outputs, n_outputs of them (bm_model.h): */
    uint32_t    n_outputs;        /* device "" = the master, else a direct out    */
} bm_bus_change;

/*
 * Changes any of a bus's (or group's) name, width, role and outputs, all
 * of them or none: one change of structure, one step of undo.
 *   - A change of width makes its insert effects again for the new
 *     channel count.
 *   - Outputs: up to BM_STRIP_OUTPUTS, the master at most once
 *     (bm_output_list_set); none = it plays nowhere.  A direct out on a
 *     card or channel the engine has no output for is kept and silent,
 *     like a track's input that is not there.  An output that stays plays
 *     on untouched; one that comes or goes fades.
 *   - Role: a send bus becomes a mix bus (every track's send to it goes,
 *     with the MIDI mappings of those sends; tracks can then be routed to
 *     it with bm_app_group_assign) or a mix bus a send bus (the tracks
 *     that went to it go to the master).  Not for a group.
 * BM_ERR_INVALID for more than 2 channels, a role that is neither, a
 * group asked to change its role, the master twice among the outputs;
 * BM_ERR_FULL for too many outputs; BM_ERR_NOT_FOUND for an unknown id.
 */
int bm_app_bus_change(bm_app *app, uint32_t id, const bm_bus_change *change);

/* bm_app_bus_change with a name, a width and one output (NULL = keep; it
 * replaces all the bus has). */
int bm_app_bus_configure(bm_app *app, uint32_t id, const char *name, uint8_t channels,
                         const bm_output_ref *output);

/*
 * Where the master plays: up to BM_STRIP_OUTPUTS direct outs on any open
 * audio interface, each a left and a right channel (n 0 = none).  A change
 * of structure with undo, like a bus's outputs; no engine restart.
 * BM_ERR_INVALID for an output without a device, BM_ERR_FULL for too many.
 */
int bm_app_master_set_outputs(bm_app *app, const bm_output_ref *outputs, uint32_t n);

/* ---- groups ---------------------------------------------------------------
 *
 * A group is a bus with the role BM_BUS_ROLE_GROUP (bm_model.h): fader,
 * balance, mute, solo and inserts as a bus, set with bm_app_set_param and
 * the bus id, renamed with bm_app_bus_rename.  Nothing sends to it; the
 * main output of each member track (post-fader, post-pan, switched by
 * to_master) feeds it in place of the master, and the member's sends to
 * the buses stay as they are.  A track is in one group at most; groups are
 * not in groups.  Membership is by id and does not depend on the display
 * order.  Moving a track in or out of a group crosses its output over
 * (docs/ARCHITECTURE.md, section 5.3); nothing of its audio, its takes or
 * its values changes.
 *
 * Changes of structure like the strips': not while recording
 * (BM_ERR_STATE); each success queues a BM_APP_EVT_STATE, and undo and
 * redo (bm_app_session_step) cover them.  A list of track ids may name a
 * track more than once; BM_ERR_NOT_FOUND when one of them is not a track,
 * and then nothing changes.
 */

/* Creates a group with the next free id and slot ("Group <n>" for a NULL
 * or empty name) and routes the `n` tracks to it, out of any group they
 * were in.  n may be 0.  BM_ERR_FULL when every bus slot is taken (groups
 * and buses share BM_MAX_BUSES). */
int bm_app_group_create(bm_app *app, const char *name, const uint32_t *track_ids, uint32_t n,
                        uint32_t *id_out);
/* Routes the main outputs of the `n` tracks to the group or mix bus
 * `group_id`, out of whichever they went to, or with group_id 0 to the
 * master.  Tracks that are there already are left alone.
 * BM_ERR_NOT_FOUND for an unknown bus, BM_ERR_INVALID for a send bus. */
int bm_app_group_assign(bm_app *app, uint32_t group_id, const uint32_t *track_ids, uint32_t n);
/* Ungroups: removes the group strip (its values, inserts and MIDI
 * mappings); its members go to the master, everything else of them stays.
 * The id is not used again.  BM_ERR_NOT_FOUND for an unknown id,
 * BM_ERR_INVALID for a bus that is not a group. */
int bm_app_group_remove(bm_app *app, uint32_t group_id);

/* ---- parameters ----------------------------------------------------------- */

/*
 * Sets one parameter of a strip.
 *   kind, strip_id   which strip (strip_id is ignored for the master)
 *   bus_id           for BM_PARAM_SEND / BM_PARAM_SEND_PRE: the bus the
 *                    send feeds; otherwise ignored
 *   value            clamped to the parameter's range
 *   origin           who is asking (BM_ORIGIN_UI, BM_ORIGIN_MIDI)
 *   client           any number; it comes back in the event, so the server
 *                    can skip the connection that made the change
 * Updates the model, sends the change to the realtime thread and queues a
 * BM_APP_EVT_PARAM.  A value equal to the current one does nothing.  While
 * a take plays with its automation, a parameter the take has is heard from
 * the take: the new value is in the model at once and is heard after the
 * stop.
 * BM_ERR_NOT_FOUND for an unknown strip or bus, BM_ERR_INVALID when the
 * strip has no such parameter.
 */
int bm_app_set_param(bm_app *app, bm_strip_kind kind, uint32_t strip_id,
                     bm_param param, uint32_t bus_id, float value,
                     bm_origin origin, uint32_t client);
/* Nonzero gesture groups consecutive moves of the same target by one client. */
int bm_app_set_param_gesture(bm_app *app, bm_strip_kind kind, uint32_t strip_id,
                             bm_param param, uint32_t bus_id, float value,
                             bm_origin origin, uint32_t client, uint32_t gesture);

/* String gestures are scoped by connection and target. NULL means one edit. */
#define BM_APP_GESTURE_MAX 128u
#define BM_APP_CLIENT_CLAMPED 0x80000000u /* event flag, not part of the client identity */
int bm_app_set_param_edit(bm_app *app, bm_strip_kind kind, uint32_t strip_id,
                          bm_param param, uint32_t bus_id, float value, bm_origin origin,
                          uint32_t client, const char *gesture);

/* ---- insert effects ---------------------------------------------------------
 *
 * The BM_MAX_INSERTS slots of every strip (bm_model.h: bm_fx_slot_model,
 * docs/ARCHITECTURE.md section 12).  `slot` is 0 .. BM_MAX_INSERTS - 1;
 * strip_id is ignored for the master.  Errors: BM_ERR_NOT_FOUND for an
 * unknown strip; BM_ERR_INVALID for a bad kind or slot, an unknown type,
 * and for _bypass and _param an empty slot or a parameter the effect does
 * not have.  On any error the model is unchanged.
 *
 * Allowed at any time, also while recording (a take is recorded before the
 * inserts) and with the engine stopped (only the model changes; the engine
 * builds the processors when it starts).  While the engine runs a new
 * effect is created and prepared on the caller's thread and handed to the
 * realtime thread, which gives the one it replaces back; that one is
 * destroyed on the control side (bm_app_poll and every operation).
 *
 * Nothing here raises the model's revision (the meters do not move) or
 * queues an event: the caller tells its clients.  Undo and redo
 * (bm_app_session_step) cover them, and the session is saved as after any
 * other change.
 */

/*
 * Puts an effect of bm_fx type `type` into the slot, with every parameter
 * at its default and not bypassed; NULL or "" empties the slot.  The type
 * that is there already changes nothing (its values stay).  While the
 * engine runs also BM_ERR_NOMEM, or the error of the processor's prepare,
 * when the effect cannot be started.
 */
/* Move between occupied positions, skipping holes. Stopped transport only. */
int bm_app_insert_move(bm_app *app, bm_strip_kind kind, uint32_t strip_id, uint32_t from, uint32_t to);
int bm_app_insert_set(bm_app *app, bm_strip_kind kind, uint32_t strip_id, uint32_t slot,
                      const char *type);

/* Bypass on / off.  The effect stays in its slot and keeps its values; it
 * starts from silence again (its history is reset) when bypass is
 * switched off. */
int bm_app_insert_bypass(bm_app *app, bm_strip_kind kind, uint32_t strip_id, uint32_t slot,
                         bool bypass);

/*
 * For tests, which count and fail processors through it: insert processors
 * are made by `create` (NULL = bm_fx_create again).  It must return what
 * bm_fx_create(type) returns (a processor of that bm_fx type, not prepared,
 * every parameter at its default) or NULL.  Takes effect for processors
 * made from then on.
 */
void bm_app_set_fx_factory(bm_app *app, bm_processor *(*create)(void *user, const char *type),
                           void *user);

/* Sets parameter `param` (its place in the effect's bm_fx_desc.params) to
 * `value`, limited to its range (NaN = the default; a "bool" or "enum" is
 * rounded).  The effect moves there smoothly. */
int bm_app_insert_param(bm_app *app, bm_strip_kind kind, uint32_t strip_id, uint32_t slot,
                        uint32_t param, float value);
/* A nonempty gesture groups consecutive edits to one slot by one client. */
int bm_app_insert_param_edit(bm_app *app, bm_strip_kind kind, uint32_t strip_id, uint32_t slot,
                             uint32_t param, float value, uint32_t client, const char *gesture);

/*
 * External side-chain of the effect in any strip's insert slot
 * (bm_fx_slot_model.sidechain, .key_track): `on` = its detector listens to
 * track `track_id` (0 = none chosen yet: silence) instead of to its own
 * input; off = to its own input, and track_id is remembered.  The track's
 * signal is taken before its mute and fader, pre-inserts for track targets
 * and post-inserts for bus/master targets. It is never heard through the slot.  A track that is removed later keys
 * silence until it comes back (undo) or another is chosen.
 * Errors: BM_ERR_INVALID for a bad strip kind or
 * slot, an empty slot or an effect without a side-chain input
 * (bm_fx_sidechain); BM_ERR_NOT_FOUND for an unknown strip or track (the
 * track the slot has already may be one that was removed).  Like
 * the other insert calls: allowed while recording and with the engine
 * stopped, undoable, no revision, no event.
 */
int bm_app_insert_sidechain(bm_app *app, bm_strip_kind kind, uint32_t strip_id, uint32_t slot,
                            bool on, uint32_t track_id);

/* ---- transport ------------------------------------------------------------ */

typedef struct bm_transport_info {
    uint32_t take_instance;          /* nonzero for the current editable take selection */
    bm_transport_state state;
    bm_frames_t frame;          /* take frame: position while playing or    */
                                /* recording; where play would start when   */
                                /* stopped                                  */
    uint32_t    take;           /* selected take number; 0 = none */
    bm_frames_t take_length;    /* frames of the selected take */
    uint32_t    recording_take; /* number of the take being recorded, or 0 */
    uint32_t    sample_rate;
    bool        automation_replay;
    uint32_t    lanes_muted;    /* how many automation lanes are muted     */
                                /* (bm_app_get_muted_lanes)                */
    uint32_t    lanes_rev;      /* changes whenever they change            */
    /* Added by phase (g): the session timeline (bm_transport.h).  `frame`
     * counts within a take; `take_start + frame` is the same position on
     * the timeline. */
    bm_frames_t take_start;     /* timeline frame of frame 0 of the take the  */
                                /* transport is on: the one being recorded    */
                                /* while recording, else the selected one     */
    bm_frames_t timeline_end;   /* end of the last take on the timeline       */
    /* The loop (bm_app_set_loop), in frames of the selected take. */
    bool        loop;
    bm_frames_t loop_start, loop_end;
} bm_transport_info;

void bm_app_get_transport(bm_app *app, bm_transport_info *out);

/*
 * Starts a new take with every armed track.  Needs a running engine, a
 * stopped transport, an open session and at least one armed track
 * (BM_ERR_STATE / BM_ERR_INVALID); passes on the recorder's errors
 * (BM_ERR_NO_SPACE ...).
 */
int bm_app_record(bm_app *app);

/*
 * The transport's states and transitions are bm_transport.h's; the
 * functions below only say what is wanted, and bm_app carries it out as
 * the engine confirms each step (in bm_app_poll and in every call here).
 * They may be called in any order from any number of threads.
 */

/* Plays the selected take from `from` (BM_FRAME_NOW = from where it stands;
 * a position at or beyond its end = from its start).  BM_ERR_NOT_FOUND
 * when no take is selected, BM_ERR_STATE while recording; while it plays
 * already, BM_FRAME_NOW changes nothing and a frame is a seek.  A take
 * that cannot be played is refused with the error of bm_playback_open
 * (BM_ERR_UNSUPPORTED for another sample rate). */
int bm_app_play(bm_app *app, bm_frames_t from);

/* Stops recording or playing.  OK if already stopped.  The stop is
 * confirmed by a BM_APP_EVT_TRANSPORT. */
int bm_app_stop(bm_app *app);

/* Moves the play position within the selected take (a frame beyond its end
 * is its end); while playing, playback continues from there.  Not while
 * recording. */
int bm_app_seek(bm_app *app, bm_frames_t frame);

/* The same by a position on the session timeline (bm_transport.h; takes
 * lie end to end): selects the take that lies there.  A position beyond
 * the last take is its end.  BM_ERR_NOT_FOUND when the session has no take
 * that can be played. */
int bm_app_seek_timeline(bm_app *app, bm_frames_t timeline_frame);

/* Chooses the take to play (and to show) and moves to its start; while
 * playing, playback continues there.  Not while recording.  Works without a
 * running engine, and with a take of another sample rate: bm_app_play is
 * what refuses those.  BM_ERR_NOT_FOUND when there is no such take.
 *
 * 0 selects no take: LIVE.  Only from a stop (BM_ERR_STATE).  Every track is
 * its input in LIVE and while recording, and the take otherwise: nobody else
 * sets BM_PARAM_SOURCE (bm_app_set_param: BM_ERR_INVALID).  A session opens
 * in LIVE; a take that was recorded is selected. */
int bm_app_take_select(bm_app *app, uint32_t take_number);

/*
 * Writes the automation.mid of a take again, from its log: for a take that
 * recovery repaired or whose export failed.  Names and the order of the
 * buses are those of the session now.  BM_ERR_STATE without a session or for
 * a take that is being recorded or not repaired yet, BM_ERR_NOT_FOUND for a
 * take that does not exist or has no automation.  Takes a while for a long
 * take (a second per 50 million events or so); other callers do not wait.
 */
int bm_app_take_export_mid(bm_app *app, uint32_t take_number);

/*
 * Deletes a take from the disk, for good.  Only with the transport stopped
 * (BM_ERR_STATE), and not a take that is unfinished.  When it was the
 * selected one the take behind it is selected, or the one before it; no
 * fader moves.  BM_ERR_NOT_FOUND when there is no such take.  The files of
 * a long take take a moment to go; other callers do not wait for that.
 */
int bm_app_take_delete(bm_app *app, uint32_t take_number);

/* Names a finished take while the transport is stopped; does not select it. */
int bm_app_take_rename(bm_app *app, uint32_t take_number, const char *name);

/*
 * Deletes the frames from .. to - 1 of `n` of a take's tracks (n 0: of all
 * of them), by writing it down (bm_edits.h): the track files stay as they
 * are.  `to` beyond the end is the end.  OK, and nothing happens, when
 * there is nothing left there.  _undo takes the last such step of the take
 * back, _redo does it again (BM_ERR_NOT_FOUND: there is none).
 *
 * Not while recording, and not in an unfinished take (BM_ERR_STATE).  A
 * take that is playing goes on from where it is, like after a seek there.
 * BM_ERR_NOT_FOUND: no such take, or it has no such track; BM_ERR_INVALID:
 * an empty range; BM_ERR_FORMAT: its edits.json cannot be read.
 */
int bm_app_take_cut(bm_app *app, uint32_t take_number, bm_frames_t from, bm_frames_t to,
                    const uint32_t *track_ids, uint32_t n);
int bm_app_take_undo(bm_app *app, uint32_t take_number);
int bm_app_take_redo(bm_app *app, uint32_t take_number);

/* Whether a take is heard with its automation (default on), from the next
 * play or seek.  The model's values never follow the automation.  Off, it
 * also keeps MIDI controllers away from the mixer while the page is LIVE:
 * no take selected, transport stopped.  While recording and in a take they
 * move it as always. */
int bm_app_set_automation_replay(bm_app *app, bool on);

/* ---- muted automation lanes ------------------------------------------------
 *
 * A muted lane is a parameter whose automation is not heard while a take
 * plays with its automation: neither its recorded values nor its edit.  It
 * follows its control instead, as if the take had none for it.  Heard at
 * once while a take plays.  The mutes are the same for every take; they
 * last until they are taken back (bm_app_lanes_unmute) or the session is
 * closed, and are not saved.  Each change queues a BM_APP_EVT_TRANSPORT.
 */
typedef struct bm_lane {
    uint8_t  strip_kind;       /* bm_strip_kind */
    uint8_t  param;            /* bm_param, one that is automatable */
    uint32_t strip_id;         /* 0 for the master */
    uint32_t bus_id;           /* BM_PARAM_SEND: the bus; else 0 */
} bm_lane;

#define BM_LANES_MAX BM_TAKE_VALUES_MAX

/* BM_ERR_NOT_FOUND for an unknown strip or bus, BM_ERR_INVALID for a
 * parameter that has no lane (not automatable, or not on this strip). */
int bm_app_lane_mute(bm_app *app, bm_strip_kind kind, uint32_t strip_id, bm_param param,
                     uint32_t bus_id, bool muted);
/* Every lane is heard again. */
int bm_app_lanes_unmute(bm_app *app);
/* The muted lanes of strips that exist, at most `max`; returns how many. */
int bm_app_get_muted_lanes(bm_app *app, bm_lane *out, int max);

/*
 * Loop playback, as in a DAW's arrangement: with the loop on, a play that
 * begins before `end` goes back to `start` whenever it reaches `end`, until
 * it is stopped; it never stops by itself.  One that begins at or after
 * `end` plays on to the end of the take.  Frames of the selected take; an
 * `end` beyond the take is its end.  BM_FRAME_NOW for `start` or `end`
 * keeps the one there is (to switch the loop on or off alone).  The loop
 * is kept when another take is selected and forgotten with the session.
 *
 * A play that runs goes on from where it is with the change, as after a
 * seek, when it loops or would loop from there; otherwise the change counts
 * from the next play.  At the loop's end the take fades out over
 * BM_PLAYBACK_CUT_FADE_MS and in again at its start, and every parameter
 * the loop's automation changes goes back to its value at the start.
 *
 * BM_ERR_INVALID when a new loop, or one that is switched on, is shorter
 * than BM_LOOP_MIN_MS (end <= start included).
 */
#define BM_LOOP_MIN_MS 10u
int bm_app_set_loop(bm_app *app, bool on, bm_frames_t start, bm_frames_t end);

/* ---- the mix of the selected take -----------------------------------------
 *
 * Beside the model, which is the live mixer, there is the mix of the
 * selected take (bm_transport_info.take): for every parameter its automation
 * log holds, the value at the transport's position, which follows the
 * automation while the take plays; and the user's edits, which stand for the
 * whole take instead (bm_take_mix.h).  A parameter that has neither is heard
 * from the live mixer.  The edits are heard whenever the take is heard with
 * its automation, and are saved with the take, shortly after the change.
 * Nothing here touches the model, and no controller moves it.
 */
#define BM_TAKE_VALUES_MAX (BM_MAX_TRACKS * (4 + BM_MAX_BUSES) + BM_MAX_BUSES * 4 + 2)

/* Where a value of the take's mix comes from. */
typedef enum bm_take_source {
    BM_TAKE_NONE     = 0,      /* the take has none: the live mixer's is heard */
    BM_TAKE_RECORDED = 1,
    BM_TAKE_EDITED   = 2
} bm_take_source;

typedef struct bm_take_value {
    uint8_t  strip_kind;       /* bm_strip_kind */
    uint8_t  param;            /* bm_param */
    uint8_t  source;           /* bm_take_source, never BM_TAKE_NONE */
    uint32_t strip_id;         /* 0 for the master */
    uint32_t bus_id;           /* BM_PARAM_SEND: the bus; else 0 */
    float    value;
} bm_take_value;

typedef struct bm_take_values {
    uint32_t      take;        /* 0 = none is selected */
    uint32_t      n;
    bm_take_value v[BM_TAKE_VALUES_MAX];
} bm_take_values;

void bm_app_get_take_mix(bm_app *app, bm_take_values *out);

/*
 * Edits a parameter of the selected take (arguments as bm_app_set_param).
 * Queues a BM_APP_EVT_TAKE_PARAM.  BM_ERR_INVALID for a parameter that is
 * not automatable, BM_ERR_NOT_FOUND without such a strip or without a take,
 * BM_ERR_STATE while recording.
 */
int bm_app_take_set_param(bm_app *app, bm_strip_kind kind, uint32_t strip_id, bm_param param,
                          uint32_t bus_id, float value, uint32_t client);
/* As below, but only for this selection instance (0 = legacy/unbound). */
int bm_app_take_set_param_bound(bm_app *app, bm_strip_kind kind, uint32_t strip_id, bm_param param,
                                uint32_t bus_id, float value, uint32_t client, const char *gesture,
                                uint32_t instance);
int bm_app_take_set_param_edit(bm_app *app, bm_strip_kind kind, uint32_t strip_id, bm_param param,
                               uint32_t bus_id, float value, uint32_t client, const char *gesture);

/* Takes an edit back, or all of them: the take is as recorded there.
 * BM_ERR_NOT_FOUND when the parameter is not edited. */
int bm_app_take_reset_param(bm_app *app, bm_strip_kind kind, uint32_t strip_id, bm_param param,
                            uint32_t bus_id);
int bm_app_take_reset(bm_app *app);

/* ---- sessions -------------------------------------------------------------
 * Transport must be stopped.  Each success queues a BM_APP_EVT_STATE.
 */

/* The default directory for sessions (config, root_file or
 * "<home>/BreadMix"), copied into `out` (BM_PATH_LEN is enough). */
void bm_app_get_sessions_root(bm_app *app, char *out, size_t outlen);

/* Makes `dir`, an absolute path of an existing directory, the sessions
 * root, and writes it to the config's root_file (a failure there is a
 * notice, not an error).  Allowed at any time: it only changes where
 * sessions are made by name and listed.  Queues BM_APP_EVT_STATE.
 * BM_ERR_INVALID (relative, too long, not a directory), BM_ERR_NOT_FOUND. */
int bm_app_set_sessions_root(bm_app *app, const char *dir);

/* Creates a session directory from the current model with the given format
 * and makes it the open session.  `dir` absolute, or a bare name that is
 * placed under the sessions root.  sample_rate / bit_depth 0 = keep. */
int bm_app_session_new(bm_app *app, const char *dir, uint32_t sample_rate,
                       uint8_t bit_depth);

/* Runs the recovery pass on the session, loads its model and restarts the
 * engine with it (if the engine was running). */
int bm_app_session_open(bm_app *app, const char *dir);

/* Writes the model to the open session's session.json. */
int bm_app_session_save(bm_app *app);

/* Shared controller history (even with no session open); the transport must
 * be idle to step. Availability describes the journal, not the transport. */
void bm_app_session_history(bm_app *app, bool *undo, bool *redo);
int bm_app_session_step(bm_app *app, bool redo);

/* Saves a snapshot of the open, stopped session by name under the sessions
 * root without switching sessions. With takes, BM_OK means the copy started;
 * a notice reports how it ended, and take writes/session switches are busy
 * until it finishes. Without takes, BM_OK means the clone is already saved. */
int bm_app_session_clone(bm_app *app, const char *name, bool include_takes);

/* Saves and forgets the open session.  Its tracks, buses, master and MIDI
 * bindings are replaced by the default model (bm_model_init: no tracks, the
 * default buses); the audio settings stay, and a running engine is
 * restarted with them.  BM_OK and nothing changes when none is open. */
int bm_app_session_close(bm_app *app);

/* ---- MIDI mappings -------------------------------------------------------- */

/* Arms "learn" for a parameter: the next controller that moves is bound to
 * it, within the next bm_app_poll at the latest.  Queues BM_APP_EVT_MIDI now and again when the controller arrived.
 * It stays armed until then, until it is cancelled or armed for something
 * else, the strip or bus is removed, or another session is opened.
 * BM_ERR_INVALID for arm and source, which no controller may change. */
int bm_app_midi_learn(bm_app *app, bm_strip_kind kind, uint32_t strip_id,
                      bm_param param, uint32_t bus_id);
int bm_app_midi_learn_cancel(bm_app *app);
/* Whether learn is armed, and for which target. */
bool bm_app_midi_learning(bm_app *app, bm_midi_mapping *target);
/* Removes the mapping of a parameter.  BM_ERR_NOT_FOUND if it has none. */
int bm_app_midi_unmap(bm_app *app, bm_strip_kind kind, uint32_t strip_id,
                      bm_param param, uint32_t bus_id);

/* ---- events, meters, status (for the server) --------------------------- */

typedef enum bm_app_event_type {
    /* Structure or many values changed (strip added / removed / renamed,
     * session opened, engine restarted): read the model again. */
    BM_APP_EVT_STATE = 1,
    /* One parameter changed: strip_kind, strip_id, param, bus_id, value,
     * origin, client. */
    BM_APP_EVT_PARAM = 2,
    /* The transport changed: call bm_app_get_transport. */
    BM_APP_EVT_TRANSPORT = 3,
    /* MIDI mappings or the learn state changed: read the model's mappings
     * and bm_app_midi_learning. */
    BM_APP_EVT_MIDI = 4,
    /* Something the user should read: `level` (bm_log_level), `text`. */
    BM_APP_EVT_NOTICE = 5,
    /* The list of takes changed (a take was recorded, deleted or edited; a
     * session was opened, created or closed, which repairs unfinished
     * takes): list them again with bm_session_list_takes. */
    BM_APP_EVT_TAKES = 6,
    /* An audio device or MIDI port appeared or disappeared: enumerate
     * again (bm_app_list_audio_devices, bm_app_list_midi_ports). */
    BM_APP_EVT_DEVICES = 7,
    /* Another take, another position in it or many edits: call
     * bm_app_get_take_mix. */
    BM_APP_EVT_TAKE_MIX = 8,
    /* One value of the take's mix changed, by its automation or by an edit:
     * strip_kind, strip_id, param, bus_id, value, take_source; client for an
     * edit. */
    BM_APP_EVT_TAKE_PARAM = 9,
    BM_APP_EVT_SESSION_HISTORY = 10 /* undo/redo availability changed */
} bm_app_event_type;

typedef struct bm_app_event {
    bm_app_event_type type;
    uint8_t  strip_kind;
    uint8_t  param;
    uint8_t  origin;
    uint8_t  level;
    uint8_t  take_source;          /* bm_take_source */
    uint32_t strip_id;
    uint32_t bus_id;
    float    value;
    uint32_t client;
    char     text[120];
} bm_app_event;

/*
 * Collects up to `max` events, oldest first; returns how many.  Also
 * processes what the realtime thread reported (transport changes, the
 * take's automation), so call it regularly, about 30 times a second.  ONE
 * consumer.  If the consumer falls so far behind that events were lost, it
 * gets a single BM_APP_EVT_STATE in place of the BM_APP_EVT_PARAM events
 * (and a BM_APP_EVT_TAKE_MIX in place of the BM_APP_EVT_TAKE_PARAM ones);
 * the others have room of their own and are still delivered.
 */
int bm_app_poll(bm_app *app, bm_app_event *out, int max);

/* The next meter snapshot, if any (see bm_engine_read_meters).  ONE
 * consumer. */
bool bm_app_read_meters(bm_app *app, bm_meter_snapshot *out);

typedef struct bm_insert_meter_request {
    uint64_t selection;             /* consumer's selection identity; 0 = off */
    bm_strip_kind kind;
    uint32_t id, slot;
} bm_insert_meter_request;

typedef struct bm_insert_meter_stream {
    uint64_t cookie;                /* 0 = unavailable; only accept matching snapshots */
    const char *type;               /* stable builtin type name */
    uint32_t rate;
} bm_insert_meter_stream;

/* Control, same single consumer as read_meters. Resolve watches by model
 * id, and reconcile the RT watches. Repeat while consuming snapshots. 0
 * cookies include pending changes that did not fit the control queue.
 * Returns false if any change needs to be retried. */
bool bm_app_watch_insert_meters(bm_app *app,
                               const bm_insert_meter_request req[BM_INSERT_METER_WATCHES],
                               bm_insert_meter_stream out[BM_INSERT_METER_WATCHES]);

typedef struct bm_status {
    bool     engine_running;
    char     backend[16];
    uint32_t sample_rate;
    uint32_t block_frames;
    bool     realtime;               /* the audio thread has RT priority */
    bm_engine_stats   engine;
    bm_audio_stats    audio;         /* xruns, per-device drift */
    bm_recorder_stats rec;
    bm_playback_stats play;
    uint64_t automation_dropped;
    float    automation_fill;        /* 0..1: the automation log's queue */
    uint32_t armed_channels;         /* channels the next take would have */
    bool     disk_known;             /* a session is open and its disk answers */
    uint64_t disk_free_bytes;
    double   disk_seconds_left;      /* at armed_channels and the session's */
                                     /* format; -1 = unknown or nothing armed */
} bm_status;

void bm_app_get_status(bm_app *app, bm_status *out);

/*
 * How full the recorder's ring is (0..1; 0 when nothing is recorded), for
 * the thread that delivers the blocks and for nobody else: the dummy
 * backend's throttle paces a faster-than-real-time take with it.  It takes
 * no lock (bm_app holds its own while it stops the stream and waits for
 * that very thread), and the modules it looks at exist for as long as the
 * stream does.
 */
float bm_app_stream_record_fill(bm_app *app);

#ifdef __cplusplus
}
#endif

#endif /* BREADMIX_BM_APP_H */
