/*
 * capture.c - automation while recording: audio thread -> queue -> writer
 * thread -> automation.bmal (bm_automation.h; the file is described in
 * docs/SESSION_FORMAT.md, section 6).
 *
 * The audio thread never waits.  When the queue is full it notes the newest
 * value of the parameter in a table of its own instead and counts the
 * change as dropped; as soon as there is room again the noted values are
 * queued, stamped with the frame at which that happens.  So an overload
 * costs the detail of some moves, never where they ended.
 *
 * The writer takes what is in the queue every POLL_MS, writes it at a known
 * offset and syncs the file every SYNC_MS (the recorder's interval).  A
 * write that fails is tried again; what it should have written stays in the
 * buffer meanwhile, and behind it the queue.  Memory is fixed at creation.
 */
#include "autolog_format.h"

#include "breadmix/bm_platform.h"
#include "breadmix/bm_util.h"

#include <stdatomic.h>
#include <stdlib.h>

#define POLL_MS         20u
#define SYNC_MS         2000u
#define DEFAULT_QUEUE   131072u              /* 4 MiB; 10 s of 13000 changes a second */
#define BUFFER_RECORDS  4096u

/* Automatable parameters by slot: the index into every per-parameter table. */
#define TRACK_PARAMS    (4u + BM_MAX_BUSES)  /* gain, pan, mute, solo, sends */
#define BUS_PARAMS      4u
#define MASTER_PARAMS   4u
#define N_PARAMS        (BM_MAX_TRACKS * TRACK_PARAMS + BM_MAX_BUSES * BUS_PARAMS + MASTER_PARAMS)

typedef struct known_param {
    bool     used;                           /* its strip existed at take start */
    uint8_t  strip_kind, param;
    uint32_t strip_id, bus_id;
    float    value;                          /* the last one logged */
} known_param;

struct bm_automation {
    uint32_t sample_rate;
    bm_ctlq *q;                              /* .frame = take frame */

    /* ---- audio thread while recording; control thread before and after ---- */
    bm_ctl_msg  late[N_PARAMS];              /* newest value that found no room */
    bool        is_late[N_PARAMS];
    uint32_t    n_late;
    bm_frames_t rt_frame;                    /* of the last capture */
    float       at_start[N_PARAMS];          /* what the log says about frame 0 */

    atomic_uint_fast64_t dropped;            /* since create */

    /* ---- take: control thread; the writer thread while it runs ---- */
    bool        active;
    bm_thread  *thread;
    bm_mutex   *lock;                        /* only for `quit` and `wake` */
    bm_cond    *wake;
    bool        quit;
    char        dir[BM_PATH_LEN], path[BM_PATH_LEN];
    bm_file    *f;
    uint64_t    written;                     /* records in the file */
    int         error;                       /* the first one, kept for stop */
    int         sync_error;                  /* the same of a sync: the kernel reports it once */
    bool        failing;                     /* the last write did not work */
    uint64_t    next_try_ns, next_sync_ns;
    bool        unsynced;
    known_param known[N_PARAMS];
    uint16_t    order[N_PARAMS];             /* key frame order: tracks, buses, master */
    uint32_t    n_order;
    uint32_t    interval;                    /* frames between key frames */
    bm_frames_t next_key;
    bm_frames_t last_frame;                  /* of the last record */
    uint32_t    n_buf;
    uint8_t     buf[BUFFER_RECORDS * BMAL_RECORD];
};

/* Index of a parameter in the tables, or N_PARAMS if it has none. */
static uint32_t param_index(uint32_t kind, uint32_t slot, uint32_t param, uint32_t send)
{
    const bool is_send = param == BM_PARAM_SEND;
    if (param > BM_PARAM_SOLO && !is_send) return N_PARAMS;
    switch (kind) {
    case BM_STRIP_TRACK:
        if (slot >= BM_MAX_TRACKS || (is_send && send >= BM_MAX_BUSES)) return N_PARAMS;
        return slot * TRACK_PARAMS + (is_send ? 4u + send : param);
    case BM_STRIP_BUS:
        if (slot >= BM_MAX_BUSES || is_send) return N_PARAMS;
        return BM_MAX_TRACKS * TRACK_PARAMS + slot * BUS_PARAMS + param;
    case BM_STRIP_MASTER:
        if (is_send) return N_PARAMS;
        return BM_MAX_TRACKS * TRACK_PARAMS + BM_MAX_BUSES * BUS_PARAMS + param;
    default:
        return N_PARAMS;
    }
}

