/*
 * commands.c - client -> server messages (docs/PROTOCOL.md, section 5):
 * check the members, call bm_app, answer.
 */
#include "server_private.h"

#include "../session/model_json.h"
#include "breadmix/bm_export.h"
#include "breadmix/bm_session.h"
#include "breadmix/bm_util.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

/* Returned by a handler for what the protocol calls `bad_request`. */
#define CMD_BAD_REQUEST 1

/* What a command sends to the asking client after the ack. */
enum {
    THEN_STATE = 1u << 0, THEN_TRANSPORT = 1u << 1, THEN_MIDI = 1u << 2, THEN_STATUS = 1u << 3,
    THEN_DEVICES = 1u << 4, THEN_TAKES = 1u << 5, THEN_SESSIONS = 1u << 6, THEN_PONG = 1u << 7,
    THEN_TAKE_MIX = 1u << 8, THEN_DIRS = 1u << 9,
    THEN_STATE_ALL = 1u << 10   /* `state` to every client (bm_server_broadcast_state) */
};

typedef struct cmd {
    bm_server     *s;
    bm_conn       *c;
    const bm_json *msg;
    uint32_t       id;          /* ack: "id" of a new strip; 0 = none */
    unsigned       then;
    char           text[160];   /* for the error message; "" = the usual */
    /* cmd_param, cmd_take_param */
    bool           clamped;
    bool           take;        /* it was the take's ... */
    float          take_value;  /* ... and has this value now */
    bm_strip_kind  kind;
    bm_param       param;
    uint32_t       strip_id, bus_id;
    /* cmd_dir_list */
    bm_dirs        dirs;
} cmd;

static int explain(cmd *k, int rc, const char *fmt, ...) BM_PRINTF(3, 4);

/* Sets the text of the error and returns rc. */
static int explain(cmd *k, int rc, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(k->text, sizeof k->text, fmt, ap);
    va_end(ap);
    return rc;
}

/* ------------------------------------------------------------------------
 * Members
 *
 * A member that is missing or of the wrong type is a bad_request; a value
 * of the right type that makes no sense is `invalid`.
 * --------------------------------------------------------------------- */

/* A whole number in the open object `o`; out of range -> BM_ERR_INVALID. */
static int get_int(cmd *k, const bm_json *o, const char *key, int64_t lo, int64_t hi, int64_t *out)
{
    const bm_json *v = bm_json_get(o, key);
    if (!v) return explain(k, CMD_BAD_REQUEST, "\"%s\" is missing", key);
    double d = bm_json_num(v, (double)NAN);
    if (!(d == floor(d))) return explain(k, CMD_BAD_REQUEST, "\"%s\" must be a whole number", key);
    if (!bm_json_int(v, lo, hi, out))
        return explain(k, BM_ERR_INVALID, "\"%s\" is out of range", key);
    return BM_OK;
}

/* A number that names something: outside 32 bits it names nothing. */
static int get_id(cmd *k, const char *key, uint32_t *out)
{
    int64_t v = 0;
    int rc = get_int(k, k->msg, key, 0, UINT32_MAX, &v);
    if (rc == BM_ERR_INVALID) return explain(k, BM_ERR_NOT_FOUND, "there is no such \"%s\"", key);
    if (rc == BM_OK) *out = (uint32_t)v;
    return rc;
}

static int get_str(cmd *k, const bm_json *o, const char *key, const char **out)
{
    const bm_json *v = bm_json_get(o, key);
    if (!v) return explain(k, CMD_BAD_REQUEST, "\"%s\" is missing", key);
    if (bm_json_typeof(v) != BM_JSON_STRING)
        return explain(k, CMD_BAD_REQUEST, "\"%s\" must be a string", key);
    *out = bm_json_str(v, NULL);
    if (!*out) return explain(k, BM_ERR_INVALID, "\"%s\" contains a zero byte", key);
    return BM_OK;
}

/* "name", cut to what a strip can hold; BM_OK with "" when it is absent. */
static int get_name(cmd *k, char out[BM_NAME_LEN])
{
    const char *s = "";
    out[0] = '\0';
    if (!bm_json_get(k->msg, "name")) return BM_OK;
    int rc = get_str(k, k->msg, "name", &s);
    if (rc == BM_OK) bm_utf8_copy(out, s, BM_NAME_LEN);
    return rc;
}

static int get_device_id(cmd *k, const bm_json *o, char out[BM_ID_LEN])
{
    const char *s;
    int rc = get_str(k, o, "device", &s);
    if (rc == BM_OK && !bm_strlcpy(out, s, BM_ID_LEN))
        rc = explain(k, BM_ERR_INVALID, "the device id is too long");
    return rc;
}

static int get_input(cmd *k, bm_input_ref *out)
{
    const bm_json *in = bm_json_get(k->msg, "input");
    int64_t ch = 0;
    memset(out, 0, sizeof *out);
    if (bm_json_typeof(in) != BM_JSON_OBJECT)
        return explain(k, CMD_BAD_REQUEST, "\"input\" must be an object");
    int rc = get_device_id(k, in, out->device);
    if (rc == BM_OK && (out->device[0] || bm_json_get(in, "channel")))
        rc = get_int(k, in, "channel", 0, BM_NO_INPUT - 1, &ch);
    out->channel = (uint16_t)ch;
    return rc;
}

/* One output of a bus or the master: {"device": ""} or null = the master,
 * else a direct out with "left" and "right" (or "channel": that output and
 * the next, as before the two could be chosen). */
static int get_output_ref(cmd *k, const bm_json *v, bm_output_ref *out)
{
    char device[BM_ID_LEN] = "";
    int64_t l = 0, r = 0;
    memset(out, 0, sizeof *out);
    if (bm_json_typeof(v) == BM_JSON_NULL) return BM_OK;
    if (bm_json_typeof(v) != BM_JSON_OBJECT)
        return explain(k, CMD_BAD_REQUEST, "an output must be an object or null");
    int rc = get_device_id(k, v, device);
    if (rc != BM_OK) return rc;
    if (bm_json_get(v, "left") || bm_json_get(v, "right")) {
        rc = get_int(k, v, "left", 0, BM_NO_INPUT - 1, &l);
        if (rc == BM_OK) rc = get_int(k, v, "right", 0, BM_NO_INPUT - 1, &r);
    } else if (device[0] || bm_json_get(v, "channel")) {
        rc = get_int(k, v, "channel", 0, BM_NO_INPUT - 1, &l);
        r = l < BM_NO_INPUT - 1 ? l + 1 : l;
    }
    if (rc == BM_OK) bm_output_ref_set_lr(out, device, (uint16_t)l, (uint16_t)r);
    return rc;
}

/* "outputs": an array of them, at most `max`; or, as before a strip could
 * have several, "output": the one.  *n: how many; -1 = neither is there. */
static int get_outputs(cmd *k, bm_output_ref outs[BM_STRIP_OUTPUTS], uint32_t max, int *n)
{
    const bm_json *list = bm_json_get(k->msg, "outputs");
    *n = -1;
    if (!list) {
        const bm_json *one = bm_json_get(k->msg, "output");
        if (!one) return BM_OK;
        *n = 1;
        return get_output_ref(k, one, &outs[0]);
    }
    if (bm_json_typeof(list) != BM_JSON_ARRAY)
        return explain(k, CMD_BAD_REQUEST, "\"outputs\" must be an array");
    if (bm_json_len(list) > max)
        return explain(k, BM_ERR_FULL, "no more than %u outputs", (unsigned)max);
    *n = (int)bm_json_len(list);
    for (int i = 0; i < *n; i++) {
        const int rc = get_output_ref(k, bm_json_at(list, (size_t)i), &outs[i]);
        if (rc != BM_OK) return rc;
    }
    return BM_OK;
}

/* What bus.set and group_set change: any of the name, the width, the role
 * and where it plays, at least one of them.  *asked: the message was in
 * order and the result is bm_app's. */
static int bus_configure(cmd *k, uint32_t id, bool *asked)
{
    *asked = false;
    char name[BM_NAME_LEN];
    int64_t channels = 0;
    bm_output_ref outs[BM_STRIP_OUTPUTS];
    int n_outs = -1;
    bm_bus_change c;
    memset(&c, 0, sizeof c);
    c.role = BM_BUS_ROLE_KEEP;
    const bool has_name = bm_json_get(k->msg, "name") != NULL;
    const bool has_channels = bm_json_get(k->msg, "channels") != NULL;
    const bool has_role = bm_json_get(k->msg, "role") != NULL;
    const bool has_output = bm_json_get(k->msg, "output") || bm_json_get(k->msg, "outputs");
    if (!has_name && !has_channels && !has_output && !has_role)
        return explain(k, CMD_BAD_REQUEST, "\"name\" is missing");
    int rc = get_name(k, name);
    if (rc == BM_OK && has_name && !name[0]) rc = explain(k, BM_ERR_INVALID, "a name must not be empty");
    if (rc == BM_OK && has_channels) rc = get_int(k, k->msg, "channels", 1, 2, &channels);
    if (rc == BM_OK && has_role) {
        const char *role;
        rc = get_str(k, k->msg, "role", &role);
        if (rc != BM_OK) { /* said */ }
        else if (!strcmp(role, "return") || !strcmp(role, "send")) c.role = BM_BUS_ROLE_BUS;
        else if (!strcmp(role, "mix")) c.role = BM_BUS_ROLE_MIX;
        else rc = explain(k, BM_ERR_INVALID, "\"role\" is \"return\" (a send bus) or \"mix\"");
    }
    if (rc == BM_OK && has_output) rc = get_outputs(k, outs, BM_STRIP_OUTPUTS, &n_outs);
    if (rc != BM_OK) return rc;
    uint32_t masters = 0;
    for (int i = 0; i < n_outs; i++) masters += outs[i].device[0] == '\0';
    if (masters > 1) return explain(k, BM_ERR_INVALID, "the master is among the outputs more than once");
    *asked = true;
    c.name = name[0] ? name : NULL;
    c.channels = (uint8_t)channels;
    c.set_outputs = n_outs >= 0;
    c.outputs = outs;
    c.n_outputs = n_outs > 0 ? (uint32_t)n_outs : 0;
    rc = bm_app_bus_change(k->s->app, id, &c);
    if (rc == BM_ERR_INVALID && has_role)
        return explain(k, rc, "a group has no role to change");
    return rc;
}

