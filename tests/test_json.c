/*
 * test_json.c - the JSON parser and writer: a conformance set, limits,
 * numbers, escaping, and fuzz loops (useful under `make san`).
 */
#include "bm_test.h"

#include "breadmix/bm_json.h"

#include <float.h>
#include <stdlib.h>

/* Parses from an exactly sized heap copy, so that a read beyond the end is
 * caught by AddressSanitizer. */
static bm_json *parse_n(const char *text, size_t len, char *err, size_t errlen)
{
    char *copy = malloc(len ? len : 1);
    if (!copy) return NULL;
    memcpy(copy, text, len);
    bm_json *v = bm_json_parse(copy, len, err, errlen);
    free(copy);
    return v;
}

static bm_json *parse(const char *text)
{
    return parse_n(text, strlen(text), NULL, 0);
}

static char *write_value(const bm_json *v)
{
    bm_json_out *o = bm_json_out_create();
    if (!o) return NULL;
    bm_json_put_value(o, v);
    size_t len;
    const char *t = bm_json_out_text(o, &len);
    char *copy = t ? malloc(len + 1) : NULL;
    if (copy) memcpy(copy, t, len + 1);
    bm_json_out_destroy(o);
    return copy;
}

/* ---- conformance -------------------------------------------------------- */

BM_TEST(valid_documents)
{
    static const char *const docs[] = {
        "null", "true", "false", "0", "-0", "1", "-1", "123", "0.5", "-0.5", "1e5", "1E5",
        "1e+5", "1e-5", "1.5e10", "0e0", "0E+1", "123.456e-78", "\"\"", "\"a\"", "[]", "{}",
        " [] ", "\t\r\n[]\t\r\n", "[1]", "[1,2]", "[1 , 2]", "[[]]", "[{}]", "[[],[],{}]",
        "{\"a\":1}", "{\"a\":1,\"b\":2}", "{ \"a\" : 1 }", "{\"\":0}", "{\"a\":{\"b\":[1,{}]}}",
        "{\"a\":1,\"a\":2}", "[null,true,false,0,\"\",[],{}]",
        "\"\\\"\\\\\\/\\b\\f\\n\\r\\t\"", "\"\\u0041\\u00e9\\u20ac\"", "\"\\uD834\\udd1e\"",
        "\"\\u0000\"", "\"\\uFFFF\"", "\"\x7f\"", "\"\xc3\xa9\"", "\"\xe2\x82\xac\"",
        "\"\xf0\x9d\x84\x9e\"", "\"\xf4\x8f\xbf\xbf\"", "\"\xe2\x80\xa8\"", "\"\xef\xbf\xbf\"",
        "\"\xed\x9f\xbf\"", "\"\xee\x80\x80\"", "[\"a/b\"]", "1e-400", "-1e-400",
        "[123456789012345678901234567890]", "[0.1234567890123456789012345678901234567890]",
        "1.7976931348623157e308", "5e-324",
    };
    for (size_t i = 0; i < BM_ARRAY_LEN(docs); i++) {
        char err[80] = "";
        bm_json *v = parse_n(docs[i], strlen(docs[i]), err, sizeof err);
        bm_test_checks_++;
        if (!v) BM_FAIL_("valid document refused: %s (%s)", docs[i], err);
        bm_json_free(v);
    }
}

