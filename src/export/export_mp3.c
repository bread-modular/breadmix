/*
 * export_mp3.c - MP3 files of an export, encoded by LAME (libmp3lame), the
 * encoder every Linux distribution and Homebrew carry.  It is loaded when
 * the daemon starts (bm_dl_open), never linked: without it the build and
 * everything else work, and an MP3 export answers `unsupported`.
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

#include <stdlib.h>
#include <string.h>

/* The few functions of lame.h we use; their signatures have been stable
 * since LAME 3.99 (2011).  lame_t is a pointer to an opaque struct. */
typedef void *lame_t;
typedef lame_t (*fn_init)(void);
typedef int (*fn_set_int)(lame_t, int);
typedef void (*fn_set_void)(lame_t, int);   /* lame_set_write_id3tag_automatic */
typedef int (*fn_lame)(lame_t);
typedef int (*fn_encode_float)(lame_t, const float *, int, unsigned char *, int);
typedef int (*fn_flush)(lame_t, unsigned char *, int);
typedef size_t (*fn_tag)(lame_t, unsigned char *, size_t);
typedef const char *(*fn_version)(void);

struct bm_lame {
    bm_dl          *dl;
    fn_init         init;
    fn_set_int      in_rate, out_rate, channels, brate, mode, quality, vbr_tag;
    fn_set_void     id3_auto;
    fn_lame         init_params, close;
    fn_encode_float encode;
    fn_flush        flush;
    fn_tag          tag;
};

#define JOINT_STEREO 1   /* MPEG_mode of lame.h */

/* dlsym gives an object pointer; ISO C does not convert that to a function
 * pointer, so the bits are copied. */
static bool sym(bm_dl *dl, const char *name, void *fn, size_t size)
{
    void *p = bm_dl_sym(dl, name);
    if (!p || size != sizeof p) return false;
    memcpy(fn, &p, size);
    return true;
}
#define SYM(name, field) sym(l->dl, name, &l->field, sizeof l->field)

bm_lame *bm_lame_load(const char *path, char *version, size_t version_len)
{
    static const char *const names[] = {
        "libmp3lame.so.0", "libmp3lame.so",
        "libmp3lame.0.dylib", "libmp3lame.dylib",
        "/opt/homebrew/lib/libmp3lame.0.dylib", "/usr/local/lib/libmp3lame.0.dylib",
        "/opt/local/lib/libmp3lame.0.dylib",
    };
    if (version && version_len) version[0] = '\0';
    if (path && !path[0]) return NULL;
    bm_lame *l = calloc(1, sizeof *l);
    if (!l) return NULL;
    l->dl = path ? bm_dl_open(&path, 1) : bm_dl_open(names, BM_ARRAY_LEN(names));
    fn_version ver = NULL;
    const bool ok = l->dl && SYM("lame_init", init) && SYM("lame_set_in_samplerate", in_rate) &&
                    SYM("lame_set_out_samplerate", out_rate) &&
                    SYM("lame_set_num_channels", channels) && SYM("lame_set_brate", brate) &&
                    SYM("lame_set_mode", mode) && SYM("lame_set_quality", quality) &&
                    SYM("lame_set_bWriteVbrTag", vbr_tag) &&
                    SYM("lame_set_write_id3tag_automatic", id3_auto) &&
                    SYM("lame_init_params", init_params) && SYM("lame_close", close) &&
                    SYM("lame_encode_buffer_interleaved_ieee_float", encode) &&
                    SYM("lame_encode_flush", flush) && SYM("lame_get_lametag_frame", tag) &&
                    sym(l->dl, "get_lame_version", &ver, sizeof ver);
    if (!ok) {
        if (l->dl) bm_log(BM_LOG_WARN, "export: the LAME library found is too old for MP3 (3.99.5 or newer is needed)");
        bm_lame_unload(l);
        return NULL;
    }
    if (version && version_len) bm_strlcpy(version, ver(), version_len);
    return l;
}

void bm_lame_unload(bm_lame *l)
{
    if (!l) return;
    bm_dl_close(l->dl);
    free(l);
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
    bm_lame         *l;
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
        int got = w->l->encode(w->gf, stereo, (int)n, w->buf, (int)sizeof w->buf);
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
        rc = put(w, w->buf, w->l->flush(w->gf, w->buf, (int)sizeof w->buf));
        /* The Info tag with the true counts, over the empty one LAME wrote
         * as the file's first frame. */
        const size_t t = rc == BM_OK ? w->l->tag(w->gf, w->buf, sizeof w->buf) : 0;
        if (t > 0 && t <= sizeof w->buf) rc = bm_file_pwrite(w->f, w->buf, t, 0);
        if (rc == BM_OK) rc = bm_file_sync(w->f);
    }
    if (bytes) *bytes = w->bytes;
    w->l->close(w->gf);
    bm_file_close(w->f);
    free(w);
    return rc;
}

static const bm_export_writer_ops mp3_ops = { mp3_write, mp3_close };

int bm_export_mp3_open(bm_export_writer **out, bm_lame *l, const char *path,
                       uint32_t sample_rate, uint16_t kbps)
{
    *out = NULL;
    if (!l) return BM_ERR_UNSUPPORTED;
    mp3_writer *w = calloc(1, sizeof *w);
    if (!w) return BM_ERR_NOMEM;
    w->base.ops = &mp3_ops;
    w->l = l;
    w->gf = l->init();
    if (!w->gf) {
        free(w);
        return BM_ERR_NOMEM;
    }
    if (l->in_rate(w->gf, (int)sample_rate) < 0 ||
        l->out_rate(w->gf, (int)bm_export_mp3_rate(sample_rate)) < 0 ||
        l->channels(w->gf, 2) < 0 || l->brate(w->gf, kbps) < 0 ||
        l->mode(w->gf, JOINT_STEREO) < 0 || l->quality(w->gf, 2) < 0 ||
        l->vbr_tag(w->gf, 1) < 0 || (l->id3_auto(w->gf, 0), l->init_params(w->gf) < 0)) {
        l->close(w->gf);
        free(w);
        return BM_ERR_INVALID;
    }
    int rc = bm_file_open(&w->f, path, BM_FILE_WRITE | BM_FILE_CREATE | BM_FILE_EXCL);
    if (rc != BM_OK) {
        l->close(w->gf);
        free(w);
        return rc;
    }
    *out = &w->base;
    return BM_OK;
}
