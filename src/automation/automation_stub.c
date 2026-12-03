/*
 * automation_stub.c - STUB.  Phase (f) replaces this file (and adds others
 * in this directory).  Like the recorder stub it never pretends to work.
 */
#include "breadmix/bm_automation.h"

#include <stdlib.h>

struct bm_automation {
    bm_automation_config cfg;
};

bm_automation *bm_automation_create(const bm_automation_config *cfg)
{
    if (!cfg) return NULL;
    bm_automation *a = calloc(1, sizeof *a);
    if (a) a->cfg = *cfg;
    return a;
}

void bm_automation_destroy(bm_automation *a)
{
    free(a);
}

int bm_automation_start(bm_automation *a, const char *take_dir, const bm_model *model,
                        const uint8_t take_uuid[16], int64_t start_unix_ms)
{
    (void)a;
    (void)take_dir;
    (void)model;
    (void)take_uuid;
    (void)start_unix_ms;
    return BM_ERR_NOT_IMPLEMENTED;
}

void bm_automation_rt_capture(bm_automation *a, bm_frames_t take_frame,
                              const bm_ctl_msg *msg)
{
    (void)a;
    (void)take_frame;
    (void)msg;
}

int bm_automation_stop(bm_automation *a, bm_frames_t take_frames)
{
    (void)a;
    (void)take_frames;
    return BM_ERR_NOT_IMPLEMENTED;
}

uint64_t bm_automation_dropped(bm_automation *a)
{
    (void)a;
    return 0;
}

int bm_autolog_open(bm_autolog **out, const char *take_dir)
{
    (void)take_dir;
    if (out) *out = NULL;
    return BM_ERR_NOT_IMPLEMENTED;
}

void bm_autolog_close(bm_autolog *log)
{
    (void)log;
}

int bm_autolog_seek(bm_autolog *log, bm_frames_t take_frame, bm_auto_event *state, int max)
{
    (void)log;
    (void)take_frame;
    (void)state;
    (void)max;
    return BM_ERR_NOT_IMPLEMENTED;
}

int bm_autolog_next(bm_autolog *log, bm_auto_event *out)
{
    (void)log;
    (void)out;
    return BM_ERR_NOT_IMPLEMENTED;
}

int bm_automation_export_mid(const char *take_dir, uint32_t sample_rate,
                             const bm_model *model, uint32_t take_number)
{
    (void)take_dir;
    (void)sample_rate;
    (void)model;
    (void)take_number;
    return BM_ERR_NOT_IMPLEMENTED;
}
