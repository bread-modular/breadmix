/*
 * rf64.c - WAV / RF64 track files: header, writer, reader, repair
 * (bm_rf64.h; byte layout in docs/SESSION_FORMAT.md, "Track files").
 *
 * Every size in here is 64 bits wide.  The writer never depends on the file
 * position: each chunk of samples is written at the offset computed from
 * the frames already on disk (bm_file_pwrite), so a write that failed half
 * way leaves nothing that a later step could misplace, and a header rewrite
 * in the middle of a take cannot disturb the audio.
 *
 * Disk threads only: nothing here is realtime-safe.
 */
#include "breadmix/bm_rf64.h"

#include "breadmix/bm_platform.h"

#include <stdlib.h>
#include <string.h>

#define HDR BM_RF64_HEADER_BYTES

/* Bytes of the RIFF chunk body that are not audio: the header minus the
 * first 8 bytes ("RIFF" + size). */
#define RIFF_OVERHEAD (HDR - 8u)

/* ---- little-endian fields ------------------------------------------------ */

static void put_u16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void put_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void put_u64(uint8_t *p, uint64_t v)
{
    put_u32(p, (uint32_t)v);
    put_u32(p + 4, (uint32_t)(v >> 32));
}

static uint16_t get_u16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t get_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint64_t get_u64(const uint8_t *p)
{
    return (uint64_t)get_u32(p) | ((uint64_t)get_u32(p + 4) << 32);
}

static bool format_ok(const bm_wav_format *fmt)
{
    return fmt && fmt->sample_rate > 0 && (fmt->channels == 1 || fmt->channels == 2) &&
           (fmt->bit_depth == 16 || fmt->bit_depth == 24);
}

static uint32_t block_align_of(const bm_wav_format *fmt)
{
    return (uint32_t)fmt->channels * (fmt->bit_depth / 8u);
}

/* ---- the header ---------------------------------------------------------- */

/* The RIFF size for `data` audio bytes: the pad byte of an odd data chunk
 * counts, whether it is in the file yet or not (SESSION_FORMAT 5.2, 5.3). */
static uint64_t riff_size_for(uint64_t data)
{
    return (uint64_t)RIFF_OVERHEAD + data + (data & 1u);
}

void bm_rf64_build_header(uint8_t out[BM_RF64_HEADER_BYTES], const bm_wav_format *fmt,
                          const bm_wav_ident *ident, uint64_t frames, bool rf64)
{
    const uint32_t ba = block_align_of(fmt);
    const uint64_t data = frames * ba;
    const uint64_t riff = riff_size_for(data);
    if (riff > 0xFFFFFFFFull) rf64 = true;

    memset(out, 0, HDR);
    memcpy(out + 0, rf64 ? "RF64" : "RIFF", 4);
    put_u32(out + 4, rf64 ? 0xFFFFFFFFu : (uint32_t)riff);
    memcpy(out + 8, "WAVE", 4);

    /* The place of ds64 is reserved from the first byte as a JUNK chunk of
     * the same size, so the switch to RF64 moves nothing. */
    memcpy(out + 12, rf64 ? "ds64" : "JUNK", 4);
    put_u32(out + 16, 28);
    if (rf64) {
        put_u64(out + 20, riff);
        put_u64(out + 28, data);
        put_u64(out + 36, frames);
        /* out + 44: table length 0 */
    }

    memcpy(out + 48, "fmt ", 4);
    put_u32(out + 52, 16);
    put_u16(out + 56, 1);                               /* PCM */
    put_u16(out + 58, fmt->channels);
    put_u32(out + 60, fmt->sample_rate);
    put_u32(out + 64, fmt->sample_rate * ba);
    put_u16(out + 68, (uint16_t)ba);
    put_u16(out + 70, fmt->bit_depth);

    memcpy(out + 72, "bmix", 4);
    put_u32(out + 76, 40);
    put_u32(out + 80, 1);                               /* bmix version */
    put_u32(out + 84, ident->track_id);
    memcpy(out + 88, ident->take_uuid, 16);
    put_u64(out + 104, (uint64_t)ident->start_unix_ms);
    /* out + 112: flags 0, reserved 0 */

    memcpy(out + 120, "data", 4);
    put_u32(out + 124, rf64 ? 0xFFFFFFFFu : (uint32_t)data);
}

