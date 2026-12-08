/* Works with just fx.c and gain_demo.c: no registry, engine, or daemon. */
#include "bm_test.h"
#include "breadmix/bm_fx.h"

#include <string.h>

extern const bm_fx_module bm_fx_gain_demo_module;

BM_TEST(module_works_without_host_registration)
{
    const bm_fx_module *m = &bm_fx_gain_demo_module;
    BM_CHECK_STR(m->desc.type, "gain_demo");
    BM_CHECK_EQ_U(m->desc.n_params, 1u);
    BM_CHECK_STR(m->desc.params[0].id, "gain");
    BM_CHECK(bm_fx_instantiate(NULL) == NULL);
    bm_processor *p = bm_fx_instantiate(m);
    BM_REQUIRE(p != NULL);
    BM_CHECK(p->vt == m->vt);
    float x[] = { 0.25f, -0.5f }; float *io[] = { x };
    p->vt->process(p, io, 1, 2);
    BM_CHECK(x[0] == 0.25f && x[1] == -0.5f);
    BM_REQUIRE(p->vt->prepare(p, &(bm_proc_setup){48000, 256, 1}) == BM_OK);
    p->vt->process(p, io, 1, 2);
    BM_CHECK(x[0] == 0.25f && x[1] == -0.5f);
    p->vt->set_param(p, 0, 10.0f);  /* clamped to x2 */
    p->vt->reset(p);
    p->vt->process(p, io, 1, 2);
    BM_CHECK(x[0] == 0.5f && x[1] == -1.0f);
    BM_CHECK_EQ_U(p->vt->latency_frames(p), 0u);
    p->vt->destroy(p);
}

static void render(float *out, unsigned n, unsigned block)
{
    bm_processor *p = bm_fx_instantiate(&bm_fx_gain_demo_module);
    BM_REQUIRE(p != NULL);
    BM_REQUIRE(p->vt->prepare(p, &(bm_proc_setup){48000, block, 1}) == BM_OK);
    for (unsigned i = 0; i < n; ++i) out[i] = 0.5f;
    float *first[] = { out };
    p->vt->process(p, first, 1, 13);
    p->vt->set_param(p, 0, 2.0f);
    for (unsigned i = 13; i < n;) {
        unsigned count = n - i < block ? n - i : block;
        float *io[] = { out + i };
        p->vt->process(p, io, 1, count);
        i += count;
    }
    p->vt->destroy(p);
}

BM_TEST(ramp_is_independent_of_block_boundaries)
{
    float a[1024], b[1024];
    render(a, 1024, 7);
    render(b, 1024, 128);
    BM_CHECK(memcmp(a, b, sizeof a) == 0);
    BM_CHECK(a[31] == 0.5f && a[32] > 0.5f && a[1023] == 1.0f);
}

BM_TEST_MAIN("fx_extension",
    BM_CASE(module_works_without_host_registration),
    BM_CASE(ramp_is_independent_of_block_boundaries))