BM_TEST(invalid_documents)
{
    static const char *const docs[] = {
        "", " ", "nul", "nulL", "True", "TRUE", "tru", "truee", "true false", "undefined",
        "NaN", "Infinity", "-Infinity", "-", "+1", "01", "-01", "00", "1.", ".5", "-.5", "1.e5",
        "1e", "1e+", "1e-", "1E", "0x10", "1_000", "1,2", "1 2", "--1", "1-", "1e1.5", "2.e3",
        "\"", "\"a", "\"\\", "\"\\\"", "\"\\a\"", "\"\\x41\"", "\"\\u\"", "\"\\u1\"",
        "\"\\u12\"", "\"\\u123\"", "\"\\u12G4\"", "\"\\U0041\"", "\"\\'\"", "'a'", "a", "\"a\"b",
        "\"\n\"", "\"\t\"", "\"\x01\"", "\"\x1f\"",
        "[", "]", "[1", "[1,", "[1,]", "[,1]", "[,]", "[1,,2]", "[1 2]", "[1}", "[1:2]", "[]]",
        "[\"a", "[\"a\"", "[1]x", "{", "}", "{\"a\"", "{\"a\":", "{\"a\":1", "{\"a\":1,",
        "{\"a\":1,}", "{\"a\"}", "{\"a\" 1}", "{a:1}", "{1:1}", "{\"a\":1 \"b\":2}", "{,}",
        "{\"a\":1]", "{\"a\",1}", "{:1}", "{\"a\"::1}", "{null:1}", "[1]/**/", "//x\n1", "#1",
        "\xEF\xBB\xBF[]", "\f[]", "\v1", "\xc2\xa0[]",
        /* surrogates */
        "\"\\ud800\"", "\"\\udc00\"", "\"\\ud800\\ud800\"", "\"\\ud800x\"", "\"\\ud800\\n\"",
        "\"\\udc00\\ud800\"", "\"\\ud800\\u\"", "\"\\ud800\\u0041\"", "\"\\ud800\\",
        /* bad UTF-8 */
        "\"\x80\"", "\"\xbf\"", "\"\xc0\xaf\"", "\"\xc1\xbf\"", "\"\xc3\"", "\"\xc3(\"",
        "\"\xe0\x80\xaf\"", "\"\xe0\x9f\xbf\"", "\"\xe2\x82\"", "\"\xe2\"", "\"\xed\xa0\x80\"",
        "\"\xed\xbf\xbf\"", "\"\xf0\x80\x80\x80\"", "\"\xf0\x8f\xbf\xbf\"",
        "\"\xf4\x90\x80\x80\"", "\"\xf5\x80\x80\x80\"", "\"\xff\"", "\"\xfe\"", "\"\xf0\x9d\x84",
        "{\"\xff\":1}", "\xff", "[\xc3\xa9]",
        /* numbers that are no double */
        "1e309", "-1e309", "[1e999999999999]", "1e400",
    };
    for (size_t i = 0; i < BM_ARRAY_LEN(docs); i++) {
        char err[80] = "";
        bm_json *v = parse_n(docs[i], strlen(docs[i]), err, sizeof err);
        bm_test_checks_++;
        if (v) BM_FAIL_("invalid document %d accepted: %s", (int)i, docs[i]);
        else BM_CHECK(err[0] != '\0');
        bm_json_free(v);
    }
    /* A 0 byte is not whitespace and not the end. */
    BM_CHECK(parse_n("1\0", 2, NULL, 0) == NULL);
    BM_CHECK(parse_n("\"a\0b\"", 5, NULL, 0) == NULL);
    BM_CHECK(bm_json_parse(NULL, 0, NULL, 0) == NULL);

    char err[80];
    BM_CHECK(parse_n("[1,x]", 5, err, sizeof err) == NULL);
    BM_CHECK_STR(err, "value expected at byte 3");
}

BM_TEST(every_prefix_is_handled)
{
    static const char doc[] =
        "{\"op\":\"param\",\"t\":\"tr\\u00e9\\ud834\\udd1e\xc3\xa9\",\"v\":-6.5e-1,"
        "\"a\":[true,false,null,{\"x\":[]}]}";
    for (size_t n = 0; n < sizeof doc - 1; n++) BM_CHECK(parse_n(doc, n, NULL, 0) == NULL);
    bm_json *v = parse(doc);
    BM_CHECK(v != NULL);
    bm_json_free(v);
}

/* ---- limits ------------------------------------------------------------- */

static char *nested(unsigned depth, char open, char close, size_t *len)
{
    char *s = malloc(depth * 2 + 1);
    if (!s) return NULL;
    memset(s, open, depth);
    memset(s + depth, close, depth);
    s[depth * 2] = '\0';
    *len = depth * 2;
    return s;
}