/* ---- audio thread -------------------------------------------------------- */

static void note_late(bm_automation *a, uint32_t i, const bm_ctl_msg *m)
{
    if (!a->is_late[i]) a->n_late++;
    a->is_late[i] = true;
    a->late[i] = *m;
}

/* Queues the noted values, as of `frame`, as far as there is room. */
static void flush_late(bm_automation *a, bm_frames_t frame)
{
    for (uint32_t i = 0; i < N_PARAMS && a->n_late; i++) {
        if (!a->is_late[i]) continue;
        if (bm_ctlq_count(a->q) >= bm_ctlq_capacity(a->q)) return;
        bm_ctl_msg m = a->late[i];
        m.frame = frame;
        if (!bm_ctlq_push(a->q, &m)) return;
        a->is_late[i] = false;
        a->n_late--;
    }
}

void bm_automation_rt_capture(bm_automation *a, bm_frames_t take_frame, const bm_ctl_msg *msg)
{
    const uint32_t i = param_index(msg->strip_kind, msg->strip, msg->param, msg->index);
    if (i >= N_PARAMS) return;
    a->rt_frame = take_frame;
    /* Wait for real room before starting again, or the audio thread would
     * walk the table for every single place that becomes free. */
    if (a->n_late && bm_ctlq_count(a->q) < bm_ctlq_capacity(a->q) / 2) flush_late(a, take_frame);

    bm_ctl_msg m = *msg;
    m.frame = take_frame;
    /* A value behind a noted one would be overtaken by it: in the table,
     * too, until the table is empty. */
    if (a->n_late == 0 && bm_ctlq_push(a->q, &m)) return;
    note_late(a, i, &m);
    atomic_fetch_add_explicit(&a->dropped, 1, memory_order_relaxed);
}

uint64_t bm_automation_dropped(bm_automation *a)
{
    return a ? atomic_load_explicit(&a->dropped, memory_order_relaxed) : 0;
}

float bm_automation_queue_fill(bm_automation *a)
{
    return (float)bm_ctlq_count(a->q) / (float)bm_ctlq_capacity(a->q);
}

/* ---- the file ------------------------------------------------------------ */

static void remember_error(bm_automation *a, int rc)
{
    if (a->error == BM_OK) a->error = rc;
}

/* Hands the buffer to the OS.  False when that does not work now; the
 * buffer then keeps its content. */
static bool write_out(bm_automation *a)
{
    if (a->n_buf == 0) return true;
    const uint64_t now = bm_time_ns();
    if (a->failing && now < a->next_try_ns) return false;
    const int rc = bm_file_pwrite(a->f, a->buf, (size_t)a->n_buf * BMAL_RECORD,
                                  BMAL_HEADER + a->written * BMAL_RECORD);
    if (rc != BM_OK) {
        if (!a->failing)
            bm_log(BM_LOG_ERROR, "automation log: writing %s failed: %s", a->path, bm_strerror(rc));
        remember_error(a, rc);
        a->failing = true;
        a->next_try_ns = now + 500u * 1000000ull;
        return false;
    }
    a->failing = false;
    a->written += a->n_buf;
    a->n_buf = 0;
    a->unsynced = true;
    return true;
}

static int sync_file(bm_automation *a)
{
    if (!a->unsynced) return BM_OK;
    const int rc = bm_file_sync(a->f);
    if (rc == BM_OK) {
        a->unsynced = false;
    } else if (a->sync_error == BM_OK) {
        /* What was handed over before may be gone, whatever later syncs say. */
        a->sync_error = rc;
        bm_log(BM_LOG_ERROR, "automation log: syncing %s failed: %s", a->path, bm_strerror(rc));
    }
    return rc;
}

static bool room_for(bm_automation *a, uint32_t records)
{
    return a->n_buf + records <= BUFFER_RECORDS || write_out(a);
}

