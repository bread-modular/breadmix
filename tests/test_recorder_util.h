/*
 * test_recorder_util.h - what the recorder, RF64 and recovery tests share:
 * an INDEPENDENT reader for the track files and the expected content of a
 * take recorded from the dummy backend's counter signal.  Header only;
 * include it after bm_test.h and bm_test_util.h.
 *
 * The reader here shares no code with src/recorder/rf64.c on purpose.  It
 * does not know the fixed 128-byte layout: it walks the RIFF chunks the way
 * any other program would (EBU Tech 3306 for RF64), and insists that every
 * size in the file adds up.
 */
#ifndef BM_TEST_RECORDER_UTIL_H
#define BM_TEST_RECORDER_UTIL_H

#include "breadmix/bm_platform.h"
#include "breadmix/bm_types.h"
#include "breadmix/bm_util.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct wavchk {
    bm_file *f;
    uint64_t file_size;
    bool     rf64;
    uint16_t channels, bits, block_align;
    uint32_t rate;
    uint64_t data_off;      /* byte offset of the first sample */
    uint64_t data_bytes;
    uint64_t frames;
    bool     has_bmix;
    uint32_t bmix_version, track_id;
    uint8_t  uuid[16];
    int64_t  start_ms;
    char     err[160];      /* why wavchk_open said no */
} wavchk;

static inline uint32_t wavchk_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static inline uint64_t wavchk_le64(const uint8_t *p)
{
    return (uint64_t)wavchk_le32(p) | (uint64_t)wavchk_le32(p + 4) << 32;
}

static inline void wavchk_close(wavchk *w)
{
    bm_file_close(w->f);
    w->f = NULL;
}

#define WAVCHK_FAIL(...)                                    \
    do {                                                    \
        snprintf(w->err, sizeof w->err, __VA_ARGS__);       \
        wavchk_close(w);                                    \
        return false;                                       \
    } while (0)

/*
 * Opens a finished track file and checks that it is a well-formed WAV or
 * RF64 file whose sizes all agree with each other and with the file's
 * length.  False (with w->err) otherwise.
 */
