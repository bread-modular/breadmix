/*
 * bm_test.h - BreadMix's own unit test harness (header only, no libraries).
 *
 * One test binary per tests/test_*.c file.  A file looks like this:
 *
 *     #include "bm_test.h"
 *
 *     BM_TEST(ring_wraps)
 *     {
 *         BM_CHECK(1 + 1 == 2);
 *         BM_CHECK_EQ_I(bm_ring_capacity(r), 64);
 *     }
 *
 *     BM_TEST_MAIN("ring", BM_CASE(ring_wraps), BM_CASE(...))
 *
 * A failed check prints file:line and the test goes on (BM_REQUIRE returns
 * from the test instead).  The binary exits 1 if any check failed, which is
 * what `make test` looks at.  Arguments run only the tests whose name
 * contains one of them:  build/tests/test_ring wraps
 *                        build/tests/test_ring wraps two_threads
 * A filter that matches no test is an error (exit 2), so a renamed test
 * cannot silently drop out of a list that names it (tools/test/check.sh).
 */
#ifndef BM_TEST_H
#define BM_TEST_H

#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

typedef void (*bm_test_fn)(void);

typedef struct bm_test_case {
    const char *name;
    bm_test_fn  fn;
} bm_test_case;

static int bm_test_failures_;
static int bm_test_checks_;

#define BM_TEST(name) static void name(void)
#define BM_CASE(fn)   { #fn, fn }

#define BM_FAIL_(...)                                                   \
    do {                                                                \
        bm_test_failures_++;                                            \
        fprintf(stderr, "    FAIL %s:%d: ", __FILE__, __LINE__);        \
        fprintf(stderr, __VA_ARGS__);                                   \
        fputc('\n', stderr);                                            \
    } while (0)

#define BM_CHECK(cond)                                                  \
    do {                                                                \
        bm_test_checks_++;                                              \
        if (!(cond)) BM_FAIL_("%s", #cond);                             \
    } while (0)

/* Like BM_CHECK, but leaves the test when it fails (for preconditions). */
#define BM_REQUIRE(cond)                                                \
    do {                                                                \
        bm_test_checks_++;                                              \
        if (!(cond)) { BM_FAIL_("%s (required)", #cond); return; }      \
    } while (0)

#define BM_CHECK_EQ_I(a, b)                                             \
    do {                                                                \
        long long bm_a_ = (long long)(a), bm_b_ = (long long)(b);       \
        bm_test_checks_++;                                              \
        if (bm_a_ != bm_b_)                                             \
            BM_FAIL_("%s == %s (%lld vs %lld)", #a, #b, bm_a_, bm_b_);  \
    } while (0)

#define BM_CHECK_EQ_U(a, b)                                             \
    do {                                                                \
        unsigned long long bm_a_ = (unsigned long long)(a);             \
        unsigned long long bm_b_ = (unsigned long long)(b);             \
        bm_test_checks_++;                                              \
        if (bm_a_ != bm_b_)                                             \
            BM_FAIL_("%s == %s (%llu vs %llu)", #a, #b, bm_a_, bm_b_);  \
    } while (0)

#define BM_CHECK_NEAR(a, b, eps)                                        \
    do {                                                                \
        double bm_a_ = (double)(a), bm_b_ = (double)(b);                \
        bm_test_checks_++;                                              \
        if (!(fabs(bm_a_ - bm_b_) <= (double)(eps)))                    \
            BM_FAIL_("%s ~= %s (%.9g vs %.9g)", #a, #b, bm_a_, bm_b_);  \
    } while (0)

#define BM_CHECK_STR(a, b)                                              \
    do {                                                                \
        const char *bm_a_ = (a), *bm_b_ = (b);                          \
        bm_test_checks_++;                                              \
        if (strcmp(bm_a_, bm_b_) != 0)                                  \
            BM_FAIL_("%s == %s (\"%s\" vs \"%s\")", #a, #b, bm_a_, bm_b_); \
    } while (0)

static int bm_test_run(const char *suite, const bm_test_case *cases, size_t n,
                       int argc, char **argv)
{
    int ran = 0, failed_tests = 0, unmatched = 0;

    for (size_t i = 0; i < n; i++) {
        bool wanted = argc < 2;
        for (int a = 1; a < argc && !wanted; a++) wanted = strstr(cases[i].name, argv[a]) != NULL;
        if (!wanted) continue;
        int before = bm_test_failures_;
        cases[i].fn();
        ran++;
        if (bm_test_failures_ != before) {
            failed_tests++;
            fprintf(stderr, "  [%s] %s: FAILED\n", suite, cases[i].name);
        }
    }
    for (int a = 1; a < argc; a++) {
        bool found = false;
        for (size_t i = 0; i < n && !found; i++) found = strstr(cases[i].name, argv[a]) != NULL;
        if (!found) {
            unmatched++;
            fprintf(stderr, "  [%s] no test matches \"%s\"\n", suite, argv[a]);
        }
    }
    printf("== %-10s %2d tests, %6d checks: %s\n", suite, ran, bm_test_checks_,
           failed_tests ? "FAILED" : unmatched ? "NO SUCH TEST" : "ok");
    return failed_tests ? 1 : unmatched ? 2 : 0;
}

#define BM_TEST_MAIN(suite, ...)                                        \
    int main(int argc, char **argv)                                     \
    {                                                                   \
        static const bm_test_case bm_cases_[] = { __VA_ARGS__ };        \
        return bm_test_run(suite, bm_cases_,                            \
                           sizeof bm_cases_ / sizeof bm_cases_[0],      \
                           argc, argv);                                 \
    }

#endif /* BM_TEST_H */
