/*
 * recorder_stub.c - STUB.  Phase (c) replaces this file (and adds others in
 * this directory) with the recorder and the recovery pass (the RF64 code is in rf64.c).
 *
 * A stub recorder must never pretend to record: start fails with
 * BM_ERR_NOT_IMPLEMENTED, so the transport never enters "recording".
 */
#include "breadmix/bm_recorder.h"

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
