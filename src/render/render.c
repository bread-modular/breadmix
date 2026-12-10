/*
 * render.c - a take mixed offline (bm_render.h).
 *
 * The pieces are playback's and the mixer's own: bm_take_files_open finds
 * the files, bm_playback_fade_cuts / _fade_tail shape them, bm_replay_log
 * reads the automation, and a bm_mixer of this renderer's own mixes.  What
 * is done here is what the engine does between them (src/engine/engine.c):
 * which value each parameter has (the lane mutes, the take's edits, the
 * log, the model's controls: rt_auto there, `fixed` and the initial values
 * here), and handing each replayed change to the mixer stamped with its
 * own sample.
 *
 * The mixer's timeline.  The mixer is started at its frame 0 with every
 * strip configured and set to the values of the take at frame P (the place
 * the render starts from, at or before `from`), and run on silence until
 * every strip has faded in and every gain stands still: `base_mix` frames.
 * From there, take frame t is mixer frame t - P + base_mix.
 *
 * Why P.  A gain moves on a ramp of up to BM_MIX_RAMP_MS after each change,
 * and a change during a ramp starts from where the gain is.  So the gains
 * at `from` depend on the changes before it, but only on those of the last
 * ramp's length before a moment at which nothing moved: there the gains
 * are exactly the values of the parameters.  P is the last such moment
 * before `from` (frame 0, where the whole take starts from rest, is one);
 * from P to `from` the mixer runs without audio (its state does not depend
 * on the signal), so that `from` has the gains the whole render has there.
 *
 * Insert effects.  The model's effects are made here (create, prepare for
 * the take's rate and BM_RENDER_BLOCK, the model's values, reset), put
 * into the mixer after the strips' configuration, as bm_app does, and
 * destroyed with it.  An effect remembers its input, so when there are any
 * the search for P begins BM_RENDER_FX_PREROLL_MS before `from` and the
 * mixer runs from P with the take's audio (not on silence): from frame 0
 * that is the whole render's state exactly.
 */
#include "breadmix/bm_render.h"

#include "breadmix/bm_edits.h"
#include "breadmix/bm_fx.h"
#include "breadmix/bm_mixer.h"
#include "breadmix/bm_playback.h"
#include "breadmix/bm_platform.h"
#include "breadmix/bm_take_mix.h"
#include "breadmix/bm_util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* One bit and one value per automatable parameter of a strip, as rt_auto in
 * engine.c: AUTO_SEND + k is the send to bus slot k, the others their
 * bm_param. */
#define AUTO_PARAMS 16
#define AUTO_SEND   8

#define STATE_MAX      2048            /* parameters in the log's state */
#define TIMED_LIMIT    (BM_MIX_MAX_TIMED / 2u)
#define SETTLE_BLOCKS  64u             /* a mixer settles in 20 ms; this is plenty */

typedef struct strip_vals {
    float v[AUTO_PARAMS];
} strip_vals;

struct bm_render {
    uint32_t    rate;
    uint8_t     target;
    int         target_slot;           /* BM_RENDER_TRACK */
    bm_frames_t from, to, pos, take_len;
    int         error;                 /* once a read failed */

    bm_take_files tf;
    int         slot_of[BM_MAX_TRACKS];          /* per file: the track slot, or -1 */
    bm_span    *cut[BM_MAX_TRACKS];              /* per file */
    int         n_cuts[BM_MAX_TRACKS];
    uint32_t    tail, cut_fade;

    bm_replay_log *log;                /* NULL: no automation */
    bm_mixer   *mx;
    bm_frames_t base_take, base_mix;   /* the timelines, see the head */
    uint64_t    meter_frames;

    /* the model's strips by slot */
    uint32_t    track_id[BM_MAX_TRACKS];         /* 0 = no track in the slot */
    uint8_t     track_ch[BM_MAX_TRACKS];
    uint32_t    bus_id[BM_MAX_BUSES];
    bool        bus_group[BM_MAX_BUSES];         /* the slot is a group */
    uint8_t     bus_ch[BM_MAX_BUSES];            /* its width: 1 or 2 */
    bool        bus_direct[BM_MAX_BUSES];        /* the master is not among its outputs: not in it */
    int         track_group[BM_MAX_TRACKS];      /* the bus slot of its group, or -1 */
    /* parameters the log does not reach: muted lanes, edits, a stem's */
    uint16_t    fixed_track[BM_MAX_TRACKS], fixed_bus[BM_MAX_BUSES], fixed_master;

    bm_processor *fx[BM_INSERT_CAPACITY];          /* the insert effects in the mixer */
    uint32_t    n_fx;

    bm_sample_t *audio;                /* tf.n_chans x BM_RENDER_BLOCK */
    bm_sample_t out[2][BM_RENDER_BLOCK];
    bm_mix_io   io;
    bm_meter_snapshot snap;            /* the mixer's meters go here, unread */
};

/* ------------------------------------------------------------------------
 * Strips and parameters
 * --------------------------------------------------------------------- */

static int auto_index(bm_param p, uint32_t bus_slot)
{
    return p == BM_PARAM_SEND ? AUTO_SEND + (int)bus_slot : (int)p;
}

static int track_slot(const bm_render *r, uint32_t id)
{
    if (id == 0) return -1;
    for (int s = 0; s < BM_MAX_TRACKS; s++)
        if (r->track_id[s] == id) return s;
    return -1;
}

