/*
 * messages.c - the server -> client messages of docs/PROTOCOL.md, section 4.
 */
#include "server_private.h"

#include "../session/model_json.h"
#include "breadmix/bm_session.h"
#include "breadmix/bm_transport.h"
#include "breadmix/bm_util.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

static void key_str(bm_json_out *o, const char *key, const char *v)
{
    bm_json_key(o, key);
    bm_json_put_str(o, v);
}

static void key_int(bm_json_out *o, const char *key, int64_t v)
{
    bm_json_key(o, key);
    bm_json_put_int(o, v);
}

static void key_uint(bm_json_out *o, const char *key, uint64_t v)
{
    bm_json_key(o, key);
    bm_json_put_uint(o, v);
}

static void key_float(bm_json_out *o, const char *key, float v)
{
    bm_json_key(o, key);
    bm_json_put_float(o, v);
}

static void key_bool(bm_json_out *o, const char *key, bool v)
{
    bm_json_key(o, key);
    bm_json_put_bool(o, v);
}

static bm_json_out *begin(bm_server *s, const char *op)
{
    bm_json_out_clear(s->json);
    bm_json_begin_object(s->json);
    key_str(s->json, "op", op);
    return s->json;
}

void bm_msg_version(bm_server *s)
{
    bm_json_out *o = s->json;
    bm_json_out_clear(o);
    bm_json_begin_object(o);
    key_str(o, "name", "breadmix");
    key_str(o, "version", BM_VERSION_STRING);
    key_int(o, "proto", BM_PROTO);
    bm_json_end_object(o);
}

void bm_msg_hello(bm_server *s, const bm_conn *c)
{
    bm_json_out *o = begin(s, "hello");
    key_int(o, "proto", BM_PROTO);
    key_str(o, "version", BM_VERSION_STRING);
    key_uint(o, "client", c->id);
    key_int(o, "insert_meter", 1);
    bm_json_key(o, "limits");
    bm_json_begin_object(o);
    key_int(o, "tracks", BM_MAX_TRACKS);
    key_int(o, "buses", BM_MAX_BUSES);
    key_int(o, "inserts", BM_MAX_INSERTS);
    key_int(o, "outputs", BM_STRIP_OUTPUTS);
    key_int(o, "devices", BM_MAX_DEVICES);
    key_float(o, "gain_min_db", BM_GAIN_MIN_DB);
    key_float(o, "gain_max_db", BM_GAIN_MAX_DB);
    key_float(o, "fader_taper", BM_FADER_TAPER);
    key_uint(o, "meter_hz", BM_METER_RATE_HZ);
    key_int(o, "meter_floor_db", -120);
    bm_json_end_object(o);
    bm_json_key(o, "fx");
    bm_json_put_fx_registry(o);
    char root[BM_PATH_LEN];
    bm_app_get_sessions_root(s->app, root, sizeof root);
    key_str(o, "sessions_root", root);
    bm_json_end_object(o);
}

/* ------------------------------------------------------------------------
 * state
 * --------------------------------------------------------------------- */

/* The names for `engine.inputs`.  Enumerating opens every card's control
 * device, so it is done when the set of open devices changes, not for
 * every `state`. */
static void refresh_device_names(bm_server *s, const bm_audio_stream_info *info)
{
    bool same = s->dev_count == info->n_devices;
    for (uint32_t i = 0; same && i < info->n_devices; i++)
        same = strcmp(s->dev_ids[i], info->device_ids[i]) == 0;
    if (same) return;

    bm_audio_device_info *list = calloc(64, sizeof *list);
    int n = list ? bm_app_list_audio_devices(s->app, list, 64) : 0;
    if (n > 64) n = 64;
    s->dev_count = info->n_devices;
    for (uint32_t i = 0; i < info->n_devices; i++) {
        bm_strlcpy(s->dev_ids[i], info->device_ids[i], BM_ID_LEN);
        bm_utf8_copy(s->dev_names[i], info->device_ids[i], BM_NAME_LEN);
        for (int k = 0; k < n; k++)
            if (strcmp(list[k].id, info->device_ids[i]) == 0)
                bm_strlcpy(s->dev_names[i], list[k].name, BM_NAME_LEN);
    }
    free(list);
}

static float insert_level_db(float linear)
{
    return isfinite(linear) && linear > 1e-6f ? 20.0f * log10f(linear) : -120.0f;
}

