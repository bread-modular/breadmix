#include "breadmix/bm_insert.h"

#include <stddef.h>

void bm_insert_pool_init(bm_insert_pool *pool)
{
    pool->free = NULL;
    for (uint32_t i = 0; i < BM_INSERT_CAPACITY; i++) {
        pool->nodes[i].next = pool->free;
        pool->free = &pool->nodes[i];
    }
}

void bm_insert_chain_init(bm_insert_chain *c, bm_insert_pool *pool)
{
    c->pool = pool;
    c->head = NULL;
}

static bm_insert_slot **find_link(bm_insert_chain *c, uint32_t slot)
{
    bm_insert_slot **link = &c->head;
    while (*link && (*link)->index < slot) link = &(*link)->next;
    return link;
}

bm_insert_slot *bm_insert_chain_find(bm_insert_chain *c, uint32_t slot)
{
    bm_insert_slot *s = *find_link(c, slot);
    return s && s->index == slot ? s : NULL;
}

void bm_insert_chain_process(bm_insert_chain *c, bm_sample_t *const *io,
                             uint32_t channels, uint32_t nframes)
{
    for (bm_insert_slot *s = c->head; s; s = s->next)
        if (!s->bypass) s->proc->vt->process(s->proc, io, channels, nframes);
}

bm_processor *bm_insert_chain_set(bm_insert_chain *c, uint32_t slot, bm_processor *proc)
{
    if (slot >= BM_MAX_INSERTS) return proc;
    bm_insert_slot **link = find_link(c, slot);
    bm_insert_slot *s = *link;
    if (s && s->index == slot) {
        bm_processor *old = s->proc;
        if (proc) {
            s->proc = proc;
        } else {
            *link = s->next;
            s->next = c->pool->free;
            c->pool->free = s;
        }
        return old;
    }
    if (!proc || !c->pool->free) return proc;
    bm_insert_slot *fresh = c->pool->free;
    c->pool->free = fresh->next;
    *fresh = (bm_insert_slot){ .next = s, .proc = proc, .index = (uint8_t)slot };
    *link = fresh;
    return NULL;
}

void bm_insert_chain_bypass(bm_insert_chain *c, uint32_t slot, bool bypass)
{
    bm_insert_slot *s = bm_insert_chain_find(c, slot);
    if (!s) return;
    if (s->bypass && !bypass && s->proc->vt->reset) s->proc->vt->reset(s->proc);
    s->bypass = bypass;
}

void bm_insert_chain_set_param(bm_insert_chain *c, uint32_t slot, uint32_t param, float value)
{
    bm_insert_slot *s = bm_insert_chain_find(c, slot);
    if (s && s->proc->vt->set_param) s->proc->vt->set_param(s->proc, param, value);
}

void bm_insert_chain_reset(bm_insert_chain *c)
{
    for (bm_insert_slot *s = c->head; s; s = s->next)
        if (s->proc->vt->reset) s->proc->vt->reset(s->proc);
}

uint32_t bm_insert_chain_latency(const bm_insert_chain *c)
{
    uint32_t total = 0;
    for (const bm_insert_slot *s = c->head; s; s = s->next)
        if (!s->bypass && s->proc->vt->latency_frames) total += s->proc->vt->latency_frames(s->proc);
    return total;
}
