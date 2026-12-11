/*
 * app.c - the controller (see bm_app.h).
 *
 * The realtime thread never sees this file: it is reached through the
 * engine's queues only.  Three mutexes, always taken in this order:
 *
 *   lock    everything in struct bm_app; one operation at a time.  Held
 *           while files are written and devices opened, so it can take
 *           seconds (the end of a take, opening a session).
 *   vlock   what a fader move needs: the strips in the model, whether the
 *           engine listens (`rt_open`), and the producing end of its control
 *           queue.  Held for memory operations only.  Whoever changes the
 *           strips holds both locks, with one exception: a move that comes
 *           from a MIDI controller takes only this one, so it never waits
 *           for a disk, a device or the server.  Hence a reader of the
 *           values a controller can move needs it too; ids, names, routing,
 *           arm and source are safe under `lock` alone.
 *   evlock  the queue of events for the server.
 *
 * Functions ending in _locked expect `lock` to be held, those ending in _v
 * expect `vlock` (with or without `lock`).
 *
 * Insert effects ("Insert effects" below) are changed by holders of both
 * locks; their processors are made and prepared under `lock` alone, so a
 * controller's move does not wait for an allocation (undo and redo, which
 * may only read the history under `vlock`, are the exception).
 */
#include "breadmix/bm_app.h"

#include "breadmix/bm_automation.h"
#include "breadmix/bm_edits.h"
#include "breadmix/bm_fx.h"
#include "breadmix/bm_insert.h"
#include "breadmix/bm_midi.h"
#include "breadmix/bm_mixer.h"
#include "breadmix/bm_platform.h"
#include "breadmix/bm_session.h"
#include "breadmix/bm_take_mix.h"
#include "breadmix/bm_transport.h"
#include "breadmix/bm_util.h"

#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define APP_EVENT_QUEUE 512
/* Places that moves of a fader may not take.  While an operation holds up the
 * server the controllers go on moving; what else happened must not be lost
 * over it (a take that is finished, an error). */
#define APP_EVENT_RESERVE 64

/* Virtual insert addresses; the live table and plan store occupied entries only. */
#define FX_BUS0    (BM_MAX_TRACKS * BM_MAX_INSERTS)
#define FX_MASTER0 (FX_BUS0 + BM_MAX_BUSES * BM_MAX_INSERTS)
#define FX_SLOTS   (FX_MASTER0 + BM_MAX_INSERTS)

/* Transport housekeeping (see "Transport" below). */
#define READY_WAIT_MS      10u     /* a locate may hold the lock this long */
#define LOCATE_PATIENCE_MS 2000u   /* then the play starts, ready or not */
#define LOST_EVENT_BLOCKS  256u    /* an answer this late was lost */

/* The values of one strip in the take's log, at the transport's position.
 * One per automatable parameter: a send is MIX_SEND + the bus slot, the
 * others are their bm_param. */
#define MIX_SEND      8
#define MIX_PARAMS    (MIX_SEND + BM_MAX_BUSES)
#define MIX_SAVE_NS   (500ull * 1000000u)   /* after the last edit */

typedef struct take_strip {
    uint32_t id;                    /* of the strip in this slot, then */
    uint16_t has;                   /* bit i: the log has value[i] */
    float    value[MIX_PARAMS];
} take_strip;

#define APP_HISTORY_MAX 500u
#define SESSION_SAVE_NS (500ull * 1000000u)
#define SESSION_MAX_DELAY_NS (3000ull * 1000000u)
#define SESSION_RETRY_NS (5000ull * 1000000u)

typedef struct take_identity {
    uint64_t device, inode;
    char uuid[33];                   /* empty for legacy takes */
} take_identity;

typedef struct history_cut {
    uint32_t before, after, before_n;
    bool appended;
    bm_cut added;
    bm_cut tail[];                  /* prior unapplied cuts displaced by an append */
} history_cut;

typedef struct history_edit {
    bm_model *mixer;                 /* structural edit or mapping change */
    bm_settings *settings;          /* audio settings edit */
    uint8_t  fx;                     /* insert parameter edit: insert slot + 1 */
    uint32_t fx_param;
    /* Explicit insert gestures can touch several parameters in one slot. */
    float fx_before[BM_FX_MAX_PARAMS], fx_after[BM_FX_MAX_PARAMS];
    history_cut *cut;                /* cut metadata only */
    bm_take_mix *reset;               /* overrides removed by a whole-take reset */
    take_identity take_id;
    uint32_t take;
    uint32_t strip, bus, client, legacy_gesture;
    char gesture[BM_APP_GESTURE_MAX + 1u];
    bool before_present, after_present; /* take overrides can be absent */
    bm_strip_kind kind;
    bm_param param;
    bm_origin origin;
    float before, after;
    uint64_t moved_ns;
} history_edit;

/* The switches of a strip's direct outs on the realtime side. */
typedef struct rt_outs {
    bool     used;                          /* the slot is a bus there */
    bool     on[BM_STRIP_OUTPUTS];
    uint16_t ch[BM_STRIP_OUTPUTS][2];       /* output channels, left and right */
} rt_outs;

struct bm_app {
    bm_app_config cfg;
    char          sessions_root[BM_PATH_LEN];   /* written under lock and vlock */
    char          root_file[BM_PATH_LEN];       /* "" = none */
    bm_mutex     *lock, *vlock, *evlock;
    bm_model      model;
    /* Under vlock, including MIDI moves. Disk I/O only under lock. */
    uint64_t save_generation, saved_generation, save_due, save_retry, save_deadline;
    history_edit history[APP_HISTORY_MAX];
    unsigned history_head, history_pos, history_len;
    unsigned history_reported;      /* last availability sent by poll */
    bm_model *structure_before;     /* structure_begin/end hold both locks */
    bool session_changing;          /* ignore MIDI moves during a session swap */

    /* the engine and its modules: all NULL while stopped */
    bool                 running;
    bool                 engine_enabled;  /* true once started or session opened; false after stop */
    bool                 idle_stream;     /* running without any audio cards selected */
    bm_thread           *idle_thread;
    atomic_bool          idle_run;
    atomic_uint_fast64_t idle_frames;
    bool                 rt_open;   /* the control queue has the whole model: */
                                    /* changes go there from now on (vlock)   */
    bm_engine           *engine;
    bm_mixer            *mixer;
    bm_recorder         *recorder;
    bm_playback         *playback;
    bm_automation       *automation;
    bm_audio_stream_info info;
    bm_app_engine_state  eng_state;       /* configured devices' live status (lock) */
    uint64_t             dev_probe_ns;    /* next enumerate() probe for offline/gone cards */
    uint64_t             reconnect_backoff_ns;
    uint32_t             reconnect_last_mask;
    atomic_bool          dev_probe_now;   /* set by bm_app_devices_changed / list */
    /* What the realtime side was last told of the direct outs of every bus
     * slot and of the master's further outputs (vlock).  The mixer has one
     * switch per output; an output that stays keeps the switch it has
     * while others come and go (sync_outs_v). */
    rt_outs rt_bus_outs[BM_MAX_BUSES];
    rt_outs rt_master_outs;
    /* Meter subscriptions have no processor ownership and are not saved. */
    uint64_t insert_meter_cookie, insert_meter_epoch;
    struct {
        uint64_t cookie, epoch;
        uint32_t rev;
        bm_insert_meter_request req;
    } insert_meter_watch[BM_INSERT_METER_WATCHES];

    bm_midi_control *midi;
    /* Learn, under evlock.  The MIDI thread only leaves the controller it
     * caught here; the mapping is made by the next caller that holds `lock`
     * (bm_app_poll, at the latest).  `learn_armed` says whether the catch is
     * still wanted: not after a cancel or in another session. */
    bool             learn_armed, learn_caught;
    bm_midi_mapping  learn_target, learn_found;

    /* The transport: states and transitions are bm_transport.h's.  tp.take
     * is the selected take (0 = none), tp.frame the position in it. */
    bm_tp        tp;
    uint32_t     open_take;         /* the take bm_playback has open, 0 = none */
    bm_take_info take_info;         /* of that take */
    uint64_t     locate_ns;         /* when the locate under way began */
    uint64_t     sent_blocks;       /* engine blocks when a command was sent */
    bm_frames_t  play_since;        /* engine frame of the current play's start */
    uint64_t     play_underruns;    /* playback counters when it started */
    uint64_t     play_read_errors;
    uint32_t     rec_take;          /* take being recorded, 0 = none */
    char         rec_dir[BM_PATH_LEN];
    uint64_t     auto_dropped;      /* bm_automation_dropped when it started */
    bm_frames_t  rec_start;         /* where it lies on the timeline */
    bool         rec_stop_asked;    /* the recorder gave up; a stop is on its way */
    uint32_t     dev_gone;          /* bit k: device k was last seen absent */
    uint64_t     dev_watch_ns;      /* when the devices are looked at next */
    bool         take_kept;         /* the engine was stopped for a seek and has  */
                                    /* the take's values until it plays again or  */
                                    /* is told that it will not (give_back_locked) */
    bool         automation_replay;
    /* Muted automation lanes (bm_app_lane_mute), under `lock`. */
    bm_lane      lane_muted[BM_LANES_MAX];
    uint32_t     lane_muted_n;
    uint32_t     lane_rev;
    /* AUTOMATION off while LIVE: controllers leave the mixer alone.  Kept
     * by midi_gate_locked for the MIDI thread, which holds vlock only. */
    atomic_bool  midi_off;
    /* The loop (bm_app_set_loop), in frames of the selected take, and what
     * bm_playback made of it for the play that was located last: the
     * engine is given exactly that with the order to play. */
    bool         loop_on;
    bm_frames_t  loop_start, loop_end;
    bm_frames_t  play_loop_start, play_loop_end;

    /* The mix of the selected take ("The mix of the take" below). */
    uint32_t     take_instance, edit_take;  /* selection lifetime, not the audio/play epoch */
    uint32_t     insert_instance;         /* slot occupancy serial, including when audio is off */
    char         mix_dir[BM_PATH_LEN];   /* the take it was read from; "" = none */
    take_identity mix_identity;
    bm_frames_t  mix_frame;              /* the place it was read for */
    bool         mix_layout_dirty;       /* strip IDs/slots restored without a seek */
    bool         mix_moved;              /* the replay has changed it since */
    take_strip   mix_track[BM_MAX_TRACKS], mix_bus[BM_MAX_BUSES], mix_master;
    bm_take_mix  mix;                    /* the user's edits */
    bool         mix_unsaved;
    uint64_t     mix_save_ns;            /* when they are written */
    bool         mix_played;             /* the play under way has them */

    /* The MIDI export of a long take, made beside everything else
     * (export_mid_locked).  The job belongs to whoever starts and joins the
     * thread, under `lock`. */
    bm_thread          *mid_thread;
    struct mid_job     *mid_job;

    /* One background session clone. While it reads, keep the source takes still. */
    bm_thread          *clone_thread;
    struct clone_job   *clone_job;

    /* The session timeline: the takes and where each begins. */
    bm_take_entry *tl;
    bm_frames_t   *tl_start;
    int            tl_n;
    bm_frames_t    tl_end;

    /* Insert effects, under `lock` (see "Insert effects").  fx_live: what
     * the realtime side has in each insert slot, or will have once the
     * control queue is read.  fx_owned: every processor handed to it and
     * not given back yet.  fx_plan: the change being made. */
    struct fx_live     *fx_live;
    uint32_t            fx_live_n;
    bm_processor      **fx_owned;
    uint32_t            fx_owned_n, fx_owned_cap;
    struct fx_plan     *fx_plan;
    bm_processor     *(*fx_create)(void *user, const char *type);   /* NULL: bm_fx_create */
    void               *fx_user;
    /* Messages that belong together (a strip and its values), collected
     * under vlock and pushed as one: group_begin_v / group_end_v. */
    bm_ctl_msg  *group;
    uint32_t     group_n;
    bool         grouping;

    /* events for the server */
    bm_app_event evq[APP_EVENT_QUEUE];
    uint32_t     ev_head, ev_count;
    bool         ev_overflow;
    uint32_t     ev_lost;           /* bit per bm_app_event_type that found no room */
};

/* ------------------------------------------------------------------------
 * Events
 * --------------------------------------------------------------------- */

/* Either lock or none: the queue has its own. */
static void emit_locked(bm_app *a, const bm_app_event *ev)
{
    bm_mutex_lock(a->evlock);
    const bool move = ev->type == BM_APP_EVT_PARAM || ev->type == BM_APP_EVT_TAKE_PARAM;
    const uint32_t room = move ? APP_EVENT_QUEUE - APP_EVENT_RESERVE : APP_EVENT_QUEUE;
    if (a->ev_count >= room) {
        a->ev_overflow = true;
        a->ev_lost |= 1u << (ev->type & 31u);
    } else {
        a->evq[(a->ev_head + a->ev_count) % APP_EVENT_QUEUE] = *ev;
        a->ev_count++;
    }
    bm_mutex_unlock(a->evlock);
}

static void midi_gate_locked(bm_app *a);
static uint32_t lanes_count_locked(const bm_app *a, bm_lane *out, int max);

static void emit_type_locked(bm_app *a, bm_app_event_type type)
{
    if (type == BM_APP_EVT_TRANSPORT) midi_gate_locked(a);
    bm_app_event ev;
    memset(&ev, 0, sizeof ev);
    ev.type = type;
    emit_locked(a, &ev);
}

static void notice_locked(bm_app *a, bm_log_level level, const char *fmt, ...) BM_PRINTF(3, 4);

static void notice_locked(bm_app *a, bm_log_level level, const char *fmt, ...)
{
    bm_app_event ev;
    memset(&ev, 0, sizeof ev);
    ev.type = BM_APP_EVT_NOTICE;
    ev.level = (uint8_t)level;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(ev.text, sizeof ev.text, fmt, ap);
    va_end(ap);
    bm_log(level, "%s", ev.text);
    emit_locked(a, &ev);
}

/* ------------------------------------------------------------------------
 * Talking to the realtime thread
 * --------------------------------------------------------------------- */

/* Queues a command.  While the stream runs a full queue empties within a
 * block, so wait for it a little; before the stream starts nobody reads. */
/* A full mixer restore has room to enqueue as a single transaction. */
#define GROUP_MAX (3u + BM_MAX_TRACKS * (11u + 2u * BM_MAX_BUSES) + \
                   BM_MAX_BUSES * (6u + BM_STRIP_OUTPUTS) + BM_STRIP_OUTPUTS + \
                   3u * BM_INSERT_CAPACITY + BM_INSERT_CAPACITY)

static bool push_v(bm_app *a, const bm_ctl_msg *m)
{
    bm_ctlq *q = bm_engine_ctl_queue(a->engine);
    if (a->grouping && a->group_n < GROUP_MAX) {
        a->group[a->group_n++] = *m;
        return true;
    }
    /* This thread is the queue's only producer (it holds vlock), so room
     * seen here is still there for the push.  Waiting for room instead of
     * retrying the push keeps the queue's "dropped" counter honest: it
     * counts commands that were lost, not attempts. */
    if (a->running)
        for (int i = 0; i < 500 && bm_ctlq_count(q) >= bm_ctlq_capacity(q); i++)
            bm_sleep_ns(1000 * 1000);
    return bm_ctlq_push(q, m);
}

/*
 * A change of structure is several messages: the strip's configuration and
 * then its values.  The audio thread takes what is in the queue when a
 * block begins; if it came between two of them, the strip would be heard
 * for one block with the defaults (0 dB, not muted) before its mute or its
 * fader arrived.  Between these two calls the messages are collected and
 * then announced to the audio thread with one store.  vlock is held.
 */
static void group_begin_v(bm_app *a)
{
    a->group_n = 0;
    a->grouping = a->running && a->group != NULL;
}

static void group_end_v(bm_app *a)
{
    if (!a->grouping) return;
    a->grouping = false;
    bm_ctlq *q = bm_engine_ctl_queue(a->engine);
    const uint32_t n = a->group_n;
    a->group_n = 0;
    if (n == 0) return;
    for (int i = 0; i < 500 && bm_ctlq_capacity(q) - bm_ctlq_count(q) < n; i++)
        bm_sleep_ns(1000 * 1000);
    if (bm_ctlq_push_n(q, a->group, n)) return;
    /* No room for all at once (the stream stands still?): one by one, as
     * before, rather than not at all. */
    for (uint32_t i = 0; i < n; i++) push_v(a, &a->group[i]);
}

static bool push_locked(bm_app *a, const bm_ctl_msg *m)
{
    bm_mutex_lock(a->vlock);
    const bool ok = push_v(a, m);
    bm_mutex_unlock(a->vlock);
    return ok;
}

static void push_param_v(bm_app *a, bm_strip_kind kind, uint16_t slot, bm_param p,
                              uint8_t index, float v)
{
    bm_ctl_msg m = bm_ctl_param(kind, slot, p, index, v, BM_ORIGIN_INTERNAL);
    push_v(a, &m);
}

/* (device id, channel) -> flat input channel of the open stream. */
static uint16_t resolve_input_locked(const bm_app *a, const bm_input_ref *in, uint16_t offset)
{
    if (in->device[0] == '\0') return BM_NO_INPUT;
    for (uint32_t i = 0; i < a->info.n_in; i++) {
        uint8_t dev = a->info.in_map[i].device;
        if (a->info.in_map[i].channel == (uint16_t)(in->channel + offset) &&
            strcmp(a->info.device_ids[dev], in->device) == 0)
            return (uint16_t)i;
    }
    return BM_NO_INPUT;
}

/* (device id, channel) -> flat output channel of the open stream. */
static uint16_t resolve_output_locked(const bm_app *a, const bm_output_ref *out, uint16_t channel)
{
    if (out->device[0] == '\0') return BM_NO_INPUT;
    for (uint32_t i = 0; i < a->info.n_out; i++) {
        uint8_t dev = a->info.out_map[i].device;
        if (a->info.out_map[i].channel == channel &&
            strcmp(a->info.device_ids[dev], out->device) == 0)
            return (uint16_t)i;
    }
    return BM_NO_INPUT;
}

static void push_output_v(bm_app *a, bm_strip_kind kind, uint16_t slot, uint8_t index, bool on,
                          uint16_t left, uint16_t right)
{
    bm_ctl_msg m;
    memset(&m, 0, sizeof m);
    m.frame = BM_FRAME_NOW;
    m.type = BM_CTL_BUS_OUTPUT;
    m.strip_kind = (uint8_t)kind;
    m.strip = slot;
    m.index = index;
    m.value.u = on ? 1u : 0u;
    m.aux = (uint32_t)left | ((uint32_t)right << 16);
    push_v(a, &m);
}

/*
 * Brings the direct outs of a bus slot (or the master's further outputs)
 * in step with `outs`: those that resolve to an output of the open stream
 * (`mono`: the left channel alone).  An output that is on already keeps
 * its switch, so it plays on untouched; one that has gone is switched off
 * and fades; a new one takes a free switch and fades in, a switch that was
 * not given up just now if there is one (then a change of channels
 * crosses over).  Every switch is told what it is, also when nothing
 * changed: the realtime side leaves alone what is so already, and a
 * message that was lost on its way is made good by the next sync_all_v.
 */
static void sync_outs_v(bm_app *a, bm_strip_kind kind, uint16_t slot, rt_outs *rt,
                        const bm_output_ref *outs, uint32_t n, bool mono)
{
    uint16_t want[BM_STRIP_OUTPUTS][2];
    uint32_t nw = 0;
    for (uint32_t i = 0; i < n && nw < BM_STRIP_OUTPUTS; i++) {
        if (outs[i].device[0] == '\0') continue;             /* the master */
        const uint16_t l = resolve_output_locked(a, &outs[i], outs[i].left);
        const uint16_t r = mono ? BM_NO_INPUT : resolve_output_locked(a, &outs[i], outs[i].right);
        if (l == BM_NO_INPUT && r == BM_NO_INPUT) continue;  /* not there: silent */
        want[nw][0] = l;
        want[nw][1] = r;
        nw++;
    }
    bool keep[BM_STRIP_OUTPUTS] = { false }, placed[BM_STRIP_OUTPUTS] = { false };
    bool gone[BM_STRIP_OUTPUTS] = { false };
    for (uint32_t w = 0; w < nw; w++)
        for (uint32_t j = 0; j < BM_STRIP_OUTPUTS; j++)
            if (rt->on[j] && !keep[j] && rt->ch[j][0] == want[w][0] && rt->ch[j][1] == want[w][1]) {
                keep[j] = placed[w] = true;
                break;
            }
    for (uint32_t j = 0; j < BM_STRIP_OUTPUTS; j++) {
        if (!rt->on[j] || keep[j]) continue;
        rt->on[j] = false;
        gone[j] = true;
    }
    for (uint32_t w = 0; w < nw; w++) {
        if (placed[w]) continue;
        int j = -1;
        for (int c = 0; c < BM_STRIP_OUTPUTS && j < 0; c++)
            if (!rt->on[c] && !gone[c]) j = c;
        for (int c = 0; c < BM_STRIP_OUTPUTS && j < 0; c++)
            if (!rt->on[c]) j = c;
        if (j < 0) break;                                    /* cannot be: nw <= the switches */
        rt->on[j] = true;
        rt->ch[j][0] = want[w][0];
        rt->ch[j][1] = want[w][1];
    }
    for (uint32_t j = 0; j < BM_STRIP_OUTPUTS; j++)
        push_output_v(a, kind, slot, (uint8_t)j, rt->on[j], rt->on[j] ? rt->ch[j][0] : BM_NO_INPUT,
                      rt->on[j] ? rt->ch[j][1] : BM_NO_INPUT);
}

/* Where the track's main output goes: its group or the master.  After the
 * group's BM_CTL_BUS_CONFIG. */
static void sync_output_v(bm_app *a, const bm_track_model *t)
{
    const int g = bm_model_track_group(&a->model, t);
    bm_ctl_msg m;
    memset(&m, 0, sizeof m);
    m.frame = BM_FRAME_NOW;
    m.type = BM_CTL_TRACK_OUTPUT;
    m.strip_kind = BM_STRIP_TRACK;
    m.strip = t->slot;
    m.value.u = g >= 0 ? a->model.buses[g].slot : BM_NO_GROUP;
    push_v(a, &m);
}

static void sync_track_v(bm_app *a, const bm_track_model *t)
{
    bm_ctl_msg m;
    memset(&m, 0, sizeof m);
    m.frame = BM_FRAME_NOW;
    m.type = BM_CTL_TRACK_CONFIG;
    m.strip_kind = BM_STRIP_TRACK;
    m.strip = t->slot;
    m.value.u = t->channels;
    uint16_t in_l = resolve_input_locked(a, &t->input, 0);
    uint16_t in_r = t->channels == 2 ? resolve_input_locked(a, &t->input, 1) : BM_NO_INPUT;
    m.aux = (uint32_t)in_l | ((uint32_t)in_r << 16);
    push_v(a, &m);

    push_param_v(a, BM_STRIP_TRACK, t->slot, BM_PARAM_GAIN, 0, t->gain_db);
    push_param_v(a, BM_STRIP_TRACK, t->slot, BM_PARAM_TRIM, 0, t->trim_db);
    push_param_v(a, BM_STRIP_TRACK, t->slot, BM_PARAM_PAN, 0, t->pan);
    push_param_v(a, BM_STRIP_TRACK, t->slot, BM_PARAM_MUTE, 0, t->mute ? 1.0f : 0.0f);
    push_param_v(a, BM_STRIP_TRACK, t->slot, BM_PARAM_SOLO, 0, t->solo ? 1.0f : 0.0f);
    push_param_v(a, BM_STRIP_TRACK, t->slot, BM_PARAM_TO_MASTER, 0, t->to_master ? 1.0f : 0.0f);
    push_param_v(a, BM_STRIP_TRACK, t->slot, BM_PARAM_SOURCE, 0,
                      t->source == BM_SOURCE_TAKE ? 1.0f : 0.0f);
    push_param_v(a, BM_STRIP_TRACK, t->slot, BM_PARAM_REC_ARM, 0, t->rec_arm ? 1.0f : 0.0f);
    for (uint32_t b = 0; b < a->model.n_buses; b++) {
        if (bm_bus_takes_outputs(a->model.buses[b].role)) continue;   /* takes no sends */
        uint8_t bs = (uint8_t)a->model.buses[b].slot;
        push_param_v(a, BM_STRIP_TRACK, t->slot, BM_PARAM_SEND, bs, t->sends[bs].level_db);
        push_param_v(a, BM_STRIP_TRACK, t->slot, BM_PARAM_SEND_PRE, bs,
                          t->sends[bs].pre_fader ? 1.0f : 0.0f);
    }
    sync_output_v(a, t);
}

static void sync_track_gone_v(bm_app *a, uint16_t slot)
{
    bm_ctl_msg m;
    memset(&m, 0, sizeof m);
    m.frame = BM_FRAME_NOW;
    m.type = BM_CTL_TRACK_CONFIG;
    m.strip_kind = BM_STRIP_TRACK;
    m.strip = slot;
    m.value.u = 0;
    m.aux = (uint32_t)BM_NO_INPUT | ((uint32_t)BM_NO_INPUT << 16);
    push_v(a, &m);
}

/* What a bus slot is: its role, its width, where it plays.  NULL = unused. */
static void sync_bus_shape_v(bm_app *a, uint16_t slot, const bm_bus_model *b)
{
    bm_ctl_msg m;
    memset(&m, 0, sizeof m);
    m.frame = BM_FRAME_NOW;
    m.type = BM_CTL_BUS_CONFIG;
    m.strip_kind = BM_STRIP_BUS;
    m.strip = slot;
    /* a mix bus is fed like a group: the mixer knows the two as one */
    m.value.u = !b ? 0u : bm_bus_takes_outputs(b->role) ? BM_BUS_CONFIG_GROUP : BM_BUS_CONFIG_BUS;
    m.aux = b && b->channels == 1 ? 1u : 2u;
    push_v(a, &m);
    rt_outs *rt = slot < BM_MAX_BUSES ? &a->rt_bus_outs[slot] : NULL;
    if (!rt) return;
    if (!b) {
        memset(rt, 0, sizeof *rt);      /* the slot's next bus starts without any */
        return;
    }
    /* A slot that was not a bus starts on the master with no direct out
     * (BM_CTL_BUS_CONFIG). */
    if (!rt->used) memset(rt, 0, sizeof *rt);
    rt->used = true;
    push_output_v(a, BM_STRIP_BUS, slot, BM_OUT_MASTER, bm_bus_to_master(b), BM_NO_INPUT, BM_NO_INPUT);
    sync_outs_v(a, BM_STRIP_BUS, slot, rt, b->outputs, b->n_outputs, b->channels == 1);
}

/* The master's further outputs. */
static void sync_master_outs_v(bm_app *a)
{
    sync_outs_v(a, BM_STRIP_MASTER, 0, &a->rt_master_outs, a->model.master.outputs,
                a->model.master.n_outputs, false);
}

static void sync_bus_v(bm_app *a, uint16_t slot, const bm_bus_model *b)
{
    sync_bus_shape_v(a, slot, b);
    if (!b) return;
    push_param_v(a, BM_STRIP_BUS, slot, BM_PARAM_GAIN, 0, b->gain_db);
    push_param_v(a, BM_STRIP_BUS, slot, BM_PARAM_PAN, 0, b->pan);
    push_param_v(a, BM_STRIP_BUS, slot, BM_PARAM_MUTE, 0, b->mute ? 1.0f : 0.0f);
    push_param_v(a, BM_STRIP_BUS, slot, BM_PARAM_SOLO, 0, b->solo ? 1.0f : 0.0f);
}

/* A copy of the model for something that takes its time with it. */
static void copy_model_locked(bm_app *a, bm_model *out)
{
    bm_mutex_lock(a->vlock);
    *out = a->model;
    bm_mutex_unlock(a->vlock);
}

/* Sends the whole model to a freshly prepared engine. */
static void sync_all_v(bm_app *a)
{
    /* Master outputs are managed exclusively via BM_CTL_BUS_OUTPUT below. */
    bm_ctl_msg m;
    memset(&m, 0, sizeof m);
    m.frame = BM_FRAME_NOW;
    m.type = BM_CTL_OUTPUT_CONFIG;
    m.aux = (uint32_t)BM_NO_INPUT | ((uint32_t)BM_NO_INPUT << 16);
    push_v(a, &m);

    for (uint32_t i = 0; i < a->model.n_buses; i++)
        sync_bus_v(a, a->model.buses[i].slot, &a->model.buses[i]);
    for (uint32_t i = 0; i < a->model.n_tracks; i++)
        sync_track_v(a, &a->model.tracks[i]);
    push_param_v(a, BM_STRIP_MASTER, 0, BM_PARAM_GAIN, 0, a->model.master.gain_db);
    push_param_v(a, BM_STRIP_MASTER, 0, BM_PARAM_MUTE, 0, a->model.master.mute ? 1.0f : 0.0f);
    sync_master_outs_v(a);
}

/* ------------------------------------------------------------------------
 * Insert effects
 *
 * The model says which effect each insert slot holds and with what values;
 * the realtime side has processors.  A processor is made and prepared here
 * (fx_make_locked: create, prepare for the open stream and the strip's
 * channels, every parameter set, reset), registered in fx_owned, and sent
 * in BM_CTL_INSERT_SET.  The audio thread swaps it in and hands back the
 * one it replaces in BM_EVT_INSERT_RETIRED; that one leaves fx_owned and is
 * destroyed (fx_retired_locked).  When the engine goes (stop, failed start)
 * the stream no longer runs: what is left in fx_owned (in the mixer, in the
 * control queue, or given back in an event that was lost) is destroyed
 * there (fx_release_all_locked), before the mixer is.  So a processor is
 * destroyed exactly once, and never while the audio thread may touch it.
 *
 * fx_live mirrors, per slot, what the realtime side has once the queue is
 * read.  A change of structure (engine start, undo / redo, a track turned
 * mono or stereo, a strip removed) is made in three steps:
 *   fx_plan_locked   compares the model with fx_live for some slots and
 *                    makes the processors that are missing (`lock`)
 *   fx_push_v        sends the messages (`vlock`, possibly in a group,
 *                    always after the strip's configuration: the mixer
 *                    runs a track's processor only on the channel count
 *                    the track had when it got it)
 *   fx_commit_locked / fx_discard_locked
 *                    records the result, or destroys what was made when
 *                    the messages could not be sent.
 * A processor stays with its slot while its type, its strip and the
 * strip's channels stay; otherwise a new one replaces it.  An effect that
 * cannot be made (no memory, a type this build does not know) leaves its
 * slot empty on the realtime side: the model keeps it, the user is told.
 * --------------------------------------------------------------------- */

typedef struct fx_live {
    uint32_t          address;
    uint32_t          key;          /* as sent; BM_KEY_SELF, SILENT or track slot */
    bm_processor     *proc;         /* NULL = empty */
    const bm_fx_desc *desc;         /* of proc */
    uint32_t          strip_id;     /* the strip it was made for (0: master) */
    uint8_t           channels;     /* it was prepared for */
    bool              bypass;       /* as sent */
    float             params[BM_FX_MAX_PARAMS];   /* as sent */
} fx_live;

enum { FX_NONE = 0, FX_CLEAR, FX_REPLACE, FX_BYPASS };

typedef struct fx_change {
    uint32_t      address, key;
    bm_processor *made;
    uint8_t       what;
    bool          sent, key_sent;
} fx_change;

typedef struct fx_plan {
    /* Union of the old and new occupied positions. */
    fx_change entries[2u * BM_INSERT_CAPACITY];
    uint32_t  n;
} fx_plan;

