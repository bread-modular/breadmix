/* Unit tests for the insert chain (bm_insert.h), with two toy processors. */
#include "bm_test.h"

#include "breadmix/bm_insert.h"

#include <stdlib.h>

/* A gain with one parameter (0 = gain) and a call log. */
typedef struct toy_gain {
    bm_processor base;
    float gain;
    int   prepared, resets, blocks, destroyed;
} toy_gain;

static int toy_prepare(bm_processor *p, const bm_proc_setup *s)
{
    (void)s;
    ((toy_gain *)p)->prepared++;
    return BM_OK;
}

static void toy_reset(bm_processor *p)
{
    ((toy_gain *)p)->resets++;
}

static void toy_process(bm_processor *p, bm_sample_t *const *io, uint32_t channels,
                        uint32_t nframes)
{
    toy_gain *g = (toy_gain *)p;
    for (uint32_t c = 0; c < channels; c++)
        for (uint32_t i = 0; i < nframes; i++) io[c][i] *= g->gain;
    g->blocks++;
}

static void toy_set_param(bm_processor *p, uint32_t param, float value)
{
    if (param == 0) ((toy_gain *)p)->gain = value;
}

static uint32_t toy_latency(bm_processor *p)
{
    (void)p;
    return 16;
}

static void toy_destroy(bm_processor *p)
{
    ((toy_gain *)p)->destroyed++;
}

static const bm_processor_vtbl k_toy_vtbl = {
    "toy-gain", toy_prepare, toy_reset, toy_process, toy_set_param, toy_latency, toy_destroy,
    NULL, NULL,
};

/* Adds a constant; only the mandatory callbacks. */
typedef struct toy_offset {
    bm_processor base;
    float offset;
} toy_offset;

static void offset_process(bm_processor *p, bm_sample_t *const *io, uint32_t channels,
                           uint32_t nframes)
{
    for (uint32_t c = 0; c < channels; c++)
        for (uint32_t i = 0; i < nframes; i++) io[c][i] += ((toy_offset *)p)->offset;
}

static const bm_processor_vtbl k_offset_vtbl = {
    "toy-offset", NULL, NULL, offset_process, NULL, NULL, NULL, NULL, NULL,
};

BM_TEST(insert_chain_order_and_bypass)
{
    bm_insert_chain chain;
    bm_insert_pool pool;
    bm_insert_pool_init(&pool);
    bm_insert_chain_init(&chain, &pool);

    float l[8], r[8];
    bm_sample_t *io[2] = { l, r };
    for (int i = 0; i < 8; i++) { l[i] = 1.0f; r[i] = -1.0f; }

    /* An empty chain leaves the audio alone. */
    bm_insert_chain_process(&chain, io, 2, 8);
    BM_CHECK(l[0] == 1.0f && r[7] == -1.0f);
    BM_CHECK_EQ_U(bm_insert_chain_latency(&chain), 0);

    toy_gain gain = { { &k_toy_vtbl }, 2.0f, 0, 0, 0, 0 };
    toy_offset off = { { &k_offset_vtbl }, 0.5f };
    bm_proc_setup setup = { 48000, 256, 2 };
    BM_CHECK_EQ_I(gain.base.vt->prepare(&gain.base, &setup), BM_OK);

    /* Slot 0 = gain x2, slot 8 = +0.5: (1 * 2) + 0.5, in slot order. */
    BM_CHECK(bm_insert_chain_set(&chain, 8, &off.base) == NULL);
    BM_CHECK(bm_insert_chain_set(&chain, 0, &gain.base) == NULL);
    bm_insert_chain_process(&chain, io, 2, 8);
    BM_CHECK_NEAR(l[3], 2.5, 0);
    BM_CHECK_NEAR(r[3], -1.5, 0);
    BM_CHECK_EQ_I(gain.blocks, 1);
    BM_CHECK_EQ_U(bm_insert_chain_latency(&chain), 16);

    /* Bypassed: skipped, no latency; un-bypassing resets it. */
    bm_insert_chain_bypass(&chain, 0, true);
    for (int i = 0; i < 8; i++) l[i] = 1.0f;
    bm_insert_chain_process(&chain, io, 1, 8);          /* mono this time */
    BM_CHECK_NEAR(l[0], 1.5, 0);
    BM_CHECK_EQ_I(gain.blocks, 1);
    BM_CHECK_EQ_U(bm_insert_chain_latency(&chain), 0);
    BM_CHECK_EQ_I(gain.resets, 0);
    bm_insert_chain_bypass(&chain, 0, false);
    BM_CHECK_EQ_I(gain.resets, 1);

    /* Parameters reach the processor in the slot; empty slots and
     * processors without set_param ignore them. */
    bm_insert_chain_set_param(&chain, 0, 0, 3.0f);
    bm_insert_chain_set_param(&chain, 1, 0, 9.0f);
    bm_insert_chain_set_param(&chain, 8, 0, 9.0f);
    bm_insert_chain_set_param(&chain, 99, 0, 9.0f);
    BM_CHECK_NEAR(gain.gain, 3.0, 0);

    bm_insert_chain_reset(&chain);
    BM_CHECK_EQ_I(gain.resets, 2);
}

BM_TEST(insert_chain_swap_returns_old)
{
    bm_insert_chain chain;
    bm_insert_pool pool;
    bm_insert_pool_init(&pool);
    bm_insert_chain_init(&chain, &pool);
    toy_gain a = { { &k_toy_vtbl }, 1.0f, 0, 0, 0, 0 };
    toy_gain b = { { &k_toy_vtbl }, 1.0f, 0, 0, 0, 0 };

    BM_CHECK(bm_insert_chain_set(&chain, 1, &a.base) == NULL);
    /* Replacing hands back the old one: the control side destroys it. */
    bm_processor *old = bm_insert_chain_set(&chain, 1, &b.base);
    BM_CHECK(old == &a.base);
    old->vt->destroy(old);
    BM_CHECK_EQ_I(a.destroyed, 1);

    /* Clearing hands back the current one. */
    BM_CHECK(bm_insert_chain_set(&chain, 1, NULL) == &b.base);
    BM_CHECK(bm_insert_chain_find(&chain, 1) == NULL);

    /* No such slot: the processor comes straight back, nothing changes. */
    BM_CHECK(bm_insert_chain_set(&chain, BM_MAX_INSERTS, &a.base) == &a.base);
    bm_insert_chain_bypass(&chain, BM_MAX_INSERTS, true);
}

BM_TEST_MAIN("insert",
             BM_CASE(insert_chain_order_and_bypass),
             BM_CASE(insert_chain_swap_returns_old))
