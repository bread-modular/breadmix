/*
 * json_write.c - the JSON writer (see bm_json.h): appends to a growing
 * buffer and keeps track of where commas and colons go.
 */
#include "breadmix/bm_json.h"

#include "utf8.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct bm_json_out {
    char    *buf;
    size_t   len, cap;
    bool     error;
    bool     have_root;
    unsigned depth;
    unsigned indent;           /* levels written with line breaks */
    /* Per open level: is it an object, does it have a member already, and
     * (object) was a key written whose value is still missing. */
    struct {
        bool object, filled, after_key;
    } level[BM_JSON_MAX_DEPTH];
};

bm_json_out *bm_json_out_create(void)
{
    return calloc(1, sizeof(bm_json_out));
}

void bm_json_out_destroy(bm_json_out *o)
{
    if (!o) return;
    free(o->buf);
    free(o);
}

void bm_json_out_clear(bm_json_out *o)
{
    o->len = 0;
    o->error = false;
    o->have_root = false;
    o->depth = 0;
}

void bm_json_out_indent(bm_json_out *o, unsigned levels)
{
    o->indent = levels;
}

/* Keeps room for a 0 byte after the text. */
static bool reserve(bm_json_out *o, size_t more)
{
    if (o->error) return false;
    if (more >= SIZE_MAX / 2 - o->len) {
        o->error = true;
        return false;
    }
    size_t need = o->len + more + 1;
    if (need <= o->cap) return true;
    size_t cap = o->cap ? o->cap : 256;
    while (cap < need) cap *= 2;
    char *buf = realloc(o->buf, cap);
    if (!buf) {
        o->error = true;
        return false;
    }
    o->buf = buf;
    o->cap = cap;
    return true;
}

static void append(bm_json_out *o, const char *s, size_t n)
{
    if (n == 0 || !reserve(o, n)) return;
    memcpy(o->buf + o->len, s, n);
    o->len += n;
}

/* A new line for what comes next in, or closes, the level `depth`. */
static void line_break(bm_json_out *o, unsigned depth, unsigned spaces)
{
    if (depth > o->indent) return;
    append(o, "\n", 1);
    while (spaces--) append(o, "  ", 2);
}

/* Called before every value: the comma, and the checks. */
static bool before_value(bm_json_out *o)
{
    if (o->error) return false;
    if (o->depth == 0) {
        if (o->have_root) o->error = true;
        o->have_root = true;
        return !o->error;
    }
    if (o->level[o->depth - 1].object) {
        if (!o->level[o->depth - 1].after_key) o->error = true;
        o->level[o->depth - 1].after_key = false;
        return !o->error;
    }
    if (o->level[o->depth - 1].filled) append(o, ",", 1);
    line_break(o, o->depth, o->depth);
    o->level[o->depth - 1].filled = true;
    return !o->error;
}

static void begin(bm_json_out *o, bool object)
{
    if (!before_value(o)) return;
    if (o->depth >= BM_JSON_MAX_DEPTH) {
        o->error = true;
        return;
    }
    o->level[o->depth].object = object;
    o->level[o->depth].filled = false;
    o->level[o->depth].after_key = false;
    o->depth++;
    append(o, object ? "{" : "[", 1);
}

static void end(bm_json_out *o, bool object)
{
    if (o->error) return;
    if (o->depth == 0 || o->level[o->depth - 1].object != object ||
        o->level[o->depth - 1].after_key) {
        o->error = true;
        return;
    }
    if (o->level[o->depth - 1].filled) line_break(o, o->depth, o->depth - 1);
    o->depth--;
    append(o, object ? "}" : "]", 1);
}

void bm_json_begin_object(bm_json_out *o) { begin(o, true); }
void bm_json_end_object(bm_json_out *o)   { end(o, true); }
void bm_json_begin_array(bm_json_out *o)  { begin(o, false); }
void bm_json_end_array(bm_json_out *o)    { end(o, false); }