BM_TEST(depth_limit)
{
    size_t len;
    char *s = nested(BM_JSON_MAX_DEPTH, '[', ']', &len);
    BM_REQUIRE(s);
    bm_json *v = parse_n(s, len, NULL, 0);
    BM_CHECK(v != NULL);
    /* What can be read can be written. */
    char *again = write_value(v);
    BM_CHECK(again && strcmp(again, s) == 0);
    free(again);
    bm_json_free(v);
    free(s);

    s = nested(BM_JSON_MAX_DEPTH + 1, '[', ']', &len);
    BM_REQUIRE(s);
    char err[80];
    BM_CHECK(parse_n(s, len, err, sizeof err) == NULL);
    BM_CHECK(strncmp(err, "nested too deeply", 17) == 0);
    free(s);

    /* A megabyte of '[' must not use up the stack. */
    s = nested(1u << 20, '[', ']', &len);
    BM_REQUIRE(s);
    BM_CHECK(parse_n(s, len, NULL, 0) == NULL);
    BM_CHECK(parse_n(s, len / 2, NULL, 0) == NULL);
    free(s);

    /* Siblings do not count as depth. */
    v = parse("[[],[],[],[],[],[],[],[],[],[],[],[],[],[],[],[],[],[],[],[],[],[],[],[],"
              "[],[],[],[],[],[],[],[],[],[],[],[],[],[],[],[],[],[],[],[],[],[],[],[]]");
    BM_CHECK_EQ_U(bm_json_len(v), 48);
    bm_json_free(v);
}

BM_TEST(size_limits)
{
    size_t n = BM_JSON_MAX_INPUT + 1u;
    char *s = malloc(n);
    BM_REQUIRE(s);
    memset(s, ' ', n);
    s[0] = '1';
    BM_CHECK(bm_json_parse(s, n, NULL, 0) == NULL);
    bm_json *v = bm_json_parse(s, n - 1, NULL, 0);
    BM_CHECK(v != NULL);
    bm_json_free(v);

    /* [0,0,0,...]: one value too many. */
    size_t values = BM_JSON_MAX_VALUES;   /* elements; the array is one more */
    s[0] = '[';
    for (size_t i = 0; i < values; i++) {
        s[1 + 2 * i] = '0';
        s[2 + 2 * i] = ',';
    }
    s[2 * values] = ']';
    BM_CHECK(bm_json_parse(s, 2 * values + 1, NULL, 0) == NULL);
    s[2 * values - 2] = ']';
    v = bm_json_parse(s, 2 * values - 1, NULL, 0);
    BM_CHECK_EQ_U(bm_json_len(v), values - 1);
    bm_json_free(v);

    /* A number and a string of a megabyte. */
    memset(s, '7', 1u << 20);
    BM_CHECK(bm_json_parse(s, 1u << 20, NULL, 0) == NULL);   /* out of range */
    s[0] = '0';
    s[1] = '.';
    v = bm_json_parse(s, 1u << 20, NULL, 0);
    BM_CHECK_NEAR(bm_json_num(v, 0), 0.7777777777777777, 1e-15);
    bm_json_free(v);
    s[0] = s[(1u << 20) - 1] = '"';
    v = bm_json_parse(s, 1u << 20, NULL, 0);
    size_t sl;
    BM_CHECK(bm_json_strn(v, &sl) != NULL);
    BM_CHECK_EQ_U(sl, (1u << 20) - 2);
    bm_json_free(v);
    free(s);
}

/* ---- access ------------------------------------------------------------- */