static uint32_t fx_live_lower(const bm_app *a, uint32_t address)
{
    uint32_t lo = 0, hi = a->fx_live_n;
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2;
        if (a->fx_live[mid].address < address) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

static fx_live *fx_live_at(const bm_app *a, uint32_t address)
{
    const uint32_t i = fx_live_lower(a, address);
    return i < a->fx_live_n && a->fx_live[i].address == address ? &a->fx_live[i] : NULL;
}

static void fx_live_remove(bm_app *a, uint32_t address)
{
    fx_live *l = fx_live_at(a, address);
    if (!l) return;
    const uint32_t i = (uint32_t)(l - a->fx_live);
    a->fx_live_n--;
    memmove(l, l + 1, (a->fx_live_n - i) * sizeof *l);
}

/* Removals precede additions; the model's shared capacity also bounds this table. */
static void fx_live_store(bm_app *a, uint32_t address, bm_processor *p, const bm_fx_desc *desc,
                          uint32_t strip_id, uint8_t channels, const bm_fx_slot_model *s)
{
    const uint32_t i = fx_live_lower(a, address);
    fx_live *l = &a->fx_live[i];
    if (i == a->fx_live_n || l->address != address) {
        memmove(l + 1, l, (a->fx_live_n - i) * sizeof *l);
        a->fx_live_n++;
    }
    *l = (fx_live){ .address = address, .key = BM_KEY_SELF, .proc = p, .desc = desc,
                    .strip_id = strip_id, .channels = channels, .bypass = s->bypass };
    memcpy(l->params, s->params, sizeof l->params);
    a->fx_owned[a->fx_owned_n++] = p;
}

/* The strip at a flat index, in a model: its kind, realtime slot, insert. */
static void fx_where(uint32_t i, bm_strip_kind *kind, uint16_t *slot, uint8_t *ins)
{
    if (i < FX_BUS0) {
        *kind = BM_STRIP_TRACK;
        *slot = (uint16_t)(i / BM_MAX_INSERTS);
    } else if (i < FX_MASTER0) {
        *kind = BM_STRIP_BUS;
        *slot = (uint16_t)((i - FX_BUS0) / BM_MAX_INSERTS);
    } else {
        *kind = BM_STRIP_MASTER;
        *slot = 0;
    }
    *ins = (uint8_t)(i % BM_MAX_INSERTS);
}

static uint32_t fx_index(bm_strip_kind kind, uint16_t slot, uint32_t ins)
{
    if (kind == BM_STRIP_TRACK) return slot * BM_MAX_INSERTS + ins;
    if (kind == BM_STRIP_BUS) return FX_BUS0 + slot * BM_MAX_INSERTS + ins;
    return FX_MASTER0 + ins;
}

/* What the model wants at flat index i: the slot (NULL when there is no
 * strip there or the slot is empty), its effect, the strip's id and
 * channels, and a name for notices. */
typedef struct fx_want {
    const bm_fx_slot_model *s;
    const bm_fx_desc       *desc;
    uint32_t                strip_id;
    uint8_t                 channels;
    const char             *name;
} fx_want;

static fx_want fx_wanted(const bm_model *m, uint32_t i)
{
    fx_want w = { NULL, NULL, 0, 2, "the master" };
    bm_strip_kind kind;
    uint16_t slot;
    uint8_t ins;
    fx_where(i, &kind, &slot, &ins);
    if (kind == BM_STRIP_TRACK) {
        const int t = bm_model_find_track_slot(m, slot);
        if (t < 0) return w;
        w.s = bm_model_insert_at(m, kind, (uint32_t)t, ins);
        w.strip_id = m->tracks[t].id;
        w.channels = m->tracks[t].channels;
        w.name = m->tracks[t].name;
    } else if (kind == BM_STRIP_BUS) {
        const int b = bm_model_find_bus_slot(m, slot);
        if (b < 0) return w;
        w.s = bm_model_insert_at(m, kind, (uint32_t)b, ins);
        w.strip_id = m->buses[b].id;
        w.channels = m->buses[b].channels == 1 ? 1 : 2;
        w.name = m->buses[b].name;
    } else {
        w.s = bm_model_insert_at(m, kind, 0, ins);
    }
    if (w.s) w.desc = bm_fx_find(w.s->type);
    return w;
}

static void fx_destroy(bm_processor *p)
{
    if (p && p->vt && p->vt->destroy) p->vt->destroy(p);
}

/*
 * A processor for slot `s` (of effect `desc`) on a strip of `channels`
 * channels, prepared for the open stream, with the slot's values, ready
 * for the audio thread.  NULL and *err when it cannot be made.
 */
static bm_processor *fx_make_locked(bm_app *a, const bm_fx_slot_model *s, const bm_fx_desc *desc,
                                    uint32_t channels, int *err)
{
    *err = BM_OK;
    if (!desc) {
        *err = BM_ERR_INVALID;
        return NULL;
    }
    bm_processor *p = a->fx_create ? a->fx_create(a->fx_user, desc->type)
                                   : bm_fx_create(desc->type);
    if (!p || !p->vt || !p->vt->process) {
        if (p) fx_destroy(p);
        *err = p ? BM_ERR_INVALID : BM_ERR_NOMEM;
        return NULL;
    }
    const bm_proc_setup setup = { a->info.sample_rate, a->info.block_frames, channels };
    const int rc = p->vt->prepare ? p->vt->prepare(p, &setup) : BM_OK;
    if (rc != BM_OK) {
        fx_destroy(p);
        *err = rc < 0 ? rc : BM_ERR;
        return NULL;
    }
    if (p->vt->set_param)
        for (uint32_t k = 0; k < desc->n_params && k < BM_FX_MAX_PARAMS; k++)
            p->vt->set_param(p, k, s->params[k]);
    if (p->vt->reset) p->vt->reset(p);
    return p;
}

/* Room in fx_owned for `more` processors, so registering cannot fail
 * after the messages have gone. */
static bool fx_own_reserve(bm_app *a, uint32_t more)
{
    if (a->fx_owned_n + more <= a->fx_owned_cap) return true;
    uint32_t cap = a->fx_owned_cap ? a->fx_owned_cap : BM_INSERT_CAPACITY;
    while (cap < a->fx_owned_n + more) cap *= 2;
    bm_processor **n = realloc(a->fx_owned, cap * sizeof *n);
    if (!n) return false;
    a->fx_owned = n;
    a->fx_owned_cap = cap;
    return true;
}

static bool fx_own_remove(bm_app *a, const bm_processor *p)
{
    for (uint32_t k = 0; k < a->fx_owned_n; k++)
        if (a->fx_owned[k] == p) {
            a->fx_owned[k] = a->fx_owned[--a->fx_owned_n];
            return true;
        }
    return false;
}

/* The audio thread gave a processor back. */
static void fx_retired_locked(bm_app *a, bm_processor *p)
{
    if (!p) return;
    if (fx_own_remove(a, p)) fx_destroy(p);
    else bm_log(BM_LOG_ERROR, "insert: a processor came back that was never sent; left alone");
}

/* The stream has stopped for good (or never ran) and its events have been
 * read: nothing the realtime side had is in use any more. */
static void fx_release_all_locked(bm_app *a)
{
    for (uint32_t k = 0; k < a->fx_owned_n; k++) fx_destroy(a->fx_owned[k]);
    a->fx_owned_n = 0;
    a->fx_live_n = 0;
}

static bool fx_live_matches(const fx_live *l, const fx_want *w)
{
    return l && l->desc == w->desc && l->strip_id == w->strip_id &&
           l->channels == w->channels &&
           memcmp(l->params, w->s->params, sizeof l->params) == 0;
}

/*
 * Compares the model `m` with fx_live for flat slots lo .. hi - 1 and makes
 * the processors that are needed (only while there is an engine).
 * `channels`, when not 0, is the channel count the strip will have (a
 * track about to change between mono and stereo). A processor that could
 * not be made is reported in a notice. `lock` is held.
 */
static void fx_plan_locked(bm_app *a, const bm_model *m, uint32_t lo, uint32_t hi, uint8_t channels)
{
    fx_plan *pl = a->fx_plan;
    pl->n = 0;
    if (!a->engine) return;
    uint32_t n_made = 0;
    for (uint32_t i = lo; i < hi; i++) {
        const fx_live *l = fx_live_at(a, i);
        fx_want w = fx_wanted(m, i);
        if (!l && !w.s) continue;
        if (channels) w.channels = channels;
        fx_change *c = &pl->entries[pl->n++];
        *c = (fx_change){ .address = i };
        if (!w.s) {
            c->what = FX_CLEAR;
        } else if (fx_live_matches(l, &w)) {
            if (l->bypass != w.s->bypass) c->what = FX_BYPASS;
        } else {
            int err;
            c->made = fx_make_locked(a, w.s, w.desc, w.channels, &err);
            if (c->made) {
                c->what = FX_REPLACE;
                n_made++;
            } else {
                if (l) c->what = FX_CLEAR;   /* old processor no longer fits */
                const bool master = i >= FX_MASTER0;
                notice_locked(a, BM_LOG_WARN, "Insert %u of %s%s%s (%s) is not running: %s",
                              (unsigned)(i % BM_MAX_INSERTS) + 1, master ? "" : "\"", w.name,
                              master ? "" : "\"", w.s->type,
                              w.desc ? bm_strerror(err) : "this version does not have that effect");
            }
        }
    }
    if (n_made && !fx_own_reserve(a, n_made)) {
        for (uint32_t i = 0; i < pl->n; i++) {
            fx_change *c = &pl->entries[i];
            if (!c->made) continue;
            fx_destroy(c->made);
            c->made = NULL;
            c->what = fx_live_at(a, c->address) ? FX_CLEAR : FX_NONE;
        }
        notice_locked(a, BM_LOG_WARN, "Insert effects are not running: %s", bm_strerror(BM_ERR_NOMEM));
    }
}

static bool fx_push_set_v(bm_app *a, uint32_t i, bm_processor *p, bool bypass)
{
    bm_strip_kind kind;
    uint16_t slot;
    uint8_t ins;
    fx_where(i, &kind, &slot, &ins);
    bm_ctl_msg m;
    memset(&m, 0, sizeof m);
    m.frame = BM_FRAME_NOW;
    m.type = BM_CTL_INSERT_SET;
    m.strip_kind = (uint8_t)kind;
    m.strip = slot;
    m.index = ins;
    m.data.ptr = p;
    /* Invalidate before queuing. A failed edit may also drop one meter
     * window, but the next watch cannot include samples of an old insert. */
    a->insert_meter_epoch++;
    if (!p) return push_v(a, &m);
    /* The slot keeps the bypass of the one before: both go, or neither. */
    bm_ctl_msg two[2] = { m, m };
    two[1].type = BM_CTL_INSERT_BYPASS;
    two[1].data.ptr = NULL;
    two[1].value.u = bypass ? 1u : 0u;
    if (a->grouping) return push_v(a, &two[0]) && push_v(a, &two[1]);
    bm_ctlq *q = bm_engine_ctl_queue(a->engine);
    if (a->running)
        for (int w = 0; w < 500 && bm_ctlq_capacity(q) - bm_ctlq_count(q) < 2; w++)
            bm_sleep_ns(1000 * 1000);
    return bm_ctlq_push_n(q, two, 2);
}

static bool fx_push_bypass_v(bm_app *a, uint32_t i, bool bypass)
{
    bm_strip_kind kind;
    uint16_t slot;
    uint8_t ins;
    fx_where(i, &kind, &slot, &ins);
    bm_ctl_msg m;
    memset(&m, 0, sizeof m);
    m.frame = BM_FRAME_NOW;
    m.type = BM_CTL_INSERT_BYPASS;
    m.strip_kind = (uint8_t)kind;
    m.strip = slot;
    m.index = ins;
    m.value.u = bypass ? 1u : 0u;
    a->insert_meter_epoch++;
    return push_v(a, &m);
}

/* Sends what the plan says.  In a group the messages are only collected
 * (the group's push decides); otherwise each is pushed now. */
static void fx_push_v(bm_app *a, const bm_model *m)
{
    fx_plan *pl = a->fx_plan;
    /* Free nodes before any additions, even when undo restores a completely
     * different set of occupied positions at the shared capacity. */
    for (uint32_t i = 0; i < pl->n; i++) {
        fx_change *c = &pl->entries[i];
        if (c->what == FX_CLEAR) c->sent = fx_push_set_v(a, c->address, NULL, false);
    }
    for (uint32_t i = 0; i < pl->n; i++) {
        fx_change *c = &pl->entries[i];
        if (c->what == FX_REPLACE)
            c->sent = fx_push_set_v(a, c->address, c->made, fx_wanted(m, c->address).s->bypass);
        else if (c->what == FX_BYPASS)
            c->sent = fx_push_bypass_v(a, c->address, fx_wanted(m, c->address).s->bypass);
    }
}

/* Commit only what was sent; otherwise the audio thread never saw `made`. */
static void fx_commit_locked(bm_app *a, const bm_model *m)
{
    fx_plan *pl = a->fx_plan;
    for (uint32_t i = 0; i < pl->n; i++) {
        const fx_change *c = &pl->entries[i];
        if (c->sent && c->what == FX_CLEAR) fx_live_remove(a, c->address);
    }
    for (uint32_t i = 0; i < pl->n; i++) {
        const fx_change *c = &pl->entries[i];
        if (!c->sent) {
            fx_destroy(c->made);
        } else if (c->what == FX_REPLACE) {
            const fx_want w = fx_wanted(m, c->address);
            fx_live_store(a, c->address, c->made, w.desc, w.strip_id, w.channels, w.s);
        } else if (c->what == FX_BYPASS) {
            fx_live_at(a, c->address)->bypass = fx_wanted(m, c->address).s->bypass;
        }
        if (c->key_sent) fx_live_at(a, c->address)->key = c->key;
    }
    pl->n = 0;
}

static void fx_discard_locked(bm_app *a)
{
    fx_plan *pl = a->fx_plan;
    for (uint32_t i = 0; i < pl->n; i++) fx_destroy(pl->entries[i].made);
    pl->n = 0;
}

/* ---- side-chains ----------------------------------------------------------
 *
 * The key of a keyable slot follows from the
 * model: its effect has a side-chain input and the switch is on: the slot
 * of the track key_track (BM_KEY_SILENT when there is none); otherwise the
 * slot listens to itself.  The realtime side has it from BM_CTL_INSERT_KEY,
 * and loses it to BM_KEY_SELF with every BM_CTL_INSERT_SET of the slot, so
 * keys_push_v goes after fx_push_v, in the same group, and fx_commit_locked
 * records what was sent.  Since the key depends on the tracks, every keyed
 * slot is looked at whatever range the plan covers.
 * --------------------------------------------------------------------- */

static uint32_t key_wanted(const bm_model *m, uint32_t i)
{
    const fx_want w = fx_wanted(m, i);
    if (!w.s || !w.s->sidechain || !bm_fx_sidechain(w.desc)) return BM_KEY_SELF;
    const int t = w.s->key_track ? bm_model_find_track(m, w.s->key_track) : -1;
    return t < 0 ? BM_KEY_SILENT : m->tracks[t].slot;
}

static bool push_key_v(bm_app *a, uint32_t i, uint32_t key)
{
    bm_strip_kind kind;
    uint16_t slot;
    uint8_t ins;
    fx_where(i, &kind, &slot, &ins);
    bm_ctl_msg msg;
    memset(&msg, 0, sizeof msg);
    msg.frame = BM_FRAME_NOW;
    msg.type = BM_CTL_INSERT_KEY;
    msg.strip_kind = (uint8_t)kind;
    msg.strip = slot;
    msg.index = ins;
    msg.value.u = key;
    a->insert_meter_epoch++;
    return push_v(a, &msg);
}

/* After fx_push_v (vlock, in its group): the keys the model `m` wants, for
 * every slot that has a processor once the plan's messages are read. */
static void keys_push_v(bm_app *a, const bm_model *m)
{
    fx_plan *pl = a->fx_plan;
    if (!a->engine) return;
    /* A key can change even when the plan is for another strip (e.g. its
     * source track went away). Include those keyable live entries as well. */
    const uint32_t planned = pl->n;
    uint32_t j = 0;
    for (uint32_t i = 0; i < a->fx_live_n; i++) {
        const uint32_t address = a->fx_live[i].address;
        while (j < planned && pl->entries[j].address < address) j++;
        if (j < planned && pl->entries[j].address == address) continue;
        pl->entries[pl->n++] = (fx_change){ .address = address };
    }
    for (uint32_t i = 0; i < pl->n; i++) {
        fx_change *c = &pl->entries[i];
        if (c->sent && c->what == FX_CLEAR) continue;
        const fx_live *l = fx_live_at(a, c->address);
        const bool replaced = c->sent && c->what == FX_REPLACE;
        if (!l && !replaced) continue;
        const uint32_t have = replaced ? BM_KEY_SELF : l->key;
        const uint32_t want = key_wanted(m, c->address);
        if (want != have && push_key_v(a, c->address, want)) {
            c->key = want;
            c->key_sent = true;
        }
    }
}

/* The flat slots of one strip. */
static void fx_range(bm_strip_kind kind, uint16_t slot, uint32_t *lo, uint32_t *hi)
{
    *lo = fx_index(kind, slot, 0);
    *hi = *lo + BM_MAX_INSERTS;
}

/* ------------------------------------------------------------------------
 * Takes
 * --------------------------------------------------------------------- */

static bool take_dir_locked(const bm_app *a, uint32_t number, char *out, size_t outlen)
{
    char rel[32];
    snprintf(rel, sizeof rel, "takes/%04u", (unsigned)number);
    return bm_path_join(out, outlen, a->model.session_dir, rel);
}

static bool highest_take_cb(void *user, const char *name, bool is_dir)
{
    uint32_t *highest = user;
    if (!is_dir) return true;
    uint32_t n = 0;
    for (const char *p = name; *p; p++) {
        if (*p < '0' || *p > '9' || n > 100000000u) return true;   /* not a take */
        n = n * 10 + (uint32_t)(*p - '0');
    }
    if (n > *highest) *highest = n;
    return true;
}

/* The highest number there is, plus one: no take gets the number of another
 * that is still there. */
static uint32_t next_take_number_locked(const bm_app *a)
{
    char takes[BM_PATH_LEN];
    uint32_t highest = 0;
    if (bm_path_join(takes, sizeof takes, a->model.session_dir, "takes"))
        bm_fs_list(takes, highest_take_cb, &highest);
    return highest + 1;
}

/* 16 bytes that will not repeat: time, a counter, the object's address,
 * mixed.  Identification, not cryptography. */
static void make_uuid(const bm_app *a, uint8_t out[16])
{
    static uint64_t counter;
    uint64_t seed[2] = { (uint64_t)bm_wallclock_ms() ^ ((uint64_t)(uintptr_t)a << 20),
                         bm_time_ns() + (++counter) * 0x9E3779B97F4A7C15ull };
    for (int i = 0; i < 2; i++) {
        uint64_t z = seed[i] + 0x9E3779B97F4A7C15ull;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        z ^= z >> 31;
        memcpy(out + 8 * i, &z, 8);
    }
}

/* ------------------------------------------------------------------------
 * The session timeline
 * --------------------------------------------------------------------- */

static uint32_t engine_rate_locked(const bm_app *a)
{
    return a->running ? a->info.sample_rate : a->model.settings.sample_rate;
}

static int tl_find(const bm_app *a, uint32_t number)
{
    for (int i = 0; i < a->tl_n; i++)
        if (a->tl[i].number == number) return i;
    return -1;
}

/* A take's length in frames of the engine's rate; 0 when it is unknown. */
static bm_frames_t tl_length(const bm_app *a, uint32_t number)
{
    int i = tl_find(a, number);
    return i < 0 ? 0 : bm_timeline_length(&a->tl[i], engine_rate_locked(a));
}

static bm_frames_t tl_start_of(const bm_app *a, uint32_t number)
{
    int i = tl_find(a, number);
    return i < 0 ? 0 : a->tl_start[i];
}

/* Zero is reserved for no instance. */
static uint32_t next_instance(uint32_t *serial)
{
    if (++*serial == 0) ++*serial;
    return *serial;
}

static uint32_t take_instance_locked(bm_app *a)
{
    const uint32_t take = bm_tp_shown(&a->tp) == BM_TRANSPORT_RECORDING ? 0 : a->tp.take;
    if (take != a->edit_take) {
        a->edit_take = take;
        next_instance(&a->take_instance);
    }
    return take ? a->take_instance : 0;
}

/* A transport from the beginning, for an engine that goes on running: its
 * count of plays (the epoch) goes on too.  The engine drops timed messages
 * of an epoch it has played already, so a count that began at 0 again
 * would have the first play in the new session lose its automation. */
static void tp_reset_locked(bm_app *a)
{
    const uint32_t epoch = a->tp.epoch;
    bm_tp_init(&a->tp);
    a->tp.epoch = epoch;
    a->edit_take = 0;
    /* Another session: its takes have nothing to do with the loop. */
    a->loop_on = false;
    a->loop_start = a->loop_end = 0;
}

/* Lists the session's takes again and lays them out.  When the selected
 * take is no longer there (another session, no session) and nothing is
 * going on, no take is selected: that is LIVE (sources_follow_locked). */
static void timeline_rebuild_locked(bm_app *a)
{
    free(a->tl);
    free(a->tl_start);
    a->tl = NULL;
    a->tl_start = NULL;
    a->tl_n = 0;
    a->tl_end = 0;

    const char *dir = a->model.session_dir;
    int n = dir[0] ? bm_session_list_takes(dir, NULL, 0) : 0;
    if (n > 0) {
        a->tl = calloc((size_t)n, sizeof *a->tl);
        a->tl_start = calloc((size_t)n, sizeof *a->tl_start);
        int got = a->tl && a->tl_start ? bm_session_list_takes(dir, a->tl, n) : 0;
        a->tl_n = got < 0 ? 0 : (got > n ? n : got);
        a->tl_end = bm_timeline_layout(a->tl, a->tl_n, engine_rate_locked(a), a->tl_start);
    }
    if (a->tp.take && bm_tp_idle(&a->tp) && tl_find(a, a->tp.take) < 0) bm_tp_seek(&a->tp, 0, 0);
}

/* Has bm_playback open the take (the transport is stopped).  Says what is
 * wrong with a take that plays only in part. */
static int open_take_locked(bm_app *a, uint32_t number)
{
    char dir[BM_PATH_LEN];
    if (number == 0 || a->model.session_dir[0] == '\0') return BM_ERR_NOT_FOUND;
    if (a->open_take == number) return BM_OK;
    if (!take_dir_locked(a, number, dir, sizeof dir)) return BM_ERR_INVALID;

    bm_take_info info;
    a->open_take = 0;
    bm_model *m = malloc(sizeof *m);     /* too large for a thread's stack */
    if (!m) return BM_ERR_NOMEM;
    copy_model_locked(a, m);
    int rc = bm_playback_open(a->playback, dir, m, &info);
    free(m);
    if (rc != BM_OK) return rc;
    a->open_take = number;
    a->take_info = info;
    if (info.n_unreadable || info.n_short)
        notice_locked(a, BM_LOG_WARN,
                      "Take %u: %s; %u track file(s) play as silence where they are missing",
                      (unsigned)number, info.problem, (unsigned)(info.n_unreadable + info.n_short));
    if (info.edits_error != BM_OK)
        notice_locked(a, BM_LOG_WARN,
                      "Take %u: what was deleted in it cannot be read (edits.json: %s); it plays "
                      "as it was recorded",
                      (unsigned)number, bm_strerror(info.edits_error));
    return BM_OK;
}

static const char *open_error_text(int rc)
{
    switch (rc) {
    case BM_ERR_UNSUPPORTED: return "it was recorded at another sample rate than the engine runs at";
    case BM_ERR_STATE:       return "it was not finished; open the session again to repair it";
    case BM_ERR_NOT_FOUND:   return "it has no track files";
    case BM_ERR_FORMAT:      return "none of its track files can be read";
    default:                 return bm_strerror(rc);
    }
}

/* ------------------------------------------------------------------------
 * Takes
 * --------------------------------------------------------------------- */

static void take_learned_locked(bm_app *a);

/* Only the real session model goes to disk; take selection/source is transient. */
static void model_disk_sources(bm_model *m)
{
    for (uint32_t i = 0; i < m->n_tracks; i++) m->tracks[i].source = BM_SOURCE_LIVE;
}

static void session_dirty_v(bm_app *a)
{
    if (!a->model.session_dir[0]) return;
    const uint64_t now = bm_time_ns();
    if (a->save_generation == a->saved_generation) a->save_deadline = now + SESSION_MAX_DELAY_NS;
    a->save_generation++;
    a->save_due = now + SESSION_SAVE_NS;
}

static history_edit *history_at_v(bm_app *a, unsigned pos)
{
    return &a->history[(a->history_head + pos) % APP_HISTORY_MAX];
}

static void history_free(history_edit *e)
{
    free(e->mixer);
    free(e->settings);
    free(e->cut);
    free(e->reset);
}

static void history_reset_v(bm_app *a)
{
    for (unsigned i = 0; i < a->history_len; i++) history_free(history_at_v(a, i));
    a->history_head = a->history_pos = a->history_len = 0;
    a->saved_generation = a->save_generation;
    a->save_retry = 0;
}

static unsigned history_flags_v(const bm_app *a)
{
    return (a->history_pos ? 1u : 0u) | (a->history_pos < a->history_len ? 2u : 0u);
}

static void history_append_v(bm_app *a, history_edit e)
{
    while (a->history_len > a->history_pos) history_free(history_at_v(a, --a->history_len));
    if (a->history_len == APP_HISTORY_MAX) {
        history_free(history_at_v(a, 0));
        a->history_head = (a->history_head + 1) % APP_HISTORY_MAX;
        a->history_len--;
    }
    /* Seal the predecessor even if this entry later coalesces to a no-op. */
    if (a->history_len) history_at_v(a, a->history_len - 1)->moved_ns = 0;
    *history_at_v(a, a->history_len++) = e;
    a->history_pos = a->history_len;
}

static int read_take_identity(const char *dir, take_identity *out)
{
    bm_fs_info info;
    const int rc = bm_fs_lstat(dir, &info);
    if (rc != BM_OK) return rc;
    if (!info.is_dir) return BM_ERR_NOT_FOUND;
    *out = (take_identity){ .device = info.device, .inode = info.inode };
    (void)bm_session_take_uuid(dir, out->uuid);
    return BM_OK;
}

static bool same_take_identity(const take_identity *x, const take_identity *y)
{
    return x->device == y->device && x->inode == y->inode && strcmp(x->uuid, y->uuid) == 0;
}

static bool continuous_param(bm_param p)
{
    return p == BM_PARAM_TRIM || p == BM_PARAM_GAIN || p == BM_PARAM_PAN || p == BM_PARAM_SEND;
}

/* Only the tip can absorb a move. Never search back for a matching gesture:
 * a different accepted edit (including one by another client) splits it. */
static void history_scalar_v(bm_app *a, history_edit e, const char *gesture, bool debounce)
{
    e.client &= ~BM_APP_CLIENT_CLAMPED;
    if (gesture) bm_strlcpy(e.gesture, gesture, sizeof e.gesture);
    e.moved_ns = bm_time_ns();
    history_edit *last = a->history_pos ? history_at_v(a, a->history_pos - 1) : NULL;
    if (last && last->moved_ns && a->history_pos == a->history_len &&
        last->kind == e.kind && last->strip == e.strip && last->bus == e.bus &&
        last->param == e.param && last->fx == e.fx && last->fx_param == e.fx_param &&
        last->take == e.take && (!e.take || same_take_identity(&last->take_id, &e.take_id)) &&
        last->origin == e.origin && last->client == e.client &&
        last->legacy_gesture == e.legacy_gesture && strcmp(last->gesture, e.gesture) == 0 &&
        (e.gesture[0] || e.legacy_gesture || (debounce && e.moved_ns - last->moved_ns < SESSION_SAVE_NS))) {
        last->after = e.after;
        last->after_present = e.after_present;
        last->moved_ns = e.moved_ns;
        if (last->before == e.after && last->before_present == e.after_present)
            a->history_len = --a->history_pos;
    } else {
        history_append_v(a, e);
    }
}

/* An explicit insert gesture targets one slot rather than one parameter.
 * Keep the first value of every field and the final values, including enum
 * and boolean fields (e.g. engaging a newly placed EQ band). */
static void history_insert_v(bm_app *a, history_edit e, const char *gesture, uint32_t param,
                             float old, const float *values)
{
    e.moved_ns = bm_time_ns();
    history_edit *last = a->history_pos ? history_at_v(a, a->history_pos - 1) : NULL;
    if (last && last->moved_ns && a->history_pos == a->history_len &&
        last->fx == e.fx && last->kind == e.kind && last->strip == e.strip &&
        last->client == e.client && strcmp(last->gesture, gesture) == 0) {
        last->fx_after[param] = values[param];
        last->moved_ns = e.moved_ns;
        for (uint32_t i = 0; i < BM_FX_MAX_PARAMS; i++)
            if (last->fx_before[i] != last->fx_after[i]) return;
        a->history_len = --a->history_pos;
        return;
    }
    bm_strlcpy(e.gesture, gesture, sizeof e.gesture);
    memcpy(e.fx_before, values, sizeof e.fx_before);
    memcpy(e.fx_after, values, sizeof e.fx_after);
    e.fx_before[param] = old;
    history_append_v(a, e);
}

/* A caller making a structural edit may fail before changing anything. */
static bm_model *history_copy_v(const bm_app *a)
{
    bm_model *before = malloc(sizeof *before);
    if (before) *before = a->model;
    return before;
}

/* A deleted take is not undoable, and its number can be reused. Keep unrelated
 * entries and keep the cursor between the same surviving undo/redo entries. */
static void history_forget_take_v(bm_app *a, uint32_t take, const take_identity *id)
{
    unsigned w = 0, pos = 0;
    for (unsigned i = 0; i < a->history_len; i++) {
        history_edit *e = history_at_v(a, i);
        if (e->take == take && (!id || same_take_identity(&e->take_id, id))) history_free(e);
        else {
            if (i < a->history_pos) pos++;
            *history_at_v(a, w++) = *e;
        }
    }
    if (pos && w != a->history_len) history_at_v(a, pos - 1)->moved_ns = 0;
    a->history_len = w;
    a->history_pos = pos;
}

static bool mixer_equal(const bm_model *a, const bm_model *b)
{
    return a->n_tracks == b->n_tracks && a->n_buses == b->n_buses && a->n_mappings == b->n_mappings &&
           a->master.gain_db == b->master.gain_db && a->master.mute == b->master.mute &&
           a->master.n_outputs == b->master.n_outputs &&
           memcmp(a->master.outputs, b->master.outputs, sizeof a->master.outputs) == 0 &&
           a->n_extra_inserts == b->n_extra_inserts &&
           memcmp(a->extra_inserts, b->extra_inserts, a->n_extra_inserts * sizeof a->extra_inserts[0]) == 0 &&
           memcmp(a->master.inserts, b->master.inserts, sizeof a->master.inserts) == 0 &&
           memcmp(a->tracks, b->tracks, a->n_tracks * sizeof a->tracks[0]) == 0 &&
           memcmp(a->buses, b->buses, a->n_buses * sizeof a->buses[0]) == 0 &&
           memcmp(a->mappings, b->mappings, a->n_mappings * sizeof a->mappings[0]) == 0;
}

static void history_mixer_v(bm_app *a, bm_model *before)
{
    if (!before) return;
    if (mixer_equal(before, &a->model)) free(before);
    else {
        history_append_v(a, (history_edit){ .mixer = before });
        session_dirty_v(a);
    }
}

/* Snapshot under vlock, but a disk write must never hold back MIDI. */
static int save_session_locked(bm_app *a, bool force, bool due)
{
    if (!a->model.session_dir[0]) return force ? BM_ERR_STATE : BM_OK;
    take_learned_locked(a);
    bm_mutex_lock(a->vlock);
    const uint64_t generation = a->save_generation, now = bm_time_ns();
    if (!force && (generation == a->saved_generation ||
                   (due && ((now < a->save_due && now < a->save_deadline) || now < a->save_retry)))) {
        bm_mutex_unlock(a->vlock);
        return BM_OK;
    }
    bm_model *m = malloc(sizeof *m);     /* too large for a thread's stack */
    if (!m) {
        a->save_retry = bm_time_ns() + SESSION_RETRY_NS;
        bm_mutex_unlock(a->vlock);
        return BM_ERR_NOMEM;
    }
    *m = a->model;
    bm_mutex_unlock(a->vlock);
    model_disk_sources(m);
    const int rc = bm_session_save(m->session_dir, m);
    free(m);
    bm_mutex_lock(a->vlock);
    if (rc == BM_OK) {
        a->saved_generation = generation;
        a->save_deadline = bm_time_ns() + SESSION_MAX_DELAY_NS;
        a->save_retry = 0;
    } else {
        a->save_retry = bm_time_ns() + SESSION_RETRY_NS;
    }
    bm_mutex_unlock(a->vlock);
    return rc;
}

static int autosave_locked(bm_app *a, const char *when)
{
    const int rc = save_session_locked(a, false, false);
    if (rc != BM_OK)
        notice_locked(a, BM_LOG_WARN, "The session could not be saved %s: %s", when, bm_strerror(rc));
    return rc;
}

/* ---- automation.mid ------------------------------------------------------
 *
 * The file is made from the finished log and can be made again at any time
 * (SESSION_FORMAT.md 2.4), so nothing waits for it: a log of hours of
 * constant movement takes seconds to turn into a .mid, and the take is
 * complete without it.  A short log is exported on the spot, before the
 * take is announced; a long one on a thread of its own, with copies of
 * everything it needs, while the server goes on answering.
 */
#define MID_INLINE_BYTES (4u << 20)     /* 175 000 changes: some 30 ms */

typedef struct mid_job {
    bm_app  *app;
    char     dir[BM_PATH_LEN];
    uint32_t rate, take;
    bm_model model;
    int      rc;
} mid_job;

static void mid_job_run(void *arg)
{
    mid_job *j = arg;
    j->rc = bm_automation_export_mid(j->dir, j->rate, &j->model, j->take);
    if (j->rc != BM_OK)
        notice_locked(j->app, BM_LOG_WARN, "Take %u: MIDI export failed: %s", (unsigned)j->take,
                      bm_strerror(j->rc));
}

typedef struct clone_job {
    char root[BM_PATH_LEN], name[201];
    bm_model snapshot;         /* session_dir is the source */
    bm_thread *mid_thread;
    mid_job *mid;
    atomic_bool done;
    int rc;
} clone_job;

static void clone_run(void *arg)
{
    clone_job *j = arg;
    if (j->mid_thread) {       /* wait here, not on the server thread */
        bm_thread_join(j->mid_thread);
        free(j->mid);
    }
    j->rc = bm_session_clone(j->root, j->name, j->snapshot.session_dir, &j->snapshot, true);
    atomic_store_explicit(&j->done, true, memory_order_release);
}

static bool clone_busy_locked(bm_app *a, bool wait)
{
    if (!a->clone_thread) return false;
    clone_job *j = a->clone_job;
    if (!wait && !atomic_load_explicit(&j->done, memory_order_acquire)) return true;
    bm_thread_join(a->clone_thread);
    a->clone_thread = NULL;
    a->clone_job = NULL;
    if (j->rc == BM_OK)
        notice_locked(a, BM_LOG_INFO, "Session cloned: %s", j->name);
    else
        notice_locked(a, BM_LOG_ERROR, "Could not clone session %s: %s", j->name,
                      j->rc == BM_ERR_FORMAT ? "a take contains a link or an unexpected file type"
                                             : bm_strerror(j->rc));
    free(j);
    return false;
}

/* Waits for the export under way, if any.  Returns the take it was for (0 =
 * there was none) and how it went. */
static uint32_t mid_join_locked(bm_app *a, int *rc)
{
    if (!a->mid_thread) return 0;
    bm_thread_join(a->mid_thread);
    const uint32_t take = a->mid_job->take;
    if (rc) *rc = a->mid_job->rc;
    free(a->mid_job);
    a->mid_thread = NULL;
    a->mid_job = NULL;
    return take;
}

static void export_mid_locked(bm_app *a, const char *dir, uint32_t take)
{
    char log[BM_PATH_LEN];
    bm_fs_info info;
    mid_join_locked(a, NULL);                /* one at a time */
    mid_job *j = malloc(sizeof *j);
    if (!j) return;
    j->app = a;
    j->rate = a->info.sample_rate;
    j->take = take;
    j->rc = BM_OK;
    bm_strlcpy(j->dir, dir, sizeof j->dir);
    copy_model_locked(a, &j->model);
    const bool big = bm_path_join(log, sizeof log, dir, "automation.bmal") &&
                     bm_fs_stat(log, &info) == BM_OK && info.size > MID_INLINE_BYTES;
    if (big && (a->mid_thread = bm_thread_create("bm-mid", BM_PRIO_NORMAL, mid_job_run, j)) != NULL) {
        a->mid_job = j;
        return;
    }
    mid_job_run(j);
    free(j);
}

/* Orchestration, "Record" (docs/ARCHITECTURE.md): everything up to the
 * moment the engine is told. */
static int start_take_locked(bm_app *a)
{
    bm_take_spec spec;
    memset(&spec, 0, sizeof spec);

    /* The engine latches the armed tracks in ascending slot order; the
     * take's channel order must be the same. */
    for (uint16_t slot = 0; slot < BM_MAX_TRACKS; slot++) {
        int i = bm_model_find_track_slot(&a->model, slot);
        if (i < 0 || !a->model.tracks[i].rec_arm) continue;
        if (resolve_input_locked(a, &a->model.tracks[i].input, 0) == BM_NO_INPUT)
            notice_locked(a, BM_LOG_WARN, "Track \"%s\" has no input that is open: it is recorded as silence",
                          a->model.tracks[i].name);
        bm_take_track *tt = &spec.tracks[spec.n_tracks++];
        tt->track_id = a->model.tracks[i].id;
        tt->channels = a->model.tracks[i].channels;
        bm_strlcpy(tt->name, a->model.tracks[i].name, sizeof tt->name);
    }
    if (spec.n_tracks == 0) return BM_ERR_INVALID;

    uint32_t number = next_take_number_locked(a);
    if (!take_dir_locked(a, number, spec.dir, sizeof spec.dir)) return BM_ERR_INVALID;
    make_uuid(a, spec.take_uuid);
    spec.start_unix_ms = bm_wallclock_ms();
    spec.sample_rate = a->info.sample_rate;
    spec.bit_depth = a->model.settings.bit_depth;

    bm_model *at_start = malloc(sizeof *at_start);   /* too large for a thread's stack */
    if (!at_start) return BM_ERR_NOMEM;
    int rc = bm_recorder_start(a->recorder, &spec);
    if (rc != BM_OK) {
        free(at_start);
        return rc;
    }
    copy_model_locked(a, at_start);
    rc = bm_automation_start(a->automation, spec.dir, at_start, spec.take_uuid,
                             spec.start_unix_ms);
    free(at_start);
    if (rc != BM_OK) {
        bm_automation_stop(a->automation, 0);   /* whatever it had begun */
        bm_recorder_cancel(a->recorder);        /* no take of zero frames is left */
        return rc;
    }
    a->auto_dropped = bm_automation_dropped(a->automation);
    a->rec_take = number;
    a->rec_stop_asked = false;
    timeline_rebuild_locked(a);
    a->rec_start = a->tl_end;              /* where the last take ends */
    bm_strlcpy(a->rec_dir, spec.dir, sizeof a->rec_dir);
    return BM_OK;
}

/* The take could not be started after all: the engine was never told.
 * Nothing of it stays in the session. */
static void abandon_take_locked(bm_app *a)
{
    bm_automation_stop(a->automation, 0);
    bm_recorder_cancel(a->recorder);
    a->rec_take = 0;
    timeline_rebuild_locked(a);
    emit_type_locked(a, BM_APP_EVT_TAKES);     /* whoever saw it appear sees it go */
}

/* The engine stopped recording after `frames` frames: finish the files. */
static void finish_take_locked(bm_app *a, bm_frames_t frames)
{
    uint32_t number = a->rec_take;
    a->rec_take = 0;
    if (number == 0) return;

    /* A take the recorder ended by itself (disk full, write error) is as
     * long as its files, not as long as the transport ran on. */
    bm_recorder_stats rs;
    bm_recorder_get_stats(a->recorder, &rs);
    const int early = rs.error;
    if (early != BM_OK && rs.frames_written < frames) frames = rs.frames_written;

    /* The log first: the recorder's stop removes the RECORDING marker, and
     * a take without the marker must be complete (SESSION_FORMAT 2.4). */
    int arc = bm_automation_stop(a->automation, frames);
    if (arc != BM_OK)
        notice_locked(a, BM_LOG_ERROR, "Take %u: closing the automation log failed: %s",
                      (unsigned)number, bm_strerror(arc));
    const uint64_t lost = bm_automation_dropped(a->automation) - a->auto_dropped;
    if (lost)
        notice_locked(a, BM_LOG_WARN, "Take %u: %llu fader moves were not recorded",
                      (unsigned)number, (unsigned long long)lost);

    int rc = bm_recorder_stop(a->recorder, frames);
    if (early != BM_OK)
        notice_locked(a, BM_LOG_ERROR, "Take %u was stopped early after %.1f s: %s",
                      (unsigned)number, (double)frames / (double)a->info.sample_rate,
                      early == BM_ERR_NO_SPACE ? "the disk is full" : bm_strerror(early));
    else if (rc != BM_OK)
        notice_locked(a, BM_LOG_ERROR, "Take %u: closing the audio files failed: %s",
                      (unsigned)number, bm_strerror(rc));
    /* From a log that lost something, too: it is valid up to there. */
    export_mid_locked(a, a->rec_dir, number);

    if (rs.dropped_frames)
        notice_locked(a, BM_LOG_WARN,
                      "Take %u: the disk fell behind; %llu frames were replaced by silence",
                      (unsigned)number, (unsigned long long)rs.dropped_frames);

    /* The new take becomes the one that Play plays. */
    timeline_rebuild_locked(a);
    if (tl_find(a, number) >= 0) bm_tp_seek(&a->tp, number, 0);
    emit_type_locked(a, BM_APP_EVT_TAKES);
    autosave_locked(a, "after the take");
}

/* ------------------------------------------------------------------------
 * Transport: carrying out what bm_transport.h decides
 * --------------------------------------------------------------------- */

static void play_report_locked(bm_app *a)
{
    bm_playback_stats ps;
    bm_playback_get_stats(a->playback, &ps);
    if (ps.underruns > a->play_underruns)
        notice_locked(a, BM_LOG_WARN,
                      "Playback: the disk fell behind; %llu block(s) were silent",
                      (unsigned long long)(ps.underruns - a->play_underruns));
    if (ps.read_errors > a->play_read_errors)
        notice_locked(a, BM_LOG_ERROR,
                      "Playback: reading the take failed %llu time(s); those parts were silent",
                      (unsigned long long)(ps.read_errors - a->play_read_errors));
    a->play_underruns = ps.underruns;
    a->play_read_errors = ps.read_errors;
}

/* What an engine event (or a resync) meant. */
static void transport_result_locked(bm_app *a, bm_transport_state state, bm_frames_t engine_frame,
                                    bm_transport_state before, const bm_tp_result *res)
{
    if (state == BM_TRANSPORT_PLAYING) {
        a->play_since = engine_frame;
    } else if (state == BM_TRANSPORT_STOPPED && before == BM_TRANSPORT_PLAYING) {
        play_report_locked(a);
    }
    if (res->finish_take) finish_take_locked(a, res->take_frames);
    if (res->changed || res->finish_take) emit_type_locked(a, BM_APP_EVT_TRANSPORT);
}

/* ------------------------------------------------------------------------
 * The mix of the take
 *
 * What a take is heard with: the values of its automation log, replaced
 * for the whole take by the user's edits (bm_take_mix.h).  The engine gets
 * the log's values from bm_playback and the edits from here, before every
 * play (edits_to_engine_locked).  This side keeps the values for the pages:
 * read from the log whenever the transport goes to another place, and from
 * the engine's reports (BM_EVT_PARAM) while it plays.
 *
 * All of it under `lock`; no controller comes here.
 * --------------------------------------------------------------------- */

static int locate_strip(const bm_app *a, bm_strip_kind kind, uint32_t id,
                               uint32_t *index, uint16_t *slot);
static int locate_send(const bm_app *a, bm_param param, uint32_t bus_id, uint8_t *slot);

/* The strip in this slot, with nothing in it if another one was there. */
static take_strip *take_strip_of(bm_app *a, uint8_t kind, uint16_t slot, uint32_t id)
{
    take_strip *t = kind == BM_STRIP_TRACK ? &a->mix_track[slot]
                    : kind == BM_STRIP_BUS ? &a->mix_bus[slot] : &a->mix_master;
    if (t->id != id) {
        t->id = id;
        t->has = 0;
    }
    return t;
}

static int mix_index(uint8_t param, uint8_t bus_slot)
{
    return param == BM_PARAM_SEND ? MIX_SEND + bus_slot : param;
}

static int write_cached_mix_locked(bm_app *a)
{
    take_identity id;
    const int rc = read_take_identity(a->mix_dir, &id);
    if (rc != BM_OK) return rc;
    if (!same_take_identity(&id, &a->mix_identity)) return BM_ERR_NOT_FOUND;
    return bm_take_mix_save(a->mix_dir, &a->mix);
}

static void mix_save_locked(bm_app *a)
{
    if (!a->mix_unsaved) return;
    a->mix_unsaved = false;
    const int rc = write_cached_mix_locked(a);
    if (rc != BM_OK)
        notice_locked(a, BM_LOG_ERROR, "The changes to the take's mix could not be saved: %s",
                      bm_strerror(rc));
}

/* The session goes, or its strips are replaced: read everything again. */
static void mix_forget_locked(bm_app *a)
{
    mix_save_locked(a);
    a->mix_dir[0] = '\0';
    a->mix_frame = BM_FRAME_NOW;
}

/* The log's values at a place.  A header, a bisection and at most a key
 * frame interval of records: well under a millisecond. */
static void mix_read_log_locked(bm_app *a, const char *dir, bm_frames_t frame)
{
    enum { MAX = 2048 };
    for (uint32_t s = 0; s < BM_MAX_TRACKS; s++) a->mix_track[s].has = 0;
    for (uint32_t k = 0; k < BM_MAX_BUSES; k++) a->mix_bus[k].has = 0;
    a->mix_master.has = 0;
    bm_replay_log *log = NULL;
    if (dir[0] == '\0' || bm_replay_log_open(&log, dir) != BM_OK) return;
    bm_auto_event *st = malloc((size_t)MAX * sizeof *st);
    const int n = st ? bm_replay_log_seek(log, frame, st, MAX, NULL) : 0;
    bm_replay_log_close(log);
    for (int i = 0; i < n; i++) {
        const bm_auto_event *ev = &st[i];
        const bm_strip_kind kind = (bm_strip_kind)ev->strip_kind;
        const bm_param p = (bm_param)ev->param;
        uint32_t index;
        uint16_t slot;
        uint8_t send;
        if (!(ev->value == ev->value) || !bm_param_is_automatable(p) ||
            !bm_param_applies(kind, p) || locate_strip(a, kind, ev->strip_id, &index, &slot) != BM_OK ||
            locate_send(a, p, ev->bus_id, &send) != BM_OK)
            continue;
        take_strip *t = take_strip_of(a, ev->strip_kind, slot, kind == BM_STRIP_MASTER ? 0 : ev->strip_id);
        const int k = mix_index(ev->param, send);
        t->has |= (uint16_t)(1u << k);
        t->value[k] = bm_param_clamp(p, ev->value);
    }
    free(st);
}

/* Follows the transport to another take or another place in it. */
static void mix_follow_locked(bm_app *a)
{
    char dir[BM_PATH_LEN];
    if (a->tp.take == 0 || a->model.session_dir[0] == '\0' ||
        !take_dir_locked(a, a->tp.take, dir, sizeof dir))
        dir[0] = '\0';
    const bool other = strcmp(dir, a->mix_dir) != 0;
    /* A play that ended can have left the transport where it began (the end
     * of a take leads to its start), and the values where it ended. */
    const bool over = a->mix_moved && bm_tp_idle(&a->tp);
    if (!other && !over && !a->mix_layout_dirty && a->mix_frame == a->tp.frame) return;
    if (other) {
        mix_save_locked(a);
        bm_strlcpy(a->mix_dir, dir, sizeof a->mix_dir);
    }
    if (other || a->mix_frame == BM_FRAME_NOW) {
        a->mix.n = 0;
        int rc = dir[0] ? read_take_identity(dir, &a->mix_identity) : BM_OK;
        if (rc == BM_OK && dir[0]) rc = bm_take_mix_load(dir, &a->mix);
        if (rc != BM_OK)
            notice_locked(a, BM_LOG_WARN,
                          "Take %u: the changes made to its mix cannot be read (%s); it is as recorded",
                          (unsigned)a->tp.take, bm_strerror(rc));
    }
    a->mix_frame = a->tp.frame;
    a->mix_moved = false;
    a->mix_layout_dirty = false;
    mix_read_log_locked(a, dir, a->tp.frame);
    emit_type_locked(a, BM_APP_EVT_TAKE_MIX);
}

/* Where the take has a parameter now, and from where. */
static bm_take_source mix_value_locked(bm_app *a, uint8_t kind, uint16_t slot, uint32_t id,
                                       uint8_t param, uint8_t bus_slot, uint32_t bus_id, float *v)
{
    const bm_mix_edit *e = bm_take_mix_find(&a->mix, kind, id, param, bus_id);
    const take_strip *t = take_strip_of(a, kind, slot, id);
    const int k = mix_index(param, bus_slot);
    *v = e ? e->value : t->has & (1u << k) ? t->value[k] : 0.0f;
    return e ? BM_TAKE_EDITED : t->has & (1u << k) ? BM_TAKE_RECORDED : BM_TAKE_NONE;
}

static void emit_take_param_locked(bm_app *a, uint8_t kind, uint16_t slot, uint32_t id,
                                   uint8_t param, uint8_t bus_slot, uint32_t bus_id, uint32_t client)
{
    bm_app_event ev;
    memset(&ev, 0, sizeof ev);
    ev.type = BM_APP_EVT_TAKE_PARAM;
    ev.strip_kind = kind;
    ev.strip_id = id;
    ev.param = param;
    ev.bus_id = bus_id;
    ev.client = client;
    ev.take_source = (uint8_t)mix_value_locked(a, kind, slot, id, param, bus_slot, bus_id, &ev.value);
    emit_locked(a, &ev);
}

/* The engine replayed a change of the take that plays. */
static void mix_replayed_locked(bm_app *a, const bm_ctl_msg *m)
{
    uint32_t id = 0, bus_id = 0;
    int i = 0;
    if (!bm_tp_engine_has_position(&a->tp)) return;     /* of a play that is over */
    if (m->strip_kind == BM_STRIP_TRACK) {
        if ((i = bm_model_find_track_slot(&a->model, m->strip)) < 0) return;
        id = a->model.tracks[i].id;
    } else if (m->strip_kind == BM_STRIP_BUS) {
        if ((i = bm_model_find_bus_slot(&a->model, m->strip)) < 0) return;
        id = a->model.buses[i].id;
    }
    if (m->param == BM_PARAM_SEND) {
        if ((i = bm_model_find_bus_slot(&a->model, m->index)) < 0) return;
        bus_id = a->model.buses[i].id;
    }
    take_strip *t = take_strip_of(a, m->strip_kind, m->strip, id);
    const int k = mix_index(m->param, m->index);
    const float v = bm_param_clamp((bm_param)m->param, m->value.f);
    if ((t->has & (1u << k)) && t->value[k] == v) return;
    t->has |= (uint16_t)(1u << k);
    t->value[k] = v;
    a->mix_moved = true;
    if (!bm_take_mix_find(&a->mix, m->strip_kind, id, m->param, bus_id))
        emit_take_param_locked(a, m->strip_kind, m->strip, id, m->param, m->index, bus_id, 0);
}

/* An edit for the engine, unless its strip or send destination is gone. */
static bool take_edit_msg(const bm_app *a, const bm_mix_edit *e, bool on, bm_ctl_msg *m)
{
    uint32_t index;
    uint16_t slot;
    uint8_t send;
    if (locate_strip(a, (bm_strip_kind)e->strip_kind, e->strip_id, &index, &slot) != BM_OK ||
        locate_send(a, (bm_param)e->param, e->bus_id, &send) != BM_OK)
        return false;
    *m = bm_ctl_param((bm_strip_kind)e->strip_kind, slot, (bm_param)e->param, send,
                      e->value, BM_ORIGIN_INTERNAL);
    m->type = BM_CTL_TAKE_PARAM;
    m->aux = on;
    return true;
}

/* A lane muted for the engine, or heard again. */
static void push_lane_v(bm_app *a, const bm_lane *l, bool muted)
{
    uint32_t index;
    uint16_t slot;
    uint8_t send;
    if (locate_strip(a, (bm_strip_kind)l->strip_kind, l->strip_id, &index, &slot) != BM_OK ||
        locate_send(a, (bm_param)l->param, l->bus_id, &send) != BM_OK)
        return;                             /* the strip has been removed */
    bm_ctl_msg m = bm_ctl_param((bm_strip_kind)l->strip_kind, slot, (bm_param)l->param, send,
                                0.0f, BM_ORIGIN_INTERNAL);
    m.type = BM_CTL_LANE_MUTE;
    m.aux = muted;
    push_v(a, &m);
}

/* Right before the order to play. */
static void edits_to_engine_locked(bm_app *a)
{
    mix_follow_locked(a);
    bm_ctl_msg m;
    memset(&m, 0, sizeof m);
    m.frame = BM_FRAME_NOW;
    m.type = BM_CTL_TAKE_CLEAR;
    bm_mutex_lock(a->vlock);
    push_v(a, &m);
    for (uint32_t i = 0; a->mix_played && i < a->mix.n; i++)
        if (take_edit_msg(a, &a->mix.edit[i], true, &m)) push_v(a, &m);
    for (uint32_t i = 0; a->mix_played && i < a->lane_muted_n; i++) push_lane_v(a, &a->lane_muted[i], true);
    bm_mutex_unlock(a->vlock);
}

/* With both locks held, publish every audible change together, or none.
 * The caller commits the cache, history and deferred save only on success. */
static int push_take_edits_now_v(bm_app *a, const bm_mix_edit *edits, uint32_t n, bool on)
{
    if (!a->running || !a->mix_played || bm_tp_idle(&a->tp)) return BM_OK;
    bm_ctl_msg one;
    bm_ctl_msg *msgs = n == 1 ? &one : malloc(n * sizeof *msgs);
    if (!msgs) return BM_ERR_NOMEM;
    uint32_t count = 0;
    for (uint32_t i = 0; i < n; i++)
        if (take_edit_msg(a, &edits[i], on, &msgs[count])) count++;
    int rc = BM_OK;
    if (count) {
        bm_ctlq *q = bm_engine_ctl_queue(a->engine);
        for (int i = 0; i < 500 && bm_ctlq_capacity(q) - bm_ctlq_count(q) < count; i++)
            bm_sleep_ns(1000 * 1000);
        if (!bm_ctlq_push_n(q, msgs, count)) rc = BM_ERR_FULL;
    }
    if (msgs != &one) free(msgs);
    return rc;
}

static void mix_changed_locked(bm_app *a)
{
    a->mix_unsaved = true;
    a->mix_save_ns = bm_time_ns() + MIX_SAVE_NS;
}

/* ---- what the tracks are heard on -----------------------------------------
 *
 * With no take selected (LIVE) and while recording, every track is its
 * input.  With a take selected every track is the take: silent unless the
 * take plays and has a file for it.  There is no choice per track.
 */
static void set_source_locked(bm_app *a, bm_track_model *t, bm_source source)
{
    t->source = (uint8_t)source;
    bm_mutex_lock(a->vlock);
    if (a->rt_open)
        push_param_v(a, BM_STRIP_TRACK, t->slot, BM_PARAM_SOURCE, 0, source == BM_SOURCE_TAKE ? 1.0f : 0.0f);
    bm_mutex_unlock(a->vlock);
    bm_app_event ev;
    memset(&ev, 0, sizeof ev);
    ev.type = BM_APP_EVT_PARAM;
    ev.strip_kind = BM_STRIP_TRACK;
    ev.param = BM_PARAM_SOURCE;
    ev.origin = BM_ORIGIN_INTERNAL;
    ev.strip_id = t->id;
    ev.value = source == BM_SOURCE_TAKE ? 1.0f : 0.0f;
    emit_locked(a, &ev);
}

static void sources_follow_locked(bm_app *a)
{
    take_instance_locked(a);
    const bm_transport_state shown = bm_tp_shown(&a->tp);
    const bm_source want = a->tp.take && shown != BM_TRANSPORT_RECORDING ? BM_SOURCE_TAKE : BM_SOURCE_LIVE;
    /* A play that is still fading out: the inputs come back after it. */
    if (a->running && a->tp.take == 0 && shown == BM_TRANSPORT_STOPPED && !bm_tp_idle(&a->tp)) return;
    for (uint32_t i = 0; i < a->model.n_tracks; i++)
        if (a->model.tracks[i].source != want) set_source_locked(a, &a->model.tracks[i], want);
}

/* Does what the transport asks for, until it asks for nothing or has to
 * wait for the engine or the disk. */
static void transport_do_locked(bm_app *a)
{
    if (!a->running) return;
    for (int guard = 0; guard < 8; guard++) {
        bm_tp_step st;
        bm_tp_next(&a->tp, &st);
        switch (st.what) {
        case BM_TP_NOTHING:
            return;

        case BM_TP_STOP:
        case BM_TP_RECORD:
        case BM_TP_PLAY: {
            bm_ctl_msg m;
            memset(&m, 0, sizeof m);
            m.frame = BM_FRAME_NOW;
            m.type = st.what == BM_TP_STOP ? BM_CTL_TRANSPORT_STOP
                     : st.what == BM_TP_RECORD ? BM_CTL_TRANSPORT_RECORD : BM_CTL_TRANSPORT_PLAY;
            if (st.what == BM_TP_PLAY) {
                edits_to_engine_locked(a);
                m.aux = st.epoch;
                m.data.u64 = st.frame;
            } else if (st.what == BM_TP_STOP) {
                m.aux = a->tp.want == BM_TRANSPORT_PLAYING;    /* a seek */
            }
            bool ok;
            if (st.what == BM_TP_PLAY) {
                /* The loop of this play, as bm_playback reads it, and the
                 * order to play: in one block, the one with the other. */
                const bm_ctl_msg two[2] = { bm_ctl_loop(a->play_loop_start, a->play_loop_end), m };
                bm_mutex_lock(a->vlock);
                bm_ctlq *q = bm_engine_ctl_queue(a->engine);
                for (int i = 0; i < 500 && bm_ctlq_capacity(q) - bm_ctlq_count(q) < 2; i++)
                    bm_sleep_ns(1000 * 1000);
                ok = bm_ctlq_push_n(q, two, 2);
                bm_mutex_unlock(a->vlock);
            } else if (st.what == BM_TP_RECORD) {
                /* The take's files took their time, and a controller may
                 * have moved since the model was copied for the log.  With
                 * vlock held nothing can come between the values the log
                 * gets for frame 0 and the order to record. */
                bm_mutex_lock(a->vlock);
                /* A move can have been lost on its way to the mixer (a
                 * full queue): make the mixer agree with what the log
                 * says.  What is the same already stays untouched by it. */
                sync_all_v(a);
                bm_automation_update_start(a->automation, &a->model);
                ok = push_v(a, &m);
                bm_mutex_unlock(a->vlock);
            } else {
                ok = push_locked(a, &m);
            }
            bm_tp_sent(&a->tp, &st, ok);
            if (!ok) return;
            a->take_kept = st.what == BM_TP_STOP && m.aux != 0;
            bm_engine_stats es;
            bm_engine_get_stats(a->engine, &es);
            a->sent_blocks = es.blocks;
            break;
        }

        case BM_TP_LOCATE: {
            int rc = open_take_locked(a, st.take);
            if (rc == BM_OK) {
                /* What goes wrong from here on belongs to this play. */
                bm_playback_stats ps;
                bm_playback_get_stats(a->playback, &ps);
                a->play_underruns = ps.underruns;
                a->play_read_errors = ps.read_errors;
                a->mix_played = a->automation_replay;
                bm_playback_set_loop(a->playback, a->loop_on ? a->loop_start : 0,
                                     a->loop_on ? a->loop_end : 0, &a->play_loop_start,
                                     &a->play_loop_end);
                rc = bm_playback_locate_begin(a->playback, st.frame, st.epoch, a->automation_replay);
            }
            bm_tp_located(&a->tp, &st, rc);
            if (rc != BM_OK) {
                notice_locked(a, BM_LOG_ERROR, "Take %u cannot be played: %s", (unsigned)st.take,
                              open_error_text(rc));
                emit_type_locked(a, BM_APP_EVT_TRANSPORT);
                break;
            }
            a->locate_ns = bm_time_ns();
            /* On a healthy disk this is a millisecond; a slow one is not
             * waited for here, with the lock held: see BM_TP_WAIT. */
            const bool ready = bm_playback_wait_ready(a->playback, READY_WAIT_MS);
            bm_tp_ready(&a->tp, ready);
            break;
        }

        case BM_TP_WAIT: {
            bool ready = bm_playback_wait_ready(a->playback, 0);
            /* Ready or not after a while, but never before the reader has
             * taken the request up: until then it may still empty the
             * ring, which it must not do under an audio thread that
             * reads it.  (It is held up in a read for the place before;
             * this side waits, the audio thread never does.) */
            if (!ready && bm_time_ns() - a->locate_ns > (uint64_t)LOCATE_PATIENCE_MS * 1000000u &&
                bm_playback_locate_taken(a->playback)) {
                notice_locked(a, BM_LOG_WARN,
                              "Playback: the disk is slow; playing starts before it is ready");
                ready = true;
            }
            bm_tp_ready(&a->tp, ready);
            if (!ready) return;
            break;
        }
        }
    }
}

/* A seek whose play did not come (a stop in the middle of it, a take that
 * cannot be opened): the mixer goes to where the controls stand.  The
 * engine is stopped, so this stop has no answer. */
static void give_back_locked(bm_app *a)
{
    if (a->running) {
        bm_ctl_msg m;
        memset(&m, 0, sizeof m);
        m.frame = BM_FRAME_NOW;
        m.type = BM_CTL_TRANSPORT_STOP;
        if (!push_locked(a, &m)) return;       /* at the next step, then */
    }
    a->take_kept = false;
}

static void transport_step_locked(bm_app *a)
{
    transport_do_locked(a);
    /* In this order: the inputs come back into the user's own mix. */
    if (a->take_kept && (!a->running || bm_tp_idle(&a->tp))) give_back_locked(a);
    sources_follow_locked(a);
}

/* ------------------------------------------------------------------------
 * What the realtime thread reported
 * --------------------------------------------------------------------- */

static void take_learned_locked(bm_app *a);

/* A sound card that went away or came back while the engine runs (phase
 * 4b): the status has it, but the user is told as well.  The engine and a
 * take go on meanwhile (ARCHITECTURE.md, section 10). */
static void watch_devices_locked(bm_app *a)
{
    const uint64_t now = bm_time_ns();
    if (!a->running || a->idle_stream || now < a->dev_watch_ns) return;
    a->dev_watch_ns = now + 100u * 1000000u;
    bm_audio_stats st;
    a->cfg.audio->vt->get_stats(a->cfg.audio, &st);
    for (uint32_t k = 0; k < st.n_devices && k < BM_MAX_DEVICES; k++) {
        const bool was_gone = (a->dev_gone >> k) & 1u;
        if (st.dev[k].present == !was_gone) continue;
        a->dev_gone ^= 1u << k;
        const char *role = k == 0 ? "the clock master" : "an audio interface";
        if (!st.dev[k].present) {
            notice_locked(a, BM_LOG_ERROR,
                          "Sound card %s (%s) stopped responding: %s%s", a->info.device_ids[k], role,
                          k == 0 ? "its clock and I/O are interrupted"
                                 : "its inputs and outputs are silent",
                          a->rec_take ? "; the take goes on" : "");
            if (k == 0) atomic_store_explicit(&a->dev_probe_now, true, memory_order_release);
        } else {
            notice_locked(a, BM_LOG_INFO, "Sound card %s is back", a->info.device_ids[k]);
        }
    }
}

static void drain_engine_events_locked(bm_app *a)
{
    take_learned_locked(a);
    if (!a->engine) return;
    bm_ctlq *q = bm_engine_event_queue(a->engine);
    bm_ctl_msg ev;
    bool any = false;

    while (bm_ctlq_pop(q, &ev)) {
        any = true;
        switch (ev.type) {
        case BM_EVT_PARAM:
            /* Replayed automation: the take's mix moves.  The model keeps
             * the values the user left there. */
            mix_replayed_locked(a, &ev);
            break;

        case BM_EVT_TRANSPORT: {
            const bm_transport_state before = (bm_transport_state)a->tp.engine;
            bm_tp_result res;
            bm_tp_event(&a->tp, (bm_transport_state)ev.value.u, ev.data.u64, ev.aux != 0, &res);
            transport_result_locked(a, (bm_transport_state)ev.value.u, ev.frame, before, &res);
            break;
        }

        case BM_EVT_INSERT_RETIRED:
            fx_retired_locked(a, ev.data.ptr);
            break;

        default:
            break;
        }
    }

    /* The recorder gave up (disk full, write error): its files are closed
     * and valid; stop the transport, which finishes the take. */
    if (a->running && a->rec_take && !a->rec_stop_asked &&
        a->tp.engine == BM_TRANSPORT_RECORDING && a->tp.want == BM_TRANSPORT_RECORDING) {
        bm_recorder_stats rs;
        bm_recorder_get_stats(a->recorder, &rs);
        if (rs.error != BM_OK) {
            a->rec_stop_asked = true;
            bm_tp_stop(&a->tp);
        }
    }

    /* An answer of the engine that never came (its event queue overflowed
     * for a long time): read the engine's state instead of waiting for
     * ever. */
    if (a->running && !any && a->tp.in_flight != BM_TP_NOTHING) {
        bm_engine_stats es;
        bm_engine_get_stats(a->engine, &es);
        if (es.blocks > a->sent_blocks + LOST_EVENT_BLOCKS && bm_ctlq_count(q) == 0) {
            const bm_transport_state before = (bm_transport_state)a->tp.engine;
            bm_tp_result res;
            bm_log(BM_LOG_WARN, "transport: an event of the engine was lost; state read back");
            bm_tp_resync(&a->tp, (bm_transport_state)es.transport_state, es.transport_frame, &res);
            transport_result_locked(a, (bm_transport_state)es.transport_state, es.frames, before,
                                    &res);
        }
    }

    transport_step_locked(a);
    watch_devices_locked(a);
}

/* ------------------------------------------------------------------------
 * Engine life cycle
 * --------------------------------------------------------------------- */

static void free_modules_locked(bm_app *a)
{
    bm_playback_destroy(a->playback);
    bm_automation_destroy(a->automation);
    bm_recorder_destroy(a->recorder);
    bm_mixer_destroy(a->mixer);
    bm_engine_destroy(a->engine);
    a->playback = NULL;
    a->automation = NULL;
    a->recorder = NULL;
    a->mixer = NULL;
    a->engine = NULL;
    memset(a->insert_meter_watch, 0, sizeof a->insert_meter_watch);
    memset(&a->info, 0, sizeof a->info);
}

/* From here on nobody but us touches the engine. */
static void close_rt_locked(bm_app *a)
{
    bm_mutex_lock(a->vlock);
    a->rt_open = false;
    a->running = false;
    bm_mutex_unlock(a->vlock);
}

static uint64_t idle_frames_to_ns(uint64_t frames, uint32_t rate)
{
    return (frames / rate) * 1000000000ull + (frames % rate) * 1000000000ull / rate;
}

/* Software clock for a running engine with no audio cards selected. */
static void idle_clock_thread(void *arg)
{
    bm_app *a = arg;
    const uint32_t rate = a->info.sample_rate;
    const uint32_t n = a->info.block_frames;
    const uint64_t period_ns = idle_frames_to_ns(n, rate);
    uint64_t start_ns = bm_time_ns();
    uint64_t blocks_done = 0;

    while (atomic_load_explicit(&a->idle_run, memory_order_acquire)) {
        uint64_t deadline = start_ns + idle_frames_to_ns((blocks_done + 1) * n, rate);
        bm_sleep_until_ns(deadline);
        if (!atomic_load_explicit(&a->idle_run, memory_order_acquire)) break;
        uint64_t now = bm_time_ns();
        if (now > deadline + period_ns) start_ns += now - deadline;

        const bm_frames_t frame = blocks_done * n;
        bm_audio_block blk;
        memset(&blk, 0, sizeof blk);
        blk.frame = frame;
        blk.time_ns = start_ns + idle_frames_to_ns(frame, rate);
        blk.nframes = n;
        bm_engine_process(a->engine, &blk);
        blocks_done++;
        atomic_store_explicit(&a->idle_frames, blocks_done * n, memory_order_release);
    }
}

static int validate_settings(const bm_settings *s)
{
    if (!s) return BM_ERR_INVALID;
    if (s->bit_depth != 16 && s->bit_depth != 24) return BM_ERR_INVALID;
    if (s->n_devices > BM_MAX_DEVICES) return BM_ERR_INVALID;
    if (!memchr(s->clock_master, 0, sizeof s->clock_master)) return BM_ERR_INVALID;
    if (s->n_devices == 0)
        return s->clock_master[0] == '\0' ? BM_OK : BM_ERR_INVALID;
    bool master_found = s->clock_master[0] == '\0';
    for (uint32_t i = 0; i < s->n_devices; i++) {
        if (!memchr(s->devices[i].id, 0, sizeof s->devices[i].id) || s->devices[i].id[0] == '\0')
            return BM_ERR_INVALID;
        if (!memchr(s->devices[i].name, 0, sizeof s->devices[i].name)) return BM_ERR_INVALID;
        for (uint32_t j = 0; j < i; j++)
            if (strcmp(s->devices[i].id, s->devices[j].id) == 0) return BM_ERR_INVALID;
        if (s->clock_master[0] && strcmp(s->devices[i].id, s->clock_master) == 0)
            master_found = true;
    }
    return master_found ? BM_OK : BM_ERR_INVALID;
}

static void normalize_settings(bm_settings *s)
{
    bm_settings clean;
    memset(&clean, 0, sizeof clean);
    clean.sample_rate = s->sample_rate;
    clean.bit_depth = s->bit_depth;
    clean.block_frames = s->block_frames;
    clean.n_devices = s->n_devices < BM_MAX_DEVICES ? s->n_devices : BM_MAX_DEVICES;
    for (uint32_t i = 0; i < clean.n_devices; i++) {
        bm_strlcpy(clean.devices[i].id, s->devices[i].id, sizeof clean.devices[i].id);
        bm_strlcpy(clean.devices[i].name, s->devices[i].name, sizeof clean.devices[i].name);
        clean.devices[i].in_channels = s->devices[i].in_channels;
        clean.devices[i].out_channels = s->devices[i].out_channels;
    }
    bm_strlcpy(clean.clock_master, s->clock_master, sizeof clean.clock_master);
    *s = clean;
}

static void sync_stopped_engine_state_locked(bm_app *a)
{
    const bm_settings *s = &a->model.settings;
    memset(&a->eng_state, 0, sizeof a->eng_state);
    a->eng_state.n_devices = s->n_devices;
    for (uint32_t i = 0; i < s->n_devices && i < BM_MAX_DEVICES; i++) {
        bm_strlcpy(a->eng_state.devices[i].id, s->devices[i].id, sizeof a->eng_state.devices[i].id);
        bm_strlcpy(a->eng_state.devices[i].name,
                   s->devices[i].name[0] ? s->devices[i].name : s->devices[i].id,
                   sizeof a->eng_state.devices[i].name);
        a->eng_state.devices[i].status = BM_DEV_STOPPED;
        a->eng_state.devices[i].role = BM_DEV_ROLE_NONE;
    }
}

static bool dev_supports_rate(const bm_audio_device_info *d, uint32_t rate)
{
    if (d->n_rates == 0) return false;
    for (uint32_t i = 0; i < d->n_rates && i < BM_MAX_RATES; i++)
        if (d->rates[i] == rate) return true;
    return false;
}

static const char *dev_status_word(uint8_t st)
{
    switch (st) {
    case BM_DEV_OFFLINE:       return "offline";
    case BM_DEV_BUSY:          return "in use by another program";
    case BM_DEV_RATE_MISMATCH: return "at a different sample rate";
    case BM_DEV_UNSUPPORTED:   return "incompatible with this configuration";
    default:                   return "unavailable";
    }
}

static const char *dev_label(const bm_device_model *d)
{
    return d->name[0] ? d->name : d->id;
}

static void classify_configured_devices(const bm_settings *s, uint32_t want_rate,
                                        const bm_audio_device_info *found, int n_found,
                                        uint8_t status[BM_MAX_DEVICES], int found_idx[BM_MAX_DEVICES])
{
    for (uint32_t i = 0; i < s->n_devices && i < BM_MAX_DEVICES; i++) {
        int match = -1;
        for (int f = 0; f < n_found; f++)
            if (strcmp(found[f].id, s->devices[i].id) == 0) { match = f; break; }
        found_idx[i] = match;
        if (match < 0) {
            status[i] = BM_DEV_OFFLINE;
        } else if (found[match].flags & BM_AUDIO_DEV_BUSY) {
            status[i] = BM_DEV_BUSY;
        } else if (!dev_supports_rate(&found[match], want_rate)) {
            status[i] = BM_DEV_RATE_MISMATCH;
        } else if ((s->devices[i].in_channels && s->devices[i].in_channels > found[match].in_channels) ||
                   (s->devices[i].out_channels && s->devices[i].out_channels > found[match].out_channels) ||
                   (!found[match].in_channels && !found[match].out_channels)) {
            status[i] = BM_DEV_UNSUPPORTED;
        } else {
            status[i] = BM_DEV_ACTIVE;
        }
    }
}

static int engine_start_locked(bm_app *a)
{
    if (a->running) return BM_ERR_STATE;
    bm_audio_backend *b = a->cfg.audio;
    bm_settings *s = &a->model.settings;
    if (validate_settings(s) != BM_OK) return BM_ERR_INVALID;

    const uint32_t want_rate = s->sample_rate ? s->sample_rate : BM_DEFAULT_SAMPLE_RATE;
    const uint32_t want_block = s->block_frames ? s->block_frames : BM_DEFAULT_BLOCK_FRAMES;
    if (want_block > BM_MAX_BLOCK || want_rate < 1000 || want_rate > 768000)
        return BM_ERR_UNSUPPORTED;

    a->engine = bm_engine_create();
    if (!a->engine) return BM_ERR_NOMEM;

    bm_app_engine_state es;
    memset(&es, 0, sizeof es);
    es.n_devices = s->n_devices;
    for (uint32_t i = 0; i < s->n_devices; i++) {
        bm_strlcpy(es.devices[i].id, s->devices[i].id, sizeof es.devices[i].id);
        bm_strlcpy(es.devices[i].name, dev_label(&s->devices[i]), sizeof es.devices[i].name);
    }

    int rc = BM_OK;
    bool use_idle = s->n_devices == 0;
    bool all_offline_notice = false;
    bool promoted = false;
    int pref_idx = -1, master_idx = -1;
    uint8_t status[BM_MAX_DEVICES];
    memset(status, 0, sizeof status);

    if (!use_idle) {
        bm_audio_device_info *found = calloc(64, sizeof *found);
        if (!found) {
            free_modules_locked(a);
            return BM_ERR_NOMEM;
        }
        int n_found = b->vt->enumerate(b, found, 64);
        if (n_found < 0) {
            free(found);
            free_modules_locked(a);
            return n_found;
        }
        if (n_found > 64) n_found = 64;

        int found_idx[BM_MAX_DEVICES];
        classify_configured_devices(s, want_rate, found, n_found, status, found_idx);
        for (uint32_t i = 0; i < s->n_devices; i++) {
            if (found_idx[i] >= 0 && found[found_idx[i]].name[0]) {
                bm_strlcpy(s->devices[i].name, found[found_idx[i]].name, sizeof s->devices[i].name);
                bm_strlcpy(es.devices[i].name, found[found_idx[i]].name, sizeof es.devices[i].name);
            }
            es.devices[i].status = status[i];
        }
        free(found);

        pref_idx = 0;
        if (s->clock_master[0]) {
            for (uint32_t i = 0; i < s->n_devices; i++)
                if (strcmp(s->devices[i].id, s->clock_master) == 0) { pref_idx = (int)i; break; }
        }
        if (status[pref_idx] == BM_DEV_ACTIVE) {
            master_idx = pref_idx;
        } else {
            for (uint32_t i = 0; i < s->n_devices; i++)
                if (status[i] == BM_DEV_ACTIVE) { master_idx = (int)i; promoted = true; break; }
        }

        if (master_idx < 0) {
            /* Zero usable devices: if any device is physically present but busy
             * or rate-mismatched/incompatible, fail loudly so settings edits
             * report the problem; if every configured device is offline, run on
             * the software clock and wait for one to come back. */
            bool any_busy = false, any_present = false;
            for (uint32_t i = 0; i < s->n_devices; i++) {
                if (status[i] == BM_DEV_BUSY) any_busy = true;
                if (status[i] != BM_DEV_OFFLINE) any_present = true;
            }
            if (any_busy) {
                free_modules_locked(a);
                return BM_ERR_BUSY;
            }
            if (any_present) {
                free_modules_locked(a);
                return BM_ERR_UNSUPPORTED;
            }
            use_idle = true;
            all_offline_notice = true;
        } else {
            bm_audio_config cfg;
            uint32_t cfg_to_set[BM_MAX_DEVICES];
            memset(&cfg, 0, sizeof cfg);
            cfg.sample_rate = want_rate;
            cfg.block_frames = want_block;
            bm_strlcpy(cfg.master.id, s->devices[master_idx].id, sizeof cfg.master.id);
            cfg.master.in_channels = s->devices[master_idx].in_channels;
            cfg.master.out_channels = s->devices[master_idx].out_channels;
            cfg_to_set[0] = (uint32_t)master_idx;
            for (uint32_t i = 0; i < s->n_devices && cfg.n_extra < BM_MAX_DEVICES - 1; i++) {
                if ((int)i == master_idx || status[i] != BM_DEV_ACTIVE) continue;
                uint32_t e = cfg.n_extra++;
                bm_strlcpy(cfg.extra[e].id, s->devices[i].id, sizeof cfg.extra[e].id);
                cfg.extra[e].in_channels = s->devices[i].in_channels;
                cfg.extra[e].out_channels = s->devices[i].out_channels;
                cfg_to_set[1 + e] = i;
            }
            cfg.process = bm_engine_process;
            cfg.user = a->engine;

            rc = b->vt->open(b, &cfg, &a->info);
            if (rc != BM_OK && rc != BM_ERR_ACCESS && cfg.n_extra > 0) {
                /* E.g. master is a CoreAudio Aggregate Device (no extras allowed)
                 * or an extra device failed mid-open: keep the master running. */
                for (uint32_t e = 0; e < cfg.n_extra; e++)
                    es.devices[cfg_to_set[1 + e]].status = BM_DEV_UNSUPPORTED;
                cfg.n_extra = 0;
                rc = b->vt->open(b, &cfg, &a->info);
            }
            if (rc != BM_OK) {
                free_modules_locked(a);
                return rc;
            }

            /* Record active roles, open channel counts, and latencies. */
            for (uint32_t i = 0; i < s->n_devices; i++) {
                if (es.devices[i].status == BM_DEV_ACTIVE) es.devices[i].status = BM_DEV_UNSUPPORTED;
                es.devices[i].role = BM_DEV_ROLE_NONE;
            }
            for (uint32_t k = 0; k < a->info.n_devices; k++) {
                const uint32_t idx = cfg_to_set[k];
                es.devices[idx].status = BM_DEV_ACTIVE;
                es.devices[idx].role = k == 0
                    ? (promoted ? BM_DEV_ROLE_FALLBACK_MASTER : BM_DEV_ROLE_MASTER)
                    : BM_DEV_ROLE_EXTRA;
                es.devices[idx].in_latency_frames = a->info.in_latency_frames[k];
                es.devices[idx].out_latency_frames = a->info.out_latency_frames[k];
            }
            for (uint32_t c = 0; c < a->info.n_in; c++) {
                const uint8_t k = a->info.in_map[c].device;
                if (k < a->info.n_devices) es.devices[cfg_to_set[k]].open_in++;
            }
            for (uint32_t c = 0; c < a->info.n_out; c++) {
                const uint8_t k = a->info.out_map[c].device;
                if (k < a->info.n_devices) es.devices[cfg_to_set[k]].open_out++;
            }
            bm_strlcpy(es.active_clock_master, a->info.device_ids[0],
                       sizeof es.active_clock_master);
        }
    }

    if (use_idle) {
        memset(&a->info, 0, sizeof a->info);
        a->info.sample_rate = want_rate;
        a->info.block_frames = want_block;
    }

    bm_mixer_config mc = { a->info.sample_rate, a->info.block_frames };
    bm_recorder_config rc_cfg = { a->info.sample_rate, a->info.block_frames, 0, 0, 0 };
    bm_automation_config ac = { a->info.sample_rate, 0 };
    bm_playback_config pc;
    memset(&pc, 0, sizeof pc);
    pc.sample_rate = a->info.sample_rate;
    pc.block_frames = a->info.block_frames;
    pc.timed_queue = bm_engine_timed_queue(a->engine);
    a->mixer = bm_mixer_create(&mc);
    a->recorder = bm_recorder_create(&rc_cfg);
    a->automation = bm_automation_create(&ac);
    a->playback = bm_playback_create(&pc);
    rc = (a->mixer && a->recorder && a->automation && a->playback) ? BM_OK : BM_ERR_NOMEM;

    if (rc == BM_OK) {
        bm_engine_modules mods = { a->mixer, a->recorder, a->playback, a->automation };
        rc = bm_engine_prepare(a->engine, &a->info, &mods);
    }
    if (rc == BM_OK) {
        /* The insert effects are made before vlock is taken. */
        fx_plan_locked(a, &a->model, 0, FX_SLOTS, 0);
        bm_mutex_lock(a->vlock);
        /* a new mixer: no bus, no direct out */
        memset(a->rt_bus_outs, 0, sizeof a->rt_bus_outs);
        memset(&a->rt_master_outs, 0, sizeof a->rt_master_outs);
        sync_all_v(a);
        fx_push_v(a, &a->model);
        keys_push_v(a, &a->model);
        a->rt_open = true;
        bm_mutex_unlock(a->vlock);
        fx_commit_locked(a, &a->model);
        if (use_idle) {
            atomic_store_explicit(&a->idle_frames, 0, memory_order_relaxed);
            atomic_store_explicit(&a->idle_run, true, memory_order_release);
            a->idle_thread = bm_thread_create("bm-idle", BM_PRIO_NORMAL, idle_clock_thread, a);
            rc = a->idle_thread ? BM_OK : BM_ERR_IO;
            if (rc != BM_OK) atomic_store_explicit(&a->idle_run, false, memory_order_release);
        } else {
            rc = b->vt->start(b);
        }
    }
    if (rc != BM_OK) {
        close_rt_locked(a);
        if (!use_idle) b->vt->close(b);
        fx_release_all_locked(a);       /* no block ran: they are all unused */
        free_modules_locked(a);
        return rc;
    }

    a->idle_stream = use_idle;
    a->eng_state = es;
    /* The settings now say what is really running. */
    bm_mutex_lock(a->vlock);
    if (a->model.settings.sample_rate != a->info.sample_rate ||
        a->model.settings.block_frames != a->info.block_frames) session_dirty_v(a);
    a->model.settings.sample_rate = a->info.sample_rate;
    a->model.settings.block_frames = a->info.block_frames;
    a->running = true;
    bm_mutex_unlock(a->vlock);
    a->dev_gone = 0;
    a->dev_watch_ns = 0;
    a->dev_probe_ns = bm_time_ns() + 1500ull * 1000000u;
    a->take_kept = false;
    const uint32_t take = a->tp.take;        /* the selection survives a restart */
    const bm_frames_t frame = a->tp.frame;
    bm_tp_init(&a->tp);
    bm_tp_seek(&a->tp, take, frame);
    a->open_take = 0;
    a->rec_take = 0;
    memset(&a->take_info, 0, sizeof a->take_info);
    timeline_rebuild_locked(a);
    a->model.revision++;
    emit_type_locked(a, BM_APP_EVT_STATE);

    if (all_offline_notice) {
        if (s->n_devices == 1)
            notice_locked(a, BM_LOG_WARN, "%s is offline; running without audio hardware",
                          dev_label(&s->devices[0]));
        else
            notice_locked(a, BM_LOG_WARN,
                          "Configured audio interfaces are offline; running without audio hardware");
    } else if (promoted && pref_idx >= 0 && master_idx >= 0) {
        notice_locked(a, BM_LOG_WARN, "%s is %s; using %s as clock master",
                      dev_label(&s->devices[pref_idx]), dev_status_word(es.devices[pref_idx].status),
                      dev_label(&s->devices[master_idx]));
    }
    if (!all_offline_notice) {
        for (uint32_t i = 0; i < s->n_devices; i++) {
            if ((int)i == pref_idx && promoted) continue;
            if (es.devices[i].status != BM_DEV_ACTIVE)
                notice_locked(a, BM_LOG_WARN, "%s is %s",
                              dev_label(&s->devices[i]), dev_status_word(es.devices[i].status));
        }
    }
    return BM_OK;
}

static void engine_stop_locked(bm_app *a)
{
    if (!a->running) return;
    bm_audio_backend *b = a->cfg.audio;
    const bool idle = a->idle_stream;

    /* Let the realtime thread end a take or a play in its own time, so the
     * take's length is the one it counted. */
    bm_tp_stop(&a->tp);
    drain_engine_events_locked(a);
    for (int i = 0; i < 500 && !bm_tp_idle(&a->tp); i++) {
        bm_sleep_ns(1000 * 1000);
        drain_engine_events_locked(a);
    }

    if (idle) {
        atomic_store_explicit(&a->idle_run, false, memory_order_release);
        if (a->idle_thread) {
            bm_thread_join(a->idle_thread);
            a->idle_thread = NULL;
        }
    } else {
        b->vt->stop(b);
    }
    close_rt_locked(a);   /* nobody empties the control queue any more */
    /* Whatever the realtime thread reported last, including events it was
     * still holding for want of room in the queue. */
    do {
        drain_engine_events_locked(a);
    } while (bm_engine_flush_events(a->engine) > 0);
    drain_engine_events_locked(a);
    /* What the mixer and the queue still hold, before the mixer goes. */
    fx_release_all_locked(a);
    if (a->rec_take && a->tp.engine == BM_TRANSPORT_RECORDING) {
        /* The stream ended before the stop was seen (a backend that does
         * not run by itself): the engine's counter still has the length. */
        bm_engine_stats st;
        bm_engine_get_stats(a->engine, &st);
        finish_take_locked(a, st.transport_frame);
    } else if (a->rec_take) {
        /* The engine never came to record it (the stream stood still):
         * its counter is that of whatever was before.  Nothing was
         * recorded, and nothing stays. */
        abandon_take_locked(a);
    }
    if (!idle) b->vt->close(b);

    bm_playback_close(a->playback);
    free_modules_locked(a);
    a->idle_stream = false;
    a->running = false;
    sync_stopped_engine_state_locked(a);
    /* The position survives an engine restart; what was under way does not. */
    const uint32_t take = a->tp.take;
    const bm_frames_t frame = a->tp.frame;
    bm_tp_init(&a->tp);
    bm_tp_seek(&a->tp, take, frame);
    a->open_take = 0;
    a->model.revision++;
    emit_type_locked(a, BM_APP_EVT_STATE);
}

/* ------------------------------------------------------------------------
 * MIDI sink (called on the MIDI thread by bm_midi_control)
 * --------------------------------------------------------------------- */

static int set_param_v(bm_app *a, bm_strip_kind kind, uint32_t strip_id, bm_param param,
                       uint32_t bus_id, float value, bm_origin origin, uint32_t client,
                       uint32_t legacy_gesture, const char *gesture);

static uint32_t bus_id_of_slot_v(const bm_app *a, uint8_t slot)
{
    int b = bm_model_find_bus_slot(&a->model, slot);
    return b >= 0 ? a->model.buses[b].id : 0;
}

static bool midi_may_set(bm_param p)
{
    /* Arm and source are read by operations that hold `lock` alone. */
    return p != BM_PARAM_REC_ARM && p != BM_PARAM_SOURCE;
}

/* A controller moved.  Only vlock: from here to the control queue nothing
 * waits for an operation in progress. */
static void midi_set_param(void *user, const bm_midi_mapping *mp, float value)
{
    bm_app *a = user;
    if (!midi_may_set((bm_param)mp->param)) return;
    if (atomic_load_explicit(&a->midi_off, memory_order_relaxed)) return;
    bm_mutex_lock(a->vlock);
    if (!a->session_changing)
        (void)set_param_v(a, (bm_strip_kind)mp->strip_kind, mp->strip_id, (bm_param)mp->param,
                          bus_id_of_slot_v(a, mp->index), value, BM_ORIGIN_MIDI, 0, 0, NULL);
    bm_mutex_unlock(a->vlock);
}

static bool same_target(const bm_midi_mapping *x, const bm_midi_mapping *y)
{
    return x->strip_kind == y->strip_kind && x->strip_id == y->strip_id &&
           x->param == y->param && x->index == y->index;
}

static bool same_controller(const bm_midi_mapping *x, const bm_midi_mapping *y)
{
    return x->channel == y->channel && x->cc == y->cc && strcmp(x->port, y->port) == 0;
}

/* Whether the strip (and the bus, for a send) a mapping points at exists. */
static bool target_exists(const bm_app *a, const bm_midi_mapping *mp)
{
    const bool strip = mp->strip_kind == BM_STRIP_MASTER ||
                       (mp->strip_kind == BM_STRIP_TRACK
                            ? bm_model_find_track(&a->model, mp->strip_id)
                            : bm_model_find_bus(&a->model, mp->strip_id)) >= 0;
    const bool send = mp->param == BM_PARAM_SEND || mp->param == BM_PARAM_SEND_PRE;
    return strip && (!send || (bm_model_find_bus_slot(&a->model, mp->index) >= 0 &&
                               !bm_model_slot_is_group(&a->model, mp->index)));
}

static void arm_learn_locked(bm_app *a, const bm_midi_mapping *target)
{
    bm_mutex_lock(a->evlock);
    a->learn_armed = target != NULL;
    a->learn_caught = false;
    if (target) a->learn_target = *target;
    bm_mutex_unlock(a->evlock);
}

/* Learn does not outlive what it was armed for. */
static void check_learn_locked(bm_app *a)
{
    bm_midi_mapping target;
    if (!a->midi || !bm_midi_control_learning(a->midi, &target) || target_exists(a, &target)) return;
    arm_learn_locked(a, NULL);
    bm_midi_control_learn(a->midi, NULL);
    emit_type_locked(a, BM_APP_EVT_MIDI);
}

/* MIDI thread: must not wait for `lock`. */
static void midi_learned(void *user, const bm_midi_mapping *mp)
{
    bm_app *a = user;
    bm_mutex_lock(a->evlock);
    if (a->learn_armed && same_target(&a->learn_target, mp)) {
        a->learn_armed = false;
        a->learn_caught = true;
        a->learn_found = *mp;
    }
    bm_mutex_unlock(a->evlock);
}

/* Makes the mapping of a controller that was caught since the last call. */
static void collect_learned_locked(bm_app *a, bool cutoff)
{
    bm_midi_mapping mp;
    bm_mutex_lock(a->evlock);
    const bool caught = a->learn_caught;
    const bool disarmed = cutoff && a->learn_armed;
    if (cutoff) a->learn_armed = false;
    mp = a->learn_found;
    a->learn_caught = false;
    bm_mutex_unlock(a->evlock);
    if (cutoff && a->midi) bm_midi_control_learn(a->midi, NULL);
    if (!caught) {
        if (disarmed) emit_type_locked(a, BM_APP_EVT_MIDI);
        return;
    }

    if (target_exists(a, &mp)) {
        bm_mutex_lock(a->vlock);
        bm_model *before = history_copy_v(a);
        if (!before) {
            bm_mutex_unlock(a->vlock);
            notice_locked(a, BM_LOG_WARN, "Could not save MIDI mapping history: out of memory");
            emit_type_locked(a, BM_APP_EVT_MIDI);
            return;
        }
        /* One controller per parameter and one parameter per controller. */
        uint32_t w = 0;
        for (uint32_t r = 0; r < a->model.n_mappings; r++) {
            const bm_midi_mapping *old = &a->model.mappings[r];
            if (!same_target(old, &mp) && !same_controller(old, &mp)) a->model.mappings[w++] = *old;
        }
        a->model.n_mappings = w;
        if (a->model.n_mappings < BM_MAX_MIDI_MAPPINGS)
            a->model.mappings[a->model.n_mappings++] = mp;
        else
            notice_locked(a, BM_LOG_WARN, "MIDI mapping table is full (%d)", BM_MAX_MIDI_MAPPINGS);
        history_mixer_v(a, before);
        bm_mutex_unlock(a->vlock);
        if (a->midi) bm_midi_control_set_mappings(a->midi, a->model.mappings, a->model.n_mappings);
    }
    emit_type_locked(a, BM_APP_EVT_MIDI);
}

static void take_learned_locked(bm_app *a)
{
    if (!a->session_changing) collect_learned_locked(a, false);
}

/* bm_midi_sink.ports_changed: MIDI thread. */
static void midi_ports_changed(void *user)
{
    bm_app_devices_changed(user);
}

/* ------------------------------------------------------------------------
 * Create / destroy
 * --------------------------------------------------------------------- */

static void destroy_locks(bm_app *a)
{
    bm_mutex *const m[] = { a->lock, a->vlock, a->evlock };
    for (size_t i = 0; i < BM_ARRAY_LEN(m); i++)
        if (m[i]) bm_mutex_destroy(m[i]);
}

/* The sessions root remembered in `file`: its first line, an absolute
 * path.  false when there is none. */
static bool read_root_file(const char *file, char *out, size_t outlen)
{
    char *text = NULL;
    size_t len = 0;
    if (!file || !*file || bm_fs_read_all(file, &text, &len, BM_PATH_LEN) != BM_OK) return false;
    const size_t n = strcspn(text, "\r\n");
    bool ok = n > 0 && text[0] == '/' && n < outlen;
    if (ok) {
        memcpy(out, text, n);
        out[n] = '\0';
    }
    free(text);
    return ok;
}

bm_app *bm_app_create(const bm_app_config *cfg)
{
    if (!cfg || !cfg->audio) return NULL;
    bm_app *a = calloc(1, sizeof *a);
    if (!a) return NULL;
    a->cfg = *cfg;
    a->lock = bm_mutex_create();
    a->vlock = bm_mutex_create();
    a->evlock = bm_mutex_create();
    if (!a->lock || !a->vlock || !a->evlock) {
        destroy_locks(a);
        free(a);
        return NULL;
    }
    bm_model_init(&a->model);
    bm_tp_init(&a->tp);
    a->automation_replay = true;
    atomic_init(&a->midi_off, false);
    atomic_init(&a->idle_run, false);
    atomic_init(&a->idle_frames, 0);
    atomic_init(&a->dev_probe_now, false);
    a->group = malloc(GROUP_MAX * sizeof *a->group);    /* without it: one by one */
    a->fx_live = calloc(BM_INSERT_CAPACITY, sizeof *a->fx_live);
    a->fx_plan = calloc(1, sizeof *a->fx_plan);
    if (!a->fx_live || !a->fx_plan) {
        free(a->fx_live);
        free(a->fx_plan);
        free(a->group);
        destroy_locks(a);
        free(a);
        return NULL;
    }

    if (cfg->root_file) bm_strlcpy(a->root_file, cfg->root_file, sizeof a->root_file);
    a->cfg.root_file = a->root_file;
    if (cfg->sessions_root && *cfg->sessions_root) {
        bm_strlcpy(a->sessions_root, cfg->sessions_root, sizeof a->sessions_root);
    } else if (read_root_file(a->root_file, a->sessions_root, sizeof a->sessions_root)) {
        /* chosen before, in the page */
    } else {
        char home[BM_PATH_LEN];
        if (bm_fs_home(home, sizeof home) != BM_OK ||
            !bm_path_join(a->sessions_root, sizeof a->sessions_root, home, "BreadMix"))
            bm_strlcpy(a->sessions_root, "BreadMix", sizeof a->sessions_root);
    }
    a->cfg.sessions_root = a->sessions_root;

    if (cfg->midi) {
        bm_midi_sink sink = { a, midi_set_param, midi_learned, midi_ports_changed };
        a->midi = bm_midi_control_create(cfg->midi, &sink);
        if (a->midi) {
            int rc = bm_midi_control_start(a->midi);
            if (rc != BM_OK)
                bm_log(BM_LOG_DEBUG, "MIDI input not started: %s", bm_strerror(rc));
        }
    }
    return a;
}

void bm_app_destroy(bm_app *a)
{
    if (!a) return;
    /* First the MIDI thread, which calls into us; then the engine. */
    if (a->midi) {
        bm_midi_control_stop(a->midi);
        bm_midi_control_destroy(a->midi);
        a->midi = NULL;
    }
    bm_mutex_lock(a->lock);
    engine_stop_locked(a);
    mix_save_locked(a);
    autosave_locked(a, "on exit");
    clone_busy_locked(a, true);
    mid_join_locked(a, NULL);
    bm_mutex_unlock(a->lock);
    history_reset_v(a);  /* no other threads remain */
    destroy_locks(a);
    free(a->tl);
    free(a->tl_start);
    free(a->group);
    free(a->fx_live);
    free(a->fx_plan);
    free(a->fx_owned);
    free(a);
}

/* ------------------------------------------------------------------------
 * Devices and engine
 * --------------------------------------------------------------------- */

void bm_app_devices_changed(bm_app *a)
{
    atomic_store_explicit(&a->dev_probe_now, true, memory_order_release);
    emit_type_locked(a, BM_APP_EVT_DEVICES);
}

int bm_app_list_audio_devices(bm_app *a, bm_audio_device_info *out, int max)
{
    bm_mutex_lock(a->lock);
    int n = a->cfg.audio->vt->enumerate(a->cfg.audio, out, max);
    atomic_store_explicit(&a->dev_probe_now, true, memory_order_release);
    bm_mutex_unlock(a->lock);
    return n;
}

int bm_app_list_midi_ports(bm_app *a, bm_midi_port_info *out, int max)
{
    if (!a->cfg.midi) return 0;
    bm_mutex_lock(a->lock);
    int n = a->cfg.midi->vt->enumerate(a->cfg.midi, out, max);
    bm_mutex_unlock(a->lock);
    return n;
}

int bm_app_engine_start(bm_app *a)
{
    bm_mutex_lock(a->lock);
    a->engine_enabled = true;
    int rc = engine_start_locked(a);
    bm_mutex_unlock(a->lock);
    return rc;
}

int bm_app_engine_stop(bm_app *a)
{
    bm_mutex_lock(a->lock);
    a->engine_enabled = false;
    engine_stop_locked(a);
    bm_mutex_unlock(a->lock);
    return BM_OK;
}

bool bm_app_engine_running(bm_app *a)
{
    bm_mutex_lock(a->lock);
    bool r = a->running;
    bm_mutex_unlock(a->lock);
    return r;
}

void bm_app_get_stream_info(bm_app *a, bm_audio_stream_info *out)
{
    bm_mutex_lock(a->lock);
    *out = a->info;
    bm_mutex_unlock(a->lock);
}

void bm_app_get_engine_state(bm_app *a, bm_app_engine_state *out)
{
    bm_mutex_lock(a->lock);
    *out = a->eng_state;
    bm_mutex_unlock(a->lock);
}

/* Re-evaluates configured devices while running: auto-reconnects an offline
 * device that came back, or promotes a fallback clock master when the current
 * clock master disappears.  Never interrupts playing or recording transport.
 * Called only from bm_app_poll under a->lock (never from inside engine_stop). */
static void reconnect_devices_locked(bm_app *a)
{
    if (!a->running || a->model.settings.n_devices == 0) return;
    const bm_settings *s = &a->model.settings;
    bool any_inactive = false;
    uint32_t active_mask = 0;
    int active_master_idx = -1;
    for (uint32_t i = 0; i < s->n_devices && i < BM_MAX_DEVICES; i++) {
        if (a->eng_state.devices[i].status == BM_DEV_ACTIVE) active_mask |= 1u << i;
        else any_inactive = true;
        if (a->eng_state.active_clock_master[0] &&
            strcmp(s->devices[i].id, a->eng_state.active_clock_master) == 0)
            active_master_idx = (int)i;
    }
    const bool master_gone = !a->idle_stream && (a->dev_gone & 1u) != 0;
    const bool pending = a->eng_state.reconnect_pending;
    if (!any_inactive && !master_gone && !pending) {
        atomic_store_explicit(&a->dev_probe_now, false, memory_order_relaxed);
        return;
    }
    const uint64_t now = bm_time_ns();
    const bool forced = atomic_exchange_explicit(&a->dev_probe_now, false, memory_order_acq_rel);
    if (!forced && !pending && now < a->dev_probe_ns) return;
    if (forced || now >= a->dev_probe_ns) a->dev_probe_ns = now + 1500ull * 1000000u;

    bm_audio_device_info *found = calloc(64, sizeof *found);
    if (!found) return;
    int n_found = a->cfg.audio->vt->enumerate(a->cfg.audio, found, 64);
    if (n_found < 0) { free(found); return; }
    if (n_found > 64) n_found = 64;

    const uint32_t want_rate = s->sample_rate ? s->sample_rate : BM_DEFAULT_SAMPLE_RATE;
    uint8_t status[BM_MAX_DEVICES];
    int found_idx[BM_MAX_DEVICES];
    classify_configured_devices(s, want_rate, found, n_found, status, found_idx);
    free(found);

    uint32_t usable_mask = 0;
    for (uint32_t i = 0; i < s->n_devices && i < BM_MAX_DEVICES; i++)
        if (status[i] == BM_DEV_ACTIVE) usable_mask |= 1u << i;

    const bool returned = (usable_mask & ~active_mask) != 0;
    const bool master_dropped = !a->idle_stream && active_master_idx >= 0 &&
                                status[active_master_idx] != BM_DEV_ACTIVE;
    const bool want_reconnect = returned || master_dropped;

    if (!want_reconnect) {
        if (a->eng_state.reconnect_pending) {
            a->eng_state.reconnect_pending = false;
            a->model.revision++;
            emit_type_locked(a, BM_APP_EVT_STATE);
        }
        return;
    }
    if (usable_mask == a->reconnect_last_mask && now < a->reconnect_backoff_ns) return;

    if (!bm_tp_idle(&a->tp)) {
        if (!a->eng_state.reconnect_pending) {
            a->eng_state.reconnect_pending = true;
            a->model.revision++;
            emit_type_locked(a, BM_APP_EVT_STATE);
            notice_locked(a, BM_LOG_INFO, returned
                          ? "Audio interface returned — will reconnect when transport stops"
                          : "Clock master offline — will switch clock master when transport stops");
        }
        return;
    }

    a->eng_state.reconnect_pending = false;
    a->reconnect_last_mask = usable_mask;
    engine_stop_locked(a);
    int rc = engine_start_locked(a);
    if (rc != BM_OK) {
        a->reconnect_backoff_ns = now + 5000ull * 1000000u;
        notice_locked(a, BM_LOG_ERROR, "Audio reconnect failed: %s", bm_strerror(rc));
        return;
    }
    uint32_t new_active_mask = 0;
    for (uint32_t i = 0; i < s->n_devices && i < BM_MAX_DEVICES; i++)
        if (a->eng_state.devices[i].status == BM_DEV_ACTIVE) new_active_mask |= 1u << i;
    if (new_active_mask == active_mask) {
        a->reconnect_backoff_ns = now + 5000ull * 1000000u;
    } else {
        a->reconnect_backoff_ns = 0;
        emit_type_locked(a, BM_APP_EVT_DEVICES);
        if (new_active_mask & ~active_mask)
            notice_locked(a, BM_LOG_INFO, "Audio interface reconnected");
    }
}

/* Shared by Apply and history. The caller holds lock, not vlock. */
static int apply_settings_locked(bm_app *a, const bm_settings *settings)
{
    const bm_settings old = a->model.settings;
    const bool was_running = a->running;
    const bool want_running = was_running || a->engine_enabled;
    if (was_running) engine_stop_locked(a);
    a->model.settings = *settings;
    normalize_settings(&a->model.settings);
    sync_stopped_engine_state_locked(a);
    int rc = BM_OK;
    if (want_running) {
        rc = engine_start_locked(a);
        if (rc != BM_OK) {
            a->model.settings = old;
            sync_stopped_engine_state_locked(a);
            if (was_running) {
                int back = engine_start_locked(a);
                if (back != BM_OK)
                    notice_locked(a, BM_LOG_ERROR, "Audio engine stopped: %s", bm_strerror(back));
            }
        }
    }
    timeline_rebuild_locked(a);
    a->model.revision++;
    emit_type_locked(a, BM_APP_EVT_STATE);
    return rc;
}

/* When going from 0 configured devices to >=1 with no master outputs yet,
 * auto-populate Master's first stereo (or mono) output on the first
 * output-capable device as a convenient default. */
static void auto_populate_master_output_locked(bm_app *a)
{
    if (a->model.master.n_outputs > 0 || a->model.settings.n_devices == 0) return;
    char dev_id[BM_ID_LEN] = "";
    uint16_t n_out = 0;
    if (a->running && a->info.n_out > 0) {
        const uint8_t d = a->info.out_map[0].device;
        bm_strlcpy(dev_id, a->info.device_ids[d], sizeof dev_id);
        for (uint32_t i = 0; i < a->info.n_out; i++)
            if (a->info.out_map[i].device == d) n_out++;
    } else {
        bm_audio_device_info *found = calloc(64, sizeof *found);
        int n_found = found ? a->cfg.audio->vt->enumerate(a->cfg.audio, found, 64) : 0;
        if (n_found > 64) n_found = 64;
        for (uint32_t i = 0; i < a->model.settings.n_devices && !dev_id[0]; i++) {
            for (int f = 0; f < n_found; f++) {
                if (strcmp(found[f].id, a->model.settings.devices[i].id) == 0 &&
                    found[f].out_channels > 0) {
                    bm_strlcpy(dev_id, found[f].id, sizeof dev_id);
                    n_out = found[f].out_channels;
                    break;
                }
            }
        }
        free(found);
    }
    if (!dev_id[0] || n_out == 0) return;
    bm_output_ref ref;
    bm_output_ref_set_lr(&ref, dev_id, 0, n_out > 1 ? 1 : 0);
    bm_mutex_lock(a->vlock);
    a->model.master.outputs[0] = ref;
    a->model.master.n_outputs = 1;
    if (a->running) sync_master_outs_v(a);
    session_dirty_v(a);
    bm_mutex_unlock(a->vlock);
    a->model.revision++;
    emit_type_locked(a, BM_APP_EVT_STATE);
}

int bm_app_set_settings(bm_app *a, const bm_settings *settings)
{
    if (validate_settings(settings) != BM_OK) return BM_ERR_INVALID;
    bm_settings clean = *settings;
    normalize_settings(&clean);

    bm_mutex_lock(a->lock);
    drain_engine_events_locked(a);
    take_learned_locked(a);
    int rc = BM_OK;
    if (!bm_tp_idle(&a->tp)) {
        rc = BM_ERR_STATE;
    } else if (memcmp(&a->model.settings, &clean, sizeof clean) != 0) {
        const bool had_devices = a->model.settings.n_devices > 0;
        bm_settings *old = malloc(sizeof *old);
        if (!old) rc = BM_ERR_NOMEM;
        else {
            *old = a->model.settings;
            rc = apply_settings_locked(a, &clean);
            if (rc == BM_OK && memcmp(old, &a->model.settings, sizeof *old) != 0) {
                a->reconnect_backoff_ns = 0;
                if (!had_devices && a->model.settings.n_devices > 0)
                    auto_populate_master_output_locked(a);
                bm_mutex_lock(a->vlock);
                history_append_v(a, (history_edit){ .settings = old });
                session_dirty_v(a);
                bm_mutex_unlock(a->vlock);
            } else free(old);
        }
    }
    bm_mutex_unlock(a->lock);
    return rc;
}

void bm_app_get_model(bm_app *a, bm_model *out)
{
    bm_mutex_lock(a->lock);
    take_learned_locked(a);
    copy_model_locked(a, out);
    bm_mutex_unlock(a->lock);
}

/* ------------------------------------------------------------------------
 * Strips
 * --------------------------------------------------------------------- */

/* Entry and exit of every change of structure: both locks, and not while
 * recording. */
static void structure_lock(bm_app *a)
{
    bm_mutex_lock(a->lock);
    drain_engine_events_locked(a);
    take_learned_locked(a);
}

static int structure_begin_v(bm_app *a)
{
    bm_mutex_lock(a->vlock);
    if (bm_tp_shown(&a->tp) == BM_TRANSPORT_RECORDING) return BM_ERR_STATE;
    a->structure_before = history_copy_v(a);
    return !a->structure_before ? BM_ERR_NOMEM : BM_OK;
}

static int structure_begin(bm_app *a)
{
    structure_lock(a);
    return structure_begin_v(a);
}

/* The strips changed: the take that is open is matched to them again.
 * Both locks are held (the model stands still). */
static void strips_changed_locked(bm_app *a)
{
    if (a->playback) bm_playback_set_model(a->playback, &a->model);
}

static void structure_end(bm_app *a)
{
    history_mixer_v(a, a->structure_before);
    a->structure_before = NULL;
    bm_mutex_unlock(a->vlock);
    sources_follow_locked(a);                /* a new track, too */
    bm_mutex_unlock(a->lock);
}

static void mappings_changed_locked(bm_app *a, uint32_t before)
{
    if (a->midi) bm_midi_control_set_mappings(a->midi, a->model.mappings, a->model.n_mappings);
    if (a->model.n_mappings != before) emit_type_locked(a, BM_APP_EVT_MIDI);
    check_learn_locked(a);
}

int bm_app_track_add(bm_app *a, const char *name, uint8_t channels,
                     const bm_input_ref *input, uint32_t *id_out)
{
    int rc = structure_begin(a);
    if (rc == BM_OK) {
        int i = bm_model_add_track(&a->model, name, channels, input);
        if (i < 0) {
            rc = i;
        } else {
            if (id_out) *id_out = a->model.tracks[i].id;
            group_begin_v(a);
            if (a->running) sync_track_v(a, &a->model.tracks[i]);
            group_end_v(a);
            strips_changed_locked(a);
            emit_type_locked(a, BM_APP_EVT_STATE);
        }
    }
    structure_end(a);
    return rc;
}

int bm_app_track_remove(bm_app *a, uint32_t id)
{
    int rc = structure_begin(a);
    if (rc == BM_OK) {
        int i = bm_model_find_track(&a->model, id);
        if (i < 0) {
            rc = BM_ERR_NOT_FOUND;
        } else {
            uint16_t slot = a->model.tracks[i].slot;
            uint32_t maps = a->model.n_mappings;
            bm_model_remove_track(&a->model, id);
            /* Its insert effects go back with it (nothing is made here). */
            uint32_t lo, hi;
            fx_range(BM_STRIP_TRACK, slot, &lo, &hi);
            fx_plan_locked(a, &a->model, lo, hi, 0);
            group_begin_v(a);
            if (a->running) sync_track_gone_v(a, slot);
            fx_push_v(a, &a->model);
            keys_push_v(a, &a->model);     /* what it keyed hears silence */
            group_end_v(a);
            fx_commit_locked(a, &a->model);
            strips_changed_locked(a);
            mappings_changed_locked(a, maps);
            emit_type_locked(a, BM_APP_EVT_STATE);
        }
    }
    structure_end(a);
    return rc;
}

int bm_app_track_configure(bm_app *a, uint32_t id, const char *name,
                           uint8_t channels, const bm_input_ref *input)
{
    if (channels > BM_MAX_TRACK_CHANNELS) return BM_ERR_INVALID;
    structure_lock(a);
    /* Mono <-> stereo: its insert effects are made again for the new
     * channel count, before vlock is taken. */
    bool fx = false;
    const int found = bm_model_find_track(&a->model, id);
    if (found >= 0 && channels && channels != a->model.tracks[found].channels &&
        bm_tp_shown(&a->tp) != BM_TRANSPORT_RECORDING) {
        uint32_t lo, hi;
        fx_range(BM_STRIP_TRACK, a->model.tracks[found].slot, &lo, &hi);
        fx_plan_locked(a, &a->model, lo, hi, channels);
        fx = true;
    }
    int rc = structure_begin_v(a);
    if (rc != BM_OK) {
        if (fx) fx_discard_locked(a);
    } else {
        int i = bm_model_find_track(&a->model, id);
        if (i < 0) {
            rc = BM_ERR_NOT_FOUND;
        } else {
            bm_track_model *t = &a->model.tracks[i];
            if (name && *name) bm_strlcpy(t->name, name, sizeof t->name);
            if (channels) t->channels = channels;
            if (input) t->input = *input;
            group_begin_v(a);
            if (a->running && (channels || input)) sync_track_v(a, t);
            if (fx) {
                fx_push_v(a, &a->model);      /* after the configuration */
                keys_push_v(a, &a->model);    /* replacements reset to self */
            }
            group_end_v(a);
            if (fx) fx_commit_locked(a, &a->model);
            strips_changed_locked(a);
            a->model.revision++;
            emit_type_locked(a, BM_APP_EVT_STATE);
        }
    }
    structure_end(a);
    return rc;
}

int bm_app_track_move(bm_app *a, uint32_t id, uint32_t new_index)
{
    int rc = structure_begin(a);
    int i = bm_model_find_track(&a->model, id);
    if (rc != BM_OK) {
        /* not while recording */
    } else if (i < 0) {
        rc = BM_ERR_NOT_FOUND;
    } else if (new_index >= a->model.n_tracks) {
        rc = BM_ERR_INVALID;
    } else if ((uint32_t)i != new_index) {
        /* Display order only: slots, and so the realtime side, stay. */
        bm_track_model moved = a->model.tracks[i];
        if ((uint32_t)i < new_index)
            memmove(&a->model.tracks[i], &a->model.tracks[i + 1],
                    (new_index - (uint32_t)i) * sizeof moved);
        else
            memmove(&a->model.tracks[new_index + 1], &a->model.tracks[new_index],
                    ((uint32_t)i - new_index) * sizeof moved);
        a->model.tracks[new_index] = moved;
        a->model.revision++;
        emit_type_locked(a, BM_APP_EVT_STATE);
    }
    structure_end(a);
    return rc;
}

int bm_app_bus_add(bm_app *a, const char *name, uint32_t *id_out)
{
    int rc = structure_begin(a);
    if (rc == BM_OK) {
        int i = bm_model_add_bus(&a->model, name);
        if (i < 0) {
            rc = i;
        } else {
            const bm_bus_model *b = &a->model.buses[i];
            if (id_out) *id_out = b->id;
            if (a->running) {
                group_begin_v(a);
                sync_bus_v(a, b->slot, b);
                for (uint32_t t = 0; t < a->model.n_tracks; t++) {
                    uint16_t ts = a->model.tracks[t].slot;
                    push_param_v(a, BM_STRIP_TRACK, ts, BM_PARAM_SEND, (uint8_t)b->slot,
                                      BM_GAIN_MIN_DB);
                    push_param_v(a, BM_STRIP_TRACK, ts, BM_PARAM_SEND_PRE, (uint8_t)b->slot,
                                      0.0f);
                }
                group_end_v(a);
            }
            strips_changed_locked(a);
            emit_type_locked(a, BM_APP_EVT_STATE);
        }
    }
    structure_end(a);
    return rc;
}

/* A bus or a group goes (only a group if `group_only`).  The members of a
 * group go to the master: their tracks and recordings stay as they are. */
static int bus_remove(bm_app *a, uint32_t id, bool group_only)
{
    int rc = structure_begin(a);
    if (rc == BM_OK) {
        int i = bm_model_find_bus(&a->model, id);
        if (i < 0) {
            rc = BM_ERR_NOT_FOUND;
        } else if (group_only && a->model.buses[i].role != BM_BUS_ROLE_GROUP) {
            rc = BM_ERR_INVALID;
        } else {
            uint16_t slot = a->model.buses[i].slot;
            uint32_t maps = a->model.n_mappings;
            bool member[BM_MAX_TRACKS] = { false };
            for (uint32_t t = 0; t < a->model.n_tracks; t++)
                member[t] = a->model.tracks[t].group_id == id;
            bm_model_remove_bus(&a->model, id);
            /* The take's sends to it are not those to the next bus here. */
            for (uint32_t t = 0; t < BM_MAX_TRACKS; t++)
                a->mix_track[t].has &= (uint16_t)~(1u << (MIX_SEND + slot));
            uint32_t lo, hi;
            fx_range(BM_STRIP_BUS, slot, &lo, &hi);
            fx_plan_locked(a, &a->model, lo, hi, 0);
            if (a->running) {
                group_begin_v(a);
                for (uint32_t t = 0; t < a->model.n_tracks; t++)
                    push_param_v(a, BM_STRIP_TRACK, a->model.tracks[t].slot, BM_PARAM_SEND,
                                      (uint8_t)slot, BM_GAIN_MIN_DB);
                sync_bus_v(a, slot, NULL);
                for (uint32_t t = 0; t < a->model.n_tracks; t++)
                    if (member[t]) sync_output_v(a, &a->model.tracks[t]);
                fx_push_v(a, &a->model);
                keys_push_v(a, &a->model);
                group_end_v(a);
            }
            fx_commit_locked(a, &a->model);
            strips_changed_locked(a);
            mappings_changed_locked(a, maps);
            emit_type_locked(a, BM_APP_EVT_STATE);
        }
    }
    structure_end(a);
    return rc;
}

int bm_app_bus_remove(bm_app *a, uint32_t id)
{
    return bus_remove(a, id, false);
}

int bm_app_bus_rename(bm_app *a, uint32_t id, const char *name)
{
    if (!name || !*name) return BM_ERR_INVALID;
    int rc = structure_begin(a);
    int i = bm_model_find_bus(&a->model, id);
    if (rc != BM_OK) {
        /* not while recording */
    } else if (i < 0) {
        rc = BM_ERR_NOT_FOUND;
    } else {
        bm_strlcpy(a->model.buses[i].name, name, sizeof a->model.buses[i].name);
        a->model.revision++;
        emit_type_locked(a, BM_APP_EVT_STATE);
    }
    structure_end(a);
    return rc;
}

int bm_app_bus_change(bm_app *a, uint32_t id, const bm_bus_change *c)
{
    if (!c || c->channels > 2) return BM_ERR_INVALID;
    if (c->role != BM_BUS_ROLE_KEEP && c->role != BM_BUS_ROLE_BUS && c->role != BM_BUS_ROLE_MIX)
        return BM_ERR_INVALID;
    bm_output_ref outs[BM_STRIP_OUTPUTS];
    uint8_t n_outs = 0;
    if (c->set_outputs) {
        const int ok = bm_output_list_set(outs, &n_outs, c->outputs, c->n_outputs, false);
        if (ok != BM_OK) return ok;
    }
    const uint8_t channels = c->channels;
    structure_lock(a);
    /* Mono <-> stereo: its insert effects are made again for the new
     * channel count, before vlock is taken (as a track's are). */
    bool fx = false;
    const int found = bm_model_find_bus(&a->model, id);
    if (found >= 0 && channels && channels != a->model.buses[found].channels &&
        bm_tp_shown(&a->tp) != BM_TRANSPORT_RECORDING &&
        (c->role == BM_BUS_ROLE_KEEP || a->model.buses[found].role != BM_BUS_ROLE_GROUP)) {
        uint32_t lo, hi;
        fx_range(BM_STRIP_BUS, a->model.buses[found].slot, &lo, &hi);
        fx_plan_locked(a, &a->model, lo, hi, channels);
        fx = true;
    }
    int rc = structure_begin_v(a);
    const int i = bm_model_find_bus(&a->model, id);
    if (rc == BM_OK && i < 0) rc = BM_ERR_NOT_FOUND;
    /* a group stays a group: nothing of the message is done */
    if (rc == BM_OK && c->role != BM_BUS_ROLE_KEEP && a->model.buses[i].role == BM_BUS_ROLE_GROUP)
        rc = BM_ERR_INVALID;
    if (rc != BM_OK) {
        if (fx) fx_discard_locked(a);
    } else {
        bm_bus_model *b = &a->model.buses[i];
        const uint32_t maps = a->model.n_mappings;
        const bool role = c->role != BM_BUS_ROLE_KEEP && (uint8_t)c->role != b->role;
        bool member[BM_MAX_TRACKS] = { false };
        for (uint32_t t = 0; role && t < a->model.n_tracks; t++)
            member[t] = a->model.tracks[t].group_id == id;
        if (c->name && *c->name) bm_strlcpy(b->name, c->name, sizeof b->name);
        if (channels) b->channels = channels;
        if (c->set_outputs) {
            memcpy(b->outputs, outs, sizeof b->outputs);
            b->n_outputs = n_outs;
        }
        if (role) {
            bm_model_set_bus_role(&a->model, id, (uint8_t)c->role);
            /* The take's sends to it are not those of what it is now. */
            for (uint32_t t = 0; t < BM_MAX_TRACKS; t++)
                a->mix_track[t].has &= (uint16_t)~(1u << (MIX_SEND + b->slot));
        }
        group_begin_v(a);
        if (a->running && role) {
            /* no send is open into it, whichever it becomes */
            for (uint32_t t = 0; t < a->model.n_tracks; t++) {
                const uint16_t ts = a->model.tracks[t].slot;
                push_param_v(a, BM_STRIP_TRACK, ts, BM_PARAM_SEND, (uint8_t)b->slot, BM_GAIN_MIN_DB);
                push_param_v(a, BM_STRIP_TRACK, ts, BM_PARAM_SEND_PRE, (uint8_t)b->slot, 0.0f);
            }
        }
        /* Its values stay: only what the slot is goes again. */
        if (a->running && (channels || c->set_outputs || role)) sync_bus_shape_v(a, b->slot, b);
        if (a->running && role) {
            /* a send bus has no members: they go to the master */
            for (uint32_t t = 0; t < a->model.n_tracks; t++)
                if (member[t]) sync_output_v(a, &a->model.tracks[t]);
        }
        if (fx) {
            fx_push_v(a, &a->model);      /* after the configuration */
            keys_push_v(a, &a->model);    /* replacements reset to self */
        }
        group_end_v(a);
        if (fx) fx_commit_locked(a, &a->model);
        if (role) {
            strips_changed_locked(a);
            mappings_changed_locked(a, maps);
        }
        a->model.revision++;
        emit_type_locked(a, BM_APP_EVT_STATE);
    }
    structure_end(a);
    return rc;
}

int bm_app_bus_configure(bm_app *a, uint32_t id, const char *name, uint8_t channels,
                         const bm_output_ref *output)
{
    bm_bus_change c;
    memset(&c, 0, sizeof c);
    c.name = name;
    c.channels = channels;
    c.role = BM_BUS_ROLE_KEEP;
    c.set_outputs = output != NULL;
    c.outputs = output;
    c.n_outputs = output ? 1 : 0;
    return bm_app_bus_change(a, id, &c);
}

int bm_app_master_set_outputs(bm_app *a, const bm_output_ref *outputs, uint32_t n)
{
    bm_output_ref outs[BM_STRIP_OUTPUTS];
    uint8_t n_outs = 0;
    int rc = bm_output_list_set(outs, &n_outs, outputs, n, true);
    if (rc != BM_OK) return rc;
    rc = structure_begin(a);
    if (rc == BM_OK) {
        memcpy(a->model.master.outputs, outs, sizeof a->model.master.outputs);
        a->model.master.n_outputs = n_outs;
        group_begin_v(a);
        if (a->running) sync_master_outs_v(a);
        group_end_v(a);
        a->model.revision++;
        emit_type_locked(a, BM_APP_EVT_STATE);
    }
    structure_end(a);
    return rc;
}

/* ------------------------------------------------------------------------
 * Groups (bm_app.h): buses with BM_BUS_ROLE_GROUP that the main outputs of
 * their member tracks feed.  Changes of structure like the strips'.
 * --------------------------------------------------------------------- */

/* Every id is a track of the model.  Both locks are held. */
static int check_tracks_locked(const bm_app *a, const uint32_t *ids, uint32_t n)
{
    if (n && !ids) return BM_ERR_INVALID;
    for (uint32_t i = 0; i < n; i++)
        if (bm_model_find_track(&a->model, ids[i]) < 0) return BM_ERR_NOT_FOUND;
    return BM_OK;
}

/* Routes the tracks to the group (0 = the master), model and realtime side;
 * returns how many of them moved.  Their ids are checked. */
static uint32_t route_tracks_locked(bm_app *a, uint32_t group_id, const uint32_t *ids, uint32_t n)
{
    uint32_t moved = 0;
    for (uint32_t i = 0; i < n; i++) {
        const int t = bm_model_find_track(&a->model, ids[i]);
        if (a->model.tracks[t].group_id == group_id) continue;
        bm_model_set_group(&a->model, ids[i], group_id);
        if (a->running) sync_output_v(a, &a->model.tracks[t]);
        moved++;
    }
    return moved;
}

int bm_app_group_create(bm_app *a, const char *name, const uint32_t *track_ids, uint32_t n,
                        uint32_t *id_out)
{
    int rc = structure_begin(a);
    if (rc == BM_OK) rc = check_tracks_locked(a, track_ids, n);
    if (rc == BM_OK) {
        const int i = bm_model_add_group(&a->model, name);
        if (i < 0) {
            rc = i;
        } else {
            const bm_bus_model *b = &a->model.buses[i];
            if (id_out) *id_out = b->id;
            /* The group with its values, then its members: one block. */
            group_begin_v(a);
            if (a->running) sync_bus_v(a, b->slot, b);
            route_tracks_locked(a, b->id, track_ids, n);
            group_end_v(a);
            strips_changed_locked(a);
            emit_type_locked(a, BM_APP_EVT_STATE);
        }
    }
    structure_end(a);
    return rc;
}

int bm_app_group_assign(bm_app *a, uint32_t group_id, const uint32_t *track_ids, uint32_t n)
{
    int rc = structure_begin(a);
    if (rc == BM_OK && group_id != 0) {
        const int g = bm_model_find_bus(&a->model, group_id);
        if (g < 0) rc = BM_ERR_NOT_FOUND;
        else if (!bm_bus_takes_outputs(a->model.buses[g].role)) rc = BM_ERR_INVALID;
    }
    if (rc == BM_OK) rc = check_tracks_locked(a, track_ids, n);
    if (rc == BM_OK) {
        group_begin_v(a);
        const uint32_t moved = route_tracks_locked(a, group_id, track_ids, n);
        group_end_v(a);
        if (moved) {
            a->model.revision++;
            emit_type_locked(a, BM_APP_EVT_STATE);
        }
    }
    structure_end(a);
    return rc;
}

int bm_app_group_remove(bm_app *a, uint32_t group_id)
{
    return bus_remove(a, group_id, true);
}

/* ------------------------------------------------------------------------
 * Parameters
 * --------------------------------------------------------------------- */

/* Finds a strip; fills its index in the model and its slot.  This and the
 * next one need `lock` or `vlock`, either will do. */
static int locate_strip(const bm_app *a, bm_strip_kind kind, uint32_t id,
                               uint32_t *index, uint16_t *slot)
{
    *index = 0;
    *slot = 0;
    int i;
    switch (kind) {
    case BM_STRIP_MASTER:
        return BM_OK;
    case BM_STRIP_TRACK:
        i = bm_model_find_track(&a->model, id);
        if (i < 0) return BM_ERR_NOT_FOUND;
        *index = (uint32_t)i;
        *slot = a->model.tracks[i].slot;
        return BM_OK;
    case BM_STRIP_BUS:
        i = bm_model_find_bus(&a->model, id);
        if (i < 0) return BM_ERR_NOT_FOUND;
        *index = (uint32_t)i;
        *slot = a->model.buses[i].slot;
        return BM_OK;
    default:
        return BM_ERR_INVALID;
    }
}

/* The bus slot a send parameter refers to (0 for other parameters). */
static int locate_send(const bm_app *a, bm_param param, uint32_t bus_id, uint8_t *slot)
{
    *slot = 0;
    if (param != BM_PARAM_SEND && param != BM_PARAM_SEND_PRE) return BM_OK;
    int b = bm_model_find_bus(&a->model, bus_id);
    if (b < 0) return BM_ERR_NOT_FOUND;
    if (bm_bus_takes_outputs(a->model.buses[b].role)) return BM_ERR_INVALID;   /* no sends */
    *slot = (uint8_t)a->model.buses[b].slot;
    return BM_OK;
}

static int set_param_v(bm_app *a, bm_strip_kind kind, uint32_t strip_id, bm_param param,
                       uint32_t bus_id, float value, bm_origin origin, uint32_t client,
                       uint32_t legacy_gesture, const char *gesture)
{
    uint32_t index;
    uint16_t slot;
    uint8_t send_slot;
    float old = 0.0f;
    int rc = locate_strip(a, kind, strip_id, &index, &slot);
    if (rc == BM_OK && !bm_param_applies(kind, param)) rc = BM_ERR_INVALID;
    if (rc == BM_OK) rc = locate_send(a, param, bus_id, &send_slot);
    if (rc == BM_OK) rc = bm_model_get_param(&a->model, kind, index, param, send_slot, &old);

    /* The source follows the selected take (sources_follow_locked). */
    if (rc == BM_OK && param == BM_PARAM_SOURCE) rc = BM_ERR_INVALID;

    const float v = bm_param_clamp(param, value);
    if (rc == BM_OK && v != old) {
        if (a->rt_open) {
            bm_ctl_msg m = bm_ctl_param(kind, slot, param, send_slot, v, origin);
            if (!push_v(a, &m)) return BM_ERR_FULL;
        }
        bm_model_set_param(&a->model, kind, index, param, send_slot, v);
        if (origin == BM_ORIGIN_UI || origin == BM_ORIGIN_MIDI) {
            session_dirty_v(a);
            const bool continuous = continuous_param(param);
            history_scalar_v(a, (history_edit){ .kind = kind,
                .strip = kind == BM_STRIP_MASTER ? 0 : strip_id,
                .bus = (param == BM_PARAM_SEND || param == BM_PARAM_SEND_PRE) ? bus_id : 0,
                .param = param, .before = old, .after = v, .origin = origin, .client = client,
                .legacy_gesture = continuous ? legacy_gesture : 0 }, continuous ? gesture : NULL,
                continuous && origin == BM_ORIGIN_MIDI);
        }
        bm_app_event ev;
        memset(&ev, 0, sizeof ev);
        ev.type = BM_APP_EVT_PARAM;
        ev.strip_kind = (uint8_t)kind;
        ev.param = (uint8_t)param;
        ev.origin = (uint8_t)origin;
        ev.strip_id = kind == BM_STRIP_MASTER ? 0 : strip_id;
        ev.bus_id = (param == BM_PARAM_SEND || param == BM_PARAM_SEND_PRE) ? bus_id : 0;
        ev.value = v;
        ev.client = client;
        emit_locked(a, &ev);
    }
    return rc;
}

static int set_param_edit(bm_app *a, bm_strip_kind kind, uint32_t strip_id,
                          bm_param param, uint32_t bus_id, float value,
                          bm_origin origin, uint32_t client, uint32_t legacy_gesture,
                          const char *gesture)
{
    bm_mutex_lock(a->lock);
    take_learned_locked(a);
    bm_mutex_lock(a->vlock);
    const int rc = set_param_v(a, kind, strip_id, param, bus_id, value, origin,
                               client, legacy_gesture, gesture);
    bm_mutex_unlock(a->vlock);
    bm_mutex_unlock(a->lock);
    return rc;
}

int bm_app_set_param_gesture(bm_app *a, bm_strip_kind kind, uint32_t strip_id,
                             bm_param param, uint32_t bus_id, float value,
                             bm_origin origin, uint32_t client, uint32_t gesture)
{
    return set_param_edit(a, kind, strip_id, param, bus_id, value, origin, client, gesture, NULL);
}

int bm_app_set_param_edit(bm_app *a, bm_strip_kind kind, uint32_t strip_id,
                          bm_param param, uint32_t bus_id, float value, bm_origin origin,
                          uint32_t client, const char *gesture)
{
    if (gesture && strlen(gesture) > BM_APP_GESTURE_MAX) return BM_ERR_INVALID;
    return set_param_edit(a, kind, strip_id, param, bus_id, value, origin, client, 0, gesture);
}

int bm_app_set_param(bm_app *a, bm_strip_kind kind, uint32_t strip_id,
                     bm_param param, uint32_t bus_id, float value,
                     bm_origin origin, uint32_t client)
{
    return bm_app_set_param_gesture(a, kind, strip_id, param, bus_id, value, origin, client, 0);
}

/* ------------------------------------------------------------------------
 * Insert effects: the calls (the machinery is under "Insert effects" above)
 * --------------------------------------------------------------------- */

/* The model's slots of a strip, its realtime slot and channel count.
 * `lock` or `vlock`. */
static int insert_locate(bm_app *a, bm_strip_kind kind, uint32_t strip_id, uint32_t ins,
                         uint32_t *index, uint16_t *rt_slot, uint8_t *channels)
{
    if (kind != BM_STRIP_TRACK && kind != BM_STRIP_BUS && kind != BM_STRIP_MASTER)
        return BM_ERR_INVALID;
    const int rc = locate_strip(a, kind, strip_id, index, rt_slot);
    if (rc != BM_OK) return rc;
    if (ins >= BM_MAX_INSERTS) return BM_ERR_INVALID;
    *channels = kind == BM_STRIP_TRACK ? a->model.tracks[*index].channels
                : kind == BM_STRIP_BUS && a->model.buses[*index].channels == 1 ? 1 : 2;
    return BM_OK;
}

/* The effect of a type name, as the model may hold it; NULL when unknown
 * or not one a slot can take. */
static const bm_fx_desc *insert_desc(const char *type)
{
    if (!type || !*type || strlen(type) >= BM_ID_LEN) return NULL;
    const bm_fx_desc *d = bm_fx_find(type);
    if (!d || !d->type || strcmp(d->type, type) != 0 || d->n_params > BM_FX_MAX_PARAMS ||
        (d->n_params && !d->params))
        return NULL;
    return d;
}

int bm_app_insert_set(bm_app *a, bm_strip_kind kind, uint32_t strip_id, uint32_t ins,
                      const char *type)
{
    const bool clear = !type || !*type;
    const bm_fx_desc *desc = clear ? NULL : insert_desc(type);
    if (!clear && !desc) return BM_ERR_INVALID;
    bm_fx_slot_model next;
    bm_model_insert_init(&next, desc);

    bm_mutex_lock(a->lock);
    drain_engine_events_locked(a);
    take_learned_locked(a);
    uint32_t index = 0;
    uint16_t rt_slot = 0;
    uint8_t channels = 2;
    int rc = insert_locate(a, kind, strip_id, ins, &index, &rt_slot, &channels);
    const bm_fx_slot_model *old = rc == BM_OK ? bm_model_insert_at(&a->model, kind, index, ins) : NULL;
    if (rc != BM_OK || (old ? strcmp(old->type, next.type) == 0 : clear)) {
        bm_mutex_unlock(a->lock);
        return rc;                      /* the same effect: nothing changes */
    }

    if (!old && ins >= BM_INLINE_INSERTS && a->model.n_extra_inserts == BM_EXTRA_INSERTS) {
        bm_mutex_unlock(a->lock);
        return BM_ERR_FULL;
    }

    /* The new processor is made before vlock is taken. */
    const uint32_t fi = fx_index(kind, rt_slot, ins);
    bm_processor *p = NULL;
    if (desc && a->rt_open) {
        p = fx_make_locked(a, &next, desc, channels, &rc);
        if (p && !fx_own_reserve(a, 1)) {
            fx_destroy(p);
            p = NULL;
            rc = BM_ERR_NOMEM;
        }
        if (!p) {
            bm_mutex_unlock(a->lock);
            return rc;
        }
    }

    bm_mutex_lock(a->vlock);
    bm_model *before = history_copy_v(a);
    fx_live *l = fx_live_at(a, fi);
    if (!before) {
        rc = BM_ERR_NOMEM;
    } else if (p && !l && a->fx_live_n == BM_INSERT_CAPACITY) {
        rc = BM_ERR_FULL;
    } else if (a->rt_open && (p || l) && !fx_push_set_v(a, fi, p, false)) {
        rc = BM_ERR_FULL;               /* the audio thread never saw p */
    } else {
        /* Room was checked above, and nothing can change the pool under lock. */
        if (desc) next.instance = next_instance(&a->insert_instance);
        (void)bm_model_insert_store(&a->model, kind, index, ins, &next);
        if (p) {
            fx_live_store(a, fi, p, desc, kind == BM_STRIP_MASTER ? 0 : strip_id, channels, &next);
            p = NULL;
        } else if (l) {
            fx_live_remove(a, fi);
        }
        history_mixer_v(a, before);
        before = NULL;
    }
    free(before);
    bm_mutex_unlock(a->vlock);
    fx_destroy(p);                      /* only when it was not sent */
    bm_mutex_unlock(a->lock);
    return rc;
}

int bm_app_insert_bypass(bm_app *a, bm_strip_kind kind, uint32_t strip_id, uint32_t ins,
                         bool bypass)
{
    bm_mutex_lock(a->lock);
    drain_engine_events_locked(a);
    take_learned_locked(a);
    bm_mutex_lock(a->vlock);
    uint32_t index = 0;
    uint16_t rt_slot = 0;
    uint8_t channels = 2;
    int rc = insert_locate(a, kind, strip_id, ins, &index, &rt_slot, &channels);
    const bm_fx_slot_model *s = rc == BM_OK ? bm_model_insert_at(&a->model, kind, index, ins) : NULL;
    if (rc == BM_OK && !s) rc = BM_ERR_INVALID;
    if (rc == BM_OK && s->bypass != bypass) {
        const uint32_t fi = fx_index(kind, rt_slot, ins);
        fx_live *l = fx_live_at(a, fi);
        bm_model *before = history_copy_v(a);
        if (!before) {
            rc = BM_ERR_NOMEM;
        } else if (a->rt_open && l && !fx_push_bypass_v(a, fi, bypass)) {
            rc = BM_ERR_FULL;
            free(before);
        } else {
            bm_fx_slot_model next = *s;
            next.bypass = bypass;
            (void)bm_model_insert_store(&a->model, kind, index, ins, &next);
            if (l) l->bypass = bypass;
            history_mixer_v(a, before);
        }
    }
    bm_mutex_unlock(a->vlock);
    bm_mutex_unlock(a->lock);
    return rc;
}

static bm_ctl_msg insert_param_msg(bm_strip_kind kind, uint16_t rt_slot, uint32_t ins,
                                   uint32_t param, float value)
{
    return (bm_ctl_msg){ .frame = BM_FRAME_NOW, .type = BM_CTL_INSERT_PARAM,
        .strip_kind = (uint8_t)kind, .strip = rt_slot, .index = (uint8_t)ins,
        .aux = param, .value.f = value };
}

/* Both locks.  `record`: an undo step (not for undo / redo itself). */
static int insert_param_v(bm_app *a, bm_strip_kind kind, uint32_t strip_id, uint32_t ins,
                          uint32_t param, float value, bool record, uint32_t client,
                          const char *gesture, bool legacy_debounce)
{
    uint32_t index = 0;
    uint16_t rt_slot = 0;
    uint8_t channels = 2;
    int rc = insert_locate(a, kind, strip_id, ins, &index, &rt_slot, &channels);
    if (rc != BM_OK) return rc;
    const bm_fx_slot_model *s = bm_model_insert_at(&a->model, kind, index, ins);
    const bm_fx_desc *desc = s ? insert_desc(s->type) : NULL;
    if (!desc || param >= desc->n_params) return BM_ERR_INVALID;
    const float v = bm_model_insert_clamp(desc, param, value);
    const float old = s->params[param];
    if (v == old) return BM_OK;
    fx_live *l = fx_live_at(a, fx_index(kind, rt_slot, ins));
    if (a->rt_open && l && l->desc == desc) {
        const bm_ctl_msg m = insert_param_msg(kind, rt_slot, ins, param, v);
        if (!push_v(a, &m)) return BM_ERR_FULL;
        l->params[param] = v;
    }
    bm_fx_slot_model next = *s;
    next.params[param] = v;
    (void)bm_model_insert_store(&a->model, kind, index, ins, &next);
    if (record) {
        session_dirty_v(a);
        const bool continuous = strcmp(desc->params[param].kind, "bool") != 0 &&
                                strcmp(desc->params[param].kind, "enum") != 0;
        history_edit e = { .kind = kind, .strip = kind == BM_STRIP_MASTER ? 0 : strip_id,
            .fx = (uint8_t)(ins + 1u), .fx_param = param, .before = old, .after = v,
            .origin = BM_ORIGIN_UI, .client = client & ~BM_APP_CLIENT_CLAMPED };
        if (gesture && *gesture) history_insert_v(a, e, gesture, param, old, next.params);
        else history_scalar_v(a, e, NULL, continuous && legacy_debounce);
    }
    return BM_OK;
}

/* Replay all touched fields as one update to the model and one publication
 * to the audio thread. If the whole batch won't fit, change neither. */
static int restore_insert_gesture_v(bm_app *a, const history_edit *e, bool redo)
{
    uint32_t index = 0;
    uint16_t rt_slot = 0;
    uint8_t channels = 2;
    const uint32_t ins = e->fx - 1u;
    const int rc = insert_locate(a, e->kind, e->strip, ins, &index, &rt_slot, &channels);
    if (rc != BM_OK) return rc;
    const bm_fx_slot_model *s = bm_model_insert_at(&a->model, e->kind, index, ins);
    const bm_fx_desc *desc = s ? insert_desc(s->type) : NULL;
    if (!desc) return BM_ERR_INVALID;
    fx_live *l = fx_live_at(a, fx_index(e->kind, rt_slot, ins));
    const bool live = a->rt_open && l && l->desc == desc;
    bm_ctl_msg msgs[BM_FX_MAX_PARAMS];
    uint32_t n = 0;
    bm_fx_slot_model next = *s;
    for (uint32_t p = 0; p < desc->n_params; p++) {
        if (e->fx_before[p] == e->fx_after[p]) continue;
        const float value = redo ? e->fx_after[p] : e->fx_before[p];
        next.params[p] = value;
        if (live) msgs[n++] = insert_param_msg(e->kind, rt_slot, ins, p, value);
    }
    if (n) {
        bm_ctlq *q = bm_engine_ctl_queue(a->engine);
        for (int i = 0; a->running && i < 500 && bm_ctlq_capacity(q) - bm_ctlq_count(q) < n; i++)
            bm_sleep_ns(1000 * 1000);
        if (!bm_ctlq_push_n(q, msgs, n)) return BM_ERR_FULL;
        memcpy(l->params, next.params, sizeof l->params);
    }
    /* The occupied slot is updated in place; this does not allocate. */
    return bm_model_insert_store(&a->model, e->kind, index, ins, &next);
}

int bm_app_insert_sidechain(bm_app *a, bm_strip_kind kind, uint32_t strip_id, uint32_t ins,
                            bool on, uint32_t track_id)
{
    bm_mutex_lock(a->lock);
    drain_engine_events_locked(a);
    take_learned_locked(a);
    bm_mutex_lock(a->vlock);
    uint32_t index = 0;
    uint16_t rt_slot = 0;
    uint8_t channels = 2;
    int rc = insert_locate(a, kind, strip_id, ins, &index, &rt_slot, &channels);
    const bm_fx_slot_model *s = rc == BM_OK ? bm_model_insert_at(&a->model, kind, index, ins) : NULL;
    if (rc == BM_OK && (!s || !bm_fx_sidechain(insert_desc(s->type)))) rc = BM_ERR_INVALID;
    /* A track that is gone may stay selected: off, on again. */
    const int t = rc == BM_OK && track_id ? bm_model_find_track(&a->model, track_id) : -1;
    if (rc == BM_OK && track_id && track_id != s->key_track && t < 0) rc = BM_ERR_NOT_FOUND;
    if (rc == BM_OK && (s->sidechain != on || s->key_track != track_id)) {
        const uint32_t fi = fx_index(kind, rt_slot, ins);
        bm_model *before = history_copy_v(a);
        fx_live *l = fx_live_at(a, fi);
        const uint32_t want = !on ? BM_KEY_SELF : t < 0 ? BM_KEY_SILENT : a->model.tracks[t].slot;
        if (!before) {
            rc = BM_ERR_NOMEM;
        } else if (a->rt_open && l && want != l->key && !push_key_v(a, fi, want)) {
            free(before);
            rc = BM_ERR_FULL;
        } else {
            bm_fx_slot_model next = *s;
            next.sidechain = on;
            next.key_track = track_id;
            (void)bm_model_insert_store(&a->model, kind, index, ins, &next);
            if (l) l->key = want;
            history_mixer_v(a, before);
        }
    }
    bm_mutex_unlock(a->vlock);
    bm_mutex_unlock(a->lock);
    return rc;
}

void bm_app_set_fx_factory(bm_app *a, bm_processor *(*create)(void *user, const char *type),
                           void *user)
{
    bm_mutex_lock(a->lock);
    a->fx_create = create;
    a->fx_user = user;
    bm_mutex_unlock(a->lock);
}

static int insert_param_edit(bm_app *a, bm_strip_kind kind, uint32_t strip_id, uint32_t ins,
                             uint32_t param, float value, uint32_t client, const char *gesture,
                             bool legacy_debounce)
{
    bm_mutex_lock(a->lock);
    take_learned_locked(a);
    bm_mutex_lock(a->vlock);
    const int rc = insert_param_v(a, kind, strip_id, ins, param, value, true, client,
                                  gesture, legacy_debounce);
    bm_mutex_unlock(a->vlock);
    bm_mutex_unlock(a->lock);
    return rc;
}

int bm_app_insert_param(bm_app *a, bm_strip_kind kind, uint32_t strip_id, uint32_t ins,
                        uint32_t param, float value)
{
    return insert_param_edit(a, kind, strip_id, ins, param, value, 0, NULL, true);
}

int bm_app_insert_param_edit(bm_app *a, bm_strip_kind kind, uint32_t strip_id, uint32_t ins,
                             uint32_t param, float value, uint32_t client, const char *gesture)
{
    if (gesture && strlen(gesture) > BM_APP_GESTURE_MAX) return BM_ERR_INVALID;
    return insert_param_edit(a, kind, strip_id, ins, param, value, client, gesture, false);
}

/* ------------------------------------------------------------------------
 * Transport
 * --------------------------------------------------------------------- */

void bm_app_get_transport(bm_app *a, bm_transport_info *out)
{
    bm_mutex_lock(a->lock);
    drain_engine_events_locked(a);
    memset(out, 0, sizeof *out);
    out->state = bm_tp_shown(&a->tp);
    out->frame = a->tp.frame;
    out->take = a->tp.take;
    out->take_length = tl_length(a, a->tp.take);
    out->take_start = tl_start_of(a, a->tp.take);
    out->timeline_end = a->tl_end;
    if (out->state == BM_TRANSPORT_RECORDING) {
        /* The position is the take's length so far; the take being
         * recorded has its place on the timeline already. */
        out->frame = 0;
        out->take_start = a->rec_start;
        if (a->running && a->tp.engine == BM_TRANSPORT_RECORDING) {
            bm_engine_stats st;
            bm_engine_get_stats(a->engine, &st);
            if (st.transport_state == BM_TRANSPORT_RECORDING) out->frame = st.transport_frame;
        }
        if (a->rec_start + out->frame > out->timeline_end)
            out->timeline_end = a->rec_start + out->frame;
    } else if (a->running && bm_tp_engine_has_position(&a->tp)) {
        bm_engine_stats st;
        bm_engine_get_stats(a->engine, &st);
        if (st.transport_state == BM_TRANSPORT_PLAYING) out->frame = st.transport_frame;
    }
    out->recording_take = a->rec_take;
    out->sample_rate = engine_rate_locked(a);
    out->automation_replay = a->automation_replay;
    out->take_instance = take_instance_locked(a);
    out->lanes_muted = lanes_count_locked(a, NULL, 0);
    out->lanes_rev = a->lane_rev;
    out->loop = a->loop_on;
    out->loop_start = a->loop_start;
    out->loop_end = a->loop_end;
    bm_mutex_unlock(a->lock);
}

int bm_app_record(bm_app *a)
{
    bm_mutex_lock(a->lock);
    drain_engine_events_locked(a);
    int rc;
    /* Only from a full stop: no overdubbing, and nothing half under way. */
    if (clone_busy_locked(a, false)) {
        rc = BM_ERR_BUSY;
    } else if (!a->running || !bm_tp_idle(&a->tp) || a->model.session_dir[0] == '\0') {
        rc = BM_ERR_STATE;
    } else if ((rc = start_take_locked(a)) == BM_OK) {
        /* The files exist: now the mixer as it stands goes to the disk,
         * before the engine is told (a refused take saves nothing). */
        autosave_locked(a, "before the take");
        bm_tp_record(&a->tp);
        transport_step_locked(a);
        if (a->tp.in_flight != BM_TP_RECORD) {
            /* The engine could not be told (its queue is full). */
            abandon_take_locked(a);
            rc = BM_ERR_FULL;
        }
    }
    if (rc == BM_OK) emit_type_locked(a, BM_APP_EVT_TRANSPORT);
    bm_mutex_unlock(a->lock);
    return rc;
}

/* Play and seek to a take that is not the open one: when nothing is going
 * on it is opened here and now, so that a take that cannot be played is
 * refused to the caller's face.  (During a play that has to wait until the
 * engine has stopped; a failure then comes as a notice.) */
static int precheck_take_locked(bm_app *a, uint32_t number)
{
    if (tl_find(a, number) < 0) {
        timeline_rebuild_locked(a);          /* a take made by other means */
        if (tl_find(a, number) < 0) return BM_ERR_NOT_FOUND;
    }
    return bm_tp_idle(&a->tp) ? open_take_locked(a, number) : BM_OK;
}

int bm_app_play(bm_app *a, bm_frames_t from)
{
    bm_mutex_lock(a->lock);
    drain_engine_events_locked(a);
    int rc = BM_OK;
    const bm_transport_state shown = bm_tp_shown(&a->tp);
    if (!a->running || shown == BM_TRANSPORT_RECORDING) {
        rc = BM_ERR_STATE;
    } else if (a->tp.take == 0) {
        rc = BM_ERR_NOT_FOUND;
    } else if (shown == BM_TRANSPORT_PLAYING && from == BM_FRAME_NOW) {
        /* it plays already */
    } else if ((rc = precheck_take_locked(a, a->tp.take)) == BM_OK) {
        if (from == BM_FRAME_NOW) from = a->tp.frame;
        if (from >= tl_length(a, a->tp.take)) from = 0;
        rc = bm_tp_play(&a->tp, a->tp.take, from);
        transport_step_locked(a);
        emit_type_locked(a, BM_APP_EVT_TRANSPORT);
    }
    bm_mutex_unlock(a->lock);
    return rc;
}

int bm_app_stop(bm_app *a)
{
    bm_mutex_lock(a->lock);
    drain_engine_events_locked(a);
    if (a->running) {
        const bm_transport_state shown = bm_tp_shown(&a->tp);
        bm_tp_stop(&a->tp);
        transport_step_locked(a);
        if (shown != bm_tp_shown(&a->tp)) emit_type_locked(a, BM_APP_EVT_TRANSPORT);
    }
    bm_mutex_unlock(a->lock);
    return BM_OK;
}

/* Moves the transport to (take, frame); the caller has checked the state. */
static int seek_locked(bm_app *a, uint32_t take, bm_frames_t frame)
{
    int rc = precheck_take_locked(a, take);
    if (rc != BM_OK) return rc;
    const bm_frames_t len = tl_length(a, take);
    if (frame > len) frame = len;
    rc = bm_tp_seek(&a->tp, take, frame);
    transport_step_locked(a);
    if (rc == BM_OK) emit_type_locked(a, BM_APP_EVT_TRANSPORT);
    return rc;
}

/* Where the play that runs is in its take: the engine's position, or where
 * it is about to start. */
static bm_frames_t play_position_locked(bm_app *a)
{
    bm_frames_t frame = a->tp.frame;
    if (bm_tp_engine_has_position(&a->tp)) {
        bm_engine_stats st;
        bm_engine_get_stats(a->engine, &st);
        if (st.transport_state == BM_TRANSPORT_PLAYING) frame = st.transport_frame;
    }
    return frame;
}

int bm_app_seek(bm_app *a, bm_frames_t frame)
{
    bm_mutex_lock(a->lock);
    drain_engine_events_locked(a);
    int rc;
    if (!a->running || bm_tp_shown(&a->tp) == BM_TRANSPORT_RECORDING) rc = BM_ERR_STATE;
    else if (a->tp.take == 0) rc = BM_ERR_NOT_FOUND;
    else rc = seek_locked(a, a->tp.take, frame);
    bm_mutex_unlock(a->lock);
    return rc;
}

int bm_app_seek_timeline(bm_app *a, bm_frames_t timeline_frame)
{
    bm_mutex_lock(a->lock);
    drain_engine_events_locked(a);
    int rc;
    if (!a->running || bm_tp_shown(&a->tp) == BM_TRANSPORT_RECORDING) {
        rc = BM_ERR_STATE;
    } else {
        /* The take that lies there; beyond the last one, its end.  Takes
         * that are being recorded or cannot be measured take no room and
         * are passed over. */
        int at = -1;
        bm_frames_t frame = 0;
        for (int i = 0; i < a->tl_n; i++) {
            const bm_frames_t len = bm_timeline_length(&a->tl[i], engine_rate_locked(a));
            if (a->tl[i].recording || len == 0) continue;
            at = i;
            if (timeline_frame < a->tl_start[i]) {
                frame = 0;
                break;
            }
            frame = timeline_frame - a->tl_start[i];
            if (frame < len) break;
            frame = len;
        }
        rc = at < 0 ? BM_ERR_NOT_FOUND : seek_locked(a, a->tl[at].number, frame);
    }
    bm_mutex_unlock(a->lock);
    return rc;
}

int bm_app_take_select(bm_app *a, uint32_t take_number)
{
    bm_mutex_lock(a->lock);
    drain_engine_events_locked(a);
    int rc;
    if (take_number == 0) {                  /* LIVE: only from a stop */
        rc = bm_tp_shown(&a->tp) == BM_TRANSPORT_STOPPED ? bm_tp_seek(&a->tp, 0, 0) : BM_ERR_STATE;
        if (rc == BM_OK) {
            transport_step_locked(a);
            emit_type_locked(a, BM_APP_EVT_TRANSPORT);
        }
        bm_mutex_unlock(a->lock);
        return rc;
    }
    if (tl_find(a, take_number) < 0) timeline_rebuild_locked(a);
    const int at = tl_find(a, take_number);
    if (bm_tp_shown(&a->tp) == BM_TRANSPORT_RECORDING) rc = BM_ERR_STATE;
    else if (at < 0) rc = BM_ERR_NOT_FOUND;
    else if (!a->running) rc = a->tl[at].recording ? BM_ERR_STATE : BM_ERR_UNSUPPORTED;
    else rc = seek_locked(a, take_number, 0);
    /* The selected take is also the one that is looked at.  One that cannot
     * be played now (no engine, or one at another rate) can be looked at:
     * Play says what is in the way. */
    if (rc == BM_ERR_UNSUPPORTED && bm_tp_idle(&a->tp)) {
        rc = bm_tp_seek(&a->tp, take_number, 0);
        sources_follow_locked(a);
        emit_type_locked(a, BM_APP_EVT_TRANSPORT);
    }
    bm_mutex_unlock(a->lock);
    return rc;
}

int bm_app_take_export_mid(bm_app *a, uint32_t number)
{
    char dir[BM_PATH_LEN], marker[BM_PATH_LEN];
    bm_model *m = malloc(sizeof *m);
    if (!m) return BM_ERR_NOMEM;

    bm_mutex_lock(a->lock);
    int rc = BM_OK;
    if (clone_busy_locked(a, false)) rc = BM_ERR_BUSY;
    else if (a->model.session_dir[0] == '\0' || (number && number == a->rec_take)) rc = BM_ERR_STATE;
    else if (number == 0) rc = BM_ERR_NOT_FOUND;
    else if (!take_dir_locked(a, number, dir, sizeof dir) ||
             !bm_path_join(marker, sizeof marker, dir, "RECORDING")) rc = BM_ERR_INVALID;
    copy_model_locked(a, m);
    /* The export of a long take that is still being made: this is the wait
     * for it, and its file is the answer. */
    int made = BM_OK;
    const bool have = rc == BM_OK && mid_join_locked(a, &made) == number && made == BM_OK;
    if (rc == BM_OK && bm_fs_stat(marker, NULL) == BM_OK) rc = BM_ERR_STATE;
    if (rc == BM_OK && !have) rc = bm_automation_export_mid(dir, 0, m, number);
    bm_mutex_unlock(a->lock);
    free(m);
    return rc;
}

int bm_app_take_rename(bm_app *a, uint32_t number, const char *name)
{
    char dir[BM_PATH_LEN];
    bm_mutex_lock(a->lock);
    drain_engine_events_locked(a);
    int rc;
    if (clone_busy_locked(a, false)) rc = BM_ERR_BUSY;
    else if (!a->model.session_dir[0] || !bm_tp_idle(&a->tp)) rc = BM_ERR_STATE;
    else if (!number) rc = BM_ERR_NOT_FOUND;
    else if (!take_dir_locked(a, number, dir, sizeof dir)) rc = BM_ERR_INVALID;
    else rc = bm_session_take_rename(dir, name);
    if (rc == BM_OK) emit_type_locked(a, BM_APP_EVT_TAKES);
    bm_mutex_unlock(a->lock);
    return rc;
}

/* ---- deleting takes, and parts of them ---------------------------------- */

int bm_app_take_delete(bm_app *a, uint32_t number)
{
    char trash[BM_PATH_LEN], dir[BM_PATH_LEN];
    bm_mutex_lock(a->lock);
    drain_engine_events_locked(a);
    int rc = BM_OK;
    if (number && tl_find(a, number) < 0) timeline_rebuild_locked(a);    /* made by other means */
    const int at = number ? tl_find(a, number) : -1;
    if (clone_busy_locked(a, false)) rc = BM_ERR_BUSY;
    else if (!bm_tp_idle(&a->tp)) rc = BM_ERR_STATE;
    else if (at < 0) rc = BM_ERR_NOT_FOUND;
    else if (a->tl[at].recording) rc = BM_ERR_STATE;

    if (rc == BM_OK) {
        /* What is selected afterwards: the neighbour, not whatever is newest. */
        uint32_t next = a->tp.take;
        if (next == number) {
            next = 0;
            for (int i = 0; i < a->tl_n && next < number; i++)        /* ascending */
                if (i != at && !a->tl[i].recording) next = a->tl[i].number;
        }
        mid_join_locked(a, NULL);                /* it may be writing into the directory */
        if (a->open_take == number) {
            bm_playback_close(a->playback);
            a->open_take = 0;
        }
        rc = bm_session_take_discard(a->model.session_dir, number, trash, sizeof trash);
        if (rc == BM_OK) {
            bm_mutex_lock(a->vlock);
            history_forget_take_v(a, number, NULL);
            bm_mutex_unlock(a->vlock);
            /* Its mix goes with it: nothing of it is saved any more, and a
             * new take can get the same number. */
            if (take_dir_locked(a, number, dir, sizeof dir) && strcmp(dir, a->mix_dir) == 0) {
                a->mix_unsaved = false;
                mix_forget_locked(a);
            }
            if (a->tp.take == number) bm_tp_seek(&a->tp, next, 0);
            timeline_rebuild_locked(a);
            sources_follow_locked(a);
            emit_type_locked(a, BM_APP_EVT_TAKES);
            emit_type_locked(a, BM_APP_EVT_TRANSPORT);
        }
    }
    bm_mutex_unlock(a->lock);
    /* The take is gone; its files may take a while. */
    if (rc == BM_OK) bm_session_trash_remove(trash);
    return rc;
}

typedef enum edit_what { EDIT_CUT, EDIT_UNDO, EDIT_REDO } edit_what;

/* The tracks to cut: those asked for, or all; every one must be in the take. */
static int cut_tracks(const char *dir, const uint32_t *ids, uint32_t n, uint32_t out[BM_MAX_TRACKS])
{
    const int have = bm_session_take_tracks(dir, out, BM_MAX_TRACKS);
    if (have < 0 || have > (int)BM_MAX_TRACKS) return BM_ERR_FORMAT;
    if (n == 0) return have;
    if (n > BM_MAX_TRACKS) return BM_ERR_INVALID;
    for (uint32_t i = 0; i < n; i++) {
        int k = 0;
        while (k < have && out[k] != ids[i]) k++;
        if (k == have) return BM_ERR_NOT_FOUND;
    }
    memcpy(out, ids, n * sizeof *ids);
    return (int)n;
}

/* Publish a change to the cut metadata without moving the selection. */
static void cuts_changed_locked(bm_app *a, uint32_t number, const bm_edits *e)
{
    if (a->open_take == number) {
        bm_playback_set_edits(a->playback, e);
        /* Two seconds are read ahead as they were: read them again. */
        if (bm_tp_shown(&a->tp) == BM_TRANSPORT_PLAYING && a->tp.take == number)
            seek_locked(a, number, play_position_locked(a));
    }
    emit_type_locked(a, BM_APP_EVT_TAKES);
}

static int take_edit(bm_app *a, uint32_t number, edit_what what, bm_span span, const uint32_t *ids,
                     uint32_t n)
{
    char dir[BM_PATH_LEN];
    bm_edits e = { 0 };
    history_edit entry = { .take = number };
    bool changed = false;
    bm_mutex_lock(a->lock);
    drain_engine_events_locked(a);
    take_learned_locked(a);
    int rc = BM_OK;
    if (number && tl_find(a, number) < 0) timeline_rebuild_locked(a);
    const int at = number ? tl_find(a, number) : -1;
    if (clone_busy_locked(a, false)) rc = BM_ERR_BUSY;
    else if (bm_tp_shown(&a->tp) == BM_TRANSPORT_RECORDING) rc = BM_ERR_STATE;
    else if (at < 0) rc = BM_ERR_NOT_FOUND;
    else if (a->tl[at].recording) rc = BM_ERR_STATE;
    else if (!take_dir_locked(a, number, dir, sizeof dir)) rc = BM_ERR_INVALID;
    else if ((rc = read_take_identity(dir, &entry.take_id)) == BM_OK) rc = bm_edits_load(dir, &e);

    if (rc == BM_OK) {
        const bool append = what == EDIT_CUT;
        const uint32_t tail = append ? e.n - e.applied : 0;
        entry.cut = malloc(sizeof *entry.cut + tail * sizeof e.cut[0]);
        if (!entry.cut) rc = BM_ERR_NOMEM;
        else {
            *entry.cut = (history_cut){ .before = e.applied, .before_n = e.n, .appended = append };
            if (tail) memcpy(entry.cut->tail, &e.cut[e.applied], tail * sizeof e.cut[0]);
            if (append) {
                uint32_t tracks[BM_MAX_TRACKS];
                if (span.to > a->tl[at].length) span.to = a->tl[at].length;
                const int k = cut_tracks(dir, ids, n, tracks);
                rc = k < 0 ? k : bm_edits_cut(&e, span, tracks, (uint32_t)k, &changed);
                if (rc == BM_OK && changed) entry.cut->added = e.cut[e.applied - 1];
            } else {
                changed = what == EDIT_UNDO ? bm_edits_undo(&e) : bm_edits_redo(&e);
                if (!changed) rc = BM_ERR_NOT_FOUND;
            }
            entry.cut->after = e.applied;
        }
    }
    if (rc == BM_OK && changed) rc = bm_edits_save(dir, &e);
    if (rc == BM_OK && changed) {
        bm_mutex_lock(a->vlock);
        history_append_v(a, entry);
        bm_mutex_unlock(a->vlock);
        cuts_changed_locked(a, number, &e);
    } else free(entry.cut);
    bm_mutex_unlock(a->lock);
    bm_edits_free(&e);
    return rc;
}

/* Restore just the affected cut-log suffix (or cursor for a legacy take
 * step). The prefix predates this command and is never copied into history. */
static int restore_cuts_locked(bm_app *a, const history_edit *entry, const char *dir, bool redo)
{
    const history_cut *h = entry->cut;
    bm_edits e = { 0 };
    int rc = bm_edits_load(dir, &e);
    if (rc != BM_OK) return rc;
    const uint32_t expected_n = h->appended && !redo ? h->after : h->before_n;
    if (e.n != expected_n || e.applied != (redo ? h->before : h->after)) rc = BM_ERR_STATE;
    else if (!h->appended) e.applied = redo ? h->after : h->before;
    else if (redo) {
        bool changed = false;
        rc = bm_edits_cut(&e, h->added.span, h->added.track, h->added.n_tracks, &changed);
        if (rc == BM_OK && !changed) rc = BM_ERR_STATE;
    } else {
        if (h->before_n > e.n) {
            bm_cut *cuts = realloc(e.cut, h->before_n * sizeof *cuts);
            if (!cuts) rc = BM_ERR_NOMEM;
            else e.cut = cuts;
        }
        if (rc == BM_OK) {
            if (h->before_n > h->before)
                memcpy(&e.cut[h->before], h->tail, (h->before_n - h->before) * sizeof e.cut[0]);
            e.n = h->before_n;
            e.applied = h->before;
        }
    }
    if (rc == BM_OK) rc = bm_edits_save(dir, &e);
    if (rc == BM_OK) cuts_changed_locked(a, entry->take, &e);
    bm_edits_free(&e);
    return rc;
}

int bm_app_take_cut(bm_app *a, uint32_t number, bm_frames_t from, bm_frames_t to,
                    const uint32_t *track_ids, uint32_t n)
{
    return take_edit(a, number, EDIT_CUT, (bm_span){ from, to }, track_ids, n);
}

int bm_app_take_undo(bm_app *a, uint32_t number)
{
    return take_edit(a, number, EDIT_UNDO, (bm_span){ 0, 0 }, NULL, 0);
}

int bm_app_take_redo(bm_app *a, uint32_t number)
{
    return take_edit(a, number, EDIT_REDO, (bm_span){ 0, 0 }, NULL, 0);
}

int bm_app_set_automation_replay(bm_app *a, bool on)
{
    bm_mutex_lock(a->lock);
    if (a->automation_replay != on) {
        a->automation_replay = on;   /* from the next play or seek */
        emit_type_locked(a, BM_APP_EVT_TRANSPORT);
    }
    bm_mutex_unlock(a->lock);
    return BM_OK;
}

/* MIDI controllers move the mixer unless AUTOMATION is off while LIVE. */
static void midi_gate_locked(bm_app *a)
{
    const bool off = !a->automation_replay && a->tp.take == 0 &&
                     bm_tp_shown(&a->tp) == BM_TRANSPORT_STOPPED;
    atomic_store_explicit(&a->midi_off, off, memory_order_relaxed);
}

static bool lane_is(const bm_lane *l, uint8_t kind, uint32_t id, uint8_t param, uint32_t bus_id)
{
    return l->strip_kind == kind && l->strip_id == id && l->param == param && l->bus_id == bus_id;
}

/* A mute or unmute is heard at once while a take plays with its automation;
 * otherwise the next play has it (edits_to_engine_locked). */
static void lane_now_locked(bm_app *a, const bm_lane *l, bool muted)
{
    if (!a->running || !a->mix_played || bm_tp_idle(&a->tp)) return;
    bm_mutex_lock(a->vlock);
    push_lane_v(a, l, muted);
    bm_mutex_unlock(a->vlock);
}

int bm_app_lane_mute(bm_app *a, bm_strip_kind kind, uint32_t strip_id, bm_param param,
                     uint32_t bus_id, bool muted)
{
    bm_mutex_lock(a->lock);
    uint32_t index;
    uint16_t slot;
    uint8_t send;
    int rc = locate_strip(a, kind, strip_id, &index, &slot);
    if (rc == BM_OK && (!bm_param_is_automatable(param) || !bm_param_applies(kind, param)))
        rc = BM_ERR_INVALID;
    if (rc == BM_OK) rc = locate_send(a, param, bus_id, &send);
    if (kind == BM_STRIP_MASTER) strip_id = 0;
    if (param != BM_PARAM_SEND) bus_id = 0;
    if (rc == BM_OK) {
        const bm_lane l = { (uint8_t)kind, (uint8_t)param, strip_id, bus_id };
        uint32_t i = 0;
        while (i < a->lane_muted_n && !lane_is(&a->lane_muted[i], l.strip_kind, strip_id, l.param, bus_id)) i++;
        const bool was = i < a->lane_muted_n;
        if (muted && !was) {
            if (a->lane_muted_n >= BM_LANES_MAX) {
                rc = BM_ERR_FULL;
            } else {
                a->lane_muted[a->lane_muted_n++] = l;
                a->lane_rev++;
                lane_now_locked(a, &l, true);
                emit_type_locked(a, BM_APP_EVT_TRANSPORT);
            }
        } else if (!muted && was) {
            a->lane_muted[i] = a->lane_muted[--a->lane_muted_n];
            a->lane_rev++;
            lane_now_locked(a, &l, false);
            emit_type_locked(a, BM_APP_EVT_TRANSPORT);
        }
    }
    bm_mutex_unlock(a->lock);
    return rc;
}

int bm_app_set_loop(bm_app *a, bool on, bm_frames_t start, bm_frames_t end)
{
    bm_mutex_lock(a->lock);
    drain_engine_events_locked(a);
    const bm_frames_t ls = start == BM_FRAME_NOW ? a->loop_start : start;
    const bm_frames_t le = end == BM_FRAME_NOW ? a->loop_end : end;
    uint32_t rate = engine_rate_locked(a);
    if (rate == 0) rate = 48000;
    int rc = BM_OK;
    /* Off, a loop may be anything that was there; on, it has to be one. */
    if ((start != BM_FRAME_NOW || end != BM_FRAME_NOW || on) &&
        (le <= ls || le - ls < rate / 1000u * BM_LOOP_MIN_MS))
        rc = BM_ERR_INVALID;
    if (rc == BM_OK && (on != a->loop_on || ls != a->loop_start || le != a->loop_end)) {
        a->loop_on = on;
        a->loop_start = ls;
        a->loop_end = le;
        /* A play that loops, or would loop from where it is now, goes on
         * from there with the new loop: the reader has read ahead with the
         * old one.  (A seek: 10 ms out, 10 ms in.) */
        if (a->running && a->playback && a->tp.take &&
            bm_tp_shown(&a->tp) == BM_TRANSPORT_PLAYING) {
            const bm_frames_t frame = play_position_locked(a);
            bm_frames_t ns = 0, ne = 0;
            if (a->open_take == a->tp.take)
                bm_playback_set_loop(a->playback, on ? ls : 0, on ? le : 0, &ns, &ne);
            const bool was = a->play_loop_end > a->play_loop_start && a->tp.frame < a->play_loop_end;
            const bool will = ne > ns && frame < ne;
            if ((was || will) && !(was && will && ns == a->play_loop_start && ne == a->play_loop_end))
                seek_locked(a, a->tp.take, frame);
        }
        emit_type_locked(a, BM_APP_EVT_TRANSPORT);
    }
    bm_mutex_unlock(a->lock);
    return rc;
}

static void lanes_unmute_locked(bm_app *a)
{
    if (a->lane_muted_n == 0) return;
    for (uint32_t i = 0; i < a->lane_muted_n; i++) lane_now_locked(a, &a->lane_muted[i], false);
    a->lane_muted_n = 0;
    a->lane_rev++;
    emit_type_locked(a, BM_APP_EVT_TRANSPORT);
}

int bm_app_lanes_unmute(bm_app *a)
{
    bm_mutex_lock(a->lock);
    lanes_unmute_locked(a);
    bm_mutex_unlock(a->lock);
    return BM_OK;
}

/* The muted lanes whose strips are there (a removed strip's stay muted
 * until the session goes, but are of no interest). */
static uint32_t lanes_count_locked(const bm_app *a, bm_lane *out, int max)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < a->lane_muted_n; i++) {
        const bm_lane *l = &a->lane_muted[i];
        uint32_t index;
        uint16_t slot;
        uint8_t send;
        if (locate_strip(a, (bm_strip_kind)l->strip_kind, l->strip_id, &index, &slot) != BM_OK ||
            locate_send(a, (bm_param)l->param, l->bus_id, &send) != BM_OK)
            continue;
        if (out && (int)n < max) out[n] = *l;
        n++;
    }
    return n;
}