void bm_msg_insert_meter(bm_server *s, const bm_conn *c, const bm_insert_meter_stream *stream,
                         const bm_dynamics_meter *m)
{
    const bm_insert_meter_request *r = &c->meter_req;
    bm_json_out *o = begin(s, "insert.meter");
    key_uint(o, "seq", c->meter_seq);
    key_str(o, "strip", bm_strip_kind_name((uint8_t)r->kind));
    key_uint(o, "id", r->id);
    key_uint(o, "slot", r->slot);
    key_bool(o, "active", m != NULL);
    if (m) {
        key_str(o, "type", stream->type);
        key_uint(o, "frame", s->meters.frame);
        key_uint(o, "rate", stream->rate);
        key_uint(o, "stream", stream->cookie);
        key_float(o, "input_db", insert_level_db(m->input));
        key_float(o, "output_db", insert_level_db(m->output));
        if (strcmp(stream->type, "contour") == 0) {
            for (unsigned t = 0; m->spectrum.ready && t < 2; t++) {
                bm_json_key(o, t ? "post_db" : "pre_db");
                bm_json_begin_array(o);
                for (unsigned k = 0; k < BM_SPECTRUM_BINS; k++)
                    bm_json_put_int(o, (int)m->spectrum.level[t][k] - 96);
                bm_json_end_array(o);
            }
        } else if (strcmp(stream->type, "filter") != 0) {
            key_float(o, "detector_db", insert_level_db(m->detector));
            key_float(o, "gr_db", m->min_gain < 1.0f ? -insert_level_db(m->min_gain) : 0.0f);
        }
        if (strcmp(stream->type, "multiband") == 0) {
            key_float(o, "gr_lo", m->band_gr_db[0]);
            key_float(o, "gr_mid", m->band_gr_db[1]);
            key_float(o, "gr_hi", m->band_gr_db[2]);
        }
    }
    bm_json_end_object(o);
}

void bm_msg_session_history(bm_server *s)
{
    bool undo, redo;
    bm_app_session_history(s->app, &undo, &redo);
    bm_json_out *o = begin(s, "session_history");
    key_bool(o, "undo", undo);
    key_bool(o, "redo", redo);
    bm_json_end_object(o);
}

static const char *device_status_name(uint8_t st)
{
    switch (st) {
    case BM_DEV_ACTIVE:        return "active";
    case BM_DEV_OFFLINE:       return "offline";
    case BM_DEV_BUSY:          return "busy";
    case BM_DEV_RATE_MISMATCH: return "rate_mismatch";
    case BM_DEV_UNSUPPORTED:   return "unsupported";
    default:                   return "stopped";
    }
}

static const char *device_role_name(uint8_t role)
{
    switch (role) {
    case BM_DEV_ROLE_MASTER:          return "master";
    case BM_DEV_ROLE_FALLBACK_MASTER: return "fallback_master";
    case BM_DEV_ROLE_EXTRA:           return "extra";
    default:                          return "none";
    }
}