int bm_rf64_parse_header(const uint8_t in[BM_RF64_HEADER_BYTES], bm_wav_format *fmt,
                         bm_wav_ident *ident, uint64_t *frames, bool *rf64)
{
    bool is_rf64;
    if (memcmp(in, "RIFF", 4) == 0 && memcmp(in + 12, "JUNK", 4) == 0) is_rf64 = false;
    else if (memcmp(in, "RF64", 4) == 0 && memcmp(in + 12, "ds64", 4) == 0) is_rf64 = true;
    else return BM_ERR_FORMAT;

    if (memcmp(in + 8, "WAVE", 4) != 0 || get_u32(in + 16) != 28 ||
        memcmp(in + 48, "fmt ", 4) != 0 || get_u32(in + 52) != 16 ||
        memcmp(in + 72, "bmix", 4) != 0 || get_u32(in + 76) != 40 ||
        memcmp(in + 120, "data", 4) != 0)
        return BM_ERR_FORMAT;

    bm_wav_format f;
    f.channels = get_u16(in + 58);
    f.sample_rate = get_u32(in + 60);
    f.bit_depth = get_u16(in + 70);
    if (get_u16(in + 56) != 1 || !format_ok(&f)) return BM_ERR_FORMAT;
    const uint32_t ba = block_align_of(&f);
    if (get_u16(in + 68) != ba || get_u32(in + 64) != f.sample_rate * ba) return BM_ERR_FORMAT;

    /* A later bmix version is refused, not guessed at (SESSION_FORMAT 10). */
    if (get_u32(in + 80) != 1) return BM_ERR_FORMAT;

    if (fmt) *fmt = f;
    if (ident) {
        ident->track_id = get_u32(in + 84);
        memcpy(ident->take_uuid, in + 88, 16);
        ident->start_unix_ms = (int64_t)get_u64(in + 104);
    }
    if (frames) *frames = (is_rf64 ? get_u64(in + 28) : get_u32(in + 124)) / ba;
    if (rf64) *rf64 = is_rf64;
    return BM_OK;
}

/*
 * Makes the open file a complete one of exactly `frames` frames: cut after
 * the audio, pad byte, header, sync.  Each step is harmless when repeated,
 * and a file that was only brought part of the way still yields the same
 * frame count from its size (the pad byte is less than one frame), so the
 * recovery pass can be interrupted here and run again.
 */
static int finalize_file(bm_file *f, const bm_wav_format *fmt, const bm_wav_ident *ident,
                         uint64_t frames, bool rf64)
{
    const uint64_t data = frames * block_align_of(fmt);

    /* Cut first, then extend by the pad byte: an extension reads as zero,
     * whatever was there before the cut. */
    int rc = bm_file_truncate(f, HDR + data);
    if (rc == BM_OK && (data & 1u)) rc = bm_file_truncate(f, HDR + data + 1);
    if (rc != BM_OK) return rc;

    uint8_t hdr[HDR];
    bm_rf64_build_header(hdr, fmt, ident, frames, rf64);
    rc = bm_file_pwrite(f, hdr, HDR, 0);
    if (rc != BM_OK) return rc;
    return bm_file_sync(f);
}

/* ---- sample conversion --------------------------------------------------- */

/* n frames, planar float from `off` on, to interleaved PCM.  A NULL channel
 * is silence. */
