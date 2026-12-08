/*
 * bm_insert.h - the insert slot: where effects will go.
 *
 * SHARED, FROZEN (phase 1).  Helpers in src/core/insert.c, tested in
 * tests/test_insert.c.  There are no effects in v1; this file fixes the
 * shape they will have, so adding one later touches no mixer code.
 *
 * Every strip (track, bus, master) owns one bm_insert_chain of
 * Occupied slots, processed in slot order:
 *
 *   track    source -> [inserts] -> mute -> fader -> pan -> sends, master
 *            (the recorder taps the source BEFORE the inserts: takes are dry)
 *   bus      sum of sends -> [inserts] -> mute -> fader -> balance -> master
 *   master   sum -> [inserts] -> mute -> fader -> outputs
 *
 * A processor works in place on planar float blocks of the strip's channel
 * count (1 or 2 for a track, 2 for a bus and the master).
 *
 * External side-chain (added after v1).  A dynamics processor on a bus or
 * the master can have its detector listen to a track instead of to its own
 * input: the processor implements process_keyed, and the mixer calls it
 * instead of process for as long as BM_CTL_INSERT_KEY keys the slot
 * (docs/ARCHITECTURE.md, section 12).  The key is only listened to: it is
 * never added to the audio.
 */
#ifndef BREADMIX_BM_INSERT_H
#define BREADMIX_BM_INSERT_H

#include "bm_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct bm_processor bm_processor;

/* Optional RT measurement for one block. Peaks are linear (1 = full scale);
 * min_gain is the smallest actual wet dynamics gain (1 = no reduction). */
#define BM_SPECTRUM_BINS 384u  /* log-spaced centers, 20 Hz .. 20 kHz */
typedef struct bm_spectrum {
    bool ready;
    uint8_t level[2][BM_SPECTRUM_BINS]; /* pre/post, dBFS + 96, 0 = floor */
} bm_spectrum;

typedef struct bm_dynamics_meter {
    float input, output, detector, min_gain;
    float band_gr_db[3];  /* Multiband: maximum applied reduction, low to high */
    bm_spectrum spectrum; /* only set by a watched spectral insert */
} bm_dynamics_meter;

typedef struct bm_proc_setup {
    uint32_t sample_rate;
    uint32_t max_block;    /* process() never gets more frames than this */
    uint32_t channels;     /* of the strip it will sit on */
} bm_proc_setup;

/*
 * The fixed block-processing interface.  "control" = called on a control
 * thread, may allocate and block.  "RT" = called on the realtime audio
 * thread: no locks, no allocation, no system calls.
 */
typedef struct bm_processor_vtbl {
    /* Stable type name, stored in sessions ("eq4", "comp"). */
    const char *type;

    /* control.  Allocate everything process() will need.  Called once,
     * before the processor is handed to the RT thread. */
    int (*prepare)(bm_processor *p, const bm_proc_setup *setup);

    /* RT.  Forget all history (delay lines, envelopes): the audio that
     * follows is unrelated to what came before (seek, bypass off). */
    void (*reset)(bm_processor *p);

    /* RT.  Process nframes frames of `channels` channels in place.
     * io[c] is an array of nframes samples. */
    void (*process)(bm_processor *p, bm_sample_t *const *io, uint32_t channels,
                    uint32_t nframes);

    /* RT, between blocks.  Set parameter number `param` (the processor's
     * own numbering).  The processor smooths the change itself. */
    void (*set_param)(bm_processor *p, uint32_t param, float value);

    /* Any thread; constant after prepare.  Delay it adds, in frames. */
    uint32_t (*latency_frames)(bm_processor *p);

    /* control.  Only after the RT thread has given the processor back
     * (BM_EVT_INSERT_RETIRED) or before it ever saw it. */
    void (*destroy)(bm_processor *p);

    /*
     * RT, optional: NULL = the processor has no side-chain input (it always
     * listens to itself).  Like process(), but whatever the processor
     * measures (its detector) is taken from `key` instead of from io:
     * key[c] for c < key_channels (1 or 2, whatever `channels` is), nframes
     * samples each, read-only and never the same memory as io; key frame i
     * is the same instant as io frame i.  The audio that is processed is
     * still io.  The host calls this instead of process() while the slot is
     * keyed and process() otherwise; a change between the two is not a
     * reset (the detector's state goes on).  Bit for bit the same as
     * process() would give when key holds the same samples as io.
     */
    void (*process_keyed)(bm_processor *p, bm_sample_t *const *io, uint32_t channels,
                          const bm_sample_t *const *key, uint32_t key_channels,
                          uint32_t nframes);
    /* RT, optional. Like process/process_keyed, but also fills one block's
     * dynamics meters. key_ch == 0 means self; no change to audio or state. */
    void (*process_metered)(bm_processor *p, bm_sample_t *const *io, uint32_t channels,
                            const bm_sample_t *const *key, uint32_t key_channels,
                            uint32_t nframes, bm_dynamics_meter *out);
} bm_processor_vtbl;

/* Every processor struct starts with this. */
struct bm_processor {
    const bm_processor_vtbl *vt;
};

typedef struct bm_insert_slot {
    struct bm_insert_slot *next;
    bm_processor *proc;
    uint32_t      key;        /* mixer routing metadata */
    uint8_t       index;
    uint8_t       channels;   /* mixer channel count at install */
    bool          bypass;
} bm_insert_slot;

/* Shared by every chain in a mixer. Realtime insertion/removal only moves
 * nodes between the free list and the sorted occupied lists. */
typedef struct bm_insert_pool {
    bm_insert_slot *free;
    bm_insert_slot nodes[BM_INSERT_CAPACITY];
} bm_insert_pool;

typedef struct bm_insert_chain {
    bm_insert_pool *pool;
    bm_insert_slot *head;
} bm_insert_chain;

void bm_insert_pool_init(bm_insert_pool *pool);
void bm_insert_chain_init(bm_insert_chain *c, bm_insert_pool *pool);

/* RT. Occupied position, or NULL. */
bm_insert_slot *bm_insert_chain_find(bm_insert_chain *c, uint32_t slot);

/* RT.  Runs every occupied, non-bypassed slot in order, in place. */
void bm_insert_chain_process(bm_insert_chain *c, bm_sample_t *const *io,
                             uint32_t channels, uint32_t nframes);

/*
 * RT.  Puts `proc` (may be NULL) into a slot and returns what was there
 * (may be NULL); the caller sends that back to the control side to be
 * destroyed.  An invalid slot or exhausted pool returns `proc` itself: nothing was installed
 * and the caller retires it.
 */
bm_processor *bm_insert_chain_set(bm_insert_chain *c, uint32_t slot, bm_processor *proc);

/* RT.  Bypass on / off.  Switching bypass off resets the processor. */
void bm_insert_chain_bypass(bm_insert_chain *c, uint32_t slot, bool bypass);

/* RT.  Forwards to the processor in the slot, if any. */
void bm_insert_chain_set_param(bm_insert_chain *c, uint32_t slot, uint32_t param, float value);

/* RT.  Resets every processor in the chain. */
void bm_insert_chain_reset(bm_insert_chain *c);

/* Sum of the latencies of the active (occupied, not bypassed) slots. */
uint32_t bm_insert_chain_latency(const bm_insert_chain *c);

#ifdef __cplusplus
}
#endif

#endif /* BREADMIX_BM_INSERT_H */