void bm_msg_state(bm_server *s)
{
    /* The stream first: a restart in between raises the revision, and its
     * event brings another `state`. */
    bm_audio_stream_info info;
    bm_app_engine_state es;
    bm_app_get_stream_info(s->app, &info);
    bm_app_get_engine_state(s->app, &es);
    const bool running = bm_app_engine_running(s->app);
    if (!running) memset(&info, 0, sizeof info);
    bm_app_get_model(s->app, s->model);
    const bm_model *m = s->model;
    bm_meter_layout_from_model(&s->layout, m);
    if (running) refresh_device_names(s, &info);

    bm_json_out *o = begin(s, "state");
    key_uint(o, "rev", m->revision);

    bm_json_key(o, "session");
    bm_json_begin_object(o);
    key_bool(o, "open", m->session_dir[0] != '\0');
    key_str(o, "name", m->session_name);
    key_str(o, "dir", m->session_dir);
    bool undo, redo;
    bm_app_session_history(s->app, &undo, &redo);
    key_bool(o, "undo", undo);
    key_bool(o, "redo", redo);
    char root[BM_PATH_LEN];
    bm_app_get_sessions_root(s->app, root, sizeof root);
    key_str(o, "root", root);
    bm_json_end_object(o);

    const bm_settings *set = &m->settings;
    bm_json_key(o, "engine");
    bm_json_begin_object(o);
    key_bool(o, "running", running);
    key_str(o, "backend", s->backend);
    key_uint(o, "sample_rate", set->sample_rate);
    key_uint(o, "bit_depth", set->bit_depth);
    key_uint(o, "block_frames", set->block_frames);
    key_str(o, "clock_master", set->clock_master);
    key_str(o, "active_clock_master", running ? es.active_clock_master : "");
    key_bool(o, "reconnect_pending", running && es.reconnect_pending);
    bm_json_key(o, "devices");
    bm_json_begin_array(o);
    for (uint32_t i = 0; i < set->n_devices && i < BM_MAX_DEVICES; i++) {
        const bm_device_model *dm = &set->devices[i];
        const bm_app_device_state *ds = (i < es.n_devices && strcmp(es.devices[i].id, dm->id) == 0)
                                      ? &es.devices[i] : NULL;
        const char *name = (ds && ds->name[0]) ? ds->name : (dm->name[0] ? dm->name : dm->id);
        bm_json_begin_object(o);
        key_str(o, "device", dm->id);
        key_str(o, "name", name);
        key_uint(o, "in_channels", dm->in_channels);
        key_uint(o, "out_channels", dm->out_channels);
        key_str(o, "status", running && ds ? device_status_name(ds->status) : "stopped");
        key_str(o, "role", running && ds ? device_role_name(ds->role) : "none");
        key_uint(o, "open_in", running && ds ? ds->open_in : 0);
        key_uint(o, "open_out", running && ds ? ds->open_out : 0);
        key_uint(o, "latency_in", running && ds ? ds->in_latency_frames : 0);
        key_uint(o, "latency_out", running && ds ? ds->out_latency_frames : 0);
        bm_json_end_object(o);
    }
    bm_json_end_array(o);
    bm_json_key(o, "inputs");
    bm_json_begin_array(o);
    for (uint32_t d = 0; d < info.n_devices; d++) {
        unsigned channels = 0;
        for (uint32_t i = 0; i < info.n_in; i++)
            if (info.in_map[i].device == d) channels++;
        if (channels == 0) continue;
        bm_json_begin_object(o);
        key_str(o, "device", info.device_ids[d]);
        key_str(o, "name", s->dev_names[d]);
        key_uint(o, "channels", channels);
        key_uint(o, "latency", info.in_latency_frames[d]);
        bm_json_end_object(o);
    }
    bm_json_end_array(o);
    key_uint(o, "outputs", info.n_out);
    /* Every open output-capable audio interface. */
    bm_json_key(o, "outs");
    bm_json_begin_array(o);
    for (uint32_t d = 0; d < info.n_devices; d++) {
        unsigned channels = 0;
        for (uint32_t i = 0; i < info.n_out; i++)
            if (info.out_map[i].device == d) channels++;
        if (channels == 0) continue;
        bm_json_begin_object(o);
        key_str(o, "device", info.device_ids[d]);
        key_str(o, "name", s->dev_names[d]);
        key_uint(o, "channels", channels);
        key_uint(o, "latency", info.out_latency_frames[d]);
        bm_json_end_object(o);
    }
    bm_json_end_array(o);
    bm_json_end_object(o);

    bm_json_key(o, "tracks");
    bm_json_begin_array(o);
    for (uint32_t i = 0; i < m->n_tracks; i++) bm_json_put_track(o, m, &m->tracks[i], true);
    bm_json_end_array(o);
    bm_json_key(o, "buses");
    bm_json_begin_array(o);
    for (uint32_t i = 0; i < m->n_buses; i++) bm_json_put_bus(o, m, &m->buses[i], true);
    bm_json_end_array(o);
    bm_json_key(o, "master");
    bm_json_put_master(o, m, true);
    bm_json_end_object(o);
}

/* ------------------------------------------------------------------------
 * param, transport, midi
 * --------------------------------------------------------------------- */

void bm_msg_param(bm_server *s, uint8_t kind, uint32_t strip_id, uint8_t param, uint32_t bus_id,
                  float value, uint8_t origin)
{
    bm_json_out *o = begin(s, "param");
    bm_json_put_target(o, kind, strip_id, param, bus_id);
    key_float(o, "v", value);
    key_str(o, "src", origin == BM_ORIGIN_UI ? "ui" : origin == BM_ORIGIN_MIDI ? "midi"
                      : origin == BM_ORIGIN_AUTOMATION ? "auto" : "internal");
    bm_json_end_object(o);
}