static int bus_slot(const bm_render *r, uint32_t id)
{
    if (id == 0) return -1;
    for (int k = 0; k < BM_MAX_BUSES; k++)
        if (r->bus_id[k] == id) return k;
    return -1;
}

static uint16_t *fixed_of(bm_render *r, bm_strip_kind kind, int slot)
{
    switch (kind) {
    case BM_STRIP_TRACK:  return &r->fixed_track[slot];
    case BM_STRIP_BUS:    return &r->fixed_bus[slot];
    default:              return &r->fixed_master;
    }
}

/*
 * A parameter named by ids (a log record, an edit, a lane) as a strip slot
 * and the index of the parameter; false when it has no strip to go to
 * (removed since), or is not one that is automated.  The same rules as
 * playback's event_to_msg_locked.
 */
static bool locate(const bm_render *r, uint8_t kind, uint32_t strip_id, uint8_t param,
                   uint32_t bus_id, int *slot, int *bus, int *idx)
{
    const bm_param p = (bm_param)param;
    if (!bm_param_is_automatable(p) || !bm_param_applies((bm_strip_kind)kind, p)) return false;
    *slot = 0;
    *bus = 0;
    if (kind == BM_STRIP_TRACK) {
        if ((*slot = track_slot(r, strip_id)) < 0) return false;
        if (p == BM_PARAM_SEND && (*bus = bus_slot(r, bus_id)) < 0) return false;
    } else if (kind == BM_STRIP_BUS) {
        if ((*slot = bus_slot(r, strip_id)) < 0) return false;
    } else if (kind != BM_STRIP_MASTER) {
        return false;
    }
    *idx = auto_index(p, (uint32_t)*bus);
    return true;
}

/* A record of the log as a message for the mixer, unless the parameter is
 * not the log's to set. */
static bool event_msg(bm_render *r, const bm_auto_event *ev, bm_ctl_msg *m)
{
    if (!(ev->value == ev->value)) return false;                  /* NaN */
    int slot, bus, idx;
    if (!locate(r, ev->strip_kind, ev->strip_id, ev->param, ev->bus_id, &slot, &bus, &idx))
        return false;
    if (*fixed_of(r, (bm_strip_kind)ev->strip_kind, slot) & (1u << idx)) return false;
    *m = bm_ctl_param((bm_strip_kind)ev->strip_kind, (uint16_t)slot, (bm_param)ev->param,
                      (uint8_t)bus, ev->value, BM_ORIGIN_AUTOMATION);
    m->frame = ev->frame;
    return true;
}

/* ------------------------------------------------------------------------
 * Mixing
 * --------------------------------------------------------------------- */

static bm_frames_t mix_frame(const bm_render *r, bm_frames_t take_frame)
{
    return take_frame - r->base_take + r->base_mix;
}

/* Reads and shapes the audio of [t, t + n) into r->audio and points the
 * mixer's sources at it.  BM_OK or the error of a read. */
static int load_audio(bm_render *r, bm_frames_t t, uint32_t n)
{
    uint32_t base = 0;
    for (uint32_t f = 0; f < r->tf.n; f++) {
        const bm_take_file *tf = &r->tf.file[f];
        bm_sample_t *chans[BM_MAX_TRACK_CHANNELS] = { 0 };
        for (uint32_t c = 0; c < tf->channels; c++)
            chans[c] = r->audio + (size_t)(base + c) * BM_RENDER_BLOCK;
        base += tf->channels;
        const int slot = r->slot_of[f];
        if (slot < 0) continue;
        int64_t got = t < tf->frames ? bm_rf64_read(tf->r, t, chans, n) : 0;
        if (got < 0) return BM_ERR_IO;
        for (uint32_t c = 0; c < tf->channels; c++) {
            if ((uint32_t)got < n)
                memset(chans[c] + got, 0, (size_t)(n - (uint32_t)got) * sizeof(bm_sample_t));
            bm_playback_fade_cuts(chans[c], t, n, r->cut[f], r->n_cuts[f], r->cut_fade);
            bm_playback_fade_tail(chans[c], t, n, r->take_len, r->tail);
            r->io.track_in[slot][c] = chans[c];
        }
    }
    return BM_OK;
}

/*
 * Mixes up to `n` frames from r->pos on: the changes of the log that fall
 * into them, each on its sample, and the audio (or silence, without `dst`).
 * Fewer frames when more changes than the mixer can hold fall into them.
 * Returns the frames done or a negative bm_err.
 */
static int64_t mix_block(bm_render *r, uint32_t n, float *dst)
{
    const bm_frames_t t = r->pos;
    uint32_t queued = 0;
    while (r->log) {
        bm_auto_event ev;
        const int rc = bm_replay_log_peek(r->log, &ev);
        if (rc == BM_ERR_NOT_FOUND) break;
        if (rc != BM_OK) return rc;
        if (ev.frame >= t + n) break;
        bm_ctl_msg m;
        if (event_msg(r, &ev, &m)) {
            if (queued >= TIMED_LIMIT && ev.frame > t) {
                n = (uint32_t)(ev.frame - t);       /* the rest in the next block */
                break;
            }
            m.frame = mix_frame(r, ev.frame > t ? ev.frame : t);
            bm_mixer_rt_apply(r->mx, &m);
            queued++;
        }
        bm_replay_log_advance(r->log);
    }

    memset(r->io.track_in, 0, sizeof r->io.track_in);
    if (dst) {
        const int rc = load_audio(r, t, n);
        if (rc != BM_OK) return rc;
        memset(r->out, 0, sizeof r->out);
    }
    r->io.frame = mix_frame(r, t);
    r->io.nframes = n;
    r->io.out_left = dst ? r->out[0] : NULL;
    r->io.out_right = dst ? r->out[1] : NULL;
    bm_mixer_rt_process(r->mx, &r->io);
    if (dst)
        for (uint32_t i = 0; i < n; i++) {
            dst[2 * i] = r->out[0][i];
            dst[2 * i + 1] = r->out[1][i];
        }
    /* The meters are not wanted, but they add up until collected. */
    r->meter_frames += n;
    if (r->meter_frames >= r->rate) {
        bm_mixer_rt_collect_meters(r->mx, &r->snap);
        r->meter_frames = 0;
    }
    r->pos = t + n;
    return n;
}

