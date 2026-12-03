/*
 * rawmidi.h - what the raw MIDI backend asks of the kernel, as a table, so
 * that its thread can be tested on pipes in a directory of the test's own
 * (tests/os/linux/test_rawmidi.c).  Private to src/os/linux/midi/.
 */
#ifndef BREADMIX_RAWMIDI_H
#define BREADMIX_RAWMIDI_H

#include "breadmix/bm_midi_backend.h"

#define RAWMIDI_MAX_SUBDEVICES 16

/* The input subdevices of one device node. */
typedef struct rawmidi_desc {
    char card_id[16];                       /* "nanoKONTROL2"; the kernel keeps them unique */
    int  n_sub;                             /* 0 = the device has no input */
    char name[RAWMIDI_MAX_SUBDEVICES][BM_NAME_LEN];   /* "" = not in use: skip it */
} rawmidi_desc;

typedef struct rawmidi_kernel {
    const char *dir;                        /* "/dev/snd": holds midiC<card>D<device> */
    void       *user;
    /* False when the device cannot be described (it has just gone). */
    bool (*describe)(void *user, int card, int device, rawmidi_desc *out);
    /* A non-blocking descriptor for one input subdevice, or -errno. */
    int  (*open_input)(void *user, int card, int device, int sub);
    /* Bytes the kernel threw away since the last call because nobody read
     * them in time. */
    uint64_t (*overruns)(void *user, int fd);
    uint32_t settle_ms;                     /* from the last change in `dir` to the look */
    uint32_t retry_ms;                      /* between attempts to open a port that refused */
} rawmidi_kernel;

/* The real one (rawmidi_kernel.c). */
extern const rawmidi_kernel rawmidi_linux;

/* A backend on any such table; `k` is copied, its strings are not. */
bm_midi_backend *rawmidi_create_on(const rawmidi_kernel *k);

#endif /* BREADMIX_RAWMIDI_H */
