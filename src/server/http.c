/* http.c - see http.h. */
#include "http.h"

#include <stdio.h>
#include <string.h>

/* ------------------------------------------------------------------------
 * Small text helpers (ASCII only, whatever the locale)
 * --------------------------------------------------------------------- */

static char lower(char c)
{
    return c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c;
}

bool bm_http_eq(bm_http_str s, const char *text)
{
    size_t n = strlen(text);
    return s.len == n && memcmp(s.s, text, n) == 0;
}

bool bm_http_eq_nocase(bm_http_str s, const char *text)
{
    size_t n = strlen(text);
    if (s.len != n) return false;
    for (size_t i = 0; i < n; i++)
        if (lower(s.s[i]) != lower(text[i])) return false;
    return true;
}

static bool is_alnum(char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
}

/* RFC 9110, "token". */
static bool is_token(bm_http_str s)
{
    if (s.len == 0) return false;
    for (size_t i = 0; i < s.len; i++)
        if (!is_alnum(s.s[i]) && (s.s[i] == '\0' || !strchr("!#$%&'*+-.^_`|~", s.s[i])))
            return false;
    return true;
}

static bm_http_str trim(bm_http_str s)
{
    while (s.len && (s.s[0] == ' ' || s.s[0] == '\t')) s.s++, s.len--;
    while (s.len && (s.s[s.len - 1] == ' ' || s.s[s.len - 1] == '\t')) s.len--;
    return s;
}

/* ------------------------------------------------------------------------
 * The request head
 * --------------------------------------------------------------------- */

/* "GET /path?query HTTP/1.1" */
static int parse_request_line(bm_http_str line, bm_http_request *req)
{
    const char *end = line.s + line.len;
    const char *sp1 = memchr(line.s, ' ', line.len);
    if (!sp1) return -400;
    const char *target = sp1 + 1;
    const char *sp2 = memchr(target, ' ', (size_t)(end - target));
    if (!sp2) return -400;

    req->method = (bm_http_str){ line.s, (size_t)(sp1 - line.s) };
    if (!is_token(req->method)) return -400;

    bm_http_str t = { target, (size_t)(sp2 - target) };
    if (t.len == 0 || t.s[0] != '/') return -400;
    for (size_t i = 0; i < t.len; i++)
        if ((unsigned char)t.s[i] <= 0x20 || (unsigned char)t.s[i] >= 0x7F) return -400;
    const char *query = memchr(t.s, '?', t.len);
    req->path = (bm_http_str){ t.s, query ? (size_t)(query - t.s) : t.len };
    req->query = query ? (bm_http_str){ query + 1, t.len - req->path.len - 1 } : (bm_http_str){ "", 0 };

    bm_http_str v = { sp2 + 1, (size_t)(end - sp2 - 1) };
    if (v.len != 8 || memcmp(v.s, "HTTP/", 5) != 0 || v.s[6] != '.') return -400;
    if (v.s[5] < '0' || v.s[5] > '9' || v.s[7] < '0' || v.s[7] > '9') return -400;
    if (v.s[5] != '1') return -505;
    req->minor = v.s[7] == '0' ? 0 : 1;
    return 0;
}

static int parse_header(bm_http_str line, bm_http_request *req)
{
    /* A leading blank is a folded line, which nobody may send any more. */
    const char *colon = memchr(line.s, ':', line.len);
    if (!colon) return -400;
    bm_http_str name = { line.s, (size_t)(colon - line.s) };
    if (!is_token(name)) return -400;
    bm_http_str value = trim((bm_http_str){ colon + 1, line.len - name.len - 1 });
    for (size_t i = 0; i < value.len; i++) {
        unsigned char c = (unsigned char)value.s[i];
        if ((c < 0x20 && c != '\t') || c == 0x7F) return -400;
    }
    if (req->n_headers >= BM_HTTP_MAX_HEADERS) return -431;
    req->headers[req->n_headers].name = name;
    req->headers[req->n_headers].value = value;
    req->n_headers++;
    return 0;
}

int bm_http_parse(const char *buf, size_t len, bm_http_request *req)
{
    /* Find the empty line first, so a head is looked at only once it is
     * complete.  Lines end with CR LF; a bare CR or LF is malformed. */
    const size_t limit = len < BM_HTTP_MAX_HEAD ? len : BM_HTTP_MAX_HEAD;
    size_t head = 0;
    for (size_t i = 0; i < limit; i++) {
        if (buf[i] != '\n') {
            if (i > 0 && buf[i - 1] == '\r') return -400;
            continue;
        }
        if (i == 0 || buf[i - 1] != '\r') return -400;
        if (i >= 3 && buf[i - 2] == '\n') {
            head = i + 1;
            break;
        }
        if (i == 1) return -400;   /* empty request line */
    }
    if (head == 0) return len >= BM_HTTP_MAX_HEAD ? -431 : 0;

    memset(req, 0, sizeof *req);
    const char *p = buf, *end = buf + head - 2;   /* without the empty line */
    bool first = true;
    while (p < end) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        bm_http_str line = { p, (size_t)(nl - p) - 1 };
        int rc = first ? parse_request_line(line, req) : parse_header(line, req);
        if (rc != 0) return rc;
        first = false;
        p = nl + 1;
    }
    return (int)head;
}