/* ------------------------------------------------------------------------
 * Where the render starts from (see the head of this file)
 * --------------------------------------------------------------------- */

static int find_start(bm_render *r, bm_frames_t from, bm_auto_event *scratch, bm_frames_t *start,
                      bool *exact)
{
    *start = from;
    *exact = true;
    if (from == 0 || !r->log) return BM_OK;
    /* Nothing moves at P when no change came in the last ramp before it,
     * nor at P itself. */
    const bm_frames_t gap = bm_mixer_ramp_frames(r->mx, BM_PARAM_GAIN) + 2u;
    const bm_frames_t window = (bm_frames_t)BM_RENDER_PREROLL_MS * r->rate / 1000u;
    const bm_frames_t s0 = from > window ? from - window : 0;
    const int n = bm_replay_log_seek(r->log, s0, scratch, STATE_MAX, NULL);
    if (n < 0) return n;
    /* What happened at s0 itself is not seen: count it as a change, unless
     * s0 is the take's start, which is at rest by definition. */
    bool have_last = s0 > 0, found = s0 == 0;
    bm_frames_t last = s0, best = 0;
    for (;;) {
        bm_auto_event ev;
        const int rc = bm_replay_log_peek(r->log, &ev);
        if (rc == BM_ERR_NOT_FOUND) break;
        if (rc != BM_OK) return rc;
        if (ev.frame > from) break;
        bm_ctl_msg m;
        if (event_msg(r, &ev, &m) && (!have_last || ev.frame != last)) {
            if (!have_last || ev.frame - 1 >= last + gap) {
                best = ev.frame - 1;
                found = true;
            }
            last = ev.frame;
            have_last = true;
        }
        bm_replay_log_advance(r->log);
    }
    if (!have_last || from >= last + gap) {
        best = from;
        found = true;
    }
    *start = found ? best : s0;
    *exact = found;
    return BM_OK;
}

/* ------------------------------------------------------------------------
 * Open
 * --------------------------------------------------------------------- */

void bm_render_close(bm_render *r)
{
    if (!r) return;
    for (uint32_t f = 0; f < BM_MAX_TRACKS; f++) free(r->cut[f]);
    bm_take_files_close(&r->tf);
    bm_replay_log_close(r->log);
    bm_mixer_destroy(r->mx);
    /* The mixer never gives one back: these are all there are. */
    for (uint32_t i = 0; i < r->n_fx; i++)
        if (r->fx[i]->vt->destroy) r->fx[i]->vt->destroy(r->fx[i]);
    free(r->audio);
    free(r);
}

static bool take_dir_of(char *out, size_t len, const char *session_dir, uint32_t take)
{
    char rel[32];
    snprintf(rel, sizeof rel, "takes/%04u", (unsigned)take);
    return bm_path_join(out, len, session_dir, rel);
}

int bm_render_take_length(const char *session_dir, uint32_t take, bm_frames_t *frames,
                          uint32_t *sample_rate)
{
    char dir[BM_PATH_LEN];
    if (!session_dir || take == 0 || !take_dir_of(dir, sizeof dir, session_dir, take))
        return BM_ERR_INVALID;
    bm_take_files *tf = calloc(1, sizeof *tf);
    if (!tf) return BM_ERR_NOMEM;
    const int rc = bm_take_files_open(tf, dir, 0, NULL);
    if (rc == BM_OK) {
        if (frames) *frames = tf->length;
        if (sample_rate) *sample_rate = tf->sample_rate;
    }
    bm_take_files_close(tf);
    free(tf);
    return rc;
}

/* The values at the render's start, the parameters that are fixed, and a
 * mixer configured with them and at rest.  `scratch`: STATE_MAX events. */
typedef struct values {
    strip_vals track[BM_MAX_TRACKS], bus[BM_MAX_BUSES], master;
    strip_vals edit_track[BM_MAX_TRACKS], edit_bus[BM_MAX_BUSES], edit_master;
    uint16_t   edited_track[BM_MAX_TRACKS], edited_bus[BM_MAX_BUSES], edited_master;
    uint16_t   muted_track[BM_MAX_TRACKS], muted_bus[BM_MAX_BUSES], muted_master;
} values;

static strip_vals *vals_of(values *v, bm_strip_kind kind, int slot)
{
    return kind == BM_STRIP_TRACK ? &v->track[slot] : kind == BM_STRIP_BUS ? &v->bus[slot]
                                                                           : &v->master;
}