/* master.set: where the master plays (up to BM_STRIP_OUTPUTS direct outs). */
static int cmd_master_set(cmd *k)
{
    bm_output_ref outs[BM_STRIP_OUTPUTS];
    int n = -1;
    int rc = get_outputs(k, outs, BM_STRIP_OUTPUTS, &n);
    if (rc != BM_OK) return rc;
    if (n < 0) return explain(k, CMD_BAD_REQUEST, "\"outputs\" is missing");
    for (int i = 0; i < n; i++)
        if (outs[i].device[0] == '\0')
            return explain(k, BM_ERR_INVALID, "an output of the master needs a \"device\"");
    return bm_app_master_set_outputs(k->s->app, outs, (uint32_t)n);
}

/* t, id, p, bus: which parameter of which strip. */
static int get_target(cmd *k)
{
    const char *t, *p;
    int rc = get_str(k, k->msg, "t", &t);
    if (rc == BM_OK) rc = get_str(k, k->msg, "p", &p);
    if (rc != BM_OK) return rc;
    if (!bm_strip_kind_parse(t, &k->kind))
        return explain(k, BM_ERR_INVALID, "\"t\" is not track, bus or master");
    if (k->kind != BM_STRIP_MASTER && (rc = get_id(k, "id", &k->strip_id)) != BM_OK) return rc;
    if (!bm_param_parse(p, &k->param))
        return explain(k, BM_ERR_INVALID, "there is no such parameter");
    if (bm_param_is_send(k->param) && bm_param_applies(k->kind, k->param))
        rc = get_id(k, "bus", &k->bus_id);
    return rc;
}

/* A few words more than "not found" for calls on a target. */
static int explain_target(cmd *k, int rc)
{
    if (rc == BM_ERR_NOT_FOUND && bm_param_is_send(k->param))
        return explain(k, rc, "no %s with id %u, or no bus with id %u",
                       bm_strip_kind_name((uint8_t)k->kind), (unsigned)k->strip_id,
                       (unsigned)k->bus_id);
    if (rc == BM_ERR_NOT_FOUND)
        return explain(k, rc, "no %s with id %u", bm_strip_kind_name((uint8_t)k->kind),
                       (unsigned)k->strip_id);
    if (rc == BM_ERR_INVALID && k->kind == BM_STRIP_TRACK && k->param == BM_PARAM_SOURCE)
        return explain(k, rc, "the source follows the selected take (take.select)");
    if (rc == BM_ERR_INVALID && bm_param_is_send(k->param) && k->kind == BM_STRIP_TRACK)
        return explain(k, rc, "bus %u is a group: tracks join it with group_assign, they do "
                              "not send to it", (unsigned)k->bus_id);
    if (rc == BM_ERR_INVALID)
        return explain(k, rc, "a %s has no \"%s\"", bm_strip_kind_name((uint8_t)k->kind),
                       bm_param_name((uint8_t)k->param));
    return rc;
}

static int explain_strip(cmd *k, int rc, const char *what, uint32_t id)
{
    if (rc == BM_ERR_NOT_FOUND) return explain(k, rc, "no %s with id %u", what, (unsigned)id);
    if (rc == BM_ERR_STATE) return explain(k, rc, "not while recording");
    if (rc == BM_ERR_FULL)
        return explain(k, rc, "no more %s", strcmp(what, "bus") == 0 ? "buses" : "tracks");
    return rc;
}

static int explain_clone_busy(cmd *k, int rc)
{
    return rc == BM_ERR_BUSY ? explain(k, rc, "wait for the session clone to finish") : rc;
}

/* Why a transport, engine or session command was not allowed. */
static int explain_state(cmd *k, int rc, bool needs_engine, bool needs_session)
{
    if (rc != BM_ERR_STATE) return rc;
    bm_transport_info t;
    bm_app_get_transport(k->s->app, &t);
    if (needs_engine && !bm_app_engine_running(k->s->app))
        return explain(k, rc, "the audio engine is not running");
    if (t.state != BM_TRANSPORT_STOPPED) return explain(k, rc, "stop the transport first");
    bm_app_get_model(k->s->app, k->s->model);
    if (needs_session && k->s->model->session_dir[0] == '\0')
        return explain(k, rc, "no session is open");
    /* Stopped as far as anyone can see, and still refused: a play is
     * fading out, or a take is being closed. */
    return explain(k, rc, "the transport is still stopping; try again in a moment");
}

/* Why the sound cards of the settings could not be opened, in words: the
 * bare code ("busy") is all a page would show otherwise.  Which card and
 * which side of it is in the daemon's log (the backend writes it). */
static int explain_device(cmd *k, int rc)
{
    if (k->text[0]) return rc;
    switch (rc) {
    case BM_ERR_BUSY:
        return explain(k, rc, "another program is using the sound card. If it is the desktop's "
                              "sound server (PipeWire), stop what plays there or set the card's "
                              "profile to Off in its mixer");
    case BM_ERR_ACCESS: {
        const char *native = bm_audio_backend_native_name();
        if (!strcmp(native, "coreaudio"))
            return explain(k, rc, "macOS microphone access is required. Allow BreadMix (or its terminal app) "
                                  "in System Settings > Privacy & Security > Microphone, then retry");
        if (!strcmp(native, "alsa"))
            return explain(k, rc, "no permission to open the sound card (the user has to be in the group "
                                  "audio, or logged in at the machine itself)");
        return explain(k, rc, "no permission to open the sound card");
    }
    case BM_ERR_NOT_FOUND:
        return explain(k, rc, "a sound card of the settings is not there");
    case BM_ERR_UNSUPPORTED:
        return explain(k, rc, "the sound card cannot do this sample rate, block size or number "
                              "of channels");
    default:
        return rc;
    }
}

/* ------------------------------------------------------------------------
 * 5.1 Parameters
 * --------------------------------------------------------------------- */

/* The target and "v", a value for it. */
static int get_target_value(cmd *k, float *value)
{
    int rc = get_target(k);
    if (rc != BM_OK) return rc;
    const bm_json *v = bm_json_get(k->msg, "v");
    double want;
    if (bm_json_typeof(v) == BM_JSON_NUMBER) want = bm_json_num(v, 0.0);
    else if (bm_json_typeof(v) == BM_JSON_BOOL && bm_param_is_switch(k->param))
        want = bm_json_bool(v, false) ? 1.0 : 0.0;
    else return explain(k, CMD_BAD_REQUEST, v ? "\"v\" is of the wrong type" : "\"v\" is missing");

    /* A float cannot hold every double; nothing sensible is that large. */
    *value = (float)(want < -1e6 ? -1e6 : want > 1e6 ? 1e6 : want);
    k->clamped = bm_param_clamp(k->param, *value) != *value;
    return BM_OK;
}

/* Gestures are opaque, exact string tokens for one connection's drag. */
static int get_gesture(cmd *k, const char **out)
{
    const bm_json *v = bm_json_get(k->msg, "gesture");
    *out = NULL;
    if (!v) return BM_OK;
    const char *text = bm_json_str(v, NULL);
    if (!text || !*text || strlen(text) > BM_APP_GESTURE_MAX)
        return explain(k, CMD_BAD_REQUEST, "\"gesture\" must be a nonempty string of at most %u bytes",
                       BM_APP_GESTURE_MAX);
    *out = text;
    return BM_OK;
}

static int cmd_param(cmd *k)
{
    float value;
    int rc = get_target_value(k, &value);
    if (rc != BM_OK) return rc;
    const uint32_t client = k->c->id | (k->clamped ? BM_APP_CLIENT_CLAMPED : 0);
    if (bm_json_typeof(bm_json_get(k->msg, "gesture")) == BM_JSON_NUMBER) {
        int64_t old_gesture;
        rc = get_int(k, k->msg, "gesture", 1, UINT32_MAX, &old_gesture);
        if (rc != BM_OK) return rc;
        rc = bm_app_set_param_gesture(k->s->app, k->kind, k->strip_id, k->param, k->bus_id, value,
                                      BM_ORIGIN_UI, client, (uint32_t)old_gesture);
    } else {
        const char *gesture;
        rc = get_gesture(k, &gesture);
        if (rc != BM_OK) return rc;
        rc = bm_app_set_param_edit(k->s->app, k->kind, k->strip_id, k->param, k->bus_id, value,
                                   BM_ORIGIN_UI, client, gesture);
    }
    return explain_target(k, rc);
}

/*
 * After a clamped value: the sender hears the real one.  Normally the event
 * does that (it carries BM_APP_CLIENT_CLAMPED).  If the parameter already had
 * the clamped value there was no change and no event; then tell it here.
 */
static void after_clamped_param(cmd *k)
{
    bm_server *s = k->s;
    s->clamp_seen = false;
    bm_server_pump(s);
    if (s->clamp_seen) return;
    if (k->take) {
        const bm_take_value tv = { (uint8_t)k->kind, (uint8_t)k->param, BM_TAKE_EDITED,
                                   k->strip_id, k->bus_id, k->take_value };
        bm_msg_take_param(s, &tv);
        bm_conn_send_json(s, k->c, (bm_topic){ BM_TOPIC_TAKE_PARAM, tv.strip_kind, tv.param,
                                               tv.strip_id, tv.bus_id });
        return;
    }

    bm_app_get_model(s->app, s->model);
    const bm_model *m = s->model;
    int i = k->kind == BM_STRIP_TRACK ? bm_model_find_track(m, k->strip_id)
          : k->kind == BM_STRIP_BUS   ? bm_model_find_bus(m, k->strip_id) : 0;
    int b = bm_param_is_send(k->param) ? bm_model_find_bus(m, k->bus_id) : 0;
    float now;
    if (i < 0 || b < 0 ||
        bm_model_get_param(m, k->kind, (uint32_t)i, k->param,
                           bm_param_is_send(k->param) ? m->buses[b].slot : 0, &now) != BM_OK)
        return;
    bm_topic topic = { BM_TOPIC_PARAM, (uint8_t)k->kind, (uint8_t)k->param, k->strip_id, k->bus_id };
    bm_msg_param(s, (uint8_t)k->kind, k->strip_id, (uint8_t)k->param, k->bus_id, now, BM_ORIGIN_UI);
    bm_conn_send_json(s, k->c, topic);
}

/* ------------------------------------------------------------------------
 * 5.2 Strips
 * --------------------------------------------------------------------- */

