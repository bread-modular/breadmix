/*
 * test_integration_rig.h - the whole daemon in one process, for the
 * integration tests: dummy audio backend (counter signal, blocks stepped
 * by the test), dummy MIDI backend, bm_app with every module, the server
 * with the real page.  Nothing below bm_app is touched by the test: tracks,
 * buses, learn, record, play and seek go through bm_app's calls, the
 * controller's bytes through the MIDI backend, and the audio thread is the
 * thread that steps the blocks.
 *
 * What makes the result checkable to the sample:
 *
 *   - The inputs are the counter signal: every sample an exact 24-bit
 *     number that says which frame and channel it is.
 *   - The controller is a pure function of the move number (ir_move_*):
 *     which block a move is made in, which parameter, which value.  A move
 *     that is injected before block b of a take is applied by the engine at
 *     take frame 256 b, so the log and the .mid can be compared with the
 *     function, to the frame.
 *   - The audio callback is wrapped (a backend in front of the dummy): it
 *     times every block and keeps a hash of the two output channels of
 *     every block of the take.  A play of the take must give the same
 *     hashes: the mix that was heard, bit for bit.
 *   - The moves come densely for 56 blocks and rest for 8 (43 ms), so
 *     that every ramp of the mixer (20 ms) ends once per 341 ms: from then
 *     on the gains of a play that started anywhere are exactly those of
 *     the recording.  (Without a rest a ramp that is restarted every 10 ms
 *     only comes closer and closer.)
 *
 * Include after bm_test.h, bm_test_util.h, test_recorder_util.h.
 */
#ifndef BM_TEST_INTEGRATION_RIG_H
#define BM_TEST_INTEGRATION_RIG_H

#include "breadmix/bm_app.h"
#include "breadmix/bm_audio_dummy.h"
#include "breadmix/bm_midi_backend.h"
#include "breadmix/bm_platform.h"
#include "breadmix/bm_server.h"
#include "breadmix/bm_util.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define IR_RATE        48000u
#define IR_BLOCK       256u
#define IR_MAX_CC      112u
#define IR_CYCLE       64u        /* blocks */
#define IR_BUSY        56u        /* of which moves are made in */
#define IR_PER_BLOCK   30u        /* moves in such a block */
#define IR_SETTLE      (2u * IR_CYCLE)   /* blocks after a play began that are not compared */

/* ---- the controller: move number -> block, parameter, value -------------- */

static inline uint64_t ir_moves_before(uint64_t block)
{
    const uint64_t cyc = block / IR_CYCLE, in = block % IR_CYCLE;
    return (cyc * IR_BUSY + (in < IR_BUSY ? in : IR_BUSY)) * IR_PER_BLOCK;
}

static inline uint64_t ir_block_of(uint64_t move)
{
    const uint64_t busy = move / IR_PER_BLOCK;            /* the n-th busy block */
    return busy / IR_BUSY * IR_CYCLE + busy % IR_BUSY;
}

/* A sweep up and down the whole range, every parameter at its own phase;
 * two moves of one parameter never have the same value. */
static inline uint8_t ir_cc_value(uint64_t move, uint32_t n_cc)
{
    const uint32_t p = (uint32_t)(move % n_cc);
    const uint32_t x = (uint32_t)((move / n_cc + p * 5u) % 254u);
    return (uint8_t)(x < 127 ? x : 254 - x);
}

/* ---- block times --------------------------------------------------------- */

#define IR_HIST 4000u             /* 250 ns a bucket: up to 1 ms, the rest in the last */

/*
 * The test's thread plays the audio thread at normal priority and as fast
 * as it can, next to whatever else the machine does: the scheduler takes
 * the CPU from it now and then, for milliseconds.  That is not the code's
 * time.  Where the OS counts per thread (bm_thread_self_usage), a block
 * during which the thread was preempted is counted apart with its time
 * (pre_*), and the histogram and the worst are those of the blocks that
 * ran undisturbed.  The two things the code must never do in a block are
 * counted over all of them: wait (a lock, a sleep, a read) and take a page
 * fault.
 */
typedef struct ir_times {
    uint32_t hist[IR_HIST];
    uint64_t n, worst_ns, sum_ns, worst_block;
    uint64_t pre_n, pre_worst_ns;         /* blocks with the CPU taken away */
    uint64_t waits, faults, reads;        /* inside blocks, all of them */
    bool     usage;                       /* the OS counts per thread */
} ir_times;

