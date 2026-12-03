/*
 * bm_midi.h - MIDI input: the byte-stream parser and controller mapping
 * with "learn".
 *
 * OWNER: phase (f).  Implementation in src/midi/, tests in
 * tests/test_midi*.c.
 *
 * The signatures marked GLUE are called by src/engine/app.c and must keep
 * their shape; anything else may be added.
 *
 * Flow:  MIDI backend (raw bytes, its own thread)
 *          -> bm_midi_parser (bytes to messages)
 *          -> bm_midi_control: Control Change messages are looked up in the
 *             mapping table (port, channel, cc) and become calls to the
 *             sink (bm_app sets the parameter with origin MIDI).  In learn
 *             mode the next Control Change is not applied but reported as a
 *             new mapping for the armed target.
 *
 * The module does not depend on bm_app: it talks to a sink of callbacks, so
 * it is tested with the dummy MIDI backend alone.
 */
#ifndef BREADMIX_BM_MIDI_H
#define BREADMIX_BM_MIDI_H

#include "bm_midi_backend.h"
#include "bm_model.h"
#include "bm_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- parser ------------------------------------------------------------- */

typedef struct bm_midi_msg {
    uint8_t status;   /* status byte, channel included (0xB0 | channel) */
    uint8_t data1;
    uint8_t data2;
    uint8_t len;      /* 1, 2 or 3 bytes */
} bm_midi_msg;

/* State of one input port's byte stream.  Zero it or call init. */
typedef struct bm_midi_parser {
    uint8_t status;   /* running status; 0 = none */
    uint8_t data1;
    uint8_t have;     /* data bytes collected for the current message */
    bool    in_sysex;
} bm_midi_parser;

void bm_midi_parser_init(bm_midi_parser *p);

/*
 * Feeds one byte.  Returns true when it completed a message (*out).
 * Handles running status, realtime bytes (0xF8..0xFF) in the middle of
 * other messages, and skips System Exclusive.  Undefined status bytes,
 * stray data bytes and messages cut short are dropped without a trace; the
 * next status byte puts the parser back in step.
 */
bool bm_midi_parser_feed(bm_midi_parser *p, uint8_t byte, bm_midi_msg *out);

/* ---- controller mapping and learn -------------------------------------- */

/*
 * A controller's value as a parameter value: gain and send through the
 * fader taper (bm_cc_to_db), pan with 0 = -1, 64 = centre, 127 = +1,
 * switches on from 64 up.
 */
float bm_midi_cc_to_value(bm_param param, uint8_t cc);

/*
 * Who gets the results.  Called on the MIDI thread, and never while this
 * module holds a lock of its own: the sink takes bm_app's lock, and bm_app
 * calls into this module with that lock held.
 */
typedef struct bm_midi_sink {
    void *user;
    /* A mapped controller moved: set mapping->param of the strip to `value`
     * (dB through bm_cc_to_db for gain and send; -1..1 for pan; 0 / 1 for
     * switches). */
    void (*set_param)(void *user, const bm_midi_mapping *mapping, float value);
    /* Learn caught a controller: add this mapping (it replaces any mapping
     * of the same target and any mapping of the same controller). */
    void (*learned)(void *user, const bm_midi_mapping *mapping);
    /* The backend's on_ports_changed, passed on: a MIDI port appeared or
     * disappeared.  May be NULL. */
    void (*ports_changed)(void *user);
} bm_midi_sink;

typedef struct bm_midi_control bm_midi_control;

/* The backend is not owned.  NULL when out of memory. */
bm_midi_control *bm_midi_control_create(bm_midi_backend *backend, const bm_midi_sink *sink);
void bm_midi_control_destroy(bm_midi_control *mc);

/* GLUE.  Starts / stops the backend with this module as its receiver. */
int bm_midi_control_start(bm_midi_control *mc);
int bm_midi_control_stop(bm_midi_control *mc);

/* GLUE.  Replaces the mapping table (bm_app calls this whenever the
 * model's mappings change: learn, unmap, session load, strip removed). */
int bm_midi_control_set_mappings(bm_midi_control *mc, const bm_midi_mapping *maps, uint32_t n);

/*
 * GLUE.  Arms learn: the next Control Change on any port is reported
 * through sink.learned with `target`'s strip_kind, strip_id, param and
 * index (its port, channel and cc fields are ignored).  NULL cancels.
 * Controllers 120..127 are channel mode messages, not controllers: they are
 * neither learned nor applied.  Arming while armed replaces the target.
 * BM_ERR_UNSUPPORTED when MIDI input is not running.
 */
int bm_midi_control_learn(bm_midi_control *mc, const bm_midi_mapping *target);

/* GLUE.  Whether learn is armed, and for what. */
bool bm_midi_control_learning(bm_midi_control *mc, bm_midi_mapping *target);

#ifdef __cplusplus
}
#endif

#endif /* BREADMIX_BM_MIDI_H */
