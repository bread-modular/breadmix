/*
 * Soak test of the mixer: hours of audio through the dummy backend in fast
 * mode, the real engine and the real mixer, with random parameter changes
 * the whole time.
 *
 *   build/tests/test_mixer_soak                     2 h of 16 tracks (6 min under a sanitizer)
 *   BM_SOAK_HOURS=24 BM_SOAK_TRACKS=64 build/tests/test_mixer_soak
 *   also: BM_SOAK_BLOCK (frames), BM_SOAK_RATE (Hz), BM_SOAK_SEED
 *
 * Everything happens on the backend's audio thread, in the process
 * callback, so a run is exactly repeatable:
 *
 *   before each block   random changes: a few stamped with a frame up to
 *                       three blocks ahead, a few through the engine's
 *                       control queue ("now"), now and then a strip
 *                       switched on or off or between mono and stereo
 *   the block           bm_engine_process
 *   after each block    every output sample and every meter value must be
 *                       a normal number or zero: no NaN, no Inf, no
 *                       denormal
 *
 * A "shadow" keeps the value every parameter should have by now.  Every
 * few seconds of audio the changes pause until the mixer says it has
 * settled, which must not take longer than the longest ramp.  Then a
 * second mixer is made from nothing, given the shadow's values, and both
 * mix the same block: the outputs must be the same to the bit.  That is
 * the test for drift: whatever hours of ramps, restarts, solos and strips
 * coming and going did to the first mixer's state, it must be exactly the
 * state a new mixer computes from the parameter values alone.
 *
 * The inputs change with every such epoch: clean signals; three channels
 * of denormals, a tail decaying through the denormals and garbage (NaN,
 * Inf, huge); and every channel in the denormals.  The time per block is
 * measured per kind: a denormal stall would show as the dirty kinds being
 * many times slower than the clean one.
 */
#include "bm_test.h"

#include "test_mixer_rig.h"

#include "breadmix/bm_engine.h"
#include "breadmix/bm_platform.h"

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define SOAK_SANITIZED 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define SOAK_SANITIZED 1
#endif
#endif
#ifndef SOAK_SANITIZED
#define SOAK_SANITIZED 0
#endif

#define EPOCH_BLOCKS  1500u    /* blocks of changes between two checkpoints */
#define STAMP_AHEAD   3u       /* blocks a stamped change may lie ahead */
#define SHADOW_PEND   64u

enum { MODE_CLEAN, MODE_MIXED, MODE_DENORMAL, MODE_COUNT_ };

/* ---- the shadow: what every parameter should be ------------------------ */

typedef struct sh_track {
    uint8_t ch;                        /* 0 = off */
    float   gain, pan, mute, solo, to_master;
    float   send[BM_MAX_BUSES], pre[BM_MAX_BUSES];
} sh_track;

typedef struct sh_bus {
    bool  on;
    float gain, pan, mute, solo;
} sh_bus;

typedef struct shadow {
    sh_track t[BM_MAX_TRACKS];
    sh_bus   b[BM_MAX_BUSES];
    float    mgain, mmute;
} shadow;

static void sh_track_defaults(sh_track *t)
{
    t->gain = t->pan = t->mute = t->solo = 0.0f;
    t->to_master = 1.0f;
    for (int k = 0; k < BM_MAX_BUSES; k++) {
        t->send[k] = BM_GAIN_MIN_DB;
        t->pre[k] = 0.0f;
    }
}

