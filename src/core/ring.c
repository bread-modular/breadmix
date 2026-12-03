/*
 * ring.c - lock-free SPSC byte ring (see bm_ring.h).
 *
 * `head` is the position the producer writes next, `tail` the position the
 * consumer reads next.  Both are free-running counters: they are never
 * reduced modulo the capacity, only masked when they index the buffer, so
 * head - tail is always the number of readable bytes, also after size_t
 * wraps (the capacity is a power of two and so divides 2^N).
 *
 * The producer is the only writer of `head`, the consumer the only writer of
 * `tail`.  A store with memory_order_release after the memcpy and a load
 * with memory_order_acquire on the other side make the copied bytes visible
 * before the index that announces them.
 */
#include "breadmix/bm_ring.h"

#include "breadmix/bm_util.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#define BM_CACHE_LINE 64

struct bm_ring {
    uint8_t *buf;
    size_t   cap;
    size_t   mask;
    /* The two indices live on cache lines of their own, away from each
     * other and from the read-only fields above (no false sharing). */
    char          pad0[BM_CACHE_LINE];
    atomic_size_t head;
    char          pad1[BM_CACHE_LINE - sizeof(atomic_size_t)];
    atomic_size_t tail;
    char          pad2[BM_CACHE_LINE - sizeof(atomic_size_t)];
};

bm_ring *bm_ring_create(size_t min_capacity)
{
    if (min_capacity == 0 || min_capacity > (SIZE_MAX >> 1)) return NULL;

    size_t cap = 16;
    while (cap < min_capacity) cap <<= 1;

    bm_ring *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->buf = malloc(cap);
    if (!r->buf) {
        free(r);
        return NULL;
    }
    /* Every page now, so that the RT thread never takes a page fault on
     * first use.  (The memset alone does not do it: the compiler makes a
     * calloc of malloc + memset, and calloc touches nothing.) */
    memset(r->buf, 0, cap);
    bm_mem_touch(r->buf, cap);
    bm_mem_touch(r, sizeof *r);
    r->cap = cap;
    r->mask = cap - 1;
    atomic_init(&r->head, 0);
    atomic_init(&r->tail, 0);
    return r;
}

void bm_ring_destroy(bm_ring *r)
{
    if (!r) return;
    free(r->buf);
    free(r);
}

size_t bm_ring_capacity(bm_ring *r)
{
    return r->cap;
}

size_t bm_ring_read_avail(bm_ring *r)
{
    /* tail first: head only grows, so head - tail cannot go negative even
     * when a third thread (a status display) asks while both ends run.  It
     * can then overshoot the capacity for a moment, hence the clamp. */
    size_t tail = atomic_load_explicit(&r->tail, memory_order_acquire);
    size_t head = atomic_load_explicit(&r->head, memory_order_acquire);
    size_t n = head - tail;
    return n > r->cap ? r->cap : n;
}

size_t bm_ring_write_avail(bm_ring *r)
{
    return r->cap - bm_ring_read_avail(r);
}

void bm_ring_reset(bm_ring *r)
{
    atomic_store_explicit(&r->head, 0, memory_order_release);
    atomic_store_explicit(&r->tail, 0, memory_order_release);
}

static void copy_in(bm_ring *r, size_t pos, const void *data, size_t n)
{
    if (n == 0) return;
    size_t off = pos & r->mask;
    size_t first = r->cap - off;
    if (first > n) first = n;
    memcpy(r->buf + off, data, first);
    if (n > first) memcpy(r->buf, (const uint8_t *)data + first, n - first);
}

static void copy_out(bm_ring *r, size_t pos, void *out, size_t n)
{
    if (n == 0) return;
    size_t off = pos & r->mask;
    size_t first = r->cap - off;
    if (first > n) first = n;
    memcpy(out, r->buf + off, first);
    if (n > first) memcpy((uint8_t *)out + first, r->buf, n - first);
}

/* ---- whole records ----------------------------------------------------- */

bool bm_ring_write(bm_ring *r, const void *data, size_t n)
{
    size_t head = atomic_load_explicit(&r->head, memory_order_relaxed);
    size_t tail = atomic_load_explicit(&r->tail, memory_order_acquire);
    if (r->cap - (head - tail) < n) return false;
    copy_in(r, head, data, n);
    atomic_store_explicit(&r->head, head + n, memory_order_release);
    return true;
}

bool bm_ring_peek(bm_ring *r, void *out, size_t n)
{
    size_t tail = atomic_load_explicit(&r->tail, memory_order_relaxed);
    size_t head = atomic_load_explicit(&r->head, memory_order_acquire);
    if (head - tail < n) return false;
    copy_out(r, tail, out, n);
    return true;
}