static int cmd_track_add(cmd *k)
{
    char name[BM_NAME_LEN];
    int64_t channels = 1;
    bm_input_ref in;
    const bool has_input = bm_json_get(k->msg, "input") != NULL;
    int rc = get_name(k, name);
    if (rc == BM_OK && bm_json_get(k->msg, "channels"))
        rc = get_int(k, k->msg, "channels", 1, BM_MAX_TRACK_CHANNELS, &channels);
    if (rc == BM_OK && has_input) rc = get_input(k, &in);
    if (rc != BM_OK) return rc;
    rc = bm_app_track_add(k->s->app, name, (uint8_t)channels, has_input ? &in : NULL, &k->id);
    return explain_strip(k, rc, "track", 0);
}

static int cmd_track_remove(cmd *k)
{
    uint32_t id;
    int rc = get_id(k, "id", &id);
    return rc != BM_OK ? rc : explain_strip(k, bm_app_track_remove(k->s->app, id), "track", id);
}

static int cmd_track_set(cmd *k)
{
    uint32_t id;
    char name[BM_NAME_LEN];
    int64_t channels = 0;
    bm_input_ref in;
    const bool has_input = bm_json_get(k->msg, "input") != NULL;
    int rc = get_id(k, "id", &id);
    if (rc == BM_OK) rc = get_name(k, name);
    if (rc == BM_OK && !name[0] && bm_json_get(k->msg, "name"))
        rc = explain(k, BM_ERR_INVALID, "a name must not be empty");
    if (rc == BM_OK && bm_json_get(k->msg, "channels"))
        rc = get_int(k, k->msg, "channels", 1, BM_MAX_TRACK_CHANNELS, &channels);
    if (rc == BM_OK && has_input) rc = get_input(k, &in);
    if (rc != BM_OK) return rc;
    rc = bm_app_track_configure(k->s->app, id, name[0] ? name : NULL, (uint8_t)channels,
                                has_input ? &in : NULL);
    return explain_strip(k, rc, "track", id);
}

static int cmd_track_move(cmd *k)
{
    uint32_t id;
    int64_t index;
    int rc = get_id(k, "id", &id);
    if (rc == BM_OK) rc = get_int(k, k->msg, "index", 0, UINT32_MAX, &index);
    if (rc != BM_OK) return rc;
    return explain_strip(k, bm_app_track_move(k->s->app, id, (uint32_t)index), "track", id);
}

static int cmd_bus_add(cmd *k)
{
    char name[BM_NAME_LEN];
    int rc = get_name(k, name);
    return rc != BM_OK ? rc : explain_strip(k, bm_app_bus_add(k->s->app, name, &k->id), "bus", 0);
}

static int cmd_bus_remove(cmd *k)
{
    uint32_t id;
    int rc = get_id(k, "id", &id);
    return rc != BM_OK ? rc : explain_strip(k, bm_app_bus_remove(k->s->app, id), "bus", id);
}

static int cmd_bus_set(cmd *k)
{
    uint32_t id;
    bool asked;
    int rc = get_id(k, "id", &id);
    if (rc != BM_OK) return rc;
    rc = bus_configure(k, id, &asked);
    return asked ? explain_strip(k, rc, "bus", id) : rc;
}

/* ------------------------------------------------------------------------
 * 5.2.1 Groups
 * --------------------------------------------------------------------- */

/* "tracks": an array of track ids, up to BM_MAX_TRACKS of them (it may
 * repeat one).  Absent: none, when `optional`. */
static int get_track_list(cmd *k, bool optional, uint32_t ids[BM_MAX_TRACKS], uint32_t *n)
{
    const bm_json *list = bm_json_get(k->msg, "tracks");
    *n = 0;
    if (!list) return optional ? BM_OK : explain(k, CMD_BAD_REQUEST, "\"tracks\" is missing");
    if (bm_json_typeof(list) != BM_JSON_ARRAY)
        return explain(k, CMD_BAD_REQUEST, "\"tracks\" must be an array of track ids");
    if (bm_json_len(list) > BM_MAX_TRACKS)
        return explain(k, BM_ERR_INVALID, "\"tracks\" names more than %u tracks", BM_MAX_TRACKS);
    for (size_t i = 0; i < bm_json_len(list); i++) {
        const bm_json *v = bm_json_at(list, i);
        const double d = bm_json_num(v, (double)NAN);
        int64_t id;
        if (bm_json_typeof(v) != BM_JSON_NUMBER || !(d == floor(d)))
            return explain(k, CMD_BAD_REQUEST, "\"tracks\" must be an array of track ids");
        if (!bm_json_int(v, 1, UINT32_MAX, &id))
            return explain(k, BM_ERR_NOT_FOUND, "there is no such track");
        ids[(*n)++] = (uint32_t)id;
    }
    return BM_OK;
}

static int explain_group(cmd *k, int rc, uint32_t id)
{
    if (rc == BM_ERR_NOT_FOUND && id)
        return explain(k, rc, "no group with id %u, or one of the tracks is not there", (unsigned)id);
    if (rc == BM_ERR_NOT_FOUND) return explain(k, rc, "one of the tracks is not there");
    if (rc == BM_ERR_INVALID && id && !k->text[0])
        return explain(k, rc, "bus %u is not a group", (unsigned)id);
    if (rc == BM_ERR_FULL) return explain(k, rc, "no more groups or buses (%u in all)", BM_MAX_BUSES);
    return explain_strip(k, rc, "group", id);
}

static int cmd_group_create(cmd *k)
{
    char name[BM_NAME_LEN];
    uint32_t ids[BM_MAX_TRACKS], n;
    int rc = get_name(k, name);
    if (rc == BM_OK) rc = get_track_list(k, true, ids, &n);
    if (rc != BM_OK) return rc;
    return explain_group(k, bm_app_group_create(k->s->app, name, ids, n, &k->id), 0);
}

static int cmd_group_assign(cmd *k)
{
    uint32_t group = 0, ids[BM_MAX_TRACKS], n;
    const bm_json *g = bm_json_get(k->msg, "group_id");
    int rc = g && bm_json_typeof(g) == BM_JSON_NULL ? BM_OK      /* null, as 0: the master */
                                                     : get_id(k, "group_id", &group);
    if (rc == BM_OK) rc = get_track_list(k, false, ids, &n);
    if (rc != BM_OK) return rc;
    return explain_group(k, bm_app_group_assign(k->s->app, group, ids, n), group);
}

static int cmd_group_remove(cmd *k)
{
    uint32_t id;
    int rc = get_id(k, "id", &id);
    if (rc != BM_OK) return rc;
    rc = bm_app_group_remove(k->s->app, id);
    if (rc == BM_ERR_NOT_FOUND) return explain(k, rc, "no group with id %u", (unsigned)id);
    return explain_group(k, rc, id);
}

/* A group's name, width and output; bus.set does the same. */
static int cmd_group_set(cmd *k)
{
    uint32_t id;
    int rc = get_id(k, "id", &id);
    if (rc != BM_OK) return rc;
    if (!bm_json_get(k->msg, "name") && !bm_json_get(k->msg, "channels") &&
        !bm_json_get(k->msg, "output") && !bm_json_get(k->msg, "outputs") &&
        !bm_json_get(k->msg, "role"))
        return explain(k, CMD_BAD_REQUEST, "\"name\" is missing");
    bm_app_get_model(k->s->app, k->s->model);
    const int b = bm_model_find_bus(k->s->model, id);
    if (b < 0) return explain(k, BM_ERR_NOT_FOUND, "no group with id %u", (unsigned)id);
    if (k->s->model->buses[b].role != BM_BUS_ROLE_GROUP) return explain_group(k, BM_ERR_INVALID, id);
    bool asked;
    rc = bus_configure(k, id, &asked);
    if (!asked) return rc;
    if (rc == BM_ERR_NOT_FOUND) return explain(k, rc, "no group with id %u", (unsigned)id);
    return explain_group(k, rc, id);
}

/* ------------------------------------------------------------------------
 * 5.3 Engine and devices
 * --------------------------------------------------------------------- */

static int cmd_devices_get(cmd *k)
{
    k->then = THEN_DEVICES;
    return BM_OK;
}

static int get_device(cmd *k, const bm_json *v, bm_device_model *d)
{
    int64_t nin = 0, nout = 0;
    const char *name = NULL;
    memset(d, 0, sizeof *d);
    if (bm_json_typeof(v) != BM_JSON_OBJECT)
        return explain(k, CMD_BAD_REQUEST, "a device must be an object");
    int rc = get_device_id(k, v, d->id);
    if (rc == BM_OK && bm_json_get(v, "name")) {
        rc = get_str(k, v, "name", &name);
        if (rc == BM_OK && name) bm_utf8_copy(d->name, name, sizeof d->name);
    }
    if (rc == BM_OK && bm_json_get(v, "in_channels"))
        rc = get_int(k, v, "in_channels", 0, BM_MAX_INPUTS, &nin);
    if (rc == BM_OK && bm_json_get(v, "out_channels"))
        rc = get_int(k, v, "out_channels", 0, BM_MAX_OUTPUTS, &nout);
    d->in_channels = (uint16_t)nin;
    d->out_channels = (uint16_t)nout;
    return rc;
}

static bool settings_has_device(const bm_settings *set, const char *id)
{
    for (uint32_t i = 0; i < set->n_devices; i++)
        if (strcmp(set->devices[i].id, id) == 0) return true;
    return false;
}

