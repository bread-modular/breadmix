/*
 * Round trip through the dummy backend: record a take of 14 tracks (two of
 * them stereo) with known signals while faders, pans, mutes, solos and
 * sends are moved; then play it back through the same mixer and compare
 * what comes out with what was heard while it was recorded.
 *
 *   live:      inputs -> mixer (changes by hand, at block boundaries) -> out
 *   playback:  take files -> ring -> mixer (changes from the log, each on
 *              its sample) -> out
 *
 * The inputs are the counter signal (every sample an exact 24-bit number),
 * so the files hold what the inputs held, bit for bit, and the two outputs
 * can be compared for equality.  They must be IDENTICAL, to the last bit
 * of every sample, with two exceptions that are in the design:
 *
 *   - after a play or seek starts, until the mixer has settled: the take
 *     fades in over 10 ms, and the mixer moves every gain from where it
 *     stood to the take's value over 20 ms.  A recorded change that falls
 *     into those 20 ms starts its own ramp from a gain that is still on its
 *     way (when it was recorded, the gain stood still), so that ramp is not
 *     the recorded one either, and so on for as long as each change comes
 *     within 20 ms of the one before.  "Settled" is the first moment 20 ms
 *     after the start, or after the last change of such a chain: in a quiet
 *     passage 20 ms; here, with a change every 30 ms on average,
 *     27 ms on average and 99 ms at most.  The differences in that stretch are those of two ramps
 *     between the same two gains;
 *   - the last 10 ms of the take, which playback fades out.
 *
 * The automation capture is another module (a stub while this was
 * written).  The engine's side of it is real here: this file takes what the
 * engine hands to bm_automation_rt_capture, and writes the log from it with
 * the test writer, by docs/SESSION_FORMAT.md: a key frame group with every
 * parameter at frame 0 and every half second, the events between.
 */
#include "bm_test.h"
#include "bm_test_util.h"
#include "test_playback_util.h"

#include "breadmix/bm_audio_dummy.h"
#include "breadmix/bm_engine.h"
#include "breadmix/bm_mixer.h"
#include "breadmix/bm_recorder.h"

#define RATE     48000u
#define N_TRACKS 14u
#define N_IN     16u
#define RAMP     960u                /* 20 ms: the mixer's longest ramp */
#define TAIL     (BM_PLAYBACK_TAIL_MS * RATE / 1000u)
#define KEY_INTERVAL 24000u          /* a key frame group every half second */

/* ---- what the engine captured ------------------------------------------- */

typedef struct cap_ev {
    bm_frames_t frame;
    bm_ctl_msg  msg;
} cap_ev;

#define CAP_MAX 60000
static cap_ev  *g_cap;
static uint32_t g_cap_n;

/* The engine's hand-over of a change made while recording.  Defined here,
 * the library's own is not linked into this test (see tests/test_engine.c
 * for the rule). */
void bm_automation_rt_capture(bm_automation *a, bm_frames_t take_frame, const bm_ctl_msg *msg)
{
    (void)a;
    if (g_cap && g_cap_n < CAP_MAX) {
        g_cap[g_cap_n].frame = take_frame;
        g_cap[g_cap_n].msg = *msg;
        g_cap_n++;
    }
}

/* ---- the session ---------------------------------------------------------- */

typedef struct pkey {
    uint8_t  kind, param, index;
    uint16_t slot;
} pkey;

#define MAX_P 256

typedef struct ptable {
    pkey  k[MAX_P];
    float v[MAX_P];
    bool  set[MAX_P];
    int   n;
} ptable;

static int pt_find(ptable *t, uint8_t kind, uint16_t slot, uint8_t param, uint8_t index, bool add)
{
    for (int i = 0; i < t->n; i++)
        if (t->k[i].kind == kind && t->k[i].slot == slot && t->k[i].param == param &&
            t->k[i].index == index)
            return i;
    if (!add || t->n == MAX_P) return -1;
    t->k[t->n] = (pkey){ kind, param, index, slot };
    t->set[t->n] = false;
    return t->n++;
}

static void pt_set(ptable *t, uint8_t kind, uint16_t slot, uint8_t param, uint8_t index, float v)
{
    int i = pt_find(t, kind, slot, param, index, true);
    if (i < 0) return;
    t->v[i] = v;
    t->set[i] = true;
}