BM_TEST(accessors)
{
    bm_json *v = parse("{\"n\":2.5,\"i\":-7,\"s\":\"x\\ny\",\"b\":true,\"z\":null,"
                       "\"a\":[1,2,3],\"d\":1,\"d\":2,\"nul\":\"a\\u0000b\",\"k\\u0000\":9}");
    BM_REQUIRE(v);
    BM_CHECK_EQ_I(bm_json_typeof(v), BM_JSON_OBJECT);
    BM_CHECK_EQ_U(bm_json_len(v), 10);
    BM_CHECK_NEAR(bm_json_num(bm_json_get(v, "n"), 0), 2.5, 0);
    BM_CHECK_STR(bm_json_str(bm_json_get(v, "s"), ""), "x\ny");
    BM_CHECK(bm_json_bool(bm_json_get(v, "b"), false));
    BM_CHECK_EQ_I(bm_json_typeof(bm_json_get(v, "z")), BM_JSON_NULL);
    BM_CHECK(bm_json_get(v, "z") != NULL);
    BM_CHECK(bm_json_get(v, "missing") == NULL);
    const bm_json *a = bm_json_get(v, "a");
    BM_CHECK_EQ_U(bm_json_len(a), 3);
    BM_CHECK_NEAR(bm_json_num(bm_json_at(a, 2), 0), 3, 0);
    BM_CHECK(bm_json_at(a, 3) == NULL);
    BM_CHECK(bm_json_get(a, "n") == NULL);
    BM_CHECK_NEAR(bm_json_num(bm_json_get(v, "d"), 0), 2, 0);   /* the last one */

    /* Strings with a 0 inside are not C strings. */
    size_t len;
    BM_CHECK_STR(bm_json_str(bm_json_get(v, "nul"), "default"), "default");
    BM_CHECK(memcmp(bm_json_strn(bm_json_get(v, "nul"), &len), "a\0b", 3) == 0);
    BM_CHECK_EQ_U(len, 3);
    BM_CHECK(bm_json_get(v, "k") == NULL);

    /* Wrong types give the default; NULL is harmless everywhere. */
    BM_CHECK_NEAR(bm_json_num(bm_json_get(v, "s"), -1), -1, 0);
    BM_CHECK(bm_json_str(bm_json_get(v, "n"), NULL) == NULL);
    BM_CHECK(!bm_json_bool(bm_json_get(v, "n"), false));
    BM_CHECK_EQ_I(bm_json_typeof(NULL), BM_JSON_NULL);
    BM_CHECK(bm_json_get(NULL, "a") == NULL && bm_json_at(NULL, 0) == NULL);
    BM_CHECK_EQ_U(bm_json_len(NULL), 0);
    BM_CHECK(bm_json_strn(NULL, &len) == NULL);
    bm_json_free(v);
    bm_json_free(NULL);
}

static bool get_int(const char *text, int64_t lo, int64_t hi, int64_t *out)
{
    bm_json *v = parse(text);
    bool ok = bm_json_int(v, lo, hi, out);
    bm_json_free(v);
    return ok;
}

BM_TEST(integers)
{
    int64_t i = 0;
    BM_CHECK(get_int("0", 0, 0, &i) && i == 0);
    BM_CHECK(get_int("-0", 0, 0, &i) && i == 0);
    BM_CHECK(get_int("5.0", 0, 9, &i) && i == 5);
    BM_CHECK(get_int("1e3", 0, 1000, &i) && i == 1000);
    BM_CHECK(!get_int("1.5", 0, 9, &i));
    BM_CHECK(!get_int("10", 0, 9, &i));
    BM_CHECK(!get_int("-1", 0, 9, &i));
    BM_CHECK(!get_int("\"1\"", 0, 9, &i));
    BM_CHECK(!get_int("true", 0, 9, &i));
    BM_CHECK(get_int("9223372036854775807", INT64_MIN, INT64_MAX, &i) && i == INT64_MAX);
    BM_CHECK(get_int("-9223372036854775808", INT64_MIN, INT64_MAX, &i) && i == INT64_MIN);
    BM_CHECK(get_int("9007199254740993", 0, INT64_MAX, &i) && i == 9007199254740993LL);
    BM_CHECK(!get_int("9223372036854775808", INT64_MIN, INT64_MAX, &i));
    BM_CHECK(!get_int("1e300", INT64_MIN, INT64_MAX, &i));
    BM_CHECK(!get_int("-1e300", INT64_MIN, INT64_MAX, &i));
    BM_CHECK(!get_int("1e19", INT64_MIN, INT64_MAX, &i));
    BM_CHECK(get_int("-9223372036854775808.0", INT64_MIN, INT64_MAX, &i) && i == INT64_MIN);
    BM_CHECK(!bm_json_int(NULL, INT64_MIN, INT64_MAX, &i));
}

/* ---- writer ------------------------------------------------------------- */

static const char *num_text(bm_json_out *o, double v)
{
    bm_json_out_clear(o);
    bm_json_put_num(o, v);
    const char *t = bm_json_out_text(o, NULL);
    return t ? t : "(null)";
}

static const char *float_text(bm_json_out *o, float v)
{
    bm_json_out_clear(o);
    bm_json_put_float(o, v);
    const char *t = bm_json_out_text(o, NULL);
    return t ? t : "(null)";
}