static int cmd_engine_set(cmd *k)
{
    const bm_json *msg = k->msg, *v;
    bm_app_get_model(k->s->app, k->s->model);
    bm_settings set = k->s->model->settings;   /* members not given stay */
    int64_t n;
    int rc = BM_OK;

    if (bm_json_get(msg, "sample_rate") &&
        (rc = get_int(k, msg, "sample_rate", 1, 768000, &n)) == BM_OK)
        set.sample_rate = (uint32_t)n;
    if (rc == BM_OK && bm_json_get(msg, "bit_depth") &&
        (rc = get_int(k, msg, "bit_depth", 16, 24, &n)) == BM_OK)
        set.bit_depth = (uint8_t)n;            /* bm_app refuses 17..23 */
    if (rc == BM_OK && bm_json_get(msg, "block_frames") &&
        (rc = get_int(k, msg, "block_frames", 1, BM_MAX_BLOCK, &n)) == BM_OK)
        set.block_frames = (uint32_t)n;

    const bool has_devices = bm_json_get(msg, "devices") != NULL;
    const bool has_cm = bm_json_get(msg, "clock_master") != NULL;
    if (rc == BM_OK && has_devices) {
        v = bm_json_get(msg, "devices");
        if (bm_json_typeof(v) != BM_JSON_ARRAY)
            return explain(k, CMD_BAD_REQUEST, "\"devices\" must be an array");
        if (bm_json_len(v) > BM_ARRAY_LEN(set.devices))
            return explain(k, BM_ERR_INVALID, "at most %d audio devices", BM_MAX_DEVICES);
        memset(set.devices, 0, sizeof set.devices);
        set.n_devices = 0;
        for (size_t i = 0; rc == BM_OK && i < bm_json_len(v); i++) {
            bm_device_model d;
            rc = get_device(k, bm_json_at(v, i), &d);
            if (rc != BM_OK) break;
            if (!d.id[0]) { rc = explain(k, BM_ERR_INVALID, "an audio device needs an id"); break; }
            if (settings_has_device(&set, d.id)) {
                rc = explain(k, BM_ERR_INVALID, "duplicate audio device \"%s\"", d.id);
                break;
            }
            /* Preserve cached display name if client omitted it. */
            if (!d.name[0]) {
                for (uint32_t old = 0; old < k->s->model->settings.n_devices; old++)
                    if (strcmp(k->s->model->settings.devices[old].id, d.id) == 0)
                        bm_strlcpy(d.name, k->s->model->settings.devices[old].name, sizeof d.name);
            }
            set.devices[set.n_devices++] = d;
        }
        if (rc == BM_OK && !has_cm) {
            if (set.n_devices == 0) set.clock_master[0] = '\0';
            else if (!set.clock_master[0] || !settings_has_device(&set, set.clock_master))
                bm_strlcpy(set.clock_master, set.devices[0].id, sizeof set.clock_master);
        }
    } else if (rc == BM_OK && (bm_json_get(msg, "master") || bm_json_get(msg, "extra"))) {
        /* Legacy payload compatibility: { master, extra } -> devices[] + clock_master. */
        bm_device_model master;
        memset(&master, 0, sizeof master);
        if (set.n_devices > 0) master = set.devices[0];
        if ((v = bm_json_get(msg, "master")) != NULL) rc = get_device(k, v, &master);
        bm_device_model extra[BM_MAX_DEVICES - 1];
        memset(extra, 0, sizeof extra);
        uint32_t n_extra = 0;
        if (rc == BM_OK) {
            if ((v = bm_json_get(msg, "extra")) != NULL) {
                if (bm_json_typeof(v) != BM_JSON_ARRAY)
                    return explain(k, CMD_BAD_REQUEST, "\"extra\" must be an array");
                if (bm_json_len(v) > BM_ARRAY_LEN(extra))
                    return explain(k, BM_ERR_INVALID, "at most %d extra devices", BM_MAX_DEVICES - 1);
                n_extra = (uint32_t)bm_json_len(v);
                for (uint32_t i = 0; rc == BM_OK && i < n_extra; i++)
                    rc = get_device(k, bm_json_at(v, i), &extra[i]);
            } else if (set.n_devices > 1) {
                n_extra = set.n_devices - 1;
                for (uint32_t i = 0; i < n_extra; i++) extra[i] = set.devices[i + 1];
            }
        }
        if (rc == BM_OK && master.id[0] == '\0' && n_extra > 0)
            return explain(k, BM_ERR_INVALID, "choose a clock master before adding extra devices");
        if (rc == BM_OK) {
            memset(set.devices, 0, sizeof set.devices);
            set.n_devices = 0;
            set.clock_master[0] = '\0';
            if (master.id[0]) {
                set.devices[set.n_devices++] = master;
                bm_strlcpy(set.clock_master, master.id, sizeof set.clock_master);
            }
            for (uint32_t i = 0; i < n_extra; i++) {
                if (!extra[i].id[0]) return explain(k, BM_ERR_INVALID, "an audio device needs an id");
                if (settings_has_device(&set, extra[i].id))
                    return explain(k, BM_ERR_INVALID, "duplicate audio device \"%s\"", extra[i].id);
                set.devices[set.n_devices++] = extra[i];
            }
        }
    }

    if (rc == BM_OK && has_cm) {
        const char *cm = NULL;
        rc = get_str(k, msg, "clock_master", &cm);
        if (rc == BM_OK) {
            if (!bm_strlcpy(set.clock_master, cm, sizeof set.clock_master))
                rc = explain(k, BM_ERR_INVALID, "the device id is too long");
            else if (set.clock_master[0] && !settings_has_device(&set, set.clock_master))
                rc = explain(k, BM_ERR_INVALID, "\"clock_master\" must be one of the added devices");
        }
    }
    if (rc != BM_OK) return rc;
    return explain_device(k, explain_state(k, bm_app_set_settings(k->s->app, &set), false, false));
}

static int cmd_engine_start(cmd *k)
{
    int rc = bm_app_engine_start(k->s->app);
    if (rc == BM_ERR_STATE) return explain(k, rc, "the audio engine is running already");
    return explain_device(k, rc);
}

static int cmd_engine_stop(cmd *k)
{
    return bm_app_engine_stop(k->s->app);
}

/* ------------------------------------------------------------------------
 * 5.4 Transport
 * --------------------------------------------------------------------- */

/* A frame number.  2^53 is where JavaScript stops counting exactly. */
static int get_frame(cmd *k, const char *key, bm_frames_t *out)
{
    int64_t v;
    int rc = get_int(k, k->msg, key, 0, (int64_t)1 << 53, &v);
    if (rc == BM_OK) *out = (bm_frames_t)v;
    return rc;
}

static int cmd_transport_record(cmd *k)
{
    int rc = bm_app_record(k->s->app);
    if (rc == BM_ERR_BUSY) return explain_clone_busy(k, rc);
    if (rc == BM_ERR_INVALID) return explain(k, rc, "no track is armed");
    return explain_state(k, rc, true, true);
}

static int cmd_transport_play(cmd *k)
{
    bm_frames_t from = BM_FRAME_NOW;
    if (bm_json_get(k->msg, "from")) {
        int rc = get_frame(k, "from", &from);
        if (rc != BM_OK) return rc;
    }
    int rc = bm_app_play(k->s->app, from);
    if (rc == BM_ERR_NOT_FOUND) return explain(k, rc, "no take is selected");
    if (rc == BM_ERR_UNSUPPORTED)
        return explain(k, rc, "the take was recorded at another sample rate");
    return explain_state(k, rc, true, false);
}

static int cmd_transport_stop(cmd *k)
{
    return bm_app_stop(k->s->app);
}

static int cmd_transport_seek(cmd *k)
{
    /* Either a frame of the selected take, or a frame of the session
     * timeline (which chooses the take as well). */
    const bool by_take = bm_json_get(k->msg, "frame") != NULL;
    const bool by_timeline = bm_json_get(k->msg, "timeline") != NULL;
    if (by_take == by_timeline)
        return explain(k, CMD_BAD_REQUEST, "give either \"frame\" or \"timeline\"");
    bm_frames_t frame;
    int rc = get_frame(k, by_take ? "frame" : "timeline", &frame);
    if (rc != BM_OK) return rc;
    rc = by_take ? bm_app_seek(k->s->app, frame) : bm_app_seek_timeline(k->s->app, frame);
    if (rc == BM_ERR_NOT_FOUND)
        return explain(k, rc, by_take ? "no take is selected" : "the session has no take");
    if (rc == BM_ERR_UNSUPPORTED)
        return explain(k, rc, "that take was recorded at another sample rate");
    return explain_state(k, rc, true, false);
}

/* `automation`, and the loop: `loop`, `loop_start`, `loop_end`; any of them. */
static int cmd_transport_set(cmd *k)
{
    const bm_json *v = bm_json_get(k->msg, "automation"), *l = bm_json_get(k->msg, "loop");
    const bool has_start = bm_json_get(k->msg, "loop_start") != NULL;
    const bool has_end = bm_json_get(k->msg, "loop_end") != NULL;
    if (!v && !l && !has_start && !has_end)
        return explain(k, CMD_BAD_REQUEST, "give \"automation\" or the loop");
    if (v && bm_json_typeof(v) != BM_JSON_BOOL)
        return explain(k, CMD_BAD_REQUEST, "\"automation\" must be true or false");
    if (l && bm_json_typeof(l) != BM_JSON_BOOL)
        return explain(k, CMD_BAD_REQUEST, "\"loop\" must be true or false");
    bm_frames_t start = BM_FRAME_NOW, end = BM_FRAME_NOW;
    int rc = has_start ? get_frame(k, "loop_start", &start) : BM_OK;
    if (rc == BM_OK && has_end) rc = get_frame(k, "loop_end", &end);
    if (rc != BM_OK) return rc;
    if (l || has_start || has_end) {
        bm_transport_info t;
        bm_app_get_transport(k->s->app, &t);
        rc = bm_app_set_loop(k->s->app, l ? bm_json_bool(l, false) : t.loop, start, end);
        if (rc == BM_ERR_INVALID)
            return explain(k, rc, "a loop ends after it starts and lasts at least %u ms",
                           (unsigned)BM_LOOP_MIN_MS);
        if (rc != BM_OK) return rc;
    }
    return v ? bm_app_set_automation_replay(k->s->app, bm_json_bool(v, true)) : BM_OK;
}

/* One automation lane ("t", "id", "p", "bus"), muted or heard ("v"). */
static int cmd_lane_mute(cmd *k)
{
    int rc = get_target(k);
    if (rc != BM_OK) return rc;
    const bm_json *v = bm_json_get(k->msg, "v");
    bool muted;
    if (bm_json_typeof(v) == BM_JSON_BOOL) muted = bm_json_bool(v, false);
    else if (bm_json_typeof(v) == BM_JSON_NUMBER) muted = bm_json_num(v, 0.0) >= 0.5;
    else return explain(k, CMD_BAD_REQUEST, v ? "\"v\" is of the wrong type" : "\"v\" is missing");
    rc = bm_app_lane_mute(k->s->app, k->kind, k->strip_id, k->param, k->bus_id, muted);
    if (rc == BM_ERR_INVALID && bm_param_applies(k->kind, k->param))
        return explain(k, rc, "\"%s\" has no automation lane", bm_param_name((uint8_t)k->param));
    return explain_target(k, rc);
}

static int cmd_lanes_unmute(cmd *k)
{
    return bm_app_lanes_unmute(k->s->app);
}

static int cmd_take_select(cmd *k)
{
    uint32_t take;
    int rc = get_id(k, "take", &take);
    if (rc != BM_OK) return rc;
    rc = bm_app_take_select(k->s->app, take);
    if (rc == BM_ERR_NOT_FOUND) return explain(k, rc, "there is no take %u", (unsigned)take);
    return explain_state(k, rc, false, false);
}

