/*
 * dummy_midi.c - the dummy MIDI backend: two ports, bytes injected by tests
 * (see bm_midi_backend.h).
 */
#include "breadmix/bm_midi_backend.h"

#include "breadmix/bm_platform.h"
#include "breadmix/bm_util.h"

#include <stdatomic.h>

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
    /* bm_midi_dummy_follow: a file whose growth is the input of port 0 */
    bm_mutex         *lock;       /* one chunk at a time, from whichever thread */
    bm_thread        *follower;
    atomic_bool       quit;
    char              path[BM_PATH_LEN];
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
    bm_mutex_lock(d->lock);
    const bool was = d->started;
    if (!was) {
        d->cfg = *cfg;
        d->started = true;
    }
    bm_mutex_unlock(d->lock);
    return was ? BM_ERR_STATE : BM_OK;
}

static int dm_stop(bm_midi_backend *b)
{
    dummy_midi *d = (dummy_midi *)b;
    bm_mutex_lock(d->lock);     /* not while a chunk is being delivered */
    d->started = false;
    bm_mutex_unlock(d->lock);
    return BM_OK;
}

static void dm_destroy(bm_midi_backend *b)
{
    dummy_midi *d = (dummy_midi *)b;
    if (d->follower) {
        atomic_store(&d->quit, true);
        bm_thread_join(d->follower);
    }
    if (d->lock) bm_mutex_destroy(d->lock);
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
    d->lock = bm_mutex_create();
    if (!d->lock) {
        free(d);
        return NULL;
    }
    atomic_init(&d->quit, false);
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
    if (port >= DUMMY_MIDI_PORTS) return BM_ERR_INVALID;
    bm_mutex_lock(d->lock);
    const bool started = d->started;
    if (started) {
        d->clock_ns += 1000000;
        d->cfg.on_input(d->cfg.user, &d->ports[port], d->clock_ns, bytes, n);
    }
    bm_mutex_unlock(d->lock);
    return started ? BM_OK : BM_ERR_STATE;
}

/* Reads what has been appended to the file since the last look, every two
 * milliseconds: the dummy's "cable". */
static void follow_main(void *arg)
{
    dummy_midi *d = arg;
    bm_file *f = NULL;
    uint64_t at = 0;
    uint8_t buf[1024];
    while (!atomic_load(&d->quit)) {
        if (!f && bm_file_open(&f, d->path, BM_FILE_READ) != BM_OK) f = NULL;
        int64_t got = f ? bm_file_pread(f, buf, sizeof buf, at) : 0;
        if (got > 0) {
            /* Bytes that come before the backend is started are dropped,
             * as a cable would drop them. */
            (void)bm_midi_dummy_inject(&d->base, 0, buf, (size_t)got);
            at += (uint64_t)got;
            continue;
        }
        bm_sleep_ns(2 * 1000 * 1000);
    }
    bm_file_close(f);
}

int bm_midi_dummy_follow(bm_midi_backend *b, const char *path)
{
    if (!b || b->vt != &k_dummy_midi_vtbl || !path || !*path) return BM_ERR_INVALID;
    dummy_midi *d = (dummy_midi *)b;
    if (d->follower) return BM_ERR_STATE;
    if (!bm_strlcpy(d->path, path, sizeof d->path)) return BM_ERR_INVALID;
    d->follower = bm_thread_create("bm-midi-file", BM_PRIO_NORMAL, follow_main, d);
    return d->follower ? BM_OK : BM_ERR_NOMEM;
}