static inline void ir_times_add(ir_times *t, uint64_t ns, uint64_t block, const bm_thread_usage *u0,
                                const bm_thread_usage *u1)
{
    if (u0 && u1) {
        t->usage = true;
        t->waits += u1->waits - u0->waits;
        t->faults += u1->page_faults - u0->page_faults;
        t->reads += u1->page_reads - u0->page_reads;
        if (u1->preempted != u0->preempted) {
            t->pre_n++;
            if (ns > t->pre_worst_ns) t->pre_worst_ns = ns;
            return;
        }
    }
    const uint64_t b = ns / 250u;
    t->hist[b < IR_HIST ? b : IR_HIST - 1]++;
    t->n++;
    t->sum_ns += ns;
    if (ns > t->worst_ns) t->worst_ns = ns, t->worst_block = block;
}

/* The time below which the fraction q of all blocks stayed, in microseconds. */
static inline double ir_times_quantile(const ir_times *t, double q)
{
    const uint64_t want = (uint64_t)ceil(q * (double)t->n);
    uint64_t seen = 0;
    for (uint32_t b = 0; b < IR_HIST; b++) {
        seen += t->hist[b];
        if (seen >= want) return (double)(b + 1) * 0.25;
    }
    return (double)t->worst_ns / 1000.0;
}

/* ---- the rig -------------------------------------------------------------- */

typedef enum ir_tap { IR_TAP_OFF = 0, IR_TAP_RECORD, IR_TAP_COMPARE } ir_tap;

typedef struct ir_cc {
    uint8_t  kind, param;         /* bm_strip_kind, bm_param */
    uint32_t id, bus;             /* strip id; bus id for a send */
    uint32_t in_strip;            /* index of its strip in the order tracks, buses, master */
    uint8_t  mid_cc;              /* its controller in automation.mid */
} ir_cc;

typedef struct irig {
    bm_audio_backend    tap;      /* what bm_app is given: must be first */
    bm_audio_backend   *dummy;
    bm_audio_process_fn inner;
    void               *inner_user;

    bm_midi_backend *midi;
    bm_app          *app;
    bm_server       *server;
    char             root[BM_PATH_LEN];      /* sessions root */
    char             session[BM_PATH_LEN];

    uint32_t n_tracks, n_buses;
    uint32_t track_id[BM_MAX_TRACKS], bus_id[BM_MAX_BUSES];
    uint8_t  track_ch[BM_MAX_TRACKS];
    uint32_t track_in[BM_MAX_TRACKS];        /* first input channel */
    uint32_t n_in;
    uint32_t n_cc;
    ir_cc    cc[IR_MAX_CC];

    /* the audio thread (= the thread that steps) */
    uint64_t  blocks;             /* stepped since the engine started */
    ir_tap    tap_mode;
    ir_times  times;
    uint64_t *hash;               /* of every block of the take */
    uint64_t  hash_cap, rec_i;
    bool      was_playing;
    bool      stop_coming;        /* set by the test before it stops or moves a play: */
                                  /* the fade-out is not the recording's mix        */
    uint64_t  next_pos, skip_blocks;
    uint64_t  checked, differ, first_differ, plays_seen, unaligned;
    uint64_t  differ_at[8], differ_play[8], play_from;      /* the first few, for a message */
    bm_status st;                 /* scratch */
} irig;

static inline uint64_t ir_hash_block(const bm_audio_block *blk)
{
    uint64_t h = 1469598103934665603ull;
    for (uint32_t c = 0; c < 2 && c < blk->n_out; c++) {
        const bm_sample_t *s = blk->out[c];
        for (uint32_t i = 0; i < blk->nframes; i++) {
            uint32_t u;
            memcpy(&u, &s[i], 4);
            if ((u << 1) == 0) u = 0;         /* -0 is 0 */
            h = (h ^ u) * 1099511628211ull;
        }
    }
    return h;
}

