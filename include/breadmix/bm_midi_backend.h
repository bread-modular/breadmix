/*
 * bm_midi_backend.h - the MIDI device interface (input only in v1).
 *
 * SHARED, FROZEN (phase 1).  Implementations:
 *   src/backend/dummy_midi.c           bytes injected by tests (phase 1)
 *   src/os/linux/midi/                 raw read of /dev/snd/midiC*D* (phase f)
 *   src/os/macos/, src/os/windows/     CoreMIDI, system MIDI API (later)
 *
 * A backend delivers RAW BYTES with a time stamp, exactly as they came off
 * the wire: running status, interleaved realtime bytes and SysEx included.
 * Turning bytes into messages is portable code (bm_midi.h, phase f), so
 * every OS shares one parser.
 */
#ifndef BREADMIX_BM_MIDI_BACKEND_H
#define BREADMIX_BM_MIDI_BACKEND_H

#include "bm_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct bm_midi_port_info {
    /* Stable id, the same after a replug wherever the OS allows.  MIDI
     * mappings in a session refer to it.  Example: "alsa:nanoKONTROL2:0". */
    char id[BM_ID_LEN];
    char name[BM_NAME_LEN];
} bm_midi_port_info;

/*
 * Bytes received on a port.  Called on the backend's MIDI thread (never the
 * audio thread); it may take locks but should return quickly.  `port` is
 * valid during the call only.
 */
typedef void (*bm_midi_input_fn)(void *user, const bm_midi_port_info *port,
                                 uint64_t time_ns, const uint8_t *bytes, size_t n);

/* The set of ports changed (plug / unplug); enumerate again. */
typedef void (*bm_midi_ports_changed_fn)(void *user);

typedef struct bm_midi_config {
    bm_midi_input_fn         on_input;
    bm_midi_ports_changed_fn on_ports_changed;   /* may be NULL */
    void                    *user;
} bm_midi_config;

typedef struct bm_midi_backend bm_midi_backend;

typedef struct bm_midi_backend_vtbl {
    const char *name;   /* "dummy", "alsa-rawmidi", "coremidi", "winmm" */

    /* Fills up to `max` input ports; returns the number found or a
     * negative bm_err. */
    int (*enumerate)(bm_midi_backend *b, bm_midi_port_info *out, int max);

    /* Opens EVERY input port and keeps doing so as ports appear (a
     * controller plugged in later just works); starts the MIDI thread. */
    int (*start)(bm_midi_backend *b, const bm_midi_config *cfg);

    /* When stop returns no callback is running or will be called. */
    int (*stop)(bm_midi_backend *b);

    void (*destroy)(bm_midi_backend *b);   /* implies stop */
} bm_midi_backend_vtbl;

/* Every backend struct starts with this. */
struct bm_midi_backend {
    const bm_midi_backend_vtbl *vt;
};

/* "dummy" or native ("alsa-rawmidi"/"alsa", "coremidi"/"coreaudio");
 * NULL when not available in this build. */
bm_midi_backend *bm_midi_backend_create(const char *name);

/* Linux, phase f (src/os/linux/midi/).  NULL until it is implemented. */
bm_midi_backend *bm_midi_rawmidi_create(void);

/* macOS (src/os/macos/midi/), when built. */
bm_midi_backend *bm_midi_coremidi_create(void);

/* ---- the dummy MIDI backend (phase 1, src/backend/dummy_midi.c) ---------
 *
 * Two ports, "dummy-midi:0" and "dummy-midi:1".  Nothing arrives by itself:
 * a test injects bytes and the callback runs on the test's thread before
 * inject returns.
 */
bm_midi_backend *bm_midi_dummy_create(void);

/*
 * Dummy backend, a test aid for a daemon that runs as a process of its
 * own: from now on every byte that is appended to the file `path` (which
 * need not exist yet) arrives as input on port 0, within a few
 * milliseconds.  A thread of the backend reads the file; it ends with the
 * backend.  Call it once, before or after start.
 */
int bm_midi_dummy_follow(bm_midi_backend *b, const char *path);

/* BM_ERR_STATE unless started; BM_ERR_INVALID for a port other than 0, 1. */
int bm_midi_dummy_inject(bm_midi_backend *b, uint32_t port, const uint8_t *bytes, size_t n);

#ifdef __cplusplus
}
#endif

#endif /* BREADMIX_BM_MIDI_BACKEND_H */
