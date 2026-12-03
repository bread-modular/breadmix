/*
 * test_ws.c - WebSocket framing: the examples of RFC 6455, every length
 * encoding, fragmentation with control frames in between, and frames the
 * server must refuse.
 */
#include "bm_test.h"

#include "breadmix/bm_types.h"

#include "../src/server/ws.h"

#include <stdlib.h>

#define MAX_MSG 65536u

/* Builds a client frame into `out`; returns its size.  len_bytes 0 = the
 * shortest encoding. */
static size_t frame(uint8_t *out, unsigned first, const void *payload, size_t len,
                    unsigned len_bytes)
{
    static const uint8_t mask[4] = { 0x37, 0xfa, 0x21, 0x3d };
    size_t n = 0;
    out[n++] = (uint8_t)first;
    if (len_bytes == 0) len_bytes = len <= 125 ? 1 : len <= 65535 ? 2 : 8;
    if (len_bytes == 1) {
        out[n++] = (uint8_t)(0x80 | len);
    } else {
        out[n++] = (uint8_t)(0x80 | (len_bytes == 2 ? 126 : 127));
        for (unsigned i = len_bytes; i-- > 0;)
            out[n++] = i < sizeof len ? (uint8_t)((uint64_t)len >> (8 * i)) : 0;
    }
    memcpy(out + n, mask, 4);
    n += 4;
    for (size_t i = 0; i < len; i++) out[n++] = ((const uint8_t *)payload)[i] ^ mask[i % 4];
    return n;
}

static bm_ws_event feed(bm_ws_rx *rx, const uint8_t *in, size_t n)
{
    size_t used = 0;
    bm_ws_event ev = bm_ws_rx_feed(rx, in, n, &used);
    BM_CHECK_EQ_U(used, n);
    return ev;
}

BM_TEST(handshake_key)
{
    /* RFC 6455, 1.3. */
    char out[29];
    BM_CHECK(bm_ws_accept_key("dGhlIHNhbXBsZSBub25jZQ==", 24, out));
    BM_CHECK_STR(out, "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=");
    BM_CHECK(!bm_ws_accept_key("", 0, out));
    BM_CHECK(!bm_ws_accept_key("dGhlIHNhbXBsZSBub25jZQ=", 23, out));
    BM_CHECK(!bm_ws_accept_key("dGhlIHNhbXBsZSBub25jZTEy", 24, out));   /* 18 bytes */
    BM_CHECK(!bm_ws_accept_key("dGhlIHNhbXBsZSBub25jZ!==", 24, out));
}

BM_TEST(rfc_examples)
{
    bm_ws_rx rx;
    bm_ws_rx_init(&rx, MAX_MSG);
    static const uint8_t hello[] = { 0x81, 0x85, 0x37, 0xfa, 0x21, 0x3d,
                                     0x7f, 0x9f, 0x4d, 0x51, 0x58 };
    BM_CHECK_EQ_I(feed(&rx, hello, sizeof hello), BM_WS_EV_MESSAGE);
    BM_CHECK_EQ_I(rx.opcode, BM_WS_TEXT);
    BM_CHECK_EQ_U(rx.len, 5);
    BM_CHECK_STR((const char *)rx.data, "Hello");
    static const uint8_t pong[] = { 0x8a, 0x85, 0x37, 0xfa, 0x21, 0x3d,
                                    0x7f, 0x9f, 0x4d, 0x51, 0x58 };
    BM_CHECK_EQ_I(feed(&rx, pong, sizeof pong), BM_WS_EV_PONG);
    BM_CHECK(rx.len == 5 && memcmp(rx.data, "Hello", 5) == 0);
    bm_ws_rx_free(&rx);
}

