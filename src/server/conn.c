/*
 * conn.c - one connection: the output queue, reading, the HTTP routes of
 * docs/PROTOCOL.md section 1, the WebSocket upgrade and WebSocket events.
 *
 * Nothing here frees a connection: a connection that is done for is marked
 * `dead` and the loop in server.c removes it at the end of the round, so no
 * function ever holds a pointer to one that is gone.
 */
#include "server_private.h"

#include "breadmix/bm_util.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MS 1000000ull

static const bm_topic no_topic = { BM_TOPIC_NONE, 0, 0, 0, 0 };

bm_conn *bm_conn_create(bm_socket *sock, uint64_t now_ns)
{
    bm_conn *c = calloc(1, sizeof *c);
    if (!c) return NULL;
    c->in = malloc(BM_HTTP_MAX_HEAD);
    if (!c->in) {
        free(c);
        return NULL;
    }
    c->sock = sock;
    c->mode = BM_CONN_REQUEST;
    c->opened_ns = c->last_rx_ns = c->last_ping_ns = now_ns;
    bm_ws_rx_init(&c->rx, BM_WS_MAX_MESSAGE);
    bm_socket_set_send_buffer(sock, BM_SEND_BUFFER);
    return c;
}

void bm_conn_destroy(bm_conn *c)
{
    while (c->out_head) {
        bm_out_msg *m = c->out_head;
        c->out_head = m->next;
        free(m);
    }
    bm_file_close(c->file);
    bm_ws_rx_free(&c->rx);
    free(c->in);
    bm_socket_close(c->sock);
    free(c);
}

/* ------------------------------------------------------------------------
 * Output queue
 * --------------------------------------------------------------------- */

static bool same_topic(const bm_topic *a, const bm_topic *b)
{
    return a->type == b->type && a->kind == b->kind && a->param == b->param &&
           a->strip_id == b->strip_id && a->bus_id == b->bus_id;
}

/* Removes the waiting message with this topic.  One that is partly sent
 * stays: the rest of the frame has to follow. */
static void drop_waiting(bm_conn *c, const bm_topic *topic)
{
    bm_out_msg **link = &c->out_head, *prev = NULL;
    while (*link) {
        bm_out_msg *m = *link;
        if (m->off == 0 && same_topic(&m->topic, topic)) {
            *link = m->next;
            if (c->out_tail == m) c->out_tail = prev;
            c->out_bytes -= m->len;
            free(m);
        } else {
            prev = m;
            link = &m->next;
        }
    }
}

/*
 * Appends a message made of two parts.  The newest message on a topic
 * replaces an older one still waiting, and goes to the end: whatever lies
 * between was sent before this news existed.
 */
static void enqueue(bm_conn *c, bm_topic topic, const void *head, size_t head_len,
                    const void *body, size_t body_len)
{
    if (c->dead || c->finishing) return;
    if (topic.type != BM_TOPIC_NONE) drop_waiting(c, &topic);
    if (c->out_bytes + head_len + body_len > BM_OUT_MAX) {
        bm_log(BM_LOG_WARN, "web client %u is too slow: disconnected", (unsigned)c->id);
        c->dead = true;
        return;
    }
    bm_out_msg *m = malloc(sizeof *m + head_len + body_len);
    if (!m) {
        c->dead = true;
        return;
    }
    m->next = NULL;
    m->topic = topic;
    m->len = head_len + body_len;
    m->off = 0;
    if (head_len) memcpy(m->data, head, head_len);
    if (body_len) memcpy(m->data + head_len, body, body_len);
    if (c->out_tail) c->out_tail->next = m;
    else c->out_head = m;
    c->out_tail = m;
    c->out_bytes += m->len;
}

void bm_conn_send_ws(bm_server *s, bm_conn *c, int opcode, bm_topic topic, const void *data,
                     size_t len)
{
    (void)s;
    uint8_t head[BM_WS_HEADER_MAX];
    size_t n = bm_ws_frame_header(head, opcode, len);
    enqueue(c, topic, head, n, data, len);
}

void bm_conn_send_json(bm_server *s, bm_conn *c, bm_topic topic)
{
    size_t len;
    const char *text = bm_json_out_text(s->json, &len);
    if (text) {
        bm_conn_send_ws(s, c, BM_WS_TEXT, topic, text, len);
    } else {
        /* Out of memory: a client that missed a message is out of step. */
        bm_log(BM_LOG_ERROR, "a message for web client %u was lost: disconnected", (unsigned)c->id);
        c->dead = true;
    }
}

