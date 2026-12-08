/* The built-in catalog. No audio-thread code or runtime registration. */
#include "breadmix/bm_fx.h"

#include <string.h>

/* An alternative manifest can be used to test a candidate catalog. */
#ifndef BM_FX_CATALOG
#define BM_FX_CATALOG "registry.def"
#endif

#define FX_MODULE(name) extern const bm_fx_module bm_fx_##name##_module;
#include BM_FX_CATALOG
#undef FX_MODULE

static const bm_fx_module *const modules[] = {
#define FX_MODULE(name) &bm_fx_##name##_module,
#include BM_FX_CATALOG
#undef FX_MODULE
};
#define FX_COUNT (sizeof modules / sizeof modules[0])

static const bm_fx_module *find_module(const char *type)
{
    if (type) for (unsigned i = 0; i < FX_COUNT; i++) {
        if (strcmp(modules[i]->desc.type, type) == 0) return modules[i];
    }
    return NULL;
}

unsigned bm_fx_count(void)
{
    return (unsigned)FX_COUNT;
}

const bm_fx_desc *bm_fx_at(unsigned i)
{
    return i < FX_COUNT ? &modules[i]->desc : NULL;
}

const bm_fx_desc *bm_fx_find(const char *type)
{
    const bm_fx_module *module = find_module(type);
    return module ? &module->desc : NULL;
}

bool bm_fx_sidechain(const bm_fx_desc *desc)
{
    for (unsigned i = 0; desc && i < FX_COUNT; i++) {
        if (&modules[i]->desc == desc) return modules[i]->vt->process_keyed != NULL;
    }
    return false;
}

bm_processor *bm_fx_create(const char *type)
{
    return bm_fx_instantiate(find_module(type));
}
