/*
 * bm_json.h - JSON reading and writing (RFC 8259), our own.
 *
 * OWNER: phase (d).  Implementation in src/json/, tests in
 * tests/test_json*.c.  Phase 1 ships a stub.
 *
 * This is a proposed shape.  No phase-1 code calls it, and the recorder
 * (phase c) deliberately needs no JSON parser, so phase (d) may reshape
 * this header freely as long as it documents the result here.
 *
 * Used for: the WebSocket protocol, session.json, take.json.  Not RT-safe.
 */
#ifndef BREADMIX_BM_JSON_H
#define BREADMIX_BM_JSON_H

#include "bm_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- reading: a small document tree ------------------------------------ */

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
 * Parses `len` bytes of UTF-8 text.  Returns the root value, or NULL with a
 * short message in `err` (if not NULL).  Limits: nesting 32 levels, input
 * 16 MiB.  Free the root with bm_json_free; every other pointer into the
 * tree dies with it.
 */
bm_json *bm_json_parse(const char *text, size_t len, char *err, size_t errlen);
void bm_json_free(bm_json *root);

bm_json_type bm_json_typeof(const bm_json *v);       /* NULL -> BM_JSON_NULL */

/* Member of an object, or NULL (also when v is not an object). */
const bm_json *bm_json_get(const bm_json *v, const char *key);
/* Number of elements of an array / members of an object, else 0. */
size_t bm_json_len(const bm_json *v);
/* Element i of an array, or NULL. */
const bm_json *bm_json_at(const bm_json *v, size_t i);

/* The value, or `dflt` when v is NULL or of another type. */
double bm_json_num(const bm_json *v, double dflt);
bool bm_json_bool(const bm_json *v, bool dflt);
const char *bm_json_str(const bm_json *v, const char *dflt);   /* unescaped UTF-8 */

/* ---- writing: append to a growing buffer -------------------------------- */

typedef struct bm_json_out bm_json_out;

bm_json_out *bm_json_out_create(void);
void bm_json_out_destroy(bm_json_out *o);
void bm_json_out_clear(bm_json_out *o);     /* reuse for the next message */

/* Commas and colons are inserted automatically. */
void bm_json_begin_object(bm_json_out *o);
void bm_json_end_object(bm_json_out *o);
void bm_json_begin_array(bm_json_out *o);
void bm_json_end_array(bm_json_out *o);
void bm_json_key(bm_json_out *o, const char *key);
void bm_json_put_str(bm_json_out *o, const char *s);    /* escaped */
void bm_json_put_num(bm_json_out *o, double v);         /* shortest form that */
                                                        /* reads back equal;  */
                                                        /* NaN / inf -> null  */
void bm_json_put_int(bm_json_out *o, int64_t v);
void bm_json_put_bool(bm_json_out *o, bool v);
void bm_json_put_null(bm_json_out *o);

/* The text so far (0-terminated) and its length, or NULL if an allocation
 * failed or objects / arrays are still open. */
const char *bm_json_out_text(bm_json_out *o, size_t *len);

#ifdef __cplusplus
}
#endif

#endif /* BREADMIX_BM_JSON_H */
