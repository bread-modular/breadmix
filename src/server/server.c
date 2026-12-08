/*
 * server.c - the server thread (see bm_server.h, docs/PROTOCOL.md and
 * docs/ARCHITECTURE.md section 15).
 *
 * Every round: wait in bm_socket_poll (with a short timeout, which is also
 * the clock for bm_app's events and the meters), accept, read and carry out
 * commands, turn bm_app's events into broadcasts, meters, status, timers,
 * send.  No step waits for a client.
 */
#include "server_private.h"

#include "../session/model_json.h"
#include "breadmix/bm_util.h"

#include <stdlib.h>
#include <string.h>

#define MS 1000000ull

#define TICK_CLIENTS_MS 8     /* with web clients: meters at 30 Hz, low latency */
#define TICK_IDLE_MS    30    /* without: bm_app_poll "about 30 times a second" */
#define STATUS_MS       1000
#define STATUS_CHECK_MS 100   /* looking for a counter that moved */

/* ------------------------------------------------------------------------
 * Create, start, stop
 * --------------------------------------------------------------------- */

bm_server *bm_server_create(const bm_server_config *cfg)
{
    if (!cfg || !cfg->app) return NULL;
    bm_server *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    s->cfg = *cfg;
    s->app = cfg->app;
    if (!s->cfg.ping_ms) s->cfg.ping_ms = 10000;
    if (!s->cfg.silence_ms) s->cfg.silence_ms = 30000;
    if (!s->cfg.request_ms) s->cfg.request_ms = 10000;
    s->json = bm_json_out_create();
    s->model = calloc(1, sizeof *s->model);
    s->take = calloc(1, sizeof *s->take);
    s->lanes = calloc(BM_LANES_MAX, sizeof *s->lanes);
    atomic_init(&s->stop, false);
    if (!s->json || !s->model || !s->take || !s->lanes ||
        !bm_strlcpy(s->web_root, cfg->web_root && *cfg->web_root ? cfg->web_root : "web",
                    sizeof s->web_root)) {
        bm_server_destroy(s);
        return NULL;
    }
    s->cfg.web_root = s->web_root;
    if (!bm_strlcpy(s->bind_ip, cfg->bind_ip ? cfg->bind_ip : "127.0.0.1", sizeof s->bind_ip)) {
        bm_server_destroy(s);
        return NULL;
    }
    s->cfg.bind_ip = s->bind_ip;
    if (strcmp(s->bind_ip, "127.0.0.1") != 0) {
        if (bm_net_hostname(s->lan_name, sizeof s->lan_name) != BM_OK) s->lan_name[0] = '\0';
        s->lan = s->lan_name;
    }
    if (!bm_server_arrange_create(s)) bm_log(BM_LOG_WARN, "no arrangement view: out of memory");
    if (!bm_server_export_create(s, cfg->export_source)) bm_log(BM_LOG_WARN, "no exports: out of memory");
    return s;
}

static void server_thread(void *arg);

int bm_server_start(bm_server *s)
{
    if (s->thread) return BM_ERR_STATE;
    int rc = bm_tcp_listen(&s->listener, s->cfg.bind_ip, s->cfg.port);
    if (rc != BM_OK) return rc;
    s->port = bm_tcp_port(s->listener);
    atomic_store(&s->stop, false);
    s->thread = bm_thread_create("bm-http", BM_PRIO_NORMAL, server_thread, s);
    if (!s->thread) {
        bm_socket_close(s->listener);
        s->listener = NULL;
        return BM_ERR;
    }
    return BM_OK;
}

uint16_t bm_server_port(bm_server *s)
{
    return s->port;
}

void bm_server_stop(bm_server *s)
{
    if (!s || !s->thread) return;
    atomic_store(&s->stop, true);
    bm_thread_join(s->thread);
    s->thread = NULL;
    bm_socket_close(s->listener);
    s->listener = NULL;
}

