/* test_http.c - request heads, Host / Origin rules, file paths. */
#include "bm_test.h"

#include "breadmix/bm_types.h"

#include "../src/server/http.h"

#include <stdlib.h>

static int parse(const char *text, bm_http_request *req)
{
    /* Leaks nothing: the strings in req are only used while `keep` lives. */
    static char keep[16384];
    size_t n = strlen(text);
    memcpy(keep, text, n);
    return bm_http_parse(keep, n, req);
}

BM_TEST(good_requests)
{
    bm_http_request r;
    bm_http_str v;
    const char *t = "GET /a/b.js?x=1&y=? HTTP/1.1\r\nHost: localhost:8686\r\n"
                    "Connection:keep-alive ,  Upgrade\r\nX-Empty:\r\nX-Pad: \t a b \t\r\n\r\nrest";
    BM_CHECK_EQ_I(parse(t, &r), strlen(t) - 4);
    BM_CHECK(bm_http_eq(r.method, "GET"));
    BM_CHECK(bm_http_eq(r.path, "/a/b.js"));
    BM_CHECK_EQ_U(r.minor, 1);
    BM_CHECK_EQ_U(r.n_headers, 4);
    BM_CHECK_EQ_U(bm_http_header(&r, "HOST", &v), 1);
    BM_CHECK(bm_http_eq(v, "localhost:8686"));
    BM_CHECK_EQ_U(bm_http_header(&r, "x-empty", &v), 1);
    BM_CHECK_EQ_U(v.len, 0);
    BM_CHECK_EQ_U(bm_http_header(&r, "x-pad", &v), 1);
    BM_CHECK(bm_http_eq(v, "a b"));
    BM_CHECK_EQ_U(bm_http_header(&r, "absent", &v), 0);
    BM_CHECK(bm_http_has_token(&r, "connection", "upgrade"));
    BM_CHECK(bm_http_has_token(&r, "connection", "keep-alive"));
    BM_CHECK(!bm_http_has_token(&r, "connection", "grade"));
    BM_CHECK(!bm_http_has_token(&r, "x-empty", "upgrade"));

    BM_CHECK(parse("DELETE / HTTP/1.0\r\n\r\n", &r) > 0);
    BM_CHECK(bm_http_eq(r.method, "DELETE") && r.minor == 0);
    BM_CHECK(parse("GET / HTTP/1.7\r\n\r\n", &r) > 0 && r.minor == 1);
}

BM_TEST(incomplete_requests)
{
    bm_http_request r;
    const char *t = "GET / HTTP/1.1\r\nHost: localhost:8686\r\nA: b\r\n\r\n";
    size_t n = strlen(t);
    for (size_t i = 0; i < n; i++) {
        char *copy = malloc(i ? i : 1);
        BM_REQUIRE(copy);
        memcpy(copy, t, i);
        BM_CHECK_EQ_I(bm_http_parse(copy, i, &r), 0);
        free(copy);
    }
    BM_CHECK_EQ_I(parse(t, &r), n);
}

