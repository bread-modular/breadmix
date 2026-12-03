/*
 * bm_test_ws.h - a small HTTP and WebSocket client for the server's tests.
 * Header only; include it after bm_test.h.  Built on bm_platform.h, with
 * its own framing: it shares no code with src/server/, so that a mistake
 * there cannot cancel itself out here.  (Messages are read with bm_json.)
 */
#ifndef BM_TEST_WS_H
#define BM_TEST_WS_H

#include "breadmix/bm_json.h"
#include "breadmix/bm_platform.h"
#include "breadmix/bm_util.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- plain sockets ------------------------------------------------------- */

static inline uint64_t tc_ms(void) { return bm_time_ns() / 1000000u; }

static inline bool tc_send_all(bm_socket *s, const void *data, size_t n)
{
    const uint8_t *p = data;
    const uint64_t end = tc_ms() + 10000;
    while (n && tc_ms() < end) {
        int64_t k = bm_socket_send(s, p, n);
        if (k > 0) {
            p += k;
            n -= (size_t)k;
        } else if (k == BM_ERR_WOULD_BLOCK) {
            bm_poll_item it = { s, BM_POLL_WRITE, 0 };
            bm_socket_poll(&it, 1, 100);
        } else {
            return false;
        }
    }
    return n == 0;
}

/* Reads until the server closes or `timeout_ms` passed.  *closed says which.
 * The result is 0-terminated and is the caller's to free. */
static inline char *tc_read_to_end(bm_socket *s, int timeout_ms, size_t *len, bool *closed)
{
    size_t n = 0, cap = 65536;
    char *buf = malloc(cap + 1);
    const uint64_t end = tc_ms() + (uint64_t)timeout_ms;
    *closed = false;
    while (buf && tc_ms() < end) {
        if (n == cap) {
            char *more = realloc(buf, (cap *= 2) + 1);
            if (!more) break;
            buf = more;
        }
        int64_t k = bm_socket_recv(s, buf + n, cap - n);
        if (k > 0) {
            n += (size_t)k;
        } else if (k == BM_ERR_WOULD_BLOCK) {
            bm_poll_item it = { s, BM_POLL_READ, 0 };
            bm_socket_poll(&it, 1, 50);
        } else {
            *closed = true;
            break;
        }
    }
    if (buf) buf[n] = '\0';
    if (len) *len = n;
    return buf;
}

/* ---- HTTP ------------------------------------------------------------------ */

typedef struct tc_response {
    int    status;      /* 0 = no answer */
    char  *all;         /* free with tc_response_free */
    char  *body;        /* in `all`, 0-terminated */
    size_t body_len;
    bool   closed;      /* the server ended the connection */
} tc_response;

static inline void tc_response_free(tc_response *r)
{
    free(r->all);
    r->all = NULL;
}

/* Sends raw bytes as they are and reads the answer. */
static inline tc_response tc_http_raw(uint16_t port, const char *bytes, size_t n)
{
    tc_response r;
    memset(&r, 0, sizeof r);
    bm_socket *s = NULL;
    size_t len = 0;
    if (bm_tcp_connect(&s, "127.0.0.1", port, 2000) != BM_OK) return r;
    tc_send_all(s, bytes, n);
    r.all = tc_read_to_end(s, 5000, &len, &r.closed);
    bm_socket_close(s);
    if (!r.all) return r;
    if (strncmp(r.all, "HTTP/1.1 ", 9) == 0) r.status = atoi(r.all + 9);
    char *body = strstr(r.all, "\r\n\r\n");
    if (body) {
        r.body = body + 4;
        r.body_len = len - (size_t)(r.body - r.all);
    }
    return r;
}

/* One request with a good Host; `extra` = more header lines or NULL. */
static inline tc_response tc_http(uint16_t port, const char *method, const char *target,
                                  const char *extra)
{
    char req[4096];
    int n = snprintf(req, sizeof req, "%s %s HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n%s\r\n", method,
                     target, (unsigned)port, extra ? extra : "");
    return tc_http_raw(port, req, (size_t)n);
}

static inline int tc_status(uint16_t port, const char *method, const char *target,
                            const char *extra)
{
    tc_response r = tc_http(port, method, target, extra);
    int status = r.status;
    tc_response_free(&r);
    return status;
}