static inline void ir_process(void *user, const bm_audio_block *blk)
{
    irig *r = user;
    bm_thread_usage u0, u1;
    const bool usage = bm_thread_self_usage(&u0) == BM_OK;
    const uint64_t t0 = bm_time_ns();
    r->inner(r->inner_user, blk);
    const uint64_t ns = bm_time_ns() - t0;
    if (usage && bm_thread_self_usage(&u1) == BM_OK) ir_times_add(&r->times, ns, r->blocks, &u0, &u1);
    else ir_times_add(&r->times, ns, r->blocks, NULL, NULL);
    r->blocks++;

    if (r->tap_mode == IR_TAP_RECORD) {
        if (r->rec_i < r->hash_cap) r->hash[r->rec_i] = ir_hash_block(blk);
        r->rec_i++;
    } else if (r->tap_mode == IR_TAP_COMPARE) {
        /* Which take frames did this block play?  As the engine says. */
        bm_app_get_status(r->app, &r->st);
        const bm_engine_stats *es = &r->st.engine;
        const uint32_t n = blk->nframes;
        const bool playing = es->transport_state == BM_TRANSPORT_PLAYING;
        const bool moved = playing || (r->was_playing && es->transport_frame == r->next_pos + n);
        if (moved && es->transport_frame >= n) {
            const uint64_t pos = es->transport_frame - n;
            if (!r->was_playing || pos != r->next_pos) {
                r->skip_blocks = IR_SETTLE;         /* a play began in this block */
                r->plays_seen++;
                r->play_from = pos;
                r->stop_coming = false;
            }
            if (pos % IR_BLOCK) {
                r->unaligned++;
            } else if (r->skip_blocks) {
                r->skip_blocks--;
            } else if (r->stop_coming) {
                /* fading out */
            } else if (pos / IR_BLOCK + 4 < r->rec_i) {      /* not the fade at the very end */
                r->checked++;
                if (ir_hash_block(blk) != r->hash[pos / IR_BLOCK]) {
                    if (!r->differ) r->first_differ = pos;
                    if (r->differ < 8) r->differ_at[r->differ] = pos, r->differ_play[r->differ] = r->play_from;
                    r->differ++;
                }
            }
            r->next_pos = es->transport_frame;
        }
        r->was_playing = playing;
    }
}

/* The backend in front of the dummy: everything is handed on, the callback
 * is ours. */
static inline int ir_enumerate(bm_audio_backend *b, bm_audio_device_info *out, int max)
{
    irig *r = (irig *)b;
    return r->dummy->vt->enumerate(r->dummy, out, max);
}
static inline int ir_open(bm_audio_backend *b, const bm_audio_config *cfg, bm_audio_stream_info *info)
{
    irig *r = (irig *)b;
    bm_audio_config c = *cfg;
    r->inner = cfg->process;
    r->inner_user = cfg->user;
    c.process = ir_process;
    c.user = r;
    r->blocks = 0;
    return r->dummy->vt->open(r->dummy, &c, info);
}
static inline int ir_start(bm_audio_backend *b) { irig *r = (irig *)b; return r->dummy->vt->start(r->dummy); }
static inline int ir_stop(bm_audio_backend *b) { irig *r = (irig *)b; return r->dummy->vt->stop(r->dummy); }
static inline void ir_close(bm_audio_backend *b) { irig *r = (irig *)b; r->dummy->vt->close(r->dummy); }
static inline void ir_get_stats(bm_audio_backend *b, bm_audio_stats *out)
{
    irig *r = (irig *)b;
    r->dummy->vt->get_stats(r->dummy, out);
}
static inline void ir_destroy(bm_audio_backend *b) { (void)b; }

static const bm_audio_backend_vtbl k_ir_vtbl = {
    "dummy", ir_enumerate, ir_open, ir_start, ir_stop, ir_close, ir_get_stats, ir_destroy,
};

/* One block, on this thread. */
static inline bool ir_step(irig *r)
{
    return bm_audio_dummy_step(r->dummy, 1) == 1;
}

static inline bool ir_steps(irig *r, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++)
        if (!ir_step(r)) return false;
    return true;
}

/* Steps blocks until `cond` holds for the transport; at most `max` blocks,
 * with a little time for the other threads between them. */
typedef bool (*ir_cond)(const bm_transport_info *t, void *user);

static inline bool ir_step_until(irig *r, ir_cond cond, void *user, uint32_t max)
{
    bm_transport_info t;
    for (uint32_t i = 0; i < max; i++) {
        bm_app_get_transport(r->app, &t);
        if (cond(&t, user)) return true;
        if (!ir_step(r)) return false;
        if (i % 8 == 7) bm_sleep_ns(200 * 1000);
    }
    return false;
}

static inline bool ir_is_stopped(const bm_transport_info *t, void *user)
{
    (void)user;
    return t->state == BM_TRANSPORT_STOPPED && t->recording_take == 0;
}
static inline bool ir_is_recording(const bm_transport_info *t, void *user)
{
    (void)user;
    return t->state == BM_TRANSPORT_RECORDING;
}

