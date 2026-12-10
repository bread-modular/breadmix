/*
 * bm_model.h - the control side's picture of a session: every strip, its
 * values, the routing, the MIDI mappings, the audio settings.
 *
 * SHARED, FROZEN (phase 1).  Helpers in src/core/model.c.
 *
 * One bm_model is the single source of truth outside the realtime thread.
 * bm_app owns it and guards it with a mutex; the server turns it into the
 * `state` message (docs/PROTOCOL.md), bm_session writes it to session.json
 * (docs/SESSION_FORMAT.md), and bm_app keeps the realtime side in step with
 * control messages.  It is plain data: copy it with assignment.
 *
 * Ids and slots.  Every track and bus has
 *   id    a number that is never reused within a session; the protocol,
 *         session.json, take files and automation logs use it;
 *   slot  its place in the realtime tables (0..BM_MAX_TRACKS-1 or
 *         0..BM_MAX_BUSES-1); a run-time detail that a removed strip frees.
 * The arrays below are in display order (left to right in the UI).
 *
 * Groups.  A group is a bus with the role BM_BUS_ROLE_GROUP: it has a
 * fader, balance, mute, solo and inserts like any bus and feeds the
 * master, but nothing sends to it.  Instead every track whose `group_id`
 * names it sends its main output (post-fader, post-pan, switched by
 * to_master) there in place of the master; its sends to the buses stay as
 * they are.  Membership is by id, so it does not depend on the display
 * order, and flat: a group is never in a group.  Groups and buses share
 * the BM_MAX_BUSES slots and the id space of the strips.
 *
 * Mix buses.  A bus with the role BM_BUS_ROLE_MIX is fed like a group:
 * nothing sends to it, and the tracks whose `group_id` names it send it
 * their main output in place of the master.  It differs from a group only
 * in how it is made and shown (a bus the user switched from "send" to
 * "mix", among the buses), so a track is in a group or goes to a mix bus,
 * never both.  bm_bus_takes_outputs() says whether a bus is one of the two.
 *
 * Bus width and outputs.  A bus or group is stereo (the default) or mono
 * (`channels`), and plays to each of its `outputs`, up to BM_STRIP_OUTPUTS:
 * the master (the default, and the only one of a new bus) or outputs of a
 * sound card, a "direct out".  A bus without the master among them is not
 * in the master at all; one with no output plays nowhere.  The master goes
 * to the two outputs of the settings and to its own further `outputs`.
 * docs/ARCHITECTURE.md, section 5.4.
 */
#ifndef BREADMIX_BM_MODEL_H
#define BREADMIX_BM_MODEL_H

#include "bm_fx.h"          /* BM_FX_MAX_PARAMS */
#include "bm_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Which sound card input feeds a track. */
typedef struct bm_input_ref {
    char     device[BM_ID_LEN];   /* audio device id; "" = no input */
    uint16_t channel;             /* first channel on that device, from 0; */
                                  /* a stereo track also takes channel + 1 */
} bm_input_ref;

/*
 * One place a bus or the master plays.  device "" = into the master (a
 * bus only; left and right are then 0).  Otherwise a direct out: output
 * `left` of that sound card for its left (or only) channel and output
 * `right` for its right one, any two channels of the card (a mono bus
 * uses `left` alone).  Only a card whose outputs the engine has open can
 * play (the clock master); the direct out of any other card is kept and
 * silent.  Zero-filled after the id, so that two of them compare with
 * memcmp.
 */
typedef struct bm_output_ref {
    char     device[BM_ID_LEN];   /* audio device id; "" = the master */
    uint16_t left;                /* output channel on that device, from 0 */
    uint16_t right;
} bm_output_ref;

/*
 * One insert slot of a strip (docs/ARCHITECTURE.md, section 12): the effect
 * in it, by its bm_fx type name ("" = empty), and the values of its
 * parameters, numbered as in its bm_fx_desc (params[i] for i < n_params,
 * always within [min, max]; the rest are 0).  Slots run in index order.
 * Not automated: a take is heard through the inserts the strips have now.
 * An empty slot is all zero.  bm_app keeps the realtime side in step
 * (bm_app_insert_set, _bypass, _param).
 */
