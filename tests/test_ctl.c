/* Unit tests for control messages and their SPSC queue (bm_ctl.h). */
#include "bm_test.h"

#include "breadmix/bm_ctl.h"
#include "breadmix/bm_platform.h"

BM_TEST(ctl_msg_builder)
{
    bm_ctl_msg m = bm_ctl_param(BM_STRIP_TRACK, 5, BM_PARAM_SEND, 1, -6.0f, BM_ORIGIN_MIDI);
    BM_CHECK_EQ_U(m.type, BM_CTL_PARAM);
    BM_CHECK_EQ_U(m.frame, BM_FRAME_NOW);
    BM_CHECK_EQ_U(m.strip_kind, BM_STRIP_TRACK);
    BM_CHECK_EQ_U(m.strip, 5);
    BM_CHECK_EQ_U(m.param, BM_PARAM_SEND);
    BM_CHECK_EQ_U(m.index, 1);
    BM_CHECK_EQ_U(m.origin, BM_ORIGIN_MIDI);
    BM_CHECK_NEAR(m.value.f, -6.0, 0);
    BM_CHECK(m.data.ptr == NULL);
    /* The queue copies messages by value: keep them small. */
    BM_CHECK(sizeof(bm_ctl_msg) <= 32);
}

BM_TEST(ctlq_fifo)
{
    BM_CHECK(bm_ctlq_create(0) == NULL);

    bm_ctlq *q = bm_ctlq_create(5);
    BM_REQUIRE(q != NULL);
    BM_CHECK_EQ_U(bm_ctlq_capacity(q), 8);
    BM_CHECK_EQ_U(bm_ctlq_count(q), 0);
    BM_CHECK(bm_ctlq_peek(q) == NULL);

    bm_ctl_msg out;
    BM_CHECK(!bm_ctlq_pop(q, &out));
    bm_ctlq_discard(q);                        /* no-op when empty */

    for (uint16_t i = 0; i < 8; i++) {
        bm_ctl_msg m = bm_ctl_param(BM_STRIP_TRACK, i, BM_PARAM_GAIN, 0, (float)i, BM_ORIGIN_UI);
        BM_CHECK(bm_ctlq_push(q, &m));
    }
    BM_CHECK_EQ_U(bm_ctlq_count(q), 8);

    /* Full: the push is refused and counted, nothing is overwritten. */
    bm_ctl_msg extra = bm_ctl_param(BM_STRIP_TRACK, 99, BM_PARAM_GAIN, 0, 0.0f, BM_ORIGIN_UI);
    BM_CHECK(!bm_ctlq_push(q, &extra));
    BM_CHECK(!bm_ctlq_push(q, &extra));
    BM_CHECK_EQ_U(bm_ctlq_dropped(q), 2);

    const bm_ctl_msg *head = bm_ctlq_peek(q);
    BM_REQUIRE(head != NULL);
    BM_CHECK_EQ_U(head->strip, 0);
    BM_CHECK_EQ_U(bm_ctlq_count(q), 8);        /* peek removed nothing */

    for (uint16_t i = 0; i < 8; i++) {
        BM_CHECK(bm_ctlq_pop(q, &out));
        BM_CHECK_EQ_U(out.strip, i);
        BM_CHECK_NEAR(out.value.f, i, 0);
    }
    BM_CHECK(!bm_ctlq_pop(q, &out));
    BM_CHECK_EQ_U(bm_ctlq_count(q), 0);

    /* Keep going well past the capacity: the indices wrap. */
    for (uint32_t i = 0; i < 1000; i++) {
        bm_ctl_msg m = { 0 };
        m.type = BM_CTL_PARAM;
        m.aux = i;
        BM_CHECK(bm_ctlq_push(q, &m));
        BM_CHECK(bm_ctlq_push(q, &m));
        BM_CHECK(bm_ctlq_pop(q, &out));
        BM_CHECK_EQ_U(out.aux, i);
        bm_ctlq_discard(q);
    }
    BM_CHECK_EQ_U(bm_ctlq_count(q), 0);
    bm_ctlq_destroy(q);
    bm_ctlq_destroy(NULL);
}

