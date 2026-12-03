/*
 * dummy_midi.c - the dummy MIDI backend: two ports, bytes injected by tests
 * (see bm_midi_backend.h).
 */
#include "breadmix/bm_midi_backend.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DUMMY_MIDI_PORTS 2

typedef struct dummy_midi {
    bm_midi_backend   base;
    bm_midi_config    cfg;
    bool              started;
    bm_midi_port_info ports[DUMMY_MIDI_PORTS];
    uint64_t          clock_ns;   /* virtual: 1 ms per injected chunk */
} dummy_midi;

static int dm_enumerate(bm_midi_backend *b, bm_midi_port_info *out, int max)
{
    dummy_midi *d = (dummy_midi *)b;
    for (int i = 0; i < DUMMY_MIDI_PORTS && i < max; i++) out[i] = d->ports[i];
    return DUMMY_MIDI_PORTS;
}

static int dm_start(bm_midi_backend *b, const bm_midi_config *cfg)
{
    dummy_midi *d = (dummy_midi *)b;
    if (!cfg || !cfg->on_input) return BM_ERR_INVALID;
    if (d->started) return BM_ERR_STATE;
    d->cfg = *cfg;
    d->started = true;
    return BM_OK;
}

static int dm_stop(bm_midi_backend *b)
{
    ((dummy_midi *)b)->started = false;
    return BM_OK;
}

static void dm_destroy(bm_midi_backend *b)
{
    free(b);
}

static const bm_midi_backend_vtbl k_dummy_midi_vtbl = {
    "dummy",
    dm_enumerate,
    dm_start,
    dm_stop,
    dm_destroy,
};

bm_midi_backend *bm_midi_dummy_create(void)
{
    dummy_midi *d = calloc(1, sizeof *d);
    if (!d) return NULL;
    d->base.vt = &k_dummy_midi_vtbl;
    for (int i = 0; i < DUMMY_MIDI_PORTS; i++) {
        snprintf(d->ports[i].id, sizeof d->ports[i].id, "dummy-midi:%d", i);
        snprintf(d->ports[i].name, sizeof d->ports[i].name, "Dummy MIDI %d", i);
    }
    return &d->base;
}

int bm_midi_dummy_inject(bm_midi_backend *b, uint32_t port, const uint8_t *bytes, size_t n)
{
    if (!b || b->vt != &k_dummy_midi_vtbl) return BM_ERR_INVALID;
    dummy_midi *d = (dummy_midi *)b;
    if (!d->started) return BM_ERR_STATE;
    if (port >= DUMMY_MIDI_PORTS) return BM_ERR_INVALID;
    d->clock_ns += 1000000;
    d->cfg.on_input(d->cfg.user, &d->ports[port], d->clock_ns, bytes, n);
    return BM_OK;
}