BM_TEST(writes_numbers)
{
    bm_json_out *o = bm_json_out_create();
    BM_REQUIRE(o);
    BM_CHECK_STR(num_text(o, 0.0), "0");
    BM_CHECK_STR(num_text(o, -0.0), "0");
    BM_CHECK_STR(num_text(o, -6.5), "-6.5");
    BM_CHECK_STR(num_text(o, 0.1), "0.1");
    BM_CHECK_STR(num_text(o, 480000.0), "480000");
    BM_CHECK_STR(num_text(o, 1990656000.0), "1990656000");
    BM_CHECK_STR(num_text(o, 1.0 / 3.0), "0.3333333333333333");
    BM_CHECK_STR(num_text(o, (double)NAN), "null");
    BM_CHECK_STR(num_text(o, (double)INFINITY), "null");
    BM_CHECK_STR(num_text(o, -(double)INFINITY), "null");
    BM_CHECK_STR(float_text(o, -3.3f), "-3.3");
    BM_CHECK_STR(float_text(o, 0.07f), "0.07");
    BM_CHECK_STR(float_text(o, -60.0f), "-60");
    BM_CHECK_STR(float_text(o, NAN), "null");

    bm_json_out_clear(o);
    bm_json_begin_array(o);
    bm_json_put_int(o, INT64_MIN);
    bm_json_put_int(o, INT64_MAX);
    bm_json_put_uint(o, UINT64_MAX);
    bm_json_end_array(o);
    BM_CHECK_STR(bm_json_out_text(o, NULL),
                 "[-9223372036854775808,9223372036854775807,18446744073709551615]");
    bm_json_out_destroy(o);
}

static uint64_t rng_state = 0x853c49e6748fea9bull;
static uint32_t rng(void)
{
    rng_state = rng_state * 6364136223846793005ull + 0xda3e39cb94b95bdbull;
    return (uint32_t)(rng_state >> 33);
}

BM_TEST(numbers_round_trip)
{
    bm_json_out *o = bm_json_out_create();
    BM_REQUIRE(o);
    int bad = 0;
    for (int i = 0; i < 20000; i++) {
        union { uint64_t u; double d; } x;
        union { uint32_t u; float f; } y;
        x.u = ((uint64_t)rng() << 40) ^ ((uint64_t)rng() << 20) ^ rng();
        y.u = (rng() << 12) ^ rng();
        if (i == 0) x.d = DBL_MAX, y.f = FLT_MAX;
        if (i == 1) x.d = DBL_MIN, y.f = FLT_MIN;
        if (i == 2) x.d = 5e-324, y.f = 1.4e-45f;
        if (i >= 10000) {   /* values of the kind the protocol carries */
            x.d = (double)(int32_t)(rng() % 7200) / 100.0 - 60.0;
            y.f = (float)x.d;
        }
        if (isfinite(x.d)) {
            const char *t = num_text(o, x.d);
            bm_json *v = parse(t);
            if (!v || bm_json_num(v, (double)NAN) != x.d) bad++;
            bm_json_free(v);
        }
        if (isfinite(y.f)) {
            const char *t = float_text(o, y.f);
            bm_json *v = parse(t);
            if (!v || (float)bm_json_num(v, (double)NAN) != y.f) bad++;
            bm_json_free(v);
        }
    }
    BM_CHECK_EQ_I(bad, 0);
    bm_json_out_destroy(o);
}

BM_TEST(writes_strings)
{
    bm_json_out *o = bm_json_out_create();
    BM_REQUIRE(o);
    static const struct { const char *in, *out; } t[] = {
        { "", "\"\"" },
        { "a/b", "\"a/b\"" },
        { "\"\\", "\"\\\"\\\\\"" },
        { "\b\f\n\r\t", "\"\\b\\f\\n\\r\\t\"" },
        { "\x01\x1f\x7f", "\"\\u0001\\u001f\x7f\"" },
        { "\xc3\xa9\xf0\x9d\x84\x9e", "\"\xc3\xa9\xf0\x9d\x84\x9e\"" },
        { "a\xe9z", "\"a\xef\xbf\xbdz\"" },               /* Latin-1 from a driver */
        { "\xc3", "\"\xef\xbf\xbd\"" },
        { "\xed\xa0\x80", "\"\xef\xbf\xbd\xef\xbf\xbd\xef\xbf\xbd\"" },
    };
    for (size_t i = 0; i < BM_ARRAY_LEN(t); i++) {
        bm_json_out_clear(o);
        bm_json_put_str(o, t[i].in);
        const char *text = bm_json_out_text(o, NULL);
        BM_CHECK_STR(text ? text : "(null)", t[i].out);
        bm_json *v = text ? parse(text) : NULL;
        BM_CHECK(v != NULL);
        bm_json_free(v);
    }
    bm_json_out_clear(o);
    bm_json_put_str(o, NULL);
    BM_CHECK_STR(bm_json_out_text(o, NULL), "null");
    bm_json_out_clear(o);
    bm_json_put_strn(o, "a\0b", 3);
    BM_CHECK_STR(bm_json_out_text(o, NULL), "\"a\\u0000b\"");
    bm_json_out_destroy(o);
}

