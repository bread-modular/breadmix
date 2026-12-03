/*
 * midi_stub.c - STUB.  Phase (f) replaces this file (and adds others in
 * this directory) with the parser and the controller mapping.
 */
#include "breadmix/bm_midi.h"

#include <stdlib.h>
#include <string.h>

struct bm_midi_control {
    bm_midi_backend *backend;
    bm_midi_sink     sink;
};

void bm_midi_parser_init(bm_midi_parser *p)
{
    memset(p, 0, sizeof *p);
}

bool bm_midi_parser_feed(bm_midi_parser *p, uint8_t byte, bm_midi_msg *out)
{
    (void)p;
    (void)byte;
    (void)out;
    return false;
}

bm_midi_control *bm_midi_control_create(bm_midi_backend *backend, const bm_midi_sink *sink)
{
    if (!sink) return NULL;
    bm_midi_control *mc = calloc(1, sizeof *mc);
    if (mc) {
        mc->backend = backend;
        mc->sink = *sink;
    }
    return mc;
}

void bm_midi_control_destroy(bm_midi_control *mc)
{
    free(mc);
}

int bm_midi_control_start(bm_midi_control *mc)
{
    (void)mc;
    return BM_ERR_NOT_IMPLEMENTED;
}

int bm_midi_control_stop(bm_midi_control *mc)
{
    (void)mc;
    return BM_OK;
}

int bm_midi_control_set_mappings(bm_midi_control *mc, const bm_midi_mapping *maps, uint32_t n)
{
    (void)mc;
    (void)maps;
    (void)n;
    return BM_OK;   /* nothing to keep in step yet */
}

int bm_midi_control_learn(bm_midi_control *mc, const bm_midi_mapping *target)
{
    (void)mc;
    (void)target;
    return BM_ERR_NOT_IMPLEMENTED;
}

bool bm_midi_control_learning(bm_midi_control *mc, bm_midi_mapping *target)
{
    (void)mc;
    (void)target;
    return false;
}
