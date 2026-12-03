/*
 * ws.h - WebSocket framing (RFC 6455), without any sockets: bytes in,
 * messages out.  Private to phase (d).
 */
#ifndef BM_SERVER_WS_H
#define BM_SERVER_WS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    BM_WS_CONT = 0x0, BM_WS_TEXT = 0x1, BM_WS_BINARY = 0x2,
    BM_WS_CLOSE = 0x8, BM_WS_PING = 0x9, BM_WS_PONG = 0xA
};

/* Close status codes the server sends. */
enum {
    BM_WS_STATUS_NORMAL = 1000, BM_WS_STATUS_GOING_AWAY = 1001,
    BM_WS_STATUS_PROTOCOL = 1002, BM_WS_STATUS_UNSUPPORTED = 1003,
    BM_WS_STATUS_NONE = 1005,   /* "the close frame had no code"; never sent */
    BM_WS_STATUS_BAD_DATA = 1007, BM_WS_STATUS_POLICY = 1008,
    BM_WS_STATUS_TOO_BIG = 1009, BM_WS_STATUS_INTERNAL = 1011
};

/*
 * Sec-WebSocket-Accept for a client's Sec-WebSocket-Key (key_len
 * characters).  False when the key is not base64 of exactly 16 bytes.
 */
bool bm_ws_accept_key(const char *key, size_t key_len, char out[29]);

/* ---- receiving ---------------------------------------------------------- */

typedef enum bm_ws_event {
    BM_WS_EV_NONE = 0,    /* all input used, nothing complete yet */
    BM_WS_EV_MESSAGE,     /* a whole TEXT or BINARY message: opcode, data, len */
    BM_WS_EV_PING,        /* data, len */
    BM_WS_EV_PONG,
    BM_WS_EV_CLOSE,       /* status: the peer's code or BM_WS_STATUS_NONE */
    BM_WS_EV_ERROR        /* the peer broke the rules: close with `status` */
} bm_ws_event;

typedef struct bm_ws_rx {
    size_t   max_message;
    /* results of the last bm_ws_rx_feed; data is valid until the next one
     * and followed by a 0 byte (not counted) */
    int            opcode;
    const uint8_t *data;
    size_t         len;
    uint16_t       status;
    /* internal */
    uint8_t  hdr[14];
    unsigned hdr_len;
    bool     in_payload, dead;
    bool     fin;
    int      frame_op;
    uint8_t  mask[4];
    uint64_t frame_len, frame_pos;
    int      msg_op;              /* 0 = no fragmented message is open */
    uint8_t *msg;
    size_t   msg_len, msg_cap;
    uint8_t  ctl[126];
} bm_ws_rx;

/* The receiving side of a server: frames must be masked. */
void bm_ws_rx_init(bm_ws_rx *rx, size_t max_message);
void bm_ws_rx_free(bm_ws_rx *rx);

/*
 * Takes up to n bytes, stops after the first event and says in *used how
 * many it took; call again with the rest.  After BM_WS_EV_ERROR and
 * BM_WS_EV_CLOSE the receiver ignores everything.
 */
bm_ws_event bm_ws_rx_feed(bm_ws_rx *rx, const uint8_t *in, size_t n, size_t *used);

/* ---- sending ------------------------------------------------------------ */

#define BM_WS_HEADER_MAX 10

/* The header of an unfragmented, unmasked frame; returns its size. */
size_t bm_ws_frame_header(uint8_t out[BM_WS_HEADER_MAX], int opcode, uint64_t len);

/* The payload of a close frame; returns its size (2 + the text, cut to what
 * a control frame can carry). */
size_t bm_ws_close_payload(uint8_t out[125], uint16_t status, const char *reason);

#endif /* BM_SERVER_WS_H */