static void append_quoted(bm_json_out *o, const char *s, size_t n)
{
    append(o, "\"", 1);
    while (n && !o->error) {
        /* A run of bytes that need nothing done to them. */
        size_t run = 0, k = 0;
        while (run < n) {
            unsigned char c = (unsigned char)s[run];
            if (c < 0x20 || c == '"' || c == '\\') break;
            k = bm_utf8_seq(s + run, n - run);
            if (k == 0) break;
            run += k;
        }
        append(o, s, run);
        s += run;
        n -= run;
        if (n == 0) break;

        char esc[8];
        unsigned char c = (unsigned char)*s;
        switch (c) {
        case '"':  append(o, "\\\"", 2); break;
        case '\\': append(o, "\\\\", 2); break;
        case '\n': append(o, "\\n", 2); break;
        case '\r': append(o, "\\r", 2); break;
        case '\t': append(o, "\\t", 2); break;
        case '\b': append(o, "\\b", 2); break;
        case '\f': append(o, "\\f", 2); break;
        default:
            if (c < 0x20) {
                snprintf(esc, sizeof esc, "\\u%04x", (unsigned)c);
                append(o, esc, 6);
            } else {
                append(o, "\xEF\xBF\xBD", 3);   /* U+FFFD */
            }
            break;
        }
        s++;
        n--;
    }
    append(o, "\"", 1);
}

/* Also used by bm_json_put_value (json_read.c), whose keys may hold \0. */
void bm_json_key_n(bm_json_out *o, const char *key, size_t len);

void bm_json_key_n(bm_json_out *o, const char *key, size_t len)
{
    if (o->error) return;
    if (o->depth == 0 || !o->level[o->depth - 1].object || o->level[o->depth - 1].after_key) {
        o->error = true;
        return;
    }
    if (o->level[o->depth - 1].filled) append(o, ",", 1);
    line_break(o, o->depth, o->depth);
    o->level[o->depth - 1].filled = true;
    o->level[o->depth - 1].after_key = true;
    append_quoted(o, key, len);
    append(o, ":", 1);
}

void bm_json_key(bm_json_out *o, const char *key)
{
    bm_json_key_n(o, key, strlen(key));
}

void bm_json_put_strn(bm_json_out *o, const char *s, size_t len)
{
    if (before_value(o)) append_quoted(o, s, len);
}

void bm_json_put_str(bm_json_out *o, const char *s)
{
    if (s) bm_json_put_strn(o, s, strlen(s));
    else bm_json_put_null(o);
}

static void put_text(bm_json_out *o, const char *s)
{
    if (before_value(o)) append(o, s, strlen(s));
}

/* Whole numbers a double holds exactly are written as such ("480000", not
 * "4.8e+05"; and -0 as "0"). */
static bool put_whole(bm_json_out *o, double v)
{
    if (!(fabs(v) < 9007199254740992.0) || v != floor(v)) return false;
    bm_json_put_int(o, (int64_t)v);
    return true;
}

void bm_json_put_num(bm_json_out *o, double v)
{
    if (!isfinite(v)) {
        bm_json_put_null(o);
        return;
    }
    if (put_whole(o, v)) return;
    char s[40];
    for (int prec = 1; prec <= 17; prec++) {
        snprintf(s, sizeof s, "%.*g", prec, v);
        if (strtod(s, NULL) == v) break;
    }
    put_text(o, s);
}

void bm_json_put_float(bm_json_out *o, float v)
{
    if (!isfinite(v)) {
        bm_json_put_null(o);
        return;
    }
    if (put_whole(o, (double)v)) return;
    char s[40];
    for (int prec = 1; prec <= 17; prec++) {
        snprintf(s, sizeof s, "%.*g", prec, (double)v);
        /* The reader goes through double, so that is what must match. */
        if ((float)strtod(s, NULL) == v) break;
    }
    put_text(o, s);
}

void bm_json_put_int(bm_json_out *o, int64_t v)
{
    char s[32];
    snprintf(s, sizeof s, "%" PRId64, v);
    put_text(o, s);
}

void bm_json_put_uint(bm_json_out *o, uint64_t v)
{
    char s[32];
    snprintf(s, sizeof s, "%" PRIu64, v);
    put_text(o, s);
}

void bm_json_put_bool(bm_json_out *o, bool v)
{
    put_text(o, v ? "true" : "false");
}

void bm_json_put_null(bm_json_out *o)
{
    put_text(o, "null");
}

const char *bm_json_out_text(bm_json_out *o, size_t *len)
{
    if (len) *len = 0;
    if (o->error || o->depth != 0 || !o->have_root) return NULL;
    o->buf[o->len] = '\0';
    if (len) *len = o->len;
    return o->buf;
}