BM_TEST(malformed_requests)
{
    static const struct { int want; const char *text; } t[] = {
        { -400, "\r\n\r\n" }, { -400, "GET\r\n\r\n" }, { -400, "GET /\r\n\r\n" },
        { -400, "GET  / HTTP/1.1\r\n\r\n" }, { -400, "GET /  HTTP/1.1\r\n\r\n" },
        { -400, "GET / HTTP/1.1 \r\n\r\n" }, { -400, "GET a HTTP/1.1\r\n\r\n" },
        { -400, "GET http://127.0.0.1/ HTTP/1.1\r\n\r\n" }, { -400, "G@T / HTTP/1.1\r\n\r\n" },
        { -400, " GET / HTTP/1.1\r\n\r\n" }, { -400, "GET /\x01 HTTP/1.1\r\n\r\n" },
        { -400, "GET /\xc3\xa9 HTTP/1.1\r\n\r\n" }, { -400, "GET / HTTP/11\r\n\r\n" },
        { -400, "GET / http/1.1\r\n\r\n" }, { -400, "GET / HTTP/1.x\r\n\r\n" },
        { -505, "GET / HTTP/2.0\r\n\r\n" }, { -505, "GET / HTTP/0.9\r\n\r\n" },
        { -400, "GET / HTTP/1.1\n\n" }, { -400, "GET / HTTP/1.1\r\nA: b\n\r\n" },
        { -400, "GET / HTTP/1.1\r\nA: b\rc\r\n\r\n" }, { -400, "GET / HTTP/1.1\r\nno colon\r\n\r\n" },
        { -400, "GET / HTTP/1.1\r\n: v\r\n\r\n" }, { -400, "GET / HTTP/1.1\r\nA : v\r\n\r\n" },
        { -400, "GET / HTTP/1.1\r\nA: v\r\n folded\r\n\r\n" },
        { -400, "GET / HTTP/1.1\r\nA: \x01\r\n\r\n" },
        { -400, "\x16\x03\x01\x02\r\n\r\n" },
    };
    bm_http_request r;
    for (size_t i = 0; i < BM_ARRAY_LEN(t); i++) {
        int got = parse(t[i].text, &r);
        bm_test_checks_++;
        if (got != t[i].want) BM_FAIL_("%d: %d, want %d", (int)i, got, t[i].want);
    }
    static const char nul[] = "GET / HTTP/1.1\r\nA: \0\r\n\r\n";
    BM_CHECK_EQ_I(bm_http_parse(nul, sizeof nul - 1, &r), -400);
}

BM_TEST(size_limits)
{
    bm_http_request r;
    size_t cap = BM_HTTP_MAX_HEAD + 100;
    char *big = malloc(cap);
    BM_REQUIRE(big);
    int n = snprintf(big, cap, "GET / HTTP/1.1\r\nA: ");
    memset(big + n, 'x', BM_HTTP_MAX_HEAD + 50 - (size_t)n);
    /* Exactly the limit is allowed, a byte more is not. */
    memcpy(big + BM_HTTP_MAX_HEAD - 4, "\r\n\r\n", 4);
    BM_CHECK_EQ_I(bm_http_parse(big, BM_HTTP_MAX_HEAD + 10, &r), BM_HTTP_MAX_HEAD);
    memcpy(big + BM_HTTP_MAX_HEAD - 4, "xx\r\n\r\n", 6);
    BM_CHECK_EQ_I(bm_http_parse(big, BM_HTTP_MAX_HEAD + 10, &r), -431);
    BM_CHECK_EQ_I(bm_http_parse(big, BM_HTTP_MAX_HEAD - 1, &r), 0);
    BM_CHECK_EQ_I(bm_http_parse(big, BM_HTTP_MAX_HEAD, &r), -431);

    for (int count = BM_HTTP_MAX_HEADERS; count <= BM_HTTP_MAX_HEADERS + 1; count++) {
        n = snprintf(big, cap, "GET / HTTP/1.1\r\n");
        for (int i = 0; i < count; i++) n += snprintf(big + n, cap - (size_t)n, "A: b\r\n");
        n += snprintf(big + n, cap - (size_t)n, "\r\n");
        BM_CHECK_EQ_I(bm_http_parse(big, (size_t)n, &r), count > BM_HTTP_MAX_HEADERS ? -431 : n);
    }
    free(big);
}

static const char *g_lan;   /* NULL = this machine only */

static bool host(const char *value, uint16_t port)
{
    char t[200];
    bm_http_request r;
    snprintf(t, sizeof t, "GET / HTTP/1.1\r\n%s%s%s\r\n", value ? "Host: " : "",
             value ? value : "", value ? "\r\n" : "");
    return parse(t, &r) > 0 && bm_http_host_ok(&r, port, g_lan);
}

static bool origin(const char *value, uint16_t port)
{
    char t[200];
    bm_http_request r;
    snprintf(t, sizeof t, "GET / HTTP/1.1\r\n%s%s%s\r\n", value ? "Origin: " : "",
             value ? value : "", value ? "\r\n" : "");
    return parse(t, &r) > 0 && bm_http_origin_ok(&r, port, g_lan);
}