typedef struct bm_fx_slot_model {
    char  type[BM_ID_LEN];        /* "" = empty; zero-filled after the name */
    bool  bypass;
    /* External side-chain (effects with
     * bm_fx_sidechain): on = the detector listens to the track key_track
     * (its id; 0 = none chosen) before its fader, pre-inserts for track
     * targets and post-inserts for buses and master.  A track that is not there
     * keys silence.  key_track is kept while the switch is off. */
    bool     sidechain;
    uint32_t key_track;
    float params[BM_FX_MAX_PARAMS];
    uint32_t instance;           /* app-local slot occupancy; not persisted */
} bm_fx_slot_model;

typedef struct bm_send_model {
    float level_db;               /* BM_GAIN_MIN_DB = off */
    bool  pre_fader;
} bm_send_model;

typedef struct bm_track_model {
    uint32_t      id;
    uint16_t      slot;
    uint8_t       channels;       /* 1 or 2 */
    uint8_t       source;         /* bm_source */
    char          name[BM_NAME_LEN];
    bm_input_ref  input;
    uint32_t      group_id;       /* the group its main output feeds; */
                                  /* 0 = the master (bm_model_set_group) */
    float         trim_db;         /* before inserts, does not alter the raw recording */
    float         gain_db;
    float         pan;            /* -1 .. +1 */
    bool          mute;
    bool          solo;
    bool          rec_arm;        /* recorded by the next take */
    bool          to_master;      /* its own output feeds the master */
    bm_send_model sends[BM_MAX_BUSES];   /* indexed by bus slot */
    bm_fx_slot_model inserts[BM_INLINE_INSERTS];
} bm_track_model;

/* What a bus is (bm_bus_model.role); the numbers are not stored anywhere. */
typedef enum bm_bus_role {
    BM_BUS_ROLE_BUS   = 0,        /* a send bus: send k of every track feeds bus k */
    BM_BUS_ROLE_GROUP = 1,        /* its members' main outputs feed it */
    BM_BUS_ROLE_MIX   = 2         /* a mix bus: fed like a group, shown as a bus */
} bm_bus_role;

/* Whether tracks' main outputs feed a bus of this role (a group or a mix
 * bus) instead of their sends: no track has a send to it. */
static inline bool bm_bus_takes_outputs(uint8_t role)
{
    return role != BM_BUS_ROLE_BUS;
}

typedef struct bm_bus_model {
    uint32_t id;
    uint16_t slot;
    uint8_t  role;                /* bm_bus_role (bm_model_set_bus_role) */
    uint8_t  channels;            /* 1 or 2 (the default) */
    uint8_t  n_outputs;           /* 0 = it plays nowhere */
    char     name[BM_NAME_LEN];
    bm_output_ref outputs[BM_STRIP_OUTPUTS];   /* the master and / or direct outs; */
                                  /* the rest zero-filled */
    float    gain_db;
    float    pan;                 /* balance; of a mono bus its pan */
    bool     mute;
    bool     solo;
    bm_fx_slot_model inserts[BM_INLINE_INSERTS];
} bm_bus_model;

typedef struct bm_master_model {
    float gain_db;
    bool  mute;
    /* Where it plays besides out_left / out_right of the settings: direct
     * outs only (no device ""), the rest zero-filled. */
    uint8_t n_outputs;
    bm_output_ref outputs[BM_STRIP_OUTPUTS - 1];
    bm_fx_slot_model inserts[BM_INLINE_INSERTS];
} bm_master_model;

/* A MIDI controller bound to a parameter ("learn"). */
typedef struct bm_midi_mapping {
    char     port[BM_ID_LEN];     /* MIDI port id; "" = any port */
    uint8_t  channel;             /* 0..15 */
    uint8_t  cc;                  /* controller number 0..127 */
    uint8_t  strip_kind;          /* bm_strip_kind */
    uint8_t  param;               /* bm_param (GAIN or SEND in v1's UI) */
    uint8_t  index;               /* bus slot, for BM_PARAM_SEND */
    uint32_t strip_id;            /* track / bus id; 0 for the master */
} bm_midi_mapping;

typedef struct bm_device_model {
    char     id[BM_ID_LEN];       /* "" = the backend's default */
    uint16_t in_channels;         /* 0 = all */
} bm_device_model;

/* Audio settings; they take effect when the engine is (re)started. */
typedef struct bm_settings {
    uint32_t        sample_rate;      /* per session; default 48000 */
    uint8_t         bit_depth;        /* of recorded files: 16 or 24 */
    uint32_t        block_frames;
    bm_device_model master;           /* clock master, drives the outputs */
    uint32_t        n_extra;
    bm_device_model extra[BM_MAX_DEVICES - 1];   /* further input cards */
    uint16_t        out_left;         /* master device output channels */
    uint16_t        out_right;
} bm_settings;

