/* utf8.c - see utf8.h.  The table of RFC 3629, section 4. */
#include "utf8.h"

static bool in(unsigned char c, unsigned lo, unsigned hi)
{
    return c >= lo && c <= hi;
}

size_t bm_utf8_seq(const char *text, size_t n)
{
    const unsigned char *s = (const unsigned char *)text;
    unsigned char c = s[0];
    if (c < 0x80) return 1;
    if (in(c, 0xC2, 0xDF)) return n >= 2 && in(s[1], 0x80, 0xBF) ? 2 : 0;
    if (in(c, 0xE0, 0xEF)) {
        unsigned lo = c == 0xE0 ? 0xA0 : 0x80;   /* no overlong forms */
        unsigned hi = c == 0xED ? 0x9F : 0xBF;   /* no surrogates */
        return n >= 3 && in(s[1], lo, hi) && in(s[2], 0x80, 0xBF) ? 3 : 0;
    }
    if (in(c, 0xF0, 0xF4)) {
        unsigned lo = c == 0xF0 ? 0x90 : 0x80;
        unsigned hi = c == 0xF4 ? 0x8F : 0xBF;   /* up to U+10FFFF */
        return n >= 4 && in(s[1], lo, hi) && in(s[2], 0x80, 0xBF) && in(s[3], 0x80, 0xBF) ? 4 : 0;
    }
    return 0;
}

bool bm_utf8_valid(const char *s, size_t n)
{
    while (n) {
        size_t k = bm_utf8_seq(s, n);
        if (k == 0) return false;
        s += k;
        n -= k;
    }
    return true;
}
