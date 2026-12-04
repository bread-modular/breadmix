/*
 * backends.c - backends by name.  The only portable file that knows which
 * OS it is compiled for (compiler macros only, no OS headers).
 */
#include "breadmix/bm_audio_backend.h"
#include "breadmix/bm_audio_dummy.h"
#include "breadmix/bm_midi_backend.h"

#include <string.h>

const char *bm_audio_backend_native_name(void)
{
#if defined(__linux__)
    return "alsa";
#elif defined(__APPLE__)
    return "coreaudio";
#elif defined(_WIN32)
    return "wasapi";
#else
    return "none";
#endif
}

bm_audio_backend *bm_audio_backend_create(const char *name)
{
    if (!name) return NULL;
    if (strcmp(name, "dummy") == 0) return bm_audio_dummy_create(NULL);
#if defined(__linux__)
    if (strcmp(name, "alsa") == 0) return bm_audio_alsa_create();
#elif defined(__APPLE__) && defined(BM_HAVE_COREAUDIO)
    if (strcmp(name, "coreaudio") == 0) return bm_audio_coreaudio_create();
#endif
    return NULL;
}

bm_midi_backend *bm_midi_backend_create(const char *name)
{
    if (!name) return NULL;
    if (strcmp(name, "dummy") == 0) return bm_midi_dummy_create();
#if defined(__linux__)
    if (strcmp(name, "alsa-rawmidi") == 0 || strcmp(name, "alsa") == 0)
        return bm_midi_rawmidi_create();
#elif defined(__APPLE__) && defined(BM_HAVE_COREMIDI)
    if (strcmp(name, "coremidi") == 0 || strcmp(name, "coreaudio") == 0)
        return bm_midi_coremidi_create();
#endif
    return NULL;
}