/* Whether a header line is in the answer, exactly as given. */
static inline bool tc_has_line(const tc_response *r, const char *line)
{
    char want[300];
    snprintf(want, sizeof want, "\r\n%s\r\n", line);
    const char *at = r->all ? strstr(r->all, want) : NULL;
    return at && r->body && at < r->body;
}

/* ---- WebSocket ------------------------------------------------------------- */

typedef struct tc_ws {
    bm_socket *sock;
    int        http_status;     /* 101 when connected */
    uint32_t   mask;
    /* received bytes not taken yet */
    uint8_t   *buf;
    size_t     len, cap;
    /* the last frame taken by tc_ws_recv */
    int        opcode;          /* 0 nothing in time, -1 connection gone */
    uint8_t   *data;            /* 0-terminated */
    size_t     data_len;
    /* counters */
    unsigned   meters, pings;
    uint32_t   meter_rev;       /* of the last meter frame */
    int        seq;
    bool       bad;             /* the server broke the protocol */
    bool       no_pong;         /* do not answer pings */
} tc_ws;

/* Opens a WebSocket; `extra` = more header lines (an Origin) or NULL. */
static inline tc_ws *tc_ws_open(uint16_t port, const char *extra)
{
    tc_ws *w = calloc(1, sizeof *w);
    if (!w) return NULL;
    w->cap = 1 << 16;
    w->buf = malloc(w->cap);
    w->mask = 0x9E3779B9u;
    if (!w->buf || bm_tcp_connect(&w->sock, "127.0.0.1", port, 2000) != BM_OK) return w;
    char req[1024];
    int n = snprintf(req, sizeof req,
                     "GET /ws HTTP/1.1\r\nHost: localhost:%u\r\nUpgrade: websocket\r\n"
                     "Connection: keep-alive, Upgrade\r\nSec-WebSocket-Version: 13\r\n"
                     "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n%s\r\n",
                     (unsigned)port, extra ? extra : "");
    tc_send_all(w->sock, req, (size_t)n);

    /* Byte by byte up to the empty line: frames may follow at once. */
    char head[2048];
    size_t h = 0;
    const uint64_t end = tc_ms() + 5000;
    while (h < sizeof head - 1 && tc_ms() < end) {
        int64_t k = bm_socket_recv(w->sock, head + h, 1);
        if (k == 1) {
            h++;
            if (h >= 4 && memcmp(head + h - 4, "\r\n\r\n", 4) == 0) break;
        } else if (k == BM_ERR_WOULD_BLOCK) {
            bm_poll_item it = { w->sock, BM_POLL_READ, 0 };
            bm_socket_poll(&it, 1, 50);
        } else {
            break;
        }
    }
    head[h] = '\0';
    if (strncmp(head, "HTTP/1.1 ", 9) == 0) w->http_status = atoi(head + 9);
    if (w->http_status == 101 &&
        !strstr(head, "\r\nSec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n"))
        w->bad = true;
    return w;
}

/* Closes the TCP connection without a word, as a crashed browser does. */
static inline void tc_ws_free(tc_ws *w)
{
    if (!w) return;
    bm_socket_close(w->sock);
    free(w->buf);
    free(w->data);
    free(w);
}

static inline bool tc_ws_frame(tc_ws *w, unsigned first_byte, const void *data, size_t n)
{
    uint8_t head[14];
    size_t h = 0;
    head[h++] = (uint8_t)first_byte;
    if (n <= 125) {
        head[h++] = (uint8_t)(0x80 | n);
    } else if (n <= 65535) {
        head[h++] = 0x80 | 126;
        head[h++] = (uint8_t)(n >> 8);
        head[h++] = (uint8_t)n;
    } else {
        head[h++] = 0x80 | 127;
        for (int i = 7; i >= 0; i--) head[h++] = (uint8_t)((uint64_t)n >> (8 * i));
    }
    w->mask = w->mask * 1664525u + 1013904223u;
    uint8_t mask[4] = { (uint8_t)(w->mask >> 24), (uint8_t)(w->mask >> 16),
                        (uint8_t)(w->mask >> 8), (uint8_t)w->mask };
    memcpy(head + h, mask, 4);
    h += 4;
    uint8_t *all = malloc(h + n);
    if (!all) return false;
    memcpy(all, head, h);
    for (size_t i = 0; i < n; i++) all[h + i] = ((const uint8_t *)data)[i] ^ mask[i % 4];
    bool ok = tc_send_all(w->sock, all, h + n);
    free(all);
    return ok;
}

