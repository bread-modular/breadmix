/*
 * bm_ring.h - lock-free single-producer / single-consumer byte ring buffer.
 *
 * SHARED, FROZEN (phase 1).  Implemented in src/core/ring.c, tested in
 * tests/test_ring.c.
 *
 * Exactly one thread may write and exactly one thread may read; they may be
 * different threads and need no lock.  No function here blocks, allocates or
 * makes a system call (except create / destroy), so both ends are safe on
 * the realtime audio thread.
 *
 * Used for: audio from the RT thread to the disk writer, audio from the disk
 * reader to the RT thread, a second sound card's capture thread into the
 * drift resampler, meter snapshots to the server.
 *
 * Which thread may call what:
 *   producer   bm_ring_write*, bm_ring_wtx_*, bm_ring_write_avail
 *   consumer   bm_ring_read*, bm_ring_peek, bm_ring_skip, bm_ring_rtx_*,
 *              bm_ring_read_avail
 *   either     bm_ring_capacity
 * bm_ring_read_avail and bm_ring_write_avail may also be called by any other
 * thread (a status display); the value may already be out of date.
 */
#ifndef BREADMIX_BM_RING_H
#define BREADMIX_BM_RING_H

#include "bm_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct bm_ring bm_ring;

/*
 * Creates a ring that holds at least `min_capacity` bytes (rounded up to a
 * power of two).  Returns NULL when out of memory or min_capacity is 0.
 * Not RT-safe.
 */
bm_ring *bm_ring_create(size_t min_capacity);

/* Frees the ring.  NULL is allowed.  Not RT-safe. */
void bm_ring_destroy(bm_ring *r);

/* The capacity in bytes (a power of two). */
size_t bm_ring_capacity(bm_ring *r);

/* Bytes that can be read now / written now. */
size_t bm_ring_read_avail(bm_ring *r);
size_t bm_ring_write_avail(bm_ring *r);

/*
 * Empties the ring.  Only when neither end is in use (for example between
 * two takes, with the audio stream stopped).
 */
void bm_ring_reset(bm_ring *r);

/* ---- whole records: all or nothing ------------------------------------ */

/* Writes n bytes, or nothing and returns false when they do not fit. */
bool bm_ring_write(bm_ring *r, const void *data, size_t n);

/* Reads n bytes, or nothing and returns false when fewer are available. */
bool bm_ring_read(bm_ring *r, void *out, size_t n);

/* Like bm_ring_read but leaves the bytes in the ring. */
bool bm_ring_peek(bm_ring *r, void *out, size_t n);

/* Drops up to n bytes; returns how many were dropped. */
size_t bm_ring_skip(bm_ring *r, size_t n);

/* Reads up to `max` bytes; returns how many were read (0 when empty). */
size_t bm_ring_read_some(bm_ring *r, void *out, size_t max);

/* ---- transactions: one record made of several pieces ------------------
 *
 * The recorder writes one record per audio block: a small header followed
 * by the samples of every armed channel, each from a different buffer.  The
 * reader must see either the whole record or none of it.
 *
 *     bm_ring_tx tx;
 *     if (!bm_ring_wtx_begin(r, &tx, total_bytes)) { dropped++; return; }
 *     bm_ring_wtx_put(r, &tx, &hdr, sizeof hdr);
 *     for (c = 0; c < n; c++) bm_ring_wtx_put(r, &tx, chan[c], bytes);
 *     bm_ring_wtx_commit(r, &tx);        (now the reader can see it)
 *
 * The reading side is symmetric (rtx_begin / rtx_get / rtx_commit).  A
 * transaction that is never committed leaves the ring as it was.  One
 * transaction at a time per side.
 */
typedef struct bm_ring_tx {
    size_t pos;   /* next byte position (free-running index) */
    size_t end;   /* position after the last byte of the transaction */
} bm_ring_tx;

/* Starts a write of exactly `total` bytes; false when they do not fit. */
bool bm_ring_wtx_begin(bm_ring *r, bm_ring_tx *tx, size_t total);
/* Appends n bytes.  Bytes beyond the `total` given to begin are ignored. */
void bm_ring_wtx_put(bm_ring *r, bm_ring_tx *tx, const void *data, size_t n);
/* Publishes the bytes put so far. */
void bm_ring_wtx_commit(bm_ring *r, bm_ring_tx *tx);

/* Starts a read of exactly `total` bytes; false when fewer are available. */
bool bm_ring_rtx_begin(bm_ring *r, bm_ring_tx *tx, size_t total);
/* Copies out the next n bytes.  `out` may be NULL to skip them. */
void bm_ring_rtx_get(bm_ring *r, bm_ring_tx *tx, void *out, size_t n);
/* Consumes the bytes got so far. */
void bm_ring_rtx_commit(bm_ring *r, bm_ring_tx *tx);

/* ---- zero copy ----------------------------------------------------------
 *
 * The readable (or writable) bytes as at most two spans of the ring's own
 * memory: the disk thread hands them straight to write() without copying.
 * After using the first k bytes call the matching advance function.
 */
typedef struct bm_ring_span {
    void  *ptr;
    size_t len;
} bm_ring_span;

/* Fills v[0], v[1] with the readable bytes; returns their total length. */
size_t bm_ring_read_vec(bm_ring *r, bm_ring_span v[2]);
/* Consumes n bytes (n <= the total bm_ring_read_vec returned). */
void bm_ring_read_advance(bm_ring *r, size_t n);

/* Fills v[0], v[1] with the writable space; returns its total length. */
size_t bm_ring_write_vec(bm_ring *r, bm_ring_span v[2]);
/* Publishes n bytes (n <= the total bm_ring_write_vec returned). */
void bm_ring_write_advance(bm_ring *r, size_t n);

#ifdef __cplusplus
}
#endif

#endif /* BREADMIX_BM_RING_H */