typedef struct session {
    bm_model *model;                 /* ids and slots */
    uint8_t   ch[N_TRACKS];
    uint16_t  in[N_TRACKS][2];
    ptable    initial;               /* every automatable parameter at take start */
} session;

static bool session_make(session *s)
{
    memset(s, 0, sizeof *s);
    s->model = calloc(1, sizeof *s->model);
    if (!s->model) return false;
    bm_model_init(s->model);
    uint16_t next_in = 0;
    for (uint32_t t = 0; t < N_TRACKS; t++) {
        s->ch[t] = t >= N_TRACKS - 2 ? 2 : 1;
        if (bm_model_add_track(s->model, NULL, s->ch[t], NULL) != (int)t) return false;
        if (s->model->tracks[t].slot != t) return false;
        s->in[t][0] = next_in++;
        s->in[t][1] = s->ch[t] == 2 ? next_in++ : BM_NO_INPUT;
    }
    if (s->model->n_buses != 2) return false;

    ptable *p = &s->initial;
    for (uint16_t t = 0; t < N_TRACKS; t++) {
        pt_set(p, BM_STRIP_TRACK, t, BM_PARAM_GAIN, 0, -(float)(t % 7) - 14.0f);
        pt_set(p, BM_STRIP_TRACK, t, BM_PARAM_PAN, 0, ((float)(t % 5) - 2.0f) * 0.5f);
        pt_set(p, BM_STRIP_TRACK, t, BM_PARAM_MUTE, 0, 0.0f);
        pt_set(p, BM_STRIP_TRACK, t, BM_PARAM_SOLO, 0, 0.0f);
        pt_set(p, BM_STRIP_TRACK, t, BM_PARAM_SEND, 0, t % 2 ? BM_GAIN_MIN_DB : -20.0f);
        pt_set(p, BM_STRIP_TRACK, t, BM_PARAM_SEND, 1, t % 3 ? BM_GAIN_MIN_DB : -26.0f);
    }
    for (uint16_t b = 0; b < 2; b++) {
        pt_set(p, BM_STRIP_BUS, b, BM_PARAM_GAIN, 0, -3.0f - (float)b);
        pt_set(p, BM_STRIP_BUS, b, BM_PARAM_PAN, 0, b ? 0.25f : -0.25f);
        pt_set(p, BM_STRIP_BUS, b, BM_PARAM_MUTE, 0, 0.0f);
        pt_set(p, BM_STRIP_BUS, b, BM_PARAM_SOLO, 0, 0.0f);
    }
    pt_set(p, BM_STRIP_MASTER, 0, BM_PARAM_GAIN, 0, -2.0f);
    pt_set(p, BM_STRIP_MASTER, 0, BM_PARAM_MUTE, 0, 0.0f);
    return true;
}

/* ---- the rig: backend, engine, mixer, recorder, playback ----------------- */

typedef struct rig {
    bm_audio_backend    *backend;
    bm_engine           *engine;
    bm_mixer            *mixer;
    bm_recorder         *rec;
    bm_playback         *pb;
    bm_audio_stream_info info;
    uint32_t             block;
    uint64_t             stepped;        /* engine frames so far */
    uint32_t             capture;
} rig;

static bool rig_push(rig *r, const bm_ctl_msg *m)
{
    return bm_ctlq_push(bm_engine_ctl_queue(r->engine), m);
}

static bool rig_param(rig *r, uint8_t kind, uint16_t slot, uint8_t param, uint8_t index, float v,
                      bm_origin origin)
{
    bm_ctl_msg m = bm_ctl_param((bm_strip_kind)kind, slot, (bm_param)param, index, v, origin);
    return rig_push(r, &m);
}

static void rig_close(rig *r)
{
    if (r->backend) r->backend->vt->destroy(r->backend);
    bm_playback_destroy(r->pb);
    bm_recorder_destroy(r->rec);
    bm_mixer_destroy(r->mixer);
    bm_engine_destroy(r->engine);
    memset(r, 0, sizeof *r);
}