static inline bool tc_ws_text(tc_ws *w, const char *text)
{
    return tc_ws_frame(w, 0x81, text, strlen(text));
}

/* Takes one complete frame out of the buffer, if there is one. */
static inline bool tc_ws_take(tc_ws *w)
{
    if (w->len < 2) return false;
    const uint8_t *b = w->buf;
    size_t h = 2;
    uint64_t n = b[1] & 0x7F;
    if (n == 126) {
        if (w->len < 4) return false;
        n = (uint64_t)b[2] << 8 | b[3];
        h = 4;
        if (n < 126) w->bad = true;
    } else if (n == 127) {
        if (w->len < 10) return false;
        n = 0;
        for (int i = 0; i < 8; i++) n = n << 8 | b[2 + i];
        h = 10;
        if (n < 65536) w->bad = true;
    }
    if ((b[1] & 0x80) || (b[0] & 0x70) || !(b[0] & 0x80)) w->bad = true;   /* PROTOCOL 2 */
    if (w->len < h + n) {
        if (h + n > w->cap) {
            uint8_t *more = realloc(w->buf, (size_t)(h + n));
            if (more) {
                w->buf = more;
                w->cap = (size_t)(h + n);
            }
        }
        return false;
    }
    free(w->data);
    w->data = malloc((size_t)n + 1);
    if (!w->data) return false;
    memcpy(w->data, b + h, (size_t)n);
    w->data[n] = 0;
    w->data_len = (size_t)n;
    w->opcode = b[0] & 0x0F;
    w->len -= h + (size_t)n;
    memmove(w->buf, w->buf + h + n, w->len);
    return true;
}

/*
 * The next text, close or (with want_meters) binary frame: opcode 1, 8, 2;
 * 0 when none came in time, -1 when the connection is gone.  Pings are
 * answered and meter frames counted on the way.
 */
static inline int tc_ws_recv(tc_ws *w, int timeout_ms, bool want_meters)
{
    const uint64_t end = tc_ms() + (uint64_t)timeout_ms;
    for (;;) {
        while (tc_ws_take(w)) {
            if (w->opcode == 0x9) {
                w->pings++;
                if (!w->no_pong) tc_ws_frame(w, 0x8A, w->data, w->data_len);
            } else if (w->opcode == 0x2) {
                w->meters++;
                if (w->data_len >= 36)
                    w->meter_rev = (uint32_t)w->data[4] | (uint32_t)w->data[5] << 8 |
                                   (uint32_t)w->data[6] << 16 | (uint32_t)w->data[7] << 24;
                else
                    w->bad = true;
                if (want_meters) return 2;
            } else if (w->opcode != 0xA) {
                return w->opcode;
            }
        }
        if (!w->sock) return w->opcode = -1;
        int64_t k = bm_socket_recv(w->sock, w->buf + w->len, w->cap - w->len);
        if (k > 0) {
            w->len += (size_t)k;
            continue;
        }
        if (k != BM_ERR_WOULD_BLOCK) return w->opcode = -1;
        uint64_t now = tc_ms();
        if (now >= end) return w->opcode = 0;
        bm_poll_item it = { w->sock, BM_POLL_READ, 0 };
        bm_socket_poll(&it, 1, (int)(end - now));
    }
}

/* Waits for the next meter frame; text messages (a `status` comes once a
 * second) are skipped. */
static inline bool tc_ws_meters(tc_ws *w, int timeout_ms)
{
    const uint64_t end = tc_ms() + (uint64_t)timeout_ms;
    int op;
    do {
        uint64_t now = tc_ms();
        op = tc_ws_recv(w, now < end ? (int)(end - now) : 0, true);
    } while (op == 1 && tc_ms() < end);
    return op == 2;
}