static void set_edit(bm_render *r, values *v, uint8_t kind, uint32_t strip_id, uint8_t param,
                     uint32_t bus_id, float value)
{
    int slot, bus, idx;
    if (!(value == value) || !locate(r, kind, strip_id, param, bus_id, &slot, &bus, &idx)) return;
    strip_vals *e = kind == BM_STRIP_TRACK ? &v->edit_track[slot]
                    : kind == BM_STRIP_BUS ? &v->edit_bus[slot] : &v->edit_master;
    uint16_t *m = kind == BM_STRIP_TRACK ? &v->edited_track[slot]
                  : kind == BM_STRIP_BUS ? &v->edited_bus[slot] : &v->edited_master;
    e->v[idx] = bm_param_clamp((bm_param)param, value);
    *m |= (uint16_t)(1u << idx);
}

static void set_muted(bm_render *r, values *v, uint8_t kind, uint32_t strip_id, uint8_t param,
                      uint32_t bus_id)
{
    int slot, bus, idx;
    if (!locate(r, kind, strip_id, param, bus_id, &slot, &bus, &idx)) return;
    uint16_t *m = kind == BM_STRIP_TRACK ? &v->muted_track[slot]
                  : kind == BM_STRIP_BUS ? &v->muted_bus[slot] : &v->muted_master;
    *m |= (uint16_t)(1u << idx);
}

/* The model's values (where the controls stand). */
static void model_values(const bm_model *model, values *v)
{
    for (uint32_t i = 0; i < model->n_tracks; i++) {
        const bm_track_model *t = &model->tracks[i];
        strip_vals *s = &v->track[t->slot];
        s->v[BM_PARAM_GAIN] = t->gain_db;
        s->v[BM_PARAM_PAN] = t->pan;
        s->v[BM_PARAM_MUTE] = t->mute ? 1.0f : 0.0f;
        s->v[BM_PARAM_SOLO] = t->solo ? 1.0f : 0.0f;
        for (uint32_t k = 0; k < BM_MAX_BUSES; k++) s->v[AUTO_SEND + k] = t->sends[k].level_db;
    }
    for (uint32_t i = 0; i < model->n_buses; i++) {
        const bm_bus_model *b = &model->buses[i];
        strip_vals *s = &v->bus[b->slot];
        s->v[BM_PARAM_GAIN] = b->gain_db;
        s->v[BM_PARAM_PAN] = b->pan;
        s->v[BM_PARAM_MUTE] = b->mute ? 1.0f : 0.0f;
        s->v[BM_PARAM_SOLO] = b->solo ? 1.0f : 0.0f;
    }
    v->master.v[BM_PARAM_GAIN] = model->master.gain_db;
    v->master.v[BM_PARAM_MUTE] = model->master.mute ? 1.0f : 0.0f;
}

static void put(bm_render *r, bm_strip_kind kind, uint16_t slot, bm_param p, uint8_t index, float v)
{
    const bm_ctl_msg m = bm_ctl_param(kind, slot, p, index, v, BM_ORIGIN_INTERNAL);
    bm_mixer_rt_apply(r->mx, &m);
}

static void put_strip(bm_render *r, bm_strip_kind kind, uint16_t slot, const strip_vals *s)
{
    put(r, kind, slot, BM_PARAM_GAIN, 0, s->v[BM_PARAM_GAIN]);
    put(r, kind, slot, BM_PARAM_MUTE, 0, s->v[BM_PARAM_MUTE]);
    if (kind == BM_STRIP_MASTER) return;
    put(r, kind, slot, BM_PARAM_PAN, 0, s->v[BM_PARAM_PAN]);
    put(r, kind, slot, BM_PARAM_SOLO, 0, s->v[BM_PARAM_SOLO]);
    if (kind != BM_STRIP_TRACK) return;
    for (uint32_t k = 0; k < BM_MAX_BUSES; k++)
        if (r->bus_id[k] && !r->bus_group[k])
            put(r, kind, slot, BM_PARAM_SEND, (uint8_t)k, s->v[AUTO_SEND + k]);
}

/*
 * The effects of one strip's insert slots into the mixer (its configuration
 * is there already).  A bypassed slot is never heard: nothing is made for
 * it.  An effect that cannot be made fails the render, with a problem text.
 */
static int add_inserts(bm_render *r, const bm_render_spec *spec, bm_strip_kind kind,
                       uint16_t slot, uint32_t channels, uint32_t index,
                       const char *name, bm_render_info *info)
{
    for (uint32_t i = 0; i < BM_MAX_INSERTS; i++) {
        const bm_fx_slot_model *s = bm_model_insert_at(spec->model, kind, index, i);
        if (!s || s->bypass) continue;
        const bm_fx_desc *desc = bm_fx_find(s->type);
        int rc = BM_OK;
        bm_processor *p = NULL;
        if (!desc || desc->n_params > BM_FX_MAX_PARAMS) {
            rc = BM_ERR_UNSUPPORTED;
        } else {
            p = spec->fx_create ? spec->fx_create(spec->fx_user, desc->type) : bm_fx_create(desc->type);
            if (!p || !p->vt || !p->vt->process) rc = p ? BM_ERR_INVALID : BM_ERR_NOMEM;
        }
        if (rc == BM_OK && p->vt->prepare) {
            const bm_proc_setup setup = { r->rate, BM_RENDER_BLOCK, channels };
            rc = p->vt->prepare(p, &setup);
            if (rc > 0) rc = BM_ERR;
        }
        if (rc != BM_OK) {
            if (p && p->vt && p->vt->destroy) p->vt->destroy(p);
            snprintf(info->problem, sizeof info->problem, "insert %u of %s: %s: %s",
                     (unsigned)i + 1, name, s->type,
                     rc == BM_ERR_UNSUPPORTED ? "no such effect" : bm_strerror(rc));
            return rc;
        }
        if (p->vt->set_param)
            for (uint32_t k = 0; k < desc->n_params; k++) p->vt->set_param(p, k, s->params[k]);
        if (p->vt->reset) p->vt->reset(p);
        bm_ctl_msg m = { 0 };
        m.frame = BM_FRAME_NOW;
        m.type = BM_CTL_INSERT_SET;
        m.strip_kind = (uint8_t)kind;
        m.strip = slot;
        m.index = (uint8_t)i;
        m.data.ptr = p;
        if (bm_mixer_rt_apply(r->mx, &m)) {   /* fresh mixer: no old processor */
            if (p->vt->destroy) p->vt->destroy(p);
            snprintf(info->problem, sizeof info->problem, "insert %u of %s: no room", (unsigned)i + 1, name);
            return BM_ERR_FULL;
        }
        r->fx[r->n_fx++] = p;
        /* An external side-chain, as bm_app keys it: the track's slot, or
         * silence when the track is not in the model. */
        if (s->sidechain && bm_fx_sidechain(desc)) {
            const int t = s->key_track ? bm_model_find_track(spec->model, s->key_track) : -1;
            m.type = BM_CTL_INSERT_KEY;
            m.data.ptr = NULL;
            m.value.u = t < 0 ? BM_KEY_SILENT : spec->model->tracks[t].slot;
            (void)bm_mixer_rt_apply(r->mx, &m);
        }
    }
    return BM_OK;
}