static void rig_step(rig *r, uint32_t blocks)
{
    if (bm_audio_dummy_step(r->backend, blocks) != (int)blocks) BM_FAIL_("the stream did not step");
    r->stepped += (uint64_t)blocks * r->block;
}

/* Opens everything and brings the mixer to the session's initial state.
 * `take_sources`: the tracks listen to the take (for playing back). */
static bool rig_open(rig *r, const session *s, uint32_t block, uint32_t capture, bool take_sources)
{
    memset(r, 0, sizeof *r);
    r->block = block;
    r->capture = capture;
    bm_dummy_options opt = { 0 };
    opt.pace = BM_DUMMY_PACE_MANUAL;
    opt.signal = BM_DUMMY_SIG_COUNTER;
    opt.n_devices = 1;
    opt.in_channels[0] = N_IN;
    opt.capture_frames = capture;
    r->backend = bm_audio_dummy_create(&opt);
    r->engine = bm_engine_create();
    if (!r->backend || !r->engine) return false;

    bm_audio_config cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.sample_rate = RATE;
    cfg.block_frames = block;
    cfg.process = bm_engine_process;
    cfg.user = r->engine;
    if (r->backend->vt->open(r->backend, &cfg, &r->info) != BM_OK || r->info.n_in != N_IN)
        return false;

    bm_mixer_config mc = { RATE, block };
    bm_recorder_config rc = { RATE, block, N_IN, 0, 0 };
    bm_playback_config pc;
    memset(&pc, 0, sizeof pc);
    pc.sample_rate = RATE;
    pc.block_frames = block;
    pc.timed_queue = bm_engine_timed_queue(r->engine);
    r->mixer = bm_mixer_create(&mc);
    r->rec = bm_recorder_create(&rc);
    r->pb = bm_playback_create(&pc);
    if (!r->mixer || !r->rec || !r->pb) return false;

    static int capture_object;      /* not NULL: the engine hands changes to the capture above */
    bm_engine_modules mods = { r->mixer, r->rec, r->pb, (bm_automation *)&capture_object };
    if (bm_engine_prepare(r->engine, &r->info, &mods) != BM_OK) return false;

    bool ok = true;
    for (uint16_t b = 0; b < 2; b++) {
        bm_ctl_msg m = { 0 };
        m.frame = BM_FRAME_NOW;
        m.type = BM_CTL_BUS_CONFIG;
        m.strip_kind = BM_STRIP_BUS;
        m.strip = b;
        m.value.u = 1;
        ok &= rig_push(r, &m);
    }
    for (uint16_t t = 0; t < N_TRACKS; t++) {
        bm_ctl_msg m = { 0 };
        m.frame = BM_FRAME_NOW;
        m.type = BM_CTL_TRACK_CONFIG;
        m.strip_kind = BM_STRIP_TRACK;
        m.strip = t;
        m.value.u = s->ch[t];
        m.aux = (uint32_t)s->in[t][0] | ((uint32_t)s->in[t][1] << 16);
        ok &= rig_push(r, &m);
        ok &= rig_param(r, BM_STRIP_TRACK, t, BM_PARAM_REC_ARM, 0, 1.0f, BM_ORIGIN_INTERNAL);
        ok &= rig_param(r, BM_STRIP_TRACK, t, BM_PARAM_SOURCE, 0, take_sources ? 1.0f : 0.0f,
                        BM_ORIGIN_INTERNAL);
    }
    /* The automatable parameters: where the take starts.  (For playing
     * back they could be anything: the take brings its own.) */
    for (int i = 0; i < s->initial.n; i++) {
        const pkey *k = &s->initial.k[i];
        ok &= rig_param(r, k->kind, k->slot, k->param, k->index,
                        take_sources ? 0.0f : s->initial.v[i], BM_ORIGIN_INTERNAL);
    }
    if (!ok || r->backend->vt->start(r->backend) != BM_OK) return false;
    /* Past the engine's own fade-in. */
    rig_step(r, 4800 / block + 2);
    return true;
}

