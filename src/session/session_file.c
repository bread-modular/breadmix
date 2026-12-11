/*
 * session_file.c - session.json: model -> text and text -> model, saving
 * and creating (see bm_session.h and docs/SESSION_FORMAT.md, section 3).
 */
#include "breadmix/bm_session.h"

#include "breadmix/bm_json.h"
#include "breadmix/bm_platform.h"
#include "breadmix/bm_util.h"
#include "model_json.h"
#include "session_private.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------------
 * Writing
 * --------------------------------------------------------------------- */

static void write_model(bm_json_out *o, const bm_model *m)
{
    const bm_settings *s = &m->settings;
    bm_json_out_indent(o, 2);
    bm_json_begin_object(o);
    bm_json_key(o, "format");
    bm_json_put_int(o, BM_SESSION_FORMAT);
    bm_json_key(o, "app");
    bm_json_put_str(o, "breadmix " BM_VERSION_STRING);
    bm_json_key(o, "name");
    bm_json_put_str(o, m->session_name);
    bm_json_key(o, "saved_ms");
    bm_json_put_int(o, bm_wallclock_ms());
    bm_json_key(o, "next_id");
    bm_json_put_uint(o, m->next_id);

    bm_json_key(o, "settings");
    bm_json_begin_object(o);
    bm_json_key(o, "sample_rate");
    bm_json_put_uint(o, s->sample_rate);
    bm_json_key(o, "bit_depth");
    bm_json_put_uint(o, s->bit_depth);
    bm_json_key(o, "block_frames");
    bm_json_put_uint(o, s->block_frames);
    bm_json_key(o, "clock_master");
    bm_json_put_str(o, s->clock_master);
    bm_json_key(o, "devices");
    bm_json_begin_array(o);
    for (uint32_t i = 0; i < s->n_devices && i < BM_ARRAY_LEN(s->devices); i++)
        bm_json_put_device(o, &s->devices[i]);
    bm_json_end_array(o);
    bm_json_end_object(o);

    bm_json_key(o, "tracks");
    bm_json_begin_array(o);
    for (uint32_t i = 0; i < m->n_tracks; i++) bm_json_put_track(o, m, &m->tracks[i], false);
    bm_json_end_array(o);
    bm_json_key(o, "buses");
    bm_json_begin_array(o);
    for (uint32_t i = 0; i < m->n_buses; i++) bm_json_put_bus(o, m, &m->buses[i], false);
    bm_json_end_array(o);
    bm_json_key(o, "master");
    bm_json_put_master(o, m, false);
    bm_json_key(o, "midi");
    bm_json_begin_object(o);
    bm_json_key(o, "mappings");
    bm_json_begin_array(o);
    for (uint32_t i = 0; i < m->n_mappings; i++) bm_json_put_mapping(o, m, &m->mappings[i]);
    bm_json_end_array(o);
    bm_json_end_object(o);
    bm_json_end_object(o);
}

/* The previous session.json becomes session.json.bak.  A copy, not a rename:
 * at no moment may session.json be missing. */
static void keep_backup(const char *path)
{
    char bak[BM_PATH_LEN];
    char *old = NULL;
    size_t len;
    int rc = bm_fs_read_all(path, &old, &len, BM_SESSION_MAX_BYTES);
    if (rc == BM_ERR_NOT_FOUND) return;   /* the first save */
    if (rc == BM_OK) {
        int n = snprintf(bak, sizeof bak, "%s.bak", path);
        rc = n < 0 || (size_t)n >= sizeof bak ? BM_ERR_INVALID
                                              : bm_fs_write_atomic(bak, old, len);
    }
    free(old);
    /* Saving the present state matters more than keeping the last one. */
    if (rc != BM_OK) bm_log(BM_LOG_WARN, "%s.bak not written: %s", path, bm_strerror(rc));
}

int bm_session_save(const char *session_dir, const bm_model *model)
{
    char path[BM_PATH_LEN];
    if (!session_dir || !*session_dir || !model) return BM_ERR_INVALID;
    if (!bm_path_join(path, sizeof path, session_dir, BM_SESSION_FILE)) return BM_ERR_INVALID;

    bm_json_out *o = bm_json_out_create();
    if (!o) return BM_ERR_NOMEM;
    write_model(o, model);
    size_t len;
    const char *text = bm_json_out_text(o, &len);
    int rc = text ? BM_OK : BM_ERR_NOMEM;
    if (rc == BM_OK) {
        keep_backup(path);
        rc = bm_fs_write_atomic(path, text, len);
    }
    bm_json_out_destroy(o);
    return rc;
}