/* The mixer's rules for what a message does to the values (bm_mixer.h). */
static void shadow_apply(shadow *s, const bm_ctl_msg *m)
{
    if (m->type == BM_CTL_TRACK_CONFIG) {
        sh_track *t = &s->t[m->strip];
        const uint8_t ch = (uint8_t)m->value.u;
        if (ch && !t->ch) sh_track_defaults(t);        /* a new strip */
        t->ch = ch;
    } else if (m->type == BM_CTL_BUS_CONFIG) {
        sh_bus *b = &s->b[m->strip];
        if (m->value.u && !b->on) {
            b->gain = b->pan = b->mute = b->solo = 0.0f;
        } else if (!m->value.u && b->on) {
            for (int i = 0; i < BM_MAX_TRACKS; i++) {  /* its sends go with it */
                s->t[i].send[m->strip] = BM_GAIN_MIN_DB;
                s->t[i].pre[m->strip] = 0.0f;
            }
        }
        b->on = m->value.u != 0;
    } else if (m->type == BM_CTL_PARAM) {
        const float v = m->value.f;
        if (m->strip_kind == BM_STRIP_TRACK) {
            sh_track *t = &s->t[m->strip];
            if (!t->ch) return;                        /* off: ignored */
            switch (m->param) {
            case BM_PARAM_GAIN: t->gain = v; break;
            case BM_PARAM_PAN: t->pan = v; break;
            case BM_PARAM_MUTE: t->mute = v; break;
            case BM_PARAM_SOLO: t->solo = v; break;
            case BM_PARAM_TO_MASTER: t->to_master = v; break;
            case BM_PARAM_SEND: t->send[m->index] = v; break;
            case BM_PARAM_SEND_PRE: t->pre[m->index] = v; break;
            default: break;
            }
        } else if (m->strip_kind == BM_STRIP_BUS) {
            sh_bus *b = &s->b[m->strip];
            if (!b->on) return;
            switch (m->param) {
            case BM_PARAM_GAIN: b->gain = v; break;
            case BM_PARAM_PAN: b->pan = v; break;
            case BM_PARAM_MUTE: b->mute = v; break;
            case BM_PARAM_SOLO: b->solo = v; break;
            default: break;
            }
        } else {
            if (m->param == BM_PARAM_GAIN) s->mgain = v;
            if (m->param == BM_PARAM_MUTE) s->mmute = v;
        }
    }
}

static void mixer_param(bm_mixer *m, bm_strip_kind kind, uint16_t slot, bm_param p,
                        uint8_t index, float v)
{
    bm_ctl_msg msg = bm_ctl_param(kind, slot, p, index, v, BM_ORIGIN_INTERNAL);
    bm_mixer_rt_apply(m, &msg);
}

/* A new mixer with the shadow's values, the way bm_app syncs one. */
static bm_mixer *shadow_make_mixer(const shadow *s, uint32_t rate, uint32_t block)
{
    bm_mixer_config cfg = { rate, block };
    bm_mixer *m = bm_mixer_create(&cfg);
    if (!m) return NULL;
    bm_ctl_msg c;
    for (uint16_t k = 0; k < BM_MAX_BUSES; k++) {
        const sh_bus *b = &s->b[k];
        if (!b->on) continue;
        memset(&c, 0, sizeof c);
        c.frame = BM_FRAME_NOW;
        c.type = BM_CTL_BUS_CONFIG;
        c.strip = k;
        c.value.u = 1;
        bm_mixer_rt_apply(m, &c);
        mixer_param(m, BM_STRIP_BUS, k, BM_PARAM_GAIN, 0, b->gain);
        mixer_param(m, BM_STRIP_BUS, k, BM_PARAM_PAN, 0, b->pan);
        mixer_param(m, BM_STRIP_BUS, k, BM_PARAM_MUTE, 0, b->mute);
        mixer_param(m, BM_STRIP_BUS, k, BM_PARAM_SOLO, 0, b->solo);
    }
    for (uint16_t i = 0; i < BM_MAX_TRACKS; i++) {
        const sh_track *t = &s->t[i];
        if (!t->ch) continue;
        memset(&c, 0, sizeof c);
        c.frame = BM_FRAME_NOW;
        c.type = BM_CTL_TRACK_CONFIG;
        c.strip = i;
        c.value.u = t->ch;
        bm_mixer_rt_apply(m, &c);
        mixer_param(m, BM_STRIP_TRACK, i, BM_PARAM_GAIN, 0, t->gain);
        mixer_param(m, BM_STRIP_TRACK, i, BM_PARAM_PAN, 0, t->pan);
        mixer_param(m, BM_STRIP_TRACK, i, BM_PARAM_MUTE, 0, t->mute);
        mixer_param(m, BM_STRIP_TRACK, i, BM_PARAM_SOLO, 0, t->solo);
        mixer_param(m, BM_STRIP_TRACK, i, BM_PARAM_TO_MASTER, 0, t->to_master);
        for (uint8_t k = 0; k < BM_MAX_BUSES; k++) {
            mixer_param(m, BM_STRIP_TRACK, i, BM_PARAM_SEND, k, t->send[k]);
            mixer_param(m, BM_STRIP_TRACK, i, BM_PARAM_SEND_PRE, k, t->pre[k]);
        }
    }
    mixer_param(m, BM_STRIP_MASTER, 0, BM_PARAM_GAIN, 0, s->mgain);
    mixer_param(m, BM_STRIP_MASTER, 0, BM_PARAM_MUTE, 0, s->mmute);
    return m;
}