/* Why the take's mix cannot be changed. */
static int explain_take_edit(cmd *k, int rc)
{
    if (rc == BM_ERR_BUSY) return explain_clone_busy(k, rc);
    if (rc == BM_ERR_STATE) return explain(k, rc, "not while recording");
    if (rc == BM_ERR_NOT_FOUND) {
        bm_app_get_take_mix(k->s->app, k->s->take);
        if (k->s->take->take == 0) return explain(k, rc, "no take is selected");
    }
    if (rc == BM_ERR_INVALID && bm_param_applies(k->kind, k->param))
        return explain(k, rc, "a take has no \"%s\"", bm_param_name((uint8_t)k->param));
    return explain_target(k, rc);
}

static int cmd_take_param(cmd *k)
{
    float value;
    int rc = get_target_value(k, &value);
    if (rc != BM_OK) return rc;
    const char *gesture;
    rc = get_gesture(k, &gesture);
    if (rc != BM_OK) return rc;
    uint32_t instance = 0;
    if (bm_json_get(k->msg, "take_instance")) {
        int64_t n;
        rc = get_int(k, k->msg, "take_instance", 1, UINT32_MAX, &n);
        if (rc != BM_OK) return rc;
        instance = (uint32_t)n;
    }
    rc = bm_app_take_set_param_bound(k->s->app, k->kind, k->strip_id, k->param, k->bus_id, value,
                                     k->c->id | (k->clamped ? BM_APP_CLIENT_CLAMPED : 0), gesture, instance);
    if (rc == BM_ERR_STALE_TARGET) return explain(k, rc, "the selected take changed");
    k->take_value = bm_param_clamp(k->param, value);
    k->take = true;
    return explain_take_edit(k, rc);
}

/* One edit ("t", "id", "p", "bus"), or without a target all of them. */
static int cmd_take_reset(cmd *k)
{
    if (!bm_json_get(k->msg, "t")) {
        const int all = bm_app_take_reset(k->s->app);
        if (all == BM_ERR_NOT_FOUND) return explain(k, all, "no take is selected");
        return all == BM_ERR_STATE ? explain(k, all, "not while recording") : all;
    }
    int rc = get_target(k);
    if (rc != BM_OK) return rc;
    rc = bm_app_take_reset_param(k->s->app, k->kind, k->strip_id, k->param, k->bus_id);
    return explain_take_edit(k, rc);
}

static int cmd_take_export_midi(cmd *k)
{
    uint32_t take;
    int rc = get_id(k, "take", &take);
    if (rc != BM_OK) return rc;
    rc = bm_app_take_export_mid(k->s->app, take);
    if (rc == BM_ERR_BUSY) return explain_clone_busy(k, rc);
    if (rc == BM_ERR_NOT_FOUND)
        return explain(k, rc, "take %u does not exist or has no automation", (unsigned)take);
    if (rc == BM_ERR_STATE)
        return explain(k, rc, "take %u is not finished, or no session is open", (unsigned)take);
    return rc;
}

static int cmd_take_rename(cmd *k)
{
    uint32_t take;
    const char *name;
    int rc = get_id(k, "take", &take);
    if (rc == BM_OK) rc = get_str(k, k->msg, "name", &name);
    if (rc != BM_OK) return rc;
    rc = bm_app_take_rename(k->s->app, take, name);
    if (rc == BM_ERR_BUSY) return explain_clone_busy(k, rc);
    if (rc == BM_ERR_NOT_FOUND) return explain(k, rc, "there is no take %u", (unsigned)take);
    if (rc == BM_ERR_STATE) return explain(k, rc, "open a session and stop the transport before renaming a finished take");
    if (rc == BM_ERR_INVALID) return explain(k, rc, "give a nonblank, single-line name of at most %u bytes", BM_NAME_LEN - 1u);
    return rc;
}

static int cmd_take_delete(cmd *k)
{
    uint32_t take;
    int rc = get_id(k, "take", &take);
    if (rc != BM_OK) return rc;
    rc = bm_app_take_delete(k->s->app, take);
    if (rc == BM_ERR_BUSY) return explain_clone_busy(k, rc);
    if (rc == BM_ERR_NOT_FOUND) return explain(k, rc, "there is no take %u", (unsigned)take);
    if (rc == BM_ERR_STATE) {
        bm_transport_info t;
        bm_app_get_transport(k->s->app, &t);
        return t.state != BM_TRANSPORT_STOPPED ? explain(k, rc, "stop the transport first")
                                               : explain(k, rc, "take %u is not finished", (unsigned)take);
    }
    return rc;
}

/* What the three edits have in common when they fail. */
static int explain_edit(cmd *k, int rc, uint32_t take)
{
    if (rc == BM_ERR_BUSY) return explain_clone_busy(k, rc);
    if (rc == BM_ERR_FORMAT)
        return explain(k, rc, "take.json or edits.json of take %u is damaged or of a newer version",
                       (unsigned)take);
    if (rc == BM_ERR_STATE)
        return explain(k, rc, "not while recording, and not in a take that is not finished");
    return rc;
}

static int cmd_take_cut(cmd *k)
{
    uint32_t take, ids[BM_MAX_TRACKS];
    int64_t from = 0, to = 0, id = 0;
    int rc = get_id(k, "take", &take);
    if (rc == BM_OK) rc = get_int(k, k->msg, "from", 0, INT64_MAX, &from);
    if (rc == BM_OK) rc = get_int(k, k->msg, "to", 0, INT64_MAX, &to);
    if (rc != BM_OK) return rc;

    const bm_json *list = bm_json_get(k->msg, "tracks");
    const size_t n = bm_json_len(list);
    if (list && bm_json_typeof(list) != BM_JSON_ARRAY)
        return explain(k, CMD_BAD_REQUEST, "\"tracks\" must be an array of track ids");
    if (list && (n == 0 || n > BM_MAX_TRACKS))
        return explain(k, BM_ERR_INVALID, "\"tracks\" must name 1 to %u tracks", BM_MAX_TRACKS);
    for (size_t i = 0; i < n; i++) {
        if (bm_json_typeof(bm_json_at(list, i)) != BM_JSON_NUMBER)
            return explain(k, CMD_BAD_REQUEST, "\"tracks\" must be an array of track ids");
        if (!bm_json_int(bm_json_at(list, i), 1, UINT32_MAX, &id))
            return explain(k, BM_ERR_NOT_FOUND, "there is no such track");
        ids[i] = (uint32_t)id;
    }
    rc = bm_app_take_cut(k->s->app, take, (bm_frames_t)from, (bm_frames_t)to, ids, (uint32_t)n);
    if (rc == BM_ERR_NOT_FOUND)
        return explain(k, rc, "there is no take %u, or it has no such track", (unsigned)take);
    if (rc == BM_ERR_INVALID) return explain(k, rc, "there is nothing between \"from\" and \"to\"");
    if (rc == BM_ERR_FULL) return explain(k, rc, "too many deletions in take %u", (unsigned)take);
    return explain_edit(k, rc, take);
}

static int cmd_take_undo(cmd *k)
{
    uint32_t take;
    int rc = get_id(k, "take", &take);
    if (rc != BM_OK) return rc;
    rc = bm_app_take_undo(k->s->app, take);
    if (rc == BM_ERR_NOT_FOUND) return explain(k, rc, "nothing to undo in take %u", (unsigned)take);
    return explain_edit(k, rc, take);
}

static int cmd_take_redo(cmd *k)
{
    uint32_t take;
    int rc = get_id(k, "take", &take);
    if (rc != BM_OK) return rc;
    rc = bm_app_take_redo(k->s->app, take);
    if (rc == BM_ERR_NOT_FOUND) return explain(k, rc, "nothing to redo in take %u", (unsigned)take);
    return explain_edit(k, rc, take);
}

/* ------------------------------------------------------------------------
 * 10. Exports
 * --------------------------------------------------------------------- */

/* An optional string member; `*out` keeps its default when it is absent. */
static int get_opt_str(cmd *k, const char *key, const char **out)
{
    return bm_json_get(k->msg, key) ? get_str(k, k->msg, key, out) : BM_OK;
}

static int cmd_export_start(cmd *k)
{
    bm_export_start in;
    memset(&in, 0, sizeof in);
    const char *what = NULL, *format = "wav";
    int64_t v = 0;
    int rc = get_id(k, "take", &in.take);
    if (rc == BM_OK) rc = get_str(k, k->msg, "what", &what);
    if (rc == BM_OK) rc = get_opt_str(k, "format", &format);
    if (rc != BM_OK) return rc;
    if (strcmp(what, "master") == 0) in.what = BM_EXPORT_MASTER;
    else if (strcmp(what, "stems") == 0) in.what = BM_EXPORT_STEMS;
    else if (strcmp(what, "track") == 0) in.what = BM_EXPORT_TRACK;
    else return explain(k, BM_ERR_INVALID, "\"what\" must be \"master\", \"stems\" or \"track\"");
    if (strcmp(format, "wav") == 0) in.format = BM_EXPORT_WAV;
    else if (strcmp(format, "mp3") == 0) in.format = BM_EXPORT_MP3;
    else return explain(k, BM_ERR_INVALID, "\"format\" must be \"wav\" or \"mp3\"");

    if (in.what == BM_EXPORT_TRACK && (rc = get_id(k, "track", &in.track_id)) != BM_OK) return rc;
    const bm_json *m = bm_json_get(k->msg, "master");
    if (m && bm_json_typeof(m) != BM_JSON_BOOL)
        return explain(k, CMD_BAD_REQUEST, "\"master\" must be true or false");
    in.with_master = bm_json_bool(m, false);
    if (bm_json_get(k->msg, "from")) {
        if ((rc = get_int(k, k->msg, "from", 0, INT64_MAX, &v)) != BM_OK) return rc;
        in.has_from = true;
        in.from = (bm_frames_t)v;
    }
    if (bm_json_get(k->msg, "to")) {
        if ((rc = get_int(k, k->msg, "to", 0, INT64_MAX, &v)) != BM_OK) return rc;
        in.has_to = true;
        in.to = (bm_frames_t)v;
    }
    in.bits = 24;
    in.kbps = 320;
    if (bm_json_get(k->msg, "bits")) {
        if ((rc = get_int(k, k->msg, "bits", 0, 64, &v)) != BM_OK) return rc;
        if (v != 16 && v != 24) return explain(k, BM_ERR_INVALID, "\"bits\" must be 16 or 24");
        in.bits = (uint8_t)v;
    }
    if (bm_json_get(k->msg, "kbps")) {
        if ((rc = get_int(k, k->msg, "kbps", 0, 1000, &v)) != BM_OK) return rc;
        if (v != 128 && v != 160 && v != 192 && v != 256 && v != 320)
            return explain(k, BM_ERR_INVALID, "\"kbps\" must be 128, 160, 192, 256 or 320");
        in.kbps = (uint16_t)v;
    }
    char why[160] = "";
    rc = bm_server_export_start(k->s, &in, &k->id, why, sizeof why);
    if (rc != BM_OK && why[0]) return explain(k, rc, "%s", why);
    return rc;
}