static void put_record(bm_automation *a, bm_frames_t frame, const known_param *k, float value,
                       uint8_t flags)
{
    bm_auto_event e;
    memset(&e, 0, sizeof e);
    e.frame = frame;
    e.strip_id = k->strip_id;
    e.strip_kind = k->strip_kind;
    e.param = k->param;
    e.flags = (uint8_t)(flags | BM_AUTO_VALID);
    e.value = value;
    e.bus_id = k->bus_id;
    bmal_put_event(a->buf + (size_t)a->n_buf++ * BMAL_RECORD, &e);
    a->last_frame = frame;
}

/* Every parameter's value at a->next_key.  False when the disk is stuck. */
static bool put_key_frame(bm_automation *a)
{
    if (!room_for(a, a->n_order)) return false;
    for (uint32_t i = 0; i < a->n_order; i++) {
        const known_param *k = &a->known[a->order[i]];
        put_record(a, a->next_key, k, k->value, BM_AUTO_KEYFRAME);
    }
    a->next_key += a->interval;
    return true;
}

/* Moves what is queued into the buffer and the buffer to the OS. */
static void drain(bm_automation *a)
{
    const bm_ctl_msg *m;
    while ((m = bm_ctlq_peek(a->q)) != NULL) {
        const uint32_t i = param_index(m->strip_kind, m->strip, m->param, m->index);
        known_param *k = &a->known[i < N_PARAMS ? i : 0];
        if (i >= N_PARAMS || !k->used) {
            bm_ctlq_discard(a->q);           /* not a strip of this take */
            continue;
        }
        while (a->next_key <= m->frame)
            if (!put_key_frame(a)) return;
        if (!room_for(a, 1)) return;
        k->value = m->value.f;
        put_record(a, m->frame, k, k->value, 0);
        bm_ctlq_discard(a->q);
    }
    (void)write_out(a);
}

static void writer_main(void *arg)
{
    bm_automation *a = arg;
    bm_mutex_lock(a->lock);
    while (!a->quit) {
        bm_mutex_unlock(a->lock);
        drain(a);
        if (bm_time_ns() >= a->next_sync_ns) {
            (void)sync_file(a);
            a->next_sync_ns = bm_time_ns() + SYNC_MS * 1000000ull;
        }
        bm_mutex_lock(a->lock);
        if (!a->quit) (void)bm_cond_wait_ms(a->wake, a->lock, POLL_MS);
    }
    bm_mutex_unlock(a->lock);
}

/* ---- control thread ------------------------------------------------------ */

bm_automation *bm_automation_create(const bm_automation_config *cfg)
{
    if (!cfg || cfg->sample_rate == 0) return NULL;
    bm_automation *a = calloc(1, sizeof *a);
    if (!a) return NULL;
    a->sample_rate = cfg->sample_rate;
    atomic_init(&a->dropped, 0);
    a->q = bm_ctlq_create(cfg->queue_events ? cfg->queue_events : DEFAULT_QUEUE);
    a->lock = bm_mutex_create();
    a->wake = bm_cond_create();
    if (!a->q || !a->lock || !a->wake) {
        bm_automation_destroy(a);
        return NULL;
    }
    /* calloc hands out pages that do not exist yet; the audio thread must not
     * be the one to bring them into being.  Fill the queue once, empty it. */
    bm_ctl_msg m;
    memset(&m, 0, sizeof m);
    for (uint32_t n = bm_ctlq_capacity(a->q); n > 0; n--) (void)bm_ctlq_push(a->q, &m);
    while (bm_ctlq_pop(a->q, &m)) {
    }
    for (uint32_t i = 0; i < N_PARAMS; i++) a->late[i].frame = BM_FRAME_NOW;
    bm_mem_touch(a, sizeof *a);
    return a;
}

static void stop_writer(bm_automation *a)
{
    if (!a->thread) return;
    bm_mutex_lock(a->lock);
    a->quit = true;
    bm_cond_signal(a->wake);
    bm_mutex_unlock(a->lock);
    bm_thread_join(a->thread);
    a->thread = NULL;
}

void bm_automation_destroy(bm_automation *a)
{
    if (!a) return;
    stop_writer(a);
    bm_file_close(a->f);                     /* a take nobody stopped: for recovery */
    bm_ctlq_destroy(a->q);
    if (a->wake) bm_cond_destroy(a->wake);
    if (a->lock) bm_mutex_destroy(a->lock);
    free(a);
}