/* Steps until the engine itself plays (its position runs). */
static inline bool ir_play_runs(irig *r)
{
    for (int i = 0; i < 20000; i++) {
        bm_app_get_status(r->app, &r->st);
        if (r->st.engine.transport_state == BM_TRANSPORT_PLAYING) return true;
        if (!ir_step(r)) return false;
        if (i % 4 == 3) bm_sleep_ns(200 * 1000);
    }
    return false;
}

/* A controller message on port 0, channel 1. */
static inline bool ir_send_cc(irig *r, uint8_t cc, uint8_t value)
{
    const uint8_t b[3] = { 0xB0, cc, value };
    return bm_midi_dummy_inject(r->midi, 0, b, 3) == BM_OK;
}

/* The moves of take block `b`, as bytes with running status. */
static inline bool ir_inject_block(irig *r, uint64_t b)
{
    uint8_t bytes[1 + 2 * IR_PER_BLOCK];
    size_t n = 0;
    const uint64_t first = ir_moves_before(b), end = ir_moves_before(b + 1);
    if (first == end) return true;
    bytes[n++] = 0xB0;
    for (uint64_t i = first; i < end; i++) {
        bytes[n++] = (uint8_t)(i % r->n_cc);
        bytes[n++] = ir_cc_value(i, r->n_cc);
    }
    return bm_midi_dummy_inject(r->midi, 0, bytes, n) == BM_OK;
}

/*
 * Starts the daemon: `n_tracks` tracks named T01.. on the counter signal
 * (bit t of stereo_mask: track t is stereo), the engine running, the
 * server on a port of its own (`web` NULL = no server).  `hash_blocks`:
 * room for the hashes of that many blocks of a take.  Without
 * `make_tracks` the card has the inputs for them and the mixer is empty,
 * as a daemon is that will open a session.
 */
static inline bool ir_open_rig(irig *r, const char *root, const char *web, uint32_t n_tracks,
                               uint64_t stereo_mask, uint64_t hash_blocks, bool make_tracks)
{
    memset(r, 0, sizeof *r);
    bm_platform_init();
    bm_strlcpy(r->root, root, sizeof r->root);
    r->n_tracks = n_tracks;
    for (uint32_t t = 0; t < n_tracks; t++) {
        r->track_ch[t] = (stereo_mask >> t) & 1u ? 2 : 1;
        r->track_in[t] = r->n_in;
        r->n_in += r->track_ch[t];
    }
    bm_dummy_options o;
    memset(&o, 0, sizeof o);
    o.pace = BM_DUMMY_PACE_MANUAL;
    o.signal = BM_DUMMY_SIG_COUNTER;
    o.n_devices = 1;
    o.in_channels[0] = (uint16_t)r->n_in;
    r->dummy = bm_audio_dummy_create(&o);
    r->midi = bm_midi_dummy_create();
    r->tap.vt = &k_ir_vtbl;
    r->hash_cap = hash_blocks;
    r->hash = calloc(hash_blocks ? hash_blocks : 1, sizeof *r->hash);
    if (r->hash) bm_mem_touch(r->hash, (size_t)(hash_blocks ? hash_blocks : 1) * sizeof *r->hash);   /* not memory that grows */
    if (!r->dummy || !r->midi || !r->hash) return false;
    bm_mem_touch(r->hash, (size_t)(hash_blocks ? hash_blocks : 1) * sizeof *r->hash);

    bm_app_config ac = { &r->tap, r->midi, r->root, NULL };
    r->app = bm_app_create(&ac);
    if (!r->app) return false;
    bm_settings set = { .sample_rate = BM_DEFAULT_SAMPLE_RATE, .bit_depth = BM_DEFAULT_BIT_DEPTH,
                        .block_frames = BM_DEFAULT_BLOCK_FRAMES, .n_devices = 1,
                        .devices = { { .id = "dummy:0" } }, .clock_master = "dummy:0" };
    if (bm_app_set_settings(r->app, &set) != BM_OK) return false;
    for (uint32_t t = 0; make_tracks && t < n_tracks; t++) {
        char name[16];
        bm_input_ref in;
        memset(&in, 0, sizeof in);
        bm_strlcpy(in.device, "dummy:0", sizeof in.device);
        in.channel = (uint16_t)r->track_in[t];
        snprintf(name, sizeof name, "T%02u", (unsigned)t + 1);
        if (bm_app_track_add(r->app, name, r->track_ch[t], &in, &r->track_id[t]) != BM_OK) return false;
    }
    if (bm_app_engine_start(r->app) != BM_OK) return false;
    if (web) {
        bm_server_config sc;
        memset(&sc, 0, sizeof sc);
        sc.app = r->app;
        sc.web_root = web;
        r->server = bm_server_create(&sc);
        if (!r->server || bm_server_start(r->server) != BM_OK) return false;
    }
    return ir_steps(r, 8);
}