static int cmd_export_cancel(cmd *k)
{
    uint32_t id;
    int rc = get_id(k, "id", &id);
    if (rc != BM_OK) return rc;
    bm_export *x = bm_server_exporter(k->s);
    rc = x ? bm_export_cancel(x, id) : BM_ERR_NOT_FOUND;
    if (rc == BM_ERR_NOT_FOUND) return explain(k, rc, "there is no export %u", (unsigned)id);
    if (rc == BM_ERR_STATE) return explain(k, rc, "export %u has ended already", (unsigned)id);
    return rc;
}

static int cmd_export_delete(cmd *k)
{
    uint32_t id;
    int rc = get_id(k, "id", &id);
    if (rc != BM_OK) return rc;
    bm_export *x = bm_server_exporter(k->s);
    rc = x ? bm_export_delete(x, id) : BM_ERR_NOT_FOUND;
    if (rc == BM_ERR_NOT_FOUND) return explain(k, rc, "there is no export %u", (unsigned)id);
    return rc;
}

static int cmd_takes_get(cmd *k)
{
    k->then = THEN_TAKES;
    return BM_OK;
}

/* ------------------------------------------------------------------------
 * 5.5 MIDI
 * --------------------------------------------------------------------- */

static int cmd_midi_learn(cmd *k)
{
    int rc = get_target(k);
    if (rc != BM_OK) return rc;
    if (k->param == BM_PARAM_SOURCE || k->param == BM_PARAM_REC_ARM)
        return explain(k, BM_ERR_INVALID, "\"%s\" cannot be controlled by MIDI",
                       bm_param_name((uint8_t)k->param));
    return explain_target(k, bm_app_midi_learn(k->s->app, k->kind, k->strip_id, k->param, k->bus_id));
}

static int cmd_midi_learn_cancel(cmd *k)
{
    return bm_app_midi_learn_cancel(k->s->app);
}

static int cmd_midi_unmap(cmd *k)
{
    int rc = get_target(k);
    if (rc != BM_OK) return rc;
    rc = bm_app_midi_unmap(k->s->app, k->kind, k->strip_id, k->param, k->bus_id);
    if (rc == BM_ERR_NOT_FOUND) return explain(k, rc, "there is no such mapping");
    return explain_target(k, rc);
}

/* ------------------------------------------------------------------------
 * 5.6 Sessions
 * --------------------------------------------------------------------- */

static int cmd_session_list(cmd *k)
{
    k->then = THEN_SESSIONS;
    return BM_OK;
}

/* "dir": an absolute path. */
static int get_dir(cmd *k, const char **out)
{
    int rc = get_str(k, k->msg, "dir", out);
    if (rc == BM_OK && (*out)[0] != '/')
        rc = explain(k, BM_ERR_INVALID, "\"dir\" must be an absolute path");
    return rc;
}

static int check_session_name(cmd *k, const char *name)
{
    /* It becomes a directory under the sessions root, and nothing else. */
    if (!*name || strchr(name, '/') || !strcmp(name, ".") || !strcmp(name, "..") ||
        strlen(name) > 200 || strspn(name, " ") == strlen(name))
        return explain(k, BM_ERR_INVALID, "this cannot be the name of a session");
    for (const char *p = name; *p; p++)
        if ((unsigned char)*p < 0x20)
            return explain(k, BM_ERR_INVALID, "a name must not contain control characters");
    return BM_OK;
}

static int cmd_session_new(cmd *k)
{
    const bool has_name = bm_json_get(k->msg, "name") != NULL;
    const bool has_dir = bm_json_get(k->msg, "dir") != NULL;
    const char *where;
    int64_t rate = 0, depth = 0;
    if (has_name == has_dir)
        return explain(k, CMD_BAD_REQUEST, "either \"name\" or \"dir\" is needed");

    int rc = has_dir ? get_dir(k, &where) : get_str(k, k->msg, "name", &where);
    if (rc == BM_OK && has_name) rc = check_session_name(k, where);
    if (rc == BM_OK && bm_json_get(k->msg, "sample_rate"))
        rc = get_int(k, k->msg, "sample_rate", 1, 768000, &rate);
    if (rc == BM_OK && bm_json_get(k->msg, "bit_depth"))
        rc = get_int(k, k->msg, "bit_depth", 16, 24, &depth);
    if (rc != BM_OK) return rc;
    rc = bm_app_session_new(k->s->app, where, (uint32_t)rate, (uint8_t)depth);
    if (rc == BM_ERR_BUSY) return explain_clone_busy(k, rc);
    if (rc == BM_ERR_EXISTS) return explain(k, rc, "there is something at that place already");
    return explain_state(k, rc, false, false);
}

static int cmd_session_open(cmd *k)
{
    const char *dir;
    int rc = get_dir(k, &dir);
    if (rc != BM_OK) return rc;
    rc = bm_app_session_open(k->s->app, dir);
    if (rc == BM_ERR_BUSY) return explain_clone_busy(k, rc);
    if (rc == BM_OK) k->s->transport_due = true;   /* "state, midi, transport, takes" */
    if (rc == BM_ERR_NOT_FOUND) return explain(k, rc, "there is no session in that directory");
    if (rc == BM_ERR_FORMAT)
        return explain(k, rc, "session.json is damaged or of a newer version (the daemon's log "
                              "says where); the save before the last is session.json.bak");
    return explain_state(k, rc, false, false);
}

static int cmd_session_save(cmd *k)
{
    int rc = bm_app_session_save(k->s->app);
    return rc == BM_ERR_STATE ? explain(k, rc, "no session is open") : rc;
}

static int cmd_session_step(cmd *k, bool redo)
{
    const int rc = bm_app_session_step(k->s->app, redo);
    return rc == BM_ERR_STATE ? explain(k, rc, "stop playback or recording first; there must also be a change to %s",
                                       redo ? "redo" : "undo") : rc;
}

static int cmd_session_undo(cmd *k) { return cmd_session_step(k, false); }
static int cmd_session_redo(cmd *k) { return cmd_session_step(k, true); }

static int cmd_session_clone(cmd *k)
{
    const char *name;
    int rc = get_str(k, k->msg, "name", &name);
    if (rc == BM_OK) rc = check_session_name(k, name);
    if (rc != BM_OK) return rc;
    const bm_json *takes = bm_json_get(k->msg, "include_takes");
    if (takes && bm_json_typeof(takes) != BM_JSON_BOOL)
        return explain(k, CMD_BAD_REQUEST, "\"include_takes\" must be true or false");
    rc = bm_app_session_clone(k->s->app, name, bm_json_bool(takes, false));
    if (rc == BM_ERR_BUSY) return explain_clone_busy(k, rc);
    if (rc == BM_ERR_EXISTS) return explain(k, rc, "there is something at that place already");
    return explain_state(k, rc, false, true);
}

/* The folders in "path" (default: the sessions root, or the home
 * directory while that is not there yet), for the page's folder picker. */
static int cmd_dir_list(cmd *k)
{
    char where[BM_PATH_LEN];
    const char *path = NULL;
    const bool given = bm_json_get(k->msg, "path") != NULL;
    int rc = given ? get_str(k, k->msg, "path", &path) : BM_OK;
    if (rc != BM_OK) return rc;
    if (given && path[0] != '/') return explain(k, BM_ERR_INVALID, "\"path\" must be an absolute path");
    if (!given) {
        bm_app_get_sessions_root(k->s->app, where, sizeof where);
        bm_fs_info info;
        if ((bm_fs_stat(where, &info) != BM_OK || !info.is_dir) &&
            bm_fs_home(where, sizeof where) != BM_OK)
            bm_strlcpy(where, "/", sizeof where);
        path = where;
    }
    rc = bm_dirs_read(path, &k->dirs);
    if (rc == BM_ERR_NOT_FOUND) return explain(k, rc, "there is no such folder");
    if (rc == BM_ERR_INVALID) return explain(k, rc, "this is not a folder");
    if (rc == BM_ERR_ACCESS) return explain(k, rc, "the daemon may not look into this folder");
    if (rc == BM_OK) k->then = THEN_DIRS;
    return rc;
}

static int cmd_session_root(cmd *k)
{
    const char *dir;
    int rc = get_dir(k, &dir);
    if (rc != BM_OK) return rc;
    rc = bm_app_set_sessions_root(k->s->app, dir);
    if (rc == BM_ERR_NOT_FOUND) return explain(k, rc, "there is no such folder");
    if (rc == BM_ERR_INVALID) return explain(k, rc, "this cannot be the sessions folder");
    return rc;
}

static int cmd_session_close(cmd *k)
{
    int rc = bm_app_session_close(k->s->app);
    return rc == BM_ERR_BUSY ? explain_clone_busy(k, rc) : explain_state(k, rc, false, false);
}

/* ------------------------------------------------------------------------
 * 5.9 Inserts
 * --------------------------------------------------------------------- */

/* strip, id, slot: which insert slot of which strip.  The master's id is 0
 * and may be left out. */
static int get_insert_slot(cmd *k, uint32_t *slot)
{
    const char *strip;
    int64_t v;
    int rc = get_str(k, k->msg, "strip", &strip);
    if (rc != BM_OK) return rc;
    if (!bm_strip_kind_parse(strip, &k->kind))
        return explain(k, BM_ERR_INVALID, "\"strip\" is not track, bus or master");
    k->strip_id = 0;
    if ((k->kind != BM_STRIP_MASTER || bm_json_get(k->msg, "id")) &&
        (rc = get_id(k, "id", &k->strip_id)) != BM_OK)
        return rc;
    if (k->kind == BM_STRIP_MASTER && k->strip_id != 0)
        return explain(k, BM_ERR_NOT_FOUND, "the master's id is 0");
    rc = get_int(k, k->msg, "slot", 0, BM_MAX_INSERTS - 1, &v);
    if (rc == BM_ERR_INVALID)
        return explain(k, rc, "\"slot\" is from 0 to %d", BM_MAX_INSERTS - 1);
    if (rc == BM_OK) *slot = (uint32_t)v;
    return rc;
}