void bm_conn_drop_unsent_meters(bm_conn *c, bm_topic_type kind)
{
    bm_topic t = { kind, 0, 0, 0, 0 };
    drop_waiting(c, &t);
}

/* From here on only what is queued is sent; then the connection ends. */
static void finish(bm_server *s, bm_conn *c)
{
    c->finishing = true;
    c->deadline_ns = s->now_ns + BM_LINGER_MS * MS;
}

void bm_conn_close_ws(bm_server *s, bm_conn *c, uint16_t status, const char *reason)
{
    uint8_t payload[125];
    if (c->dead || c->finishing) return;
    size_t n = status == BM_WS_STATUS_NONE ? 0 : bm_ws_close_payload(payload, status, reason);
    bm_conn_send_ws(s, c, BM_WS_CLOSE, no_topic, payload, n);
    finish(s, c);
}

/* Puts the next piece of the file into the (empty) queue. */
static void refill_from_file(bm_conn *c)
{
    const size_t n = c->file_left < BM_FILE_CHUNK ? (size_t)c->file_left : BM_FILE_CHUNK;
    bm_out_msg *m = malloc(sizeof *m + n);
    if (!m || bm_file_read(c->file, m->data, n) != (int64_t)n) {
        /* The file shrank or cannot be read: the length was promised, so
         * cutting the connection is the only honest answer left. */
        free(m);
        c->dead = true;
        return;
    }
    m->next = NULL;
    m->topic = no_topic;
    m->len = n;
    m->off = 0;
    c->out_head = c->out_tail = m;
    c->out_bytes = n;
    c->file_left -= n;
}

void bm_conn_flush(bm_server *s, bm_conn *c)
{
    while (!c->dead && c->mode != BM_CONN_LINGER) {
        if (!c->out_head && c->file_left) refill_from_file(c);
        bm_out_msg *m = c->out_head;
        if (c->dead) return;
        if (!m) {
            if (c->mode == BM_CONN_RESPOND || c->finishing) {
                if (bm_socket_shutdown_write(c->sock) != BM_OK) c->dead = true;
                c->mode = BM_CONN_LINGER;
                c->deadline_ns = s->now_ns + BM_LINGER_MS * MS;
            }
            return;
        }
        int64_t n = bm_socket_send(c->sock, m->data + m->off, m->len - m->off);
        if (n == BM_ERR_WOULD_BLOCK) {
            if (!c->blocked_ns) c->blocked_ns = s->now_ns;
            return;
        }
        if (n < 0) {
            c->dead = true;
            return;
        }
        c->blocked_ns = 0;
        m->off += (size_t)n;
        c->out_bytes -= (size_t)n;
        if (m->off == m->len) {
            c->out_head = m->next;
            if (!c->out_head) c->out_tail = NULL;
            free(m);
        }
    }
}

/* ------------------------------------------------------------------------
 * HTTP answers
 * --------------------------------------------------------------------- */

/* Queues the head of an answer.  `length` is the body's. */
static void respond_head(bm_conn *c, int status, const char *type, uint64_t length,
                         const char *extra)
{
    char head[1024];
    int n = snprintf(head, sizeof head,
                     "HTTP/1.1 %d %s\r\n"
                     "Content-Type: %s\r\n"
                     "Content-Length: %" PRIu64 "\r\n"
                     "Cache-Control: no-cache\r\n"
                     "Connection: close\r\n"
                     /* not to be framed by, or loaded into, other sites */
                     "X-Content-Type-Options: nosniff\r\n"
                     "X-Frame-Options: DENY\r\n"
                     "Cross-Origin-Resource-Policy: same-origin\r\n"
                     "%s\r\n",
                     status, bm_http_reason(status), type, length, extra ? extra : "");
    if (n < 0 || (size_t)n >= sizeof head) {
        c->dead = true;
        return;
    }
    enqueue(c, no_topic, head, (size_t)n, NULL, 0);
    c->mode = BM_CONN_RESPOND;
}

static void respond_error(bm_conn *c, int status, const char *extra, bool with_body)
{
    char body[80];
    int n = snprintf(body, sizeof body, "%d %s\n", status, bm_http_reason(status));
    respond_head(c, status, "text/plain; charset=utf-8", (uint64_t)n, extra);
    if (with_body) enqueue(c, no_topic, body, (size_t)n, NULL, 0);
}

