/* Unit tests for the SPSC byte ring (bm_ring.h). */
#include "bm_test.h"

#include "breadmix/bm_platform.h"
#include "breadmix/bm_ring.h"

#include <stdlib.h>

BM_TEST(ring_create)
{
    BM_CHECK(bm_ring_create(0) == NULL);

    bm_ring *r = bm_ring_create(100);
    BM_REQUIRE(r != NULL);
    BM_CHECK_EQ_U(bm_ring_capacity(r), 128);   /* rounded up to a power of two */
    BM_CHECK_EQ_U(bm_ring_read_avail(r), 0);
    BM_CHECK_EQ_U(bm_ring_write_avail(r), 128);
    bm_ring_destroy(r);
    bm_ring_destroy(NULL);
}

BM_TEST(ring_write_read)
{
    bm_ring *r = bm_ring_create(16);
    BM_REQUIRE(r != NULL);
    char out[16] = { 0 };

    BM_CHECK(bm_ring_write(r, "abcdef", 6));
    BM_CHECK_EQ_U(bm_ring_read_avail(r), 6);
    BM_CHECK_EQ_U(bm_ring_write_avail(r), 10);

    BM_CHECK(bm_ring_peek(r, out, 3));
    BM_CHECK(memcmp(out, "abc", 3) == 0);
    BM_CHECK_EQ_U(bm_ring_read_avail(r), 6);   /* peek consumed nothing */

    BM_CHECK(bm_ring_read(r, out, 6));
    BM_CHECK(memcmp(out, "abcdef", 6) == 0);
    BM_CHECK_EQ_U(bm_ring_read_avail(r), 0);

    BM_CHECK(!bm_ring_read(r, out, 1));        /* empty */
    BM_CHECK(!bm_ring_peek(r, out, 1));
    BM_CHECK(bm_ring_write(r, out, 0));        /* zero bytes always fit */
    bm_ring_destroy(r);
}

BM_TEST(ring_all_or_nothing)
{
    bm_ring *r = bm_ring_create(16);
    BM_REQUIRE(r != NULL);
    char buf[32];
    memset(buf, 'x', sizeof buf);

    BM_CHECK(bm_ring_write(r, buf, 10));
    BM_CHECK(!bm_ring_write(r, buf, 7));       /* 7 > 6 free: nothing written */
    BM_CHECK_EQ_U(bm_ring_read_avail(r), 10);
    BM_CHECK(bm_ring_write(r, buf, 6));        /* exactly full */
    BM_CHECK_EQ_U(bm_ring_write_avail(r), 0);
    BM_CHECK(!bm_ring_write(r, buf, 1));

    BM_CHECK(!bm_ring_read(r, buf, 17));       /* more than is there */
    BM_CHECK_EQ_U(bm_ring_read_avail(r), 16);
    BM_CHECK_EQ_U(bm_ring_skip(r, 100), 16);   /* skip is clamped */
    BM_CHECK_EQ_U(bm_ring_read_avail(r), 0);
    bm_ring_destroy(r);
}

BM_TEST(ring_wraparound)
{
    bm_ring *r = bm_ring_create(16);
    BM_REQUIRE(r != NULL);
    uint8_t in[11], out[11];
    unsigned next_in = 0, next_out = 0;

    /* 11 does not divide 16: every position of the buffer gets crossed. */
    for (int round = 0; round < 1000; round++) {
        for (size_t i = 0; i < sizeof in; i++) in[i] = (uint8_t)next_in++;
        BM_CHECK(bm_ring_write(r, in, sizeof in));
        BM_CHECK(bm_ring_read(r, out, sizeof out));
        for (size_t i = 0; i < sizeof out; i++) {
            if (out[i] != (uint8_t)next_out) {
                BM_CHECK(out[i] == (uint8_t)next_out);
                bm_ring_destroy(r);
                return;
            }
            next_out++;
        }
    }
    BM_CHECK_EQ_U(bm_ring_read_avail(r), 0);
    bm_ring_destroy(r);
}

BM_TEST(ring_read_some)
{
    bm_ring *r = bm_ring_create(16);
    BM_REQUIRE(r != NULL);
    char out[16];

    BM_CHECK_EQ_U(bm_ring_read_some(r, out, sizeof out), 0);
    BM_CHECK(bm_ring_write(r, "0123456789", 10));
    BM_CHECK_EQ_U(bm_ring_read_some(r, out, 4), 4);
    BM_CHECK(memcmp(out, "0123", 4) == 0);
    BM_CHECK_EQ_U(bm_ring_read_some(r, out, sizeof out), 6);
    BM_CHECK(memcmp(out, "456789", 6) == 0);
    bm_ring_destroy(r);
}