int bm_app_get_muted_lanes(bm_app *a, bm_lane *out, int max)
{
    bm_mutex_lock(a->lock);
    const uint32_t n = lanes_count_locked(a, out, max);
    bm_mutex_unlock(a->lock);
    return (int)(max < 0 ? 0 : n < (uint32_t)max ? n : (uint32_t)max);
}

void bm_app_get_take_mix(bm_app *a, bm_take_values *out)
{
    bm_mutex_lock(a->lock);
    mix_follow_locked(a);
    const bm_model *m = &a->model;
    out->take = a->mix_dir[0] ? a->tp.take : 0;
    out->n = 0;
    /* tracks, then buses, then the master */
    for (uint32_t i = 0; out->take && i < m->n_tracks + m->n_buses + 1; i++) {
        const uint32_t b = i - m->n_tracks;        /* from the first bus on */
        const uint8_t kind = i < m->n_tracks ? BM_STRIP_TRACK
                             : b < m->n_buses ? BM_STRIP_BUS : BM_STRIP_MASTER;
        const uint32_t id = kind == BM_STRIP_TRACK ? m->tracks[i].id
                            : kind == BM_STRIP_BUS ? m->buses[b].id : 0;
        const uint16_t slot = kind == BM_STRIP_TRACK ? m->tracks[i].slot
                              : kind == BM_STRIP_BUS ? m->buses[b].slot : 0;
        for (uint8_t p = 0; p < BM_PARAM_COUNT_; p++) {
            if (!bm_param_is_automatable((bm_param)p) ||
                !bm_param_applies((bm_strip_kind)kind, (bm_param)p))
                continue;
            const uint32_t sends = p == BM_PARAM_SEND ? m->n_buses : 1;
            for (uint32_t s = 0; s < sends && out->n < BM_TAKE_VALUES_MAX; s++) {
                bm_take_value *v = &out->v[out->n];
                v->strip_kind = kind;
                v->param = p;
                v->strip_id = id;
                v->bus_id = p == BM_PARAM_SEND ? m->buses[s].id : 0;
                v->source = (uint8_t)mix_value_locked(
                    a, kind, slot, id, p, p == BM_PARAM_SEND ? (uint8_t)m->buses[s].slot : 0,
                    v->bus_id, &v->value);
                if (v->source != BM_TAKE_NONE) out->n++;
            }
        }
    }
    bm_mutex_unlock(a->lock);
}

