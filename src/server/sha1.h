/*
 * sha1.h - SHA-1 (FIPS 180-4), for the WebSocket handshake and nothing
 * else: it is not a secure hash any more.  Private to phase (d).
 */
#ifndef BM_SERVER_SHA1_H
#define BM_SERVER_SHA1_H

#include <stddef.h>
#include <stdint.h>

void bm_sha1(const void *data, size_t len, uint8_t out[20]);

#endif /* BM_SERVER_SHA1_H */
