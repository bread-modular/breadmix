/*
 * recorder_stub.c - STUB.  Phase (c) replaces this file (and adds others in
 * this directory) with the recorder, the RF64 code and the recovery pass.
 *
 * A stub recorder must never pretend to record: start fails with
 * BM_ERR_NOT_IMPLEMENTED, so the transport never enters "recording".
 */
#include "breadmix/bm_recorder.h"
#include "breadmix/bm_rf64.h"

#include <stdlib.h>
#include <string.h>

struct bm_recorder {
    bm_recorder_config cfg;
};

bm_recorder *bm_recorder_create(const bm_recorder_config *cfg)
{
    if (!cfg) return NULL;
    bm_recorder *r = calloc(1, sizeof *r);
    if (r) r->cfg = *cfg;
    return r;
}

void bm_recorder_destroy(bm_recorder *r)
{
    free(r);
}

int bm_recorder_start(bm_recorder *r, const bm_take_spec *spec)
{
    (void)r;
    (void)spec;
    return BM_ERR_NOT_IMPLEMENTED;
}

bool bm_recorder_rt_write(bm_recorder *r, bm_frames_t take_frame, uint32_t nframes,
                          const bm_sample_t *const *chans, uint32_t n_chans)
{
    (void)r;
    (void)take_frame;
    (void)nframes;
    (void)chans;
    (void)n_chans;
    return false;   /* nothing was stored */
}

int bm_recorder_stop(bm_recorder *r, bm_frames_t take_frames)
{
    (void)r;
    (void)take_frames;
    return BM_ERR_NOT_IMPLEMENTED;
}

void bm_recorder_get_stats(bm_recorder *r, bm_recorder_stats *out)
{
    (void)r;
    memset(out, 0, sizeof *out);
}

int bm_recover_take(const char *take_dir, bm_recover_report *report)
{
    (void)take_dir;
    if (report) memset(report, 0, sizeof *report);
    return BM_ERR_NOT_IMPLEMENTED;
}

int bm_recover_session(const char *session_dir, bm_recover_report *report)
{
    (void)session_dir;
    if (report) memset(report, 0, sizeof *report);
    return BM_ERR_NOT_IMPLEMENTED;
}

/* ---- bm_rf64.h ---------------------------------------------------------- */

int bm_rf64_create(bm_rf64_writer **out, const char *path,
                   const bm_wav_format *fmt, const bm_wav_ident *ident)
{
    (void)path;
    (void)fmt;
    (void)ident;
    if (out) *out = NULL;
    return BM_ERR_NOT_IMPLEMENTED;
}

int bm_rf64_write(bm_rf64_writer *w, const bm_sample_t *const *chans, uint32_t nframes)
{
    (void)w;
    (void)chans;
    (void)nframes;
    return BM_ERR_NOT_IMPLEMENTED;
}

int bm_rf64_write_silence(bm_rf64_writer *w, uint64_t nframes)
{
    (void)w;
    (void)nframes;
    return BM_ERR_NOT_IMPLEMENTED;
}

int bm_rf64_flush(bm_rf64_writer *w)
{
    (void)w;
    return BM_ERR_NOT_IMPLEMENTED;
}

uint64_t bm_rf64_frames(bm_rf64_writer *w)
{
    (void)w;
    return 0;
}

int bm_rf64_close(bm_rf64_writer *w)
{
    (void)w;
    return BM_ERR_NOT_IMPLEMENTED;
}

int bm_rf64_open(bm_rf64_reader **out, const char *path, bm_wav_format *fmt,
                 bm_wav_ident *ident, uint64_t *frames)
{
    (void)path;
    (void)fmt;
    (void)ident;
    (void)frames;
    if (out) *out = NULL;
    return BM_ERR_NOT_IMPLEMENTED;
}

int64_t bm_rf64_read(bm_rf64_reader *r, uint64_t pos, bm_sample_t *const *chans,
                     uint32_t nframes)
{
    (void)r;
    (void)pos;
    (void)chans;
    (void)nframes;
    return BM_ERR_NOT_IMPLEMENTED;
}

void bm_rf64_reader_close(bm_rf64_reader *r)
{
    (void)r;
}

int bm_rf64_repair(const char *path, uint64_t *frames)
{
    (void)path;
    (void)frames;
    return BM_ERR_NOT_IMPLEMENTED;
}