/* Whether the take's mix can be edited, and which parameter is meant. */
static int edit_target_locked(bm_app *a, bm_strip_kind kind, uint32_t strip_id, bm_param param,
                              uint32_t bus_id, uint16_t *slot, uint8_t *send, uint32_t instance)
{
    uint32_t index;
    drain_engine_events_locked(a);
    if (instance && instance != take_instance_locked(a)) return BM_ERR_STALE_TARGET;
    if (clone_busy_locked(a, false)) return BM_ERR_BUSY;
    if (bm_tp_shown(&a->tp) == BM_TRANSPORT_RECORDING) return BM_ERR_STATE;
    mix_follow_locked(a);
    if (a->mix_dir[0] == '\0') return BM_ERR_NOT_FOUND;
    const int rc = locate_strip(a, kind, strip_id, &index, slot);
    if (rc != BM_OK) return rc;
    if (!bm_param_is_automatable(param) || !bm_param_applies(kind, param)) return BM_ERR_INVALID;
    return locate_send(a, param, bus_id, send);
}

/* Resolve the physical take behind the selected mix cache. */
static int selected_mix_identity_locked(bm_app *a, take_identity *id)
{
    if (!a->mix_dir[0]) return BM_ERR_NOT_FOUND;
    const int rc = read_take_identity(a->mix_dir, id);
    if (rc != BM_OK) return rc;
    return same_take_identity(id, &a->mix_identity) ? BM_OK : BM_ERR_NOT_FOUND;
}