static void pack_s24(uint8_t *dst, const bm_sample_t *const *chans, uint32_t nch,
                     size_t off, size_t n)
{
    const size_t stride = 3u * nch;
    for (uint32_t c = 0; c < nch; c++) {
        uint8_t *d = dst + 3u * c;
        if (!chans[c]) {
            for (size_t i = 0; i < n; i++, d += stride) d[0] = d[1] = d[2] = 0;
            continue;
        }
        const bm_sample_t *s = chans[c] + off;
        for (size_t i = 0; i < n; i++, d += stride) {
            const uint32_t v = (uint32_t)bm_float_to_s24(s[i]);
            d[0] = (uint8_t)v;
            d[1] = (uint8_t)(v >> 8);
            d[2] = (uint8_t)(v >> 16);
        }
    }
}

static void pack_s16(uint8_t *dst, const bm_sample_t *const *chans, uint32_t nch,
                     size_t off, size_t n)
{
    const size_t stride = 2u * nch;
    for (uint32_t c = 0; c < nch; c++) {
        uint8_t *d = dst + 2u * c;
        if (!chans[c]) {
            for (size_t i = 0; i < n; i++, d += stride) d[0] = d[1] = 0;
            continue;
        }
        const bm_sample_t *s = chans[c] + off;
        for (size_t i = 0; i < n; i++, d += stride) {
            const uint16_t v = (uint16_t)bm_float_to_s16(s[i]);
            d[0] = (uint8_t)v;
            d[1] = (uint8_t)(v >> 8);
        }
    }
}

static void unpack_s24(bm_sample_t *const *chans, uint32_t nch, size_t off,
                       const uint8_t *src, size_t n)
{
    const size_t stride = 3u * nch;
    for (uint32_t c = 0; c < nch; c++) {
        if (!chans[c]) continue;
        const uint8_t *s = src + 3u * c;
        bm_sample_t *d = chans[c] + off;
        for (size_t i = 0; i < n; i++, s += stride) {
            /* Sign-extend 24 bits without shifting a negative number. */
            const uint32_t u = (uint32_t)s[0] | ((uint32_t)s[1] << 8) | ((uint32_t)s[2] << 16);
            const int32_t v = (int32_t)(u ^ 0x800000u) - 0x800000;
            d[i] = bm_s24_to_float(v);
        }
    }
}

static void unpack_s16(bm_sample_t *const *chans, uint32_t nch, size_t off,
                       const uint8_t *src, size_t n)
{
    const size_t stride = 2u * nch;
    for (uint32_t c = 0; c < nch; c++) {
        if (!chans[c]) continue;
        const uint8_t *s = src + 2u * c;
        bm_sample_t *d = chans[c] + off;
        for (size_t i = 0; i < n; i++, s += stride) {
            const uint32_t u = (uint32_t)s[0] | ((uint32_t)s[1] << 8);
            d[i] = bm_s16_to_float((int16_t)((int32_t)(u ^ 0x8000u) - 0x8000));
        }
    }
}

/* ---- writer -------------------------------------------------------------- */

struct bm_rf64_writer {
    bm_file      *f;
    bm_wav_format fmt;
    bm_wav_ident  ident;
    uint32_t      ba;            /* block align: bytes per frame */
    uint8_t      *buf;
    size_t        cap;           /* a whole number of frames */
    size_t        len;           /* bytes waiting in buf */
    uint64_t      frames;        /* accepted, buffered ones included */
    uint64_t      disk_frames;   /* handed to the OS */
    bool          rf64;          /* a header was written as RF64: it stays */
    int           error;         /* the first failure; then nothing more is written */
};

