/*
 * test_render_util.h - what the renderer's tests share: a session with a
 * model, a take of known signals (test_playback_util.h) and an automation
 * log made from a list of events that the test keeps, so a log without
 * some of them can be written as well.  Header only; include it after
 * bm_test.h and bm_test_util.h.
 */
#ifndef BM_TEST_RENDER_UTIL_H
#define BM_TEST_RENDER_UTIL_H

#include "test_playback_util.h"

#include "breadmix/bm_edits.h"
#include "breadmix/bm_model.h"
#include "breadmix/bm_render.h"
#include "breadmix/bm_take_mix.h"

#include <math.h>

#define RT_RATE 48000u
#define RT_KEY  48000u                /* a key frame group every second */

/* One automatable parameter, by ids, as the log names it. */
typedef struct rt_param {
    uint8_t  kind, param;
    uint32_t id, bus_id;
} rt_param;

typedef struct rt_ev {
    bm_frames_t frame;
    int         p;                    /* index into rt_fixture.params */
    float       v;
} rt_ev;

typedef struct rt_fixture {
    char        root[BM_PATH_LEN];    /* the session directory */
    char        take_dir[BM_PATH_LEN];
    bm_model   *model;                /* the controls: differ from the take's start */
    pbt_track   tracks[BM_MAX_TRACKS];
    uint32_t    n_tracks;
    bm_frames_t len;
    rt_param    params[512];
    float       initial[512];         /* every parameter at frame 0 */
    int         n_params;
    rt_ev      *ev;
    uint32_t    n_ev;
} rt_fixture;

static inline int rt_param_add(rt_fixture *f, uint8_t kind, uint32_t id, uint8_t param,
                               uint32_t bus_id, float initial)
{
    const int i = f->n_params++;
    f->params[i] = (rt_param){ kind, param, id, bus_id };
    f->initial[i] = initial;
    return i;
}

static inline int rt_param_find(const rt_fixture *f, uint8_t kind, uint32_t id, uint8_t param,
                                uint32_t bus_id)
{
    for (int i = 0; i < f->n_params; i++)
        if (f->params[i].kind == kind && f->params[i].id == id && f->params[i].param == param &&
            f->params[i].bus_id == bus_id)
            return i;
    return -1;
}

/*
 * A session in a new directory under `tag`: `n_tracks` tracks (every third
 * one stereo), the model's two buses, a take 0001 of `len` frames with the
 * signals of pbt_sample, and the list of every automatable parameter with
 * a value at the take's start.  The model's own values are other ones.
 */
