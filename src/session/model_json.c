/* model_json.c - see model_json.h. */
#include "model_json.h"

#include "../json/utf8.h"

#include <string.h>

static const char *const kind_names[] = { "track", "bus", "master" };

/* Indexed by bm_param. */
static const char *const param_names[BM_PARAM_COUNT_] = {
    "gain", "pan", "mute", "solo", "send", "send_pre", "to_master", "source", "arm", "trim"
};

const char *bm_strip_kind_name(uint8_t kind)
{
    return kind < BM_ARRAY_LEN(kind_names) ? kind_names[kind] : NULL;
}

bool bm_strip_kind_parse(const char *name, bm_strip_kind *out)
{
    for (size_t i = 0; i < BM_ARRAY_LEN(kind_names); i++)
        if (strcmp(name, kind_names[i]) == 0) {
            *out = (bm_strip_kind)i;
            return true;
        }
    return false;
}

const char *bm_param_name(uint8_t param)
{
    return param < BM_ARRAY_LEN(param_names) ? param_names[param] : NULL;
}

bool bm_param_parse(const char *name, bm_param *out)
{
    for (size_t i = 0; i < BM_ARRAY_LEN(param_names); i++)
        if (strcmp(name, param_names[i]) == 0) {
            *out = (bm_param)i;
            return true;
        }
    return false;
}

const char *bm_bus_role_name(uint8_t role)
{
    return role == BM_BUS_ROLE_GROUP ? "group" : role == BM_BUS_ROLE_MIX ? "mix" : "return";
}

bool bm_bus_role_parse(const char *name, bm_bus_role *out)
{
    if (strcmp(name, "return") == 0) *out = BM_BUS_ROLE_BUS;
    else if (strcmp(name, "group") == 0) *out = BM_BUS_ROLE_GROUP;
    else if (strcmp(name, "mix") == 0) *out = BM_BUS_ROLE_MIX;
    else return false;
    return true;
}

bool bm_param_is_switch(bm_param p)
{
    return p != BM_PARAM_GAIN && p != BM_PARAM_PAN && p != BM_PARAM_SEND && p != BM_PARAM_TRIM;
}

bool bm_param_is_send(bm_param p)
{
    return p == BM_PARAM_SEND || p == BM_PARAM_SEND_PRE;
}

void bm_utf8_copy(char *dst, const char *src, size_t dstlen)
{
    if (dstlen == 0) return;
    size_t n = strlen(src), fit = 0;
    while (fit < n) {
        size_t k = bm_utf8_seq(src + fit, n - fit);
        if (k == 0) k = 1;   /* not our problem here; the writer replaces it */
        if (fit + k >= dstlen) break;
        fit += k;
    }
    memcpy(dst, src, fit);
    dst[fit] = '\0';
}

/* ------------------------------------------------------------------------
 * Writers
 * --------------------------------------------------------------------- */

static void put_key_str(bm_json_out *o, const char *key, const char *v)
{
    bm_json_key(o, key);
    bm_json_put_str(o, v);
}

static void put_key_uint(bm_json_out *o, const char *key, uint64_t v)
{
    bm_json_key(o, key);
    bm_json_put_uint(o, v);
}

static void put_key_float(bm_json_out *o, const char *key, float v)
{
    bm_json_key(o, key);
    bm_json_put_float(o, v);
}

static void put_key_bool(bm_json_out *o, const char *key, bool v)
{
    bm_json_key(o, key);
    bm_json_put_bool(o, v);
}

void bm_json_put_device(bm_json_out *o, const bm_device_model *d)
{
    bm_json_begin_object(o);
    put_key_str(o, "device", d->id);
    if (d->name[0]) put_key_str(o, "name", d->name);
    put_key_uint(o, "in_channels", d->in_channels);
    put_key_uint(o, "out_channels", d->out_channels);
    bm_json_end_object(o);
}

static void put_inserts(bm_json_out *o, const bm_model *m, bm_strip_kind kind, uint32_t index, bool wire);

