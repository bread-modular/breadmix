/*
 * mixer_stub.c - STUB.  Phase (b) replaces this file (and adds others in
 * this directory) with the real mixer.  The stub mixes nothing: the outputs
 * stay silent and the meters read zero.
 */
#include "breadmix/bm_mixer.h"

#include <stdlib.h>
#include <string.h>

struct bm_mixer {
    bm_mixer_config cfg;
};

bm_mixer *bm_mixer_create(const bm_mixer_config *cfg)
{
    if (!cfg) return NULL;
    bm_mixer *m = calloc(1, sizeof *m);
    if (m) m->cfg = *cfg;
    return m;
}

void bm_mixer_destroy(bm_mixer *m)
{
    free(m);
}

void *bm_mixer_rt_apply(bm_mixer *m, const bm_ctl_msg *msg)
{
    (void)m;
    /* The stub has no slots: a processor handed to it comes straight back,
     * so its owner can destroy it and nothing leaks. */
    if (msg->type == BM_CTL_INSERT_SET) return msg->data.ptr;
    return NULL;
}

void bm_mixer_rt_process(bm_mixer *m, const bm_mix_io *io)
{
    (void)m;
    (void)io;
}

void bm_mixer_rt_collect_meters(bm_mixer *m, bm_meter_snapshot *out)
{
    (void)m;
    memset(out->track_in, 0, sizeof out->track_in);
    memset(out->track_out, 0, sizeof out->track_out);
    memset(out->bus_out, 0, sizeof out->bus_out);
    memset(out->master_out, 0, sizeof out->master_out);
}