/* ---- the run ----------------------------------------------------------- */

typedef struct soak {
    bm_engine *engine;
    bm_mixer  *mixer;
    uint32_t   rate, block, n_in, n_tracks, n_buses;

    shadow      sh;
    bm_ctl_msg  pend[SHADOW_PEND];     /* stamped changes not yet due, in frame order */
    uint32_t    pend_n;
    uint32_t    seed, noise;

    bool        quiet;                 /* a checkpoint is coming: no changes */
    uint32_t    epoch_blocks, quiet_blocks;
    int         mode;

    float      *hostile;               /* n_in buffers of one block */
    float      *tail;                  /* one decay from 0.5 through the denormals */
    uint32_t    tail_len, tail_pos;
    const bm_sample_t *in[BM_MAX_INPUTS];
    float      *ref_out[2], *scratch[2];
    bm_mix_io   io;
    bm_meter_snapshot snap;

    /* what the run found */
    uint64_t blocks, bad_out, bad_meter, snapshots;
    uint64_t checkpoints, mismatches, slow_settles, no_memory;
    uint64_t now_changes, stamped_changes, strip_changes, push_failed;
    uint64_t loud_checkpoints;
    float    peak;
    uint64_t epoch_ns;
    double   best_ns[MODE_COUNT_];     /* fastest epoch: mean ns per block */
    uint32_t epochs[MODE_COUNT_];
} soak;

static uint16_t track_input(const soak *s, uint32_t slot, uint32_t ch)
{
    if (slot == s->n_tracks - 1) return BM_NO_INPUT;   /* one track without an input */
    return (uint16_t)((slot + ch) % s->n_in);
}

static void fill_track_config(const soak *s, bm_ctl_msg *m, uint16_t slot, uint32_t channels)
{
    memset(m, 0, sizeof *m);
    m->frame = BM_FRAME_NOW;
    m->type = BM_CTL_TRACK_CONFIG;
    m->strip_kind = BM_STRIP_TRACK;
    m->strip = slot;
    m->value.u = channels;
    const uint16_t l = track_input(s, slot, 0);
    const uint16_t r = channels == 2 ? track_input(s, slot, 1) : BM_NO_INPUT;
    m->aux = (uint32_t)l | ((uint32_t)r << 16);
}

static void fill_bus_config(bm_ctl_msg *m, uint16_t slot, bool on)
{
    memset(m, 0, sizeof *m);
    m->frame = BM_FRAME_NOW;
    m->type = BM_CTL_BUS_CONFIG;
    m->strip_kind = BM_STRIP_BUS;
    m->strip = slot;
    m->value.u = on ? 1u : 0u;
}

/*
 * The mixer's rule for WHEN a parameter change happens (bm_mixer.h): at
 * once if it is due and nothing is waiting; otherwise it queues up behind
 * what is waiting, in frame order, "now" being the next block's first
 * frame.  `next` is that frame.
 */
static void shadow_param(soak *s, const bm_ctl_msg *m, bm_frames_t next)
{
    const bool later = m->frame != BM_FRAME_NOW && m->frame > next;
    if (!later && s->pend_n == 0) {
        shadow_apply(&s->sh, m);
        return;
    }
    bm_ctl_msg q = *m;
    if (!later) q.frame = next;
    uint32_t at = s->pend_n++;
    for (; at > 0 && s->pend[at - 1].frame > q.frame; at--) s->pend[at] = s->pend[at - 1];
    s->pend[at] = q;
}

/* Through the engine's control queue: handed to the mixer when the block
 * that starts at frame `next` begins. */
static void send_now(soak *s, const bm_ctl_msg *m, bm_frames_t next)
{
    if (!bm_ctlq_push(bm_engine_ctl_queue(s->engine), m)) s->push_failed++;
    if (m->type == BM_CTL_PARAM) shadow_param(s, m, next);
    else shadow_apply(&s->sh, m);
}

