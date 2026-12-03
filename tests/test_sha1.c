/* test_sha1.c - SHA-1 against the published vectors (FIPS 180, RFC 3174). */
#include "bm_test.h"

#include "../src/server/sha1.h"

#include <stdlib.h>

static void check(const char *data, size_t len, const char *want)
{
    uint8_t d[20];
    char hex[41];
    bm_sha1(data, len, d);
    for (int i = 0; i < 20; i++) snprintf(hex + 2 * i, 3, "%02x", d[i]);
    BM_CHECK_STR(hex, want);
}

BM_TEST(published_vectors)
{
    check("", 0, "da39a3ee5e6b4b0d3255bfef95601890afd80709");
    check("abc", 3, "a9993e364706816aba3e25717850c26c9cd0d89d");
    const char *two = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    check(two, strlen(two), "84983e441c3bd26ebaae4aa1f95129e5e54670f1");
    const char *four = "abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmn"
                       "hijklmnoijklmnopjklmnopqklmnopqrlmnopqrsmnopqrstnopqrstu";
    check(four, strlen(four), "a49b2446a02c645bf419f995b67091253a04a259");
    const char *fox = "The quick brown fox jumps over the lazy dog";
    check(fox, strlen(fox), "2fd4e1c67a2d28fced849ee1bb76e7391b93eb12");

    /* RFC 3174, test 4: 80 times "01234567". */
    char eighty[640];
    for (size_t i = 0; i < sizeof eighty; i++) eighty[i] = (char)('0' + i % 8);
    check(eighty, sizeof eighty, "dea356a2cddd90c7a7ecedc5ebb563934f460452");

    char *million = malloc(1000000);
    BM_REQUIRE(million);
    memset(million, 'a', 1000000);
    check(million, 1000000, "34aa973cd4c4daa4f61eeb2bdbad27316534016f");
    free(million);
}

/* Every length around the block boundaries: the digest of the digests of
 * 0..200 times 'x' was computed with Python's hashlib. */
BM_TEST(padding_boundaries)
{
    uint8_t all[201 * 20];
    char data[201];
    memset(data, 'x', sizeof data);
    for (size_t n = 0; n <= 200; n++) bm_sha1(data, n, all + 20 * n);
    check((const char *)all, sizeof all, "e071bbfd306caea44e4027211afae4a1fb3f0999");
}

BM_TEST_MAIN("sha1", BM_CASE(published_vectors), BM_CASE(padding_boundaries))