/* The insert effects the render hears: for a stem only its track's (the
 * buses and the master are not in a stem). */
static int add_all_inserts(bm_render *r, const bm_render_spec *spec, bm_render_info *info)
{
    const bm_model *model = spec->model;
    int rc = BM_OK;
    for (uint32_t i = 0; rc == BM_OK && i < model->n_tracks; i++) {
        const bm_track_model *t = &model->tracks[i];
        if (spec->target == BM_RENDER_TRACK && (int)t->slot != r->target_slot) continue;
        char name[BM_NAME_LEN + 16];
        snprintf(name, sizeof name, "track \"%s\"", t->name);
        rc = add_inserts(r, spec, BM_STRIP_TRACK, t->slot, t->channels, i, name, info);
    }
    if (spec->target == BM_RENDER_TRACK) return rc;
    for (uint32_t i = 0; rc == BM_OK && i < model->n_buses; i++) {
        const bm_bus_model *b = &model->buses[i];
        char name[BM_NAME_LEN + 16];
        snprintf(name, sizeof name, "bus \"%s\"", b->name);
        rc = add_inserts(r, spec, BM_STRIP_BUS, b->slot, r->bus_ch[b->slot], i, name, info);
    }
    if (rc == BM_OK) rc = add_inserts(r, spec, BM_STRIP_MASTER, 0, 2, 0,
                                      "the master", info);
    return rc;
}

/* Whether any strip the render hears has an effect that is not bypassed. */
static bool hears_inserts(const bm_render *r, const bm_render_spec *spec)
{
    const bm_model *model = spec->model;
    for (uint32_t i = 0; i < model->n_tracks; i++) {
        if (spec->target == BM_RENDER_TRACK && (int)model->tracks[i].slot != r->target_slot)
            continue;
        for (uint32_t k = 0; k < BM_MAX_INSERTS; k++) {
            const bm_fx_slot_model *s = bm_model_insert_at(model, BM_STRIP_TRACK, i, k);
            if (s && !s->bypass) return true;
        }
    }
    if (spec->target == BM_RENDER_TRACK) return false;
    for (uint32_t i = 0; i < model->n_buses; i++)
        for (uint32_t k = 0; k < BM_MAX_INSERTS; k++) {
            const bm_fx_slot_model *s = bm_model_insert_at(model, BM_STRIP_BUS, i, k);
            if (s && !s->bypass) return true;
        }
    for (uint32_t k = 0; k < BM_MAX_INSERTS; k++) {
        const bm_fx_slot_model *s = bm_model_insert_at(model, BM_STRIP_MASTER, 0, k);
        if (s && !s->bypass) return true;
    }
    return false;
}