int bm_rf64_create(bm_rf64_writer **out, const char *path,
                   const bm_wav_format *fmt, const bm_wav_ident *ident)
{
    if (!out) return BM_ERR_INVALID;
    *out = NULL;
    if (!path || !ident || !format_ok(fmt)) return BM_ERR_INVALID;

    bm_rf64_writer *w = calloc(1, sizeof *w);
    if (!w) return BM_ERR_NOMEM;
    w->fmt = *fmt;
    w->ident = *ident;
    w->ba = block_align_of(fmt);
    w->cap = (BM_RF64_BUFFER_BYTES / w->ba) * w->ba;
    w->buf = malloc(w->cap);
    if (!w->buf) {
        free(w);
        return BM_ERR_NOMEM;
    }

    int rc = bm_file_open(&w->f, path,
                          BM_FILE_READ | BM_FILE_WRITE | BM_FILE_CREATE | BM_FILE_EXCL);
    if (rc == BM_OK) {
        uint8_t hdr[HDR];
        bm_rf64_build_header(hdr, &w->fmt, &w->ident, 0, false);
        rc = bm_file_pwrite(w->f, hdr, HDR, 0);
        if (rc != BM_OK) {
            /* Ours, and useless: do not leave half a header behind. */
            bm_file_close(w->f);
            w->f = NULL;
            bm_fs_remove(path);
        }
    }
    if (rc != BM_OK) {
        free(w->buf);
        free(w);
        return rc;
    }
    *out = w;
    return BM_OK;
}

static uint64_t data_offset(const bm_rf64_writer *w, uint64_t frame)
{
    return (uint64_t)HDR + frame * w->ba;
}

/* The writer stops for good: what is buffered is given up, and the frame
 * count falls back to what the file holds. */
static int writer_fail(bm_rf64_writer *w, int rc)
{
    w->error = rc;
    w->len = 0;
    w->frames = w->disk_frames;
    return rc;
}

int bm_rf64_drain(bm_rf64_writer *w)
{
    if (w->error != BM_OK) return w->error;
    if (w->len == 0) return BM_OK;
    int rc = bm_file_pwrite(w->f, w->buf, w->len, data_offset(w, w->disk_frames));
    if (rc != BM_OK) return writer_fail(w, rc);
    w->disk_frames += w->len / w->ba;
    w->len = 0;
    return BM_OK;
}

int bm_rf64_write(bm_rf64_writer *w, const bm_sample_t *const *chans, uint32_t nframes)
{
    if (w->error != BM_OK) return w->error;

    size_t off = 0, left = nframes;
    while (left > 0) {
        size_t n = (w->cap - w->len) / w->ba;
        if (n > left) n = left;
        if (w->fmt.bit_depth == 24) pack_s24(w->buf + w->len, chans, w->fmt.channels, off, n);
        else pack_s16(w->buf + w->len, chans, w->fmt.channels, off, n);
        w->len += n * w->ba;
        w->frames += n;
        off += n;
        left -= n;
        if (w->len == w->cap) {
            int rc = bm_rf64_drain(w);
            if (rc != BM_OK) return rc;
        }
    }
    return BM_OK;
}

int bm_rf64_write_silence(bm_rf64_writer *w, uint64_t nframes)
{
    if (w->error != BM_OK) return w->error;
    if (nframes > (UINT64_MAX - HDR) / w->ba - w->frames) return BM_ERR_INVALID;

    if (nframes >= w->cap / w->ba) {
        /* A long gap: extend the file instead of writing zeros.  The size
         * must really grow now, because the recovery pass measures a take
         * by the size of its files. */
        int rc = bm_rf64_drain(w);
        if (rc != BM_OK) return rc;
        rc = bm_file_truncate(w->f, data_offset(w, w->disk_frames + nframes));
        if (rc != BM_OK) return writer_fail(w, rc);
        w->disk_frames += nframes;
        w->frames += nframes;
        return BM_OK;
    }

    size_t left = (size_t)nframes;
    while (left > 0) {
        size_t n = (w->cap - w->len) / w->ba;
        if (n > left) n = left;
        memset(w->buf + w->len, 0, n * w->ba);
        w->len += n * w->ba;
        w->frames += n;
        left -= n;
        if (w->len == w->cap) {
            int rc = bm_rf64_drain(w);
            if (rc != BM_OK) return rc;
        }
    }
    return BM_OK;
}