BM_TEST(host_rule)
{
    BM_CHECK(host("127.0.0.1:8686", 8686));
    BM_CHECK(host("localhost:8686", 8686));
    BM_CHECK(host("LocalHost:8686", 8686));
    BM_CHECK(host("localhost", 80) && host("127.0.0.1:80", 80));
    static const char *const bad[] = {
        "", "localhost", "127.0.0.1", "localhost:80", "localhost:86860", "localhost:868",
        "localhost:08686", "evil.example:8686", "127.0.0.1.evil.example:8686",
        "localhost.:8686", "127.0.0.2:8686", "0.0.0.0:8686", "[::1]:8686", "2130706433:8686",
        "localhost:8686, evil", "a@localhost:8686", "localhost:8686/",
    };
    for (size_t i = 0; i < BM_ARRAY_LEN(bad); i++) {
        bm_test_checks_++;
        if (host(bad[i], 8686)) BM_FAIL_("host accepted: %s", bad[i]);
    }
    BM_CHECK(!host(NULL, 8686));
    BM_CHECK(!host("localhost:8686\r\nHost: localhost:8686", 8686));
}

BM_TEST(origin_rule)
{
    BM_CHECK(origin(NULL, 8686));
    BM_CHECK(origin("http://127.0.0.1:8686", 8686));
    BM_CHECK(origin("http://localhost:8686", 8686));
    BM_CHECK(origin("http://localhost", 80));
    static const char *const bad[] = {
        "", "null", "http://", "https://localhost:8686", "http://localhost", "http://localhost:80",
        "http://localhost:8687", "http://evil.example", "http://evil.example:8686",
        "http://localhost:8686.evil.example", "http://localhost:8686/", "localhost:8686",
        "file://", "http://127.0.0.1:8686 http://evil.example", "ws://localhost:8686",
        "chrome-extension://abc",
    };
    for (size_t i = 0; i < BM_ARRAY_LEN(bad); i++) {
        bm_test_checks_++;
        if (origin(bad[i], 8686)) BM_FAIL_("origin accepted: %s", bad[i]);
    }
    BM_CHECK(!origin("http://localhost:8686\r\nOrigin: http://localhost:8686", 8686));
}

/* Open to the network: addresses and this machine's name, no other name. */
BM_TEST(lan_host_rule)
{
    static const char *const good[] = {
        "127.0.0.1:8686", "localhost:8686", "192.168.8.161:8686", "10.0.0.1:8686",
        "studio:8686", "Studio:8686", "studio.local:8686",
    };
    static const char *const bad[] = {
        "", "192.168.8.161", "192.168.8.161:80", "192.168.8:8686", "192.168.8.256:8686",
        "192.168.8.1611:8686", "192.168.08.1:8686", "192.168.8.161.:8686", "1.2.3.4.5:8686",
        "192.168.8.161.evil.example:8686", "evil.example:8686", "studio.evil.example:8686",
        "studio.local.evil.example:8686", "xstudio:8686", "2130706433:8686", ":8686", ".local:8686",
        "a@192.168.8.161:8686", "[::1]:8686",
    };
    g_lan = "studio";
    for (size_t i = 0; i < BM_ARRAY_LEN(good); i++) {
        bm_test_checks_++;
        if (!host(good[i], 8686)) BM_FAIL_("host refused: %s", good[i]);
    }
    for (size_t i = 0; i < BM_ARRAY_LEN(bad); i++) {
        bm_test_checks_++;
        if (host(bad[i], 8686)) BM_FAIL_("host accepted: %s", bad[i]);
    }
    BM_CHECK(host("192.168.8.161", 80) && !host(NULL, 8686));
    g_lan = "studio.example.org";
    BM_CHECK(host("studio.example.org:8686", 8686) && host("studio.local:8686", 8686));
    g_lan = "";   /* no name known */
    BM_CHECK(host("192.168.8.161:8686", 8686));
    BM_CHECK(!host(":8686", 8686) && !host(".local:8686", 8686));
    g_lan = NULL;
}