static bool rig_pop_transport(rig *r, bm_transport_state state, bm_ctl_msg *out, ptable *params)
{
    bm_ctl_msg ev;
    bool got = false;
    while (bm_ctlq_pop(bm_engine_event_queue(r->engine), &ev)) {
        if (ev.type == BM_EVT_TRANSPORT && ev.value.u == (uint32_t)state) {
            *out = ev;
            got = true;
        } else if (ev.type == BM_EVT_PARAM && params) {
            /* the first value a parameter gets: the state at the start */
            int k = pt_find(params, ev.strip_kind, ev.strip, ev.param, ev.index, true);
            if (k >= 0 && !params->set[k]) {
                params->v[k] = ev.value.f;
                params->set[k] = true;
            }
        }
    }
    return got;
}

/* ---- recording the take --------------------------------------------------- */

typedef struct take {
    char         dir[BM_PATH_LEN];
    bm_frames_t  len;
    bm_sample_t *live_l, *live_r;        /* what was heard, by take frame */
    uint32_t     n_changes;
} take;

/* A random change of a random parameter, by hand. */
static void random_change(rig *r, pbt_rng *rng)
{
    const uint32_t pick = (uint32_t)pbt_below(rng, 100);
    uint8_t kind, param, index = 0;
    uint16_t slot = 0;
    if (pick < 70) {
        kind = BM_STRIP_TRACK;
        slot = (uint16_t)pbt_below(rng, N_TRACKS);
        static const uint8_t tp[] = { BM_PARAM_GAIN, BM_PARAM_GAIN, BM_PARAM_GAIN, BM_PARAM_PAN,
                                      BM_PARAM_MUTE, BM_PARAM_SEND, BM_PARAM_SEND, BM_PARAM_SOLO };
        param = tp[pbt_below(rng, pbt_below(rng, 12) == 0 ? 8 : 7)];     /* solo is rare */
        if (param == BM_PARAM_SEND) index = (uint8_t)pbt_below(rng, 2);
    } else if (pick < 90) {
        kind = BM_STRIP_BUS;
        slot = (uint16_t)pbt_below(rng, 2);
        static const uint8_t bp[] = { BM_PARAM_GAIN, BM_PARAM_GAIN, BM_PARAM_PAN, BM_PARAM_MUTE };
        param = bp[pbt_below(rng, 4)];
    } else {
        kind = BM_STRIP_MASTER;
        param = pbt_below(rng, 6) ? BM_PARAM_GAIN : BM_PARAM_MUTE;
    }
    float v;
    if (param == BM_PARAM_GAIN || param == BM_PARAM_SEND)
        v = pbt_below(rng, 12) == 0 ? BM_GAIN_MIN_DB : -40.0f + (float)pbt_below(rng, 80) * 0.5f;
    else if (param == BM_PARAM_PAN)
        v = (float)pbt_below(rng, 201) / 100.0f - 1.0f;
    else
        v = pbt_below(rng, 3) == 0 ? 1.0f : 0.0f;
    rig_param(r, kind, slot, param, index, v, pbt_below(rng, 2) ? BM_ORIGIN_UI : BM_ORIGIN_MIDI);
}

static uint32_t id_of(const session *s, uint8_t kind, uint16_t slot)
{
    if (kind == BM_STRIP_TRACK) return s->model->tracks[slot].id;
    if (kind == BM_STRIP_BUS) return s->model->buses[slot].id;
    return 0;
}

static void log_param(pbt_log *w, const session *s, bm_frames_t frame, const pkey *k, float v,
                      bool key)
{
    pbt_log_event(w, frame, (bm_strip_kind)k->kind, id_of(s, k->kind, k->slot), (bm_param)k->param,
                  k->param == BM_PARAM_SEND ? id_of(s, BM_STRIP_BUS, k->index) : 0, v, key);
}

/* The log, from what the engine captured: key frame groups at 0 and every
 * KEY_INTERVAL frames, the changes between them. */