unsigned bm_http_header(const bm_http_request *req, const char *name, bm_http_str *value)
{
    unsigned n = 0;
    if (value) *value = (bm_http_str){ "", 0 };
    for (unsigned i = 0; i < req->n_headers; i++) {
        if (!bm_http_eq_nocase(req->headers[i].name, name)) continue;
        if (n++ == 0 && value) *value = req->headers[i].value;
    }
    return n;
}

bool bm_http_has_token(const bm_http_request *req, const char *name, const char *token)
{
    for (unsigned i = 0; i < req->n_headers; i++) {
        if (!bm_http_eq_nocase(req->headers[i].name, name)) continue;
        bm_http_str rest = req->headers[i].value;
        for (;;) {
            const char *comma = rest.len ? memchr(rest.s, ',', rest.len) : NULL;
            bm_http_str item = { rest.s, comma ? (size_t)(comma - rest.s) : rest.len };
            if (bm_http_eq_nocase(trim(item), token)) return true;
            if (!comma) break;
            rest.len -= item.len + 1;
            rest.s = comma + 1;
        }
    }
    return false;
}

/* ------------------------------------------------------------------------
 * Who is asking
 * --------------------------------------------------------------------- */

/* "127.0.0.1:<port>" or "localhost:<port>"; without the port if it is 80. */
static bool is_our_authority(bm_http_str s, uint16_t port)
{
    static const char *const names[] = { "127.0.0.1", "localhost" };
    for (int i = 0; i < 2; i++) {
        char text[32];
        snprintf(text, sizeof text, "%s:%u", names[i], (unsigned)port);
        if (bm_http_eq_nocase(s, text)) return true;
        if (port == 80 && bm_http_eq_nocase(s, names[i])) return true;
    }
    return false;
}

bool bm_http_host_ok(const bm_http_request *req, uint16_t port)
{
    bm_http_str host;
    return bm_http_header(req, "Host", &host) == 1 && is_our_authority(host, port);
}

bool bm_http_origin_ok(const bm_http_request *req, uint16_t port)
{
    static const char scheme[] = "http://";
    const size_t n = sizeof scheme - 1;
    bm_http_str o;
    unsigned count = bm_http_header(req, "Origin", &o);
    if (count == 0) return true;
    if (count > 1 || o.len < n || memcmp(o.s, scheme, n) != 0) return false;
    return is_our_authority((bm_http_str){ o.s + n, o.len - n }, port);
}

/* ------------------------------------------------------------------------
 * Files
 * --------------------------------------------------------------------- */

bool bm_http_path_ok(bm_http_str path)
{
    if (path.len == 0 || path.s[0] != '/') return false;
    for (size_t i = 0; i < path.len; i++) {
        char c = path.s[i];
        if (c == '/') {
            /* what follows must be a segment, and not a hidden one */
            if (i + 1 == path.len || path.s[i + 1] == '/' || path.s[i + 1] == '.') return false;
        } else if (!is_alnum(c) && c != '.' && c != '_' && c != '-') {
            return false;
        }
    }
    return true;
}

const char *bm_http_content_type(const char *path)
{
    static const struct { const char *ext, *type; } types[] = {
        { ".html", "text/html; charset=utf-8" },
        { ".css", "text/css; charset=utf-8" },
        { ".js", "text/javascript; charset=utf-8" },
        { ".json", "application/json" },
        { ".svg", "image/svg+xml" },
        { ".png", "image/png" },
        { ".ico", "image/x-icon" },
        { ".woff2", "font/woff2" },
        { ".txt", "text/plain; charset=utf-8" },
    };
    const char *slash = strrchr(path, '/');
    const char *dot = strrchr(slash ? slash : path, '.');
    if (dot) {
        bm_http_str ext = { dot, strlen(dot) };
        for (size_t i = 0; i < sizeof types / sizeof types[0]; i++)
            if (bm_http_eq_nocase(ext, types[i].ext)) return types[i].type;
    }
    return "application/octet-stream";
}

const char *bm_http_reason(int status)
{
    switch (status) {
    case 101: return "Switching Protocols";
    case 200: return "OK";
    case 400: return "Bad Request";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 408: return "Request Timeout";
    case 426: return "Upgrade Required";
    case 431: return "Request Header Fields Too Large";
    case 500: return "Internal Server Error";
    case 503: return "Service Unavailable";
    case 505: return "HTTP Version Not Supported";
    default:  return "Error";
    }
}