/* A random parameter change.  Values go beyond the ranges on purpose. */
static void random_param(soak *s, bm_ctl_msg *m)
{
    uint32_t *sd = &s->seed;
    const uint32_t who = rig_rand(sd) % 20;
    bm_strip_kind kind;
    uint16_t slot;
    bm_param p;
    uint8_t index = 0;
    float v;

    if (who < 15) {
        kind = BM_STRIP_TRACK;
        slot = (uint16_t)(rig_rand(sd) % s->n_tracks);
        switch (rig_rand(sd) % 10) {
        case 0: case 1: case 2: p = BM_PARAM_GAIN; v = rig_randf(sd, -66.0f, 14.0f); break;
        case 3: case 4: p = BM_PARAM_PAN; v = rig_randf(sd, -1.1f, 1.1f); break;
        case 5: p = BM_PARAM_MUTE; v = (float)(rig_rand(sd) % 4 == 0); break;
        case 6: p = BM_PARAM_SOLO; v = (float)(rig_rand(sd) % 6 == 0); break;
        case 7: p = BM_PARAM_TO_MASTER; v = (float)(rig_rand(sd) % 4 != 0); break;
        default: {
            /* a send, to a bus that exists (the mixer keeps a send to a bus
             * that does not for later; the shadow keeps things simple) */
            const uint8_t k = (uint8_t)(rig_rand(sd) % s->n_buses);
            if (!s->sh.b[k].on) {
                p = BM_PARAM_GAIN;
                v = rig_randf(sd, -30.0f, 6.0f);
            } else if (rig_rand(sd) % 3) {
                p = BM_PARAM_SEND;
                index = k;
                v = rig_randf(sd, -66.0f, 14.0f);
            } else {
                p = BM_PARAM_SEND_PRE;
                index = k;
                v = (float)(rig_rand(sd) & 1u);
            }
            break;
        }
        }
    } else if (who < 19) {
        kind = BM_STRIP_BUS;
        slot = (uint16_t)(rig_rand(sd) % s->n_buses);
        switch (rig_rand(sd) % 6) {
        case 0: case 1: p = BM_PARAM_GAIN; v = rig_randf(sd, -66.0f, 14.0f); break;
        case 2: case 3: p = BM_PARAM_PAN; v = rig_randf(sd, -1.1f, 1.1f); break;
        case 4: p = BM_PARAM_MUTE; v = (float)(rig_rand(sd) % 5 == 0); break;
        default: p = BM_PARAM_SOLO; v = (float)(rig_rand(sd) % 8 == 0); break;
        }
    } else {
        kind = BM_STRIP_MASTER;
        slot = 0;
        if (rig_rand(sd) % 4) {
            p = BM_PARAM_GAIN;
            v = rig_randf(sd, -30.0f, 13.0f);
        } else {
            p = BM_PARAM_MUTE;
            v = (float)(rig_rand(sd) % 8 == 0);
        }
    }
    *m = bm_ctl_param(kind, slot, p, index, v, BM_ORIGIN_UI);
}

/* A strip comes, goes or changes between mono and stereo. */
static void random_strip_change(soak *s, bm_frames_t frame)
{
    bm_ctl_msg m;
    if (rig_rand(&s->seed) % 3) {
        const uint16_t slot = (uint16_t)(rig_rand(&s->seed) % s->n_tracks);
        const uint32_t was = s->sh.t[slot].ch;
        uint32_t ch = rig_rand(&s->seed) % 3;
        if (ch == was) ch = was ? 0 : 1;
        fill_track_config(s, &m, slot, ch);
    } else {
        const uint16_t slot = (uint16_t)(rig_rand(&s->seed) % s->n_buses);
        fill_bus_config(&m, slot, !s->sh.b[slot].on);
    }
    send_now(s, &m, frame);
    s->strip_changes++;
}