/*
 * About 92 KB with the inserts (4 slots of 196 bytes on 73 strips): copy it
 * into memory of its own (malloc, a static), never onto the stack of a
 * thread other than main (512 KB on macOS).
 */
typedef struct bm_model {
    /* Increased on every change of structure (strip added / removed /
     * moved, session loaded, engine reconfigured).  Meter frames carry it
     * so a UI never shows meters against the wrong strip layout. */
    uint32_t revision;

    char session_name[BM_NAME_LEN];   /* "" = no session open */
    char session_dir[BM_PATH_LEN];

    bm_settings settings;

    uint32_t        n_tracks;
    bm_track_model  tracks[BM_MAX_TRACKS];
    uint32_t        n_buses;
    bm_bus_model    buses[BM_MAX_BUSES];
    bm_master_model master;
    /* Only occupied positions beyond the original four. Kept in the value
     * snapshot so session/save/export/undo copies own independent data. */
    uint32_t n_extra_inserts;
    struct {
        uint32_t address;
        bm_fx_slot_model effect;
    } extra_inserts[BM_EXTRA_INSERTS];

    uint32_t        n_mappings;
    bm_midi_mapping mappings[BM_MAX_MIDI_MAPPINGS];

    uint32_t next_id;                 /* the id the next new strip gets */
} bm_model;

/*
 * An empty session with default settings: no tracks, BM_DEFAULT_BUSES buses
 * ("Bus 1", "Bus 2"), master at 0 dB.
 */
void bm_model_init(bm_model *m);

/*
 * Appends a track with default values (0 dB, centre, armed, live, to
 * master, sends off, every insert slot empty) and the next free id and slot.  `name` NULL = "Track
 * <n>".  Returns its index in m->tracks or a negative bm_err (BM_ERR_FULL,
 * BM_ERR_INVALID for channels other than 1 or 2).
 */
int bm_model_add_track(bm_model *m, const char *name, uint8_t channels,
                       const bm_input_ref *input);

/* Appends a send bus (stereo, into the master, every insert slot empty); returns
 * its index or BM_ERR_FULL.  The matching send of every track is reset to
 * "off, post-fader". */
int bm_model_add_bus(bm_model *m, const char *name);

/* Whether the bus plays into the master (one of its outputs is it). */
static inline bool bm_bus_to_master(const bm_bus_model *b)
{
    for (uint32_t i = 0; i < b->n_outputs && i < BM_STRIP_OUTPUTS; i++)
        if (b->outputs[i].device[0] == '\0') return true;
    return false;
}

/* An output reference from its parts, zero-filled (see bm_output_ref).
 * NULL or "" = the master (the channels are then 0).  False when the id
 * does not fit.  bm_output_ref_set takes two adjacent outputs: `channel`
 * and channel + 1. */
bool bm_output_ref_set_lr(bm_output_ref *out, const char *device, uint16_t left, uint16_t right);
bool bm_output_ref_set(bm_output_ref *out, const char *device, uint16_t channel);

/*
 * Checks a list of outputs for a bus (`master` false) or for the master's
 * further outputs (`master` true) and copies it to `dst`, zero-filled:
 * at most BM_STRIP_OUTPUTS (the master: one less), the master at most once
 * among a bus's and never among the master's own.  BM_ERR_FULL for too
 * many, BM_ERR_INVALID otherwise; `dst` is then untouched.
 */
int bm_output_list_set(bm_output_ref *dst, uint8_t *n_dst, const bm_output_ref *src,
                       uint32_t n, bool master);

/*
 * Makes a send bus a mix bus or the other way round (BM_BUS_ROLE_BUS,
 * BM_BUS_ROLE_MIX).  To a mix bus: every track's send to it is reset to
 * "off, post-fader" and the MIDI mappings of those sends go.  To a send
 * bus: the tracks that went to it go to the master.  BM_ERR_NOT_FOUND for
 * an unknown id, BM_ERR_INVALID for a group (a group stays one) or another
 * role.  Does not change the revision.
 */
int bm_model_set_bus_role(bm_model *m, uint32_t id, uint8_t role);

/* Removes a strip, keeping the order of the others, and drops the MIDI
 * mappings that pointed at it.  BM_ERR_NOT_FOUND for an unknown id.  A
 * group that is removed sends its members to the master (group_id 0); a
 * track that is removed leaves its group. */
int bm_model_remove_track(bm_model *m, uint32_t id);
int bm_model_remove_bus(bm_model *m, uint32_t id);