void bm_server_destroy(bm_server *s)
{
    if (!s) return;
    bm_server_stop(s);
    bm_server_arrange_destroy(s);
    bm_server_export_destroy(s);
    bm_json_out_destroy(s->json);
    free(s->model);
    free(s->take);
    free(s->lanes);
    free(s->state_text);
    free(s);
}

/* ------------------------------------------------------------------------
 * Broadcasts
 * --------------------------------------------------------------------- */

static bool is_client(const bm_conn *c)
{
    return c->mode == BM_CONN_WS && c->greeted && !c->dead && !c->finishing;
}

uint32_t bm_server_ws_count(const bm_server *s)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < s->n_conns; i++)
        if (s->conns[i]->mode == BM_CONN_WS && !s->conns[i]->dead && !s->conns[i]->finishing) n++;
    return n;
}

void bm_server_broadcast(bm_server *s, bm_topic topic, const bm_conn *except)
{
    for (uint32_t i = 0; i < s->n_conns; i++)
        if (is_client(s->conns[i]) && s->conns[i] != except)
            bm_conn_send_json(s, s->conns[i], topic);
}

static bool same_transport(const bm_transport_info *a, const bm_transport_info *b)
{
    return a->state == b->state && a->take == b->take && a->take_instance == b->take_instance &&
           a->take_length == b->take_length &&
           a->recording_take == b->recording_take && a->sample_rate == b->sample_rate &&
           a->automation_replay == b->automation_replay && a->lanes_muted == b->lanes_muted &&
           a->lanes_rev == b->lanes_rev && a->take_start == b->take_start &&
           a->loop == b->loop && a->loop_start == b->loop_start && a->loop_end == b->loop_end &&
           /* while recording the timeline grows with the take: not news */
           (a->state == BM_TRANSPORT_RECORDING || a->timeline_end == b->timeline_end) &&
           /* the running position is in the meter frames */
           (a->state != BM_TRANSPORT_STOPPED || a->frame == b->frame);
}

static void broadcast_transport(bm_server *s, bool only_if_changed)
{
    bm_transport_info t;
    bm_app_get_transport(s->app, &t);
    if (only_if_changed && s->transport_sent && same_transport(&t, &s->transport)) return;
    s->transport = t;
    s->transport_sent = true;
    bm_msg_transport(s, &t);
    bm_server_broadcast(s, (bm_topic){ BM_TOPIC_TRANSPORT, 0, 0, 0, 0 }, NULL);
}

static void forget_state(bm_server *s)
{
    free(s->state_text);
    s->state_text = NULL;
}

static void on_state(bm_server *s)
{
    /* `state` is the model as it is now, so of several events in a row with
     * nothing between them only the first has anything to say.  A `param`
     * in between may be from before the next change: then that change's
     * `state` must follow it, the same or not.  (The revision alone does
     * not tell: the STATE that bm_app sends in place of lost `param` events
     * has the old one.) */
    size_t len;
    bm_msg_state(s);
    const char *text = bm_json_out_text(s->json, &len);
    if (!text || !s->state_text || strcmp(text, s->state_text) != 0) {
        forget_state(s);
        s->state_text = text ? malloc(len + 1) : NULL;
        if (s->state_text) memcpy(s->state_text, text, len + 1);
        s->meters_waiting = false;   /* peaks of the old layout */
        bm_server_broadcast(s, (bm_topic){ BM_TOPIC_STATE, 0, 0, 0, 0 }, NULL);
    }
    /* An engine start or a session change also resets the transport, and
     * the STATE in place of lost events stands for a transport event too. */
    broadcast_transport(s, !s->transport_due);
    s->transport_due = false;
}

void bm_server_broadcast_state(bm_server *s)
{
    /* The meters that wait were taken with this layout if it stays: an
     * insert dragged 30 times a second must not cost the meters. */
    const bm_meter_layout before = s->layout;
    const bool waiting = s->meters_waiting;
    forget_state(s);
    on_state(s);
    if (memcmp(&before, &s->layout, sizeof before) == 0) s->meters_waiting = waiting;
}