void bm_msg_transport(bm_server *s, const bm_transport_info *t)
{
    bm_json_out *o = begin(s, "transport");
    key_str(o, "state", t->state == BM_TRANSPORT_RECORDING ? "recording"
                        : t->state == BM_TRANSPORT_PLAYING ? "playing" : "stopped");
    key_uint(o, "frame", t->frame);
    key_uint(o, "take", t->take);
    key_uint(o, "take_instance", t->take_instance);
    key_uint(o, "length", t->take_length);
    key_uint(o, "recording_take", t->recording_take);
    key_uint(o, "sample_rate", t->sample_rate);
    key_bool(o, "automation", t->automation_replay);
    bm_json_key(o, "muted_lanes");
    bm_json_begin_array(o);
    const int n = t->lanes_muted ? bm_app_get_muted_lanes(s->app, s->lanes, BM_LANES_MAX) : 0;
    for (int i = 0; i < n; i++) {
        bm_json_begin_object(o);
        bm_json_put_target(o, s->lanes[i].strip_kind, s->lanes[i].strip_id, s->lanes[i].param,
                           s->lanes[i].bus_id);
        bm_json_end_object(o);
    }
    bm_json_end_array(o);
    key_uint(o, "take_start", t->take_start);
    key_uint(o, "timeline_end", t->timeline_end);
    key_bool(o, "loop", t->loop);
    key_uint(o, "loop_start", t->loop_start);
    key_uint(o, "loop_end", t->loop_end);
    bm_json_end_object(o);
}

/* The members that tell a value of the take's mix, into the open object. */
static void put_take_value(bm_json_out *o, const bm_take_value *v)
{
    bm_json_put_target(o, v->strip_kind, v->strip_id, v->param, v->bus_id);
    bm_json_key(o, "v");
    if (v->source == BM_TAKE_NONE) bm_json_put_null(o);
    else bm_json_put_float(o, v->value);
    key_bool(o, "edited", v->source == BM_TAKE_EDITED);
}

void bm_msg_take_mix(bm_server *s)
{
    bm_app_get_take_mix(s->app, s->take);
    bm_json_out *o = begin(s, "take_mix");
    key_uint(o, "take", s->take->take);
    bm_json_key(o, "values");
    bm_json_begin_array(o);
    for (uint32_t i = 0; i < s->take->n; i++) {
        bm_json_begin_object(o);
        put_take_value(o, &s->take->v[i]);
        bm_json_end_object(o);
    }
    bm_json_end_array(o);
    bm_json_end_object(o);
}

void bm_msg_take_param(bm_server *s, const bm_take_value *v)
{
    bm_json_out *o = begin(s, "take_param");
    put_take_value(o, v);
    bm_json_end_object(o);
}

void bm_msg_midi(bm_server *s)
{
    bm_midi_mapping target;
    const bool learning = bm_app_midi_learning(s->app, &target);
    bm_app_get_model(s->app, s->model);
    const bm_model *m = s->model;

    bm_json_out *o = begin(s, "midi");
    bm_json_key(o, "learn");
    if (learning) {
        int b = bm_model_find_bus_slot(m, target.index);
        bm_json_begin_object(o);
        bm_json_put_target(o, target.strip_kind, target.strip_id, target.param,
                           b >= 0 ? m->buses[b].id : 0);
        bm_json_end_object(o);
    } else {
        bm_json_put_null(o);
    }
    bm_json_key(o, "mappings");
    bm_json_begin_array(o);
    for (uint32_t i = 0; i < m->n_mappings; i++) bm_json_put_mapping(o, m, &m->mappings[i]);
    bm_json_end_array(o);
    bm_json_end_object(o);
}

/* ------------------------------------------------------------------------
 * devices
 * --------------------------------------------------------------------- */

void bm_msg_devices(bm_server *s)
{
    enum { MAX_AUDIO = 64, MAX_MIDI = 64 };
    bm_audio_device_info *audio = calloc(MAX_AUDIO, sizeof *audio);
    bm_midi_port_info *midi = calloc(MAX_MIDI, sizeof *midi);
    int na = audio ? bm_app_list_audio_devices(s->app, audio, MAX_AUDIO) : 0;
    int nm = midi ? bm_app_list_midi_ports(s->app, midi, MAX_MIDI) : 0;
    if (na > MAX_AUDIO) na = MAX_AUDIO;
    if (nm > MAX_MIDI) nm = MAX_MIDI;

    bm_json_out *o = begin(s, "devices");
    bm_json_key(o, "audio");
    bm_json_begin_array(o);
    for (int i = 0; i < na; i++) {
        const bm_audio_device_info *d = &audio[i];
        bm_json_begin_object(o);
        key_str(o, "id", d->id);
        key_str(o, "name", d->name);
        key_uint(o, "in", d->in_channels);
        key_uint(o, "out", d->out_channels);
        bm_json_key(o, "rates");
        bm_json_begin_array(o);
        for (uint32_t r = 0; r < d->n_rates && r < BM_MAX_RATES; r++)
            bm_json_put_uint(o, d->rates[r]);
        bm_json_end_array(o);
        key_bool(o, "default", (d->flags & BM_AUDIO_DEV_DEFAULT) != 0);
        key_bool(o, "busy", (d->flags & BM_AUDIO_DEV_BUSY) != 0);
        bm_json_end_object(o);
    }
    bm_json_end_array(o);
    bm_json_key(o, "midi");
    bm_json_begin_array(o);
    for (int i = 0; i < nm; i++) {
        bm_json_begin_object(o);
        key_str(o, "id", midi[i].id);
        key_str(o, "name", midi[i].name);
        bm_json_end_object(o);
    }
    bm_json_end_array(o);
    bm_json_end_object(o);
    free(audio);
    free(midi);
}

