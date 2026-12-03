/* ws.c - see ws.h. */
#include "ws.h"

#include "../json/utf8.h"
#include "base64.h"
#include "sha1.h"

#include <stdlib.h>
#include <string.h>

bool bm_ws_accept_key(const char *key, size_t key_len, char out[29])
{
    static const char guid[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    uint8_t raw[16], digest[20];
    char text[24 + sizeof guid];
    if (key_len != 24 || bm_base64_decode(key, key_len, raw, sizeof raw) != 16) return false;
    memcpy(text, key, 24);
    memcpy(text + 24, guid, sizeof guid - 1);
    bm_sha1(text, 24 + sizeof guid - 1, digest);
    bm_base64_encode(digest, sizeof digest, out);
    return true;
}

/* ------------------------------------------------------------------------
 * Receiving
 * --------------------------------------------------------------------- */

void bm_ws_rx_init(bm_ws_rx *rx, size_t max_message)
{
    memset(rx, 0, sizeof *rx);
    rx->max_message = max_message;
}

void bm_ws_rx_free(bm_ws_rx *rx)
{
    free(rx->msg);
    rx->msg = NULL;
    rx->msg_cap = rx->msg_len = 0;
    rx->dead = true;
}

static bm_ws_event broken(bm_ws_rx *rx, uint16_t status)
{
    rx->dead = true;
    rx->status = status;
    return BM_WS_EV_ERROR;
}

static bool is_control(int op)
{
    return (op & 0x8) != 0;
}

/* Bytes the frame header has, as far as it is known. */
static unsigned header_size(const bm_ws_rx *rx)
{
    if (rx->hdr_len < 2) return 2;
    unsigned l = rx->hdr[1] & 0x7Fu;
    return 2u + (l == 126 ? 2u : l == 127 ? 8u : 0u) + 4u;
}

/* What the first two bytes already give away. */
static uint16_t check_start(const bm_ws_rx *rx)
{
    const int op = rx->hdr[0] & 0x0F;
    const bool fin = (rx->hdr[0] & 0x80) != 0;
    if (rx->hdr[0] & 0x70) return BM_WS_STATUS_PROTOCOL;       /* no extensions */
    if (!(rx->hdr[1] & 0x80)) return BM_WS_STATUS_PROTOCOL;    /* not masked */
    switch (op) {
    case BM_WS_CONT:
        return rx->msg_op ? 0 : BM_WS_STATUS_PROTOCOL;
    case BM_WS_TEXT:
    case BM_WS_BINARY:
        return rx->msg_op ? BM_WS_STATUS_PROTOCOL : 0;
    case BM_WS_CLOSE:
    case BM_WS_PING:
    case BM_WS_PONG:
        return fin && (rx->hdr[1] & 0x7F) <= 125 ? 0 : BM_WS_STATUS_PROTOCOL;
    default:
        return BM_WS_STATUS_PROTOCOL;
    }
}

/* The header is complete.  Returns 0 or the status to close with. */
static uint16_t start_frame(bm_ws_rx *rx)
{
    const unsigned l = rx->hdr[1] & 0x7Fu;
    const unsigned ext = l == 126 ? 2 : l == 127 ? 8 : 0;
    uint64_t len = ext ? 0 : l;
    for (unsigned i = 0; i < ext; i++) len = len << 8 | rx->hdr[2 + i];
    /* The shortest encoding is required, and the top bit must be 0. */
    if ((ext == 2 && len < 126) || (ext == 8 && (len <= 0xFFFF || len >> 63)))
        return BM_WS_STATUS_PROTOCOL;

    rx->fin = (rx->hdr[0] & 0x80) != 0;
    rx->frame_op = rx->hdr[0] & 0x0F;
    memcpy(rx->mask, rx->hdr + 2 + ext, 4);
    rx->frame_len = len;
    rx->frame_pos = 0;
    rx->in_payload = true;

    if (is_control(rx->frame_op)) return 0;
    if (rx->frame_op != BM_WS_CONT) {
        rx->msg_op = rx->frame_op;
        rx->msg_len = 0;
    }
    /* Refused before a byte of it is stored. */
    if (len > rx->max_message - rx->msg_len) return BM_WS_STATUS_TOO_BIG;
    size_t need = rx->msg_len + (size_t)len + 1;
    if (need > rx->msg_cap) {
        uint8_t *m = realloc(rx->msg, need);
        if (!m) return BM_WS_STATUS_INTERNAL;
        rx->msg = m;
        rx->msg_cap = need;
    }
    return 0;
}

/* Codes a peer may put into a close frame (RFC 6455, 7.4). */
static bool valid_close_code(unsigned c)
{
    return (c >= 1000 && c <= 1003) || (c >= 1007 && c <= 1014) || (c >= 3000 && c <= 4999);
}

static bm_ws_event end_frame(bm_ws_rx *rx)
{
    rx->in_payload = false;
    rx->hdr_len = 0;

    if (is_control(rx->frame_op)) {
        rx->data = rx->ctl;
        rx->len = (size_t)rx->frame_len;
        rx->ctl[rx->len] = 0;
        if (rx->frame_op == BM_WS_PING) return BM_WS_EV_PING;
        if (rx->frame_op == BM_WS_PONG) return BM_WS_EV_PONG;
        if (rx->len == 0) {
            rx->status = BM_WS_STATUS_NONE;
        } else {
            if (rx->len == 1) return broken(rx, BM_WS_STATUS_PROTOCOL);
            unsigned code = (unsigned)rx->ctl[0] << 8 | rx->ctl[1];
            if (!valid_close_code(code)) return broken(rx, BM_WS_STATUS_PROTOCOL);
            if (!bm_utf8_valid((const char *)rx->ctl + 2, rx->len - 2))
                return broken(rx, BM_WS_STATUS_BAD_DATA);
            rx->status = (uint16_t)code;
        }
        rx->dead = true;
        return BM_WS_EV_CLOSE;
    }

    if (!rx->fin) return BM_WS_EV_NONE;
    rx->opcode = rx->msg_op;
    rx->msg_op = 0;
    rx->msg[rx->msg_len] = 0;
    rx->data = rx->msg;
    rx->len = rx->msg_len;
    if (rx->opcode == BM_WS_TEXT && !bm_utf8_valid((const char *)rx->msg, rx->msg_len))
        return broken(rx, BM_WS_STATUS_BAD_DATA);
    return BM_WS_EV_MESSAGE;
}

bm_ws_event bm_ws_rx_feed(bm_ws_rx *rx, const uint8_t *in, size_t n, size_t *used)
{
    size_t at = 0;
    bm_ws_event ev = BM_WS_EV_NONE;

    while (!rx->dead) {
        if (!rx->in_payload) {
            while (at < n && rx->hdr_len < header_size(rx)) {
                rx->hdr[rx->hdr_len++] = in[at++];
                if (rx->hdr_len == 2) {
                    uint16_t bad = check_start(rx);
                    if (bad) {
                        *used = at;
                        return broken(rx, bad);
                    }
                }
            }
            if (rx->hdr_len < 2 || rx->hdr_len < header_size(rx)) break;
            uint16_t bad = start_frame(rx);
            if (bad) {
                *used = at;
                return broken(rx, bad);
            }
        }

        uint64_t left = rx->frame_len - rx->frame_pos;
        size_t take = left < n - at ? (size_t)left : n - at;
        uint8_t *to = is_control(rx->frame_op) ? rx->ctl + rx->frame_pos : rx->msg + rx->msg_len;
        for (size_t i = 0; i < take; i++)
            to[i] = in[at + i] ^ rx->mask[(rx->frame_pos + i) & 3];
        at += take;
        rx->frame_pos += take;
        if (!is_control(rx->frame_op)) rx->msg_len += take;
        if (rx->frame_pos < rx->frame_len) break;   /* needs more input */

        ev = end_frame(rx);
        if (ev != BM_WS_EV_NONE) break;
    }
    *used = rx->dead && ev == BM_WS_EV_NONE ? n : at;
    return ev;
}

/* ------------------------------------------------------------------------
 * Sending
 * --------------------------------------------------------------------- */

size_t bm_ws_frame_header(uint8_t out[BM_WS_HEADER_MAX], int opcode, uint64_t len)
{
    out[0] = (uint8_t)(0x80 | opcode);
    if (len <= 125) {
        out[1] = (uint8_t)len;
        return 2;
    }
    const unsigned ext = len <= 0xFFFF ? 2 : 8;
    out[1] = ext == 2 ? 126 : 127;
    for (unsigned i = 0; i < ext; i++) out[2 + i] = (uint8_t)(len >> (8 * (ext - 1 - i)));
    return 2 + ext;
}

size_t bm_ws_close_payload(uint8_t out[125], uint16_t status, const char *reason)
{
    out[0] = (uint8_t)(status >> 8);
    out[1] = (uint8_t)status;
    size_t n = reason ? strlen(reason) : 0;
    size_t fit = 0;
    while (fit < n) {   /* never half a character */
        size_t k = bm_utf8_seq(reason + fit, n - fit);
        if (k == 0 || fit + k > 123) break;
        fit += k;
    }
    if (fit) memcpy(out + 2, reason, fit);
    return 2 + fit;
}