/* One automatable parameter of a model. */
typedef struct model_param {
    bm_strip_kind kind;
    uint32_t      id, slot;
    bm_param      param;
    uint32_t      send_slot, bus_id;
    float         value;
} model_param;

typedef void (*param_fn)(bm_automation *a, const model_param *p);

/* Calls fn for every automatable parameter, in the order of a key frame. */
static void each_param(bm_automation *a, const bm_model *m, param_fn fn)
{
    for (uint32_t t = 0; t < m->n_tracks; t++) {
        const bm_track_model *k = &m->tracks[t];
        const float v[4] = { k->gain_db, k->pan, k->mute ? 1.0f : 0.0f, k->solo ? 1.0f : 0.0f };
        for (uint32_t p = 0; p < 4; p++)
            fn(a, &(model_param){ BM_STRIP_TRACK, k->id, k->slot, (bm_param)p, 0, 0, v[p] });
        for (uint32_t b = 0; b < m->n_buses; b++) {
            const bm_bus_model *bus = &m->buses[b];
            if (bus->slot < BM_MAX_BUSES && !bm_bus_takes_outputs(bus->role))   /* no sends to a group */
                fn(a, &(model_param){ BM_STRIP_TRACK, k->id, k->slot, BM_PARAM_SEND, bus->slot,
                                      bus->id, k->sends[bus->slot].level_db });
        }
    }
    for (uint32_t b = 0; b < m->n_buses; b++) {
        const bm_bus_model *k = &m->buses[b];
        const float v[4] = { k->gain_db, k->pan, k->mute ? 1.0f : 0.0f, k->solo ? 1.0f : 0.0f };
        for (uint32_t p = 0; p < 4; p++)
            fn(a, &(model_param){ BM_STRIP_BUS, k->id, k->slot, (bm_param)p, 0, 0, v[p] });
    }
    fn(a, &(model_param){ BM_STRIP_MASTER, 0, 0, BM_PARAM_GAIN, 0, 0, m->master.gain_db });
    fn(a, &(model_param){ BM_STRIP_MASTER, 0, 0, BM_PARAM_MUTE, 0, 0, m->master.mute ? 1.0f : 0.0f });
}

static void know(bm_automation *a, const model_param *p)
{
    const uint32_t i = param_index(p->kind, p->slot, p->param, p->send_slot);
    if (i >= N_PARAMS || a->known[i].used) return;
    a->known[i] = (known_param){ true, (uint8_t)p->kind, (uint8_t)p->param, p->id, p->bus_id,
                                 p->value };
    a->at_start[i] = p->value;
    a->order[a->n_order++] = (uint16_t)i;
}

static void capture_if_changed(bm_automation *a, const model_param *p)
{
    const uint32_t i = param_index(p->kind, p->slot, p->param, p->send_slot);
    if (i >= N_PARAMS || a->at_start[i] == p->value) return;
    a->at_start[i] = p->value;
    const bm_ctl_msg m = bm_ctl_param(p->kind, (uint16_t)p->slot, p->param, (uint8_t)p->send_slot,
                                      p->value, BM_ORIGIN_INTERNAL);
    bm_automation_rt_capture(a, 0, &m);
}

void bm_automation_update_start(bm_automation *a, const bm_model *model)
{
    if (a && a->active && model) each_param(a, model, capture_if_changed);
}