/* ------------------------------------------------------------------------
 * status
 * --------------------------------------------------------------------- */

void bm_server_get_status(bm_server *s, bm_status *st)
{
    bm_app_get_status(s->app, st);
    if (st->engine.load_peak > s->load_peak) s->load_peak = st->engine.load_peak;
    st->engine.load_peak = s->load_peak;
}

void bm_msg_status(bm_server *s, const bm_status *st)
{
    bm_audio_stream_info info;
    bm_app_get_stream_info(s->app, &info);

    bm_json_out *o = begin(s, "status");
    bm_json_key(o, "engine");
    bm_json_begin_object(o);
    key_bool(o, "running", st->engine_running);
    key_str(o, "backend", st->backend);
    key_bool(o, "realtime", st->realtime);
    key_uint(o, "sample_rate", st->sample_rate);
    key_uint(o, "block_frames", st->block_frames);
    key_uint(o, "frames", st->engine.frames);
    key_uint(o, "xruns", st->audio.xruns);
    key_float(o, "load", st->engine.load);
    key_float(o, "load_peak", st->engine.load_peak);
    bm_json_end_object(o);

    bm_json_key(o, "devices");
    bm_json_begin_array(o);
    for (uint32_t i = 0; i < st->audio.n_devices && i < info.n_devices; i++) {
        const bm_audio_device_stats *d = &st->audio.dev[i];
        bm_json_begin_object(o);
        key_str(o, "id", info.device_ids[i]);
        key_bool(o, "present", d->present);
        bm_json_key(o, "drift_ppm");
        bm_json_put_float(o, (float)d->drift_ppm);
        key_uint(o, "resyncs", d->resyncs);
        key_uint(o, "buffer", d->buffer_frames);
        bm_json_end_object(o);
    }
    bm_json_end_array(o);

    bm_json_key(o, "rec");
    bm_json_begin_object(o);
    key_bool(o, "active", st->rec.active);
    key_uint(o, "frames", st->rec.frames_written);
    key_uint(o, "bytes", st->rec.bytes_written);
    key_uint(o, "dropped_blocks", st->rec.dropped_blocks);
    key_uint(o, "dropped_frames", st->rec.dropped_frames);
    key_float(o, "ring_fill", st->rec.ring_fill);
    key_float(o, "ring_fill_peak", st->rec.ring_fill_peak);
    key_str(o, "error", st->rec.error == BM_OK ? NULL : bm_err_code(st->rec.error));
    key_uint(o, "armed_channels", st->armed_channels);
    bm_json_end_object(o);

    bm_json_key(o, "disk");
    bm_json_begin_object(o);
    key_bool(o, "known", st->disk_known);
    key_uint(o, "free_bytes", st->disk_free_bytes);
    bm_json_key(o, "seconds_left");
    if (st->disk_seconds_left >= 0.0)
        bm_json_put_num(o, floor(st->disk_seconds_left * 10.0) / 10.0);
    else
        bm_json_put_null(o);
    bm_json_end_object(o);

    bm_json_key(o, "play");
    bm_json_begin_object(o);
    key_uint(o, "underruns", st->play.underruns);
    key_float(o, "ring_fill", st->play.ring_fill);
    key_uint(o, "underrun_frames", st->play.underrun_frames);
    key_uint(o, "read_errors", st->play.read_errors);
    bm_json_end_object(o);

    bm_json_key(o, "queues");
    bm_json_begin_object(o);
    key_uint(o, "commands_dropped", st->engine.ctl_dropped);
    key_uint(o, "events_dropped", st->engine.evt_dropped);
    key_uint(o, "automation_dropped", st->automation_dropped);
    bm_json_end_object(o);
    bm_json_end_object(o);
}