static inline void ir_close_rig(irig *r)
{
    bm_server_destroy(r->server);
    bm_app_destroy(r->app);
    if (r->midi) r->midi->vt->destroy(r->midi);
    if (r->dummy) r->dummy->vt->destroy(r->dummy);
    free(r->hash);
    r->server = NULL;
    r->app = NULL;
    r->midi = NULL;
    r->dummy = NULL;
    r->hash = NULL;
}

/* Reads ids and names back from the model, as a daemon that has just
 * opened a session has them. */
static inline bool ir_read_model(irig *r, bm_model *m)
{
    bm_app_get_model(r->app, m);
    if (m->n_tracks != r->n_tracks) return false;
    r->n_buses = m->n_buses;
    for (uint32_t t = 0; t < m->n_tracks; t++) r->track_id[t] = m->tracks[t].id;
    for (uint32_t b = 0; b < m->n_buses; b++) r->bus_id[b] = m->buses[b].id;
    bm_strlcpy(r->session, m->session_dir, sizeof r->session);
    return true;
}

/* The table of controllers: every fader and every send, in this order:
 * track faders, sends (track by track, bus by bus), bus faders, master. */
static inline void ir_cc_table(irig *r)
{
    uint32_t n = 0;
    for (uint32_t t = 0; t < r->n_tracks; t++)
        r->cc[n++] = (ir_cc){ BM_STRIP_TRACK, BM_PARAM_GAIN, r->track_id[t], 0, t, 7 };
    for (uint32_t t = 0; t < r->n_tracks; t++)
        for (uint32_t b = 0; b < r->n_buses; b++)
            r->cc[n++] = (ir_cc){ BM_STRIP_TRACK, BM_PARAM_SEND, r->track_id[t], r->bus_id[b], t, (uint8_t)(20 + b) };
    for (uint32_t b = 0; b < r->n_buses; b++)
        r->cc[n++] = (ir_cc){ BM_STRIP_BUS, BM_PARAM_GAIN, r->bus_id[b], 0, r->n_tracks + b, 7 };
    r->cc[n++] = (ir_cc){ BM_STRIP_MASTER, BM_PARAM_GAIN, 0, 0, r->n_tracks + r->n_buses, 7 };
    r->n_cc = n;
}

/* Binds controller p to parameter p by learn: arm, move the controller,
 * and the mapping is there. */
static inline bool ir_learn_all(irig *r)
{
    bm_model *m = malloc(sizeof *m);
    bool ok = m != NULL;
    for (uint32_t p = 0; ok && p < r->n_cc; p++) {
        const ir_cc *c = &r->cc[p];
        ok = bm_app_midi_learn(r->app, (bm_strip_kind)c->kind, c->id, (bm_param)c->param, c->bus) == BM_OK &&
             ir_send_cc(r, (uint8_t)p, 64);
        bm_midi_mapping t;
        for (int i = 0; ok && i < 2000 && bm_app_midi_learning(r->app, &t); i++) bm_sleep_ns(100 * 1000);
        bm_app_get_model(r->app, m);
        ok = ok && m->n_mappings == p + 1;
    }
    free(m);
    return ok;
}

/* ---- pacing ---------------------------------------------------------------- */

/* While recording faster than real time: not more than half full, neither
 * the recorder's ring nor the log's queue. */
static inline void ir_wait_for_disk(irig *r, uint64_t *waited_ns)
{
    for (;;) {
        bm_app_get_status(r->app, &r->st);
        if (r->st.rec.ring_fill <= 0.5f && r->st.automation_fill <= 0.5f) return;
        const uint64_t t0 = bm_time_ns();
        bm_sleep_ns(500 * 1000);
        if (waited_ns) *waited_ns += bm_time_ns() - t0;
    }
}