int bm_rf64_flush(bm_rf64_writer *w)
{
    int rc = bm_rf64_drain(w);
    if (rc != BM_OK) return rc;

    uint8_t hdr[HDR];
    if (riff_size_for(w->disk_frames * w->ba) > 0xFFFFFFFFull) w->rf64 = true;
    bm_rf64_build_header(hdr, &w->fmt, &w->ident, w->disk_frames, w->rf64);
    rc = bm_file_pwrite(w->f, hdr, HDR, 0);
    if (rc == BM_OK) rc = bm_file_sync(w->f);
    if (rc != BM_OK) return writer_fail(w, rc);
    return BM_OK;
}

uint64_t bm_rf64_frames(bm_rf64_writer *w)
{
    return w->frames;
}

uint64_t bm_rf64_frames_on_disk(bm_rf64_writer *w)
{
    return w->disk_frames;
}

int bm_rf64_close_at(bm_rf64_writer *w, uint64_t frames)
{
    if (!w) return BM_OK;
    int rc = BM_OK;

    if (frames > w->frames) {
        /* More than was ever written (or than survived an error): the file
         * is still closed as a valid one, at what it has. */
        rc = w->error != BM_OK ? w->error : BM_ERR_INVALID;
        frames = w->frames;
    }
    if (frames > w->disk_frames) {
        /* Part of the buffer is wanted: write just that part. */
        const size_t need = (size_t)(frames - w->disk_frames) * w->ba;
        int wrc = bm_file_pwrite(w->f, w->buf, need, data_offset(w, w->disk_frames));
        if (wrc == BM_OK) {
            w->disk_frames = frames;
        } else {
            if (rc == BM_OK) rc = wrc;
            frames = w->disk_frames;
        }
    }

    if (riff_size_for(frames * w->ba) > 0xFFFFFFFFull) w->rf64 = true;
    int frc = finalize_file(w->f, &w->fmt, &w->ident, frames, w->rf64);
    if (rc == BM_OK) rc = frc;

    bm_file_close(w->f);
    free(w->buf);
    free(w);
    return rc;
}

int bm_rf64_close(bm_rf64_writer *w)
{
    if (!w) return BM_OK;
    const int err = w->error;
    int rc = bm_rf64_close_at(w, w->frames);
    return err != BM_OK ? err : rc;
}

/* ---- reader -------------------------------------------------------------- */

#define READ_CHUNK_BYTES (64u * 1024u)

struct bm_rf64_reader {
    bm_file      *f;
    bm_wav_format fmt;
    uint32_t      ba;
    uint64_t      frames;
    uint8_t      *buf;
    size_t        cap;     /* a whole number of frames */
};

/* Opens `path` and reads its header.  *size_frames is the number of whole
 * frames after the header going by the file's size. */
static int open_and_parse(bm_file **out, const char *path, unsigned flags,
                          bm_wav_format *fmt, bm_wav_ident *ident,
                          uint64_t *hdr_frames, uint64_t *size_frames)
{
    bm_file *f = NULL;
    int rc = bm_file_open(&f, path, flags);
    if (rc != BM_OK) return rc;

    uint8_t hdr[HDR];
    int64_t got = bm_file_pread(f, hdr, HDR, 0);
    int64_t size = bm_file_size(f);
    if (got < 0) rc = (int)got;
    else if (size < 0) rc = (int)size;
    else if (got < (int64_t)HDR) rc = BM_ERR_FORMAT;
    else rc = bm_rf64_parse_header(hdr, fmt, ident, hdr_frames, NULL);
    if (rc != BM_OK) {
        bm_file_close(f);
        return rc;
    }
    *size_frames = ((uint64_t)size - HDR) / block_align_of(fmt);
    *out = f;
    return BM_OK;
}