void bm_json_put_track(bm_json_out *o, const bm_model *m, const bm_track_model *t, bool wire)
{
    bm_json_begin_object(o);
    put_key_uint(o, "id", t->id);
    put_key_str(o, "name", t->name);
    put_key_uint(o, "channels", t->channels);
    bm_json_key(o, "input");
    bm_json_begin_object(o);
    put_key_str(o, "device", t->input.device);
    put_key_uint(o, "channel", t->input.channel);
    bm_json_end_object(o);
    put_key_float(o, "trim", t->trim_db);
    put_key_float(o, "gain", t->gain_db);
    put_key_float(o, "pan", t->pan);
    put_key_bool(o, "mute", t->mute);
    put_key_bool(o, "solo", t->solo);
    put_key_bool(o, "arm", t->rec_arm);
    put_key_bool(o, "to_master", t->to_master);
    put_key_str(o, "source", t->source == BM_SOURCE_TAKE ? "take" : "live");
    const int g = bm_model_track_group(m, t);
    put_key_uint(o, "group_id", g >= 0 ? m->buses[g].id : 0);
    bm_json_key(o, "sends");
    bm_json_begin_array(o);
    for (uint32_t b = 0; b < m->n_buses; b++) {
        if (bm_bus_takes_outputs(m->buses[b].role)) continue;   /* nothing sends to a group or a mix bus */
        const bm_send_model *s = &t->sends[m->buses[b].slot];
        bm_json_begin_object(o);
        put_key_uint(o, "bus", m->buses[b].id);
        put_key_float(o, "level", s->level_db);
        put_key_bool(o, "pre", s->pre_fader);
        bm_json_end_object(o);
    }
    bm_json_end_array(o);
    bm_json_key(o, "inserts");
    put_inserts(o, m, BM_STRIP_TRACK, (uint32_t)(t - m->tracks), wire);
    bm_json_end_object(o);
}

static void put_outputs(bm_json_out *o, const bm_output_ref *outs, uint32_t n)
{
    bm_json_begin_array(o);
    for (uint32_t i = 0; i < n; i++) {
        bm_json_begin_object(o);
        put_key_str(o, "device", outs[i].device);
        put_key_uint(o, "left", outs[i].left);
        put_key_uint(o, "right", outs[i].right);
        bm_json_end_object(o);
    }
    bm_json_end_array(o);
}

void bm_json_put_bus(bm_json_out *o, const bm_model *m, const bm_bus_model *b, bool wire)
{
    bm_json_begin_object(o);
    put_key_uint(o, "id", b->id);
    put_key_str(o, "name", b->name);
    put_key_str(o, "role", bm_bus_role_name(b->role));
    put_key_uint(o, "channels", b->channels == 1 ? 1 : 2);
    /* where it plays: device "" = the master, else a direct out */
    bm_json_key(o, "outputs");
    put_outputs(o, b->outputs, b->n_outputs < BM_STRIP_OUTPUTS ? b->n_outputs : BM_STRIP_OUTPUTS);
    put_key_float(o, "gain", b->gain_db);
    put_key_float(o, "pan", b->pan);
    put_key_bool(o, "mute", b->mute);
    put_key_bool(o, "solo", b->solo);
    bm_json_key(o, "inserts");
    put_inserts(o, m, BM_STRIP_BUS, (uint32_t)(b - m->buses), wire);
    bm_json_end_object(o);
}

void bm_json_put_master(bm_json_out *o, const bm_model *m, bool wire)
{
    const bm_master_model *master = &m->master;
    bm_json_begin_object(o);
    put_key_float(o, "gain", master->gain_db);
    put_key_bool(o, "mute", master->mute);
    bm_json_key(o, "outputs");
    put_outputs(o, master->outputs,
                master->n_outputs < BM_STRIP_OUTPUTS ? master->n_outputs : BM_STRIP_OUTPUTS);
    bm_json_key(o, "inserts");
    put_inserts(o, m, BM_STRIP_MASTER, 0, wire);
    bm_json_end_object(o);
}

/* The parameters of an effect that a slot can hold. */
static unsigned fx_params(const bm_fx_desc *d)
{
    return d->n_params < BM_FX_MAX_PARAMS ? d->n_params : BM_FX_MAX_PARAMS;
}