/* While playing faster than real time: only when the reader has delivered. */
static inline void ir_wait_for_reader(irig *r, uint64_t length)
{
    for (int i = 0; i < 20000; i++) {
        bm_app_get_status(r->app, &r->st);
        const bm_engine_stats *es = &r->st.engine;
        if (es->transport_state != BM_TRANSPORT_PLAYING) return;
        /* The audio of the next blocks is there, and their automation: at
         * a sound card's pace the reader is seconds ahead with both, here
         * it is run after. */
        const bool audio = r->st.play.queued_frames >= 8 * IR_BLOCK ||
                           es->transport_frame + r->st.play.queued_frames + IR_BLOCK >= length;
        const bool moves = r->st.play.auto_pos >= es->transport_frame + 4 * IR_BLOCK || r->st.play.auto_pos >= length;
        if (audio && moves) return;
        bm_sleep_ns(100 * 1000);
    }
}

/* ---- the log, read with nothing but docs/SESSION_FORMAT.md 6 --------------- */

typedef struct ir_log_result {
    uint64_t moves, wrong, key_records, key_groups, bad_key, size;
    uint64_t by_hand;             /* records of parameters no controller is bound to */
    uint64_t first_wrong;
    char     what[160];
} ir_log_result;

static inline uint64_t ir_le(const uint8_t *p, int bytes)
{
    uint64_t v = 0;
    for (int i = bytes - 1; i >= 0; i--) v = v << 8 | p[i];
    return v;
}

/* Every record of <take>/automation.bmal against the controller's function.
 * `start[p]`: the controller value parameter p stood at when the take began. */
static inline bool ir_check_log(const irig *r, const char *take_dir, uint64_t frames, ir_log_result *out)
{
    enum { CHUNK = 65536 };
    char path[BM_PATH_LEN];
    bm_file *f = NULL;
    memset(out, 0, sizeof *out);
    out->first_wrong = UINT64_MAX;
    if (!bm_path_join(path, sizeof path, take_dir, "automation.bmal") ||
        bm_file_open(&f, path, BM_FILE_READ) != BM_OK) {
        snprintf(out->what, sizeof out->what, "no log");
        return false;
    }
    uint8_t h[64];
    uint8_t *buf = malloc((size_t)CHUNK * 24);
    bool ok = buf && bm_file_pread(f, h, 64, 0) == 64 && memcmp(h, "BMAL", 4) == 0 && ir_le(h + 4, 4) == 1 &&
              ir_le(h + 8, 4) == 64 && ir_le(h + 12, 4) == 24 && ir_le(h + 16, 4) == IR_RATE;
    const uint64_t interval = ok ? ir_le(h + 20, 4) : 0;
    const int64_t size = bm_file_size(f);
    ok = ok && interval == 60ull * IR_RATE && size >= 64 && (size - 64) % 24 == 0;
    if (!ok) snprintf(out->what, sizeof out->what, "the header is not as SESSION_FORMAT 6.1 has it");
    out->size = size > 0 ? (uint64_t)size : 0;
    const uint64_t records = ok ? (uint64_t)(size - 64) / 24 : 0;

    uint64_t group0 = 0, in_group = 0, group_frame = 0, last_frame = 0, move = 0;
    for (uint64_t at = 0; ok && at < records; at += CHUNK) {
        const uint64_t n = records - at < CHUNK ? records - at : CHUNK;
        if (bm_file_pread(f, buf, (size_t)n * 24, 64 + at * 24) != (int64_t)(n * 24)) {
            snprintf(out->what, sizeof out->what, "read error");
            ok = false;
            break;
        }
        for (uint64_t i = 0; i < n; i++) {
            const uint8_t *p = buf + i * 24;
            const uint64_t frame = ir_le(p, 8);
            const uint32_t id = (uint32_t)ir_le(p + 8, 4), bus = (uint32_t)ir_le(p + 20, 4);
            float v;
            uint32_t bits = (uint32_t)ir_le(p + 16, 4);
            memcpy(&v, &bits, 4);
            bool bad = !(p[14] & 0x80) || frame < last_frame || frame >= frames;
            last_frame = frame;
            if (p[14] & 1) {                              /* a key frame record */
                if (in_group == 0 || frame != group_frame) {
                    if (out->key_groups == 1) group0 = in_group;
                    else if (out->key_groups > 1 && in_group != group0) out->bad_key++;
                    out->key_groups++;
                    in_group = 0;
                    group_frame = frame;
                    if (frame % interval) out->bad_key++;
                }
                in_group++;
                out->key_records++;
                if (bad) out->bad_key++;
                continue;
            }
            if (p[13] != BM_PARAM_GAIN && p[13] != BM_PARAM_SEND) {
                /* a switch or a pan: moved by hand, if at all */
                out->by_hand++;
                if (bad) out->wrong++;
                continue;
            }
            const uint32_t c = (uint32_t)(move % r->n_cc);
            const ir_cc *cc = &r->cc[c];
            bad = bad || frame != ir_block_of(move) * IR_BLOCK || p[12] != cc->kind || p[13] != cc->param ||
                  id != cc->id || bus != cc->bus || v != bm_cc_to_db(ir_cc_value(move, r->n_cc));
            if (bad) {
                if (out->wrong == 0) {
                    out->first_wrong = move;
                    snprintf(out->what, sizeof out->what,
                             "move %llu: frame %llu (want %llu), kind %u id %u param %u bus %u value %g (want cc %u = %g)",
                             (unsigned long long)move, (unsigned long long)frame,
                             (unsigned long long)(ir_block_of(move) * IR_BLOCK), p[12], (unsigned)id, p[13],
                             (unsigned)bus, (double)v, ir_cc_value(move, r->n_cc),
                             (double)bm_cc_to_db(ir_cc_value(move, r->n_cc)));
                }
                out->wrong++;
            }
            move++;
        }
    }
    if (out->key_groups > 1 && in_group != group0) out->bad_key++;      /* the last group */
    out->moves = move;
    free(buf);
    bm_file_close(f);
    return ok;
}