int bm_rf64_open(bm_rf64_reader **out, const char *path, bm_wav_format *fmt,
                 bm_wav_ident *ident, uint64_t *frames)
{
    if (!out) return BM_ERR_INVALID;
    *out = NULL;
    if (!path) return BM_ERR_INVALID;

    bm_rf64_reader *r = calloc(1, sizeof *r);
    if (!r) return BM_ERR_NOMEM;

    bm_wav_ident id;
    uint64_t hdr_frames = 0, size_frames = 0;
    int rc = open_and_parse(&r->f, path, BM_FILE_READ, &r->fmt, &id, &hdr_frames, &size_frames);
    if (rc != BM_OK) {
        free(r);
        return rc;
    }
    r->ba = block_align_of(&r->fmt);
    /* A complete take's header tells the length; never promise more than
     * the file holds. */
    r->frames = hdr_frames < size_frames ? hdr_frames : size_frames;
    r->cap = (READ_CHUNK_BYTES / r->ba) * r->ba;
    r->buf = malloc(r->cap);
    if (!r->buf) {
        bm_file_close(r->f);
        free(r);
        return BM_ERR_NOMEM;
    }

    if (fmt) *fmt = r->fmt;
    if (ident) *ident = id;
    if (frames) *frames = r->frames;
    *out = r;
    return BM_OK;
}

int64_t bm_rf64_read(bm_rf64_reader *r, uint64_t pos, bm_sample_t *const *chans,
                     uint32_t nframes)
{
    if (!r || !chans) return BM_ERR_INVALID;
    if (pos >= r->frames) return 0;
    if (nframes > r->frames - pos) nframes = (uint32_t)(r->frames - pos);

    size_t done = 0;
    while (done < nframes) {
        size_t n = r->cap / r->ba;
        if (n > nframes - done) n = nframes - done;
        int64_t got = bm_file_pread(r->f, r->buf, n * r->ba,
                                    (uint64_t)HDR + (pos + done) * r->ba);
        if (got < 0) return got;
        n = (size_t)got / r->ba;
        if (n == 0) break;                       /* the file shrank under us */
        if (r->fmt.bit_depth == 24) unpack_s24(chans, r->fmt.channels, done, r->buf, n);
        else unpack_s16(chans, r->fmt.channels, done, r->buf, n);
        done += n;
    }
    return (int64_t)done;
}

void bm_rf64_reader_close(bm_rf64_reader *r)
{
    if (!r) return;
    bm_file_close(r->f);
    free(r->buf);
    free(r);
}

/* ---- repair -------------------------------------------------------------- */

int bm_rf64_probe(const char *path, bm_wav_format *fmt, bm_wav_ident *ident,
                  uint64_t *frames)
{
    if (!path) return BM_ERR_INVALID;
    bm_file *f = NULL;
    bm_wav_format ft;
    uint64_t hdr_frames = 0, size_frames = 0;
    int rc = open_and_parse(&f, path, BM_FILE_READ, &ft, ident, &hdr_frames, &size_frames);
    if (rc != BM_OK) return rc;
    bm_file_close(f);
    if (fmt) *fmt = ft;
    if (frames) *frames = size_frames;
    return BM_OK;
}

int bm_rf64_repair(const char *path, uint64_t *frames)
{
    if (!path || !frames) return BM_ERR_INVALID;
    bm_file *f = NULL;
    bm_wav_format fmt;
    bm_wav_ident ident;
    uint64_t hdr_frames = 0, size_frames = 0;
    int rc = open_and_parse(&f, path, BM_FILE_READ | BM_FILE_WRITE, &fmt, &ident,
                            &hdr_frames, &size_frames);
    if (rc != BM_OK) return rc;

    const uint64_t keep = size_frames < *frames ? size_frames : *frames;
    /* RF64 or not follows from the length alone (SESSION_FORMAT 5.2). */
    rc = finalize_file(f, &fmt, &ident, keep, false);
    bm_file_close(f);
    if (rc == BM_OK) *frames = keep;
    return rc;
}