/* Index in m->tracks / m->buses of the strip with this id, or -1. */
int bm_model_find_track(const bm_model *m, uint32_t id);
int bm_model_find_bus(const bm_model *m, uint32_t id);
/* The same by slot. */
int bm_model_find_track_slot(const bm_model *m, uint16_t slot);
int bm_model_find_bus_slot(const bm_model *m, uint16_t slot);

/* ---- groups (see the head of this file) ---------------------------------- */

/*
 * Appends a group: a bus with BM_BUS_ROLE_GROUP, default values and no
 * members.  `name` NULL = "Group <n>".  Returns its index in m->buses or
 * BM_ERR_FULL (groups and buses share BM_MAX_BUSES).  The tracks' sends to
 * its slot are reset to "off, post-fader" and stay so.
 */
int bm_model_add_group(bm_model *m, const char *name);

/* Whether the bus in this slot exists and takes no sends: a group or a mix
 * bus (bm_bus_takes_outputs). */
bool bm_model_slot_is_group(const bm_model *m, uint16_t bus_slot);

/*
 * Routes the main output of track `track_id` to the group or mix bus
 * `group_id`, or to the master with group_id 0, leaving whichever it went
 * to.  BM_ERR_NOT_FOUND for an unknown track or bus, BM_ERR_INVALID when
 * group_id names a send bus.  Does not change the revision.
 */
int bm_model_set_group(bm_model *m, uint32_t track_id, uint32_t group_id);

/* The index in m->buses of the group or mix bus the track's main output
 * feeds, or -1 when it feeds the master (also for a group_id that names
 * neither). */
int bm_model_track_group(const bm_model *m, const bm_track_model *t);

/* How many tracks the group in m->buses[index] has. */
uint32_t bm_model_group_size(const bm_model *m, uint32_t bus_index);

/*
 * Whether a strip of this kind has this parameter, and the value limited to
 * its range (dB to BM_GAIN_MIN_DB..BM_GAIN_MAX_DB, pan to -1..1, switches
 * to 0 / 1).  `index` is the bus slot for the send parameters.  A group
 * has the parameters of a bus.
 */
bool bm_param_applies(bm_strip_kind kind, bm_param param);
float bm_param_clamp(bm_param param, float value);

/*
 * Reads / writes one parameter of a strip in the model.  The strip is given
 * by its index in the model's array (ignored for the master).  Returns
 * BM_ERR_INVALID when the parameter does not apply or an index is out of
 * range; also for a send to a group (no track sends to a group).  The
 * setter clamps.
 */
int bm_model_get_param(const bm_model *m, bm_strip_kind kind, uint32_t index_in_model,
                       bm_param param, uint32_t send_slot, float *value);
int bm_model_set_param(bm_model *m, bm_strip_kind kind, uint32_t index_in_model,
                       bm_param param, uint32_t send_slot, float value);

/*
 * The BM_INLINE_INSERTS original insert slots of a strip, given by its index in the
 * model's array (ignored for the master); NULL for an unknown kind or an
 * index out of range.
 */
bm_fx_slot_model *bm_model_inserts(bm_model *m, bm_strip_kind kind, uint32_t index_in_model);
const bm_fx_slot_model *bm_model_inserts_c(const bm_model *m, bm_strip_kind kind,
                                           uint32_t index_in_model);

/*
 * Makes `slot` hold a new effect of type `desc` (NULL = empty): the name
 * zero-filled, not bypassed, every parameter at its default.
 */
/* Access all positions by strip kind and model-array index (master: 0).
 * Read returns NULL for an empty or invalid position. Set copies the value;
 * an empty type clears the position. A full shared overflow pool returns FULL. */
const bm_fx_slot_model *bm_model_insert_at(const bm_model *m, bm_strip_kind kind,
                                           uint32_t index_in_model, uint32_t slot);
int bm_model_insert_store(bm_model *m, bm_strip_kind kind, uint32_t index_in_model,
                          uint32_t slot, const bm_fx_slot_model *effect);

void bm_model_insert_init(bm_fx_slot_model *slot, const bm_fx_desc *desc);

/* A parameter value limited to the range of parameter `param` of `desc`
 * (NaN = the default; a "bool" or "enum" rounded to a whole number).
 * `param` must be < desc->n_params. */
float bm_model_insert_clamp(const bm_fx_desc *desc, uint32_t param, float value);

#ifdef __cplusplus
}
#endif

#endif /* BREADMIX_BM_MODEL_H */