static bool write_log(const session *s, const take *tk)
{
    pbt_log w;
    if (!pbt_log_create(&w, tk->dir, 1, RATE, KEY_INTERVAL)) return false;
    ptable *cur = malloc(sizeof *cur);
    if (!cur) return false;
    *cur = s->initial;
    bm_frames_t next_key = 0;
    for (uint32_t i = 0; i <= g_cap_n; i++) {
        const bm_frames_t frame = i < g_cap_n ? g_cap[i].frame : tk->len;
        for (; next_key <= frame && next_key < tk->len; next_key += KEY_INTERVAL)
            for (int p = 0; p < cur->n; p++) log_param(&w, s, next_key, &cur->k[p], cur->v[p], true);
        if (i == g_cap_n) break;
        const bm_ctl_msg *m = &g_cap[i].msg;
        int p = pt_find(cur, m->strip_kind, m->strip, m->param, m->index, false);
        if (p < 0) continue;
        cur->v[p] = m->value.f;
        log_param(&w, s, frame, &cur->k[p], m->value.f, false);
    }
    free(cur);
    return pbt_log_close(&w);
}

/* Records `blocks` blocks of 256 with changes by hand, keeps what the
 * mixer put out meanwhile, and writes the log. */
static bool record_take(const session *s, const char *root, take *tk, uint32_t blocks, uint64_t seed)
{
    memset(tk, 0, sizeof *tk);
    if (!bm_path_join(tk->dir, sizeof tk->dir, root, "takes/0001")) return false;
    rig r;
    const uint32_t block = 256;
    if (!rig_open(&r, s, block, (blocks + 200) * block, false)) return false;

    bm_take_spec spec;
    memset(&spec, 0, sizeof spec);
    bm_strlcpy(spec.dir, tk->dir, sizeof spec.dir);
    pbt_uuid(1, spec.take_uuid);
    spec.start_unix_ms = 1796259301000ll;
    spec.sample_rate = RATE;
    spec.bit_depth = 24;
    spec.n_tracks = N_TRACKS;
    for (uint32_t t = 0; t < N_TRACKS; t++) {
        spec.tracks[t].track_id = s->model->tracks[t].id;
        spec.tracks[t].channels = s->ch[t];
        snprintf(spec.tracks[t].name, sizeof spec.tracks[t].name, "T%u", (unsigned)t);
    }
    bool ok = bm_recorder_start(r.rec, &spec) == BM_OK;

    g_cap_n = 0;
    bm_ctl_msg m = { 0 };
    m.frame = BM_FRAME_NOW;
    m.type = BM_CTL_TRANSPORT_RECORD;
    ok = ok && rig_push(&r, &m);
    pbt_rng rng = { seed };
    bm_ctl_msg started = { 0 };
    for (uint32_t b = 0; ok && b < blocks; b++) {
        /* changes arrive in bursts, some blocks get several */
        if (b > 0 && pbt_below(&rng, 6) == 0) {
            const uint32_t n = 1 + (uint32_t)pbt_below(&rng, 3);
            for (uint32_t i = 0; i < n; i++) random_change(&r, &rng);
        }
        bm_recorder_stats rs;
        for (int i = 0; i < 10000; i++) {            /* the disk writer is not to be outrun */
            bm_recorder_get_stats(r.rec, &rs);
            if (rs.ring_fill < 0.5f) break;
            bm_sleep_ns(200 * 1000);
        }
        rig_step(&r, 1);
        if (b == 0) ok = rig_pop_transport(&r, BM_TRANSPORT_RECORDING, &started, NULL);
    }
    m.type = BM_CTL_TRANSPORT_STOP;
    ok = ok && rig_push(&r, &m);
    rig_step(&r, 1);
    bm_ctl_msg stopped = { 0 };
    ok = ok && rig_pop_transport(&r, BM_TRANSPORT_STOPPED, &stopped, NULL);
    tk->len = stopped.data.u64;
    ok = ok && tk->len == (bm_frames_t)blocks * block;
    ok = ok && bm_recorder_stop(r.rec, tk->len) == BM_OK;
    bm_recorder_stats rs;
    bm_recorder_get_stats(r.rec, &rs);
    ok = ok && rs.dropped_blocks == 0;
    tk->n_changes = g_cap_n;

    /* What was heard, from the take's first frame. */
    uint32_t n = 0;
    const bm_sample_t *l = bm_audio_dummy_captured(r.backend, 0, &n);
    const bm_sample_t *rr = bm_audio_dummy_captured(r.backend, 1, NULL);
    tk->live_l = malloc((size_t)tk->len * sizeof(bm_sample_t));
    tk->live_r = malloc((size_t)tk->len * sizeof(bm_sample_t));
    ok = ok && l && rr && tk->live_l && tk->live_r && started.frame + tk->len <= n;
    if (ok) {
        memcpy(tk->live_l, l + started.frame, (size_t)tk->len * sizeof(bm_sample_t));
        memcpy(tk->live_r, rr + started.frame, (size_t)tk->len * sizeof(bm_sample_t));
    }
    rig_close(&r);
    return ok && write_log(s, tk);
}