static int prepare(bm_render *r, const bm_render_spec *spec, const char *dir,
                   bm_render_info *info, bm_auto_event *scratch)
{
    const bm_model *model = spec->model;
    values *v = calloc(1, sizeof *v);
    if (!v) return BM_ERR_NOMEM;
    model_values(model, v);

    /* The edits and the lane mutes, when the take is heard with them. */
    if (spec->automation) {
        if (spec->take_mix && spec->take_mix->take == spec->take) {
            for (uint32_t i = 0; i < spec->take_mix->n && i < BM_TAKE_VALUES_MAX; i++) {
                const bm_take_value *tv = &spec->take_mix->v[i];
                if (tv->source == BM_TAKE_EDITED)
                    set_edit(r, v, tv->strip_kind, tv->strip_id, tv->param, tv->bus_id, tv->value);
            }
        } else {
            bm_take_mix *mix = malloc(sizeof *mix);
            if (!mix) {
                free(v);
                return BM_ERR_NOMEM;
            }
            info->mix_error = bm_take_mix_load(dir, mix);
            for (uint32_t i = 0; info->mix_error == BM_OK && i < mix->n; i++) {
                const bm_mix_edit *e = &mix->edit[i];
                set_edit(r, v, e->strip_kind, e->strip_id, e->param, e->bus_id, e->value);
            }
            free(mix);
        }
        for (uint32_t i = 0; spec->muted && i < spec->n_muted; i++)
            set_muted(r, v, spec->muted[i].strip_kind, spec->muted[i].strip_id,
                      spec->muted[i].param, spec->muted[i].bus_id);
    }

    /* What the log does not reach.  A muted lane follows its control, an
     * edit holds its value (engine.c: rt_auto_begin, rt_lane_mute). */
    for (int s = 0; s < BM_MAX_TRACKS; s++) {
        r->fixed_track[s] = v->muted_track[s] | v->edited_track[s];
        for (int i = 0; i < AUTO_PARAMS; i++)
            if ((v->edited_track[s] & ~v->muted_track[s]) & (1u << i)) v->track[s].v[i] = v->edit_track[s].v[i];
    }
    for (int k = 0; k < BM_MAX_BUSES; k++) {
        r->fixed_bus[k] = v->muted_bus[k] | v->edited_bus[k];
        for (int i = 0; i < AUTO_PARAMS; i++)
            if ((v->edited_bus[k] & ~v->muted_bus[k]) & (1u << i)) v->bus[k].v[i] = v->edit_bus[k].v[i];
    }
    r->fixed_master = v->muted_master | v->edited_master;
    for (int i = 0; i < AUTO_PARAMS; i++)
        if ((v->edited_master & ~v->muted_master) & (1u << i)) v->master.v[i] = v->edit_master.v[i];

    /* A stem: the track's own output, not through the buses nor the master
     * (their solos still count).  A track in a group reaches the master
     * through it: its group passes it untouched (unity, centre, not muted;
     * a soloed group still solos it). */
    if (spec->target == BM_RENDER_TRACK) {
        const int own = r->target_slot >= 0 ? r->track_group[r->target_slot] : -1;
        for (int k = 0; k < BM_MAX_BUSES; k++) {
            r->fixed_bus[k] |= 1u << BM_PARAM_GAIN;
            v->bus[k].v[BM_PARAM_GAIN] = k == own ? 0.0f : BM_GAIN_MIN_DB;
        }
        if (own >= 0) {
            r->fixed_bus[own] |= (1u << BM_PARAM_PAN) | (1u << BM_PARAM_MUTE);
            v->bus[own].v[BM_PARAM_PAN] = 0.0f;
            v->bus[own].v[BM_PARAM_MUTE] = 0.0f;
        }
        r->fixed_master |= (1u << BM_PARAM_GAIN) | (1u << BM_PARAM_MUTE);
        v->master.v[BM_PARAM_GAIN] = 0.0f;
        v->master.v[BM_PARAM_MUTE] = 0.0f;
    }

    bm_mixer_config mc = { r->rate, BM_RENDER_BLOCK };
    r->mx = bm_mixer_create(&mc);
    if (!r->mx) {
        free(v);
        return BM_ERR_NOMEM;
    }

    /* Where to start from, and the take's values there.  With effects
     * that far earlier, so that they have heard what comes before. */
    const bool fx = hears_inserts(r, spec);
    const bm_frames_t fx_pre = fx ? (bm_frames_t)BM_RENDER_FX_PREROLL_MS * r->rate / 1000u : 0;
    bm_frames_t start;
    bool exact;
    int rc = find_start(r, r->from > fx_pre ? r->from - fx_pre : 0, scratch, &start, &exact);
    if (rc == BM_OK && r->log) {
        const int n = bm_replay_log_seek(r->log, start, scratch, STATE_MAX, NULL);
        if (n < 0) rc = n;
        for (int i = 0; i < n; i++) {
            bm_ctl_msg m;
            if (!event_msg(r, &scratch[i], &m)) continue;
            const int idx = auto_index((bm_param)m.param, m.index);
            vals_of(v, (bm_strip_kind)m.strip_kind, m.strip)->v[idx] = m.value.f;
        }
    }
    if (rc != BM_OK) {
        free(v);
        return rc;
    }
    info->exact_start = exact && (!fx || start == 0);
    info->preroll_frames = r->from - start;

    /* The strips, as bm_app sends them: configuration, then the values. */
    for (uint32_t k = 0; k < BM_MAX_BUSES; k++) {
        if (!r->bus_id[k]) continue;
        bm_ctl_msg m = { 0 };
        m.frame = BM_FRAME_NOW;
        m.type = BM_CTL_BUS_CONFIG;
        m.strip_kind = BM_STRIP_BUS;
        m.strip = (uint16_t)k;
        m.value.u = r->bus_group[k] ? BM_BUS_CONFIG_GROUP : BM_BUS_CONFIG_BUS;
        m.aux = r->bus_ch[k];
        bm_mixer_rt_apply(r->mx, &m);
        /* A bus that plays to direct outs only is not in the master, and
         * the render has no such outputs: it is not in the file either. */
        if (r->bus_direct[k]) {
            m.type = BM_CTL_BUS_OUTPUT;
            m.index = BM_OUT_MASTER;
            m.value.u = 0;
            m.aux = 0;
            bm_mixer_rt_apply(r->mx, &m);
            m.index = 0;
        }
    }
    for (uint32_t s = 0; s < BM_MAX_TRACKS; s++) {
        if (!r->track_id[s]) continue;
        bm_ctl_msg m = { 0 };
        m.frame = BM_FRAME_NOW;
        m.type = BM_CTL_TRACK_CONFIG;
        m.strip_kind = BM_STRIP_TRACK;
        m.strip = (uint16_t)s;
        m.value.u = r->track_ch[s];
        m.aux = BM_NO_INPUT | (BM_NO_INPUT << 16);
        bm_mixer_rt_apply(r->mx, &m);
    }
    rc = add_all_inserts(r, spec, info);
    if (rc != BM_OK) {
        free(v);
        return rc;
    }
    info->n_inserts = r->n_fx;
    for (uint32_t i = 0; i < model->n_tracks; i++) {
        const bm_track_model *t = &model->tracks[i];
        const bool to_master = spec->target == BM_RENDER_TRACK ? (int)t->slot == r->target_slot
                                                               : t->to_master;
        put(r, BM_STRIP_TRACK, t->slot, BM_PARAM_TRIM, 0, t->trim_db);
        put(r, BM_STRIP_TRACK, t->slot, BM_PARAM_TO_MASTER, 0, to_master ? 1.0f : 0.0f);
        for (uint32_t k = 0; k < BM_MAX_BUSES; k++)
            if (r->bus_id[k] && !r->bus_group[k])
                put(r, BM_STRIP_TRACK, t->slot, BM_PARAM_SEND_PRE, (uint8_t)k,
                    t->sends[k].pre_fader ? 1.0f : 0.0f);
        bm_ctl_msg out = { 0 };
        out.frame = BM_FRAME_NOW;
        out.type = BM_CTL_TRACK_OUTPUT;
        out.strip_kind = BM_STRIP_TRACK;
        out.strip = t->slot;
        out.value.u = r->track_group[t->slot] >= 0 ? (uint32_t)r->track_group[t->slot] : BM_NO_GROUP;
        bm_mixer_rt_apply(r->mx, &out);
        put_strip(r, BM_STRIP_TRACK, t->slot, &v->track[t->slot]);
    }
    for (uint32_t k = 0; k < BM_MAX_BUSES; k++)
        if (r->bus_id[k]) put_strip(r, BM_STRIP_BUS, (uint16_t)k, &v->bus[k]);
    put_strip(r, BM_STRIP_MASTER, 0, &v->master);
    free(v);

    /* Until every strip has faded in and stands still. */
    r->pos = 0;
    r->base_take = 0;
    r->base_mix = 0;
    bm_replay_log *log = r->log;
    r->log = NULL;
    for (uint32_t b = 0; b < SETTLE_BLOCKS; b++) {
        (void)mix_block(r, BM_RENDER_BLOCK, NULL);
        if (bm_mixer_rt_settled(r->mx)) break;
    }
    r->log = log;
    r->base_mix = r->pos;
    r->base_take = start;
    r->pos = start;
    if (!bm_mixer_rt_settled(r->mx)) return BM_ERR;      /* cannot be */

    /* From the start to `from`: without the audio, unless effects are to
     * hear it.  The log is right behind `start` (the seek above). */
    float *heard = fx && r->pos < r->from ? malloc(2u * BM_RENDER_BLOCK * sizeof *heard) : NULL;
    if (fx && r->pos < r->from && !heard) return BM_ERR_NOMEM;
    while (r->pos < r->from) {
        const bm_frames_t left = r->from - r->pos;
        const int64_t got = mix_block(r, left < BM_RENDER_BLOCK ? (uint32_t)left : BM_RENDER_BLOCK,
                                      heard);
        if (got < 0) {
            free(heard);
            return (int)got;
        }
    }
    free(heard);
    return BM_OK;
}