static int take_param_edit(bm_app *a, bm_strip_kind kind, uint32_t strip_id, bm_param param,
                           uint32_t bus_id, float value, uint32_t client, const char *gesture,
                           bool present, uint32_t instance)
{
    bm_mutex_lock(a->lock);
    take_learned_locked(a);
    /* Both are set whenever the target is found; GCC cannot see that. */
    uint16_t slot = 0;
    uint8_t send = 0;
    int rc = edit_target_locked(a, kind, strip_id, param, bus_id, &slot, &send, instance);
    if (kind == BM_STRIP_MASTER) strip_id = 0;
    if (param != BM_PARAM_SEND) bus_id = 0;
    const float v = present ? bm_param_clamp(param, value) : 0.0f;
    history_edit h = { .take = a->tp.take, .kind = kind, .strip = strip_id, .param = param,
                       .bus = bus_id, .after = v, .after_present = present,
                       .client = client, .origin = BM_ORIGIN_UI };
    if (rc == BM_OK) rc = selected_mix_identity_locked(a, &h.take_id);
    if (rc == BM_OK) {
        const bm_mix_edit *e = bm_take_mix_find(&a->mix, (uint8_t)kind, strip_id, (uint8_t)param, bus_id);
        h.before_present = e != NULL;
        h.before = e ? e->value : 0.0f;
        if (!present && !e) rc = BM_ERR_NOT_FOUND;
        else if (present && !e && a->mix.n >= BM_TAKE_MIX_MAX) rc = BM_ERR_FULL;
        else if (present != h.before_present || v != h.before) {
            const bm_mix_edit now = { (uint8_t)kind, (uint8_t)param, strip_id, bus_id, v };
            bm_mutex_lock(a->vlock);
            rc = push_take_edits_now_v(a, &now, 1, present);
            if (rc == BM_OK) {
                /* The target, clamped value and cache capacity were checked above. */
                if (present) (void)bm_take_mix_set(&a->mix, now.strip_kind, strip_id, now.param, bus_id, v);
                else (void)bm_take_mix_unset(&a->mix, now.strip_kind, strip_id, now.param, bus_id);
                history_scalar_v(a, h, continuous_param(param) ? gesture : NULL, false);
            }
            bm_mutex_unlock(a->vlock);
            if (rc == BM_OK) {
                mix_changed_locked(a);
                emit_take_param_locked(a, (uint8_t)kind, slot, strip_id, (uint8_t)param, send, bus_id,
                                       client);
            }
        }
    }
    bm_mutex_unlock(a->lock);
    return rc;
}