/* ---- playing it back ------------------------------------------------------ */

static void wait_for_reader(rig *r, bm_frames_t pos, bm_frames_t len)
{
    bm_frames_t want = pos + r->block;
    if (want > len) want = len;
    for (int i = 0; i < 100000; i++) {
        bm_playback_stats st;
        bm_playback_get_stats(r->pb, &st);
        if (st.read_pos >= want) return;
        bm_sleep_ns(50 * 1000);
    }
    BM_FAIL_("the reader did not deliver frame %llu", (unsigned long long)pos);
}

typedef struct play_result {
    uint64_t compared, different;
    bm_frames_t settled;             /* frames after the start until the mixer had settled */
    float    worst_inside;           /* largest difference where none is allowed */
    float    worst_start;            /* ... before it had settled (allowed) */
    float    worst_end;              /* ... in the last 10 ms (allowed) */
    int      params_wrong;           /* parameters not at the take's value after the first block */
    int      params_missing;
} play_result;

/* The state of every parameter at `frame`: every captured change up to it. */
static void brute_state(const session *s, bm_frames_t frame, ptable *out)
{
    *out = s->initial;
    for (uint32_t i = 0; i < g_cap_n && g_cap[i].frame <= frame; i++) {
        const bm_ctl_msg *m = &g_cap[i].msg;
        int p = pt_find(out, m->strip_kind, m->strip, m->param, m->index, false);
        if (p >= 0) out->v[p] = bm_param_clamp((bm_param)m->param, m->value.f);
    }
}

/*
 * Plays [from, from + frames) (to the end of the take when frames is 0) and
 * compares the output with the live mix; and after the first block, the
 * parameters the engine reported with the brute-force state at `from`.
 */
static void play_and_compare(rig *r, const session *s, const take *tk, bm_frames_t from,
                             bm_frames_t frames, uint32_t epoch, play_result *res)
{
    memset(res, 0, sizeof *res);
    if (frames == 0 || from + frames > tk->len) frames = tk->len - from;
    BM_REQUIRE(bm_playback_locate(r->pb, from, epoch, true) == BM_OK);
    bm_ctl_msg m = { 0 };
    m.frame = BM_FRAME_NOW;
    m.type = BM_CTL_TRANSPORT_PLAY;
    m.aux = epoch;
    m.data.u64 = from;
    BM_REQUIRE(rig_push(r, &m));

    ptable *seen = calloc(1, sizeof *seen);
    BM_REQUIRE(seen != NULL);
    bm_ctl_msg started = { 0 }, ev;
    bool have_start = false, ended = false;
    bm_frames_t pos = from;
    while (pos < from + frames) {
        wait_for_reader(r, pos, tk->len);
        rig_step(r, 1);
        if (!have_start) {
            have_start = rig_pop_transport(r, BM_TRANSPORT_PLAYING, &started, seen);
            if (!have_start) {
                BM_FAIL_("the play did not start");
                break;
            }
            /* After its first block the mixer is on its way to exactly the
             * values the take has at this frame. */
            ptable *want = malloc(sizeof *want);
            if (want) {
                brute_state(s, from, want);
                for (int i = 0; i < want->n; i++) {
                    int k = pt_find(seen, want->k[i].kind, want->k[i].slot, want->k[i].param,
                                    want->k[i].index, false);
                    if (k < 0 || !seen->set[k]) res->params_missing++;
                    else if (seen->v[k] != want->v[i]) res->params_wrong++;
                }
                free(want);
            }
        }
        pos += r->block;
        if (rig_pop_transport(r, BM_TRANSPORT_STOPPED, &ev, NULL)) {
            ended = true;                       /* the end of the take */
            break;
        }
    }
    if (!ended) {
        m.type = BM_CTL_TRANSPORT_STOP;
        rig_push(r, &m);
        for (int i = 0; i < 64 && !rig_pop_transport(r, BM_TRANSPORT_STOPPED, &ev, NULL); i++) {
            wait_for_reader(r, pos, tk->len);
            rig_step(r, 1);
            pos += r->block;
        }
    }
    free(seen);
    if (!have_start) return;

    uint32_t n = 0;
    const bm_sample_t *l = bm_audio_dummy_captured(r->backend, 0, &n);
    const bm_sample_t *rr = bm_audio_dummy_captured(r->backend, 1, NULL);
    BM_REQUIRE(l && rr);
    /* When the mixer has settled (see the head of this file). */
    bm_frames_t settled = from + RAMP;
    for (uint32_t i = 0; i < g_cap_n; i++)
        if (g_cap[i].frame > from && g_cap[i].frame < settled) settled = g_cap[i].frame + RAMP;
    res->settled = settled - from;

    const int64_t off = (int64_t)started.frame - (int64_t)from;
    for (bm_frames_t p = from; p < from + frames; p++) {
        const int64_t at = off + (int64_t)p;
        if (at < 0 || at >= (int64_t)n) {
            BM_FAIL_("output not captured at take frame %llu", (unsigned long long)p);
            return;
        }
        const float dl = fabsf(l[at] - tk->live_l[p]), dr = fabsf(rr[at] - tk->live_r[p]);
        const float d = dl > dr ? dl : dr;
        if (p < settled) {
            if (d > res->worst_start) res->worst_start = d;
        } else if (p + TAIL >= tk->len) {
            if (d > res->worst_end) res->worst_end = d;
        } else {
            res->compared++;
            if (l[at] != tk->live_l[p] || rr[at] != tk->live_r[p]) res->different++;
            if (d > res->worst_inside) res->worst_inside = d;
        }
    }
}

