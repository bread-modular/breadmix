/*
 * base64.h - base64 (RFC 4648, the standard alphabet, with padding), for
 * the WebSocket handshake.  Private to phase (d).
 */
#ifndef BM_SERVER_BASE64_H
#define BM_SERVER_BASE64_H

#include <stddef.h>
#include <stdint.h>

/* Characters n bytes become, without a 0 byte. */
#define BM_BASE64_LEN(n) (((n) + 2) / 3 * 4)

/* Writes BM_BASE64_LEN(n) characters and a 0 byte to out. */
void bm_base64_encode(const void *data, size_t n, char *out);

/*
 * Decodes len characters into at most max bytes; returns the number of
 * bytes, or -1 for anything that is not exactly what an encoder produces
 * (foreign characters, missing padding, stray bits) or does not fit.
 */
int bm_base64_decode(const char *text, size_t len, uint8_t *out, size_t max);

#endif /* BM_SERVER_BASE64_H */