BM_TEST(frame_headers)
{
    uint8_t h[BM_WS_HEADER_MAX];
    BM_CHECK_EQ_U(bm_ws_frame_header(h, BM_WS_TEXT, 5), 2);
    BM_CHECK(h[0] == 0x81 && h[1] == 5);
    BM_CHECK_EQ_U(bm_ws_frame_header(h, BM_WS_BINARY, 125), 2);
    BM_CHECK(h[0] == 0x82 && h[1] == 125);
    BM_CHECK_EQ_U(bm_ws_frame_header(h, BM_WS_BINARY, 126), 4);
    BM_CHECK(h[1] == 126 && h[2] == 0 && h[3] == 126);
    BM_CHECK_EQ_U(bm_ws_frame_header(h, BM_WS_BINARY, 256), 4);      /* RFC 5.7 */
    BM_CHECK(h[0] == 0x82 && h[1] == 0x7E && h[2] == 1 && h[3] == 0);
    BM_CHECK_EQ_U(bm_ws_frame_header(h, BM_WS_BINARY, 65535), 4);
    BM_CHECK(h[1] == 126 && h[2] == 0xFF && h[3] == 0xFF);
    BM_CHECK_EQ_U(bm_ws_frame_header(h, BM_WS_BINARY, 65536), 10);   /* RFC 5.7 */
    static const uint8_t big[] = { 0x82, 0x7F, 0, 0, 0, 0, 0, 1, 0, 0 };
    BM_CHECK(memcmp(h, big, 10) == 0);

    uint8_t c[125];
    BM_CHECK_EQ_U(bm_ws_close_payload(c, 1001, "bye"), 5);
    BM_CHECK(c[0] == 3 && c[1] == 0xE9 && memcmp(c + 2, "bye", 3) == 0);
    char longer[200];
    memset(longer, 'x', sizeof longer);
    longer[199] = '\0';
    memcpy(longer + 121, "\xe2\x82\xac", 3);   /* would be cut in the middle */
    BM_CHECK_EQ_U(bm_ws_close_payload(c, 1001, longer), 2 + 121);
    BM_CHECK_EQ_U(bm_ws_close_payload(c, 1001, NULL), 2);
}

BM_TEST(all_length_encodings)
{
    static const size_t lens[] = { 0, 1, 2, 3, 4, 5, 124, 125, 126, 127, 128, 65534, 65535, 65536 };
    uint8_t *data = malloc(MAX_MSG), *buf = malloc(MAX_MSG + 14);
    BM_REQUIRE(data && buf);
    for (size_t i = 0; i < MAX_MSG; i++) data[i] = (uint8_t)('a' + i % 26);
    bm_ws_rx rx;
    bm_ws_rx_init(&rx, MAX_MSG);

    for (size_t i = 0; i < BM_ARRAY_LEN(lens); i++) {
        size_t n = frame(buf, 0x80 | BM_WS_BINARY, data, lens[i], 0);
        BM_CHECK_EQ_I(feed(&rx, buf, n), BM_WS_EV_MESSAGE);
        BM_CHECK_EQ_U(rx.len, lens[i]);
        BM_CHECK(memcmp(rx.data, data, lens[i]) == 0);
        BM_CHECK_EQ_I(rx.data[rx.len], 0);

        /* The same one byte (or, for the long ones, 7 bytes) at a time. */
        size_t step = n < 1000 ? 1 : 7;
        for (size_t at = 0; at < n; at += step) {
            size_t k = n - at < step ? n - at : step;
            bm_ws_event want = at + k == n ? BM_WS_EV_MESSAGE : BM_WS_EV_NONE;
            if (feed(&rx, buf + at, k) != want) {
                BM_FAIL_("length %zu: wrong event at byte %zu", lens[i], at);
                break;
            }
        }
        BM_CHECK(rx.len == lens[i] && memcmp(rx.data, data, lens[i]) == 0);
    }
    bm_ws_rx_free(&rx);
    free(data);
    free(buf);
}

BM_TEST(two_messages_in_one_read)
{
    uint8_t buf[64];
    bm_ws_rx rx;
    bm_ws_rx_init(&rx, MAX_MSG);
    size_t n1 = frame(buf, 0x81, "one", 3, 0);
    size_t n2 = frame(buf + n1, 0x81, "two", 3, 0), used;
    BM_CHECK_EQ_I(bm_ws_rx_feed(&rx, buf, n1 + n2, &used), BM_WS_EV_MESSAGE);
    BM_CHECK_EQ_U(used, n1);
    BM_CHECK_STR((const char *)rx.data, "one");
    BM_CHECK_EQ_I(bm_ws_rx_feed(&rx, buf + n1, n2, &used), BM_WS_EV_MESSAGE);
    BM_CHECK_STR((const char *)rx.data, "two");
    BM_CHECK_EQ_I(bm_ws_rx_feed(&rx, buf, 0, &used), BM_WS_EV_NONE);
    bm_ws_rx_free(&rx);
}

