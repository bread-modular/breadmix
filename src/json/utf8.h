/*
 * utf8.h - UTF-8 checking shared by the JSON code and the WebSocket server.
 * Private to phase (d).
 */
#ifndef BM_JSON_UTF8_H
#define BM_JSON_UTF8_H

#include <stdbool.h>
#include <stddef.h>

/*
 * Length (1..4) of the valid UTF-8 sequence at s, which has n > 0 bytes
 * left, or 0 if it is not one: stray continuation bytes, overlong forms,
 * surrogates, values above U+10FFFF and cut-off sequences are all refused.
 */
size_t bm_utf8_seq(const char *s, size_t n);

/* Whether all n bytes are valid UTF-8 (an empty text is). */
bool bm_utf8_valid(const char *s, size_t n);

#endif /* BM_JSON_UTF8_H */