int bm_render_open(bm_render **out, const bm_render_spec *spec, bm_render_info *info_out)
{
    bm_render_info info;
    memset(&info, 0, sizeof info);
    info.channels = 2;
    if (info_out) *info_out = info;
    if (!out) return BM_ERR_INVALID;
    *out = NULL;
    char dir[BM_PATH_LEN];
    if (!spec || !spec->session_dir || !spec->model || spec->take == 0 ||
        (spec->target != BM_RENDER_MASTER && spec->target != BM_RENDER_TRACK) ||
        spec->model->n_tracks > BM_MAX_TRACKS || spec->model->n_buses > BM_MAX_BUSES ||
        !take_dir_of(dir, sizeof dir, spec->session_dir, spec->take))
        return BM_ERR_INVALID;

    bm_render *r = calloc(1, sizeof *r);
    if (!r) return BM_ERR_NOMEM;
    r->target = spec->target;
    r->target_slot = -1;

    bm_take_info ti;
    int rc = bm_take_files_open(&r->tf, dir, 0, &ti);
    info.sample_rate = ti.sample_rate;
    info.take_length = ti.length;
    info.n_tracks = ti.n_tracks;
    info.n_unreadable = ti.n_unreadable;
    info.n_short = ti.n_short;
    memcpy(info.problem, ti.problem, sizeof info.problem);
    if (rc == BM_OK) {
        r->rate = r->tf.sample_rate;
        r->take_len = r->tf.length;
        r->from = spec->from;
        r->to = spec->to == BM_FRAME_NOW ? r->take_len : spec->to;
        if (r->from >= r->to || r->to > r->take_len) rc = BM_ERR_INVALID;
        else info.frames = r->to - r->from;
        r->tail = bm_playback_tail_frames(r->rate);
        r->cut_fade = bm_playback_cut_fade_frames(r->rate);
    }

    /* The model's strips, and the files that play on them (by id and
     * channel count, as match_model_locked in playback.c). */
    const bm_model *model = spec->model;
    for (uint32_t i = 0; rc == BM_OK && i < model->n_tracks; i++) {
        const bm_track_model *t = &model->tracks[i];
        if (t->slot >= BM_MAX_TRACKS || t->id == 0 || r->track_id[t->slot] ||
            (t->channels != 1 && t->channels != 2)) {
            rc = BM_ERR_INVALID;
            break;
        }
        r->track_id[t->slot] = t->id;
        r->track_ch[t->slot] = t->channels;
        if (spec->target == BM_RENDER_TRACK && t->id == spec->track_id) r->target_slot = t->slot;
    }
    for (uint32_t i = 0; rc == BM_OK && i < model->n_buses; i++) {
        const bm_bus_model *b = &model->buses[i];
        if (b->slot >= BM_MAX_BUSES || b->id == 0 || r->bus_id[b->slot]) {
            rc = BM_ERR_INVALID;
            break;
        }
        r->bus_id[b->slot] = b->id;
        r->bus_group[b->slot] = bm_bus_takes_outputs(b->role);
        /* A stem passes its group untouched: stereo, into the master. */
        const bool stem = spec->target == BM_RENDER_TRACK;
        r->bus_ch[b->slot] = !stem && b->channels == 1 ? 1 : 2;
        r->bus_direct[b->slot] = !stem && !bm_bus_to_master(b);
    }
    for (int s = 0; s < BM_MAX_TRACKS; s++) r->track_group[s] = -1;
    for (uint32_t i = 0; rc == BM_OK && i < model->n_tracks; i++) {
        const int g = bm_model_track_group(model, &model->tracks[i]);
        if (g >= 0) r->track_group[model->tracks[i].slot] = model->buses[g].slot;
    }
    bool target_heard = false;
    for (uint32_t f = 0; f < BM_MAX_TRACKS; f++) {
        r->slot_of[f] = -1;
        if (rc != BM_OK || f >= r->tf.n) continue;
        const bm_take_file *tf = &r->tf.file[f];
        const int s = track_slot(r, tf->track_id);
        if (s < 0 || r->track_ch[s] != tf->channels) continue;
        info.n_matched++;
        if (spec->target == BM_RENDER_TRACK && s != r->target_slot) continue;
        r->slot_of[f] = s;
        target_heard = true;
    }
    if (rc == BM_OK && spec->target == BM_RENDER_TRACK && !target_heard) rc = BM_ERR_NOT_FOUND;
    /* A stem reads one file: the others need no descriptor. */
    for (uint32_t f = 0; rc == BM_OK && f < r->tf.n; f++)
        if (r->slot_of[f] < 0) {
            bm_rf64_reader_close(r->tf.file[f].r);
            r->tf.file[f].r = NULL;
        }

    /* The cuts. */
    if (rc == BM_OK) {
        bm_edits edits;
        info.edits_error = bm_edits_load(dir, &edits);
        for (uint32_t f = 0; info.edits_error == BM_OK && f < r->tf.n; f++) {
            if (r->slot_of[f] < 0) continue;
            const int n = bm_edits_spans(&edits, r->tf.file[f].track_id, &r->cut[f]);
            if (n < 0) rc = n;
            else r->n_cuts[f] = n;
        }
        bm_edits_free(&edits);
    }

    /* The automation. */
    if (rc == BM_OK && spec->automation) {
        const int lrc = bm_replay_log_open(&r->log, dir);
        if (lrc != BM_OK) {
            r->log = NULL;
            if (lrc == BM_ERR_NOMEM) rc = lrc;
            else if (lrc != BM_ERR_NOT_FOUND) info.automation_error = lrc;
        }
        info.has_automation = r->log != NULL;
    }

    if (rc == BM_OK) {
        r->audio = calloc((size_t)(r->tf.n_chans ? r->tf.n_chans : 1) * BM_RENDER_BLOCK,
                          sizeof *r->audio);
        if (!r->audio) rc = BM_ERR_NOMEM;
    }
    bm_auto_event *scratch = NULL;
    if (rc == BM_OK) {
        scratch = malloc((size_t)STATE_MAX * sizeof *scratch);
        if (!scratch) rc = BM_ERR_NOMEM;
    }
    if (rc == BM_OK) rc = prepare(r, spec, dir, &info, scratch);
    free(scratch);

    if (rc == BM_OK && spec->strict &&
        (info.n_unreadable || info.n_short || info.edits_error != BM_OK ||
         info.mix_error != BM_OK || info.automation_error != BM_OK))
        rc = BM_ERR_FORMAT;
    /* The pre-roll is not delivered. */
    r->pos = r->from;
    if (info_out) *info_out = info;
    if (rc != BM_OK) {
        bm_render_close(r);
        return rc;
    }
    *out = r;
    return BM_OK;
}

/* ------------------------------------------------------------------------
 * Reading
 * --------------------------------------------------------------------- */

int64_t bm_render_read(bm_render *r, float *dst, uint32_t max_frames)
{
    if (!r || !dst || max_frames == 0) return BM_ERR_INVALID;
    if (r->error) return r->error;
    uint32_t done = 0;
    while (done < max_frames && r->pos < r->to) {
        uint32_t n = max_frames - done;
        if (n > BM_RENDER_BLOCK) n = BM_RENDER_BLOCK;
        if ((bm_frames_t)n > r->to - r->pos) n = (uint32_t)(r->to - r->pos);
        const int64_t got = mix_block(r, n, dst + 2 * (size_t)done);
        if (got < 0) {
            r->error = (int)got;
            return got;
        }
        done += (uint32_t)got;
    }
    return done;
}

bm_frames_t bm_render_position(const bm_render *r)
{
    return r ? r->pos - r->from : 0;
}