BM_TEST(fragments_with_control_frames_between)
{
    uint8_t buf[64];
    bm_ws_rx rx;
    bm_ws_rx_init(&rx, MAX_MSG);
    /* A character split over two fragments is fine. */
    BM_CHECK_EQ_I(feed(&rx, buf, frame(buf, 0x01, "gr\xc3", 3, 0)), BM_WS_EV_NONE);
    BM_CHECK_EQ_I(feed(&rx, buf, frame(buf, 0x89, "are you there", 13, 0)), BM_WS_EV_PING);
    BM_CHECK(rx.len == 13 && memcmp(rx.data, "are you there", 13) == 0);
    BM_CHECK_EQ_I(feed(&rx, buf, frame(buf, 0x00, "\xbc\xc3", 2, 0)), BM_WS_EV_NONE);
    BM_CHECK_EQ_I(feed(&rx, buf, frame(buf, 0x8A, "", 0, 0)), BM_WS_EV_PONG);
    BM_CHECK_EQ_I(feed(&rx, buf, frame(buf, 0x00, "", 0, 0)), BM_WS_EV_NONE);
    BM_CHECK_EQ_I(feed(&rx, buf, frame(buf, 0x80, "\x9f", 1, 0)), BM_WS_EV_MESSAGE);
    BM_CHECK_EQ_I(rx.opcode, BM_WS_TEXT);
    BM_CHECK_STR((const char *)rx.data, "gr\xc3\xbc\xc3\x9f");
    /* and the next message starts from nothing */
    BM_CHECK_EQ_I(feed(&rx, buf, frame(buf, 0x82, "x", 1, 0)), BM_WS_EV_MESSAGE);
    BM_CHECK(rx.opcode == BM_WS_BINARY && rx.len == 1);
    /* a close in the middle of a message counts */
    BM_CHECK_EQ_I(feed(&rx, buf, frame(buf, 0x01, "a", 1, 0)), BM_WS_EV_NONE);
    BM_CHECK_EQ_I(feed(&rx, buf, frame(buf, 0x88, "\x03\xe8", 2, 0)), BM_WS_EV_CLOSE);
    bm_ws_rx_free(&rx);
}

BM_TEST(message_size_limit)
{
    uint8_t *data = calloc(1, MAX_MSG + 1), *buf = malloc(MAX_MSG + 16);
    BM_REQUIRE(data && buf);
    memset(data, 'x', MAX_MSG + 1);
    bm_ws_rx rx;
    size_t used;

    /* Refused from the header alone, before any payload is stored. */
    bm_ws_rx_init(&rx, MAX_MSG);
    frame(buf, 0x81, data, MAX_MSG + 1, 0);
    BM_CHECK_EQ_I(bm_ws_rx_feed(&rx, buf, 14, &used), BM_WS_EV_ERROR);
    BM_CHECK_EQ_U(rx.status, BM_WS_STATUS_TOO_BIG);
    BM_CHECK(rx.msg_cap <= 1);
    bm_ws_rx_free(&rx);

    /* An absurd length. */
    static const uint8_t huge[] = { 0x82, 0xFF, 0x7F, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
                                    0, 0, 0, 0 };
    bm_ws_rx_init(&rx, MAX_MSG);
    BM_CHECK_EQ_I(bm_ws_rx_feed(&rx, huge, sizeof huge, &used), BM_WS_EV_ERROR);
    BM_CHECK_EQ_U(rx.status, BM_WS_STATUS_TOO_BIG);
    bm_ws_rx_free(&rx);

    /* The limit is on the whole message, not on a fragment. */
    bm_ws_rx_init(&rx, MAX_MSG);
    BM_CHECK_EQ_I(feed(&rx, buf, frame(buf, 0x01, data, 40000, 0)), BM_WS_EV_NONE);
    size_t n = frame(buf, 0x80, data, MAX_MSG - 40000, 0);
    BM_CHECK_EQ_I(feed(&rx, buf, n), BM_WS_EV_MESSAGE);
    BM_CHECK_EQ_U(rx.len, MAX_MSG);
    BM_CHECK_EQ_I(feed(&rx, buf, frame(buf, 0x01, data, 40000, 0)), BM_WS_EV_NONE);
    frame(buf, 0x80, data, MAX_MSG - 40000 + 1, 0);
    BM_CHECK_EQ_I(bm_ws_rx_feed(&rx, buf, 14, &used), BM_WS_EV_ERROR);
    BM_CHECK_EQ_U(rx.status, BM_WS_STATUS_TOO_BIG);
    bm_ws_rx_free(&rx);
    free(data);
    free(buf);
}