static session g_s;
static take    g_take;
static char    g_root[BM_PATH_LEN];

static bool have_take(void)
{
    if (g_take.live_l) return true;
    if (!g_cap) g_cap = calloc(CAP_MAX, sizeof *g_cap);
    return g_cap && bm_test_tmpdir(g_root, sizeof g_root, "pbrt") && session_make(&g_s) &&
           record_take(&g_s, g_root, &g_take, 1500, 20261203);
}

static bool open_for_play(rig *r, uint32_t block, uint32_t capture)
{
    if (!rig_open(r, &g_s, block, capture, true)) return false;
    bm_take_info info;
    if (bm_playback_open(r->pb, g_take.dir, g_s.model, &info) != BM_OK) return false;
    return info.length == g_take.len && info.n_matched == N_TRACKS && info.has_automation;
}

BM_TEST(playback_is_the_live_mix_again)
{
    BM_REQUIRE(have_take());
    BM_CHECK_EQ_U(g_take.len, 1500 * 256);
    BM_CHECK(g_take.n_changes > 300);

    /* The live mix is not silence, and not trivially constant. */
    float peak = 0.0f;
    for (bm_frames_t p = 0; p < g_take.len; p++) peak = fmaxf(peak, fabsf(g_take.live_l[p]));
    BM_CHECK(peak > 0.05f);

    /* At the block size it was recorded with, and at two others: a change
     * that was made on a block boundary of 256 then falls in the middle of
     * a block, and must still land on its sample. */
    static const uint32_t blocks[] = { 256, 64, 1000 };
    for (int b = 0; b < 3; b++) {
        rig r;
        BM_REQUIRE(open_for_play(&r, blocks[b], (uint32_t)g_take.len + 40000));
        play_result res;
        play_and_compare(&r, &g_s, &g_take, 0, 0, 1, &res);
        BM_CHECK_EQ_U(res.compared, g_take.len - res.settled - TAIL);
        BM_CHECK(res.settled < 4 * RAMP);
        BM_CHECK_EQ_U(res.different, 0);
        BM_CHECK(res.worst_inside == 0.0f);
        BM_CHECK_EQ_I(res.params_missing, 0);
        BM_CHECK_EQ_I(res.params_wrong, 0);
        bm_playback_stats st;
        bm_playback_get_stats(r.pb, &st);
        BM_CHECK_EQ_U(st.underruns, 0);
        BM_CHECK_EQ_U(st.auto_late, 0);
        bm_engine_stats es;
        bm_engine_get_stats(r.engine, &es);
        BM_CHECK_EQ_U(es.timed_dropped, 0);
        BM_CHECK_EQ_U(es.evt_dropped, 0);
        BM_CHECK_EQ_U(bm_mixer_timed_overflows(r.mixer), 0);
        printf("   block %4u: %llu frames x 2 outputs compared with the live mix, %llu differ "
               "(largest difference %.3g); before the mixer had settled (%.0f ms) up to %.3g, in "
               "the last 10 ms up to %.3g; %llu automation messages\n",
               (unsigned)blocks[b], (unsigned long long)res.compared,
               (unsigned long long)res.different, (double)res.worst_inside,
               (double)res.settled * 1000.0 / RATE, (double)res.worst_start, (double)res.worst_end,
               (unsigned long long)st.auto_events);
        rig_close(&r);
    }
}