static void make_changes(soak *s, bm_frames_t frame)
{
    uint32_t *sd = &s->seed;
    bm_ctl_msg m;

    /* A strip change only while no stamped change is waiting, and none is
     * made in the same block: then the shadow never has to know how far a
     * strip's fade-out has come when a stamped change meets it. */
    if (s->pend_n == 0 && rig_rand(sd) % 300 == 0) {
        random_strip_change(s, frame);
    } else if (rig_rand(sd) % 3 == 0) {
        /* Stamped changes go to the mixer directly, as the engine hands
         * them over while a take plays: with their engine frame. */
        const uint32_t n = 1 + rig_rand(sd) % 2;
        for (uint32_t i = 0; i < n && s->pend_n < SHADOW_PEND - 8; i++) {
            random_param(s, &m);
            m.origin = BM_ORIGIN_AUTOMATION;
            m.frame = frame + rig_rand(sd) % (STAMP_AHEAD * s->block);
            bm_mixer_rt_apply(s->mixer, &m);
            shadow_param(s, &m, frame);
            s->stamped_changes++;
        }
    }
    const uint32_t n = s->pend_n < SHADOW_PEND - 8 ? rig_rand(sd) % 4 : 0;
    for (uint32_t i = 0; i < n; i++) {
        random_param(s, &m);
        send_now(s, &m, frame);
        s->now_changes++;
    }
}

/* The stamped changes the mixer applies while it mixes this block. */
static void shadow_due(soak *s, bm_frames_t frame)
{
    uint32_t done = 0;
    while (done < s->pend_n && s->pend[done].frame < frame + s->block) {
        shadow_apply(&s->sh, &s->pend[done]);
        done++;
    }
    s->pend_n -= done;
    memmove(s->pend, s->pend + done, s->pend_n * sizeof s->pend[0]);
}

static float noise1(soak *s)
{
    return (float)(int32_t)rig_rand(&s->noise) / 2147483648.0f;
}

/* A random denormal, made from its bits: arithmetic on denormals is the
 * very thing that is slow, and the test must not stall itself. */
static float random_denormal(soak *s)
{
    uint32_t bits = rig_rand(&s->noise) & 0x807FFFFFu;   /* sign and mantissa, exponent 0 */
    float f;
    memcpy(&f, &bits, sizeof f);
    return f;
}

/* The decaying tail is computed once, for the same reason. */
static bool make_tail(soak *s)
{
    enum { MAX = 8192 };
    s->tail = malloc(MAX * sizeof(float));
    if (!s->tail) return false;
    float v = 0.5f;
    uint32_t n = 0;
    for (; n < MAX && v >= 1e-44f; n++, v *= 0.97f) s->tail[n] = (n & 1u) ? v : -v;
    s->tail_len = n;
    return fpclassify(s->tail[n - 1]) == FP_SUBNORMAL;
}

/* This block's inputs for the epoch's kind `mode`. */
static void make_inputs(soak *s, const bm_audio_block *blk, int mode)
{
    for (uint32_t c = 0; c < s->n_in; c++) {
        s->in[c] = blk->in[c];
        float *h = s->hostile + (size_t)c * s->block;
        int kind = -1;                                 /* -1 = the clean signal */
        if (mode == MODE_MIXED && c < 3) kind = (int)c;
        if (mode == MODE_DENORMAL) kind = (int)(c & 1u);
        if (kind < 0) continue;
        s->in[c] = h;
        for (uint32_t i = 0; i < s->block; i++) {
            if (kind == 0) {
                h[i] = random_denormal(s);             /* denormals throughout */
            } else if (kind == 1) {
                h[i] = s->tail[s->tail_pos];           /* a decaying tail, struck again */
                if (++s->tail_pos >= s->tail_len) s->tail_pos = 0;
            } else {
                const uint32_t r = rig_rand(&s->noise) % 61;
                h[i] = r == 0 ? NAN : r == 1 ? INFINITY : r == 2 ? -INFINITY
                     : r == 3 ? 1e30f : r == 4 ? random_denormal(s) : 0.25f * noise1(s);
            }
        }
    }
}