static void put_inserts(bm_json_out *o, const bm_model *m, bm_strip_kind kind, uint32_t index, bool wire)
{
    bm_json_begin_array(o);
    uint32_t len = BM_INLINE_INSERTS;
    if (m->n_extra_inserts)
        for (uint32_t i = BM_MAX_INSERTS; i > len; i--)
            if (bm_model_insert_at(m, kind, index, i - 1)) { len = i; break; }
    for (uint32_t i = 0; i < len; i++) {
        const bm_fx_slot_model *s = bm_model_insert_at(m, kind, index, i);
        const bm_fx_desc *d = s ? bm_fx_find(s->type) : NULL;
        if (!d) {
            bm_json_put_null(o);
            continue;
        }
        bm_json_begin_object(o);
        put_key_str(o, "type", d->type);
        if (wire) {
            bm_json_key(o, "instance");
            bm_json_put_uint(o, s->instance);
        }
        put_key_bool(o, "bypass", s->bypass);
        bm_json_key(o, "params");
        bm_json_begin_array(o);
        for (unsigned k = 0; k < fx_params(d); k++) bm_json_put_float(o, s->params[k]);
        bm_json_end_array(o);
        /* The external side-chain, of an effect that has one, when it is
         * not "off, none" (what a missing one means). */
        if (bm_fx_sidechain(d) && (s->sidechain || s->key_track)) {
            bm_json_key(o, "sidechain");
            bm_json_begin_object(o);
            put_key_bool(o, "on", s->sidechain);
            bm_json_key(o, "track");
            bm_json_put_uint(o, s->key_track);
            bm_json_end_object(o);
        }
        bm_json_end_object(o);
    }
    bm_json_end_array(o);
}

/* A text of the registry; NULL is "". */
static void put_key_text(bm_json_out *o, const char *key, const char *v)
{
    put_key_str(o, key, v ? v : "");
}

void bm_json_put_fx_registry(bm_json_out *o)
{
    bm_json_begin_array(o);
    for (unsigned i = 0; i < bm_fx_count(); i++) {
        const bm_fx_desc *d = bm_fx_at(i);
        if (!d || !d->type || !d->type[0]) continue;
        bm_json_begin_object(o);
        put_key_text(o, "type", d->type);
        put_key_text(o, "label", d->label);
        put_key_bool(o, "sidechain", bm_fx_sidechain(d));
        bm_json_key(o, "params");
        bm_json_begin_array(o);
        for (unsigned k = 0; d->params && k < fx_params(d); k++) {
            const bm_fx_param_desc *p = &d->params[k];
            bm_json_begin_object(o);
            put_key_text(o, "id", p->id);
            put_key_text(o, "label", p->label);
            put_key_text(o, "unit", p->unit);
            put_key_text(o, "kind", p->kind);
            put_key_text(o, "options", p->options);
            put_key_float(o, "min", p->min);
            put_key_float(o, "max", p->max);
            put_key_float(o, "def", p->def);
            put_key_float(o, "step", p->step);
            bm_json_end_object(o);
        }
        bm_json_end_array(o);
        bm_json_end_object(o);
    }
    bm_json_end_array(o);
}

void bm_json_put_target(bm_json_out *o, uint8_t kind, uint32_t strip_id, uint8_t param,
                        uint32_t bus_id)
{
    put_key_str(o, "t", bm_strip_kind_name(kind));
    if (kind != BM_STRIP_MASTER) put_key_uint(o, "id", strip_id);
    put_key_str(o, "p", bm_param_name(param));
    if (bm_param_is_send((bm_param)param)) put_key_uint(o, "bus", bus_id);
}

void bm_json_put_mapping(bm_json_out *o, const bm_model *m, const bm_midi_mapping *mp)
{
    int b = bm_model_find_bus_slot(m, mp->index);
    bm_json_begin_object(o);
    put_key_str(o, "port", mp->port);
    put_key_uint(o, "channel", mp->channel);
    put_key_uint(o, "cc", mp->cc);
    bm_json_put_target(o, mp->strip_kind, mp->strip_id, mp->param,
                       b >= 0 ? m->buses[b].id : 0);
    bm_json_end_object(o);
}