/* Only serialized server commands change slot occupancy. Check before the
 * command writes, never against the replacement's type or a client's rev. */
static int check_insert_instance(cmd *k, uint32_t slot, const char *member)
{
    if (!bm_json_get(k->msg, member)) return BM_OK;
    int64_t expected;
    const int rc = get_int(k, k->msg, member, 0, UINT32_MAX, &expected);
    if (rc != BM_OK) return rc;
    bm_app_get_model(k->s->app, k->s->model);
    const bm_model *m = k->s->model;
    const int i = k->kind == BM_STRIP_TRACK ? bm_model_find_track(m, k->strip_id) :
                  k->kind == BM_STRIP_BUS ? bm_model_find_bus(m, k->strip_id) : 0;
    const bm_fx_slot_model *in = i < 0 ? NULL : bm_model_insert_at(m, k->kind, (uint32_t)i, slot);
    if (i < 0 || expected != (in ? in->instance : 0))
        return explain(k, BM_ERR_STALE_TARGET, "the insert slot changed");
    return BM_OK;
}

/* "track 3", "bus 1", "the master". */
static const char *strip_words(const cmd *k, char *buf, size_t len)
{
    if (k->kind == BM_STRIP_MASTER) return "the master";
    snprintf(buf, len, "%s %u", bm_strip_kind_name((uint8_t)k->kind), (unsigned)k->strip_id);
    return buf;
}

/* What bm_app_insert_* refused, in words.  `param` < 0: not about one. */
static int explain_insert(cmd *k, int rc, uint32_t slot, int64_t param)
{
    char buf[48];
    const char *strip = strip_words(k, buf, sizeof buf);
    if (rc == BM_ERR_NOT_FOUND) return explain(k, rc, "there is no %s", strip);
    if (rc == BM_ERR_STATE)
        return explain(k, rc, "a session is being opened or closed; try again in a moment");
    if (rc != BM_ERR_INVALID || slot >= BM_MAX_INSERTS) return rc;

    bm_app_get_model(k->s->app, k->s->model);
    const bm_model *m = k->s->model;
    int i = k->kind == BM_STRIP_TRACK ? bm_model_find_track(m, k->strip_id)
          : k->kind == BM_STRIP_BUS   ? bm_model_find_bus(m, k->strip_id) : 0;
    if (i < 0) return explain(k, BM_ERR_NOT_FOUND, "there is no %s", strip);
    const bm_fx_slot_model *in = bm_model_insert_at(m, k->kind, (uint32_t)i, slot);
    if (!in)
        return explain(k, rc, "insert slot %u of %s is empty", (unsigned)slot, strip);
    const bm_fx_desc *d = bm_fx_find(in->type);
    if (d && param >= (int64_t)d->n_params)
        return explain(k, rc, "\"%s\" has %u parameters, from 0", d->type, d->n_params);
    return rc;
}

static int cmd_insert_watch(cmd *k)
{
    int64_t seq;
    int rc = get_int(k, k->msg, "seq", 1, UINT32_MAX, &seq);
    if (rc != BM_OK) return rc;
    const bm_json *strip = bm_json_get(k->msg, "strip");
    if (strip && bm_json_typeof(strip) == BM_JSON_NULL) {
        k->c->meter_watch = 0;
        return BM_OK;
    }
    uint32_t slot = 0;
    rc = get_insert_slot(k, &slot);
    if (rc != BM_OK) return rc;
    if (!k->c->meter_watch) {
        uint32_t used = 0;
        for (uint32_t i = 0; i < k->s->n_conns; i++) {
            const bm_conn *c = k->s->conns[i];
            if (c->meter_watch && !c->dead && !c->finishing) used |= 1u << (c->meter_watch - 1);
        }
        uint32_t w = 0;
        while (w < BM_INSERT_METER_WATCHES && ((used >> w) & 1u)) w++;
        if (w == BM_INSERT_METER_WATCHES) return BM_ERR_FULL;
        k->c->meter_watch = w + 1;
    }
    k->c->meter_seq = (uint32_t)seq;
    k->c->meter_req = (bm_insert_meter_request){ ((uint64_t)k->c->id << 32) | (uint32_t)seq,
                                                k->kind, k->strip_id, slot };
    k->c->meter_inactive_sent = false;
    return BM_OK;
}

static int cmd_insert_set(cmd *k)
{
    uint32_t slot;
    const char *type;
    int rc = get_insert_slot(k, &slot);
    if (rc == BM_OK) rc = get_str(k, k->msg, "type", &type);
    if (rc != BM_OK) return rc;
    rc = check_insert_instance(k, slot, "instance");
    if (rc != BM_OK) return rc;
    if (*type && (strlen(type) >= BM_ID_LEN || !bm_fx_find(type)))
        return explain(k, BM_ERR_INVALID, "there is no effect \"%.40s\"", type);
    rc = explain_insert(k, bm_app_insert_set(k->s->app, k->kind, k->strip_id, slot, type), slot,
                        -1);
    if (rc == BM_ERR_FULL && *type && slot >= BM_INLINE_INSERTS) {
        bm_app_get_model(k->s->app, k->s->model);
        const bm_model *m = k->s->model;
        const int i = k->kind == BM_STRIP_TRACK ? bm_model_find_track(m, k->strip_id)
                    : k->kind == BM_STRIP_BUS ? bm_model_find_bus(m, k->strip_id) : 0;
        if (i >= 0 && m->n_extra_inserts == BM_EXTRA_INSERTS &&
            !bm_model_insert_at(m, k->kind, (uint32_t)i, slot))
            return explain(k, rc, "this session already uses %d insert positions beyond slot %d; "
                                  "remove one before adding another", BM_EXTRA_INSERTS, BM_INLINE_INSERTS);
    }
    if (rc == BM_OK) k->then = THEN_STATE_ALL;
    return rc;
}

static int cmd_insert_move(cmd *k)
{
    uint32_t slot;
    int64_t to;
    int rc = get_insert_slot(k, &slot);
    if (rc == BM_OK) rc = get_int(k, k->msg, "to", 0, BM_MAX_INSERTS - 1, &to);
    if (rc != BM_OK) return rc;
    rc = check_insert_instance(k, slot, "instance");
    if (rc != BM_OK) return rc;
    rc = check_insert_instance(k, (uint32_t)to, "to_instance");
    if (rc != BM_OK) return rc;
    rc = bm_app_insert_move(k->s->app, k->kind, k->strip_id, slot, (uint32_t)to);
    if (rc == BM_ERR_STATE) return explain(k, rc, "stop transport before moving inserts");
    if (rc == BM_OK) k->then = THEN_STATE_ALL;
    return rc;
}

static int cmd_insert_bypass(cmd *k)
{
    uint32_t slot;
    int rc = get_insert_slot(k, &slot);
    if (rc != BM_OK) return rc;
    rc = check_insert_instance(k, slot, "instance");
    if (rc != BM_OK) return rc;
    const bm_json *v = bm_json_get(k->msg, "bypass");
    if (bm_json_typeof(v) != BM_JSON_BOOL)
        return explain(k, CMD_BAD_REQUEST,
                       v ? "\"bypass\" must be true or false" : "\"bypass\" is missing");
    rc = explain_insert(k, bm_app_insert_bypass(k->s->app, k->kind, k->strip_id, slot,
                                                bm_json_bool(v, false)), slot, -1);
    if (rc == BM_OK) k->then = THEN_STATE_ALL;
    return rc;
}

static int cmd_insert_param(cmd *k)
{
    uint32_t slot;
    int64_t param;
    int rc = get_insert_slot(k, &slot);
    if (rc == BM_OK) rc = get_int(k, k->msg, "param", 0, UINT32_MAX, &param);
    if (rc == BM_ERR_INVALID) rc = explain(k, rc, "\"param\" is the number of a parameter, from 0");
    if (rc != BM_OK) return rc;
    rc = check_insert_instance(k, slot, "instance");
    if (rc != BM_OK) return rc;
    const bm_json *v = bm_json_get(k->msg, "value");
    if (bm_json_typeof(v) != BM_JSON_NUMBER)
        return explain(k, CMD_BAD_REQUEST, v ? "\"value\" must be a number" : "\"value\" is missing");
    /* Into what a float can hold; bm_app limits it to the parameter's range. */
    const double want = bm_json_num(v, 0.0);
    const float value = (float)(want < -1e30 ? -1e30 : want > 1e30 ? 1e30 : want);
    const char *gesture;
    rc = get_gesture(k, &gesture);
    if (rc != BM_OK) return rc;
    rc = explain_insert(k, bm_app_insert_param_edit(k->s->app, k->kind, k->strip_id, slot,
                                                    (uint32_t)param, value, k->c->id, gesture),
                        slot, param);
    if (rc == BM_OK) k->then = THEN_STATE_ALL;
    return rc;
}

/* An external side-chain: on (true / false) and track (an id, 0 = none;
 * missing = the one the slot has). */
static int cmd_insert_sidechain(cmd *k)
{
    uint32_t slot;
    int rc = get_insert_slot(k, &slot);
    if (rc != BM_OK) return rc;
    rc = check_insert_instance(k, slot, "instance");
    if (rc != BM_OK) return rc;
    const bm_json *v = bm_json_get(k->msg, "on");
    if (bm_json_typeof(v) != BM_JSON_BOOL)
        return explain(k, CMD_BAD_REQUEST, v ? "\"on\" must be true or false" : "\"on\" is missing");
    const bool on = bm_json_bool(v, false);

    bm_app_get_model(k->s->app, k->s->model);
    const bm_model *m = k->s->model;
    const int i = k->kind == BM_STRIP_TRACK ? bm_model_find_track(m, k->strip_id) :
                  k->kind == BM_STRIP_BUS ? bm_model_find_bus(m, k->strip_id) : 0;
    char buf[48];
    if (i < 0) return explain(k, BM_ERR_NOT_FOUND, "there is no %s", strip_words(k, buf, sizeof buf));
    const bm_fx_slot_model *in = bm_model_insert_at(m, k->kind, (uint32_t)i, slot);
    uint32_t track = in ? in->key_track : 0;
    if (bm_json_get(k->msg, "track")) {
        int64_t t;
        rc = get_int(k, k->msg, "track", 0, UINT32_MAX, &t);
        if (rc == BM_ERR_INVALID) return explain(k, rc, "\"track\" is a track's id, or 0 for none");
        if (rc != BM_OK) return rc;
        track = (uint32_t)t;
    }
    if (in && !bm_fx_sidechain(bm_fx_find(in->type)))
        return explain(k, BM_ERR_INVALID, "\"%s\" has no side-chain input", in->type);
    rc = bm_app_insert_sidechain(k->s->app, k->kind, k->strip_id, slot, on, track);
    if (rc == BM_ERR_NOT_FOUND && bm_model_find_track(m, track) < 0)
        return explain(k, rc, "there is no track %u", (unsigned)track);
    rc = explain_insert(k, rc, slot, -1);
    if (rc == BM_OK) k->then = THEN_STATE_ALL;
    return rc;
}

