/*
 * server_stub.c - STUB.  Phase (d) replaces this file (and adds others in
 * this directory) with the HTTP + WebSocket server.
 */
#include "breadmix/bm_server.h"

#include <stdlib.h>

struct bm_server {
    bm_server_config cfg;
};

bm_server *bm_server_create(const bm_server_config *cfg)
{
    if (!cfg || !cfg->app) return NULL;
    bm_server *s = calloc(1, sizeof *s);
    if (s) s->cfg = *cfg;
    return s;
}

int bm_server_start(bm_server *s)
{
    (void)s;
    return BM_ERR_NOT_IMPLEMENTED;
}

uint16_t bm_server_port(bm_server *s)
{
    (void)s;
    return 0;
}

void bm_server_stop(bm_server *s)
{
    (void)s;
}

void bm_server_destroy(bm_server *s)
{
    free(s);
}
