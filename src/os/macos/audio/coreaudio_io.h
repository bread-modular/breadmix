/* Private HAL boundary. The simulated driver uses the same callback and clock. */
#ifndef BM_COREAUDIO_IO_H
#define BM_COREAUDIO_IO_H

#include "breadmix/bm_audio_backend.h"

#include <CoreAudio/CoreAudio.h>
#include <stdatomic.h>

#define CA_MAX_ENDPOINTS (BM_MAX_DEVICES + 1u) /* split default + extras */
#define CA_MAX_CALLBACK (4u * BM_MAX_BLOCK)
#define CA_MAX_BUFFERS 256u
#define CA_PAIR_PREFIX "coreaudio-pair:"

typedef struct ca_device {
    bm_audio_device_info info;
    AudioObjectID object;
    uint32_t nominal_rate, period_frames;
    uint32_t in_latency, out_latency;
    bool aggregate;
} ca_device;

typedef struct ca_devices {
    ca_device *v; /* malloc'd, freed by the caller */
    size_t n;
    AudioObjectID default_in, default_out;
} ca_devices;

typedef struct ca_plan {
    ca_device endpoint[CA_MAX_ENDPOINTS]; /* clock first; HAL stream order */
    uint16_t out_used[CA_MAX_ENDPOINTS];  /* engine outputs used per endpoint */
    unsigned n;
    uint32_t rate;
} ca_plan;

enum { CA_IO_XRUN = 1u, CA_IO_CHANGED = 2u };

typedef void (*ca_io_fn)(void *, const AudioBufferList *, AudioBufferList *,
                         const AudioTimeStamp *, const AudioTimeStamp *);

typedef struct ca_driver {
    int (*scan)(void *, ca_devices *);
    int (*prepare)(void *, const ca_plan *, ca_io_fn, void *, atomic_uint *,
                   bool authorize_capture, void **);
    int (*start)(void *, void *);
    bool (*valid)(void *, void *); /* off audio threads; optional */
    /* Even on device loss, close must retire both callbacks and notifications. */
    void (*close)(void *, void *);
} ca_driver;

extern const ca_driver ca_hal_driver;
bool ca_hal_float_format(const AudioStreamBasicDescription *, uint32_t rate);
bm_audio_backend *bm_audio_coreaudio_create(void);
bm_audio_backend *ca_create_with_driver(const ca_driver *, void *);
/* Deterministic, bounded IDs for UIDs that cannot be used verbatim, and pairs.
 * `second == NULL` for a single UID; otherwise both arguments are short IDs. */
void ca_stable_id(char out[BM_ID_LEN], const char *first, const char *second);

#endif
