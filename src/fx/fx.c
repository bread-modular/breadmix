/*
 * fx.c - the registry of the built-in effects (bm_fx.h) and the half of a
 * device they all share: parameters, the control tick, the vtable.
 */
#include "fx_private.h"

#include <stdlib.h>

static const struct {
    const bm_fx_desc *desc;
    bm_processor *(*create)(void);
    bool sidechain;                    /* its vtable has process_keyed */
} fx_registry[] = {
    { &bm_fx_filter_desc,     bm_fx_filter_create,     false },
    { &bm_fx_limiter_desc,    bm_fx_limiter_create,    false },
    { &bm_fx_multiband_desc,  bm_fx_multiband_create,  true },
    { &bm_fx_compressor_desc, bm_fx_compressor_create, true },
    { &bm_fx_glue_desc,       bm_fx_glue_create,       true },
    { &bm_fx_delayverb_desc,  bm_fx_delayverb_create,  false },
    { &bm_fx_resonator_desc,  bm_fx_resonator_create,  false },
    { &bm_fx_contour_desc,    bm_fx_contour_create,    false },
};
#define FX_COUNT (sizeof fx_registry / sizeof fx_registry[0])

unsigned bm_fx_count(void)
{
    return (unsigned)FX_COUNT;
}

const bm_fx_desc *bm_fx_at(unsigned i)
{
    return i < FX_COUNT ? fx_registry[i].desc : NULL;
}

const bm_fx_desc *bm_fx_find(const char *type)
{
    if (!type) return NULL;
    for (unsigned i = 0; i < FX_COUNT; i++) {
        if (strcmp(fx_registry[i].desc->type, type) == 0) return fx_registry[i].desc;
    }
    return NULL;
}

bool bm_fx_sidechain(const bm_fx_desc *desc)
{
    for (unsigned i = 0; desc && i < FX_COUNT; i++)
        if (fx_registry[i].desc == desc) return fx_registry[i].sidechain;
    return false;
}

bm_processor *bm_fx_create(const char *type)
{
    if (!type) return NULL;
    for (unsigned i = 0; i < FX_COUNT; i++) {
        if (strcmp(fx_registry[i].desc->type, type) == 0) return fx_registry[i].create();
    }
    return NULL;
}

/* ---- the shared half of a device ------------------------------------------ */

static uint32_t all_params(const bm_fx_desc *d)
{
    return d->n_params >= 32 ? 0xFFFFFFFFu : (1u << d->n_params) - 1u;
}

fx_base *fx_new(size_t size, const bm_fx_desc *desc, const fx_ops *ops,
                const bm_processor_vtbl *vt)
{
    fx_base *b = calloc(1, size);
    if (!b) return NULL;
    b->proc.vt = vt;
    b->desc = desc;
    b->ops = ops;
    for (unsigned i = 0; i < desc->n_params && i < BM_FX_MAX_PARAMS; i++) b->param[i] = desc->params[i].def;
    b->tick_pos = FX_TICK;
    return b;
}

int fx_prepare(bm_processor *p, const bm_proc_setup *setup)
{
    fx_base *b = (fx_base *)p;
    if (!b || !setup) return BM_ERR_INVALID;
    if (setup->sample_rate < FX_MIN_RATE || setup->sample_rate > FX_MAX_RATE) return BM_ERR_INVALID;
    if (setup->channels < 1 || setup->channels > FX_MAX_CH) return BM_ERR_INVALID;
    if (b->ops->release) b->ops->release(b);
    b->prepared = false;
    b->rate = setup->sample_rate;
    b->fs = (float)setup->sample_rate;
    b->channels = setup->channels;
    b->ramp_ticks = (uint32_t)(FX_RAMP_S * b->fs / (float)FX_TICK + 0.5f);
    if (b->ramp_ticks < 1) b->ramp_ticks = 1;
    b->latency = 0;
    if (b->ops->alloc) {
        int err = b->ops->alloc(b);
        if (err != BM_OK) return err;
    }
    b->prepared = true;
    fx_reset(p);
    return BM_OK;
}

void fx_reset(bm_processor *p)
{
    fx_base *b = (fx_base *)p;
    if (!b->prepared) return;
    b->ops->clear(b);
    b->ops->tick(b, all_params(b->desc), true);
    b->changed = 0;
    b->tick_pos = FX_TICK;
}

/* Both process calls: key NULL (key_ch 0) = the detector reads io. */
static void fx_process_all(fx_base *b, bm_sample_t *const *io, uint32_t channels,
                           const bm_sample_t *const *key, uint32_t key_ch, uint32_t nframes)
{
    if (!b->prepared || !io || channels == 0) return;
    if (channels > FX_MAX_CH) channels = FX_MAX_CH;
    if (!key) key_ch = 0;
    if (key_ch > FX_MAX_CH) key_ch = FX_MAX_CH;
    b->key_ch = key_ch;
    float *seg[FX_MAX_CH];
    uint32_t done = 0;
    while (done < nframes) {
        if (b->tick_pos >= FX_TICK) {
            b->ops->tick(b, b->changed, false);
            b->changed = 0;
            b->tick_pos = 0;
        }
        uint32_t n = FX_TICK - b->tick_pos;
        if (n > nframes - done) n = nframes - done;
        for (uint32_t c = 0; c < channels; c++) seg[c] = io[c] + done;
        for (uint32_t c = 0; c < key_ch; c++) b->key[c] = key[c] + done;
        b->ops->run(b, seg, channels, n, b->tick_pos);
        b->tick_pos += n;
        done += n;
    }
    b->key_ch = 0;
}