int bm_automation_start(bm_automation *a, const char *take_dir, const bm_model *model,
                        const uint8_t take_uuid[16], int64_t start_unix_ms)
{
    if (!a || !take_dir || !model || !take_uuid) return BM_ERR_INVALID;
    if (a->active) return BM_ERR_STATE;
    if (!bm_strlcpy(a->dir, take_dir, sizeof a->dir) ||
        !bm_path_join(a->path, sizeof a->path, take_dir, BMAL_NAME))
        return BM_ERR_INVALID;

    /* Nobody captures and no writer runs: everything is ours. */
    bm_ctl_msg stale;
    while (bm_ctlq_pop(a->q, &stale)) {
    }
    memset(a->is_late, 0, sizeof a->is_late);
    a->n_late = 0;
    a->rt_frame = 0;
    a->written = 0;
    a->error = a->sync_error = BM_OK;
    a->failing = a->unsynced = a->quit = false;
    a->n_buf = 0;
    a->last_frame = 0;
    a->interval = BMAL_KEYFRAME_SECONDS * a->sample_rate;
    a->next_key = 0;
    memset(a->known, 0, sizeof a->known);
    a->n_order = 0;
    each_param(a, model, know);

    uint8_t h[BMAL_HEADER] = { 0 };
    memcpy(h, "BMAL", 4);
    bmal_put32(h + 4, BMAL_FORMAT);
    bmal_put32(h + 8, BMAL_HEADER);
    bmal_put32(h + 12, BMAL_RECORD);
    bmal_put32(h + 16, a->sample_rate);
    bmal_put32(h + 20, a->interval);
    memcpy(h + 24, take_uuid, 16);
    bmal_put64(h + 40, (uint64_t)start_unix_ms);

    int rc = bm_file_open(&a->f, a->path, BM_FILE_READ | BM_FILE_WRITE | BM_FILE_CREATE | BM_FILE_EXCL);
    if (rc != BM_OK) return rc;
    rc = bm_file_pwrite(a->f, h, sizeof h, 0);
    if (rc == BM_OK) {
        (void)put_key_frame(a);
        (void)write_out(a);
        rc = a->error;
    }
    if (rc == BM_OK) rc = sync_file(a);
    if (rc == BM_OK) rc = bm_fs_sync_dir(take_dir);
    if (rc == BM_OK) {
        a->next_sync_ns = bm_time_ns() + SYNC_MS * 1000000ull;
        a->thread = bm_thread_create("bm-auto", BM_PRIO_NORMAL, writer_main, a);
        if (!a->thread) rc = BM_ERR_NOMEM;
    }
    if (rc != BM_OK) {
        bm_file_close(a->f);
        a->f = NULL;
        bm_fs_remove(a->path);
        return rc;
    }
    a->active = true;
    return BM_OK;
}

int bm_automation_stop(bm_automation *a, bm_frames_t take_frames)
{
    if (!a) return BM_ERR_INVALID;
    if (!a->active) return BM_ERR_STATE;
    a->active = false;
    stop_writer(a);

    /* The audio thread is done with its table: what it still holds is the
     * last word on those parameters. */
    a->failing = false;                      /* one more try, at once */
    drain(a);
    if (a->n_late) flush_late(a, a->rt_frame);
    drain(a);
    /* The key frames up to the end, so that they stand at every interval. */
    while (bm_ctlq_count(a->q) == 0 && a->next_key < take_frames && put_key_frame(a)) {
    }
    (void)write_out(a);
    const uint64_t lost = (uint64_t)a->n_buf + bm_ctlq_count(a->q);
    if (lost) atomic_fetch_add_explicit(&a->dropped, lost, memory_order_relaxed);

    /* Cut what a failed write left behind, and what lies past the audio (a
     * take the recorder ended early). */
    uint64_t lo = 0, hi = a->written;
    int rc = BM_OK;
    while (rc == BM_OK && lo < hi) {
        const uint64_t mid = lo + (hi - lo) / 2;
        uint8_t frame[8];
        const int64_t got = bm_file_pread(a->f, frame, 8, BMAL_HEADER + mid * BMAL_RECORD);
        if (got != 8) rc = got < 0 ? (int)got : BM_ERR_IO;
        else if (bmal_get64(frame) < take_frames) lo = mid + 1;
        else hi = mid;
    }
    if (rc == BM_OK) {
        const uint64_t want = BMAL_HEADER + lo * BMAL_RECORD;
        const int64_t size = bm_file_size(a->f);
        if (size < 0) rc = (int)size;
        else if ((uint64_t)size != want) rc = bm_file_truncate(a->f, want);
    }
    const int synced = bm_file_sync(a->f);
    if (rc == BM_OK) rc = synced != BM_OK ? synced : a->sync_error;
    bm_file_close(a->f);
    a->f = NULL;
    /* An error that cost nothing in the end (a retry wrote it all) is not
     * worth a message; the log already has one. */
    return rc != BM_OK ? rc : lost ? (a->error != BM_OK ? a->error : BM_ERR_IO) : BM_OK;
}