int bm_app_take_set_param_bound(bm_app *a, bm_strip_kind kind, uint32_t strip_id, bm_param param,
                                uint32_t bus_id, float value, uint32_t client, const char *gesture,
                                uint32_t instance)
{
    if (gesture && strlen(gesture) > BM_APP_GESTURE_MAX) return BM_ERR_INVALID;
    return take_param_edit(a, kind, strip_id, param, bus_id, value, client, gesture, true, instance);
}

int bm_app_take_set_param_edit(bm_app *a, bm_strip_kind kind, uint32_t strip_id, bm_param param,
                               uint32_t bus_id, float value, uint32_t client, const char *gesture)
{
    return bm_app_take_set_param_bound(a, kind, strip_id, param, bus_id, value, client, gesture, 0);
}

int bm_app_take_set_param(bm_app *a, bm_strip_kind kind, uint32_t strip_id, bm_param param,
                          uint32_t bus_id, float value, uint32_t client)
{
    return bm_app_take_set_param_edit(a, kind, strip_id, param, bus_id, value, client, NULL);
}

int bm_app_take_reset_param(bm_app *a, bm_strip_kind kind, uint32_t strip_id, bm_param param,
                            uint32_t bus_id)
{
    return take_param_edit(a, kind, strip_id, param, bus_id, 0.0f, 0, NULL, false, 0);
}

