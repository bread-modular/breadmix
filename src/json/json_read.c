/*
 * json_read.c - the JSON parser (see bm_json.h).
 *
 * Recursive descent, at most BM_JSON_MAX_DEPTH deep.  Everything a document
 * needs comes from one arena that bm_json_free releases at once.  The input
 * is only read through `p < end` checks: it need not be 0-terminated.
 */
#include "breadmix/bm_json.h"

#include "utf8.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct bm_json {
    bm_json_type type;
    bool         boolean;
    bool         is_int;       /* `integer` is the exact value */
    double       number;
    int64_t      integer;
    const char  *str;          /* string: 0-terminated, str_len bytes */
    size_t       str_len;
    const char  *key;          /* when this is a member of an object */
    size_t       key_len;
    bm_json     *next;         /* sibling, while the container is being read */
    bm_json    **items;        /* array / object: its n children */
    size_t       n;
};

/* ------------------------------------------------------------------------
 * Arena
 * --------------------------------------------------------------------- */

typedef struct chunk {
    struct chunk *next;
    size_t        used, size;
    max_align_t   data[];
} chunk;

/* The root is the first member, so bm_json_free finds the arena from it. */
typedef struct document {
    bm_json root;
    chunk  *chunks;
} document;

static void *arena_alloc(document *d, size_t bytes)
{
    const size_t align = sizeof(max_align_t);
    if (bytes > SIZE_MAX - align - sizeof(chunk)) return NULL;
    bytes = (bytes + align - 1) / align * align;
    chunk *c = d->chunks;
    if (!c || c->size - c->used < bytes) {
        size_t size = c ? c->size * 2 : 2048;
        if (size > 256 * 1024) size = 256 * 1024;
        if (size < bytes) size = bytes;
        c = malloc(sizeof *c + size);
        if (!c) return NULL;
        c->next = d->chunks;
        c->used = 0;
        c->size = size;
        d->chunks = c;
    }
    void *p = (char *)c->data + c->used;
    c->used += bytes;
    return p;
}

/* ------------------------------------------------------------------------
 * Parser
 * --------------------------------------------------------------------- */

typedef struct parser {
    document   *doc;
    const char *start, *p, *end;
    unsigned    depth;
    size_t      values;
    const char *error;         /* first error; NULL = none so far */
} parser;

static bool fail(parser *ps, const char *what)
{
    if (!ps->error) ps->error = what;
    return false;
}

static void skip_ws(parser *ps)
{
    while (ps->p < ps->end &&
           (*ps->p == ' ' || *ps->p == '\t' || *ps->p == '\n' || *ps->p == '\r'))
        ps->p++;
}

static bool is_digit(parser *ps)
{
    return ps->p < ps->end && *ps->p >= '0' && *ps->p <= '9';
}

static bool parse_number(parser *ps, bm_json *v)
{
    const char *from = ps->p;
    bool integral = true;

    if (*ps->p == '-') ps->p++;
    if (!is_digit(ps)) return fail(ps, "digit expected");
    if (*ps->p == '0') ps->p++;
    else while (is_digit(ps)) ps->p++;
    if (is_digit(ps)) return fail(ps, "number with a leading zero");
    if (ps->p < ps->end && *ps->p == '.') {
        integral = false;
        ps->p++;
        if (!is_digit(ps)) return fail(ps, "digit expected after the point");
        while (is_digit(ps)) ps->p++;
    }
    if (ps->p < ps->end && (*ps->p == 'e' || *ps->p == 'E')) {
        integral = false;
        ps->p++;
        if (ps->p < ps->end && (*ps->p == '+' || *ps->p == '-')) ps->p++;
        if (!is_digit(ps)) return fail(ps, "digit expected in the exponent");
        while (is_digit(ps)) ps->p++;
    }

    /* strtod needs a 0 byte after the number. */
    char small[64], *copy = small;
    size_t len = (size_t)(ps->p - from);
    if (len >= sizeof small) {
        copy = malloc(len + 1);
        if (!copy) return fail(ps, "out of memory");
    }
    memcpy(copy, from, len);
    copy[len] = '\0';
    v->type = BM_JSON_NUMBER;
    v->number = strtod(copy, NULL);
    if (copy != small) free(copy);
    if (!isfinite(v->number)) {
        ps->p = from;
        return fail(ps, "number out of range");
    }

    if (integral) {
        const bool neg = *from == '-';
        uint64_t m = 0, limit = (uint64_t)INT64_MAX + (neg ? 1 : 0);
        const char *q = from + (neg ? 1 : 0);
        bool fits = true;
        for (; q < ps->p && fits; q++) {
            unsigned digit = (unsigned)(*q - '0');
            if (m > (limit - digit) / 10) fits = false;
            else m = m * 10 + digit;
        }
        if (fits) {
            v->is_int = true;
            if (!neg) v->integer = (int64_t)m;
            else v->integer = m == 0 ? 0 : -(int64_t)(m - 1) - 1;
        }
    }
    return true;
}