BM_TEST(writes_structure)
{
    bm_json_out *o = bm_json_out_create();
    BM_REQUIRE(o);
    bm_json_begin_object(o);
    bm_json_key(o, "a");
    bm_json_put_int(o, 1);
    bm_json_key(o, "b");
    bm_json_begin_array(o);
    bm_json_put_bool(o, true);
    bm_json_put_null(o);
    bm_json_begin_object(o);
    bm_json_end_object(o);
    bm_json_end_array(o);
    bm_json_key(o, "c\"");
    bm_json_put_str(o, "x");
    BM_CHECK(bm_json_out_text(o, NULL) == NULL);   /* still open */
    bm_json_end_object(o);
    size_t len;
    const char *t = bm_json_out_text(o, &len);
    BM_CHECK_STR(t, "{\"a\":1,\"b\":[true,null,{}],\"c\\\"\":\"x\"}");
    BM_CHECK_EQ_U(len, strlen(t));

    /* Misuse never yields text, and clear recovers. */
#define BAD(...) do { bm_json_out_clear(o); __VA_ARGS__; BM_CHECK(bm_json_out_text(o, &len) == NULL); } while (0)
    BAD((void)0);
    BAD(bm_json_put_int(o, 1); bm_json_put_int(o, 2));
    BAD(bm_json_begin_object(o); bm_json_put_int(o, 1); bm_json_end_object(o));
    BAD(bm_json_begin_object(o); bm_json_key(o, "a"); bm_json_end_object(o));
    BAD(bm_json_begin_object(o); bm_json_key(o, "a"); bm_json_key(o, "b"));
    BAD(bm_json_begin_object(o); bm_json_end_array(o));
    BAD(bm_json_begin_array(o); bm_json_key(o, "a"));
    BAD(bm_json_key(o, "a"));
    BAD(bm_json_end_array(o));
    BAD(for (unsigned i = 0; i <= BM_JSON_MAX_DEPTH; i++) bm_json_begin_array(o);
        for (unsigned i = 0; i <= BM_JSON_MAX_DEPTH; i++) bm_json_end_array(o));
#undef BAD
    bm_json_out_clear(o);
    bm_json_put_bool(o, false);
    BM_CHECK_STR(bm_json_out_text(o, NULL), "false");
    bm_json_out_destroy(o);
    bm_json_out_destroy(NULL);
}

BM_TEST(writes_indented)
{
    bm_json_out *o = bm_json_out_create();
    BM_REQUIRE(o);
    bm_json *v = parse("{\"a\":1,\"b\":[{\"x\":[1,2]},3],\"c\":{},\"d\":[]}");
    BM_REQUIRE(v);
    bm_json_out_indent(o, 2);
    bm_json_put_value(o, v);
    BM_CHECK_STR(bm_json_out_text(o, NULL),
                 "{\n  \"a\":1,\n  \"b\":[\n    {\"x\":[1,2]},\n    3\n  ],\n  \"c\":{},\n"
                 "  \"d\":[]\n}");
    bm_json_free(v);
    bm_json_out_destroy(o);
}

/* ---- fuzz ---------------------------------------------------------------- */

static void random_string(bm_json_out *o, bool key)
{
    char s[24];
    size_t n = rng() % (sizeof s - 1);
    for (size_t i = 0; i < n; i++) s[i] = (char)(1 + rng() % 255);
    s[n] = '\0';
    if (key) bm_json_key(o, s);
    else bm_json_put_str(o, s);
}

