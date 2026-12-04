/*
 * export_mp3.c - MP3 files of an export, encoded by the bundled LAME library.
 *
 * Constant bit rate, joint stereo, quality 2 (LAME's "high quality"
 * preset for speed).  The first frame of the file is LAME's Info tag, which
 * is written again at the end with the true frame count, the encoder delay
 * and the padding: players that honour it (most do) give back exactly the
 * frames that were exported; others play the delay (576 + 529 frames of
 * silence at the start) and up to a frame of padding at the end.  No ID3
 * tags.
 */
#include "export_private.h"

#include "breadmix/bm_platform.h"
#include "breadmix/bm_util.h"

#include <lame.h>
#include <stdlib.h>

const char *bm_export_mp3_version(void)
{
    return get_lame_version();
}

uint32_t bm_export_mp3_rate(uint32_t rate)
{
    static const uint32_t ok[] = { 8000, 11025, 12000, 16000, 22050, 24000, 32000, 44100, 48000 };
    for (size_t i = 0; i < BM_ARRAY_LEN(ok); i++)
        if (ok[i] == rate) return rate;
    return rate % 11025u == 0 ? 44100u : 48000u;
}

/* For BM_EXPORT_CHUNK frames: LAME's own rule, 1.25 x samples + 7200. */
#define MP3_BUF (BM_EXPORT_CHUNK * 5u / 4u + 7200u)

typedef struct mp3_writer {
    bm_export_writer base;
    lame_t           gf;
    bm_file         *f;
    uint64_t         bytes;
    bool             failed;
    unsigned char    buf[MP3_BUF];
} mp3_writer;

static int put(mp3_writer *w, const unsigned char *p, int n)
{
    if (n < 0) return BM_ERR;
    if (n == 0) return BM_OK;
    int rc = bm_file_write(w->f, p, (size_t)n);
    if (rc != BM_OK) return rc;
    w->bytes += (uint64_t)n;
    return BM_OK;
}

static int mp3_write(bm_export_writer *bw, const float *stereo, uint32_t frames)
{
    mp3_writer *w = (mp3_writer *)bw;
    if (w->failed) return BM_ERR_IO;
    while (frames > 0) {
        const uint32_t n = frames < BM_EXPORT_CHUNK ? frames : BM_EXPORT_CHUNK;
        int got = lame_encode_buffer_interleaved_ieee_float(w->gf, stereo, (int)n, w->buf, (int)sizeof w->buf);
        int rc = got < 0 ? BM_ERR : put(w, w->buf, got);
        if (rc != BM_OK) {
            w->failed = true;
            return rc;
        }
        stereo += 2 * n;
        frames -= n;
    }
    return BM_OK;
}

static int mp3_close(bm_export_writer *bw, bool keep, uint64_t *bytes)
{
    mp3_writer *w = (mp3_writer *)bw;
    int rc = w->failed ? BM_ERR_IO : BM_OK;
    if (keep && rc == BM_OK) {
        rc = put(w, w->buf, lame_encode_flush(w->gf, w->buf, (int)sizeof w->buf));
        /* The Info tag with the true counts, over the empty one LAME wrote
         * as the file's first frame. */
        const size_t t = rc == BM_OK ? lame_get_lametag_frame(w->gf, w->buf, sizeof w->buf) : 0;
        if (t > 0 && t <= sizeof w->buf) rc = bm_file_pwrite(w->f, w->buf, t, 0);
        if (rc == BM_OK) rc = bm_file_sync(w->f);
    }
    if (bytes) *bytes = w->bytes;
    lame_close(w->gf);
    bm_file_close(w->f);
    free(w);
    return rc;
}

static const bm_export_writer_ops mp3_ops = { mp3_write, mp3_close };

int bm_export_mp3_open(bm_export_writer **out, const char *path,
                       uint32_t sample_rate, uint16_t kbps)
{
    *out = NULL;
    mp3_writer *w = calloc(1, sizeof *w);
    if (!w) return BM_ERR_NOMEM;
    w->base.ops = &mp3_ops;
    w->gf = lame_init();
    if (!w->gf) {
        free(w);
        return BM_ERR_NOMEM;
    }
    lame_set_write_id3tag_automatic(w->gf, 0);
    if (lame_set_in_samplerate(w->gf, (int)sample_rate) < 0 ||
        lame_set_out_samplerate(w->gf, (int)bm_export_mp3_rate(sample_rate)) < 0 ||
        lame_set_num_channels(w->gf, 2) < 0 || lame_set_brate(w->gf, kbps) < 0 ||
        lame_set_mode(w->gf, JOINT_STEREO) < 0 || lame_set_quality(w->gf, 2) < 0 ||
        lame_set_bWriteVbrTag(w->gf, 1) < 0 ||
        lame_init_params(w->gf) < 0) {
        lame_close(w->gf);
        free(w);
        return BM_ERR_INVALID;
    }
    int rc = bm_file_open(&w->f, path, BM_FILE_WRITE | BM_FILE_CREATE | BM_FILE_EXCL);
    if (rc != BM_OK) {
        lame_close(w->gf);
        free(w);
        return rc;
    }
    *out = &w->base;
    return BM_OK;
}