static bool lan_origin(const char *host_value, const char *origin_value)
{
    char t[300];
    bm_http_request r;
    snprintf(t, sizeof t, "GET /ws HTTP/1.1\r\nHost: %s\r\nOrigin: %s\r\n\r\n", host_value,
             origin_value);
    return parse(t, &r) > 0 && bm_http_host_ok(&r, 8686, "studio") &&
           bm_http_origin_ok(&r, 8686, "studio");
}

BM_TEST(lan_origin_rule)
{
    BM_CHECK(lan_origin("192.168.8.161:8686", "http://192.168.8.161:8686"));
    BM_CHECK(lan_origin("localhost:8686", "http://localhost:8686"));
    BM_CHECK(lan_origin("Studio.local:8686", "http://studio.local:8686"));
    /* Another machine's page, or the page of the visitor's own localhost. */
    BM_CHECK(!lan_origin("192.168.8.161:8686", "http://6.6.6.6:8686"));
    BM_CHECK(!lan_origin("192.168.8.161:8686", "http://localhost:8686"));
    BM_CHECK(!lan_origin("192.168.8.161:8686", "http://192.168.8.161"));
    BM_CHECK(!lan_origin("192.168.8.161:8686", "http://192.168.8.161:80"));
    BM_CHECK(!lan_origin("192.168.8.161:8686", "https://192.168.8.161:8686"));
    BM_CHECK(!lan_origin("192.168.8.161:8686", "null"));
    BM_CHECK(!lan_origin("evil.example:8686", "http://evil.example:8686"));
}

BM_TEST(paths)
{
    static const char *const good[] = { "/a", "/index.html", "/js/app-1.2_x.js", "/a/b/c.d.e", "/a..b" };
    static const char *const bad[] = {
        "", "/", "a", "//", "//a", "/a/", "/a//b", "/.", "/..", "/../a", "/a/..", "/a/../b",
        "/.git/config", "/a/.b", "/%2e%2e/a", "/a%2fb", "/a b", "/a\\b", "/..\\a", "/a:b", "/~a",
        "/a;b", "/a*", "/\xc3\xa9", "/...",
    };
    for (size_t i = 0; i < BM_ARRAY_LEN(good); i++)
        BM_CHECK(bm_http_path_ok((bm_http_str){ good[i], strlen(good[i]) }));
    for (size_t i = 0; i < BM_ARRAY_LEN(bad); i++) {
        bm_test_checks_++;
        if (bm_http_path_ok((bm_http_str){ bad[i], strlen(bad[i]) }))
            BM_FAIL_("path accepted: %s", bad[i]);
    }
    BM_CHECK(!bm_http_path_ok((bm_http_str){ "/a\0b", 4 }));

    BM_CHECK_STR(bm_http_content_type("/x/index.html"), "text/html; charset=utf-8");
    BM_CHECK_STR(bm_http_content_type("/a.CSS"), "text/css; charset=utf-8");
    BM_CHECK_STR(bm_http_content_type("/a.min.js"), "text/javascript; charset=utf-8");
    BM_CHECK_STR(bm_http_content_type("/a.woff2"), "font/woff2");
    BM_CHECK_STR(bm_http_content_type("/a.svg"), "image/svg+xml");
    BM_CHECK_STR(bm_http_content_type("/a.exe"), "application/octet-stream");
    BM_CHECK_STR(bm_http_content_type("/html"), "application/octet-stream");
    BM_CHECK_STR(bm_http_content_type("/a.js/b"), "application/octet-stream");
}

BM_TEST_MAIN("http", BM_CASE(good_requests), BM_CASE(incomplete_requests),
             BM_CASE(malformed_requests), BM_CASE(size_limits), BM_CASE(host_rule),
             BM_CASE(origin_rule), BM_CASE(lan_host_rule),
             BM_CASE(lan_origin_rule), BM_CASE(paths))