bool bm_ring_read(bm_ring *r, void *out, size_t n)
{
    size_t tail = atomic_load_explicit(&r->tail, memory_order_relaxed);
    size_t head = atomic_load_explicit(&r->head, memory_order_acquire);
    if (head - tail < n) return false;
    copy_out(r, tail, out, n);
    atomic_store_explicit(&r->tail, tail + n, memory_order_release);
    return true;
}

size_t bm_ring_skip(bm_ring *r, size_t n)
{
    size_t tail = atomic_load_explicit(&r->tail, memory_order_relaxed);
    size_t head = atomic_load_explicit(&r->head, memory_order_acquire);
    size_t avail = head - tail;
    if (n > avail) n = avail;
    atomic_store_explicit(&r->tail, tail + n, memory_order_release);
    return n;
}

size_t bm_ring_read_some(bm_ring *r, void *out, size_t max)
{
    size_t tail = atomic_load_explicit(&r->tail, memory_order_relaxed);
    size_t head = atomic_load_explicit(&r->head, memory_order_acquire);
    size_t n = head - tail;
    if (n > max) n = max;
    if (n == 0) return 0;
    copy_out(r, tail, out, n);
    atomic_store_explicit(&r->tail, tail + n, memory_order_release);
    return n;
}

/* ---- transactions ------------------------------------------------------ */

bool bm_ring_wtx_begin(bm_ring *r, bm_ring_tx *tx, size_t total)
{
    size_t head = atomic_load_explicit(&r->head, memory_order_relaxed);
    size_t tail = atomic_load_explicit(&r->tail, memory_order_acquire);
    if (r->cap - (head - tail) < total) return false;
    tx->pos = head;
    tx->end = head + total;
    return true;
}

void bm_ring_wtx_put(bm_ring *r, bm_ring_tx *tx, const void *data, size_t n)
{
    size_t left = tx->end - tx->pos;
    if (n > left) n = left;
    copy_in(r, tx->pos, data, n);
    tx->pos += n;
}

void bm_ring_wtx_commit(bm_ring *r, bm_ring_tx *tx)
{
    atomic_store_explicit(&r->head, tx->pos, memory_order_release);
    tx->end = tx->pos;
}

bool bm_ring_rtx_begin(bm_ring *r, bm_ring_tx *tx, size_t total)
{
    size_t tail = atomic_load_explicit(&r->tail, memory_order_relaxed);
    size_t head = atomic_load_explicit(&r->head, memory_order_acquire);
    if (head - tail < total) return false;
    tx->pos = tail;
    tx->end = tail + total;
    return true;
}

void bm_ring_rtx_get(bm_ring *r, bm_ring_tx *tx, void *out, size_t n)
{
    size_t left = tx->end - tx->pos;
    if (n > left) n = left;
    if (out) copy_out(r, tx->pos, out, n);
    tx->pos += n;
}

void bm_ring_rtx_commit(bm_ring *r, bm_ring_tx *tx)
{
    atomic_store_explicit(&r->tail, tx->pos, memory_order_release);
    tx->end = tx->pos;
}

/* ---- zero copy --------------------------------------------------------- */

static size_t make_spans(bm_ring *r, size_t pos, size_t n, bm_ring_span v[2])
{
    size_t off = pos & r->mask;
    size_t first = r->cap - off;
    if (first > n) first = n;
    v[0].ptr = r->buf + off;
    v[0].len = first;
    v[1].ptr = r->buf;
    v[1].len = n - first;
    return n;
}

size_t bm_ring_read_vec(bm_ring *r, bm_ring_span v[2])
{
    size_t tail = atomic_load_explicit(&r->tail, memory_order_relaxed);
    size_t head = atomic_load_explicit(&r->head, memory_order_acquire);
    return make_spans(r, tail, head - tail, v);
}

void bm_ring_read_advance(bm_ring *r, size_t n)
{
    size_t tail = atomic_load_explicit(&r->tail, memory_order_relaxed);
    atomic_store_explicit(&r->tail, tail + n, memory_order_release);
}

size_t bm_ring_write_vec(bm_ring *r, bm_ring_span v[2])
{
    size_t head = atomic_load_explicit(&r->head, memory_order_relaxed);
    size_t tail = atomic_load_explicit(&r->tail, memory_order_acquire);
    return make_spans(r, head, r->cap - (head - tail), v);
}

void bm_ring_write_advance(bm_ring *r, size_t n)
{
    size_t head = atomic_load_explicit(&r->head, memory_order_relaxed);
    atomic_store_explicit(&r->head, head + n, memory_order_release);
}