/* Feeds the frames and expects the last one to be refused with `status`. */
static void refused(const char *what, const uint8_t *in, size_t n, uint16_t status)
{
    bm_ws_rx rx;
    bm_ws_rx_init(&rx, MAX_MSG);
    bm_ws_event ev = BM_WS_EV_NONE;
    size_t at = 0, used;
    while (at < n && ev != BM_WS_EV_ERROR) {
        ev = bm_ws_rx_feed(&rx, in + at, n - at, &used);
        at += used;
    }
    bm_test_checks_++;
    if (ev != BM_WS_EV_ERROR || rx.status != status)
        BM_FAIL_("%s: event %d, status %u (want %u)", what, (int)ev, rx.status, status);
    /* Nothing gets through any more. */
    uint8_t ok[16];
    size_t k = frame(ok, 0x81, "x", 1, 0);
    BM_CHECK_EQ_I(feed(&rx, ok, k), BM_WS_EV_NONE);
    bm_ws_rx_free(&rx);
}

BM_TEST(bad_frames)
{
    uint8_t buf[300], data[200];
    memset(data, 'x', sizeof data);
    static const uint8_t unmasked[] = { 0x81, 0x05, 'H', 'e', 'l', 'l', 'o' };
    refused("unmasked", unmasked, sizeof unmasked, 1002);
    refused("unmasked, two bytes", unmasked, 2, 1002);
    refused("rsv1", buf, frame(buf, 0xC1, "x", 1, 0), 1002);
    refused("rsv2", buf, frame(buf, 0xA1, "x", 1, 0), 1002);
    refused("rsv3", buf, frame(buf, 0x91, "x", 1, 0), 1002);
    for (unsigned op = 3; op <= 7; op++) refused("opcode", buf, frame(buf, 0x80 | op, "x", 1, 0), 1002);
    for (unsigned op = 11; op <= 15; op++) refused("opcode", buf, frame(buf, 0x80 | op, "x", 1, 0), 1002);
    refused("fragmented ping", buf, frame(buf, 0x09, "x", 1, 0), 1002);
    refused("fragmented close", buf, frame(buf, 0x08, "\x03\xe8", 2, 0), 1002);
    refused("long ping", buf, frame(buf, 0x89, data, 126, 0), 1002);
    refused("long close", buf, frame(buf, 0x88, data, 126, 0), 1002);
    refused("continuation of nothing", buf, frame(buf, 0x80, "x", 1, 0), 1002);
    refused("16-bit length for 125", buf, frame(buf, 0x81, data, 125, 2), 1002);
    refused("64-bit length for 125", buf, frame(buf, 0x81, data, 125, 8), 1002);
    refused("64-bit length for 200", buf, frame(buf, 0x81, data, 200, 8), 1002);
    static const uint8_t negative[] = { 0x82, 0xFF, 0x80, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0 };
    refused("top bit of the length", negative, sizeof negative, 1002);

    size_t n = frame(buf, 0x01, "a", 1, 0);
    n += frame(buf + n, 0x81, "b", 1, 0);
    refused("new message inside a fragmented one", buf, n, 1002);

    refused("invalid UTF-8", buf, frame(buf, 0x81, "\xc3(", 2, 0), 1007);
    refused("cut-off UTF-8", buf, frame(buf, 0x81, "a\xe2\x82", 3, 0), 1007);
    refused("surrogate", buf, frame(buf, 0x81, "\xed\xa0\x80", 3, 0), 1007);

    refused("close with one byte", buf, frame(buf, 0x88, "\x03", 1, 0), 1002);
    static const unsigned bad_codes[] = { 0, 999, 1004, 1005, 1006, 1015, 1016, 2999, 5000, 65535 };
    for (size_t i = 0; i < BM_ARRAY_LEN(bad_codes); i++) {
        uint8_t c[2] = { (uint8_t)(bad_codes[i] >> 8), (uint8_t)bad_codes[i] };
        refused("close code", buf, frame(buf, 0x88, c, 2, 0), 1002);
    }
    refused("close reason not UTF-8", buf, frame(buf, 0x88, "\x03\xe8\xff", 3, 0), 1007);
}