static void check_snapshot(soak *s)
{
    const bm_meter_snapshot *sn = &s->snap;
    uint32_t bad = 0;
    bad += rig_bad_samples(&sn->track_in[0][0], BM_MAX_TRACKS * 2);
    bad += rig_bad_samples(&sn->track_out[0][0], BM_MAX_TRACKS * 2);
    bad += rig_bad_samples(&sn->bus_out[0][0], BM_MAX_BUSES * 2);
    bad += rig_bad_samples(sn->master_out, 2);
    bad += rig_bad_samples(&sn->track_in_rms[0][0], BM_MAX_TRACKS * 2);
    bad += rig_bad_samples(&sn->track_out_rms[0][0], BM_MAX_TRACKS * 2);
    bad += rig_bad_samples(&sn->bus_out_rms[0][0], BM_MAX_BUSES * 2);
    bad += rig_bad_samples(sn->master_out_rms, 2);
    /* an RMS is never above its peak, a level never negative */
    for (uint32_t i = 0; i < BM_MAX_TRACKS; i++)
        for (uint32_t c = 0; c < 2; c++) {
            if (sn->track_in_rms[i][c] > sn->track_in[i][c] * 1.0001f) bad++;
            if (sn->track_out_rms[i][c] > sn->track_out[i][c] * 1.0001f) bad++;
            if (sn->track_in[i][c] < 0.0f || sn->track_out[i][c] < 0.0f) bad++;
        }
    for (uint32_t c = 0; c < 2; c++)
        if (sn->master_out_rms[c] > sn->master_out[c] * 1.0001f) bad++;
    s->bad_meter += bad;
    s->snapshots++;
}

/* The drift test: a mixer made from the parameter values alone must give
 * this block the same samples as the one that has been running. */
static void checkpoint(soak *s, const bm_audio_block *blk)
{
    s->checkpoints++;
    bm_mixer *ref = shadow_make_mixer(&s->sh, s->rate, s->block);
    if (!ref) {
        s->no_memory++;
        return;
    }
    bm_mix_io *io = &s->io;
    memset(io, 0, sizeof *io);
    io->nframes = s->block;
    for (uint32_t t = 0; t < s->n_tracks; t++)
        for (uint32_t c = 0; c < s->sh.t[t].ch; c++) {
            const uint16_t in = track_input(s, t, c);
            io->track_in[t][c] = in < s->n_in ? s->in[in] : NULL;
        }
    /* let its fade-in pass ... */
    io->out_left = s->scratch[0];
    io->out_right = s->scratch[1];
    for (uint32_t i = 0; i < 1000 && !bm_mixer_rt_settled(ref); i++) {
        bm_mixer_rt_process(ref, io);
        io->frame += s->block;
    }
    /* ... then the block the engine has just mixed */
    io->out_left = s->ref_out[0];
    io->out_right = s->ref_out[1];
    bm_mixer_rt_process(ref, io);
    bm_mixer_destroy(ref);

    const size_t bytes = (size_t)s->block * sizeof(float);
    if (memcmp(s->ref_out[0], blk->out[0], bytes) != 0 ||
        memcmp(s->ref_out[1], blk->out[1], bytes) != 0)
        s->mismatches++;
    for (uint32_t i = 0; i < s->block; i++)
        if (fabsf(blk->out[0][i]) > 1e-4f || fabsf(blk->out[1][i]) > 1e-4f) {
            s->loud_checkpoints++;                     /* it compared a signal, not silence */
            break;
        }
}

static void soak_process(void *user, const bm_audio_block *blk)
{
    soak *s = user;

    /* 1. changes, unless a checkpoint is being prepared */
    const bool settled = s->quiet && s->pend_n == 0 && bm_mixer_rt_settled(s->mixer);
    if (!s->quiet) make_changes(s, blk->frame);
    shadow_due(s, blk->frame);

    /* 2. the block (the one that will be compared gets clean inputs, so
     * that there is a signal to compare) */
    make_inputs(s, blk, settled ? MODE_CLEAN : s->mode);
    bm_audio_block mine = *blk;
    mine.in = s->in;
    const uint64_t t0 = bm_time_ns();
    bm_engine_process(s->engine, &mine);
    s->epoch_ns += bm_time_ns() - t0;
    s->blocks++;

    /* 3. what came out */
    for (uint32_t c = 0; c < 2; c++) {
        s->bad_out += rig_bad_samples(blk->out[c], blk->nframes);
        for (uint32_t i = 0; i < blk->nframes; i++)
            if (fabsf(blk->out[c][i]) > s->peak) s->peak = fabsf(blk->out[c][i]);
    }
    while (bm_engine_read_meters(s->engine, &s->snap)) check_snapshot(s);

    /* 4. the epoch */
    s->epoch_blocks++;
    if (!s->quiet) {
        if (s->epoch_blocks >= EPOCH_BLOCKS) {
            s->quiet = true;
            s->quiet_blocks = 0;
        }
        return;
    }
    if (!settled) {
        /* Whatever was moving has, at most, a stamped change STAMP_AHEAD
         * blocks away and then the longest ramp to go. */
        const uint32_t longest = bm_mixer_ramp_frames(s->mixer, BM_PARAM_GAIN);
        if (++s->quiet_blocks > STAMP_AHEAD + longest / s->block + 2) s->slow_settles++;
        return;
    }
    /* This block was mixed with settled gains: compare, and start the next
     * epoch with the next kind of input. */
    checkpoint(s, &mine);
    const double mean = (double)s->epoch_ns / (double)s->epoch_blocks;
    if (s->epochs[s->mode] == 0 || mean < s->best_ns[s->mode]) s->best_ns[s->mode] = mean;
    s->epochs[s->mode]++;
    s->mode = (s->mode + 1) % MODE_COUNT_;
    s->quiet = false;
    s->epoch_blocks = 0;
    s->epoch_ns = 0;
}