void bm_conn_respond_error(bm_conn *c, int status)
{
    respond_error(c, status, NULL, true);
}

void bm_conn_respond_bytes(bm_conn *c, int status, const char *type, const void *body, size_t len)
{
    respond_head(c, status, type, len, NULL);
    enqueue(c, no_topic, body, len, NULL, 0);
}

static void respond_json(bm_server *s, bm_conn *c)
{
    size_t len;
    const char *text = bm_json_out_text(s->json, &len);
    if (!text) {
        respond_error(c, 500, NULL, true);
        return;
    }
    respond_head(c, 200, "application/json", len, NULL);
    enqueue(c, no_topic, text, len, NULL, 0);
}

void bm_conn_respond_file(bm_conn *c, const char *path, const char *type, const char *extra)
{
    bm_fs_info info;
    bm_file *f = NULL;
    int64_t size = -1;
    /* The type first: a directory opens but cannot be read, and a named
     * pipe would keep the server's thread until somebody writes to it. */
    if (bm_fs_stat(path, &info) == BM_OK && info.is_file &&
        bm_file_open(&f, path, BM_FILE_READ) == BM_OK)
        size = bm_file_size(f);
    if (size < 0) {
        bm_file_close(f);
        respond_error(c, 404, NULL, true);
        return;
    }
    respond_head(c, 200, type, (uint64_t)size, extra);
    c->file = f;
    c->file_left = (uint64_t)size;
}

/* ------------------------------------------------------------------------
 * HTTP routes
 * --------------------------------------------------------------------- */

static void upgrade(bm_server *s, bm_conn *c, const bm_http_request *req)
{
    bm_http_str key, version;
    char accept[29];
    if (!bm_http_origin_ok(req, s->port, s->lan)) {
        bm_log(BM_LOG_WARN, "a page from another site tried to connect: refused");
        respond_error(c, 403, NULL, true);
        return;
    }
    if (req->minor < 1 || !bm_http_has_token(req, "Upgrade", "websocket") ||
        !bm_http_has_token(req, "Connection", "Upgrade")) {
        respond_error(c, 426, "Upgrade: websocket\r\nSec-WebSocket-Version: 13\r\n", true);
        return;
    }
    if (bm_http_header(req, "Sec-WebSocket-Version", &version) != 1 || !bm_http_eq(version, "13")) {
        respond_error(c, 426, "Upgrade: websocket\r\nSec-WebSocket-Version: 13\r\n", true);
        return;
    }
    if (bm_http_header(req, "Sec-WebSocket-Key", &key) != 1 ||
        !bm_ws_accept_key(key.s, key.len, accept)) {
        respond_error(c, 400, NULL, true);
        return;
    }
    if (bm_server_ws_count(s) >= BM_WS_MAX_CLIENTS) {
        respond_error(c, 503, NULL, true);
        return;
    }

    char head[200];
    int n = snprintf(head, sizeof head,
                     "HTTP/1.1 101 Switching Protocols\r\n"
                     "Upgrade: websocket\r\n"
                     "Connection: Upgrade\r\n"
                     "Sec-WebSocket-Accept: %s\r\n\r\n", accept);
    enqueue(c, no_topic, head, (size_t)n, NULL, 0);
    c->mode = BM_CONN_WS;
    c->last_rx_ns = c->last_ping_ns = s->now_ns;
    s->next_id = s->next_id % 0x7FFFFFFFu + 1;   /* never 0, never the flag */
    c->id = s->next_id;
    bm_server_greet(s, c);
}

/* /api/takes/<n>/automation.mid */
static void take_midi(bm_server *s, bm_conn *c, bm_http_str path)
{
    static const char tail[] = "/automation.mid";
    const size_t prefix = strlen("/api/takes/"), tl = sizeof tail - 1;
    uint32_t n = 0;
    bool ok = path.len > prefix + tl && path.len <= prefix + 9 + tl &&
              memcmp(path.s + path.len - tl, tail, tl) == 0 && path.s[prefix] != '0';
    for (size_t i = prefix; ok && i < path.len - tl; i++) {
        ok = path.s[i] >= '0' && path.s[i] <= '9';
        n = n * 10 + (uint32_t)(path.s[i] - '0');
    }
    bm_app_get_model(s->app, s->model);
    char rel[64], file[BM_PATH_LEN], extra[96];
    snprintf(rel, sizeof rel, "takes/%04u/automation.mid", (unsigned)n);
    snprintf(extra, sizeof extra,
             "Content-Disposition: attachment; filename=\"take-%04u.mid\"\r\n", (unsigned)n);
    if (!ok || !s->model->session_dir[0] ||
        !bm_path_join(file, sizeof file, s->model->session_dir, rel)) {
        respond_error(c, 404, NULL, true);
        return;
    }
    bm_conn_respond_file(c, file, "audio/midi", extra);
}