/* The next JSON message, whatever it is; NULL when none came in time. */
static inline bm_json *tc_next(tc_ws *w, int timeout_ms)
{
    if (tc_ws_recv(w, timeout_ms, false) != 1) return NULL;
    bm_json *v = bm_json_parse((const char *)w->data, w->data_len, NULL, 0);
    if (!v) w->bad = true;
    return v;
}

static inline const char *tc_op(const bm_json *v)
{
    return bm_json_str(bm_json_get(v, "op"), "");
}

/* The next message with this op, skipping others. */
static inline bm_json *tc_wait(tc_ws *w, const char *op, int timeout_ms)
{
    const uint64_t end = tc_ms() + (uint64_t)timeout_ms;
    for (;;) {
        uint64_t now = tc_ms();
        bm_json *v = now < end ? tc_next(w, (int)(end - now)) : NULL;
        if (!v || strcmp(tc_op(v), op) == 0) return v;
        bm_json_free(v);
    }
}

/* Reads and checks the seven messages of a new connection, in their order. */
static inline bool tc_greeting(tc_ws *w)
{
    static const char *const ops[] = { "hello", "state", "transport", "take_mix", "midi",
                                       "devices", "status" };
    bool ok = w->http_status == 101 && w->meters == 0;
    for (size_t i = 0; ok && i < sizeof ops / sizeof ops[0]; i++) {
        bm_json *v = tc_next(w, 5000);
        ok = v && strcmp(tc_op(v), ops[i]) == 0 && w->meters == 0;
        bm_json_free(v);
    }
    return ok;
}

/* A connected client that has read its greeting; NULL if that failed. */
static inline tc_ws *tc_client(uint16_t port)
{
    tc_ws *w = tc_ws_open(port, NULL);
    if (w && tc_greeting(w)) return w;
    tc_ws_free(w);
    return NULL;
}

/*
 * Sends {"op":...} with a seq added and returns the answer to it (an ack or
 * an error).  `body` is the message without its closing brace.  What came
 * before the answer is thrown away.
 */
static inline bm_json *tc_ask(tc_ws *w, const char *body)
{
    char msg[2048];
    int seq = ++w->seq;
    snprintf(msg, sizeof msg, "%s,\"seq\":%d}", body, seq);
    if (!tc_ws_text(w, msg)) return NULL;
    const uint64_t end = tc_ms() + 10000;
    while (tc_ms() < end) {
        bm_json *v = tc_next(w, 10000);
        if (!v) return NULL;
        if ((!strcmp(tc_op(v), "ack") || !strcmp(tc_op(v), "error")) &&
            bm_json_num(bm_json_get(v, "seq"), -1) == (double)seq)
            return v;
        bm_json_free(v);
    }
    return NULL;
}

/* The same, reduced to "ack" or the error code (a constant string from a
 * small ring of buffers). */
static inline const char *tc_result(tc_ws *w, const char *body)
{
    static char ring[8][32];
    static int at;
    char *out = ring[at++ & 7];
    bm_json *v = tc_ask(w, body);
    bm_strlcpy(out, !v ? "no answer" : !strcmp(tc_op(v), "ack") ? "ack"
                    : bm_json_str(bm_json_get(v, "code"), "no code"), sizeof ring[0]);
    if (v && !strcmp(tc_op(v), "error") && !*bm_json_str(bm_json_get(v, "msg"), ""))
        bm_strlcpy(out, "no msg", sizeof ring[0]);
    bm_json_free(v);
    return out;
}

/* Walks "a.b.0.c" (names and indexes) through a document. */
static inline const bm_json *tc_path(const bm_json *v, const char *path)
{
    char part[64];
    while (v && *path) {
        size_t n = strcspn(path, ".");
        snprintf(part, sizeof part, "%.*s", (int)n, path);
        v = bm_json_typeof(v) == BM_JSON_ARRAY ? bm_json_at(v, (size_t)atoi(part))
                                               : bm_json_get(v, part);
        path += n + (path[n] == '.');
    }
    return v;
}

static inline double tc_num(const bm_json *v, const char *path)
{
    return bm_json_num(tc_path(v, path), -12345.0);
}

static inline const char *tc_str(const bm_json *v, const char *path)
{
    return bm_json_str(tc_path(v, path), "(none)");
}

#endif /* BM_TEST_WS_H */