/* ------------------------------------------------------------------------
 * sessions, takes, notice
 * --------------------------------------------------------------------- */

void bm_msg_sessions(bm_server *s)
{
    char root[BM_PATH_LEN];
    bm_app_get_sessions_root(s->app, root, sizeof root);
    int n = bm_session_list(root, NULL, 0);
    bm_session_entry *list = n > 0 ? calloc((size_t)n, sizeof *list) : NULL;
    int got = list ? bm_session_list(root, list, n) : 0;
    if (got > n) got = n;   /* one more appeared meanwhile */

    bm_json_out *o = begin(s, "sessions");
    key_str(o, "root", root);
    bm_json_key(o, "sessions");
    bm_json_begin_array(o);
    for (int i = 0; i < got; i++) {
        bm_json_begin_object(o);
        key_str(o, "name", list[i].name);
        key_str(o, "dir", list[i].dir);
        key_int(o, "mtime_ms", list[i].mtime_ms);
        bm_json_end_object(o);
    }
    bm_json_end_array(o);
    bm_json_end_object(o);
    free(list);
}

void bm_msg_dirs(bm_server *s, const bm_dirs *d)
{
    char home[BM_PATH_LEN], root[BM_PATH_LEN], parent[BM_PATH_LEN];
    if (bm_fs_home(home, sizeof home) != BM_OK) home[0] = '\0';
    bm_app_get_sessions_root(s->app, root, sizeof root);
    /* d->path is normalised: the parent is all before its last slash. */
    bm_strlcpy(parent, d->path, sizeof parent);
    char *slash = strrchr(parent, '/');
    const bool top = !strcmp(d->path, "/") || !slash;
    if (slash) slash[slash == parent] = '\0';   /* "/home" -> "/" */

    bm_json_out *o = begin(s, "dirs");
    key_str(o, "path", d->path);
    bm_json_key(o, "parent");
    if (top) bm_json_put_null(o);
    else bm_json_put_str(o, parent);
    key_str(o, "home", home);
    key_str(o, "root", root);
    bm_json_key(o, "dirs");
    bm_json_begin_array(o);
    for (size_t i = 0; i < d->n; i++) {
        bm_json_begin_object(o);
        key_str(o, "name", d->e[i].name);
        key_bool(o, "session", d->e[i].session);
        bm_json_end_object(o);
    }
    bm_json_end_array(o);
    key_bool(o, "more", d->more);
    bm_json_end_object(o);
}

void bm_msg_takes(bm_server *s)
{
    bm_app_get_model(s->app, s->model);
    const char *dir = s->model->session_dir;
    int n = dir[0] ? bm_session_list_takes(dir, NULL, 0) : 0;
    bm_take_entry *list = n > 0 ? calloc((size_t)n, sizeof *list) : NULL;
    int got = list ? bm_session_list_takes(dir, list, n) : 0;
    if (got > n) got = n;

    /* Where each take lies on the session timeline (bm_transport.h). */
    bm_frames_t *starts = got > 0 ? calloc((size_t)got, sizeof *starts) : NULL;
    if (starts) bm_timeline_layout(list, got, s->model->settings.sample_rate, starts);

    bm_json_out *o = begin(s, "takes");
    bm_json_key(o, "takes");
    bm_json_begin_array(o);
    for (int i = 0; i < got; i++) {
        bm_json_begin_object(o);
        key_uint(o, "take", list[i].number);
        if (list[i].name[0]) key_str(o, "name", list[i].name);
        key_uint(o, "pos", starts ? starts[i] : 0);
        key_int(o, "start_ms", list[i].start_unix_ms);
        key_uint(o, "length", list[i].length);
        key_uint(o, "sample_rate", list[i].sample_rate);
        key_uint(o, "tracks", list[i].n_tracks);
        key_bool(o, "recording", list[i].recording);
        key_bool(o, "recovered", list[i].recovered);
        bm_json_end_object(o);
    }
    bm_json_end_array(o);
    bm_json_end_object(o);
    free(list);
    free(starts);
}

void bm_msg_notice(bm_server *s, uint8_t level, const char *text)
{
    bm_json_out *o = begin(s, "notice");
    key_str(o, "level", level == BM_LOG_ERROR ? "error" : level == BM_LOG_WARN ? "warning" : "info");
    key_str(o, "msg", text);
    bm_json_end_object(o);
}