/* The connection a change came from, which does not hear of it again,
 * unless its value was clamped. */
static bm_conn *sender_of(bm_server *s, const bm_app_event *ev)
{
    const uint32_t sender = ev->client & ~BM_APP_CLIENT_CLAMPED;
    if (ev->client & BM_APP_CLIENT_CLAMPED) s->clamp_seen = true;
    else if (sender)
        for (uint32_t i = 0; i < s->n_conns; i++)
            if (s->conns[i]->id == sender) return s->conns[i];
    return NULL;
}

static void on_take_param(bm_server *s, const bm_app_event *ev)
{
    const bm_take_value v = { ev->strip_kind, ev->param, ev->take_source, ev->strip_id, ev->bus_id,
                              ev->value };
    bm_conn *except = sender_of(s, ev);
    bm_msg_take_param(s, &v);
    bm_server_broadcast(s, (bm_topic){ BM_TOPIC_TAKE_PARAM, ev->strip_kind, ev->param,
                                       ev->strip_id, ev->bus_id }, except);
}

static void on_param(bm_server *s, const bm_app_event *ev)
{
    const bm_topic topic = { BM_TOPIC_PARAM, ev->strip_kind, ev->param, ev->strip_id, ev->bus_id };
    bm_conn *except = ev->origin == BM_ORIGIN_UI ? sender_of(s, ev) : NULL;
    forget_state(s);
    bm_msg_param(s, ev->strip_kind, ev->strip_id, ev->param, ev->bus_id, ev->value, ev->origin);
    bm_server_broadcast(s, topic, except);
}

void bm_server_pump(bm_server *s)
{
    bm_app_event ev[32];
    int n;
    s->since_pump = 0;
    /* Bounded: whoever produces events faster than this must not keep the
     * clients from being served. */
    for (int round = 0; round < 64; round++) {
        n = bm_app_poll(s->app, ev, (int)BM_ARRAY_LEN(ev));
        if (n <= 0) break;
        for (int i = 0; i < n; i++) {
            switch (ev[i].type) {
            case BM_APP_EVT_STATE:
                on_state(s);
                bm_server_arrange_changed(s);
                bm_server_export_changed(s);
                break;
            case BM_APP_EVT_PARAM:
                on_param(s, &ev[i]);
                break;
            case BM_APP_EVT_TRANSPORT:
                broadcast_transport(s, false);
                bm_server_arrange_changed(s);
                bm_server_export_changed(s);
                break;
            case BM_APP_EVT_MIDI:
                bm_msg_midi(s);
                bm_server_broadcast(s, (bm_topic){ BM_TOPIC_MIDI, 0, 0, 0, 0 }, NULL);
                break;
            case BM_APP_EVT_NOTICE:
                bm_msg_notice(s, ev[i].level, ev[i].text);
                bm_server_broadcast(s, (bm_topic){ BM_TOPIC_NONE, 0, 0, 0, 0 }, NULL);
                break;
            case BM_APP_EVT_TAKES:
                bm_server_arrange_changed(s);
                bm_msg_takes(s);
                bm_server_broadcast(s, (bm_topic){ BM_TOPIC_TAKES, 0, 0, 0, 0 }, NULL);
                break;
            case BM_APP_EVT_TAKE_MIX:
                bm_msg_take_mix(s);
                bm_server_broadcast(s, (bm_topic){ BM_TOPIC_TAKE_MIX, 0, 0, 0, 0 }, NULL);
                break;
            case BM_APP_EVT_TAKE_PARAM:
                on_take_param(s, &ev[i]);
                break;
            case BM_APP_EVT_SESSION_HISTORY:
                bm_msg_session_history(s);
                bm_server_broadcast(s, (bm_topic){ BM_TOPIC_SESSION_HISTORY, 0, 0, 0, 0 }, NULL);
                break;
            case BM_APP_EVT_DEVICES:
                bm_msg_devices(s);
                bm_server_broadcast(s, (bm_topic){ BM_TOPIC_DEVICES, 0, 0, 0, 0 }, NULL);
                break;
            }
        }
    }
}

