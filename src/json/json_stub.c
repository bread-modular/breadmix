/*
 * json_stub.c - STUB.  Phase (d) replaces this file with the JSON parser
 * and writer.
 */
#include "breadmix/bm_json.h"

#include <stdio.h>

bm_json *bm_json_parse(const char *text, size_t len, char *err, size_t errlen)
{
    (void)text;
    (void)len;
    if (err && errlen) snprintf(err, errlen, "JSON parser not implemented yet");
    return NULL;
}

void bm_json_free(bm_json *root)
{
    (void)root;
}

bm_json_type bm_json_typeof(const bm_json *v)
{
    (void)v;
    return BM_JSON_NULL;
}

const bm_json *bm_json_get(const bm_json *v, const char *key)
{
    (void)v;
    (void)key;
    return NULL;
}

size_t bm_json_len(const bm_json *v)
{
    (void)v;
    return 0;
}

const bm_json *bm_json_at(const bm_json *v, size_t i)
{
    (void)v;
    (void)i;
    return NULL;
}

double bm_json_num(const bm_json *v, double dflt)
{
    (void)v;
    return dflt;
}

bool bm_json_bool(const bm_json *v, bool dflt)
{
    (void)v;
    return dflt;
}

const char *bm_json_str(const bm_json *v, const char *dflt)
{
    (void)v;
    return dflt;
}

bm_json_out *bm_json_out_create(void)
{
    return NULL;
}

void bm_json_out_destroy(bm_json_out *o)
{
    (void)o;
}

void bm_json_out_clear(bm_json_out *o)
{
    (void)o;
}

void bm_json_begin_object(bm_json_out *o)
{
    (void)o;
}

void bm_json_end_object(bm_json_out *o)
{
    (void)o;
}

void bm_json_begin_array(bm_json_out *o)
{
    (void)o;
}

void bm_json_end_array(bm_json_out *o)
{
    (void)o;
}

void bm_json_key(bm_json_out *o, const char *key)
{
    (void)o;
    (void)key;
}

void bm_json_put_str(bm_json_out *o, const char *s)
{
    (void)o;
    (void)s;
}

void bm_json_put_num(bm_json_out *o, double v)
{
    (void)o;
    (void)v;
}

void bm_json_put_int(bm_json_out *o, int64_t v)
{
    (void)o;
    (void)v;
}

void bm_json_put_bool(bm_json_out *o, bool v)
{
    (void)o;
    (void)v;
}

void bm_json_put_null(bm_json_out *o)
{
    (void)o;
}

const char *bm_json_out_text(bm_json_out *o, size_t *len)
{
    (void)o;
    if (len) *len = 0;
    return NULL;
}