BM_TEST(ring_transactions)
{
    bm_ring *r = bm_ring_create(32);
    BM_REQUIRE(r != NULL);
    bm_ring_tx tx;
    char out[32];

    /* A record in three pieces is invisible until committed. */
    BM_CHECK(bm_ring_wtx_begin(r, &tx, 9));
    bm_ring_wtx_put(r, &tx, "abc", 3);
    bm_ring_wtx_put(r, &tx, "def", 3);
    BM_CHECK_EQ_U(bm_ring_read_avail(r), 0);
    bm_ring_wtx_put(r, &tx, "ghi", 3);
    bm_ring_wtx_put(r, &tx, "OVERFLOW", 8);    /* beyond `total`: ignored */
    bm_ring_wtx_commit(r, &tx);
    BM_CHECK_EQ_U(bm_ring_read_avail(r), 9);

    /* An abandoned transaction changes nothing. */
    BM_CHECK(bm_ring_wtx_begin(r, &tx, 5));
    bm_ring_wtx_put(r, &tx, "zzzzz", 5);
    BM_CHECK_EQ_U(bm_ring_read_avail(r), 9);

    /* Too large a record is refused as a whole. */
    BM_CHECK(!bm_ring_wtx_begin(r, &tx, 24));

    /* Read it back in other pieces; skipping with NULL. */
    BM_CHECK(!bm_ring_rtx_begin(r, &tx, 10));
    BM_CHECK(bm_ring_rtx_begin(r, &tx, 9));
    bm_ring_rtx_get(r, &tx, out, 2);
    BM_CHECK(memcmp(out, "ab", 2) == 0);
    bm_ring_rtx_get(r, &tx, NULL, 4);
    bm_ring_rtx_get(r, &tx, out, 3);
    BM_CHECK(memcmp(out, "ghi", 3) == 0);
    BM_CHECK_EQ_U(bm_ring_read_avail(r), 9);   /* not consumed yet */
    bm_ring_rtx_commit(r, &tx);
    BM_CHECK_EQ_U(bm_ring_read_avail(r), 0);

    /* Transactions across the wrap point. */
    for (int i = 0; i < 100; i++) {
        uint32_t a = (uint32_t)i, b = ~(uint32_t)i, x = 0, y = 0;
        char pad[5] = "pad!";
        BM_CHECK(bm_ring_wtx_begin(r, &tx, sizeof a + sizeof pad + sizeof b));
        bm_ring_wtx_put(r, &tx, &a, sizeof a);
        bm_ring_wtx_put(r, &tx, pad, sizeof pad);
        bm_ring_wtx_put(r, &tx, &b, sizeof b);
        bm_ring_wtx_commit(r, &tx);
        BM_CHECK(bm_ring_rtx_begin(r, &tx, sizeof x + sizeof pad + sizeof y));
        bm_ring_rtx_get(r, &tx, &x, sizeof x);
        bm_ring_rtx_get(r, &tx, out, sizeof pad);
        bm_ring_rtx_get(r, &tx, &y, sizeof y);
        bm_ring_rtx_commit(r, &tx);
        BM_CHECK_EQ_U(x, a);
        BM_CHECK_EQ_U(y, b);
        BM_CHECK(memcmp(out, pad, sizeof pad) == 0);
    }
    bm_ring_destroy(r);
}

BM_TEST(ring_vectors)
{
    bm_ring *r = bm_ring_create(16);
    BM_REQUIRE(r != NULL);
    bm_ring_span v[2];

    BM_CHECK_EQ_U(bm_ring_read_vec(r, v), 0);
    BM_CHECK_EQ_U(bm_ring_write_vec(r, v), 16);
    BM_CHECK_EQ_U(v[0].len, 16);
    BM_CHECK_EQ_U(v[1].len, 0);

    /* Move the indices to 12, then write 8: 4 at the end, 4 at the start. */
    BM_CHECK(bm_ring_write(r, "............", 12));
    BM_CHECK_EQ_U(bm_ring_skip(r, 12), 12);
    BM_CHECK_EQ_U(bm_ring_write_vec(r, v), 16);
    BM_CHECK_EQ_U(v[0].len, 4);
    BM_CHECK_EQ_U(v[1].len, 12);
    memcpy(v[0].ptr, "ABCD", 4);
    memcpy(v[1].ptr, "EFGH", 4);
    bm_ring_write_advance(r, 8);

    BM_CHECK_EQ_U(bm_ring_read_vec(r, v), 8);
    BM_CHECK_EQ_U(v[0].len, 4);
    BM_CHECK_EQ_U(v[1].len, 4);
    BM_CHECK(memcmp(v[0].ptr, "ABCD", 4) == 0);
    BM_CHECK(memcmp(v[1].ptr, "EFGH", 4) == 0);
    bm_ring_read_advance(r, 6);
    BM_CHECK_EQ_U(bm_ring_read_avail(r), 2);

    char out[2];
    BM_CHECK(bm_ring_read(r, out, 2));
    BM_CHECK(memcmp(out, "GH", 2) == 0);

    bm_ring_reset(r);
    BM_CHECK_EQ_U(bm_ring_read_avail(r), 0);
    BM_CHECK_EQ_U(bm_ring_write_avail(r), 16);
    bm_ring_destroy(r);
}