static bool any_entry(void *user, const char *name, bool is_dir)
{
    (void)name;
    (void)is_dir;
    *(bool *)user = true;
    return false;
}

/* Makes the entry of `path` in its parent directory durable. */
static int sync_parent(const char *path)
{
    char dir[BM_PATH_LEN];
    if (!bm_strlcpy(dir, path, sizeof dir)) return BM_ERR_INVALID;
    size_t len = strlen(dir);
    while (len > 1 && dir[len - 1] == '/') dir[--len] = '\0';
    char *slash = strrchr(dir, '/');
    if (!slash) return bm_fs_sync_dir(".");
    if (slash == dir) slash++;
    *slash = '\0';
    return bm_fs_sync_dir(dir);
}

int bm_session_create(const char *session_dir, const bm_model *model)
{
    char takes[BM_PATH_LEN];
    if (!session_dir || !*session_dir || !model) return BM_ERR_INVALID;
    if (!bm_path_join(takes, sizeof takes, session_dir, "takes")) return BM_ERR_INVALID;

    bool used = false;
    int rc = bm_fs_list(session_dir, any_entry, &used);
    if (rc == BM_OK && used) return BM_ERR_EXISTS;
    const bool existed = rc == BM_OK;
    if (!existed && bm_fs_stat(session_dir, NULL) == BM_OK) return BM_ERR_EXISTS;   /* a file */

    rc = bm_fs_mkdir_p(takes);
    if (rc == BM_OK) rc = bm_session_save(session_dir, model);
    if (rc == BM_OK) rc = bm_fs_sync_dir(session_dir);
    if (rc == BM_OK) rc = sync_parent(session_dir);
    if (rc != BM_OK) {   /* leave nothing half-made behind */
        char file[BM_PATH_LEN];
        if (bm_path_join(file, sizeof file, session_dir, BM_SESSION_FILE)) bm_fs_remove(file);
        bm_fs_remove(takes);
        if (!existed) bm_fs_remove(session_dir);
    }
    return rc;
}

/* ------------------------------------------------------------------------
 * Reading
 *
 * The rule: a missing member keeps its default, a level outside its range
 * is clamped, and everything else that is not as documented makes the file
 * "damaged": a guess could silently route or record the wrong thing.
 * --------------------------------------------------------------------- */

typedef struct reader {
    bm_model   *m;
    const char *path;      /* for messages */
    bool        failed;
    uint32_t    max_id;
    /* Legacy format migration (settings.master + settings.out -> master.outputs[0]). */
    bool        legacy_master_out;
    char        legacy_master_id[BM_ID_LEN];
    uint16_t    legacy_out_left;
    uint16_t    legacy_out_right;
} reader;

static bool damaged(reader *r, const char *fmt, ...) BM_PRINTF(2, 3);

