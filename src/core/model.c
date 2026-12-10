/*
 * model.c - helpers for the session model (see bm_model.h).  Pure data
 * manipulation; the caller (bm_app) does the locking.
 */
#include "breadmix/bm_model.h"

#include "breadmix/bm_util.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

void bm_model_init(bm_model *m)
{
    memset(m, 0, sizeof *m);
    m->revision = 1;
    m->next_id = 1;
    m->settings.sample_rate = BM_DEFAULT_SAMPLE_RATE;
    m->settings.bit_depth = BM_DEFAULT_BIT_DEPTH;
    m->settings.block_frames = BM_DEFAULT_BLOCK_FRAMES;
    m->settings.out_left = 0;
    m->settings.out_right = 1;
    m->master.gain_db = 0.0f;
    for (int i = 0; i < BM_DEFAULT_BUSES; i++) bm_model_add_bus(m, NULL);
}

int bm_model_find_track(const bm_model *m, uint32_t id)
{
    for (uint32_t i = 0; i < m->n_tracks; i++)
        if (m->tracks[i].id == id) return (int)i;
    return -1;
}

int bm_model_find_bus(const bm_model *m, uint32_t id)
{
    for (uint32_t i = 0; i < m->n_buses; i++)
        if (m->buses[i].id == id) return (int)i;
    return -1;
}

int bm_model_find_track_slot(const bm_model *m, uint16_t slot)
{
    for (uint32_t i = 0; i < m->n_tracks; i++)
        if (m->tracks[i].slot == slot) return (int)i;
    return -1;
}

int bm_model_find_bus_slot(const bm_model *m, uint16_t slot)
{
    for (uint32_t i = 0; i < m->n_buses; i++)
        if (m->buses[i].slot == slot) return (int)i;
    return -1;
}

int bm_model_add_track(bm_model *m, const char *name, uint8_t channels,
                       const bm_input_ref *input)
{
    if (channels != 1 && channels != 2) return BM_ERR_INVALID;
    if (m->n_tracks >= BM_MAX_TRACKS) return BM_ERR_FULL;

    uint16_t slot = 0;
    while (bm_model_find_track_slot(m, slot) >= 0) slot++;

    bm_track_model *t = &m->tracks[m->n_tracks];
    memset(t, 0, sizeof *t);
    t->id = m->next_id++;
    t->slot = slot;
    t->channels = channels;
    t->source = BM_SOURCE_LIVE;
    if (name && *name) bm_strlcpy(t->name, name, sizeof t->name);
    else snprintf(t->name, sizeof t->name, "Track %u", (unsigned)(m->n_tracks + 1));
    if (input) t->input = *input;
    t->gain_db = 0.0f;
    t->pan = 0.0f;
    t->rec_arm = true;
    t->to_master = true;
    for (int s = 0; s < BM_MAX_BUSES; s++) {
        t->sends[s].level_db = BM_GAIN_MIN_DB;
        t->sends[s].pre_fader = false;
    }
    m->revision++;
    return (int)m->n_tracks++;
}

int bm_model_add_bus(bm_model *m, const char *name)
{
    if (m->n_buses >= BM_MAX_BUSES) return BM_ERR_FULL;

    uint16_t slot = 0;
    while (bm_model_find_bus_slot(m, slot) >= 0) slot++;

    bm_bus_model *b = &m->buses[m->n_buses];
    memset(b, 0, sizeof *b);
    b->id = m->next_id++;
    b->slot = slot;
    b->channels = 2;
    b->n_outputs = 1;             /* outputs[0], all zero: the master */
    if (name && *name) bm_strlcpy(b->name, name, sizeof b->name);
    else snprintf(b->name, sizeof b->name, "Bus %u", (unsigned)(m->n_buses + 1));
    b->gain_db = 0.0f;
    for (uint32_t i = 0; i < m->n_tracks; i++) {
        m->tracks[i].sends[slot].level_db = BM_GAIN_MIN_DB;
        m->tracks[i].sends[slot].pre_fader = false;
    }
    m->revision++;
    return (int)m->n_buses++;
}

bool bm_output_ref_set_lr(bm_output_ref *out, const char *device, uint16_t left, uint16_t right)
{
    memset(out, 0, sizeof *out);
    if (!device || !*device) return true;
    if (!bm_strlcpy(out->device, device, sizeof out->device)) {
        memset(out, 0, sizeof *out);
        return false;
    }
    out->left = left;
    out->right = right;
    return true;
}