static double env_number(const char *name, double fallback, double lo, double hi)
{
    const char *e = getenv(name);
    if (!e || !*e) return fallback;
    const double v = strtod(e, NULL);
    return v >= lo && v <= hi ? v : fallback;
}

BM_TEST(hours_of_random_changes)
{
    const double hours = env_number("BM_SOAK_HOURS", SOAK_SANITIZED ? 0.1 : 2.0, 0.001, 1000.0);
    static soak s;
    memset(&s, 0, sizeof s);
    s.rate = (uint32_t)env_number("BM_SOAK_RATE", 48000, 8000, 192000);
    s.block = (uint32_t)env_number("BM_SOAK_BLOCK", 256, 16, BM_MAX_BLOCK);
    s.n_tracks = (uint32_t)env_number("BM_SOAK_TRACKS", 16, 2, BM_MAX_TRACKS);
    s.n_buses = s.n_tracks >= 32 ? BM_MAX_BUSES : 4;
    s.n_in = 16;
    s.seed = (uint32_t)env_number("BM_SOAK_SEED", 20261203, 1, 4294967295.0);
    s.noise = 0x9E3779B9u;
    BM_REQUIRE(make_tail(&s));
    const uint64_t total = (uint64_t)(hours * 3600.0 * (double)s.rate);

    bm_dummy_options opt;
    memset(&opt, 0, sizeof opt);
    opt.pace = BM_DUMMY_PACE_FAST;
    opt.signal = BM_DUMMY_SIG_SINE;      /* a different pitch on every input */
    opt.amplitude = 0.25f;
    opt.n_devices = 1;
    opt.in_channels[0] = (uint16_t)s.n_in;
    opt.total_frames = total;
    bm_audio_backend *backend = bm_audio_dummy_create(&opt);
    s.engine = bm_engine_create();
    BM_REQUIRE(backend && s.engine);

    bm_audio_config cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.sample_rate = s.rate;
    cfg.block_frames = s.block;
    cfg.process = soak_process;
    cfg.user = &s;
    bm_audio_stream_info info;
    BM_REQUIRE(backend->vt->open(backend, &cfg, &info) == BM_OK);
    BM_REQUIRE(info.n_in == s.n_in && info.n_out >= 2 && info.block_frames == s.block);

    bm_mixer_config mc = { info.sample_rate, info.block_frames };
    s.mixer = bm_mixer_create(&mc);
    s.hostile = calloc((size_t)s.n_in * s.block, sizeof(float));
    for (int c = 0; c < 2; c++) {
        s.ref_out[c] = calloc(s.block, sizeof(float));
        s.scratch[c] = calloc(s.block, sizeof(float));
    }
    BM_REQUIRE(s.mixer && s.hostile && s.ref_out[0] && s.ref_out[1] && s.scratch[0] && s.scratch[1]);
    bm_engine_modules mods = { s.mixer, NULL, NULL, NULL };
    BM_REQUIRE(bm_engine_prepare(s.engine, &info, &mods) == BM_OK);

    /* The session: every track and half of the buses on, the first block
     * applies it. */
    bm_ctl_msg m;
    for (uint16_t k = 0; k < s.n_buses / 2; k++) {
        fill_bus_config(&m, k, true);
        send_now(&s, &m, 0);
    }
    for (uint16_t t = 0; t < s.n_tracks; t++) {
        fill_track_config(&s, &m, t, 1 + (t & 1u));
        send_now(&s, &m, 0);
        m = bm_ctl_param(BM_STRIP_TRACK, t, BM_PARAM_SEND, (uint8_t)(t % (s.n_buses / 2)), -6.0f,
                         BM_ORIGIN_INTERNAL);
        send_now(&s, &m, 0);
    }

    const uint64_t t0 = bm_time_ns();
    BM_REQUIRE(backend->vt->start(backend) == BM_OK);
    BM_CHECK(bm_audio_dummy_wait(backend, 0) == BM_OK);
    backend->vt->stop(backend);
    const double wall = (double)(bm_time_ns() - t0) / 1e9;

    bm_engine_stats st;
    bm_engine_get_stats(s.engine, &st);
    const double audio_s = (double)st.frames / (double)s.rate;
    printf("   mixer soak: %.2f h of audio (%u tracks, %u buses, block %u, %u Hz) in %.1f s, "
           "%.0fx real time\n", audio_s / 3600.0, (unsigned)s.n_tracks, (unsigned)s.n_buses,
           (unsigned)s.block, (unsigned)s.rate, wall, wall > 0.0 ? audio_s / wall : 0.0);
    printf("   changes: %llu now, %llu stamped, %llu strips on/off; %llu checkpoints "
           "(%llu with signal), %llu meter snapshots, output peak %.2f\n",
           (unsigned long long)s.now_changes, (unsigned long long)s.stamped_changes,
           (unsigned long long)s.strip_changes, (unsigned long long)s.checkpoints,
           (unsigned long long)s.loud_checkpoints, (unsigned long long)s.snapshots,
           (double)s.peak);
    printf("   us per block: clean %.2f, 3 dirty channels %.2f, all denormal %.2f\n",
           s.best_ns[MODE_CLEAN] / 1e3, s.best_ns[MODE_MIXED] / 1e3,
           s.best_ns[MODE_DENORMAL] / 1e3);

    /* every frame went through */
    BM_CHECK(st.frames >= total);
    BM_CHECK_EQ_U(st.frames, s.blocks * s.block);
    BM_CHECK_EQ_U(st.xruns, 0);
    BM_CHECK_EQ_U(st.ctl_dropped, 0);
    BM_CHECK_EQ_U(s.push_failed, 0);
    BM_CHECK_EQ_U(bm_mixer_timed_overflows(s.mixer), 0);
    /* no NaN, no Inf, no denormal: in the output and in the meters */
    BM_CHECK_EQ_U(s.bad_out, 0);
    BM_CHECK_EQ_U(s.bad_meter, 0);
    BM_CHECK(s.snapshots > 0);
    BM_CHECK(s.peak > 0.05f && s.peak < 1e4f);
    /* no drift: every checkpoint matched a mixer made from the values */
    BM_CHECK(s.checkpoints >= 3);
    BM_CHECK_EQ_U(s.mismatches, 0);
    BM_CHECK_EQ_U(s.no_memory, 0);
    BM_CHECK(s.loud_checkpoints * 4 >= s.checkpoints);
    /* every ramp ends when it should */
    BM_CHECK_EQ_U(s.slow_settles, 0);
    /* no denormal stall: dirty input costs about what clean input costs
     * (a stall is tens of times slower) */
    if (s.epochs[MODE_CLEAN] >= 2 && s.epochs[MODE_MIXED] >= 2 && s.epochs[MODE_DENORMAL] >= 2) {
        BM_CHECK(s.best_ns[MODE_MIXED] <= 3.0 * s.best_ns[MODE_CLEAN]);
        BM_CHECK(s.best_ns[MODE_DENORMAL] <= 3.0 * s.best_ns[MODE_CLEAN]);
    } else {
        printf("   (too short to compare the time per kind of input)\n");
    }

    backend->vt->destroy(backend);
    bm_engine_destroy(s.engine);
    bm_mixer_destroy(s.mixer);
    free(s.hostile);
    free(s.tail);
    for (int c = 0; c < 2; c++) {
        free(s.ref_out[c]);
        free(s.scratch[c]);
    }
}

BM_TEST_MAIN("mixer_soak", BM_CASE(hours_of_random_changes))