/* ---- automation.mid, read with nothing but SESSION_FORMAT.md 7 -------------- */

typedef struct ir_mid_result {
    uint64_t events, moves, wrong, start_values, by_hand, size, last_tick;
    uint32_t tracks;
    char     what[160];
} ir_mid_result;

/*
 * Every controller event of the file: it must be the next move of its
 * parameter, at the tick of its frame.  The events at tick 0 that come
 * before a parameter's first move are the values the take began with.
 */
static inline bool ir_check_mid(const irig *r, const char *take_dir, uint64_t total_moves, ir_mid_result *out)
{
    enum { BUF = 1 << 20 };
    char path[BM_PATH_LEN];
    bm_file *f = NULL;
    memset(out, 0, sizeof *out);
    if (!bm_path_join(path, sizeof path, take_dir, "automation.mid") ||
        bm_file_open(&f, path, BM_FILE_READ) != BM_OK) {
        snprintf(out->what, sizeof out->what, "no automation.mid");
        return false;
    }
    uint8_t h[14];
    uint8_t *b = malloc(BUF);
    uint64_t *next = calloc(IR_MAX_CC, sizeof *next);      /* per parameter: its moves seen */
    const int64_t total = bm_file_size(f);
    bool ok = b && next && bm_file_pread(f, h, 14, 0) == 14 && memcmp(h, "MThd", 4) == 0 &&
              h[9] == 1 /* format 1 */ && (h[12] << 8 | h[13]) == 960;
    if (!ok) snprintf(out->what, sizeof out->what, "not a format 1 file with 960 ticks");
    out->size = total > 0 ? (uint64_t)total : 0;
    uint64_t pos = 14;
    const uint32_t n_strips = r->n_tracks + r->n_buses + 1;
    while (ok && pos + 8 <= (uint64_t)total) {
        if (bm_file_pread(f, h, 8, pos) != 8 || memcmp(h, "MTrk", 4) != 0) {
            snprintf(out->what, sizeof out->what, "no MTrk at %llu", (unsigned long long)pos);
            ok = false;
            break;
        }
        pos += 8;
        const uint64_t end = pos + (((uint32_t)h[4] << 24) | ((uint32_t)h[5] << 16) | ((uint32_t)h[6] << 8) | h[7]);
        ok = end <= (uint64_t)total;
        out->tracks++;
        uint64_t tick = 0;
        size_t have = 0, at = 0;
        int strip = -1;                                    /* which strip this MIDI track is */
        while (ok && pos < end) {
            if (have - at < 300) {
                memmove(b, b + at, have - at);
                have -= at;
                at = 0;
                const uint64_t left = end - pos - have;
                const size_t want = left < BUF - have ? (size_t)left : BUF - have;
                if (want && bm_file_pread(f, b + have, want, pos + have) != (int64_t)want) ok = false;
                have += want;
            }
            const size_t start = at;
            uint32_t v = 0;
            do v = v << 7 | (b[at] & 0x7F); while (b[at++] & 0x80);
            tick += v;
            if (b[at] == 0xFF) {
                const uint8_t type = b[at + 1], len = b[at + 2];
                if (type == 0x03) {                        /* track name: T07, Bus 2, Master */
                    char name[64] = { 0 };
                    memcpy(name, b + at + 3, len < 63 ? len : 63);
                    unsigned k = 0;
                    if (sscanf(name, "T%u", &k) == 1 && k >= 1 && k <= r->n_tracks) strip = (int)k - 1;
                    else if (sscanf(name, "Bus %u", &k) == 1 && k >= 1 && k <= r->n_buses) strip = (int)(r->n_tracks + k - 1);
                    else if (strcmp(name, "Master") == 0) strip = (int)(r->n_tracks + r->n_buses);
                }
                at += 3u + len;
            } else {
                if (b[at] != 0xB0 || b[at + 1] > 127 || b[at + 2] > 127) {
                    snprintf(out->what, sizeof out->what, "not a controller event on channel 1 at %llu",
                             (unsigned long long)(pos + at - start));
                    ok = false;
                    break;
                }
                const uint8_t cc = b[at + 1], val = b[at + 2];
                at += 3;
                out->events++;
                /* which of our parameters? */
                int p = -1;
                for (uint32_t i = 0; strip >= 0 && i < r->n_cc; i++)
                    if (r->cc[i].in_strip == (uint32_t)strip && r->cc[i].mid_cc == cc) {
                        p = (int)i;
                        break;
                    }
                if (p < 0 && tick != 0 && strip >= 0 && (cc == 10 || cc == 12 || cc == 13)) {
                    out->by_hand++;                        /* a pan or a switch moved by hand */
                } else if (p < 0 || (tick == 0 && next[p] == 0 &&
                              (ir_block_of((uint64_t)p) != 0 || val != ir_cc_value((uint64_t)p, r->n_cc)))) {
                    /* a parameter no controller moves (pan, mute, solo), or
                     * the value a moved one began with */
                    if (tick != 0 || strip < 0 || (uint32_t)strip >= n_strips) {
                        if (!out->wrong)
                            snprintf(out->what, sizeof out->what, "an event nobody sent: tick %llu, strip %d, cc %u",
                                     (unsigned long long)tick, strip, cc);
                        out->wrong++;
                    }
                    out->start_values++;
                } else {
                    const uint64_t move = next[p] * r->n_cc + (uint64_t)p;
                    const uint64_t frame = ir_block_of(move) * IR_BLOCK;
                    const uint64_t want_tick = (frame * 1920 + IR_RATE / 2) / IR_RATE;
                    if (move >= total_moves || tick != want_tick || val != ir_cc_value(move, r->n_cc)) {
                        if (!out->wrong)
                            snprintf(out->what, sizeof out->what,
                                     "strip %d cc %u: tick %llu value %u; move %llu wants tick %llu value %u",
                                     strip, cc, (unsigned long long)tick, val, (unsigned long long)move,
                                     (unsigned long long)want_tick, ir_cc_value(move, r->n_cc));
                        out->wrong++;
                    }
                    next[p]++;
                    out->moves++;
                }
            }
            pos += at - start;
        }
        ok = ok && pos == end;
        if (tick > out->last_tick) out->last_tick = tick;
    }
    free(b);
    free(next);
    bm_file_close(f);
    return ok;
}

/* ---- memory and open files of this process (Linux: /proc; else 0) ------------ */

static inline double ir_rss_mb(void)
{
    char text[4096];
    bm_file *f;
    if (bm_file_open(&f, "/proc/self/status", BM_FILE_READ) != BM_OK) return 0;
    const int64_t n = bm_file_read(f, text, sizeof text - 1);
    bm_file_close(f);
    text[n > 0 ? n : 0] = '\0';
    const char *at = strstr(text, "VmRSS:");
    return at ? (double)strtoul(at + 6, NULL, 10) / 1024.0 : 0;
}

static inline bool ir_count_cb(void *user, const char *name, bool is_dir)
{
    (void)name;
    (void)is_dir;
    ++*(uint32_t *)user;
    return true;
}

static inline uint32_t ir_open_files(void)
{
    uint32_t n = 0;
    bm_fs_list("/proc/self/fd", ir_count_cb, &n);
    return n;
}

#endif /* BM_TEST_INTEGRATION_RIG_H */
