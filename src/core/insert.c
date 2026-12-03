/*
 * insert.c - insert chain helpers (see bm_insert.h).  All RT-safe.
 */
#include "breadmix/bm_insert.h"

void bm_insert_chain_init(bm_insert_chain *c)
{
    for (uint32_t i = 0; i < BM_MAX_INSERTS; i++) {
        c->slot[i].proc = NULL;
        c->slot[i].bypass = false;
    }
}

void bm_insert_chain_process(bm_insert_chain *c, bm_sample_t *const *io,
                             uint32_t channels, uint32_t nframes)
{
    for (uint32_t i = 0; i < BM_MAX_INSERTS; i++) {
        bm_processor *p = c->slot[i].proc;
        if (p && !c->slot[i].bypass) p->vt->process(p, io, channels, nframes);
    }
}

bm_processor *bm_insert_chain_set(bm_insert_chain *c, uint32_t slot, bm_processor *proc)
{
    if (slot >= BM_MAX_INSERTS) return proc;
    bm_processor *old = c->slot[slot].proc;
    c->slot[slot].proc = proc;
    return old;
}

void bm_insert_chain_bypass(bm_insert_chain *c, uint32_t slot, bool bypass)
{
    if (slot >= BM_MAX_INSERTS) return;
    bm_processor *p = c->slot[slot].proc;
    if (p && c->slot[slot].bypass && !bypass && p->vt->reset) p->vt->reset(p);
    c->slot[slot].bypass = bypass;
}

void bm_insert_chain_set_param(bm_insert_chain *c, uint32_t slot, uint32_t param, float value)
{
    if (slot >= BM_MAX_INSERTS) return;
    bm_processor *p = c->slot[slot].proc;
    if (p && p->vt->set_param) p->vt->set_param(p, param, value);
}

void bm_insert_chain_reset(bm_insert_chain *c)
{
    for (uint32_t i = 0; i < BM_MAX_INSERTS; i++) {
        bm_processor *p = c->slot[i].proc;
        if (p && p->vt->reset) p->vt->reset(p);
    }
}

uint32_t bm_insert_chain_latency(const bm_insert_chain *c)
{
    uint32_t total = 0;
    for (uint32_t i = 0; i < BM_MAX_INSERTS; i++) {
        bm_processor *p = c->slot[i].proc;
        if (p && !c->slot[i].bypass && p->vt->latency_frames) total += p->vt->latency_frames(p);
    }
    return total;
}