static inline bool wavchk_open(wavchk *w, const char *path)
{
    memset(w, 0, sizeof *w);
    if (bm_file_open(&w->f, path, BM_FILE_READ) != BM_OK) {
        snprintf(w->err, sizeof w->err, "cannot open the file");
        return false;
    }
    int64_t size = bm_file_size(w->f);
    if (size < 12) WAVCHK_FAIL("too short for a RIFF header");
    w->file_size = (uint64_t)size;

    uint8_t b[64];
    if (bm_file_pread(w->f, b, 12, 0) != 12) WAVCHK_FAIL("read error");
    if (memcmp(b, "RF64", 4) == 0) w->rf64 = true;
    else if (memcmp(b, "RIFF", 4) != 0) WAVCHK_FAIL("neither RIFF nor RF64");
    if (memcmp(b + 8, "WAVE", 4) != 0) WAVCHK_FAIL("not WAVE");
    uint64_t riff_size = wavchk_le32(b + 4);
    if (w->rf64 && riff_size != 0xFFFFFFFFu) WAVCHK_FAIL("RF64 without the -1 RIFF size");

    bool have_ds64 = false, have_fmt = false, have_data = false;
    uint64_t ds64_data = 0, ds64_samples = 0;
    uint64_t pos = 12;
    int chunk_no = 0;
    while (pos + 8 <= w->file_size && !have_data) {
        if (bm_file_pread(w->f, b, 8, pos) != 8) WAVCHK_FAIL("read error");
        uint64_t csize = wavchk_le32(b + 4);
        const uint64_t body = pos + 8;

        if (memcmp(b, "ds64", 4) == 0) {
            if (!w->rf64 || chunk_no != 0) WAVCHK_FAIL("ds64 out of place");
            if (csize < 28 || bm_file_pread(w->f, b, 28, body) != 28) WAVCHK_FAIL("bad ds64");
            riff_size = wavchk_le64(b);
            ds64_data = wavchk_le64(b + 8);
            ds64_samples = wavchk_le64(b + 16);
            if (wavchk_le32(b + 24) != 0) WAVCHK_FAIL("ds64 table not empty");
            have_ds64 = true;
        } else if (memcmp(b, "fmt ", 4) == 0) {
            if (csize != 16 || bm_file_pread(w->f, b, 16, body) != 16) WAVCHK_FAIL("bad fmt");
            if ((b[0] | b[1] << 8) != 1) WAVCHK_FAIL("not PCM");
            w->channels = (uint16_t)(b[2] | b[3] << 8);
            w->rate = wavchk_le32(b + 4);
            w->block_align = (uint16_t)(b[12] | b[13] << 8);
            w->bits = (uint16_t)(b[14] | b[15] << 8);
            if (w->channels < 1 || w->channels > 2 || (w->bits != 16 && w->bits != 24) ||
                w->block_align != w->channels * w->bits / 8 || w->rate == 0 ||
                wavchk_le32(b + 8) != w->rate * w->block_align)
                WAVCHK_FAIL("fmt fields do not agree");
            have_fmt = true;
        } else if (memcmp(b, "bmix", 4) == 0) {
            if (csize != 40 || bm_file_pread(w->f, b, 40, body) != 40) WAVCHK_FAIL("bad bmix");
            w->bmix_version = wavchk_le32(b);
            w->track_id = wavchk_le32(b + 4);
            memcpy(w->uuid, b + 8, 16);
            w->start_ms = (int64_t)wavchk_le64(b + 24);
            if (wavchk_le32(b + 32) != 0 || wavchk_le32(b + 36) != 0)
                WAVCHK_FAIL("bmix flags / reserved not zero");
            w->has_bmix = true;
        } else if (memcmp(b, "data", 4) == 0) {
            if (!have_fmt) WAVCHK_FAIL("data before fmt");
            if (w->rf64) {
                if (!have_ds64) WAVCHK_FAIL("RF64 without ds64");
                if (csize != 0xFFFFFFFFu) WAVCHK_FAIL("RF64 data size is not -1");
                csize = ds64_data;
            }
            w->data_off = body;
            w->data_bytes = csize;
            have_data = true;
        } else if (memcmp(b, "JUNK", 4) == 0) {
            if (w->rf64) WAVCHK_FAIL("JUNK where ds64 belongs");
        }
        /* Unknown chunks are skipped, as any reader would. */
        pos = body + csize + (csize & 1u);
        chunk_no++;
    }
    if (!have_data) WAVCHK_FAIL("no data chunk");
    if (w->data_bytes % w->block_align != 0) WAVCHK_FAIL("data is not whole frames");
    w->frames = w->data_bytes / w->block_align;
    if (w->rf64 && ds64_samples != w->frames) WAVCHK_FAIL("ds64 sample count is wrong");

    /* The data chunk, with its pad byte, must end exactly where the file
     * ends, and the RIFF size must say the same. */
    const uint64_t end = w->data_off + w->data_bytes + (w->data_bytes & 1u);
    if (end != w->file_size)
        WAVCHK_FAIL("data ends at %llu, file at %llu", (unsigned long long)end,
                    (unsigned long long)w->file_size);
    if (riff_size + 8 != w->file_size)
        WAVCHK_FAIL("RIFF size %llu + 8 is not the file size %llu",
                    (unsigned long long)riff_size, (unsigned long long)w->file_size);
    if (!w->rf64 && w->file_size > 0xFFFFFFFFull + 8) WAVCHK_FAIL("too large for plain RIFF");
    if (w->data_bytes & 1u) {
        uint8_t pad = 0xFF;
        if (bm_file_pread(w->f, &pad, 1, end - 1) != 1 || pad != 0) WAVCHK_FAIL("pad byte not 0");
    }
    return true;
}

/* Raw bytes of `nframes` frames from frame `pos`; false if not all there. */
static inline bool wavchk_read_raw(wavchk *w, uint64_t pos, uint8_t *out, size_t nframes)
{
    if (pos > w->frames || nframes > w->frames - pos) return false;
    const size_t n = nframes * w->block_align;
    return bm_file_pread(w->f, out, n, w->data_off + pos * w->block_align) == (int64_t)n;
}

/* One sample as a signed integer (own decoder). */
static inline int32_t wavchk_sample(const wavchk *w, const uint8_t *frame, uint32_t ch)
{
    const uint8_t *p = frame + ch * (w->bits / 8u);
    if (w->bits == 16) {
        int32_t v = p[0] | p[1] << 8;
        return v >= 0x8000 ? v - 0x10000 : v;
    }
    int32_t v = p[0] | p[1] << 8 | p[2] << 16;
    return v >= 0x800000 ? v - 0x1000000 : v;
}

/* ---- the counter signal -------------------------------------------------- */

/* What the dummy backend's counter signal has in input channel `in_ch` at
 * engine frame `frame`, as the 24-bit integer that must be on disk.  Written
 * out again here (not taken from the backend) so the test does not check
 * the backend against itself. */
static inline int32_t counter_s24(uint32_t in_ch, uint64_t frame)
{
    return (int32_t)((frame + 1000003ull * in_ch) & 0xFFFFFFu) - 0x800000;
}

static inline float counter_float(uint32_t in_ch, uint64_t frame)
{
    return (float)counter_s24(in_ch, frame) / 8388608.0f;
}

/* A stretch of take frames that must be silence in every track. */
typedef struct frame_span {
    uint64_t start, len;
} frame_span;

static inline bool span_contains(const frame_span *gaps, size_t n_gaps, uint64_t frame)
{
    for (size_t i = 0; i < n_gaps; i++)
        if (frame >= gaps[i].start && frame - gaps[i].start < gaps[i].len) return true;
    return false;
}