bool bm_output_ref_set(bm_output_ref *out, const char *device, uint16_t channel)
{
    /* the last channel there is has no neighbour: both sides on it */
    const uint16_t right = channel < BM_NO_INPUT - 1 ? (uint16_t)(channel + 1) : channel;
    return bm_output_ref_set_lr(out, device, channel, right);
}

int bm_output_list_set(bm_output_ref *dst, uint8_t *n_dst, const bm_output_ref *src,
                       uint32_t n, bool master)
{
    const uint32_t max = master ? BM_STRIP_OUTPUTS - 1 : BM_STRIP_OUTPUTS;
    if (n > max) return BM_ERR_FULL;
    if (n && !src) return BM_ERR_INVALID;
    bm_output_ref list[BM_STRIP_OUTPUTS];
    memset(list, 0, sizeof list);
    bool to_master = false;
    for (uint32_t i = 0; i < n; i++) {
        if (!bm_output_ref_set_lr(&list[i], src[i].device, src[i].left, src[i].right))
            return BM_ERR_INVALID;
        if (list[i].left == BM_NO_INPUT || list[i].right == BM_NO_INPUT) return BM_ERR_INVALID;
        if (list[i].device[0] != '\0') continue;
        if (master || to_master) return BM_ERR_INVALID;
        to_master = true;
    }
    memcpy(dst, list, max * sizeof list[0]);
    *n_dst = (uint8_t)n;
    return BM_OK;
}

/* Drops the mappings for which `gone` says so, keeping the others' order. */
static void drop_mappings(bm_model *m, uint8_t kind, uint32_t strip_id,
                          bool only_send, uint8_t send_slot)
{
    uint32_t w = 0;
    for (uint32_t r = 0; r < m->n_mappings; r++) {
        const bm_midi_mapping *mp = &m->mappings[r];
        bool gone;
        if (only_send)
            gone = mp->strip_kind == BM_STRIP_TRACK && mp->index == send_slot &&
                   (mp->param == BM_PARAM_SEND || mp->param == BM_PARAM_SEND_PRE);
        else
            gone = mp->strip_kind == kind && mp->strip_id == strip_id;
        if (!gone) m->mappings[w++] = *mp;
    }
    m->n_mappings = w;
}

/* Ordered by realtime strip address, then position. Realtime strip slots
 * are stable when the model arrays move, but must be cleared before reuse. */
static uint32_t insert_address(bm_strip_kind kind, uint32_t rt_slot, uint32_t slot)
{
    return ((uint32_t)kind * BM_MAX_TRACKS + rt_slot) * BM_MAX_INSERTS + slot;
}

