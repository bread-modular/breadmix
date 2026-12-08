/* A reference module for docs/INSERT_FX.md. Not in the production catalog. */
#include "../fx_private.h"

enum { P_GAIN, P_COUNT };
static const bm_fx_param_desc params[P_COUNT] = {
    [P_GAIN] = { "gain", "Gain", "x", "lin", "", 0.0f, 2.0f, 1.0f, 0.01f },
};

typedef struct {
    fx_base base;
    fx_ramp gain;
} gain_demo;

static void gain_tick(fx_base *base, uint32_t changed, bool snap)
{
    gain_demo *g = (gain_demo *)base;
    if (changed & (1u << P_GAIN)) fx_ramp_aim(&g->gain, base->param[P_GAIN], base->ramp_ticks, snap);
    fx_ramp_tick(&g->gain);
}

static void gain_run(fx_base *base, float *const *io, uint32_t ch, uint32_t n, uint32_t at)
{
    const gain_demo *g = (const gain_demo *)base;
    const float step = fx_ramp_d(&g->gain);
    for (uint32_t i = 0; i < n; i++) {
        /* Index from the tick boundary, not from the caller's block. */
        const float v = g->gain.cur + step * (float)(at + i + 1u);
        for (uint32_t c = 0; c < ch; c++) io[c][i] *= v;
    }
}

static void gain_clear(fx_base *base) { (void)base; }

static const fx_ops ops = { .tick = gain_tick, .run = gain_run, .clear = gain_clear };
static const bm_processor_vtbl vt = FX_VTBL("gain_demo");

static bm_processor *gain_create(const bm_fx_module *module)
{
    fx_base *base = fx_new(sizeof(gain_demo), &module->desc, &ops, module->vt);
    return base ? &base->proc : NULL;
}

const bm_fx_module bm_fx_gain_demo_module = {
    .desc = { "gain_demo", "Gain Demo", P_COUNT, params },
    .vt = &vt,
    .create = gain_create,
};
