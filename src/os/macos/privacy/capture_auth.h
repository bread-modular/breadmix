#ifndef BM_MACOS_CAPTURE_AUTH_H
#define BM_MACOS_CAPTURE_AUTH_H

/* Non-RT preflight for explicit HAL prepare of an input-bearing route only.
 * Never call from device listing or automatic recovery. Returns BM_OK,
 * BM_ERR_ACCESS, or BM_ERR_TIMEOUT (foreground consent wait expired). */
int bm_macos_capture_authorize(void);

#endif