BM_TEST(seek_anywhere_gives_the_audio_and_the_state_of_that_place)
{
    BM_REQUIRE(have_take());
    static const uint32_t blocks[] = { 256, 100 };
    for (int b = 0; b < 2; b++) {
        rig r;
        const uint32_t n_seeks = 60;
        const bm_frames_t span = 12000;
        BM_REQUIRE(open_for_play(&r, blocks[b], n_seeks * (uint32_t)(span + 8000) + 100000));
        pbt_rng rng = { 99 + (uint64_t)b };
        uint64_t compared = 0, different = 0, settle_sum = 0, settle_max = 0;
        int missing = 0, wrong = 0;
        float worst = 0.0f, worst_before = 0.0f;
        for (uint32_t k = 0; k < n_seeks; k++) {
            bm_frames_t from;
            if (k == 0) from = g_take.len - 3000;                 /* runs into the end */
            else if (k == 1) from = 1;
            else if (k < 12) from = g_cap[pbt_below(&rng, g_cap_n)].frame - (k & 1);   /* on a change, and one before */
            else if (k < 20) from = (bm_frames_t)(1 + pbt_below(&rng, 14)) * KEY_INTERVAL - (k & 1);   /* on a key frame */
            else from = pbt_below(&rng, g_take.len - span);
            play_result res;
            play_and_compare(&r, &g_s, &g_take, from, span, 10 + k, &res);
            compared += res.compared;
            different += res.different;
            missing += res.params_missing;
            wrong += res.params_wrong;
            if (res.worst_inside > worst) worst = res.worst_inside;
            if (res.worst_start > worst_before) worst_before = res.worst_start;
            settle_sum += res.settled;
            if (res.settled > settle_max) settle_max = res.settled;
        }
        BM_CHECK(compared > (uint64_t)n_seeks * 6000);
        BM_CHECK_EQ_U(different, 0);
        BM_CHECK_EQ_I(missing, 0);
        BM_CHECK_EQ_I(wrong, 0);
        bm_playback_stats st;
        bm_playback_get_stats(r.pb, &st);
        BM_CHECK_EQ_U(st.underruns, 0);
        BM_CHECK_EQ_U(st.auto_late, 0);
        printf("   block %4u: %u seeks, %llu frames compared, %llu differ (largest %.3g); the "
               "mixer had settled after %.0f ms on average, %.0f ms at most (differences until "
               "then up to %.3g); every parameter at the take's value after each\n",
               (unsigned)blocks[b], (unsigned)n_seeks, (unsigned long long)compared,
               (unsigned long long)different, (double)worst,
               (double)settle_sum * 1000.0 / RATE / n_seeks, (double)settle_max * 1000.0 / RATE,
               (double)worst_before);
        rig_close(&r);
    }
}

BM_TEST(cleanup)
{
    free(g_take.live_l);
    free(g_take.live_r);
    free(g_s.model);
    free(g_cap);
    if (g_root[0]) bm_test_rmtree(g_root);
}

BM_TEST_MAIN("pb-round", BM_CASE(playback_is_the_live_mix_again),
             BM_CASE(seek_anywhere_gives_the_audio_and_the_state_of_that_place), BM_CASE(cleanup))