static void random_value(bm_json_out *o, unsigned depth)
{
    uint32_t kind = rng() % (depth < 6 ? 8 : 6);
    switch (kind) {
    case 0: bm_json_put_null(o); break;
    case 1: bm_json_put_bool(o, rng() & 1); break;
    case 2: bm_json_put_int(o, (int64_t)(((uint64_t)rng() << 33) ^ rng())); break;
    case 3: bm_json_put_num(o, ((double)rng() - 1e9) / (double)(rng() + 1u)); break;
    case 4:
    case 5: random_string(o, false); break;
    case 6:
        bm_json_begin_array(o);
        for (uint32_t i = rng() % 6; i > 0; i--) random_value(o, depth + 1);
        bm_json_end_array(o);
        break;
    default:
        bm_json_begin_object(o);
        for (uint32_t i = rng() % 6; i > 0; i--) {
            random_string(o, true);
            random_value(o, depth + 1);
        }
        bm_json_end_object(o);
        break;
    }
}

/* Random trees: text -> tree -> text is the identity on our own output. */
BM_TEST(fuzz_round_trip)
{
    bm_json_out *o = bm_json_out_create();
    BM_REQUIRE(o);
    int bad = 0;
    for (int i = 0; i < 3000; i++) {
        bm_json_out_clear(o);
        random_value(o, 0);
        size_t len;
        const char *t = bm_json_out_text(o, &len);
        bm_json *v = t ? parse_n(t, len, NULL, 0) : NULL;
        char *again = v ? write_value(v) : NULL;
        if (!again || strcmp(again, t) != 0) bad++;
        free(again);
        bm_json_free(v);
    }
    BM_CHECK_EQ_I(bad, 0);
    bm_json_out_destroy(o);
}

/* Damaged protocol messages: any answer is fine, but whatever is accepted
 * must survive a round trip, and the sanitizers must stay silent. */
BM_TEST(fuzz_mutations)
{
    static const char *const seeds[] = {
        "{\"op\":\"param\",\"t\":\"track\",\"id\":3,\"p\":\"send\",\"bus\":2,\"v\":-12.25e0}",
        ("{\"op\":\"track.add\",\"name\":\"\\u00c9t\\ud834\\udd1e \xe2\x82\xac\",\"channels\":2,"
         "\"input\":{\"device\":\"alsa:PCH:0\",\"channel\":0},\"seq\":41}"),
        "[[[[{\"a\":[1,2.5,-3e-7,true,false,null,\"\\\\\\\"\\n\"]}]]]]",
    };
    static const char alphabet[] = "{}[]\",:\\u0123456789eE+-.truefalsn \n\x80\xc3\xa9\xff";
    int accepted = 0, bad = 0;
    for (int i = 0; i < 60000; i++) {
        char buf[256];
        const char *seed = seeds[rng() % BM_ARRAY_LEN(seeds)];
        size_t len = strlen(seed);
        memcpy(buf, seed, len);
        for (uint32_t m = 1 + rng() % 4; m > 0 && len > 0; m--) {
            size_t at = rng() % len;
            char c = alphabet[rng() % (sizeof alphabet - 1)];
            switch (rng() % 4) {
            case 0: buf[at] = c; break;
            case 1: buf[at] = (char)rng(); break;
            case 2:
                memmove(buf + at, buf + at + 1, len - at - 1);
                len--;
                break;
            default:
                if (len < sizeof buf) {
                    memmove(buf + at + 1, buf + at, len - at);
                    buf[at] = c;
                    len++;
                }
                break;
            }
        }
        bm_json *v = parse_n(buf, len, NULL, 0);
        if (!v) continue;
        accepted++;
        char *one = write_value(v);
        bm_json *w = one ? parse(one) : NULL;
        char *two = w ? write_value(w) : NULL;
        if (!two || strcmp(one, two) != 0) bad++;
        free(one);
        free(two);
        bm_json_free(v);
        bm_json_free(w);
    }
    BM_CHECK_EQ_I(bad, 0);
    BM_CHECK(accepted > 100);
}

BM_TEST_MAIN("json", BM_CASE(valid_documents), BM_CASE(invalid_documents),
             BM_CASE(every_prefix_is_handled), BM_CASE(depth_limit), BM_CASE(size_limits),
             BM_CASE(accessors), BM_CASE(integers), BM_CASE(writes_numbers),
             BM_CASE(numbers_round_trip), BM_CASE(writes_strings), BM_CASE(writes_structure),
             BM_CASE(writes_indented),             BM_CASE(fuzz_round_trip), BM_CASE(fuzz_mutations))
