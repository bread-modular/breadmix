/*
 * model_json.h - the JSON shapes that docs/PROTOCOL.md and session.json
 * have in common: settings, strips, MIDI mappings, and the names of strip
 * kinds and parameters.  Shared by src/session/ and src/server/.  Private
 * to phase (d).
 */
#ifndef BM_SESSION_MODEL_JSON_H
#define BM_SESSION_MODEL_JSON_H

#include "breadmix/bm_fx.h"
#include "breadmix/bm_json.h"
#include "breadmix/bm_model.h"

/* "track", "bus", "master"; "gain", "pan", "send", ...  NULL / false for
 * something unknown. */
const char *bm_strip_kind_name(uint8_t kind);
bool bm_strip_kind_parse(const char *name, bm_strip_kind *out);
const char *bm_param_name(uint8_t param);
bool bm_param_parse(const char *name, bm_param *out);

/* "bus", "group" (bm_bus_role); false for something unknown. */
const char *bm_bus_role_name(uint8_t role);
bool bm_bus_role_parse(const char *name, bm_bus_role *out);

/* Parameters that are on / off and may be written as true / false. */
bool bm_param_is_switch(bm_param p);
/* Parameters that need a bus. */
bool bm_param_is_send(bm_param p);

/* bm_strlcpy, but never cuts a UTF-8 character in half. */
void bm_utf8_copy(char *dst, const char *src, size_t dstlen);

/* Writers: each writes one complete value.  A track names its group
 * ("group", 0 = none) and has a send for every bus that is no group; a bus
 * says its "role". */
void bm_json_put_device(bm_json_out *o, const bm_device_model *d);
void bm_json_put_track(bm_json_out *o, const bm_model *m, const bm_track_model *t);
void bm_json_put_bus(bm_json_out *o, const bm_bus_model *b);
void bm_json_put_master(bm_json_out *o, const bm_master_model *master);
/* A strip's insert slots: BM_MAX_INSERTS entries, null for an empty one
 * (and for an effect this build does not have), else
 * {"type","bypass","params":[one number per parameter of the effect]}.
 * Part of the three above. */
void bm_json_put_inserts(bm_json_out *o, const bm_fx_slot_model *inserts);
/* hello.fx: every effect of the registry and its parameters. */
void bm_json_put_fx_registry(bm_json_out *o);
void bm_json_put_mapping(bm_json_out *o, const bm_model *m, const bm_midi_mapping *mp);

/* Writes the members "t", "id" (not for the master), "p" and, for a send,
 * "bus" into the open object: how both documents name a parameter. */
void bm_json_put_target(bm_json_out *o, uint8_t kind, uint32_t strip_id, uint8_t param,
                        uint32_t bus_id);

#endif /* BM_SESSION_MODEL_JSON_H */