/* Reports the first problem only; returns false. */
static bool damaged(reader *r, const char *fmt, ...)
{
    if (r->failed) return false;
    r->failed = true;
    char what[200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(what, sizeof what, fmt, ap);
    va_end(ap);
    bm_log(BM_LOG_ERROR, "%s: %s", r->path, what);
    return false;
}

static bool want(reader *r, const bm_json *v, bm_json_type type, const char *what)
{
    static const char *const names[] = { "null", "a boolean", "a number", "a string",
                                         "an array", "an object" };
    if (bm_json_typeof(v) == type) return true;
    return damaged(r, "%s is not %s", what, names[type]);
}

/* Each of these leaves *out alone when the member is missing. */

static bool read_uint(reader *r, const bm_json *obj, const char *key, int64_t lo, int64_t hi,
                      uint32_t *out)
{
    const bm_json *v = bm_json_get(obj, key);
    int64_t i;
    if (!v) return true;
    if (!bm_json_int(v, lo, hi, &i))
        return damaged(r, "\"%s\" is not a whole number from %lld to %lld", key, (long long)lo,
                       (long long)hi);
    *out = (uint32_t)i;
    return true;
}

static bool read_level(reader *r, const bm_json *obj, const char *key, bm_param range, float *out)
{
    const bm_json *v = bm_json_get(obj, key);
    if (!v) return true;
    if (!want(r, v, BM_JSON_NUMBER, key)) return false;
    double d = bm_json_num(v, 0.0);
    /* First into what a float can hold, then into the parameter's range. */
    d = d < -1e6 ? -1e6 : d > 1e6 ? 1e6 : d;
    *out = bm_param_clamp(range, (float)d);
    return true;
}

static bool read_bool(reader *r, const bm_json *obj, const char *key, bool *out)
{
    const bm_json *v = bm_json_get(obj, key);
    if (!v) return true;
    if (!want(r, v, BM_JSON_BOOL, key)) return false;
    *out = bm_json_bool(v, false);
    return true;
}

static bool read_name(reader *r, const bm_json *obj, char *out)
{
    const bm_json *v = bm_json_get(obj, "name");
    if (!v) return true;
    const char *s = bm_json_str(v, NULL);
    if (!s) return damaged(r, "\"name\" is not a text");
    if (*s) bm_utf8_copy(out, s, BM_NAME_LEN);
    return true;
}

/* Ids must come through whole: a cut one could be another device.  One that
 * is too long cannot be a device of ours, so it becomes "none". */
static bool read_device_id(reader *r, const bm_json *obj, const char *key, char *out)
{
    const bm_json *v = bm_json_get(obj, key);
    if (!v) return true;
    const char *s = bm_json_str(v, NULL);
    if (!s) return damaged(r, "\"%s\" is not a device id", key);
    if (!bm_strlcpy(out, s, BM_ID_LEN)) {
        bm_log(BM_LOG_WARN, "%s: device id too long, ignored: %s", r->path, s);
        out[0] = '\0';
    }
    return true;
}

static bool read_device(reader *r, const bm_json *v, bm_device_model *d)
{
    uint32_t nin = d->in_channels, nout = d->out_channels;
    if (!want(r, v, BM_JSON_OBJECT, "a device")) return false;
    if (!read_device_id(r, v, "device", d->id)) return false;
    if (!read_name(r, v, d->name)) return false;
    if (!read_uint(r, v, "in_channels", 0, 0xFFFF, &nin)) return false;
    if (!read_uint(r, v, "out_channels", 0, 0xFFFF, &nout)) return false;
    d->in_channels = (uint16_t)nin;
    d->out_channels = (uint16_t)nout;
    return true;
}

static bool has_device_id(const bm_settings *s, const char *id)
{
    for (uint32_t i = 0; i < s->n_devices; i++)
        if (strcmp(s->devices[i].id, id) == 0) return true;
    return false;
}

static bool read_settings(reader *r, const bm_json *v)
{
    bm_settings *s = &r->m->settings;
    if (!v) return true;
    if (!want(r, v, BM_JSON_OBJECT, "\"settings\"")) return false;

    uint32_t depth = s->bit_depth;
    if (!read_uint(r, v, "sample_rate", BM_SESSION_MIN_RATE, BM_SESSION_MAX_RATE,
                   &s->sample_rate) ||
        !read_uint(r, v, "bit_depth", 16, 24, &depth) ||
        !read_uint(r, v, "block_frames", 1, BM_MAX_BLOCK, &s->block_frames))
        return false;
    if (depth != 16 && depth != 24) return damaged(r, "\"bit_depth\" is neither 16 nor 24");
    s->bit_depth = (uint8_t)depth;

    const bm_json *devs = bm_json_get(v, "devices");
    if (devs) {
        if (!want(r, devs, BM_JSON_ARRAY, "\"devices\"")) return false;
        if (bm_json_len(devs) > BM_ARRAY_LEN(s->devices))
            return damaged(r, "too many audio devices");
        s->n_devices = 0;
        for (size_t i = 0; i < bm_json_len(devs); i++) {
            bm_device_model d;
            memset(&d, 0, sizeof d);
            if (!read_device(r, bm_json_at(devs, i), &d)) return false;
            if (!d.id[0]) return damaged(r, "an audio device has an empty id");
            if (has_device_id(s, d.id)) return damaged(r, "duplicate audio device \"%s\"", d.id);
            s->devices[s->n_devices++] = d;
        }
        if (!read_device_id(r, v, "clock_master", s->clock_master)) return false;
        if (s->clock_master[0] && !has_device_id(s, s->clock_master))
            return damaged(r, "\"clock_master\" is not among \"devices\"");
        return true;
    }

    /* Legacy format: master + extra + out -> devices[] + clock_master + master.outputs[0]. */
    bm_device_model master;
    memset(&master, 0, sizeof master);
    const bm_json *d = bm_json_get(v, "master");
    if (d && !read_device(r, d, &master)) return false;
    bm_device_model extra[BM_MAX_DEVICES - 1];
    uint32_t n_extra = 0;
    d = bm_json_get(v, "extra");
    if (d) {
        if (!want(r, d, BM_JSON_ARRAY, "\"extra\"")) return false;
        if (bm_json_len(d) > BM_ARRAY_LEN(extra)) return damaged(r, "too many extra devices");
        n_extra = (uint32_t)bm_json_len(d);
        for (uint32_t i = 0; i < n_extra; i++) {
            memset(&extra[i], 0, sizeof extra[i]);
            if (!read_device(r, bm_json_at(d, i), &extra[i])) return false;
        }
    }
    uint16_t out_left = 0, out_right = 1;
    d = bm_json_get(v, "out");
    if (d) {
        int64_t left, right;
        if (bm_json_len(d) != 2 || !bm_json_int(bm_json_at(d, 0), 0, 0xFFFF, &left) ||
            !bm_json_int(bm_json_at(d, 1), 0, 0xFFFF, &right))
            return damaged(r, "\"out\" is not a pair of channels");
        out_left = (uint16_t)left;
        out_right = (uint16_t)right;
    }
    s->n_devices = 0;
    s->clock_master[0] = '\0';
    if (master.id[0]) {
        s->devices[s->n_devices++] = master;
        bm_strlcpy(s->clock_master, master.id, sizeof s->clock_master);
        r->legacy_master_out = true;
        bm_strlcpy(r->legacy_master_id, master.id, sizeof r->legacy_master_id);
        r->legacy_out_left = out_left;
        r->legacy_out_right = out_right;
    }
    for (uint32_t i = 0; i < n_extra; i++) {
        if (!extra[i].id[0] || has_device_id(s, extra[i].id) || s->n_devices >= BM_MAX_DEVICES)
            continue;
        s->devices[s->n_devices++] = extra[i];
    }
    return true;
}

/*
 * A strip's "inserts".  Malformed is damaged; an effect this BreadMix does
 * not have leaves its slot empty, like a send to a bus that is not there.
 * Missing parameters take their default, extra ones are left out, and
 * values are limited as bm_app limits them (bm_model_insert_clamp).
 */
/*
 * An insert's "sidechain": {"on": bool, "track": id}, both optional (off,
 * none).  Malformed is damaged.  A track that is not in the session is
 * kept (it keys silence, as after the track was removed), and its id is
 * never given to a new strip. For an effect with no side-chain input, it
 * is left out with a warning.
 */
static bool read_sidechain(reader *r, const bm_json *sv, const char *strip, unsigned slot,
                           bm_fx_slot_model *out)
{
    const bm_json *v = bm_json_get(sv, "sidechain");
    if (!v) return true;
    if (!want(r, v, BM_JSON_OBJECT, "\"sidechain\"")) return false;
    bool on = false;
    uint32_t track = 0;
    if (!read_bool(r, v, "on", &on) || !read_uint(r, v, "track", 0, BM_SESSION_MAX_ID, &track))
        return false;
    if (!bm_fx_sidechain(bm_fx_find(out->type))) {
        if (on || track)
            bm_log(BM_LOG_WARN, "%s: insert %u of \"%s\" cannot have a side-chain: left out",
                   r->path, slot + 1, strip);
        return true;
    }
    out->sidechain = on;
    out->key_track = track;
    if (track > r->max_id) r->max_id = track;
    return true;
}

static bool read_inserts(reader *r, const bm_json *obj, const char *strip, bm_strip_kind kind,
                         uint32_t index)
{
    const bm_json *v = bm_json_get(obj, "inserts");
    if (!v) return true;
    if (!want(r, v, BM_JSON_ARRAY, "\"inserts\"")) return false;
    if (bm_json_len(v) > BM_MAX_INSERTS)
        return damaged(r, "\"%s\" has more than %d inserts", strip, BM_MAX_INSERTS);
    for (size_t i = 0; i < bm_json_len(v); i++) {
        const bm_json *sv = bm_json_at(v, i);
        if (bm_json_typeof(sv) == BM_JSON_NULL) continue;
        if (!want(r, sv, BM_JSON_OBJECT, "an insert")) return false;

        const char *type = bm_json_str(bm_json_get(sv, "type"), NULL);
        if (!type) return damaged(r, "insert %u of \"%s\" has no valid \"type\"",
                                  (unsigned)i + 1, strip);
        bool bypass = false;
        if (!read_bool(r, sv, "bypass", &bypass)) return false;
        const bm_json *pv = bm_json_get(sv, "params");
        if (pv) {
            if (!want(r, pv, BM_JSON_ARRAY, "\"params\"")) return false;
            if (bm_json_len(pv) > BM_FX_MAX_PARAMS)
                return damaged(r, "insert %u of \"%s\" has more than %d parameters",
                               (unsigned)i + 1, strip, BM_FX_MAX_PARAMS);
            for (size_t k = 0; k < bm_json_len(pv); k++)
                if (!want(r, bm_json_at(pv, k), BM_JSON_NUMBER, "an insert's parameter"))
                    return false;
        }

        if (!*type) continue;   /* empty, as null */
        const bm_fx_desc *d = bm_fx_find(type);
        bm_fx_slot_model effect = { 0 }, *slot = &effect;
        if (!d || !bm_strlcpy(slot->type, d->type, sizeof slot->type)) {
            bm_log(BM_LOG_WARN, "%s: insert %u of \"%s\" is an effect this BreadMix does not "
                   "have (\"%.64s\"): left out", r->path, (unsigned)i + 1, strip, type);
            continue;
        }
        slot->bypass = bypass;
        const unsigned n = d->n_params < BM_FX_MAX_PARAMS ? d->n_params : BM_FX_MAX_PARAMS;
        for (unsigned k = 0; k < n; k++) {
            const bm_json *x = bm_json_at(pv, k);   /* NULL beyond the end */
            double val = x ? bm_json_num(x, 0.0) : (double)d->params[k].def;
            val = val < -1e30 ? -1e30 : val > 1e30 ? 1e30 : val;
            slot->params[k] = bm_model_insert_clamp(d, k, (float)val);
        }
        if (!read_sidechain(r, sv, strip, (unsigned)i, slot)) return false;
        if (bm_model_insert_store(r->m, kind, index, (uint32_t)i, slot) != BM_OK)
            return damaged(r, "more than %d occupied insert positions beyond slot %d in the session",
                           BM_EXTRA_INSERTS, BM_INLINE_INSERTS);
        if (pv && bm_json_len(pv) > n)
            bm_log(BM_LOG_WARN, "%s: insert %u of \"%s\" (%s) has %u parameters too many: "
                   "left out", r->path, (unsigned)i + 1, strip, d->type,
                   (unsigned)(bm_json_len(pv) - n));
    }
    return true;
}

/* A strip's id: present, and nobody else's. */
static bool read_strip_id(reader *r, const bm_json *v, const char *what, uint32_t *id)
{
    int64_t i;
    if (!bm_json_int(bm_json_get(v, "id"), 1, BM_SESSION_MAX_ID, &i))
        return damaged(r, "a %s has no valid \"id\"", what);
    *id = (uint32_t)i;
    if (bm_model_find_track(r->m, *id) >= 0 || bm_model_find_bus(r->m, *id) >= 0)
        return damaged(r, "two strips have the id %u", (unsigned)*id);
    if (*id > r->max_id) r->max_id = *id;
    return true;
}

/* One output: "left" and "right" ("right" absent: the output after
 * "left"), or "channel" for "left", as it was written before the two
 * could be chosen.  Without a "device": the master. */
static bool read_output(reader *r, const bm_json *ov, bm_output_ref *out)
{
    uint32_t left = 0;
    char device[BM_ID_LEN] = "";
    if (!read_device_id(r, ov, "device", device) ||
        !read_uint(r, ov, "channel", 0, 0xFFFE, &left) ||
        !read_uint(r, ov, "left", 0, 0xFFFE, &left))
        return false;
    uint32_t right = left < 0xFFFE ? left + 1 : left;
    if (!read_uint(r, ov, "right", 0, 0xFFFE, &right)) return false;
    bm_output_ref_set_lr(out, device, (uint16_t)left, (uint16_t)right);
    return true;
}

/* The outputs of a bus or the master. */
static bool read_outputs(reader *r, const bm_json *list, bool master, bm_output_ref *outs,
                         uint8_t *n_outs)
{
    bm_output_ref got[BM_STRIP_OUTPUTS];
    const size_t max = BM_STRIP_OUTPUTS;
    if (!want(r, list, BM_JSON_ARRAY, "\"outputs\"")) return false;
    if (bm_json_len(list) > max) return damaged(r, "more than %u outputs", (unsigned)max);
    for (size_t i = 0; i < bm_json_len(list); i++) {
        const bm_json *ov = bm_json_at(list, i);
        if (!want(r, ov, BM_JSON_OBJECT, "an output") || !read_output(r, ov, &got[i])) return false;
    }
    if (bm_output_list_set(outs, n_outs, got, (uint32_t)bm_json_len(list), master) != BM_OK)
        return damaged(r, master ? "an output of the master has no \"device\""
                                 : "the master is among the outputs of a bus more than once");
    return true;
}

static bool read_buses(reader *r, const bm_json *v)
{
    bm_model *m = r->m;
    if (!want(r, v, BM_JSON_ARRAY, "\"buses\"")) return false;
    if (bm_json_len(v) > BM_MAX_BUSES) return damaged(r, "more than %d buses", BM_MAX_BUSES);
    m->n_buses = 0;
    for (size_t i = 0; i < bm_json_len(v); i++) {
        const bm_json *bv = bm_json_at(v, i);
        uint32_t id;
        if (!want(r, bv, BM_JSON_OBJECT, "a bus") || !read_strip_id(r, bv, "bus", &id)) return false;
        int at = bm_model_add_bus(m, NULL);   /* defaults, slot i */
        if (at < 0) return damaged(r, "bus not added");
        bm_bus_model *b = &m->buses[at];
        b->id = id;
        const bm_json *role = bm_json_get(bv, "role");   /* absent: a bus (format 1 before groups) */
        if (role) {
            bm_bus_role br;
            if (!bm_bus_role_parse(bm_json_str(role, ""), &br))
                return damaged(r, "the \"role\" of bus %u is none of \"return\", \"mix\" and \"group\"",
                               (unsigned)id);
            b->role = (uint8_t)br;
        }
        /* absent: stereo, into the master (format 1 before widths) */
        uint32_t channels = 2;
        if (!read_uint(r, bv, "channels", 1, 2, &channels)) return false;
        b->channels = (uint8_t)channels;
        /* "outputs", or the one "output" of a file from before a bus could
         * have several; neither: the master, as bm_model_add_bus left it */
        const bm_json *ov = bm_json_get(bv, "output"), *list = bm_json_get(bv, "outputs");
        if (list) {
            if (!read_outputs(r, list, false, b->outputs, &b->n_outputs)) return false;
        } else if (ov) {
            if (!want(r, ov, BM_JSON_OBJECT, "\"output\"") || !read_output(r, ov, &b->outputs[0]))
                return false;
            b->n_outputs = 1;
        }
        if (!read_name(r, bv, b->name) || !read_level(r, bv, "gain", BM_PARAM_GAIN, &b->gain_db) ||
            !read_level(r, bv, "pan", BM_PARAM_PAN, &b->pan) ||
            !read_bool(r, bv, "mute", &b->mute) || !read_bool(r, bv, "solo", &b->solo) ||
            !read_inserts(r, bv, b->name, BM_STRIP_BUS, (uint32_t)at))
            return false;
    }
    return true;
}

static bool read_sends(reader *r, const bm_json *v, bm_track_model *t)
{
    if (!v) return true;
    if (!want(r, v, BM_JSON_ARRAY, "\"sends\"")) return false;
    for (size_t i = 0; i < bm_json_len(v); i++) {
        const bm_json *sv = bm_json_at(v, i);
        int64_t bus;
        if (!want(r, sv, BM_JSON_OBJECT, "a send")) return false;
        if (!bm_json_int(bm_json_get(sv, "bus"), 0, UINT32_MAX, &bus))
            return damaged(r, "a send has no valid \"bus\"");
        int b = bm_model_find_bus(r->m, (uint32_t)bus);
        if (b < 0 || bm_bus_takes_outputs(r->m->buses[b].role)) {
            bm_log(BM_LOG_WARN, "%s: \"%s\" sends to bus %u, which is not there: left out",
                   r->path, t->name, (unsigned)bus);
            continue;
        }
        bm_send_model *s = &t->sends[r->m->buses[b].slot];
        if (!read_level(r, sv, "level", BM_PARAM_SEND, &s->level_db) ||
            !read_bool(r, sv, "pre", &s->pre_fader))
            return false;
    }
    return true;
}

static bool read_tracks(reader *r, const bm_json *v)
{
    bm_model *m = r->m;
    if (!v) return true;
    if (!want(r, v, BM_JSON_ARRAY, "\"tracks\"")) return false;
    if (bm_json_len(v) > BM_MAX_TRACKS) return damaged(r, "more than %d tracks", BM_MAX_TRACKS);
    for (size_t i = 0; i < bm_json_len(v); i++) {
        const bm_json *tv = bm_json_at(v, i);
        uint32_t id, channels = 1;
        if (!want(r, tv, BM_JSON_OBJECT, "a track") || !read_strip_id(r, tv, "track", &id) ||
            !read_uint(r, tv, "channels", 1, BM_MAX_TRACK_CHANNELS, &channels))
            return false;
        int at = bm_model_add_track(m, NULL, (uint8_t)channels, NULL);
        if (at < 0) return damaged(r, "track not added");
        bm_track_model *t = &m->tracks[at];
        t->id = id;

        const bm_json *in = bm_json_get(tv, "input");
        if (in) {
            uint32_t ch = 0;
            if (!want(r, in, BM_JSON_OBJECT, "\"input\"") ||
                !read_device_id(r, in, "device", t->input.device) ||
                !read_uint(r, in, "channel", 0, 0xFFFE, &ch))
                return false;
            t->input.channel = (uint16_t)ch;
        }
        const bm_json *src = bm_json_get(tv, "source");
        if (src) {
            const char *s = bm_json_str(src, "");
            if (strcmp(s, "take") == 0) t->source = BM_SOURCE_TAKE;
            else if (strcmp(s, "live") == 0) t->source = BM_SOURCE_LIVE;
            else return damaged(r, "\"source\" is neither \"live\" nor \"take\"");
        }
        if (!read_name(r, tv, t->name) || !read_level(r, tv, "gain", BM_PARAM_GAIN, &t->gain_db) ||
            !read_level(r, tv, "trim", BM_PARAM_TRIM, &t->trim_db) ||
            !read_level(r, tv, "pan", BM_PARAM_PAN, &t->pan) ||
            !read_bool(r, tv, "mute", &t->mute) || !read_bool(r, tv, "solo", &t->solo) ||
            !read_bool(r, tv, "arm", &t->rec_arm) ||
            !read_bool(r, tv, "to_master", &t->to_master) ||
            !read_sends(r, bm_json_get(tv, "sends"), t) ||
            !read_inserts(r, tv, t->name, BM_STRIP_TRACK, (uint32_t)at))
            return false;
        /* Its group (absent or 0: the master).  The buses are read. */
        uint32_t group = 0;
        if (!read_uint(r, tv, "group_id", 0, BM_SESSION_MAX_ID, &group)) return false;
        if (group && bm_model_set_group(m, t->id, group) != BM_OK)
            bm_log(BM_LOG_WARN, "%s: \"%s\" is in group %u, which is not there: to the master",
                   r->path, t->name, (unsigned)group);
    }
    return true;
}

static bool read_mappings(reader *r, const bm_json *v)
{
    bm_model *m = r->m;
    if (!v) return true;
    if (!want(r, v, BM_JSON_ARRAY, "\"mappings\"")) return false;
    if (bm_json_len(v) > BM_MAX_MIDI_MAPPINGS)
        return damaged(r, "more than %d MIDI mappings", BM_MAX_MIDI_MAPPINGS);
    for (size_t i = 0; i < bm_json_len(v); i++) {
        const bm_json *mv = bm_json_at(v, i);
        bm_midi_mapping mp;
        memset(&mp, 0, sizeof mp);
        int64_t channel, cc, id = 0, bus = 0;
        bm_strip_kind kind;
        bm_param param;
        if (!want(r, mv, BM_JSON_OBJECT, "a MIDI mapping") ||
            !read_device_id(r, mv, "port", mp.port))
            return false;
        if (!bm_json_int(bm_json_get(mv, "channel"), 0, 15, &channel) ||
            !bm_json_int(bm_json_get(mv, "cc"), 0, 127, &cc) ||
            !bm_strip_kind_parse(bm_json_str(bm_json_get(mv, "t"), ""), &kind) ||
            !bm_param_parse(bm_json_str(bm_json_get(mv, "p"), ""), &param) ||
            (kind != BM_STRIP_MASTER &&
             !bm_json_int(bm_json_get(mv, "id"), 0, UINT32_MAX, &id)) ||
            (bm_param_is_send(param) &&
             !bm_json_int(bm_json_get(mv, "bus"), 0, UINT32_MAX, &bus)))
            return damaged(r, "MIDI mapping %u is incomplete", (unsigned)i + 1);

        int b = bm_param_is_send(param) ? bm_model_find_bus(m, (uint32_t)bus) : -1;
        if (!bm_param_applies(kind, param) ||
            (bm_param_is_send(param) && (b < 0 || bm_bus_takes_outputs(m->buses[b].role))) ||
            (kind == BM_STRIP_TRACK && bm_model_find_track(m, (uint32_t)id) < 0) ||
            (kind == BM_STRIP_BUS && bm_model_find_bus(m, (uint32_t)id) < 0)) {
            bm_log(BM_LOG_WARN, "%s: MIDI mapping %u points at nothing: left out", r->path,
                   (unsigned)i + 1);
            continue;
        }
        mp.channel = (uint8_t)channel;
        mp.cc = (uint8_t)cc;
        mp.strip_kind = (uint8_t)kind;
        mp.param = (uint8_t)param;
        mp.index = b >= 0 ? (uint8_t)m->buses[b].slot : 0;
        mp.strip_id = (uint32_t)id;
        m->mappings[m->n_mappings++] = mp;
    }
    return true;
}

static bool read_model(reader *r, const bm_json *root)
{
    bm_model *m = r->m;
    int64_t format;
    if (bm_json_typeof(root) != BM_JSON_OBJECT ||
        !bm_json_int(bm_json_get(root, "format"), 1, INT64_MAX, &format))
        return damaged(r, "not a BreadMix session (no \"format\")");
    if (format > BM_SESSION_FORMAT)
        return damaged(r, "written by a newer BreadMix (format %lld, this one reads %d)",
                       (long long)format, BM_SESSION_FORMAT);

    uint32_t next_id = 0;
    if (!read_name(r, root, m->session_name) ||
        !read_uint(r, root, "next_id", 1, BM_SESSION_MAX_ID, &next_id) ||
        !read_settings(r, bm_json_get(root, "settings")))
        return false;

    /* Buses first: tracks and mappings refer to them.  Without the member
     * the default ones stay, but under ids no track has. */
    const bm_json *buses = bm_json_get(root, "buses");
    if (buses) {
        if (!read_buses(r, buses)) return false;
    } else {
        m->n_buses = 0;
    }
    if (!read_tracks(r, bm_json_get(root, "tracks"))) return false;
    if (!buses) {
        m->next_id = r->max_id + 1;
        for (int i = 0; i < BM_DEFAULT_BUSES; i++) bm_model_add_bus(m, NULL);
        r->max_id += BM_DEFAULT_BUSES;
    }
    m->next_id = next_id > r->max_id ? next_id : r->max_id + 1;

    const bm_json *master = bm_json_get(root, "master");
    if (master && (!want(r, master, BM_JSON_OBJECT, "\"master\"") ||
                   !read_level(r, master, "gain", BM_PARAM_GAIN, &m->master.gain_db) ||
                   !read_bool(r, master, "mute", &m->master.mute) ||
                   (bm_json_get(master, "outputs") &&
                    !read_outputs(r, bm_json_get(master, "outputs"), true, m->master.outputs,
                                  &m->master.n_outputs)) ||
                   !read_inserts(r, master, "Master", BM_STRIP_MASTER, 0)))
        return false;
    if (r->legacy_master_out && r->legacy_master_id[0]) {
        bm_output_ref merged[BM_STRIP_OUTPUTS];
        uint32_t nm = 0;
        bm_output_ref_set_lr(&merged[nm++], r->legacy_master_id, r->legacy_out_left,
                             r->legacy_out_right);
        for (uint32_t i = 0; i < m->master.n_outputs && nm < BM_STRIP_OUTPUTS; i++)
            merged[nm++] = m->master.outputs[i];
        bm_output_list_set(m->master.outputs, &m->master.n_outputs, merged, nm, true);
    }
    /* a side-chain's track that is gone keeps its id from new strips */
    if (r->max_id >= m->next_id) m->next_id = r->max_id + 1;
    const bm_json *midi = bm_json_get(root, "midi");
    if (midi && !want(r, midi, BM_JSON_OBJECT, "\"midi\"")) return false;
    return read_mappings(r, bm_json_get(midi, "mappings"));
}

void bm_session_base_name(const char *dir, char out[BM_NAME_LEN])
{
    char tmp[BM_PATH_LEN];
    bm_strlcpy(tmp, dir, sizeof tmp);
    size_t len = strlen(tmp);
    while (len > 1 && tmp[len - 1] == '/') tmp[--len] = '\0';
    const char *slash = strrchr(tmp, '/');
    bm_utf8_copy(out, slash && slash[1] ? slash + 1 : tmp, BM_NAME_LEN);
}

int bm_session_load(const char *session_dir, bm_model *model)
{
    char path[BM_PATH_LEN];
    if (!session_dir || !*session_dir || !model) return BM_ERR_INVALID;
    bm_model_init(model);
    if (!bm_strlcpy(model->session_dir, session_dir, sizeof model->session_dir) ||
        !bm_path_join(path, sizeof path, session_dir, BM_SESSION_FILE))
        return BM_ERR_INVALID;
    size_t len = strlen(model->session_dir);
    while (len > 1 && model->session_dir[len - 1] == '/') model->session_dir[--len] = '\0';
    bm_session_base_name(session_dir, model->session_name);

    char *text = NULL;
    size_t n;
    int rc = bm_fs_read_all(path, &text, &n, BM_SESSION_MAX_BYTES);
    if (rc == BM_ERR_INVALID) {
        bm_log(BM_LOG_ERROR, "%s: too large for a session file", path);
        return BM_ERR_FORMAT;
    }
    if (rc != BM_OK) return rc;

    char err[96];
    reader r = { 0 };
    r.m = model;
    r.path = path;
    bm_json *root = bm_json_parse(text, n, err, sizeof err);
    if (!root) damaged(&r, "%s", err);
    else read_model(&r, root);
    bm_json_free(root);
    free(text);
    if (!r.failed) return BM_OK;
    bm_log(BM_LOG_ERROR, "the session was not opened; the save before the last one is in %s.bak",
           path);
    return BM_ERR_FORMAT;
}
