/*
 * playback_stub.c - STUB.  Phase (g) replaces this file (and adds others in
 * this directory) with disk streaming and automation replay.
 */
#include "breadmix/bm_playback.h"

#include <stdlib.h>
#include <string.h>

struct bm_playback {
    bm_playback_config cfg;
};

bm_playback *bm_playback_create(const bm_playback_config *cfg)
{
    if (!cfg) return NULL;
    bm_playback *pb = calloc(1, sizeof *pb);
    if (pb) pb->cfg = *cfg;
    return pb;
}

void bm_playback_destroy(bm_playback *pb)
{
    free(pb);
}

int bm_playback_open(bm_playback *pb, const char *take_dir, const bm_model *model,
                     bm_take_info *info)
{
    (void)pb;
    (void)take_dir;
    (void)model;
    if (info) memset(info, 0, sizeof *info);
    return BM_ERR_NOT_IMPLEMENTED;
}

void bm_playback_close(bm_playback *pb)
{
    (void)pb;
}

int bm_playback_locate(bm_playback *pb, bm_frames_t take_frame, uint32_t epoch,
                       bool replay_automation)
{
    (void)pb;
    (void)take_frame;
    (void)epoch;
    (void)replay_automation;
    return BM_ERR_NOT_IMPLEMENTED;
}

void bm_playback_rt_read(bm_playback *pb, bm_playback_block *blk)
{
    (void)pb;
    blk->filled = 0;
    blk->end = true;   /* nothing to play: the transport stops by itself */
}

void bm_playback_get_stats(bm_playback *pb, bm_playback_stats *out)
{
    (void)pb;
    memset(out, 0, sizeof *out);
}