static uint32_t extra_lower_bound(const bm_model *m, uint32_t address)
{
    uint32_t lo = 0, hi = m->n_extra_inserts;
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2;
        if (m->extra_inserts[mid].address < address) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

static void extra_erase(bm_model *m, uint32_t lo, uint32_t hi)
{
    memmove(&m->extra_inserts[lo], &m->extra_inserts[hi],
            (m->n_extra_inserts - hi) * sizeof m->extra_inserts[0]);
    m->n_extra_inserts -= hi - lo;
}

static void drop_extra_inserts(bm_model *m, bm_strip_kind kind, uint32_t rt_slot)
{
    extra_erase(m, extra_lower_bound(m, insert_address(kind, rt_slot, 0)),
                extra_lower_bound(m, insert_address(kind, rt_slot, BM_MAX_INSERTS)));
}

int bm_model_remove_track(bm_model *m, uint32_t id)
{
    int i = bm_model_find_track(m, id);
    if (i < 0) return BM_ERR_NOT_FOUND;
    drop_extra_inserts(m, BM_STRIP_TRACK, m->tracks[i].slot);
    memmove(&m->tracks[i], &m->tracks[i + 1],
            (m->n_tracks - (uint32_t)i - 1) * sizeof m->tracks[0]);
    m->n_tracks--;
    drop_mappings(m, BM_STRIP_TRACK, id, false, 0);
    m->revision++;
    return BM_OK;
}

int bm_model_remove_bus(bm_model *m, uint32_t id)
{
    int i = bm_model_find_bus(m, id);
    if (i < 0) return BM_ERR_NOT_FOUND;
    uint8_t slot = (uint8_t)m->buses[i].slot;
    drop_extra_inserts(m, BM_STRIP_BUS, slot);
    memmove(&m->buses[i], &m->buses[i + 1],
            (m->n_buses - (uint32_t)i - 1) * sizeof m->buses[0]);
    m->n_buses--;
    drop_mappings(m, BM_STRIP_BUS, id, false, 0);
    drop_mappings(m, 0, 0, true, slot);       /* the sends into it */
    for (uint32_t t = 0; t < m->n_tracks; t++) {
        m->tracks[t].sends[slot].level_db = BM_GAIN_MIN_DB;
        m->tracks[t].sends[slot].pre_fader = false;
        if (m->tracks[t].group_id == id) m->tracks[t].group_id = 0;   /* its members */
    }
    m->revision++;
    return BM_OK;
}

/* ------------------------------------------------------------------------
 * Groups
 * --------------------------------------------------------------------- */

int bm_model_add_group(bm_model *m, const char *name)
{
    uint32_t groups = 0;
    for (uint32_t i = 0; i < m->n_buses; i++) groups += m->buses[i].role == BM_BUS_ROLE_GROUP;
    const int i = bm_model_add_bus(m, name);
    if (i < 0) return i;
    bm_bus_model *b = &m->buses[i];
    b->role = BM_BUS_ROLE_GROUP;
    if (!name || !*name) snprintf(b->name, sizeof b->name, "Group %u", (unsigned)(groups + 1));
    return i;
}

bool bm_model_slot_is_group(const bm_model *m, uint16_t bus_slot)
{
    const int b = bm_model_find_bus_slot(m, bus_slot);
    return b >= 0 && bm_bus_takes_outputs(m->buses[b].role);
}

int bm_model_set_bus_role(bm_model *m, uint32_t id, uint8_t role)
{
    const int i = bm_model_find_bus(m, id);
    if (i < 0) return BM_ERR_NOT_FOUND;
    bm_bus_model *b = &m->buses[i];
    if (role != BM_BUS_ROLE_BUS && role != BM_BUS_ROLE_MIX) return BM_ERR_INVALID;
    if (b->role == BM_BUS_ROLE_GROUP) return BM_ERR_INVALID;
    if (b->role == role) return BM_OK;
    b->role = role;
    for (uint32_t t = 0; t < m->n_tracks; t++) {
        /* nothing sends to a mix bus, and a send bus starts with none */
        m->tracks[t].sends[b->slot].level_db = BM_GAIN_MIN_DB;
        m->tracks[t].sends[b->slot].pre_fader = false;
        if (role == BM_BUS_ROLE_BUS && m->tracks[t].group_id == id) m->tracks[t].group_id = 0;
    }
    if (role == BM_BUS_ROLE_MIX) drop_mappings(m, 0, 0, true, (uint8_t)b->slot);
    return BM_OK;
}

int bm_model_set_group(bm_model *m, uint32_t track_id, uint32_t group_id)
{
    const int t = bm_model_find_track(m, track_id);
    if (t < 0) return BM_ERR_NOT_FOUND;
    if (group_id != 0) {
        const int b = bm_model_find_bus(m, group_id);
        if (b < 0) return BM_ERR_NOT_FOUND;
        if (!bm_bus_takes_outputs(m->buses[b].role)) return BM_ERR_INVALID;
    }
    m->tracks[t].group_id = group_id;
    return BM_OK;
}

int bm_model_track_group(const bm_model *m, const bm_track_model *t)
{
    if (t->group_id == 0) return -1;
    const int b = bm_model_find_bus(m, t->group_id);
    return b >= 0 && bm_bus_takes_outputs(m->buses[b].role) ? b : -1;
}

uint32_t bm_model_group_size(const bm_model *m, uint32_t bus_index)
{
    if (bus_index >= m->n_buses || !bm_bus_takes_outputs(m->buses[bus_index].role)) return 0;
    uint32_t n = 0;
    for (uint32_t t = 0; t < m->n_tracks; t++) n += m->tracks[t].group_id == m->buses[bus_index].id;
    return n;
}

bool bm_param_applies(bm_strip_kind kind, bm_param param)
{
    switch (param) {
    case BM_PARAM_GAIN:
    case BM_PARAM_MUTE:
        return kind == BM_STRIP_TRACK || kind == BM_STRIP_BUS || kind == BM_STRIP_MASTER;
    case BM_PARAM_PAN:
    case BM_PARAM_SOLO:
        return kind == BM_STRIP_TRACK || kind == BM_STRIP_BUS;
    case BM_PARAM_SEND:
    case BM_PARAM_SEND_PRE:
    case BM_PARAM_TO_MASTER:
    case BM_PARAM_SOURCE:
    case BM_PARAM_REC_ARM:
    case BM_PARAM_TRIM:
        return kind == BM_STRIP_TRACK;
    default:
        return false;
    }
}

float bm_param_clamp(bm_param param, float value)
{
    if (value != value) value = 0.0f;   /* NaN from a broken client */
    switch (param) {
    case BM_PARAM_GAIN:
    case BM_PARAM_SEND:
        return bm_clampf(value, BM_GAIN_MIN_DB, BM_GAIN_MAX_DB);
    case BM_PARAM_TRIM:
        return bm_clampf(value, -24.0f, 24.0f);
    case BM_PARAM_PAN:
        return bm_clampf(value, -1.0f, 1.0f);
    default:
        return value >= 0.5f ? 1.0f : 0.0f;
    }
}

/* One accessor for both directions keeps get and set from drifting apart:
 * `set` true writes *value (already clamped), false reads into *value. */
static int access_param(bm_model *m, bm_strip_kind kind, uint32_t idx, bm_param param,
                        uint32_t send_slot, float *value, bool set)
{
    if (!bm_param_applies(kind, param)) return BM_ERR_INVALID;

#define BM_ACCESS_F(field) do { if (set) (field) = *value; else *value = (field); } while (0)
#define BM_ACCESS_B(field) do { if (set) (field) = *value >= 0.5f; else *value = (field) ? 1.0f : 0.0f; } while (0)

    if (kind == BM_STRIP_MASTER) {
        if (param == BM_PARAM_GAIN) BM_ACCESS_F(m->master.gain_db);
        else BM_ACCESS_B(m->master.mute);
        return BM_OK;
    }
    if (kind == BM_STRIP_BUS) {
        if (idx >= m->n_buses) return BM_ERR_INVALID;
        bm_bus_model *b = &m->buses[idx];
        switch (param) {
        case BM_PARAM_GAIN: BM_ACCESS_F(b->gain_db); break;
        case BM_PARAM_PAN:  BM_ACCESS_F(b->pan); break;
        case BM_PARAM_MUTE: BM_ACCESS_B(b->mute); break;
        default:            BM_ACCESS_B(b->solo); break;
        }
        return BM_OK;
    }

    if (idx >= m->n_tracks) return BM_ERR_INVALID;
    bm_track_model *t = &m->tracks[idx];
    switch (param) {
    case BM_PARAM_GAIN:      BM_ACCESS_F(t->gain_db); break;
    case BM_PARAM_TRIM:      BM_ACCESS_F(t->trim_db); break;
    case BM_PARAM_PAN:       BM_ACCESS_F(t->pan); break;
    case BM_PARAM_MUTE:      BM_ACCESS_B(t->mute); break;
    case BM_PARAM_SOLO:      BM_ACCESS_B(t->solo); break;
    case BM_PARAM_TO_MASTER: BM_ACCESS_B(t->to_master); break;
    case BM_PARAM_REC_ARM:   BM_ACCESS_B(t->rec_arm); break;
    case BM_PARAM_SOURCE:
        if (set) t->source = *value >= 0.5f ? BM_SOURCE_TAKE : BM_SOURCE_LIVE;
        else *value = t->source == BM_SOURCE_TAKE ? 1.0f : 0.0f;
        break;
    case BM_PARAM_SEND:
    case BM_PARAM_SEND_PRE:
        if (send_slot >= BM_MAX_BUSES || bm_model_find_bus_slot(m, (uint16_t)send_slot) < 0 ||
            bm_model_slot_is_group(m, (uint16_t)send_slot))
            return BM_ERR_INVALID;
        if (param == BM_PARAM_SEND) BM_ACCESS_F(t->sends[send_slot].level_db);
        else BM_ACCESS_B(t->sends[send_slot].pre_fader);
        break;
    default:
        return BM_ERR_INVALID;
    }
    return BM_OK;

#undef BM_ACCESS_F
#undef BM_ACCESS_B
}

int bm_model_get_param(const bm_model *m, bm_strip_kind kind, uint32_t index_in_model,
                       bm_param param, uint32_t send_slot, float *value)
{
    /* access_param only reads when set is false. */
    return access_param((bm_model *)(uintptr_t)m, kind, index_in_model, param, send_slot,
                        value, false);
}

int bm_model_set_param(bm_model *m, bm_strip_kind kind, uint32_t index_in_model,
                       bm_param param, uint32_t send_slot, float value)
{
    float v = bm_param_clamp(param, value);
    return access_param(m, kind, index_in_model, param, send_slot, &v, true);
}

bm_fx_slot_model *bm_model_inserts(bm_model *m, bm_strip_kind kind, uint32_t index_in_model)
{
    switch (kind) {
    case BM_STRIP_TRACK:
        return index_in_model < m->n_tracks ? m->tracks[index_in_model].inserts : NULL;
    case BM_STRIP_BUS:
        return index_in_model < m->n_buses ? m->buses[index_in_model].inserts : NULL;
    case BM_STRIP_MASTER:
        return m->master.inserts;
    default:
        return NULL;
    }
}

const bm_fx_slot_model *bm_model_inserts_c(const bm_model *m, bm_strip_kind kind,
                                           uint32_t index_in_model)
{
    return bm_model_inserts((bm_model *)(uintptr_t)m, kind, index_in_model);
}

static uint32_t insert_rt_slot(const bm_model *m, bm_strip_kind kind, uint32_t index)
{
    if (kind == BM_STRIP_TRACK) return m->tracks[index].slot;
    if (kind == BM_STRIP_BUS) return m->buses[index].slot;
    return 0;
}

const bm_fx_slot_model *bm_model_insert_at(const bm_model *m, bm_strip_kind kind,
                                           uint32_t index, uint32_t slot)
{
    const bm_fx_slot_model *base = bm_model_inserts_c(m, kind, index);
    if (!base || slot >= BM_MAX_INSERTS) return NULL;
    if (slot < BM_INLINE_INSERTS) return base[slot].type[0] ? &base[slot] : NULL;
    const uint32_t address = insert_address(kind, insert_rt_slot(m, kind, index), slot);
    const uint32_t i = extra_lower_bound(m, address);
    return i < m->n_extra_inserts && m->extra_inserts[i].address == address
        ? &m->extra_inserts[i].effect : NULL;
}

int bm_model_insert_store(bm_model *m, bm_strip_kind kind, uint32_t index,
                          uint32_t slot, const bm_fx_slot_model *effect)
{
    bm_fx_slot_model *base = bm_model_inserts(m, kind, index);
    if (!base || slot >= BM_MAX_INSERTS) return BM_ERR_INVALID;
    const bm_fx_slot_model value = effect ? *effect : (bm_fx_slot_model){ 0 };
    if (slot < BM_INLINE_INSERTS) {
        base[slot] = value;
        return BM_OK;
    }
    const uint32_t address = insert_address(kind, insert_rt_slot(m, kind, index), slot);
    const uint32_t i = extra_lower_bound(m, address);
    const bool exists = i < m->n_extra_inserts && m->extra_inserts[i].address == address;
    if (!value.type[0]) {
        if (exists) extra_erase(m, i, i + 1);
    } else {
        if (!exists) {
            if (m->n_extra_inserts == BM_EXTRA_INSERTS) return BM_ERR_FULL;
            memmove(&m->extra_inserts[i + 1], &m->extra_inserts[i],
                    (m->n_extra_inserts - i) * sizeof m->extra_inserts[0]);
            m->extra_inserts[i].address = address;
            m->n_extra_inserts++;
        }
        m->extra_inserts[i].effect = value;
    }
    return BM_OK;
}

void bm_model_insert_init(bm_fx_slot_model *slot, const bm_fx_desc *desc)
{
    memset(slot, 0, sizeof *slot);
    if (!desc) return;
    bm_strlcpy(slot->type, desc->type, sizeof slot->type);
    for (uint32_t i = 0; i < desc->n_params && i < BM_FX_MAX_PARAMS; i++)
        slot->params[i] = bm_model_insert_clamp(desc, i, desc->params[i].def);
}

float bm_model_insert_clamp(const bm_fx_desc *desc, uint32_t param, float value)
{
    const bm_fx_param_desc *p = &desc->params[param];
    if (value != value) value = p->def;            /* NaN */
    if (value < p->min) value = p->min;
    if (value > p->max) value = p->max;
    /* A switch or a choice is a whole number, as the processor takes it. */
    if (p->kind && (strcmp(p->kind, "bool") == 0 || strcmp(p->kind, "enum") == 0)) {
        value = roundf(value);
        if (value > p->max) value = p->max;
    }
    return value;
}
