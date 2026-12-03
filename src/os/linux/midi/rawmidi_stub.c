/*
 * rawmidi_stub.c - STUB.  Phase (f) replaces this file with the Linux MIDI
 * backend: raw read of /dev/snd/midiC*D*, no alsa-lib.
 */
#include "breadmix/bm_midi_backend.h"

bm_midi_backend *bm_midi_rawmidi_create(void)
{
    return NULL;   /* not implemented yet */
}