/* ------------------------------------------------------------------------
 * Meters and status
 * --------------------------------------------------------------------- */

/* Watches follow connections, not physical strip slots. Reconcile before
 * reading the ring, so queued snapshots of any old selection are ignored. */
static void sync_insert_watches(bm_server *s, bm_insert_meter_stream *stream)
{
    bm_insert_meter_request req[BM_INSERT_METER_WATCHES] = { 0 };
    bool used = false;
    for (uint32_t i = 0; i < s->n_conns; i++) {
        const bm_conn *c = s->conns[i];
        if (!is_client(c) || !c->meter_watch) continue;
        req[c->meter_watch - 1] = c->meter_req;
        used = true;
    }
    if (used || s->insert_watches_used) {
        const bool synced = bm_app_watch_insert_meters(s->app, req, stream);
        s->insert_watches_used = used || !synced;
    }
}

static void send_insert_meter(bm_server *s, bm_conn *c, const bm_insert_meter_stream *stream,
                              bool fresh)
{
    const bm_insert_meter_sample *sample = &s->meters.insert[c->meter_watch - 1];
    const bool measured = fresh && stream->cookie && stream->cookie == sample->stream;
    if (!measured && (stream->cookie || c->meter_inactive_sent)) return;
    if (c->out_head || c->dead) return;
    bm_msg_insert_meter(s, c, stream, measured ? &sample->meter : NULL);
    bm_conn_send_json(s, c, (bm_topic){ BM_TOPIC_INSERT_METER, 0, 0, 0, 0 });
    bm_conn_flush(s, c);
    /* A live level may be dropped. Keep a single inactive notification
     * if the socket filled just before it (no other meters are queued). */
    if (measured) bm_conn_drop_unsent_meters(c, BM_TOPIC_INSERT_METER);
    c->meter_inactive_sent = !measured;
}

static void send_meters(bm_server *s)
{
    /* Always empty the ring; peaks of snapshots that are not sent one by
     * one go into the next frame. */
    bm_insert_meter_stream stream[BM_INSERT_METER_WATCHES] = { 0 };
    sync_insert_watches(s, stream);
    bm_meter_snapshot snap;
    while (bm_app_read_meters(s->app, &snap)) {
        if (s->meters_waiting) bm_meter_merge(&s->meters, &snap);
        else s->meters = snap;
        s->meters_waiting = true;
    }
    if (!s->meters_waiting || s->now_ns < s->meters_due_ns) {
        for (uint32_t i = 0; i < s->n_conns; i++) {
            bm_conn *c = s->conns[i];
            if (is_client(c) && c->meter_watch)
                send_insert_meter(s, c, &stream[c->meter_watch - 1], false);
        }
        return;
    }

    /* 30 a second on average: a late frame does not delay the next one, but
     * there is never more than one to catch up with. */
    const uint64_t period = 1000 * MS / BM_METER_RATE_HZ;
    s->meters_due_ns += period;
    if (s->meters_due_ns + period < s->now_ns) s->meters_due_ns = s->now_ns;
    s->meters_waiting = false;

    uint8_t frame[BM_METER_FRAME_MAX];
    const size_t len = bm_meter_frame(frame, &s->layout, &s->meters);
    for (uint32_t i = 0; i < s->n_conns; i++) {
        bm_conn *c = s->conns[i];
        if (!is_client(c)) continue;
        bm_conn_flush(s, c);
        if (c->out_head || c->dead) continue;   /* not ready: skipped, not queued */
        bm_conn_send_ws(s, c, BM_WS_BINARY, (bm_topic){ BM_TOPIC_METERS, 0, 0, 0, 0 }, frame, len);
        bm_conn_flush(s, c);
        bm_conn_drop_unsent_meters(c, BM_TOPIC_METERS);
        if (c->meter_watch) send_insert_meter(s, c, &stream[c->meter_watch - 1], true);
    }
}

