/* test_base64.c - RFC 4648, section 10, plus what a decoder must refuse. */
#include "bm_test.h"

#include "../src/server/base64.h"

BM_TEST(rfc4648_vectors)
{
    static const char *const t[][2] = {
        { "", "" }, { "f", "Zg==" }, { "fo", "Zm8=" }, { "foo", "Zm9v" },
        { "foob", "Zm9vYg==" }, { "fooba", "Zm9vYmE=" }, { "foobar", "Zm9vYmFy" },
    };
    for (size_t i = 0; i < sizeof t / sizeof t[0]; i++) {
        char out[16];
        uint8_t back[16];
        bm_base64_encode(t[i][0], strlen(t[i][0]), out);
        BM_CHECK_STR(out, t[i][1]);
        int n = bm_base64_decode(out, strlen(out), back, sizeof back);
        BM_CHECK_EQ_I(n, strlen(t[i][0]));
        BM_CHECK(n >= 0 && memcmp(back, t[i][0], (size_t)n) == 0);
    }
}

BM_TEST(all_bytes_round_trip)
{
    uint8_t in[256], back[256];
    char text[BM_BASE64_LEN(256) + 1];
    for (int i = 0; i < 256; i++) in[i] = (uint8_t)(255 - i);
    for (size_t n = 0; n <= 256; n++) {
        bm_base64_encode(in, n, text);
        BM_CHECK_EQ_U(strlen(text), BM_BASE64_LEN(n));
        BM_CHECK_EQ_I(bm_base64_decode(text, strlen(text), back, n), n);
        BM_CHECK(memcmp(in, back, n) == 0);
    }
    BM_CHECK(strchr(text, '+') && strchr(text, '/'));
}

BM_TEST(refuses_bad_text)
{
    static const char *const bad[] = {
        "Z", "Zg", "Zg=", "Zg===", "=g==", "Z===", "====", "Zg=v", "Zm9v=", "Zm9 ", "Zm9-",
        "Zm9_", "Zh==", "Zm9=", "Zg==Zg==", "Zm\n9", "Z\xc3\xa9g",
    };
    uint8_t out[16];
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
        BM_CHECK_EQ_I(bm_base64_decode(bad[i], strlen(bad[i]), out, sizeof out), -1);
    BM_CHECK_EQ_I(bm_base64_decode("Zm9v", 4, out, 2), -1);   /* no room */
}

BM_TEST_MAIN("base64", BM_CASE(rfc4648_vectors), BM_CASE(all_bytes_round_trip),
             BM_CASE(refuses_bad_text))
