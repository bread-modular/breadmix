/*
 * alsa_stub.c - STUB.  Phase (a) replaces this file with the ALSA backend:
 * the kernel PCM interface through ioctls on /dev/snd/pcmC*D*, no alsa-lib.
 * See docs/ARCHITECTURE.md, "Linux audio backend" and "Drift correction".
 */
#include "breadmix/bm_audio_backend.h"

bm_audio_backend *bm_audio_alsa_create(void)
{
    return NULL;   /* not implemented yet */
}
