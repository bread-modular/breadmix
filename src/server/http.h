/*
 * http.h - parsing HTTP/1.x request heads, and the rules of
 * docs/PROTOCOL.md, section 1, that can be decided from the text alone.
 * No sockets, no files.  Private to phase (d).
 */
#ifndef BM_SERVER_HTTP_H
#define BM_SERVER_HTTP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define BM_HTTP_MAX_HEAD    8192   /* request line and headers */
#define BM_HTTP_MAX_HEADERS 64

typedef struct bm_http_str {
    const char *s;                 /* into the request buffer, no 0 byte */
    size_t      len;
} bm_http_str;

typedef struct bm_http_request {
    bm_http_str method;
    bm_http_str path;              /* starts with '/'; without the query */
    bm_http_str query;             /* after the '?'; empty if there is none */
    unsigned    minor;             /* HTTP/1.<minor>: 0 or 1 */
    unsigned    n_headers;
    struct {
        bm_http_str name, value;   /* value without surrounding blanks */
    } headers[BM_HTTP_MAX_HEADERS];
} bm_http_request;

/*
 * Looks for a complete request head in buf.  Returns its length in bytes
 * (what follows belongs to the body or the WebSocket), 0 when more input is
 * needed, or the negative HTTP status to refuse it with: -400 malformed,
 * -431 too large, -505 not HTTP/1.x.  The strings in *req point into buf.
 */
int bm_http_parse(const char *buf, size_t len, bm_http_request *req);

/* Number of headers with this name (any case); *value gets the first. */
unsigned bm_http_header(const bm_http_request *req, const char *name, bm_http_str *value);

bool bm_http_eq(bm_http_str s, const char *text);
bool bm_http_eq_nocase(bm_http_str s, const char *text);

/* Whether any header `name` has `token` in its comma-separated list. */
bool bm_http_has_token(const bm_http_request *req, const char *name, const char *token);

/*
 * Exactly one Host header, 127.0.0.1 or localhost with this port.
 *
 * `lan` NULL: nothing else.  Otherwise the server is open to the network and
 * `lan` is this machine's name ("" = not known): any IPv4 address, the name
 * and its first label with ".local" are good too.  Not any other name: a page from
 * elsewhere can point a name of its own at us (DNS rebinding), but not an
 * address.
 */
bool bm_http_host_ok(const bm_http_request *req, uint16_t port, const char *lan);

/*
 * No Origin header, or exactly one that is our own page's: the same as the
 * Host header (which bm_http_host_ok has approved).  Without `lan`,
 * 127.0.0.1 and localhost also stand for each other.
 */
bool bm_http_origin_ok(const bm_http_request *req, uint16_t port, const char *lan);

/*
 * Whether a path may name a file under the web root: only A-Z a-z 0-9 . _
 * - and /, no empty segment, no segment that starts with a dot (so no "..").
 * Expects the leading '/'.
 */
bool bm_http_path_ok(bm_http_str path);

/* Content type by extension. */
const char *bm_http_content_type(const char *path);

const char *bm_http_reason(int status);

#endif /* BM_SERVER_HTTP_H */