static inline bool rt_fixture_make(rt_fixture *f, const char *tag, uint32_t n_tracks,
                                   bm_frames_t len)
{
    memset(f, 0, sizeof *f);
    f->model = calloc(1, sizeof *f->model);
    if (!f->model || !bm_test_tmpdir(f->root, sizeof f->root, tag) ||
        !bm_path_join(f->take_dir, sizeof f->take_dir, f->root, "takes/0001"))
        return false;
    bm_model *m = f->model;
    bm_model_init(m);
    bm_strlcpy(m->session_dir, f->root, sizeof m->session_dir);
    for (uint32_t t = 0; t < n_tracks; t++) {
        const uint8_t ch = t % 3 == 2 ? 2 : 1;
        const int i = bm_model_add_track(m, NULL, ch, NULL);
        if (i < 0) return false;
        bm_track_model *tm = &m->tracks[i];
        tm->gain_db = -3.0f - (float)(t % 4);
        tm->pan = ((float)(t % 5) - 2.0f) * 0.3f;
        tm->sends[0].level_db = t % 2 ? -12.0f : BM_GAIN_MIN_DB;
        tm->sends[1].level_db = t % 3 == 0 ? -18.0f : BM_GAIN_MIN_DB;
        tm->sends[1].pre_fader = t == 0;
        f->tracks[t] = (pbt_track){ tm->id, ch };
    }
    f->n_tracks = n_tracks;
    m->buses[0].gain_db = -2.0f;
    m->buses[1].gain_db = -4.0f;
    m->buses[1].pan = 0.3f;
    m->master.gain_db = -1.0f;
    f->len = len;
    if (!pbt_make_take(f->take_dir, 1, f->tracks, n_tracks, len, RT_RATE, 24, 1796259301000ll))
        return false;

    for (uint32_t t = 0; t < n_tracks; t++) {
        const uint32_t id = m->tracks[t].id;
        rt_param_add(f, BM_STRIP_TRACK, id, BM_PARAM_GAIN, 0, -6.0f - (float)(t % 3) * 2.0f);
        rt_param_add(f, BM_STRIP_TRACK, id, BM_PARAM_PAN, 0, ((float)(t % 3) - 1.0f) * 0.4f);
        rt_param_add(f, BM_STRIP_TRACK, id, BM_PARAM_MUTE, 0, 0.0f);
        rt_param_add(f, BM_STRIP_TRACK, id, BM_PARAM_SOLO, 0, 0.0f);
        for (uint32_t k = 0; k < m->n_buses; k++)
            rt_param_add(f, BM_STRIP_TRACK, id, BM_PARAM_SEND, m->buses[k].id,
                         (t + k) % 2 ? -14.0f : BM_GAIN_MIN_DB);
    }
    for (uint32_t k = 0; k < m->n_buses; k++) {
        const uint32_t id = m->buses[k].id;
        rt_param_add(f, BM_STRIP_BUS, id, BM_PARAM_GAIN, 0, -3.0f);
        rt_param_add(f, BM_STRIP_BUS, id, BM_PARAM_PAN, 0, k ? 0.5f : -0.5f);
        rt_param_add(f, BM_STRIP_BUS, id, BM_PARAM_MUTE, 0, 0.0f);
        rt_param_add(f, BM_STRIP_BUS, id, BM_PARAM_SOLO, 0, 0.0f);
    }
    rt_param_add(f, BM_STRIP_MASTER, 0, BM_PARAM_GAIN, 0, -2.0f);
    rt_param_add(f, BM_STRIP_MASTER, 0, BM_PARAM_MUTE, 0, 0.0f);
    f->ev = calloc(1u << 20, sizeof *f->ev);
    return f->ev != NULL;
}

static inline void rt_fixture_free(rt_fixture *f)
{
    if (f->root[0]) bm_test_rmtree(f->root);
    free(f->model);
    free(f->ev);
    memset(f, 0, sizeof *f);
}

static inline float rt_random_value(pbt_rng *rng, uint8_t param)
{
    if (param == BM_PARAM_GAIN || param == BM_PARAM_SEND)
        return pbt_below(rng, 10) == 0 ? BM_GAIN_MIN_DB : -30.0f + (float)pbt_below(rng, 70) * 0.5f;
    if (param == BM_PARAM_PAN) return (float)pbt_below(rng, 201) / 100.0f - 1.0f;
    return pbt_below(rng, 4) == 0 ? 1.0f : 0.0f;
}

/*
 * Random changes from `start` to `end`: one every 1 to `max_gap` frames,
 * mostly faders; mutes, solos and the master less often.  Solos are taken
 * back soon, so the mix is not silent for long.  `only` >= 0: changes of
 * that parameter alone.
 */
static inline void rt_random_events(rt_fixture *f, uint64_t seed, bm_frames_t start, bm_frames_t end,
                                    uint32_t max_gap, int only)
{
    pbt_rng rng = { seed };
    int soloed = -1;
    for (bm_frames_t at = start + pbt_below(&rng, max_gap); at < end && f->n_ev < (1u << 20);
         at += 1 + pbt_below(&rng, max_gap)) {
        int p = only;
        if (p < 0) {
            p = (int)pbt_below(&rng, (uint64_t)f->n_params);
            const uint8_t prm = f->params[p].param;
            if ((prm == BM_PARAM_SOLO || prm == BM_PARAM_MUTE || f->params[p].kind == BM_STRIP_MASTER) &&
                pbt_below(&rng, 3) != 0)
                p = rt_param_find(f, BM_STRIP_TRACK, f->params[0].id, BM_PARAM_GAIN, 0);
        }
        float v = rt_random_value(&rng, f->params[p].param);
        if (f->params[p].param == BM_PARAM_SOLO) {
            if (soloed >= 0) {
                p = soloed;
                v = 0.0f;
                soloed = -1;
            } else if (v != 0.0f) {
                soloed = p;
            }
        }
        f->ev[f->n_ev++] = (rt_ev){ at, p, v };
    }
    if (soloed >= 0 && f->n_ev < (1u << 20)) f->ev[f->n_ev++] = (rt_ev){ end, soloed, 0.0f };
}