/* The timed queue is read with peek: take a message only when it is due. */
BM_TEST(ctlq_peek_until_due)
{
    bm_ctlq *q = bm_ctlq_create(16);
    BM_REQUIRE(q != NULL);
    const bm_frames_t stamps[] = { 0, 100, 100, 256, 300, 1000 };
    for (size_t i = 0; i < BM_ARRAY_LEN(stamps); i++) {
        bm_ctl_msg m = bm_ctl_param(BM_STRIP_BUS, 0, BM_PARAM_GAIN, 0, 0.0f, BM_ORIGIN_AUTOMATION);
        m.frame = stamps[i];
        BM_CHECK(bm_ctlq_push(q, &m));
    }

    /* Blocks of 256 frames: [0,256) takes three, [256,512) two, ... */
    const int expect[] = { 3, 2, 0, 1 };
    bm_frames_t pos = 0;
    for (size_t b = 0; b < BM_ARRAY_LEN(expect); b++, pos += 256) {
        int taken = 0;
        const bm_ctl_msg *m;
        while ((m = bm_ctlq_peek(q)) != NULL && m->frame < pos + 256) {
            BM_CHECK(m->frame >= pos);
            bm_ctlq_discard(q);
            taken++;
        }
        BM_CHECK_EQ_I(taken, expect[b]);
    }
    BM_CHECK_EQ_U(bm_ctlq_count(q), 0);
    bm_ctlq_destroy(q);
}

/* ---- two threads: every message arrives once and in order -------------- */

#define CTL_STRESS_COUNT 300000u

typedef struct ctl_stress {
    bm_ctlq *q;
    uint32_t received;
    uint32_t bad;
} ctl_stress;

static void ctl_producer(void *arg)
{
    ctl_stress *c = arg;
    for (uint32_t i = 0; i < CTL_STRESS_COUNT;) {
        bm_ctl_msg m = { 0 };
        m.type = BM_CTL_PARAM;
        m.aux = i;
        m.data.u64 = (uint64_t)i * 0x9E3779B97F4A7C15ull;
        if (bm_ctlq_push(c->q, &m)) i++;
        else bm_sleep_ns(1000);
    }
}

static void ctl_consumer(void *arg)
{
    ctl_stress *c = arg;
    bm_ctl_msg m;
    while (c->received < CTL_STRESS_COUNT) {
        if (!bm_ctlq_pop(c->q, &m)) {
            bm_sleep_ns(1000);
            continue;
        }
        if (m.aux != c->received ||
            m.data.u64 != (uint64_t)m.aux * 0x9E3779B97F4A7C15ull)
            c->bad++;
        c->received++;
    }
}

BM_TEST(ctlq_two_threads)
{
    ctl_stress c = { 0 };
    c.q = bm_ctlq_create(64);
    BM_REQUIRE(c.q != NULL);

    bm_thread *cons = bm_thread_create("ctl-cons", BM_PRIO_NORMAL, ctl_consumer, &c);
    bm_thread *prod = bm_thread_create("ctl-prod", BM_PRIO_NORMAL, ctl_producer, &c);
    BM_REQUIRE(cons != NULL && prod != NULL);
    bm_thread_join(prod);
    bm_thread_join(cons);

    BM_CHECK_EQ_U(c.received, CTL_STRESS_COUNT);
    BM_CHECK_EQ_U(c.bad, 0);
    BM_CHECK_EQ_U(bm_ctlq_count(c.q), 0);
    bm_ctlq_destroy(c.q);
}

BM_TEST_MAIN("ctl",
             BM_CASE(ctl_msg_builder),
             BM_CASE(ctlq_fifo),
             BM_CASE(ctlq_peek_until_due),
             BM_CASE(ctlq_two_threads))