/* The sum of everything that stays 0 on a healthy system. */
static uint64_t trouble(const bm_status *st)
{
    uint64_t n = st->audio.xruns + st->rec.dropped_blocks + st->rec.dropped_frames +
                 st->play.underruns + st->play.read_errors + st->engine.ctl_dropped + st->engine.evt_dropped +
                 st->automation_dropped + (st->rec.error != BM_OK ? 1 : 0);
    for (uint32_t i = 0; i < st->audio.n_devices && i < BM_MAX_DEVICES; i++)
        n += st->audio.dev[i].resyncs + (st->audio.dev[i].present ? 0 : 1);
    return n;
}

static void send_status(bm_server *s)
{
    if (bm_server_ws_count(s) == 0) return;
    const bool due = s->now_ns >= s->status_due_ns;
    if (!due && s->now_ns < s->status_check_ns) return;
    s->status_check_ns = s->now_ns + STATUS_CHECK_MS * MS;

    bm_status st;
    bm_server_get_status(s, &st);
    const uint64_t counters = trouble(&st);
    if (!due && counters == s->status_counters) return;
    s->status_counters = counters;
    s->status_due_ns = s->now_ns + STATUS_MS * MS;
    s->load_peak = 0.0f;
    bm_msg_status(s, &st);
    bm_server_broadcast(s, (bm_topic){ BM_TOPIC_STATUS, 0, 0, 0, 0 }, NULL);
}

/* ------------------------------------------------------------------------
 * The thread
 * --------------------------------------------------------------------- */

/* When every place is taken, the oldest connection that has not even asked
 * for something, or is only waiting to be closed, makes room. */
static bool make_room(bm_server *s)
{
    uint32_t oldest = BM_MAX_CONNS;
    for (uint32_t i = 0; i < s->n_conns; i++) {
        const bm_conn *c = s->conns[i];
        if (c->mode != BM_CONN_REQUEST && c->mode != BM_CONN_LINGER) continue;
        if (oldest == BM_MAX_CONNS || c->opened_ns < s->conns[oldest]->opened_ns) oldest = i;
    }
    if (oldest == BM_MAX_CONNS) return false;
    bm_conn_destroy(s->conns[oldest]);
    s->conns[oldest] = s->conns[--s->n_conns];
    return true;
}

static void accept_all(bm_server *s)
{
    for (int i = 0; i < 16; i++) {
        bm_socket *sock;
        int rc = bm_tcp_accept(s->listener, &sock);
        if (rc == BM_ERR_WOULD_BLOCK) return;
        if (rc == BM_ERR_CLOSED) continue;   /* gone before we got to it */
        if (rc != BM_OK) {
            /* Out of descriptors, for instance: the listener stays ready,
             * so without a pause this would spin. */
            bm_log(BM_LOG_WARN, "cannot accept a web connection: %s", bm_strerror(rc));
            s->accept_after_ns = s->now_ns + 200 * MS;
            return;
        }
        bm_conn *c = NULL;
        if (s->n_conns < BM_MAX_CONNS || make_room(s)) c = bm_conn_create(sock, s->now_ns);
        if (c) s->conns[s->n_conns++] = c;
        else bm_socket_close(sock);
    }
}

static void reap(bm_server *s)
{
    for (uint32_t i = 0; i < s->n_conns;) {
        if (s->conns[i]->dead) {
            bm_conn_destroy(s->conns[i]);
            s->conns[i] = s->conns[--s->n_conns];
        } else {
            i++;
        }
    }
}