static bool starts_with(bm_http_str s, const char *text)
{
    size_t n = strlen(text);
    return s.len >= n && memcmp(s.s, text, n) == 0;
}

static void handle_request(bm_server *s, bm_conn *c, const bm_http_request *req)
{
    bm_http_str length;
    if (!bm_http_host_ok(req, s->port, s->lan)) {
        respond_error(c, 403, NULL, true);
        return;
    }
    if (!bm_http_eq(req->method, "GET")) {
        respond_error(c, 405, "Allow: GET\r\n", !bm_http_eq(req->method, "HEAD"));
        return;
    }
    /* No bodies: what followed could be taken for something else. */
    if (bm_http_header(req, "Transfer-Encoding", NULL) ||
        (bm_http_header(req, "Content-Length", &length) && !bm_http_eq(length, "0"))) {
        respond_error(c, 400, NULL, true);
        return;
    }

    const bm_http_str p = req->path;
    if (bm_http_eq(p, "/ws")) {
        upgrade(s, c, req);
    } else if (bm_http_eq(p, "/api/version")) {
        bm_msg_version(s);
        respond_json(s, c);
    } else if (bm_http_eq(p, "/api/state")) {
        bm_server_pump(s);
        bm_msg_state(s);
        respond_json(s, c);
    } else if (bm_http_eq(p, "/api/status")) {
        bm_status st;
        bm_server_get_status(s, &st);
        if (bm_server_ws_count(s) == 0) s->load_peak = 0.0f;   /* this was the `status` */
        bm_msg_status(s, &st);
        respond_json(s, c);
    } else if (bm_server_arrange_route(s, c, req)) {
        /* in arrange_routes.c */
    } else if (bm_server_export_route(s, c, req)) {
        /* in export_routes.c */
    } else if (starts_with(p, "/api/takes/")) {
        take_midi(s, c, p);
    } else if (starts_with(p, "/api/")) {
        respond_error(c, 404, NULL, true);
    } else {
        char rel[BM_PATH_LEN], file[BM_PATH_LEN];
        const bool root = bm_http_eq(p, "/");
        if (!root && (!bm_http_path_ok(p) || p.len >= sizeof rel)) {
            respond_error(c, 404, NULL, true);
            return;
        }
        snprintf(rel, sizeof rel, "%.*s", root ? 11 : (int)p.len, root ? "/index.html" : p.s);
        if (!bm_path_join(file, sizeof file, s->web_root, rel))
            respond_error(c, 404, NULL, true);
        else
            bm_conn_respond_file(c, file, bm_http_content_type(rel), NULL);
    }
}

/* ------------------------------------------------------------------------
 * Reading
 * --------------------------------------------------------------------- */

static void ws_input(bm_server *s, bm_conn *c, const uint8_t *data, size_t n)
{
    while (n && !c->dead && !c->finishing) {
        size_t used;
        bm_ws_event ev = bm_ws_rx_feed(&c->rx, data, n, &used);
        data += used;
        n -= used;
        switch (ev) {
        case BM_WS_EV_NONE:
        case BM_WS_EV_PONG:
            break;
        case BM_WS_EV_MESSAGE:
            if (c->rx.opcode == BM_WS_TEXT) {
                bm_server_command(s, c, (const char *)c->rx.data, c->rx.len);
                if (++s->since_pump >= BM_PUMP_EVERY) bm_server_pump(s);
            } else
                bm_conn_close_ws(s, c, BM_WS_STATUS_UNSUPPORTED, "no binary messages");
            break;
        case BM_WS_EV_PING:
            /* Only the latest ping needs an answer (RFC 6455, 5.5.3). */
            bm_conn_send_ws(s, c, BM_WS_PONG, (bm_topic){ BM_TOPIC_PONG, 0, 0, 0, 0 }, c->rx.data,
                            c->rx.len);
            break;
        case BM_WS_EV_CLOSE:
            bm_conn_close_ws(s, c, c->rx.status, NULL);   /* echo */
            break;
        case BM_WS_EV_ERROR:
            bm_log(BM_LOG_DEBUG, "web client %u broke the WebSocket rules (%u)", (unsigned)c->id,
                   (unsigned)c->rx.status);
            bm_conn_close_ws(s, c, c->rx.status, "protocol violation");
            break;
        }
    }
}

