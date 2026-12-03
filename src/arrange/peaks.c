/* peaks.c - see peaks.h. */
#include "peaks.h"

#include "breadmix/bm_rf64.h"
#include "breadmix/bm_util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RAW_BYTES   (256u << 10) /* audio read in one go */
#define BIN_BYTES   4u           /* one min/max pair of one channel */
#define OUT_BINS    1024u        /* bins buffered per level before a write */

enum { FLAG_COMPLETE = 1u << 0 };

/* ------------------------------------------------------------------------
 * Little-endian, and samples
 * --------------------------------------------------------------------- */

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void put64(uint8_t *p, uint64_t v)
{
    put32(p, (uint32_t)v);
    put32(p + 4, (uint32_t)(v >> 32));
}

static int32_t sample_at(const uint8_t *p, uint16_t bytes)
{
    if (bytes == 2) return (int16_t)(uint16_t)((unsigned)p[0] | (unsigned)p[1] << 8);
    uint32_t u = (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16;
    return (int32_t)(u ^ 0x800000u) - 0x800000;
}

int16_t bm_pk_floor16(int32_t v, uint16_t bytes)
{
    if (bytes == 2) return (int16_t)v;
    /* floor(v / 256) without relying on the sign of a shift */
    int32_t q = v / 256;
    if (v % 256 < 0) q--;
    return (int16_t)q;
}

int16_t bm_pk_ceil16(int32_t v, uint16_t bytes)
{
    if (bytes == 2) return (int16_t)v;
    int32_t q = v / 256;
    if (v % 256 > 0) q++;
    return (int16_t)(q > INT16_MAX ? INT16_MAX : q);
}

/* The minimum and maximum of n samples of one channel, `stride` bytes apart.
 * Two loops: the 24-bit one is where the time of a rebuild goes. */
static void scan(const uint8_t *p, size_t n, uint32_t stride, uint16_t bytes, int32_t *lo,
                 int32_t *hi)
{
    int32_t mn = *lo, mx = *hi;
    if (bytes == 2) {
        for (size_t i = 0; i < n; i++, p += stride) {
            const int32_t v = sample_at(p, 2);
            if (v < mn) mn = v;
            if (v > mx) mx = v;
        }
    } else {
        for (size_t i = 0; i < n; i++, p += stride) {
            const int32_t v = sample_at(p, 3);
            if (v < mn) mn = v;
            if (v > mx) mx = v;
        }
    }
    *lo = mn;
    *hi = mx;
}

/* ------------------------------------------------------------------------
 * The track file
 * --------------------------------------------------------------------- */

int bm_pk_audio_open(bm_pk_audio *a, const char *path)
{
    uint8_t head[BM_RF64_HEADER_BYTES];
    bm_wav_format fmt;
    bm_wav_ident id;
    memset(a, 0, sizeof *a);
    int rc = bm_file_open(&a->f, path, BM_FILE_READ);
    if (rc != BM_OK) return rc;
    int64_t n = bm_file_pread(a->f, head, sizeof head, 0);
    rc = n < 0 ? (int)n
               : n != (int64_t)sizeof head ? BM_ERR_FORMAT
                                           : bm_rf64_parse_header(head, &fmt, &id, NULL, NULL);
    if (rc != BM_OK) {
        bm_pk_audio_close(a);
        return rc;
    }
    a->sample_rate = fmt.sample_rate;
    a->channels = fmt.channels;
    a->bytes = (uint16_t)(fmt.bit_depth / 8);
    a->frame_bytes = (uint32_t)a->channels * a->bytes;
    a->track_id = id.track_id;
    memcpy(a->uuid, id.take_uuid, sizeof a->uuid);
    return BM_OK;
}

void bm_pk_audio_close(bm_pk_audio *a)
{
    bm_file_close(a->f);
    a->f = NULL;
}

int64_t bm_pk_audio_frames(const bm_pk_audio *a)
{
    int64_t size = bm_file_size(a->f);
    if (size < 0) return size;
    return size <= (int64_t)BM_RF64_HEADER_BYTES
               ? 0
               : (size - (int64_t)BM_RF64_HEADER_BYTES) / (int64_t)a->frame_bytes;
}

static int64_t read_frames(const bm_pk_audio *a, uint64_t frame, uint32_t n, uint8_t *buf)
{
    const size_t want = (size_t)n * a->frame_bytes;
    int64_t got = bm_file_pread(a->f, buf, want, BM_RF64_HEADER_BYTES + frame * a->frame_bytes);
    if (got < 0) return got;
    return got / (int64_t)a->frame_bytes;
}

/* ------------------------------------------------------------------------
 * The files of a cache
 * --------------------------------------------------------------------- */

static bool level_path(char *out, size_t len, const char *base, uint32_t L)
{
    int n = snprintf(out, len, "%s.p%u", base, (unsigned)L);
    return n > 0 && (size_t)n < len;
}

static void build_header(uint8_t h[BM_PK_HEADER], const bm_pk_audio *a, uint32_t L, uint32_t flags,
                         uint64_t frames)
{
    memset(h, 0, BM_PK_HEADER);
    memcpy(h, "BMPK", 4);
    put32(h + 4, BM_PK_FORMAT);
    put32(h + 8, BM_PK_HEADER);
    put32(h + 12, BM_PK_SHIFT(L));
    put32(h + 16, a->channels);
    put32(h + 20, flags);
    put64(h + 24, frames);
    put32(h + 32, a->track_id);
    put32(h + 36, a->sample_rate);
    memcpy(h + 40, a->uuid, 16);
}

static uint64_t bins_for(uint64_t frames, uint32_t L)
{
    const uint32_t sh = BM_PK_SHIFT(L);
    return (frames + ((1ull << sh) - 1)) >> sh;
}

bool bm_pk_valid(const char *base, const bm_pk_audio *a, uint64_t frames)
{
    for (uint32_t L = 0; L < BM_PK_LEVELS; L++) {
        char path[BM_PATH_LEN];
        uint8_t want[BM_PK_HEADER], have[BM_PK_HEADER];
        bm_file *f;
        if (!level_path(path, sizeof path, base, L) || bm_file_open(&f, path, BM_FILE_READ) != BM_OK)
            return false;
        build_header(want, a, L, FLAG_COMPLETE, frames);
        const int64_t size = bm_file_size(f);
        const bool ok = bm_file_pread(f, have, sizeof have, 0) == (int64_t)sizeof have &&
                        memcmp(have, want, sizeof have) == 0 &&
                        size == (int64_t)(BM_PK_HEADER + bins_for(frames, L) * a->channels * BIN_BYTES);
        bm_file_close(f);
        if (!ok) return false;
    }
    return true;
}

bool bm_pk_present(const char *base)
{
    for (uint32_t L = 0; L < BM_PK_LEVELS; L++) {
        char path[BM_PATH_LEN];
        if (!level_path(path, sizeof path, base, L) || bm_fs_stat(path, NULL) != BM_OK) return false;
    }
    return true;
}

/* ------------------------------------------------------------------------
 * Building
 * --------------------------------------------------------------------- */

typedef struct level {
    bm_file *f;
    uint64_t bins;                    /* given to the OS */
    uint32_t pending;                 /* in `out` */
    uint8_t *out;                     /* OUT_BINS bins of all channels */
    /* the bin being filled, from the level below (level 0: from samples) */
    int32_t  lo[2], hi[2];
    uint32_t count;                   /* frames (level 0) or bins in it */
} level;

struct bm_pk_builder {
    bm_pk_audio src;
    uint8_t    *raw;
    uint64_t    frames;               /* taken in */
    level       lv[BM_PK_LEVELS];
    bool        failed;
};

static void level_reset(level *l)
{
    for (int c = 0; c < 2; c++) {
        l->lo[c] = INT32_MAX;
        l->hi[c] = INT32_MIN;
    }
    l->count = 0;
}

static void builder_free(bm_pk_builder *b)
{
    for (uint32_t L = 0; L < BM_PK_LEVELS; L++) {
        bm_file_close(b->lv[L].f);
        free(b->lv[L].out);
    }
    bm_pk_audio_close(&b->src);
    free(b->raw);
    free(b);
}

void bm_pk_end(bm_pk_builder *b)
{
    if (b) builder_free(b);
}

int bm_pk_begin(bm_pk_builder **out, const char *audio_path, const char *base)
{
    *out = NULL;
    bm_pk_builder *b = calloc(1, sizeof *b);
    if (!b) return BM_ERR_NOMEM;
    int rc = bm_pk_audio_open(&b->src, audio_path);
    if (rc == BM_OK) {
        b->raw = malloc(RAW_BYTES);
        if (!b->raw) rc = BM_ERR_NOMEM;
    }
    for (uint32_t L = 0; rc == BM_OK && L < BM_PK_LEVELS; L++) {
        char path[BM_PATH_LEN];
        uint8_t h[BM_PK_HEADER];
        level *l = &b->lv[L];
        level_reset(l);
        l->out = malloc((size_t)OUT_BINS * b->src.channels * BIN_BYTES);
        if (!l->out) rc = BM_ERR_NOMEM;
        else if (!level_path(path, sizeof path, base, L)) rc = BM_ERR_INVALID;
        else rc = bm_file_open(&l->f, path, BM_FILE_READ | BM_FILE_WRITE | BM_FILE_CREATE | BM_FILE_TRUNC);
        if (rc == BM_OK) {
            build_header(h, &b->src, L, 0, 0);   /* not complete */
            rc = bm_file_pwrite(l->f, h, sizeof h, 0);
        }
    }
    if (rc != BM_OK) {
        builder_free(b);
        return rc;
    }
    *out = b;
    return BM_OK;
}

static int level_flush(bm_pk_builder *b, level *l)
{
    if (!l->pending) return BM_OK;
    const size_t bin = (size_t)b->src.channels * BIN_BYTES;
    int rc = bm_file_pwrite(l->f, l->out, l->pending * bin, BM_PK_HEADER + l->bins * bin);
    if (rc != BM_OK) return rc;
    l->bins += l->pending;
    l->pending = 0;
    return BM_OK;
}

/* Appends the bin that level L has just finished, and puts it into the next
 * level up. */
static int level_close(bm_pk_builder *b, uint32_t L)
{
    level *l = &b->lv[L];
    const uint16_t ch = b->src.channels;
    uint8_t *p = l->out + (size_t)l->pending * ch * BIN_BYTES;
    int16_t pair[2][2];
    for (uint16_t c = 0; c < ch; c++) {
        if (L == 0) {
            pair[c][0] = bm_pk_floor16(l->lo[c], b->src.bytes);
            pair[c][1] = bm_pk_ceil16(l->hi[c], b->src.bytes);
        } else {                                        /* 16 bits already */
            pair[c][0] = (int16_t)l->lo[c];
            pair[c][1] = (int16_t)l->hi[c];
        }
        for (int i = 0; i < 2; i++) {
            const uint16_t u = (uint16_t)pair[c][i];
            *p++ = (uint8_t)u;
            *p++ = (uint8_t)(u >> 8);
        }
    }
    level_reset(l);
    if (++l->pending == OUT_BINS) {
        int rc = level_flush(b, l);
        if (rc != BM_OK) return rc;
    }
    if (L + 1 == BM_PK_LEVELS) return BM_OK;

    level *up = &b->lv[L + 1];
    for (uint16_t c = 0; c < ch; c++) {
        if (pair[c][0] < up->lo[c]) up->lo[c] = pair[c][0];
        if (pair[c][1] > up->hi[c]) up->hi[c] = pair[c][1];
    }
    return ++up->count == 16 ? level_close(b, L + 1) : BM_OK;
}

int64_t bm_pk_feed(bm_pk_builder *b, uint64_t upto, size_t max_bytes)
{
    if (b->failed) return BM_ERR_STATE;
    const uint64_t from = b->frames;
    const uint32_t chunk = RAW_BYTES / b->src.frame_bytes;
    size_t used = 0;
    int rc = BM_OK;
    while (rc == BM_OK && b->frames < upto && used < max_bytes) {
        const uint64_t left = upto - b->frames;
        const uint32_t n = left < chunk ? (uint32_t)left : chunk;
        int64_t got = read_frames(&b->src, b->frames, n, b->raw);
        if (got <= 0) {
            rc = got < 0 ? (int)got : BM_ERR_IO;        /* promised, but not there */
            break;
        }
        used += (size_t)got * b->src.frame_bytes;
        const uint8_t *p = b->raw;
        for (uint32_t left_n = (uint32_t)got; left_n && rc == BM_OK;) {
            level *l = &b->lv[0];
            const uint32_t room = (1u << BM_PK_SHIFT(0)) - l->count;
            const uint32_t m = left_n < room ? left_n : room;
            for (uint16_t c = 0; c < b->src.channels; c++)
                scan(p + (size_t)c * b->src.bytes, m, b->src.frame_bytes, b->src.bytes, &l->lo[c],
                     &l->hi[c]);
            l->count += m;
            b->frames += m;
            p += (size_t)m * b->src.frame_bytes;
            left_n -= m;
            if (l->count == 1u << BM_PK_SHIFT(0)) rc = level_close(b, 0);
        }
    }
    for (uint32_t L = 0; rc == BM_OK && L < BM_PK_LEVELS; L++) rc = level_flush(b, &b->lv[L]);
    if (rc != BM_OK) {
        b->failed = true;
        return rc;
    }
    return (int64_t)(b->frames - from);
}

uint64_t bm_pk_frames(const bm_pk_builder *b)
{
    return b->frames;
}

void bm_pk_bins(const bm_pk_builder *b, uint64_t bins[BM_PK_LEVELS])
{
    for (uint32_t L = 0; L < BM_PK_LEVELS; L++) bins[L] = b->lv[L].bins;
}

const bm_pk_audio *bm_pk_source(const bm_pk_builder *b)
{
    return &b->src;
}

/* Back to the last boundary of the coarsest level at or before `frame`,
 * where no bin is half full. */
static int rewind_to(bm_pk_builder *b, uint64_t frame)
{
    const uint64_t at = frame >> BM_PK_SHIFT(BM_PK_LEVELS - 1) << BM_PK_SHIFT(BM_PK_LEVELS - 1);
    for (uint32_t L = 0; L < BM_PK_LEVELS; L++) {
        level *l = &b->lv[L];
        l->bins = at >> BM_PK_SHIFT(L);
        l->pending = 0;
        level_reset(l);
        int rc = bm_file_truncate(l->f, BM_PK_HEADER + l->bins * b->src.channels * BIN_BYTES);
        if (rc != BM_OK) return rc;
    }
    b->frames = at;
    return BM_OK;
}

int bm_pk_finish(bm_pk_builder *b, uint64_t total)
{
    if (b->failed) return BM_ERR_STATE;
    int rc = b->frames > total ? rewind_to(b, total) : BM_OK;
    while (rc == BM_OK && b->frames < total) {
        int64_t n = bm_pk_feed(b, total, SIZE_MAX);
        if (n < 0) rc = (int)n;
    }
    /* The partial bins, finest first: each closes into the next level. */
    for (uint32_t L = 0; rc == BM_OK && L < BM_PK_LEVELS; L++) {
        if (b->lv[L].count) rc = level_close(b, L);
        if (rc == BM_OK) rc = level_flush(b, &b->lv[L]);
    }
    /* The bins first, the mark that they are all there last. */
    for (uint32_t L = 0; rc == BM_OK && L < BM_PK_LEVELS; L++) rc = bm_file_sync(b->lv[L].f);
    for (uint32_t L = 0; rc == BM_OK && L < BM_PK_LEVELS; L++) {
        uint8_t h[BM_PK_HEADER];
        build_header(h, &b->src, L, FLAG_COMPLETE, total);
        rc = bm_file_pwrite(b->lv[L].f, h, sizeof h, 0);
        if (rc == BM_OK) rc = bm_file_sync(b->lv[L].f);
    }
    if (rc != BM_OK) b->failed = true;
    return rc;
}

/* ------------------------------------------------------------------------
 * Queries
 * --------------------------------------------------------------------- */

static void widen(int16_t *col, int32_t lo, int32_t hi)
{
    if (lo < col[0]) col[0] = (int16_t)lo;
    if (hi > col[1]) col[1] = (int16_t)hi;
}

static int query_audio(const bm_pk_view *v, uint32_t k, uint64_t start, uint64_t end, int16_t *out,
                       uint64_t *known)
{
    bm_pk_audio a;
    int rc = bm_pk_audio_open(&a, v->audio);
    if (rc != BM_OK) return rc;
    /* The audio may reach further than the cache; a finished take ends where
     * its length says (one pad byte may follow). */
    int64_t have = bm_pk_audio_frames(&a);
    uint64_t total = have < 0 ? 0 : (uint64_t)have;
    if (v->complete && total > v->frames) total = v->frames;
    if (known) *known = total;
    if (a.channels != v->channels) rc = BM_ERR_FORMAT;
    if (end > total) end = total;

    const uint32_t chunk = 65536u / a.frame_bytes;
    uint8_t *raw = malloc(65536u);
    if (!raw) rc = BM_ERR_NOMEM;
    for (uint64_t f = start; rc == BM_OK && f < end;) {
        const uint64_t left = end - f;
        int64_t got = read_frames(&a, f, left < chunk ? (uint32_t)left : chunk, raw);
        if (got <= 0) {
            rc = got < 0 ? (int)got : BM_OK;            /* cut while we were reading */
            break;
        }
        for (uint64_t i = 0; i < (uint64_t)got;) {
            const uint64_t col = (f + i - start) >> k;
            const uint64_t next = ((col + 1) << k) - (f - start);
            const uint64_t m = (next < (uint64_t)got ? next : (uint64_t)got) - i;
            for (uint16_t c = 0; c < a.channels; c++) {
                int32_t lo = INT32_MAX, hi = INT32_MIN;
                scan(raw + i * a.frame_bytes + (size_t)c * a.bytes, (size_t)m, a.frame_bytes, a.bytes,
                     &lo, &hi);
                widen(out + (col * a.channels + c) * 2, bm_pk_floor16(lo, a.bytes),
                      bm_pk_ceil16(hi, a.bytes));
            }
            i += m;
        }
        f += (uint64_t)got;
    }
    free(raw);
    bm_pk_audio_close(&a);
    return rc;
}

int bm_pk_query(const bm_pk_view *v, uint32_t k, uint64_t first, uint32_t n, int16_t *out,
                uint64_t *known)
{
    if (k > BM_PK_MAX_K || n > BM_PK_MAX_COLS || first > (UINT64_MAX >> 2 >> k) || !v->channels ||
        v->channels > 2)
        return BM_ERR_INVALID;
    const size_t values = (size_t)n * v->channels;
    for (size_t i = 0; i < values; i++) {
        out[2 * i] = BM_PK_NONE_MIN;
        out[2 * i + 1] = BM_PK_NONE_MAX;
    }
    if (known) *known = v->frames;
    const uint64_t start = first << k;
    uint64_t end = (first + n) << k;
    if (k < BM_PK_SHIFT(0)) return query_audio(v, k, start, end, out, known);
    if (end > v->frames) end = v->frames;

    /* From the coarsest level that is not coarser than a column, then, for
     * the newest part of a take being recorded, from the finer ones. */
    uint64_t pos = start;
    int rc = BM_OK;
    uint8_t *buf = malloc(OUT_BINS * 2u * BIN_BYTES);
    if (!buf) return BM_ERR_NOMEM;
    for (uint32_t L = BM_PK_LEVELS; L-- > 0 && rc == BM_OK && pos < end;) {
        const uint32_t sh = BM_PK_SHIFT(L);
        if (sh > k) continue;
        const size_t bin = (size_t)v->channels * BIN_BYTES;
        uint64_t b0 = pos >> sh, b1 = (end + (1ull << sh) - 1) >> sh;
        if (b1 > v->bins[L]) b1 = v->bins[L];
        if (b0 >= b1) continue;
        char path[BM_PATH_LEN];
        bm_file *f = NULL;
        rc = level_path(path, sizeof path, v->base, L) ? bm_file_open(&f, path, BM_FILE_READ)
                                                       : BM_ERR_INVALID;
        while (rc == BM_OK && b0 < b1) {
            const uint64_t left = b1 - b0;
            const uint32_t m = left < OUT_BINS ? (uint32_t)left : OUT_BINS;
            int64_t got = bm_file_pread(f, buf, m * bin, BM_PK_HEADER + b0 * bin);
            if (got != (int64_t)(m * bin)) {            /* deleted or cut meanwhile */
                rc = got < 0 ? (int)got : BM_ERR_NOT_FOUND;
                break;
            }
            const uint8_t *p = buf;
            for (uint32_t i = 0; i < m; i++) {
                const uint64_t col = (((b0 + i) << sh) - start) >> k;
                for (uint16_t c = 0; c < v->channels; c++, p += BIN_BYTES)
                    widen(out + (col * v->channels + c) * 2, sample_at(p, 2), sample_at(p + 2, 2));
            }
            b0 += m;
        }
        bm_file_close(f);
        pos = b1 << sh;
    }
    free(buf);
    return rc;
}