/* Waits for something to do, then accepts and reads. */
static void serve(bm_server *s, int timeout_ms, bool accepting)
{
    bm_poll_item items[1 + BM_MAX_CONNS];
    const uint32_t n = s->n_conns;
    memset(items, 0, sizeof items);
    /* A command can keep this thread for seconds (the end of a take, a
     * session that is repaired as it is opened).  Nothing was read from
     * any client meanwhile: that is our silence, not theirs, and no clock
     * that measures a client runs against it. */
    const uint64_t before = bm_time_ns();
    if (s->awake_ns && before - s->awake_ns > 1000 * MS) {
        const uint64_t busy = before - s->awake_ns;
        for (uint32_t i = 0; i < n; i++) {
            bm_conn *c = s->conns[i];
            c->opened_ns += busy;
            c->last_rx_ns += busy;
            c->deadline_ns += busy;
            if (c->blocked_ns) c->blocked_ns += busy;
        }
    }
    if (accepting && s->now_ns >= s->accept_after_ns) items[0].sock = s->listener;
    items[0].want = BM_POLL_READ;
    for (uint32_t i = 0; i < n; i++) {
        items[1 + i].sock = s->conns[i]->sock;
        items[1 + i].want = bm_conn_wants(s->conns[i]);
    }
    int rc = bm_socket_poll(items, 1 + n, timeout_ms);
    if (rc < 0) bm_sleep_ns(10 * MS);   /* cannot happen; must not spin */
    s->now_ns = s->awake_ns = bm_time_ns();

    for (uint32_t i = 0; i < n; i++) {
        bm_conn *c = s->conns[i];
        const uint8_t got = items[1 + i].got;
        if (c->dead) continue;
        if (got & BM_POLL_READ) bm_conn_read(s, c);
        /* An error nobody is going to run into by reading or writing. */
        else if ((got & BM_POLL_ERROR) && !(got & BM_POLL_WRITE)) c->dead = true;
    }
    if (items[0].got) accept_all(s);
}

static void finish_round(bm_server *s)
{
    for (uint32_t i = 0; i < s->n_conns; i++) {
        bm_conn_tick(s, s->conns[i]);
        bm_conn_flush(s, s->conns[i]);
    }
    reap(s);
}

static void server_thread(void *arg)
{
    bm_server *s = arg;
    bm_status *st = malloc(sizeof *st);
    if (st) {
        bm_app_get_status(s->app, st);
        bm_strlcpy(s->backend, st->backend, sizeof s->backend);
        free(st);
    }
    s->now_ns = s->meters_due_ns = bm_time_ns();

    while (!atomic_load(&s->stop)) {
        /* An answer that another thread is working out (the arrangement's
         * waveforms) is looked for every millisecond, not at the next tick:
         * a page asks for many tiles, and each would wait a tick. */
        bool answer_due = false;
        for (uint32_t i = 0; i < s->n_conns && !answer_due; i++)
            answer_due = !s->conns[i]->dead && s->conns[i]->mode == BM_CONN_WAIT;
        serve(s, answer_due ? 1 : bm_server_ws_count(s) ? TICK_CLIENTS_MS : TICK_IDLE_MS, true);
        bm_server_pump(s);
        send_meters(s);
        send_status(s);
        bm_server_arrange_tick(s);
        bm_server_export_tick(s);
        finish_round(s);
    }

    /* Say goodbye, but do not wait long for anyone. */
    for (uint32_t i = 0; i < s->n_conns; i++) {
        if (s->conns[i]->mode == BM_CONN_WS)
            bm_conn_close_ws(s, s->conns[i], BM_WS_STATUS_GOING_AWAY, "breadmixd is stopping");
        else if (s->conns[i]->mode == BM_CONN_REQUEST)
            s->conns[i]->dead = true;
    }
    finish_round(s);
    for (uint64_t end = s->now_ns + 300 * MS; s->n_conns && s->now_ns < end;) {
        serve(s, 20, false);
        finish_round(s);
    }
    while (s->n_conns) bm_conn_destroy(s->conns[--s->n_conns]);
    bm_insert_meter_stream stream[BM_INSERT_METER_WATCHES];
    sync_insert_watches(s, stream);
}
