/*
 * bm_json.h - JSON reading and writing (RFC 8259), our own.
 *
 * OWNER: phase (d).  Implementation in src/json/, tests in
 * tests/test_json*.c.
 *
 * Used for: the WebSocket protocol, session.json, take.json.  Not RT-safe.
 * A document or a writer belongs to one thread at a time; separate ones are
 * independent.  Numbers are converted with strtod / snprintf, so the
 * process must stay in the "C" locale (it does: nothing calls setlocale).
 */
#ifndef BREADMIX_BM_JSON_H
#define BREADMIX_BM_JSON_H

#include "bm_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- reading: a small document tree ------------------------------------ */

#define BM_JSON_MAX_DEPTH   32u                    /* nested arrays / objects */
#define BM_JSON_MAX_INPUT   (16u * 1024u * 1024u)  /* bytes */
#define BM_JSON_MAX_VALUES  (1u << 20)             /* values in one document */

typedef enum bm_json_type {
    BM_JSON_NULL = 0,
    BM_JSON_BOOL,
    BM_JSON_NUMBER,
    BM_JSON_STRING,
    BM_JSON_ARRAY,
    BM_JSON_OBJECT
} bm_json_type;

typedef struct bm_json bm_json;

/*
 * Parses `len` bytes of UTF-8 text (no 0 byte needed after the end).
 * Returns the root value, or NULL with a short message in `err` (if not
 * NULL) that names the byte offset.  Free the root with bm_json_free; every
 * other pointer into the tree dies with it.
 *
 * Strict: exactly the RFC 8259 grammar, one value, nothing but whitespace
 * around it, no byte-order mark.  Also refused, though the grammar allows
 * them: text that is not valid UTF-8, \u escapes that are half a surrogate
 * pair, numbers too large for a double, and documents beyond the limits
 * above.  An object may repeat a key (the last one counts, as in browsers).
 */
bm_json *bm_json_parse(const char *text, size_t len, char *err, size_t errlen);
void bm_json_free(bm_json *root);   /* NULL is allowed */

bm_json_type bm_json_typeof(const bm_json *v);       /* NULL -> BM_JSON_NULL */

/* Member of an object, or NULL (also when v is not an object). */
const bm_json *bm_json_get(const bm_json *v, const char *key);
/* Number of elements of an array / members of an object, else 0. */
size_t bm_json_len(const bm_json *v);
/* Element i of an array, or the value of member i of an object; or NULL. */
const bm_json *bm_json_at(const bm_json *v, size_t i);

/* The value, or `dflt` when v is NULL or of another type. */
double bm_json_num(const bm_json *v, double dflt);
bool bm_json_bool(const bm_json *v, bool dflt);
/* Unescaped UTF-8.  Also `dflt` for a string that contains \u0000, so a C
 * string is never a silently shortened one (bm_json_strn gives those). */
const char *bm_json_str(const bm_json *v, const char *dflt);
/* The bytes of any string and their number; NULL for another type. */
const char *bm_json_strn(const bm_json *v, size_t *len);

/* True, with the value in *out, when v is a number without a fraction
 * within lo..hi (exact for the whole int64 range when written without a
 * fraction or exponent). */
bool bm_json_int(const bm_json *v, int64_t lo, int64_t hi, int64_t *out);

/* ---- writing: append to a growing buffer -------------------------------- */

typedef struct bm_json_out bm_json_out;

bm_json_out *bm_json_out_create(void);
void bm_json_out_destroy(bm_json_out *o);   /* NULL is allowed */
void bm_json_out_clear(bm_json_out *o);     /* reuse for the next message */

/* For files people may read: the members of the outermost `levels` levels
 * go on lines of their own, indented.  0 (the default) = one line.  Kept by
 * clear. */
void bm_json_out_indent(bm_json_out *o, unsigned levels);

/*
 * Commas and colons are inserted automatically.  A call that would make the
 * text invalid (a value without a key in an object, a second root, an
 * unmatched end, more than BM_JSON_MAX_DEPTH levels) or an allocation
 * failure puts the writer into an error state until the next clear.
 */
void bm_json_begin_object(bm_json_out *o);
void bm_json_end_object(bm_json_out *o);
void bm_json_begin_array(bm_json_out *o);
void bm_json_end_array(bm_json_out *o);
void bm_json_key(bm_json_out *o, const char *key);
/* Escaped.  Bytes that are not valid UTF-8 (a device name from a driver)
 * become U+FFFD, so the text is always valid.  NULL -> null. */
void bm_json_put_str(bm_json_out *o, const char *s);
void bm_json_put_strn(bm_json_out *o, const char *s, size_t len);
void bm_json_put_num(bm_json_out *o, double v);         /* shortest form that */
                                                        /* reads back equal;  */
                                                        /* NaN / inf -> null  */
/* The same for a float: -3.3f is written as -3.3 and, read as a double and
 * converted to float again, gives the same float. */
void bm_json_put_float(bm_json_out *o, float v);
void bm_json_put_int(bm_json_out *o, int64_t v);
void bm_json_put_uint(bm_json_out *o, uint64_t v);
void bm_json_put_bool(bm_json_out *o, bool v);
void bm_json_put_null(bm_json_out *o);
/* A parsed value with everything in it. */
void bm_json_put_value(bm_json_out *o, const bm_json *v);

/* The text so far (0-terminated) and its length, or NULL when the writer is
 * in the error state, objects / arrays are still open, or nothing was
 * written.  Valid until the next call on the writer. */
const char *bm_json_out_text(bm_json_out *o, size_t *len);

#ifdef __cplusplus
}
#endif

#endif /* BREADMIX_BM_JSON_H */