typedef struct track_expect {
    uint32_t          channels;      /* 1 or 2 */
    uint32_t          in_ch[2];      /* counter channel behind each file channel */
    uint64_t          frame0;        /* counter frame of take frame 0 */
    uint64_t          frames;        /* length the file must have */
    const frame_span *gaps;          /* silence instead of the counter */
    size_t            n_gaps;
} track_expect;

/*
 * Checks a finished 24-bit track file sample for sample against the counter
 * signal.  Returns the number of wrong frames (0 = identical), or UINT64_MAX
 * with a message when the file is not valid or has the wrong shape.  Thread
 * safe (no test macros): verifying 16 files of 4 GB each goes in parallel.
 */
static inline uint64_t verify_counter_track(const char *path, const track_expect *x,
                                            char *msg, size_t msglen)
{
    wavchk w;
    msg[0] = '\0';
    if (!wavchk_open(&w, path)) {
        snprintf(msg, msglen, "%s", w.err);
        return UINT64_MAX;
    }
    if (w.bits != 24 || w.channels != x->channels || w.frames != x->frames) {
        snprintf(msg, msglen, "%u bits, %u channels, %llu frames; want 24, %u, %llu",
                 (unsigned)w.bits, (unsigned)w.channels, (unsigned long long)w.frames,
                 (unsigned)x->channels, (unsigned long long)x->frames);
        wavchk_close(&w);
        return UINT64_MAX;
    }

    enum { CHUNK = 1 << 16 };   /* frames */
    const size_t ba = w.block_align;
    uint8_t *got = malloc(CHUNK * ba), *want = malloc(CHUNK * ba);
    uint64_t bad = 0;
    if (!got || !want) {
        snprintf(msg, msglen, "out of memory");
        bad = UINT64_MAX;
    }
    for (uint64_t pos = 0; bad != UINT64_MAX && pos < w.frames; pos += CHUNK) {
        const size_t n = w.frames - pos < CHUNK ? (size_t)(w.frames - pos) : (size_t)CHUNK;
        if (!wavchk_read_raw(&w, pos, got, n)) {
            snprintf(msg, msglen, "read error at frame %llu", (unsigned long long)pos);
            bad = UINT64_MAX;
            break;
        }
        for (uint32_t c = 0; c < x->channels; c++) {
            uint8_t *d = want + 3 * c;
            uint64_t v = x->frame0 + pos + 1000003ull * x->in_ch[c];
            for (size_t i = 0; i < n; i++, v++, d += ba) {
                const uint32_t s = ((uint32_t)v & 0xFFFFFFu) ^ 0x800000u;   /* two's complement */
                d[0] = (uint8_t)s;
                d[1] = (uint8_t)(s >> 8);
                d[2] = (uint8_t)(s >> 16);
            }
        }
        for (size_t g = 0; g < x->n_gaps; g++) {
            const uint64_t a = x->gaps[g].start > pos ? x->gaps[g].start : pos;
            const uint64_t e0 = x->gaps[g].start + x->gaps[g].len;
            const uint64_t e = e0 < pos + n ? e0 : pos + n;
            if (a < e) memset(want + (a - pos) * ba, 0, (size_t)(e - a) * ba);
        }
        if (memcmp(got, want, n * ba) != 0) {
            for (size_t i = 0; i < n; i++)
                if (memcmp(got + i * ba, want + i * ba, ba) != 0) {
                    if (bad == 0)
                        snprintf(msg, msglen, "first wrong frame %llu (got %d, want %d)",
                                 (unsigned long long)(pos + i),
                                 (int)wavchk_sample(&w, got + i * ba, 0),
                                 (int)wavchk_sample(&w, want + i * ba, 0));
                    bad++;
                }
        }
    }
    free(got);
    free(want);
    wavchk_close(&w);
    return bad;
}

/* "<dir>/track-<id, at least 4 digits>.wav" */
static inline void track_path(char *out, size_t outlen, const char *dir, uint32_t track_id)
{
    char name[40];
    snprintf(name, sizeof name, "track-%04u.wav", (unsigned)track_id);
    if (!bm_path_join(out, outlen, dir, name)) out[0] = '\0';
}

/* "<root>/takes/<number, at least 4 digits>" */
static inline void take_path(char *out, size_t outlen, const char *root, unsigned number)
{
    char name[40];
    snprintf(name, sizeof name, "takes/%04u", number);
    if (!bm_path_join(out, outlen, root, name)) out[0] = '\0';
}

/* Reads a whole small file; the caller frees.  NULL when it is not there. */
static inline uint8_t *slurp(const char *path, size_t *len)
{
    char *data = NULL;
    *len = 0;
    if (bm_fs_read_all(path, &data, len, 64u << 20) != BM_OK) return NULL;
    return (uint8_t *)data;
}

#endif /* BM_TEST_RECORDER_UTIL_H */
