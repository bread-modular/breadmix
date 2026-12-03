/*
 * ctl.c - SPSC queue of control messages (see bm_ctl.h).
 *
 * Same scheme as ring.c, with message slots instead of bytes: free-running
 * head / tail counters, the producer owns head, the consumer owns tail.
 */
#include "breadmix/bm_ctl.h"

#include "breadmix/bm_util.h"

#include <stdatomic.h>
#include <stdlib.h>

struct bm_ctlq {
    bm_ctl_msg *buf;
    uint32_t    cap;
    uint32_t    mask;
    char                 pad0[64];
    atomic_uint_fast32_t head;      /* producer */
    atomic_uint_fast64_t dropped;   /* producer */
    char                 pad1[64];
    atomic_uint_fast32_t tail;      /* consumer */
    char                 pad2[64];
};

bm_ctlq *bm_ctlq_create(uint32_t min_capacity)
{
    if (min_capacity == 0 || min_capacity > (1u << 24)) return NULL;

    uint32_t cap = 2;
    while (cap < min_capacity) cap <<= 1;

    bm_ctlq *q = calloc(1, sizeof *q);
    if (!q) return NULL;
    q->buf = calloc(cap, sizeof *q->buf);
    if (!q->buf) {
        free(q);
        return NULL;
    }
    /* calloc touches nothing: the pages are made here, not by whichever
     * thread comes to them first. */
    bm_mem_touch(q->buf, (size_t)cap * sizeof *q->buf);
    bm_mem_touch(q, sizeof *q);
    q->cap = cap;
    q->mask = cap - 1;
    atomic_init(&q->head, 0);
    atomic_init(&q->tail, 0);
    atomic_init(&q->dropped, 0);
    return q;
}

void bm_ctlq_destroy(bm_ctlq *q)
{
    if (!q) return;
    free(q->buf);
    free(q);
}

bool bm_ctlq_push(bm_ctlq *q, const bm_ctl_msg *msg)
{
    uint32_t head = (uint32_t)atomic_load_explicit(&q->head, memory_order_relaxed);
    uint32_t tail = (uint32_t)atomic_load_explicit(&q->tail, memory_order_acquire);
    if ((uint32_t)(head - tail) >= q->cap) {
        atomic_fetch_add_explicit(&q->dropped, 1, memory_order_relaxed);
        return false;
    }
    q->buf[head & q->mask] = *msg;
    atomic_store_explicit(&q->head, (uint32_t)(head + 1), memory_order_release);
    return true;
}

bool bm_ctlq_push_n(bm_ctlq *q, const bm_ctl_msg *msgs, uint32_t n)
{
    uint32_t head = (uint32_t)atomic_load_explicit(&q->head, memory_order_relaxed);
    uint32_t tail = (uint32_t)atomic_load_explicit(&q->tail, memory_order_acquire);
    if (n > q->cap || (uint32_t)(head - tail) > q->cap - n) {
        atomic_fetch_add_explicit(&q->dropped, n, memory_order_relaxed);
        return false;
    }
    for (uint32_t i = 0; i < n; i++) q->buf[(head + i) & q->mask] = msgs[i];
    /* One store announces them all. */
    atomic_store_explicit(&q->head, (uint32_t)(head + n), memory_order_release);
    return true;
}

const bm_ctl_msg *bm_ctlq_peek(bm_ctlq *q)
{
    uint32_t tail = (uint32_t)atomic_load_explicit(&q->tail, memory_order_relaxed);
    uint32_t head = (uint32_t)atomic_load_explicit(&q->head, memory_order_acquire);
    if (head == tail) return NULL;
    return &q->buf[tail & q->mask];
}

void bm_ctlq_discard(bm_ctlq *q)
{
    uint32_t tail = (uint32_t)atomic_load_explicit(&q->tail, memory_order_relaxed);
    uint32_t head = (uint32_t)atomic_load_explicit(&q->head, memory_order_acquire);
    if (head == tail) return;
    atomic_store_explicit(&q->tail, (uint32_t)(tail + 1), memory_order_release);
}

bool bm_ctlq_pop(bm_ctlq *q, bm_ctl_msg *out)
{
    const bm_ctl_msg *m = bm_ctlq_peek(q);
    if (!m) return false;
    *out = *m;
    bm_ctlq_discard(q);
    return true;
}

uint32_t bm_ctlq_count(bm_ctlq *q)
{
    /* tail first, then clamp: see bm_ring_read_avail. */
    uint32_t tail = (uint32_t)atomic_load_explicit(&q->tail, memory_order_acquire);
    uint32_t head = (uint32_t)atomic_load_explicit(&q->head, memory_order_acquire);
    uint32_t n = (uint32_t)(head - tail);
    return n > q->cap ? q->cap : n;
}

uint32_t bm_ctlq_capacity(bm_ctlq *q)
{
    return q->cap;
}

uint64_t bm_ctlq_dropped(bm_ctlq *q)
{
    return (uint64_t)atomic_load_explicit(&q->dropped, memory_order_relaxed);
}