int bm_app_take_reset(bm_app *a)
{
    bm_mutex_lock(a->lock);
    drain_engine_events_locked(a);
    take_learned_locked(a);
    mix_follow_locked(a);
    history_edit h = { .take = a->tp.take };
    int rc = BM_OK;
    if (clone_busy_locked(a, false)) rc = BM_ERR_BUSY;
    else if (bm_tp_shown(&a->tp) == BM_TRANSPORT_RECORDING) rc = BM_ERR_STATE;
    else if ((rc = selected_mix_identity_locked(a, &h.take_id)) == BM_OK && a->mix.n) {
        h.reset = malloc(sizeof *h.reset);
        if (!h.reset) rc = BM_ERR_NOMEM;
        else {
            *h.reset = a->mix;
            bm_mutex_lock(a->vlock);
            rc = push_take_edits_now_v(a, h.reset->edit, h.reset->n, false);
            if (rc == BM_OK) {
                a->mix.n = 0;
                history_append_v(a, h);
            }
            bm_mutex_unlock(a->vlock);
            if (rc == BM_OK) {
                mix_changed_locked(a);
                emit_type_locked(a, BM_APP_EVT_TAKE_MIX);
            } else free(h.reset);
        }
    }
    bm_mutex_unlock(a->lock);
    return rc;
}

/* Read/write the original take even when the user selected a different one.
 * For the selected take use its pending in-memory overrides, and publish only
 * once the atomic save succeeds. Transport is idle during history replay. */
static int restore_take_mix_locked(bm_app *a, const history_edit *h, const char *dir, bool redo)
{
    const bool selected = strcmp(dir, a->mix_dir) == 0;
    if (selected && !same_take_identity(&a->mix_identity, &h->take_id)) return BM_ERR_STATE;
    bm_take_mix *work = malloc(sizeof *work);
    if (!work) return BM_ERR_NOMEM;
    int rc = BM_OK;
    if (selected) *work = a->mix;
    else rc = bm_take_mix_load(dir, work);
    if (rc == BM_OK && h->reset) {
        if (redo) work->n = 0;
        else *work = *h->reset;
    } else if (rc == BM_OK) {
        const bool present = redo ? h->after_present : h->before_present;
        if (present)
            rc = bm_take_mix_set(work, (uint8_t)h->kind, h->strip, (uint8_t)h->param,
                                 h->bus, redo ? h->after : h->before);
        else (void)bm_take_mix_unset(work, (uint8_t)h->kind, h->strip, (uint8_t)h->param, h->bus);
    }
    if (rc == BM_OK) rc = bm_take_mix_save(dir, work);
    if (rc == BM_OK && selected) {
        a->mix = *work;
        a->mix_unsaved = false;
        emit_type_locked(a, BM_APP_EVT_TAKE_MIX);
    }
    free(work);
    return rc;
}

/* ------------------------------------------------------------------------
 * Sessions
 * --------------------------------------------------------------------- */

void bm_app_get_sessions_root(bm_app *a, char *out, size_t outlen)
{
    if (!out || outlen == 0) return;
    bm_mutex_lock(a->vlock);
    bm_strlcpy(out, a->sessions_root, outlen);
    bm_mutex_unlock(a->vlock);
}

int bm_app_set_sessions_root(bm_app *a, const char *dir)
{
    char root[BM_PATH_LEN];
    if (!dir || dir[0] != '/' || !bm_strlcpy(root, dir, sizeof root)) return BM_ERR_INVALID;
    for (size_t n = strlen(root); n > 1 && root[n - 1] == '/'; n--) root[n - 1] = '\0';
    for (const char *p = root; *p; p++)
        if ((unsigned char)*p < 0x20) return BM_ERR_INVALID;   /* one line in root_file */
    bm_fs_info info;
    int rc = bm_fs_stat(root, &info);
    if (rc != BM_OK) return rc;
    if (!info.is_dir) return BM_ERR_INVALID;

    bm_mutex_lock(a->lock);
    bm_mutex_lock(a->vlock);
    bm_strlcpy(a->sessions_root, root, sizeof a->sessions_root);
    a->model.revision++;   /* every `state` has a revision of its own */
    bm_mutex_unlock(a->vlock);
    if (a->root_file[0]) {
        char parent[BM_PATH_LEN], line[BM_PATH_LEN + 1];
        bm_strlcpy(parent, a->root_file, sizeof parent);
        char *slash = strrchr(parent, '/');
        if (slash && slash != parent) *slash = '\0';
        const int n = snprintf(line, sizeof line, "%s\n", root);
        int wrc = slash && slash != parent ? bm_fs_mkdir_p(parent) : BM_OK;
        if (wrc == BM_OK) wrc = bm_fs_write_atomic(a->root_file, line, (size_t)n);
        if (wrc != BM_OK)
            notice_locked(a, BM_LOG_WARN, "The sessions folder could not be remembered in %s (%s); "
                          "it is back to the old one when the daemon starts again",
                          a->root_file, bm_strerror(wrc));
    }
    emit_type_locked(a, BM_APP_EVT_STATE);
    bm_mutex_unlock(a->lock);
    return BM_OK;
}

static void session_name_from_dir(const char *dir, char *name, size_t namelen)
{
    size_t len = strlen(dir);
    while (len > 1 && dir[len - 1] == '/') len--;
    size_t start = len;
    while (start > 0 && dir[start - 1] != '/') start--;
    snprintf(name, namelen, "%.*s", (int)(len - start), dir + start);
    /* A name that was cut is cut between two characters, not inside one
     * (UTF-8: bytes 10xxxxxx continue a character, 11xxxxxx begins one of
     * several bytes). */
    size_t n = strlen(name);
    if (n < len - start) {
        size_t lead = n;
        while (lead > 0 && ((unsigned char)name[lead - 1] & 0xC0) == 0x80) lead--;
        if (lead > 0 && ((unsigned char)name[lead - 1] & 0xC0) == 0xC0) {
            const unsigned char b = (unsigned char)name[lead - 1];
            const size_t want = b >= 0xF0 ? 4 : b >= 0xE0 ? 3 : 2;
            if (n - (lead - 1) < want) name[lead - 1] = '\0';
        }
    }
}

void bm_app_session_history(bm_app *a, bool *undo, bool *redo)
{
    bm_mutex_lock(a->vlock);
    const unsigned flags = history_flags_v(a);
    bm_mutex_unlock(a->vlock);
    *undo = (flags & 1u) != 0;
    *redo = (flags & 2u) != 0;
}

/* An occupant restored to a slot (including after a move, undo or reopen)
 * starts a fresh lifetime. Keep tokens when a snapshot only restores values. */
static void refresh_insert_instances(bm_app *a, const bm_model *previous)
{
    bm_model *m = &a->model;
    for (bm_strip_kind k = BM_STRIP_TRACK; k <= BM_STRIP_MASTER; k++) {
        const uint32_t n = k == BM_STRIP_TRACK ? m->n_tracks : k == BM_STRIP_BUS ? m->n_buses : 1;
        for (uint32_t i = 0; i < n; i++) {
            const int old = !previous ? -1 : k == BM_STRIP_TRACK ? bm_model_find_track(previous, m->tracks[i].id) :
                            k == BM_STRIP_BUS ? bm_model_find_bus(previous, m->buses[i].id) : 0;
            for (uint32_t slot = 0; slot < BM_MAX_INSERTS; slot++) {
                const bm_fx_slot_model *s = bm_model_insert_at(m, k, i, slot);
                if (!s) continue;
                const bm_fx_slot_model *p = old < 0 ? NULL : bm_model_insert_at(previous, k, (uint32_t)old, slot);
                if (p && p->instance == s->instance) continue;
                bm_fx_slot_model next = *s;
                next.instance = next_instance(&a->insert_instance);
                (void)bm_model_insert_store(m, k, i, slot, &next);
            }
        }
    }
}

/* Apply a mixer snapshot without touching the selected take or rewinding IDs.
 * Both locks are held, transport is idle. The audio queue must accept the
 * entire restore or the model and history remain where they were. */