/* ---- two threads -------------------------------------------------------
 *
 * The producer sends records of varying length: a header {seq, len} and
 * `len` words derived from seq.  The consumer checks that every record
 * arrives once, whole, in order.  A deliberately small ring keeps both
 * sides running into "full" and "empty".
 */

#define STRESS_RECORDS 200000u
#define STRESS_MAX_WORDS 48u

typedef struct stress_hdr {
    uint32_t seq;
    uint32_t len;
} stress_hdr;

typedef struct stress_ctx {
    bm_ring *ring;
    uint64_t full_hits;
    uint32_t bad;
    uint32_t received;
} stress_ctx;

static uint32_t stress_word(uint32_t seq, uint32_t i)
{
    return seq * 2654435761u + i * 40503u;
}

static void stress_producer(void *arg)
{
    stress_ctx *c = arg;
    uint32_t words[STRESS_MAX_WORDS];

    for (uint32_t seq = 0; seq < STRESS_RECORDS; seq++) {
        stress_hdr h = { seq, 1 + (seq * 7919u) % STRESS_MAX_WORDS };
        for (uint32_t i = 0; i < h.len; i++) words[i] = stress_word(seq, i);

        bm_ring_tx tx;
        while (!bm_ring_wtx_begin(c->ring, &tx, sizeof h + h.len * sizeof words[0])) {
            c->full_hits++;
            bm_sleep_ns(1000);
        }
        /* Two pieces, like the recorder's header + samples. */
        bm_ring_wtx_put(c->ring, &tx, &h, sizeof h);
        bm_ring_wtx_put(c->ring, &tx, words, h.len * sizeof words[0]);
        bm_ring_wtx_commit(c->ring, &tx);
    }
}

static void stress_consumer(void *arg)
{
    stress_ctx *c = arg;
    uint32_t words[STRESS_MAX_WORDS];

    while (c->received < STRESS_RECORDS) {
        stress_hdr h;
        if (!bm_ring_peek(c->ring, &h, sizeof h)) {
            bm_sleep_ns(1000);
            continue;
        }
        if (h.seq != c->received || h.len == 0 || h.len > STRESS_MAX_WORDS) {
            c->bad++;
            return;   /* framing lost: nothing after this can be trusted */
        }
        /* A committed record is always there as a whole. */
        bm_ring_tx tx;
        if (!bm_ring_rtx_begin(c->ring, &tx, sizeof h + h.len * sizeof words[0])) {
            c->bad++;
            return;
        }
        bm_ring_rtx_get(c->ring, &tx, NULL, sizeof h);
        bm_ring_rtx_get(c->ring, &tx, words, h.len * sizeof words[0]);
        bm_ring_rtx_commit(c->ring, &tx);
        for (uint32_t i = 0; i < h.len; i++)
            if (words[i] != stress_word(h.seq, i)) c->bad++;
        c->received++;
    }
}

BM_TEST(ring_two_threads)
{
    stress_ctx c = { 0 };
    c.ring = bm_ring_create(1024);
    BM_REQUIRE(c.ring != NULL);

    bm_thread *consumer = bm_thread_create("ring-cons", BM_PRIO_NORMAL, stress_consumer, &c);
    bm_thread *producer = bm_thread_create("ring-prod", BM_PRIO_NORMAL, stress_producer, &c);
    BM_REQUIRE(consumer != NULL && producer != NULL);
    bm_thread_join(producer);
    bm_thread_join(consumer);

    BM_CHECK_EQ_U(c.received, STRESS_RECORDS);
    BM_CHECK_EQ_U(c.bad, 0);
    BM_CHECK_EQ_U(bm_ring_read_avail(c.ring), 0);
    bm_ring_destroy(c.ring);
}

BM_TEST_MAIN("ring",
             BM_CASE(ring_create),
             BM_CASE(ring_write_read),
             BM_CASE(ring_all_or_nothing),
             BM_CASE(ring_wraparound),
             BM_CASE(ring_read_some),
             BM_CASE(ring_transactions),
             BM_CASE(ring_vectors),
             BM_CASE(ring_two_threads))