static void http_input(bm_server *s, bm_conn *c)
{
    bm_http_request req;
    int head = bm_http_parse(c->in, c->in_len, &req);
    if (head == 0) return;
    if (head < 0) {
        respond_error(c, -head, NULL, true);
        return;
    }
    handle_request(s, c, &req);
    if (c->mode == BM_CONN_WS)   /* frames sent along with the request */
        ws_input(s, c, (const uint8_t *)c->in + head, c->in_len - (size_t)head);
}

void bm_conn_read(bm_server *s, bm_conn *c)
{
    uint8_t buf[16384];
    /* At most 64 KiB per round, so that one busy client cannot keep the
     * others waiting. */
    for (int i = 0; i < 4 && !c->dead; i++) {
        if (c->mode == BM_CONN_RESPOND) return;
        if (c->mode == BM_CONN_REQUEST) {
            int64_t n = bm_socket_recv(c->sock, c->in + c->in_len, BM_HTTP_MAX_HEAD - c->in_len);
            if (n == BM_ERR_WOULD_BLOCK) return;
            if (n < 0) {
                c->dead = true;
                return;
            }
            c->last_rx_ns = s->now_ns;
            c->in_len += (size_t)n;
            http_input(s, c);
            continue;
        }
        int64_t n = bm_socket_recv(c->sock, buf, sizeof buf);
        if (n == BM_ERR_WOULD_BLOCK) return;
        if (n < 0) {
            c->dead = true;
            if (c->mode == BM_CONN_WAIT) bm_server_arrange_cancel(s, c);
            return;
        }
        c->last_rx_ns = s->now_ns;
        if (c->mode == BM_CONN_WAIT) return;   /* nothing more to say after a request */
        if (c->mode == BM_CONN_WS) ws_input(s, c, buf, (size_t)n);
        if (c->out_bytes > BM_OUT_PAUSE) return;
    }
}

uint8_t bm_conn_wants(const bm_conn *c)
{
    uint8_t want = 0;
    if (c->mode == BM_CONN_REQUEST || c->mode == BM_CONN_LINGER || c->mode == BM_CONN_WAIT ||
        (c->mode == BM_CONN_WS && c->out_bytes <= BM_OUT_PAUSE))
        want |= BM_POLL_READ;
    if (c->out_head || c->file_left) want |= BM_POLL_WRITE;
    return want;
}

/* ------------------------------------------------------------------------
 * Time
 * --------------------------------------------------------------------- */

void bm_conn_tick(bm_server *s, bm_conn *c)
{
    const uint64_t now = s->now_ns;
    if (c->dead) return;
    if (c->finishing || c->mode == BM_CONN_LINGER) {
        if (now >= c->deadline_ns) c->dead = true;
        return;
    }
    const uint64_t silence = s->cfg.silence_ms * MS;
    const bool stuck = c->blocked_ns && now - c->blocked_ns >= silence;
    switch (c->mode) {
    case BM_CONN_REQUEST:
        if (now - c->opened_ns >= s->cfg.request_ms * MS) {
            /* A browser opens spare connections and may never use them. */
            if (c->in_len == 0) c->dead = true;
            else respond_error(c, 408, NULL, true);
        }
        break;
    case BM_CONN_WAIT:
        break;
    case BM_CONN_RESPOND:
        if (stuck) c->dead = true;
        break;
    case BM_CONN_WS:
        if (stuck || now - c->last_rx_ns >= silence) {
            bm_log(BM_LOG_INFO, "web client %u does not answer: disconnected", (unsigned)c->id);
            c->dead = true;
        } else if (now - c->last_ping_ns >= s->cfg.ping_ms * MS) {
            c->last_ping_ns = now;
            bm_conn_send_ws(s, c, BM_WS_PING, (bm_topic){ BM_TOPIC_PING, 0, 0, 0, 0 }, "bm", 2);
        }
        break;
    case BM_CONN_LINGER:
        break;
    }
}