static int restore_mixer_v(bm_app *a, bm_model *saved, bool undo)
{
    bm_model *current = malloc(sizeof *current);   /* too large for a thread's stack */
    if (!current) return BM_ERR_NOMEM;
    *current = a->model;
    a->model = *saved;
    a->model.settings = current->settings;
    a->model.revision = current->revision + 1;
    a->model.next_id = current->next_id;
    /* The model's source follows NOW, not where the edit was first made. */
    for (uint32_t i = 0; undo && i < a->model.n_tracks; i++)
        a->model.tracks[i].source = a->tp.take ? BM_SOURCE_TAKE : BM_SOURCE_LIVE;

    if (a->rt_open) {
        if (!a->group) {
            a->model = *current;
            free(current);
            return BM_ERR_NOMEM;
        }
        /* The insert effects the restored strips need.  Made under vlock:
         * an undo is rare and the moves of a controller may wait for it. */
        fx_plan_locked(a, &a->model, 0, FX_SLOTS, 0);
        group_begin_v(a);
        for (uint32_t i = 0; i < current->n_tracks; i++) {
            const uint16_t slot = current->tracks[i].slot;
            if (bm_model_find_track_slot(&a->model, slot) < 0) sync_track_gone_v(a, slot);
        }
        for (uint32_t i = 0; i < current->n_buses; i++) {
            const uint16_t slot = current->buses[i].slot;
            if (bm_model_find_bus_slot(&a->model, slot) < 0) sync_bus_v(a, slot, NULL);
        }
        sync_all_v(a);
        fx_push_v(a, &a->model);
        keys_push_v(a, &a->model);
        a->grouping = false;
        bm_ctlq *q = bm_engine_ctl_queue(a->engine);
        for (int i = 0; i < 500 && bm_ctlq_capacity(q) - bm_ctlq_count(q) < a->group_n; i++)
            bm_sleep_ns(1000 * 1000);
        const bool ok = a->group_n <= GROUP_MAX && bm_ctlq_push_n(q, a->group, a->group_n);
        a->group_n = 0;
        if (!ok) {
            fx_discard_locked(a);
            a->model = *current;
            free(current);
            return BM_ERR_FULL;
        }
        fx_commit_locked(a, &a->model);
    }
    refresh_insert_instances(a, current);
    *saved = *current;
    const uint32_t maps = current->n_mappings;
    free(current);
    strips_changed_locked(a);
    a->mix_layout_dirty = a->tp.take != 0;
    mappings_changed_locked(a, maps);
    if (maps == a->model.n_mappings) emit_type_locked(a, BM_APP_EVT_MIDI);
    emit_type_locked(a, BM_APP_EVT_STATE);
    return BM_OK;
}

/* Rotate occupied positions only: sparse slot addresses outside this move
 * never change. Use the same all-or-nothing idle mixer transaction as Undo. */
int bm_app_insert_move(bm_app *a, bm_strip_kind kind, uint32_t strip_id, uint32_t from, uint32_t to)
{
    bm_mutex_lock(a->lock);
    drain_engine_events_locked(a);
    take_learned_locked(a);
    bm_mutex_lock(a->vlock);
    uint32_t index;
    uint16_t rt_slot;
    uint8_t channels;
    int rc = insert_locate(a, kind, strip_id, from, &index, &rt_slot, &channels);
    if (rc == BM_OK && (!bm_tp_idle(&a->tp) || a->session_changing)) rc = BM_ERR_STATE;
    if (rc == BM_OK && (to >= BM_MAX_INSERTS || !bm_model_insert_at(&a->model, kind, index, from) ||
                         !bm_model_insert_at(&a->model, kind, index, to))) rc = BM_ERR_INVALID;
    if (rc == BM_OK && from != to) {
        bm_model *next = malloc(sizeof *next);
        if (!next) rc = BM_ERR_NOMEM;
        else {
            *next = a->model;
            uint32_t dst = from;
            for (int i = (int)from; i != (int)to;) {
                i += from < to ? 1 : -1;
                const bm_fx_slot_model *s = bm_model_insert_at(&a->model, kind, index, (uint32_t)i);
                if (!s) continue;
                bm_model_insert_store(next, kind, index, dst, s);
                dst = (uint32_t)i;
            }
            bm_model_insert_store(next, kind, index, to, bm_model_insert_at(&a->model, kind, index, from));
            rc = restore_mixer_v(a, next, false);  /* success: next now holds the old model */
            if (rc == BM_OK) history_mixer_v(a, next);
            else free(next);
        }
    }
    bm_mutex_unlock(a->vlock);
    bm_mutex_unlock(a->lock);
    return rc;
}

static void pause_session_midi_locked(bm_app *a, bool pause)
{
    bm_mutex_lock(a->vlock);
    a->session_changing = pause;
    bm_mutex_unlock(a->vlock);
    /* Accept a catch already delivered by the MIDI thread, but none after
     * this cutoff. The caught mapping belongs to the session being saved. */
    if (pause) collect_learned_locked(a, true);
}

int bm_app_session_step(bm_app *a, bool redo)
{
    bm_mutex_lock(a->lock);
    drain_engine_events_locked(a);
    take_learned_locked(a);
    bm_mutex_lock(a->vlock);
    int rc = BM_ERR_STATE;
    if (bm_tp_idle(&a->tp) && (redo ? a->history_pos < a->history_len : a->history_pos > 0)) {
        history_edit *e = history_at_v(a, redo ? a->history_pos : a->history_pos - 1);
        bool stale_take = false;
        if (e->take) {
            if (clone_busy_locked(a, false)) rc = BM_ERR_BUSY;
            else {
                /* Keep MIDI edits from changing the cursor mid-replay. Disk
                 * I/O is never under vlock or on the audio thread. */
                a->session_changing = true;
                bm_mutex_unlock(a->vlock);
                mix_follow_locked(a);
                char dir[BM_PATH_LEN];
                take_identity id;
                rc = take_dir_locked(a, e->take, dir, sizeof dir) ? read_take_identity(dir, &id)
                                                                 : BM_ERR_NOT_FOUND;
                if (rc == BM_OK && !same_take_identity(&e->take_id, &id)) rc = BM_ERR_NOT_FOUND;
                stale_take = rc == BM_ERR_NOT_FOUND;
                if (rc == BM_OK) rc = e->cut ? restore_cuts_locked(a, e, dir, redo)
                                             : restore_take_mix_locked(a, e, dir, redo);
                bm_mutex_lock(a->vlock);
                a->session_changing = false;
            }
        } else if (e->mixer) rc = restore_mixer_v(a, e->mixer, true);
        else if (e->settings) {
            const bm_settings old = a->model.settings;
            a->session_changing = true;
            bm_mutex_unlock(a->vlock);
            rc = apply_settings_locked(a, e->settings);
            bm_mutex_lock(a->vlock);
            a->session_changing = false;
            if (rc == BM_OK) *e->settings = old;
        } else if (e->fx) {
            rc = e->gesture[0] ? restore_insert_gesture_v(a, e, redo)
                               : insert_param_v(a, e->kind, e->strip, e->fx - 1u, e->fx_param,
                                                redo ? e->after : e->before, false, 0, NULL, false);
            if (rc == BM_OK) emit_type_locked(a, BM_APP_EVT_STATE);
        } else {
            rc = set_param_v(a, e->kind, e->strip, e->param, e->bus,
                             redo ? e->after : e->before, BM_ORIGIN_INTERNAL, 0, 0, NULL);
        }
        if (rc == BM_OK) {
            if (redo) a->history_pos++; else a->history_pos--;
            e->moved_ns = 0;
            if (a->history_pos) history_at_v(a, a->history_pos - 1)->moved_ns = 0;
            if (!e->take) session_dirty_v(a);
        } else if (stale_take) {
            const take_identity stale = e->take_id;
            history_forget_take_v(a, e->take, &stale);
        }
    }
    bm_mutex_unlock(a->vlock);
    bm_mutex_unlock(a->lock);
    return rc;
}

int bm_app_session_new(bm_app *a, const char *dir, uint32_t sample_rate, uint8_t bit_depth)
{
    if (!dir || !*dir) return BM_ERR_INVALID;
    if (bit_depth != 0 && bit_depth != 16 && bit_depth != 24) return BM_ERR_INVALID;

    bm_mutex_lock(a->lock);
    drain_engine_events_locked(a);
    int rc = BM_OK;
    char full[BM_PATH_LEN];
    if (clone_busy_locked(a, false)) rc = BM_ERR_BUSY;
    else if (!bm_tp_idle(&a->tp)) rc = BM_ERR_STATE;
    else if (dir[0] == '/') rc = bm_strlcpy(full, dir, sizeof full) ? BM_OK : BM_ERR_INVALID;
    else if (strchr(dir, '/')) rc = BM_ERR_INVALID;   /* a bare name or absolute */
    else rc = bm_path_join(full, sizeof full, a->sessions_root, dir) ? BM_OK : BM_ERR_INVALID;

    if (rc == BM_OK) {
        pause_session_midi_locked(a, true);
        rc = autosave_locked(a, "before creating a new session");
    }
    bm_model *nextp = rc == BM_OK ? malloc(sizeof *nextp) : NULL;   /* not on the stack */
    if (rc == BM_OK && !nextp) rc = BM_ERR_NOMEM;
    if (rc == BM_OK) {
        bm_model *const next = nextp;
        copy_model_locked(a, next);
        if (sample_rate) next->settings.sample_rate = sample_rate;
        if (bit_depth) next->settings.bit_depth = bit_depth;
        bm_strlcpy(next->session_dir, full, sizeof next->session_dir);
        session_name_from_dir(full, next->session_name, sizeof next->session_name);
        model_disk_sources(next);

        rc = bm_session_create(full, next);
        if (rc == BM_OK) {
            const bool restart = a->running &&
                                 next->settings.sample_rate != a->model.settings.sample_rate;
            if (restart) engine_stop_locked(a);
            mix_forget_locked(a);
            lanes_unmute_locked(a);
            /* The previous session's take must not stay open for Play. */
            if (a->playback) bm_playback_close(a->playback);
            bm_mutex_lock(a->vlock);
            history_reset_v(a);
            a->model.settings = next->settings;
            bm_strlcpy(a->model.session_dir, next->session_dir, sizeof a->model.session_dir);
            bm_strlcpy(a->model.session_name, next->session_name, sizeof a->model.session_name);
            a->model.revision++;
            bm_mutex_unlock(a->vlock);
            a->open_take = 0;
            tp_reset_locked(a);
            if (restart) {
                int started = engine_start_locked(a);
                if (started != BM_OK)
                    notice_locked(a, BM_LOG_ERROR, "Audio engine stopped: %s",
                                  bm_strerror(started));
            }
            timeline_rebuild_locked(a);
            sources_follow_locked(a);
            emit_type_locked(a, BM_APP_EVT_STATE);
            emit_type_locked(a, BM_APP_EVT_TAKES);
        }
    }
    pause_session_midi_locked(a, false);
    bm_mutex_unlock(a->lock);
    free(nextp);
    return rc;
}

int bm_app_session_open(bm_app *a, const char *dir)
{
    if (!dir || !*dir) return BM_ERR_INVALID;

    /* Too large for the stack of a server thread. */
    bm_model *loaded = malloc(sizeof *loaded);
    if (!loaded) return BM_ERR_NOMEM;

    bm_mutex_lock(a->lock);
    drain_engine_events_locked(a);
    int rc = BM_OK;
    if (clone_busy_locked(a, false)) {
        rc = BM_ERR_BUSY;
    } else if (!bm_tp_idle(&a->tp)) {
        rc = BM_ERR_STATE;
    } else {
        pause_session_midi_locked(a, true);
        rc = autosave_locked(a, "before opening a session");
    }
    if (rc == BM_OK) {
        /* Orchestration, "Open session": repair first, then read. */
        bm_recover_report rep;
        int rrc = bm_recover_session(dir, &rep);
        if (rrc == BM_OK && rep.takes_repaired)
            notice_locked(a, BM_LOG_WARN, "Repaired %u unfinished take(s) in this session",
                          (unsigned)rep.takes_repaired);
        else if (rrc != BM_OK && rrc != BM_ERR_NOT_IMPLEMENTED && rrc != BM_ERR_NOT_FOUND)
            notice_locked(a, BM_LOG_WARN, "Recovery pass failed: %s", bm_strerror(rrc));

        rc = bm_session_load(dir, loaded);
        if (rc == BM_OK) {
            if (a->running) engine_stop_locked(a);
            mix_forget_locked(a);
            lanes_unmute_locked(a);
            loaded->revision = a->model.revision + 1;
            if (a->playback) bm_playback_close(a->playback);
            a->open_take = 0;
            bm_mutex_lock(a->vlock);
            a->model = *loaded;
            refresh_insert_instances(a, NULL);
            history_reset_v(a);
            bm_mutex_unlock(a->vlock);
            sync_stopped_engine_state_locked(a);
            tp_reset_locked(a);
            if (a->midi) {
                bm_midi_control_set_mappings(a->midi, a->model.mappings, a->model.n_mappings);
                arm_learn_locked(a, NULL);              /* it was for the other session */
                bm_midi_control_learn(a->midi, NULL);
            }
            a->engine_enabled = true;
            int started = engine_start_locked(a);
            if (started != BM_OK)
                notice_locked(a, BM_LOG_ERROR, "Audio engine not started: %s",
                              bm_strerror(started));
            bm_session_trash_empty(dir);
            timeline_rebuild_locked(a);
            sources_follow_locked(a);
            emit_type_locked(a, BM_APP_EVT_STATE);
            emit_type_locked(a, BM_APP_EVT_MIDI);
            emit_type_locked(a, BM_APP_EVT_TAKES);
        }
    }
    pause_session_midi_locked(a, false);
    bm_mutex_unlock(a->lock);
    free(loaded);
    return rc;
}

int bm_app_session_save(bm_app *a)
{
    bm_mutex_lock(a->lock);
    const int rc = save_session_locked(a, true, false);
    bm_mutex_unlock(a->lock);
    return rc;
}

int bm_app_session_clone(bm_app *a, const char *name, bool include_takes)
{
    if (!name || !*name || strlen(name) > 200 || strchr(name, '/') ||
        !strcmp(name, ".") || !strcmp(name, "..")) return BM_ERR_INVALID;

    bm_mutex_lock(a->lock);
    drain_engine_events_locked(a);
    int rc = BM_OK;
    char dest[BM_PATH_LEN];
    if (clone_busy_locked(a, false)) rc = BM_ERR_BUSY;
    else if (!a->model.session_dir[0] || !bm_tp_idle(&a->tp)) rc = BM_ERR_STATE;
    else if (!bm_path_join(dest, sizeof dest, a->sessions_root, name)) rc = BM_ERR_INVALID;
    else {
        /* Return collisions to the dialog, without waiting for a worker. The
         * worker itself still creates the directory exclusively. */
        rc = bm_fs_lstat(dest, NULL);
        if (rc == BM_OK) rc = BM_ERR_EXISTS;
        else if (rc == BM_ERR_NOT_FOUND) rc = bm_fs_mkdir_p(a->sessions_root);
    }
    if (rc == BM_OK && include_takes && a->mix_unsaved) {
        rc = write_cached_mix_locked(a);
        if (rc == BM_OK) a->mix_unsaved = false;
    }
    clone_job *j = rc == BM_OK ? malloc(sizeof *j) : NULL;
    if (rc == BM_OK && !j) rc = BM_ERR_NOMEM;
    if (j) {
        take_learned_locked(a);
        copy_model_locked(a, &j->snapshot);
        model_disk_sources(&j->snapshot);
        session_name_from_dir(dest, j->snapshot.session_name, sizeof j->snapshot.session_name);
        if (!include_takes) {
            rc = bm_session_clone(a->sessions_root, name, j->snapshot.session_dir, &j->snapshot,
                                  false);
        } else {
            bm_strlcpy(j->root, a->sessions_root, sizeof j->root);
            bm_strlcpy(j->name, name, sizeof j->name);
            j->mid_thread = a->mid_thread;
            j->mid = a->mid_job;
            atomic_init(&j->done, false);
            a->clone_thread = bm_thread_create("bm-clone", BM_PRIO_NORMAL, clone_run, j);
            if (!a->clone_thread) rc = BM_ERR_NOMEM;
            else {
                a->mid_thread = NULL;
                a->mid_job = NULL;
                a->clone_job = j;
                j = NULL;                 /* owned by clone_busy_locked now */
            }
        }
        free(j);
    }
    bm_mutex_unlock(a->lock);
    return rc;
}

int bm_app_session_close(bm_app *a)
{
    /* Too large for the stack of a server thread. */
    bm_model *fresh = malloc(sizeof *fresh);
    if (!fresh) return BM_ERR_NOMEM;

    bm_mutex_lock(a->lock);
    drain_engine_events_locked(a);
    int rc = BM_OK;
    if (clone_busy_locked(a, false)) {
        rc = BM_ERR_BUSY;
    } else if (!bm_tp_idle(&a->tp)) {
        rc = BM_ERR_STATE;
    } else if (a->model.session_dir[0]) {
        pause_session_midi_locked(a, true);
        rc = autosave_locked(a, "before closing it");
    }
    if (rc == BM_OK && a->model.session_dir[0]) {
        /* The session's strips, bindings and audio cards go with it: no audio
         * card is selected when no session is open, while format settings stay
         * and the engine stays running. */
        bm_model_init(fresh);
        fresh->settings.sample_rate = a->model.settings.sample_rate;
        fresh->settings.bit_depth = a->model.settings.bit_depth;
        fresh->settings.block_frames = a->model.settings.block_frames;
        fresh->revision = a->model.revision + 1;
        const bool want_running = a->running || a->engine_enabled;
        if (a->running) engine_stop_locked(a);
        mix_forget_locked(a);
        lanes_unmute_locked(a);
        if (a->playback) bm_playback_close(a->playback);
        a->open_take = 0;
        bm_mutex_lock(a->vlock);
        a->model = *fresh;
        history_reset_v(a);
        bm_mutex_unlock(a->vlock);
        sync_stopped_engine_state_locked(a);
        tp_reset_locked(a);
        if (a->midi) {
            bm_midi_control_set_mappings(a->midi, a->model.mappings, a->model.n_mappings);
            arm_learn_locked(a, NULL);              /* it was for a strip of the session */
            bm_midi_control_learn(a->midi, NULL);
        }
        if (want_running) {
            int started = engine_start_locked(a);
            if (started != BM_OK)
                notice_locked(a, BM_LOG_ERROR, "Audio engine not started: %s",
                              bm_strerror(started));
        }
        timeline_rebuild_locked(a);
        sources_follow_locked(a);
        emit_type_locked(a, BM_APP_EVT_STATE);
        emit_type_locked(a, BM_APP_EVT_MIDI);
        emit_type_locked(a, BM_APP_EVT_TAKES);
    }
    pause_session_midi_locked(a, false);
    bm_mutex_unlock(a->lock);
    free(fresh);
    return rc;
}

/* ------------------------------------------------------------------------
 * MIDI mappings
 * --------------------------------------------------------------------- */

static int make_target_locked(const bm_app *a, bm_strip_kind kind, uint32_t strip_id,
                              bm_param param, uint32_t bus_id, bm_midi_mapping *out)
{
    uint32_t index;
    uint16_t slot;
    uint8_t send_slot;
    int rc = locate_strip(a, kind, strip_id, &index, &slot);
    if (rc == BM_OK && !bm_param_applies(kind, param)) rc = BM_ERR_INVALID;
    if (rc == BM_OK) rc = locate_send(a, param, bus_id, &send_slot);
    if (rc != BM_OK) return rc;

    memset(out, 0, sizeof *out);
    out->strip_kind = (uint8_t)kind;
    out->strip_id = kind == BM_STRIP_MASTER ? 0 : strip_id;
    out->param = (uint8_t)param;
    out->index = send_slot;
    return BM_OK;
}

int bm_app_midi_learn(bm_app *a, bm_strip_kind kind, uint32_t strip_id,
                      bm_param param, uint32_t bus_id)
{
    bm_mutex_lock(a->lock);
    bm_midi_mapping target;
    int rc = make_target_locked(a, kind, strip_id, param, bus_id, &target);
    if (rc == BM_OK && !midi_may_set(param)) rc = BM_ERR_INVALID;
    if (rc == BM_OK && !a->midi) rc = BM_ERR_UNSUPPORTED;
    if (rc == BM_OK) {
        arm_learn_locked(a, &target);
        rc = bm_midi_control_learn(a->midi, &target);
        if (rc != BM_OK) arm_learn_locked(a, NULL);
    }
    if (rc == BM_OK) emit_type_locked(a, BM_APP_EVT_MIDI);
    bm_mutex_unlock(a->lock);
    return rc;
}

int bm_app_midi_learn_cancel(bm_app *a)
{
    bm_mutex_lock(a->lock);
    arm_learn_locked(a, NULL);
    int rc = a->midi ? bm_midi_control_learn(a->midi, NULL) : BM_ERR_UNSUPPORTED;
    if (rc == BM_OK) emit_type_locked(a, BM_APP_EVT_MIDI);
    bm_mutex_unlock(a->lock);
    return rc;
}

bool bm_app_midi_learning(bm_app *a, bm_midi_mapping *target)
{
    bm_mutex_lock(a->lock);
    take_learned_locked(a);
    bool on = a->midi && bm_midi_control_learning(a->midi, target);
    bm_mutex_unlock(a->lock);
    return on;
}

int bm_app_midi_unmap(bm_app *a, bm_strip_kind kind, uint32_t strip_id,
                      bm_param param, uint32_t bus_id)
{
    bm_mutex_lock(a->lock);
    take_learned_locked(a);
    bm_midi_mapping target;
    int rc = make_target_locked(a, kind, strip_id, param, bus_id, &target);
    if (rc == BM_OK) {
        bm_mutex_lock(a->vlock);
        bm_model *snapshot = history_copy_v(a);
        if (!snapshot) {
            bm_mutex_unlock(a->vlock);
            bm_mutex_unlock(a->lock);
            return BM_ERR_NOMEM;
        }
        uint32_t before = a->model.n_mappings, w = 0;
        for (uint32_t r = 0; r < before; r++)
            if (!same_target(&a->model.mappings[r], &target))
                a->model.mappings[w++] = a->model.mappings[r];
        a->model.n_mappings = w;
        history_mixer_v(a, snapshot);
        bm_mutex_unlock(a->vlock);
        if (w == before) rc = BM_ERR_NOT_FOUND;
        else mappings_changed_locked(a, before);
    }
    bm_mutex_unlock(a->lock);
    return rc;
}

/* ------------------------------------------------------------------------
 * Events, meters, status
 * --------------------------------------------------------------------- */

int bm_app_poll(bm_app *a, bm_app_event *out, int max)
{
    bm_mutex_lock(a->lock);
    clone_busy_locked(a, false);
    drain_engine_events_locked(a);
    reconnect_devices_locked(a);
    mix_follow_locked(a);
    midi_gate_locked(a);            /* also after a change that told nobody */
    if (a->mix_unsaved && bm_time_ns() >= a->mix_save_ns) mix_save_locked(a);
    const int saved = save_session_locked(a, false, true);
    if (saved != BM_OK)
        notice_locked(a, BM_LOG_WARN, "The session could not be autosaved: %s (will retry)", bm_strerror(saved));

    int n = 0;
    bm_mutex_lock(a->evlock);
    if (a->ev_overflow && max > 0) {
        /* Events were lost: one "read everything again" replaces them and
         * every move that is still waiting; the others stay. */
        a->ev_overflow = false;
        uint32_t keep = 0;
        for (uint32_t i = 0; i < a->ev_count; i++) {
            const bm_app_event ev = a->evq[(a->ev_head + i) % APP_EVENT_QUEUE];
            if (ev.type == BM_APP_EVT_TAKE_PARAM)
                a->ev_lost |= 1u << BM_APP_EVT_TAKE_MIX;
            else if (ev.type != BM_APP_EVT_PARAM)
                a->evq[(a->ev_head + keep++) % APP_EVENT_QUEUE] = ev;
        }
        a->ev_count = keep;
        memset(&out[n], 0, sizeof out[n]);
        out[n++].type = BM_APP_EVT_STATE;
        /* The others have room of their own; should one of them have found
         * none all the same, it is made good here: each of these means
         * "ask for it again", and carries nothing that could be lost.  (A
         * notice that found no room is in the daemon's log.) */
        if (a->ev_lost & (1u << BM_APP_EVT_TAKE_PARAM)) a->ev_lost |= 1u << BM_APP_EVT_TAKE_MIX;
        static const bm_app_event_type again[] = { BM_APP_EVT_TRANSPORT, BM_APP_EVT_MIDI,
                                                   BM_APP_EVT_TAKES, BM_APP_EVT_DEVICES,
                                                   BM_APP_EVT_TAKE_MIX };
        for (size_t i = 0; i < BM_ARRAY_LEN(again) && n < max; i++) {
            if (!(a->ev_lost & (1u << again[i]))) continue;
            memset(&out[n], 0, sizeof out[n]);
            out[n++].type = again[i];
        }
        a->ev_lost = 0;
    }
    while (n < max && a->ev_count) {
        out[n++] = a->evq[a->ev_head];
        a->ev_head = (a->ev_head + 1) % APP_EVENT_QUEUE;
        a->ev_count--;
    }
    bm_mutex_unlock(a->evlock);
    bm_mutex_lock(a->vlock);
    unsigned flags = history_flags_v(a);
    if (flags != a->history_reported && n < max) {
        a->history_reported = flags;
        memset(&out[n], 0, sizeof out[n]);
        out[n++].type = BM_APP_EVT_SESSION_HISTORY;
    }
    bm_mutex_unlock(a->vlock);
    bm_mutex_unlock(a->lock);
    return n;
}

bool bm_app_watch_insert_meters(bm_app *a,
                               const bm_insert_meter_request req[BM_INSERT_METER_WATCHES],
                               bm_insert_meter_stream out[BM_INSERT_METER_WATCHES])
{
    bool synced = true;
    memset(out, 0, BM_INSERT_METER_WATCHES * sizeof *out);
    bm_mutex_lock(a->lock);
    bm_mutex_lock(a->vlock);
    if (a->rt_open) {
        bm_ctlq *q = bm_engine_ctl_queue(a->engine);
        for (uint32_t i = 0; i < BM_INSERT_METER_WATCHES; i++) {
            const bm_insert_meter_request *r = &req[i];
            uint32_t index = 0;
            uint16_t rt_slot = 0;
            uint8_t channels;
            const char *type = NULL;
            if (r->selection && insert_locate(a, r->kind, r->id, r->slot, &index,
                                              &rt_slot, &channels) == BM_OK) {
                const bm_fx_slot_model *slot = bm_model_insert_at(&a->model, r->kind, index, r->slot);
                const fx_live *live = fx_live_at(a, fx_index(r->kind, rt_slot, r->slot));
                if (slot && !slot->bypass && live && live->proc->vt->process_metered)
                    type = live->desc->type;
            }
            uint64_t cookie = a->insert_meter_watch[i].cookie;
            const bm_insert_meter_request *old = &a->insert_meter_watch[i].req;
            const bool changed = type ? !cookie || old->selection != r->selection ||
                old->kind != r->kind || old->id != r->id || old->slot != r->slot ||
                a->insert_meter_watch[i].rev != a->model.revision ||
                a->insert_meter_watch[i].epoch != a->insert_meter_epoch : cookie != 0;
            if (changed) {
                /* Metering is optional: no waits or drop-counter noise if
                 * the command queue is full. Retry on the next round. */
                if (bm_ctlq_count(q) >= bm_ctlq_capacity(q)) {
                    synced = false;
                    continue;
                }
                cookie = type ? ++a->insert_meter_cookie : 0;
                const bm_ctl_msg m = { .frame = BM_FRAME_NOW, .type = BM_CTL_INSERT_WATCH,
                    .strip_kind = (uint8_t)r->kind, .strip = rt_slot, .index = (uint8_t)r->slot,
                    .aux = i, .data.u64 = cookie };
                if (!bm_ctlq_push(q, &m)) {
                    synced = false;
                    continue;
                }
                a->insert_meter_watch[i].cookie = cookie;
                a->insert_meter_watch[i].req = *r;
                a->insert_meter_watch[i].rev = a->model.revision;
                a->insert_meter_watch[i].epoch = a->insert_meter_epoch;
            }
            out[i] = (bm_insert_meter_stream){ cookie, type, a->info.sample_rate };
        }
    }
    bm_mutex_unlock(a->vlock);
    bm_mutex_unlock(a->lock);
    return synced;
}

bool bm_app_read_meters(bm_app *a, bm_meter_snapshot *out)
{
    bm_mutex_lock(a->lock);
    bool got = a->engine && bm_engine_read_meters(a->engine, out);
    /* A snapshot from a play that is no longer the one wanted (the take it
     * was in may not even be the selected one any more) carries a position
     * that means nothing now: it is a snapshot of a stopped transport. */
    if (got && out->transport_state == BM_TRANSPORT_PLAYING &&
        (!bm_tp_engine_has_position(&a->tp) || out->frame <= a->play_since)) {
        out->transport_state = BM_TRANSPORT_STOPPED;
        out->transport_frame = 0;
    }
    bm_mutex_unlock(a->lock);
    return got;
}

float bm_app_stream_record_fill(bm_app *a)
{
    bm_recorder *r = a->recorder;       /* set before the stream starts, cleared after it ended */
    if (!r) return 0.0f;
    bm_recorder_stats st;
    bm_recorder_get_stats(r, &st);
    return st.active ? st.ring_fill : 0.0f;
}

void bm_app_get_status(bm_app *a, bm_status *out)
{
    memset(out, 0, sizeof *out);
    out->disk_seconds_left = -1.0;

    bm_mutex_lock(a->lock);
    out->engine_running = a->running;
    bm_strlcpy(out->backend, a->cfg.audio->vt->name, sizeof out->backend);
    out->sample_rate = a->running ? a->info.sample_rate : a->model.settings.sample_rate;
    out->block_frames = a->running ? a->info.block_frames : a->model.settings.block_frames;
    if (a->running) {
        bm_engine_get_stats(a->engine, &out->engine);
        bm_engine_reset_load_peak(a->engine);   /* "highest since the previous status" */
        if (a->idle_stream) {
            out->audio.frames = atomic_load_explicit(&a->idle_frames, memory_order_acquire);
            out->audio.realtime = false;
            out->audio.n_devices = 0;
        } else {
            a->cfg.audio->vt->get_stats(a->cfg.audio, &out->audio);
        }
        out->realtime = out->audio.realtime;
        bm_recorder_get_stats(a->recorder, &out->rec);
        bm_playback_get_stats(a->playback, &out->play);
        out->automation_dropped = bm_automation_dropped(a->automation);
        out->automation_fill = bm_automation_queue_fill(a->automation);
    }
    for (uint32_t i = 0; i < a->model.n_tracks; i++)
        if (a->model.tracks[i].rec_arm) out->armed_channels += a->model.tracks[i].channels;

    /* How long a take can still run: the recorder ends it when less than
     * its reserve is free, so that is what counts, not the last byte.
     * During a take the recorder says so itself (for the channels of that
     * take); before one, for the tracks that are armed now. */
    if (a->model.session_dir[0] == '\0') {
        /* no session: unknown */
    } else if (out->rec.active && out->rec.disk_known) {
        out->disk_known = true;
        out->disk_free_bytes = out->rec.disk_free_bytes;
        out->disk_seconds_left = out->rec.seconds_left;
    } else if (bm_recorder_time_left(a->model.session_dir, out->sample_rate,
                                     a->model.settings.bit_depth, out->armed_channels,
                                     &out->disk_free_bytes, &out->disk_seconds_left) == BM_OK) {
        out->disk_known = true;
    } else {
        out->disk_seconds_left = -1.0;
    }
    bm_mutex_unlock(a->lock);
}