/* ------------------------------------------------------------------------
 * 5.7, 5.8
 * --------------------------------------------------------------------- */

static int cmd_state_get(cmd *k)
{
    k->then = THEN_STATE | THEN_TRANSPORT | THEN_TAKE_MIX | THEN_MIDI | THEN_STATUS;
    return BM_OK;
}

static int cmd_ping(cmd *k)
{
    if (!bm_json_get(k->msg, "t")) return explain(k, CMD_BAD_REQUEST, "\"t\" is missing");
    k->then = THEN_PONG;
    return BM_OK;
}

/* ------------------------------------------------------------------------
 * Dispatch
 * --------------------------------------------------------------------- */

static const struct {
    const char *op;
    int       (*run)(cmd *k);
} commands[] = {
    { "param", cmd_param },
    { "track.add", cmd_track_add },
    { "track.remove", cmd_track_remove },
    { "track.set", cmd_track_set },
    { "track.move", cmd_track_move },
    { "bus.add", cmd_bus_add },
    { "bus.remove", cmd_bus_remove },
    { "bus.set", cmd_bus_set },
    { "master.set", cmd_master_set },
    { "group_create", cmd_group_create },
    { "group_assign", cmd_group_assign },
    { "group_remove", cmd_group_remove },
    { "group_set", cmd_group_set },
    { "group.create", cmd_group_create },   /* the same, spelt like the other ops */
    { "group.assign", cmd_group_assign },
    { "group.remove", cmd_group_remove },
    { "group.set", cmd_group_set },
    { "devices.get", cmd_devices_get },
    { "engine.set", cmd_engine_set },
    { "engine.start", cmd_engine_start },
    { "engine.stop", cmd_engine_stop },
    { "transport.record", cmd_transport_record },
    { "transport.play", cmd_transport_play },
    { "transport.stop", cmd_transport_stop },
    { "transport.seek", cmd_transport_seek },
    { "transport.set", cmd_transport_set },
    { "lane.mute", cmd_lane_mute },
    { "lanes.unmute", cmd_lanes_unmute },
    { "take.select", cmd_take_select },
    { "take.param", cmd_take_param },
    { "take.reset", cmd_take_reset },
    { "take.export_midi", cmd_take_export_midi },
    { "export.start", cmd_export_start },
    { "export.cancel", cmd_export_cancel },
    { "export.delete", cmd_export_delete },
    { "take.delete", cmd_take_delete },
    { "take.rename", cmd_take_rename },
    { "take.cut", cmd_take_cut },
    { "take.undo", cmd_take_undo },
    { "take.redo", cmd_take_redo },
    { "takes.get", cmd_takes_get },
    { "midi.learn", cmd_midi_learn },
    { "midi.learn.cancel", cmd_midi_learn_cancel },
    { "midi.unmap", cmd_midi_unmap },
    { "session.list", cmd_session_list },
    { "session.root", cmd_session_root },
    { "dir.list", cmd_dir_list },
    { "session.new", cmd_session_new },
    { "session.open", cmd_session_open },
    { "session.save", cmd_session_save },
    { "session.undo", cmd_session_undo },
    { "session.redo", cmd_session_redo },
    { "session.clone", cmd_session_clone },
    { "session.close", cmd_session_close },
    { "insert_move", cmd_insert_move },
    { "insert_set", cmd_insert_set },
    { "insert.watch", cmd_insert_watch },
    { "insert_bypass", cmd_insert_bypass },
    { "insert_param", cmd_insert_param },
    { "insert_sidechain", cmd_insert_sidechain },
    { "state.get", cmd_state_get },
    { "ping", cmd_ping },
};

static const bm_topic no_topic = { BM_TOPIC_NONE, 0, 0, 0, 0 };

static void send_error(bm_server *s, bm_conn *c, const bm_json *seq, const char *code,
                       const char *text)
{
    bm_json_out *o = s->json;
    bm_json_out_clear(o);
    bm_json_begin_object(o);
    bm_json_key(o, "op");
    bm_json_put_str(o, "error");
    bm_json_key(o, "seq");
    bm_json_put_value(o, seq);   /* NULL -> null */
    bm_json_key(o, "code");
    bm_json_put_str(o, code);
    bm_json_key(o, "msg");
    bm_json_put_str(o, text);
    bm_json_end_object(o);
    bm_conn_send_json(s, c, no_topic);
}

static void send_ack(cmd *k, const bm_json *seq)
{
    bm_json_out *o = k->s->json;
    bm_json_out_clear(o);
    bm_json_begin_object(o);
    bm_json_key(o, "op");
    bm_json_put_str(o, "ack");
    bm_json_key(o, "seq");
    bm_json_put_value(o, seq);
    if (k->id) {
        bm_json_key(o, "id");
        bm_json_put_uint(o, k->id);
    }
    bm_json_end_object(o);
    bm_conn_send_json(k->s, k->c, no_topic);
}

/* The whole-picture messages to one client, in the order of section 3. */
static void send_then(bm_server *s, bm_conn *c, unsigned then)
{
    if (then & THEN_STATE_ALL) bm_server_broadcast_state(s);
    if (then & THEN_STATE) {
        bm_msg_state(s);
        bm_conn_send_json(s, c, (bm_topic){ BM_TOPIC_STATE, 0, 0, 0, 0 });
    }
    if (then & THEN_TRANSPORT) {
        bm_transport_info t;
        bm_app_get_transport(s->app, &t);
        bm_msg_transport(s, &t);
        bm_conn_send_json(s, c, (bm_topic){ BM_TOPIC_TRANSPORT, 0, 0, 0, 0 });
    }
    if (then & THEN_TAKE_MIX) {
        bm_msg_take_mix(s);
        bm_conn_send_json(s, c, (bm_topic){ BM_TOPIC_TAKE_MIX, 0, 0, 0, 0 });
    }
    if (then & THEN_MIDI) {
        bm_msg_midi(s);
        bm_conn_send_json(s, c, (bm_topic){ BM_TOPIC_MIDI, 0, 0, 0, 0 });
    }
    if (then & THEN_DEVICES) {
        bm_msg_devices(s);
        bm_conn_send_json(s, c, (bm_topic){ BM_TOPIC_DEVICES, 0, 0, 0, 0 });
    }
    if (then & THEN_TAKES) {
        bm_msg_takes(s);
        bm_conn_send_json(s, c, (bm_topic){ BM_TOPIC_TAKES, 0, 0, 0, 0 });
    }
    if (then & THEN_SESSIONS) {
        bm_msg_sessions(s);
        bm_conn_send_json(s, c, no_topic);
    }
    if (then & THEN_STATUS) {
        bm_status st;
        bm_server_get_status(s, &st);
        bm_msg_status(s, &st);
        bm_conn_send_json(s, c, (bm_topic){ BM_TOPIC_STATUS, 0, 0, 0, 0 });
    }
}

void bm_server_greet(bm_server *s, bm_conn *c)
{
    /* What happened before this client came is in the messages below; it
     * must not arrive again as news. */
    bm_server_pump(s);
    bm_msg_hello(s, c);
    bm_conn_send_json(s, c, no_topic);
    send_then(s, c, THEN_STATE | THEN_TRANSPORT | THEN_TAKE_MIX | THEN_MIDI | THEN_DEVICES |
                        THEN_STATUS);
    c->greeted = true;
}

void bm_server_command(bm_server *s, bm_conn *c, const char *text, size_t len)
{
    char err[96];
    bm_json *msg = bm_json_parse(text, len, err, sizeof err);
    if (bm_json_typeof(msg) != BM_JSON_OBJECT) {
        send_error(s, c, NULL, "bad_request", msg ? "the message is not an object" : err);
        bm_json_free(msg);
        return;
    }

    /* Any whole number, sent back as it came. */
    const bm_json *seq = bm_json_get(msg, "seq");
    const double seq_num = bm_json_num(seq, (double)NAN);
    const char *op = bm_json_str(bm_json_get(msg, "op"), NULL);
    if (seq && !(seq_num == floor(seq_num))) {
        send_error(s, c, NULL, "bad_request", "\"seq\" must be a whole number");
    } else if (!op) {
        send_error(s, c, seq, "bad_request", "\"op\" is missing or not a string");
    } else {
        size_t i = 0;
        while (i < BM_ARRAY_LEN(commands) && strcmp(commands[i].op, op) != 0) i++;
        if (i == BM_ARRAY_LEN(commands)) {
            char what[96];
            snprintf(what, sizeof what, "unknown op \"%.60s\"", op);
            send_error(s, c, seq, "unknown_op", what);
        } else {
            cmd k;
            memset(&k, 0, sizeof k);
            k.s = s;
            k.c = c;
            k.msg = msg;
            int rc = commands[i].run(&k);
            if (rc == CMD_BAD_REQUEST) {
                send_error(s, c, seq, "bad_request", k.text);
            } else if (rc != BM_OK) {
                send_error(s, c, seq, bm_err_code(rc), k.text[0] ? k.text : bm_strerror(rc));
            } else {
                if (seq) send_ack(&k, seq);
                if (k.clamped) after_clamped_param(&k);
                if (k.then & THEN_DIRS) {
                    bm_msg_dirs(s, &k.dirs);
                    bm_conn_send_json(s, c, no_topic);
                } else if (k.then & THEN_PONG) {
                    bm_json_out *o = s->json;
                    bm_json_out_clear(o);
                    bm_json_begin_object(o);
                    bm_json_key(o, "op");
                    bm_json_put_str(o, "pong");
                    bm_json_key(o, "t");
                    bm_json_put_value(o, bm_json_get(msg, "t"));
                    bm_json_end_object(o);
                    bm_conn_send_json(s, c, no_topic);
                } else if (k.then) {
                    bm_server_pump(s);   /* as in bm_server_greet */
                    send_then(s, c, k.then);
                }
            }
            bm_dirs_free(&k.dirs);
        }
    }
    bm_json_free(msg);
}