BM_TEST(close_frames)
{
    uint8_t buf[64];
    bm_ws_rx rx;
    bm_ws_rx_init(&rx, MAX_MSG);
    BM_CHECK_EQ_I(feed(&rx, buf, frame(buf, 0x88, "", 0, 0)), BM_WS_EV_CLOSE);
    BM_CHECK_EQ_U(rx.status, BM_WS_STATUS_NONE);
    bm_ws_rx_free(&rx);
    bm_ws_rx_init(&rx, MAX_MSG);
    BM_CHECK_EQ_I(feed(&rx, buf, frame(buf, 0x88, "\x0f\xa0going", 7, 0)), BM_WS_EV_CLOSE);
    BM_CHECK_EQ_U(rx.status, 4000);
    bm_ws_rx_free(&rx);
}

static uint64_t seed = 42;
static unsigned rnd(void)
{
    seed = seed * 6364136223846793005ull + 1442695040888963407ull;
    return (unsigned)(seed >> 33);
}

/* Random bytes, and real frames with random damage, in random pieces. */
BM_TEST(fuzz)
{
    int events = 0;
    for (int round = 0; round < 20000; round++) {
        uint8_t in[400];
        size_t n = 0;
        for (int f = 0; f < 4; f++) {
            uint8_t payload[60];
            size_t len = rnd() % sizeof payload;
            for (size_t i = 0; i < len; i++) payload[i] = (uint8_t)(rnd() % 128);
            static const uint8_t firsts[] = { 0x81, 0x82, 0x01, 0x00, 0x80, 0x89, 0x8A, 0x88 };
            n += frame(in + n, firsts[rnd() % 8], payload, len, 0);
        }
        for (unsigned d = rnd() % 3; d > 0; d--) {
            size_t at = rnd() % n;
            in[at] = (uint8_t)rnd();
        }
        bm_ws_rx rx;
        bm_ws_rx_init(&rx, 100);
        for (size_t at = 0; at < n;) {
            size_t k = 1 + rnd() % (n - at), used = 0;
            uint8_t *piece = malloc(k);   /* so that ASan sees overreads */
            if (!piece) break;
            memcpy(piece, in + at, k);
            for (size_t p = 0; p < k; p += used) {
                bm_ws_event ev = bm_ws_rx_feed(&rx, piece + p, k - p, &used);
                if (ev != BM_WS_EV_NONE) events++;
                if (ev == BM_WS_EV_MESSAGE && rx.len > 100) BM_FAIL_("message beyond the limit");
                if (used == 0) break;
            }
            free(piece);
            at += k;
        }
        bm_ws_rx_free(&rx);
    }
    BM_CHECK(events > 1000);
}

BM_TEST_MAIN("ws", BM_CASE(handshake_key), BM_CASE(rfc_examples), BM_CASE(frame_headers),
             BM_CASE(all_length_encodings), BM_CASE(two_messages_in_one_read),
             BM_CASE(fragments_with_control_frames_between), BM_CASE(message_size_limit),
             BM_CASE(bad_frames), BM_CASE(close_frames), BM_CASE(fuzz))