void fx_process(bm_processor *p, bm_sample_t *const *io, uint32_t channels, uint32_t nframes)
{
    fx_process_all((fx_base *)p, io, channels, NULL, 0, nframes);
}

void fx_process_keyed(bm_processor *p, bm_sample_t *const *io, uint32_t channels,
                      const bm_sample_t *const *key, uint32_t key_channels, uint32_t nframes)
{
    fx_process_all((fx_base *)p, io, channels, key, key_channels, nframes);
}

void fx_process_metered(bm_processor *p, bm_sample_t *const *io, uint32_t channels,
                        const bm_sample_t *const *key, uint32_t key_channels,
                        uint32_t nframes, bm_dynamics_meter *out)
{
    fx_base *b = (fx_base *)p;
    *out = (bm_dynamics_meter){ .min_gain = 1.0f };
    if (!b->prepared || !io || channels == 0) return;
    if (channels > FX_MAX_CH) channels = FX_MAX_CH;
    for (uint32_t c = 0; c < channels; c++) out->input = fx_peak(io[c], nframes, out->input);
    b->meter = out;
    fx_process_all(b, io, channels, key, key_channels, nframes);
    b->meter = NULL;
    for (uint32_t c = 0; c < channels; c++) out->output = fx_peak(io[c], nframes, out->output);
}

void fx_set_param(bm_processor *p, uint32_t param, float value)
{
    fx_base *b = (fx_base *)p;
    if (param >= b->desc->n_params || param >= BM_FX_MAX_PARAMS || isnan(value)) return;
    const bm_fx_param_desc *d = &b->desc->params[param];
    if (value < d->min) value = d->min;
    if (value > d->max) value = d->max;
    if (d->kind[0] == 'b' || d->kind[0] == 'e') value = floorf(value + 0.5f);
    if (value == b->param[param]) return;
    b->param[param] = value;
    b->changed |= 1u << param;
}

uint32_t fx_latency(bm_processor *p)
{
    fx_base *b = (fx_base *)p;
    return b->prepared ? b->latency : 0;
}

void fx_destroy(bm_processor *p)
{
    fx_base *b = (fx_base *)p;
    if (!b) return;
    if (b->ops->release) b->ops->release(b);
    free(b);
}

/* ---- the state-variable filter -------------------------------------------- */

void fx_svf_set(fx_svf *c, float fs, float f, float q)
{
    if (f > 0.45f * fs) f = 0.45f * fs;
    if (f < 1.0f) f = 1.0f;
    float g = tanf(3.14159265f * f / fs);
    c->k = 1.0f / q;
    c->a1 = 1.0f / (1.0f + g * (g + c->k));
    c->a2 = g * c->a1;
    c->a3 = g * c->a2;
}

void fx_svf_hp(const fx_svf *c, fx_svf_state *s, const float *in, float *out, uint32_t n)
{
    float ic1 = s->ic1, ic2 = s->ic2;
    for (uint32_t i = 0; i < n; i++) {
        float x = in[i];
        FX_SVF_TICK(c, x)
        out[i] = x - c->k * v1 - v2;
    }
    s->ic1 = ic1;
    s->ic2 = ic2;
}

void fx_svf_lp(const fx_svf *c, fx_svf_state *s, const float *in, float *out, uint32_t n)
{
    float ic1 = s->ic1, ic2 = s->ic2;
    for (uint32_t i = 0; i < n; i++) {
        FX_SVF_TICK(c, in[i])
        (void)v1;
        out[i] = v2;
    }
    s->ic1 = ic1;
    s->ic2 = ic2;
}

void fx_svf_ap(const fx_svf *c, fx_svf_state *s, const float *in, float *out, uint32_t n)
{
    float ic1 = s->ic1, ic2 = s->ic2;
    const float k2 = 2.0f * c->k;
    for (uint32_t i = 0; i < n; i++) {
        float x = in[i];
        FX_SVF_TICK(c, x)
        (void)v2;
        out[i] = x - k2 * v1;
    }
    s->ic1 = ic1;
    s->ic2 = ic2;
}

void fx_svf_split(const fx_svf *c, fx_svf_state *s, const float *in, float *lo, float *hi, uint32_t n)
{
    float ic1 = s->ic1, ic2 = s->ic2;
    for (uint32_t i = 0; i < n; i++) {
        float x = in[i];
        FX_SVF_TICK(c, x)
        lo[i] = v2;
        hi[i] = x - c->k * v1 - v2;
    }
    s->ic1 = ic1;
    s->ic2 = ic2;
}