static inline void rt_log_param(pbt_log *w, const rt_fixture *f, bm_frames_t frame, int p, float v,
                                bool key)
{
    const rt_param *pp = &f->params[p];
    pbt_log_event(w, frame, (bm_strip_kind)pp->kind, pp->id, (bm_param)pp->param, pp->bus_id, v, key);
}

/*
 * <take_dir>/automation.bmal from the initial values and the event list:
 * key frame groups every RT_KEY frames, the events between.  A parameter
 * with `skip(p)` true is left out entirely (NULL: none).
 */
static inline bool rt_write_log(const rt_fixture *f, const char *take_dir, bool (*skip)(int p))
{
    pbt_log w;
    if (!pbt_log_create(&w, take_dir, 1, RT_RATE, RT_KEY)) return false;
    float cur[512];
    memcpy(cur, f->initial, sizeof cur);
    bm_frames_t next_key = 0;
    for (uint32_t i = 0; i <= f->n_ev; i++) {
        const bm_frames_t frame = i < f->n_ev ? f->ev[i].frame : f->len;
        for (; next_key <= frame && next_key < f->len; next_key += RT_KEY)
            for (int p = 0; p < f->n_params; p++)
                if (!skip || !skip(p)) rt_log_param(&w, f, next_key, p, cur[p], true);
        if (i == f->n_ev) break;
        cur[f->ev[i].p] = f->ev[i].v;
        if (!skip || !skip(f->ev[i].p)) rt_log_param(&w, f, frame, f->ev[i].p, f->ev[i].v, false);
    }
    return pbt_log_close(&w);
}

/* A spec for the fixture's take. */
static inline bm_render_spec rt_spec(const rt_fixture *f, uint8_t target, uint32_t track_id,
                                     bm_frames_t from, bm_frames_t to)
{
    bm_render_spec s;
    memset(&s, 0, sizeof s);
    s.session_dir = f->root;
    s.take = 1;
    s.target = target;
    s.track_id = track_id;
    s.from = from;
    s.to = to;
    s.model = f->model;
    s.automation = true;
    return s;
}

/* Renders a whole spec into a new buffer of 2 x frames floats, reading
 * `chunk` frames at a time.  NULL on any error (rc in *rc_out). */
static inline float *rt_render(const bm_render_spec *spec, uint32_t chunk, bm_render_info *info,
                               int *rc_out)
{
    bm_render *r = NULL;
    bm_render_info inf;
    int rc = bm_render_open(&r, spec, &inf);
    if (info) *info = inf;
    if (rc_out) *rc_out = rc;
    if (rc != BM_OK) return NULL;
    float *out = malloc((size_t)(inf.frames ? inf.frames : 1) * 2 * sizeof *out);
    bm_frames_t got = 0;
    while (out) {
        const uint32_t want = inf.frames - got < chunk ? (uint32_t)(inf.frames - got) : chunk;
        const int64_t n = bm_render_read(r, out + 2 * got, want ? want : 1);
        if (n < 0) {
            if (rc_out) *rc_out = (int)n;
            free(out);
            out = NULL;
            break;
        }
        if (n == 0) break;
        got += (bm_frames_t)n;
    }
    if (out && got != inf.frames) {
        if (rc_out) *rc_out = BM_ERR;
        free(out);
        out = NULL;
    }
    bm_render_close(r);
    return out;
}

#endif /* BM_TEST_RENDER_UTIL_H */