static bool parse_hex4(parser *ps, unsigned *out)
{
    unsigned v = 0;
    if (ps->end - ps->p < 4) return fail(ps, "incomplete \\u escape");
    for (int i = 0; i < 4; i++) {
        char c = *ps->p;
        unsigned d;
        if (c >= '0' && c <= '9') d = (unsigned)(c - '0');
        else if (c >= 'a' && c <= 'f') d = (unsigned)(c - 'a') + 10;
        else if (c >= 'A' && c <= 'F') d = (unsigned)(c - 'A') + 10;
        else return fail(ps, "bad \\u escape");
        v = v * 16 + d;
        ps->p++;
    }
    *out = v;
    return true;
}

static char *put_utf8(char *w, unsigned cp)
{
    if (cp < 0x80) {
        *w++ = (char)cp;
    } else if (cp < 0x800) {
        *w++ = (char)(0xC0 | (cp >> 6));
        *w++ = (char)(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        *w++ = (char)(0xE0 | (cp >> 12));
        *w++ = (char)(0x80 | ((cp >> 6) & 0x3F));
        *w++ = (char)(0x80 | (cp & 0x3F));
    } else {
        *w++ = (char)(0xF0 | (cp >> 18));
        *w++ = (char)(0x80 | ((cp >> 12) & 0x3F));
        *w++ = (char)(0x80 | ((cp >> 6) & 0x3F));
        *w++ = (char)(0x80 | (cp & 0x3F));
    }
    return w;
}

/* At the opening quote.  The result is never longer than the source: an
 * escape is at least two bytes, \uXXXX at least twice what it becomes. */
static bool parse_string(parser *ps, const char **str, size_t *len)
{
    const char *q = ++ps->p;
    while (q < ps->end && *q != '"') {
        if (*q == '\\' && ps->end - q > 1) q++;   /* the escaped byte, be it a quote */
        q++;
    }
    if (q == ps->end) {
        ps->p = ps->end;
        return fail(ps, "unterminated string");
    }
    char *out = arena_alloc(ps->doc, (size_t)(q - ps->p) + 1);
    if (!out) return fail(ps, "out of memory");
    char *w = out;

    while (*ps->p != '"') {
        unsigned char c = (unsigned char)*ps->p;
        if (c < 0x20) return fail(ps, "control character in a string");
        if (c != '\\') {
            size_t k = bm_utf8_seq(ps->p, (size_t)(ps->end - ps->p));
            if (k == 0) return fail(ps, "invalid UTF-8");
            memcpy(w, ps->p, k);
            w += k;
            ps->p += k;
            continue;
        }
        ps->p++;   /* the scan above made sure a byte follows */
        switch (*ps->p++) {
        case '"':  *w++ = '"'; break;
        case '\\': *w++ = '\\'; break;
        case '/':  *w++ = '/'; break;
        case 'b':  *w++ = '\b'; break;
        case 'f':  *w++ = '\f'; break;
        case 'n':  *w++ = '\n'; break;
        case 'r':  *w++ = '\r'; break;
        case 't':  *w++ = '\t'; break;
        case 'u': {
            unsigned cp, low;
            if (!parse_hex4(ps, &cp)) return false;
            if (cp >= 0xDC00 && cp <= 0xDFFF) return fail(ps, "lone surrogate");
            if (cp >= 0xD800 && cp <= 0xDBFF) {
                if (ps->end - ps->p < 2 || ps->p[0] != '\\' || ps->p[1] != 'u')
                    return fail(ps, "lone surrogate");
                ps->p += 2;
                if (!parse_hex4(ps, &low)) return false;
                if (low < 0xDC00 || low > 0xDFFF) return fail(ps, "lone surrogate");
                cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
            }
            w = put_utf8(w, cp);
            break;
        }
        default:
            ps->p--;
            return fail(ps, "unknown escape");
        }
    }
    ps->p++;
    *w = '\0';
    *str = out;
    *len = (size_t)(w - out);
    return true;
}

static bool parse_value(parser *ps, bm_json *v);

/* At '[' or '{'. */
static bool parse_container(parser *ps, bm_json *v)
{
    const bool object = *ps->p == '{';
    const char close = object ? '}' : ']';
    bm_json *first = NULL, **tail = &first;

    if (ps->depth >= BM_JSON_MAX_DEPTH) return fail(ps, "nested too deeply");
    ps->depth++;
    ps->p++;
    v->type = object ? BM_JSON_OBJECT : BM_JSON_ARRAY;

    skip_ws(ps);
    if (ps->p < ps->end && *ps->p == close) {
        ps->p++;
        ps->depth--;
        return true;
    }
    for (;;) {
        if (++ps->values > BM_JSON_MAX_VALUES) return fail(ps, "too many values");
        bm_json *child = arena_alloc(ps->doc, sizeof *child);
        if (!child) return fail(ps, "out of memory");
        memset(child, 0, sizeof *child);

        skip_ws(ps);
        if (object) {
            if (ps->p >= ps->end || *ps->p != '"') return fail(ps, "member name expected");
            if (!parse_string(ps, &child->key, &child->key_len)) return false;
            skip_ws(ps);
            if (ps->p >= ps->end || *ps->p != ':') return fail(ps, "':' expected");
            ps->p++;
        }
        if (!parse_value(ps, child)) return false;
        *tail = child;
        tail = &child->next;
        v->n++;

        skip_ws(ps);
        if (ps->p < ps->end && *ps->p == ',') {
            ps->p++;
            continue;
        }
        if (ps->p < ps->end && *ps->p == close) {
            ps->p++;
            break;
        }
        return fail(ps, object ? "',' or '}' expected" : "',' or ']' expected");
    }

    v->items = arena_alloc(ps->doc, v->n * sizeof *v->items);
    if (!v->items) return fail(ps, "out of memory");
    size_t i = 0;
    for (bm_json *c = first; c; c = c->next) v->items[i++] = c;
    ps->depth--;
    return true;
}

static bool literal(parser *ps, const char *word)
{
    size_t n = strlen(word);
    if ((size_t)(ps->end - ps->p) < n || memcmp(ps->p, word, n) != 0)
        return fail(ps, "value expected");
    ps->p += n;
    return true;
}

static bool parse_value(parser *ps, bm_json *v)
{
    skip_ws(ps);
    if (ps->p >= ps->end) return fail(ps, "unexpected end");
    switch (*ps->p) {
    case '{':
    case '[':
        return parse_container(ps, v);
    case '"':
        v->type = BM_JSON_STRING;
        return parse_string(ps, &v->str, &v->str_len);
    case 't':
        v->type = BM_JSON_BOOL;
        v->boolean = true;
        return literal(ps, "true");
    case 'f':
        v->type = BM_JSON_BOOL;
        return literal(ps, "false");
    case 'n':
        return literal(ps, "null");
    default:
        if (*ps->p == '-' || (*ps->p >= '0' && *ps->p <= '9')) return parse_number(ps, v);
        return fail(ps, "value expected");
    }
}

bm_json *bm_json_parse(const char *text, size_t len, char *err, size_t errlen)
{
    if (err && errlen) err[0] = '\0';
    if (!text || len > BM_JSON_MAX_INPUT) {
        if (err && errlen) snprintf(err, errlen, "%s", text ? "document too large" : "no text");
        return NULL;
    }
    document *d = calloc(1, sizeof *d);
    if (!d) {
        if (err && errlen) snprintf(err, errlen, "out of memory");
        return NULL;
    }

    parser ps;
    memset(&ps, 0, sizeof ps);
    ps.doc = d;
    ps.start = ps.p = text;
    ps.end = text + len;
    ps.values = 1;

    bool ok = parse_value(&ps, &d->root);
    if (ok) {
        skip_ws(&ps);
        if (ps.p != ps.end) ok = fail(&ps, "text after the value");
    }
    if (!ok) {
        if (err && errlen)
            snprintf(err, errlen, "%s at byte %lu", ps.error,
                     (unsigned long)(ps.p - ps.start));
        bm_json_free(&d->root);
        return NULL;
    }
    return &d->root;
}

void bm_json_free(bm_json *root)
{
    if (!root) return;
    document *d = (document *)(void *)root;
    chunk *c = d->chunks;
    while (c) {
        chunk *next = c->next;
        free(c);
        c = next;
    }
    free(d);
}

/* ------------------------------------------------------------------------
 * Access
 * --------------------------------------------------------------------- */

bm_json_type bm_json_typeof(const bm_json *v)
{
    return v ? v->type : BM_JSON_NULL;
}

const bm_json *bm_json_get(const bm_json *v, const char *key)
{
    if (!v || v->type != BM_JSON_OBJECT || !key) return NULL;
    size_t len = strlen(key);
    for (size_t i = v->n; i-- > 0;) {
        const bm_json *c = v->items[i];
        if (c->key_len == len && memcmp(c->key, key, len) == 0) return c;
    }
    return NULL;
}

size_t bm_json_len(const bm_json *v)
{
    return v ? v->n : 0;
}

const bm_json *bm_json_at(const bm_json *v, size_t i)
{
    return v && i < v->n ? v->items[i] : NULL;
}

double bm_json_num(const bm_json *v, double dflt)
{
    return v && v->type == BM_JSON_NUMBER ? v->number : dflt;
}

bool bm_json_bool(const bm_json *v, bool dflt)
{
    return v && v->type == BM_JSON_BOOL ? v->boolean : dflt;
}

const char *bm_json_strn(const bm_json *v, size_t *len)
{
    const bool is_str = v && v->type == BM_JSON_STRING;
    if (len) *len = is_str ? v->str_len : 0;
    return is_str ? v->str : NULL;
}

const char *bm_json_str(const bm_json *v, const char *dflt)
{
    if (!v || v->type != BM_JSON_STRING) return dflt;
    return memchr(v->str, '\0', v->str_len) ? dflt : v->str;
}

bool bm_json_int(const bm_json *v, int64_t lo, int64_t hi, int64_t *out)
{
    if (!v || v->type != BM_JSON_NUMBER) return false;
    int64_t i;
    if (v->is_int) {
        i = v->integer;
    } else {
        /* 5.0 and 1e3 are integers too; 2^63 itself does not fit. */
        if (!(v->number >= -9223372036854775808.0 && v->number < 9223372036854775808.0))
            return false;
        i = (int64_t)v->number;
        if ((double)i != v->number) return false;
    }
    if (i < lo || i > hi) return false;
    if (out) *out = i;
    return true;
}

/* ------------------------------------------------------------------------
 * Copying a parsed value into a writer (needs the tree's insides)
 * --------------------------------------------------------------------- */

/* json_write.c */
void bm_json_key_n(bm_json_out *o, const char *key, size_t len);

void bm_json_put_value(bm_json_out *o, const bm_json *v)
{
    switch (bm_json_typeof(v)) {
    case BM_JSON_NULL:
        bm_json_put_null(o);
        break;
    case BM_JSON_BOOL:
        bm_json_put_bool(o, v->boolean);
        break;
    case BM_JSON_NUMBER:
        if (v->is_int) bm_json_put_int(o, v->integer);
        else bm_json_put_num(o, v->number);
        break;
    case BM_JSON_STRING:
        bm_json_put_strn(o, v->str, v->str_len);
        break;
    case BM_JSON_ARRAY:
        bm_json_begin_array(o);
        for (size_t i = 0; i < v->n; i++) bm_json_put_value(o, v->items[i]);
        bm_json_end_array(o);
        break;
    case BM_JSON_OBJECT:
        bm_json_begin_object(o);
        for (size_t i = 0; i < v->n; i++) {
            bm_json_key_n(o, v->items[i]->key, v->items[i]->key_len);
            bm_json_put_value(o, v->items[i]);
        }
        bm_json_end_object(o);
        break;
    }
}
