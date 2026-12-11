/*
 * test_breadmixd.c - the whole daemon from outside: starts breadmixd with
 * the dummy backend on a free port and talks HTTP and WebSocket to it.
 *
 * The binary is the one built next to this test (build/breadmixd for
 * build/tests/os/posix/test_breadmixd), or $BM_DAEMON.
 *
 * Modules of other phases may still be stubs.  Commands that need them are
 * sent all the same; "not_implemented" is then as good as success, and what
 * a success entails is checked when there is one.
 */
#define _DEFAULT_SOURCE

#include "bm_test.h"
#include "bm_test_util.h"
#include "bm_test_ws.h"

#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

static char g_daemon[1024];

typedef struct daemon_proc {
    pid_t    pid;
    uint16_t port;
    char     dir[512];       /* everything of this run */
    char     web[600], sessions[600], log[600];
} daemon_proc;

static bool write_file(const char *dir, const char *name, const void *data, size_t n)
{
    char path[1024];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    bm_file *f = NULL;
    if (bm_file_open(&f, path, BM_FILE_WRITE | BM_FILE_CREATE | BM_FILE_TRUNC) != BM_OK) return false;
    int rc = bm_file_write(f, data, n);
    bm_file_close(f);
    return rc == BM_OK;
}

/* Starts the daemon; web NULL = a directory of our own with a few files. */
static bool start(daemon_proc *d, const char *web, const char *tracks)
{
    memset(d, 0, sizeof *d);
    bm_platform_init();
    if (!bm_test_tmpdir(d->dir, sizeof d->dir, "daemon")) return false;
    snprintf(d->web, sizeof d->web, "%s/web", d->dir);
    snprintf(d->sessions, sizeof d->sessions, "%s/sessions", d->dir);
    snprintf(d->log, sizeof d->log, "%s/log", d->dir);
    if (bm_fs_mkdir_p(d->web) != BM_OK) return false;
    write_file(d->web, "index.html", "<!doctype html><title>t</title>", 31);

    d->pid = fork();
    if (d->pid < 0) return false;
    if (d->pid == 0) {
        int fd = open(d->log, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        dup2(fd, 1);
        dup2(fd, 2);
        close(fd);
        execl(g_daemon, g_daemon, "--backend", "dummy", "--port", "0", "--tracks", tracks,
              "--web", web ? web : d->web, "--sessions", d->sessions, (char *)NULL);
        _exit(127);
    }
    for (int i = 0; i < 1000; i++) {   /* up to 10 s: sanitizer builds are slow */
        char *text = NULL;
        unsigned port = 0;
        if (bm_fs_read_all(d->log, &text, NULL, 1 << 20) == BM_OK) {
            const char *at = strstr(text, "http://localhost:");
            if (at && strchr(at, '\n')) port = (unsigned)atoi(at + 17);
        }
        free(text);
        if (port) {
            d->port = (uint16_t)port;
            return true;
        }
        if (waitpid(d->pid, NULL, WNOHANG) == d->pid) {
            d->pid = 0;
            break;
        }
        usleep(10000);
    }
    fprintf(stderr, "    %s did not start\n", g_daemon);
    return false;
}

/* Ends it with SIGTERM; the exit status must be 0 (a sanitizer report or a
 * leak gives another one). */
static void stop(daemon_proc *d)
{
    if (d->pid > 0) {
        int status = -1;
        kill(d->pid, SIGTERM);
        for (int i = 0; i < 1000 && waitpid(d->pid, &status, WNOHANG) == 0; i++) usleep(10000);
        if (!WIFEXITED(status)) {
            kill(d->pid, SIGKILL);
            waitpid(d->pid, NULL, 0);
        }
        bool ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
        BM_CHECK(ok);
        char *text = NULL;
        if (!ok && bm_fs_read_all(d->log, &text, NULL, 1 << 20) == BM_OK)
            fprintf(stderr, "---- the daemon's output:\n%s----\n", text);
        free(text);
    }
    bm_test_rmtree(d->dir);
}

static bool one_of(const char *got, const char *list)
{
    char want[40], all[200];
    snprintf(want, sizeof want, ",%s,", got);
    snprintf(all, sizeof all, ",%s,", list);
    return strstr(all, want) != NULL;
}

/* Sends a command and compares the result ("ack" or an error code). */
#define EXPECT(ws, body, results)                                              \
    do {                                                                       \
        const char *got_ = tc_result((ws), (body));                            \
        bm_test_checks_++;                                                     \
        if (!one_of(got_, (results))) BM_FAIL_("%s: %s, want %s", (body), got_, (results)); \
    } while (0)

/* ---- HTTP ------------------------------------------------------------------ */

BM_TEST(static_files)
{
    daemon_proc d;
    BM_REQUIRE(start(&d, NULL, "2"));
    static const struct { const char *name, *type; } files[] = {
        { "app.js", "text/javascript; charset=utf-8" }, { "style.css", "text/css; charset=utf-8" },
        { "data.json", "application/json" }, { "icon.svg", "image/svg+xml" },
        { "a-b_c.1.png", "image/png" }, { "favicon.ico", "image/x-icon" },
        { "font.woff2", "font/woff2" }, { "note.txt", "text/plain; charset=utf-8" },
        { "thing.bin", "application/octet-stream" }, { "noext", "application/octet-stream" },
    };
    for (size_t i = 0; i < BM_ARRAY_LEN(files); i++) {
        char target[64], line[100];
        write_file(d.web, files[i].name, files[i].name, strlen(files[i].name));
        snprintf(target, sizeof target, "/%s?v=%d", files[i].name, (int)i);
        tc_response r = tc_http(d.port, "GET", target, NULL);
        BM_CHECK_EQ_I(r.status, 200);
        BM_CHECK(r.body && strcmp(r.body, files[i].name) == 0);
        snprintf(line, sizeof line, "Content-Type: %s", files[i].type);
        BM_CHECK(tc_has_line(&r, line));
        BM_CHECK(tc_has_line(&r, "Cache-Control: no-cache"));
        BM_CHECK(tc_has_line(&r, "Connection: close") && r.closed);
        BM_CHECK(tc_has_line(&r, "X-Content-Type-Options: nosniff"));
        BM_CHECK(r.all && !strstr(r.all, "Access-Control"));
        tc_response_free(&r);
    }
    tc_response r = tc_http(d.port, "GET", "/", NULL);
    BM_CHECK(r.status == 200 && r.body && strstr(r.body, "<title>t</title>"));
    BM_CHECK(tc_has_line(&r, "Content-Type: text/html; charset=utf-8"));
    tc_response_free(&r);

    /* A large file and an empty one. */
    const size_t big = 5u * 1024u * 1024u + 17u;
    char *data = malloc(big);
    BM_REQUIRE(data);
    for (size_t i = 0; i < big; i++) data[i] = (char)(i * 31 + i / 4093);
    write_file(d.web, "big.bin", data, big);
    write_file(d.web, "empty.txt", "", 0);
    r = tc_http(d.port, "GET", "/big.bin", NULL);
    BM_CHECK(r.status == 200 && r.body_len == big && memcmp(r.body, data, big) == 0);
    tc_response_free(&r);
    free(data);
    r = tc_http(d.port, "GET", "/empty.txt", NULL);
    BM_CHECK(r.status == 200 && r.body_len == 0 && tc_has_line(&r, "Content-Length: 0"));
    tc_response_free(&r);

    /* Subdirectories are served, directories are not. */
    char sub[700];
    snprintf(sub, sizeof sub, "%s/js", d.web);
    bm_fs_mkdir_p(sub);
    write_file(sub, "x.js", "1", 1);
    BM_CHECK_EQ_I(tc_status(d.port, "GET", "/js/x.js", NULL), 200);
    BM_CHECK_EQ_I(tc_status(d.port, "GET", "/js", NULL), 404);
    BM_CHECK_EQ_I(tc_status(d.port, "GET", "/js/", NULL), 404);
    BM_CHECK_EQ_I(tc_status(d.port, "GET", "/missing.js", NULL), 404);
    stop(&d);
}

BM_TEST(nothing_outside_the_web_root)
{
    daemon_proc d;
    BM_REQUIRE(start(&d, NULL, "2"));
    write_file(d.dir, "secret.txt", "SECRET", 6);
    write_file(d.web, ".hidden", "SECRET", 6);
    char abs[700];
    snprintf(abs, sizeof abs, "/%s/secret.txt", d.dir);
    const char *const targets[] = {
        "/../secret.txt", "/..%2fsecret.txt", "/%2e%2e/secret.txt", "/%2e%2e%2fsecret.txt",
        "/x/../../secret.txt", "/./../secret.txt", "/..//secret.txt", "//../secret.txt",
        "/..\\secret.txt", "/....//secret.txt", "/.hidden", "/%2ehidden", "/secret.txt",
        "/..;/secret.txt", "/%c0%ae%c0%ae/secret.txt", "/index.html/../../secret.txt",
        "/api/takes/1/../../../../secret.txt", "/api/takes/../automation.mid", abs, abs + 1,
        "/?/../secret.txt/..",
    };
    for (size_t i = 0; i < BM_ARRAY_LEN(targets); i++) {
        tc_response r = tc_http(d.port, "GET", targets[i], NULL);
        bool root = !strncmp(targets[i], "/?", 2);
        bm_test_checks_++;
        if (r.status != (root ? 200 : 404) || !r.all || strstr(r.all, "SECRET"))
            BM_FAIL_("%s: status %d", targets[i], r.status);
        tc_response_free(&r);
    }
    stop(&d);
}

BM_TEST(refused_requests)
{
    daemon_proc d;
    BM_REQUIRE(start(&d, NULL, "2"));
    char req[400];
    static const char *const methods[] = { "POST", "PUT", "DELETE", "HEAD", "OPTIONS", "PATCH", "FOO" };
    for (size_t i = 0; i < BM_ARRAY_LEN(methods); i++) {
        tc_response r = tc_http(d.port, methods[i], "/api/state", NULL);
        BM_CHECK_EQ_I(r.status, 405);
        BM_CHECK(tc_has_line(&r, "Allow: GET"));
        if (!strcmp(methods[i], "HEAD")) BM_CHECK_EQ_U(r.body_len, 0);
        tc_response_free(&r);
    }
    /* The answer arrives although a body is under way. */
    size_t cap = 300000;
    char *post = malloc(cap);
    BM_REQUIRE(post);
    int n = snprintf(post, cap, "POST / HTTP/1.1\r\nHost: localhost:%u\r\nContent-Length: 200000\r\n\r\n",
                     (unsigned)d.port);
    memset(post + n, 'x', 200000);
    tc_response r = tc_http_raw(d.port, post, (size_t)n + 200000);
    BM_CHECK_EQ_I(r.status, 405);
    tc_response_free(&r);

    n = snprintf(post, cap, "GET / HTTP/1.1\r\nHost: localhost:%u\r\nX: ", (unsigned)d.port);
    memset(post + n, 'x', 100000);
    r = tc_http_raw(d.port, post, (size_t)n + 100000);
    BM_CHECK_EQ_I(r.status, 431);
    tc_response_free(&r);
    free(post);

    BM_CHECK_EQ_I(tc_status(d.port, "GET", "/", "Content-Length: 5\r\n"), 400);
    BM_CHECK_EQ_I(tc_status(d.port, "GET", "/", "Transfer-Encoding: chunked\r\n"), 400);
    BM_CHECK_EQ_I(tc_status(d.port, "GET", "/", "Content-Length: 0\r\n"), 200);
    BM_CHECK_EQ_I(tc_status(d.port, "GET", "/", "Bad Name: 1\r\n"), 400);
    BM_CHECK_EQ_I(tc_status(d.port, "GET", "/a b", NULL), 400);

    /* Host */
    static const char *const hosts[] = { "", "Host: evil.example\r\n", "Host: localhost\r\n",
                                         "Host: 127.0.0.1:1\r\n" };
    for (size_t i = 0; i < BM_ARRAY_LEN(hosts); i++) {
        n = snprintf(req, sizeof req, "GET /api/state HTTP/1.1\r\n%s\r\n", hosts[i]);
        r = tc_http_raw(d.port, req, (size_t)n);
        BM_CHECK_EQ_I(r.status, 403);
        BM_CHECK(r.all && !strstr(r.all, "tracks"));
        tc_response_free(&r);
    }
    n = snprintf(req, sizeof req, "GET / HTTP/3.0\r\nHost: localhost:%u\r\n\r\n", (unsigned)d.port);
    r = tc_http_raw(d.port, req, (size_t)n);
    BM_CHECK_EQ_I(r.status, 505);
    tc_response_free(&r);
    r = tc_http_raw(d.port, "\x16\x03\x01\x00\xa5\x01\x00\x00\xa1\x03\x03\r\n\r\n", 15);
    BM_CHECK_EQ_I(r.status, 400);   /* someone tried https */
    tc_response_free(&r);

    /* Upgrades that are none. */
#define KEY "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
#define UP  "Upgrade: websocket\r\nConnection: Upgrade\r\n"
    BM_CHECK_EQ_I(tc_status(d.port, "GET", "/ws", NULL), 426);
    BM_CHECK_EQ_I(tc_status(d.port, "GET", "/ws", UP KEY), 426);
    BM_CHECK_EQ_I(tc_status(d.port, "GET", "/ws", UP KEY "Sec-WebSocket-Version: 8\r\n"), 426);
    BM_CHECK_EQ_I(tc_status(d.port, "GET", "/ws", UP "Sec-WebSocket-Version: 13\r\n"), 400);
    BM_CHECK_EQ_I(tc_status(d.port, "GET", "/ws", UP "Sec-WebSocket-Version: 13\r\n"
                                                  "Sec-WebSocket-Key: short\r\n"), 400);
    BM_CHECK_EQ_I(tc_status(d.port, "GET", "/ws", UP KEY "Sec-WebSocket-Version: 13\r\n"
                                                  "Origin: http://evil.example\r\n"), 403);
#undef KEY
#undef UP
    stop(&d);
}

BM_TEST(api_routes)
{
    daemon_proc d;
    BM_REQUIRE(start(&d, NULL, "3"));
    tc_response r = tc_http(d.port, "GET", "/api/version", NULL);
    bm_json *v = r.body ? bm_json_parse(r.body, r.body_len, NULL, 0) : NULL;
    BM_CHECK(tc_has_line(&r, "Content-Type: application/json"));
    BM_CHECK_STR(tc_str(v, "name"), "breadmix");
    BM_CHECK_STR(tc_str(v, "version"), BM_VERSION_STRING);
    BM_CHECK_NEAR(tc_num(v, "proto"), 1, 0);
    bm_json_free(v);
    tc_response_free(&r);

    r = tc_http(d.port, "GET", "/api/state", NULL);
    v = r.body ? bm_json_parse(r.body, r.body_len, NULL, 0) : NULL;
    BM_CHECK_STR(tc_op(v), "state");
    BM_CHECK_EQ_U(bm_json_len(tc_path(v, "tracks")), 3);
    BM_CHECK_EQ_U(bm_json_len(tc_path(v, "tracks.0.sends")), 2);
    BM_CHECK_STR(tc_str(v, "engine.backend"), "dummy");
    BM_CHECK(bm_json_bool(tc_path(v, "engine.running"), false));
    BM_CHECK_STR(tc_str(v, "engine.inputs.0.device"), "dummy:0");
    BM_CHECK_NEAR(tc_num(v, "engine.inputs.0.channels"), 3, 0);
    BM_CHECK_NEAR(tc_num(v, "engine.outputs"), 2, 0);
    BM_CHECK_STR(tc_str(v, "engine.clock_master"), "dummy:0");
    BM_CHECK_NEAR(tc_num(v, "master.outputs.0.right"), 1, 0);
    BM_CHECK(!bm_json_bool(tc_path(v, "session.open"), true));
    bm_json_free(v);
    tc_response_free(&r);

    r = tc_http(d.port, "GET", "/api/status", NULL);
    v = r.body ? bm_json_parse(r.body, r.body_len, NULL, 0) : NULL;
    BM_CHECK_STR(tc_op(v), "status");
    BM_CHECK(tc_num(v, "engine.frames") >= 0);
    BM_CHECK_NEAR(tc_num(v, "engine.sample_rate"), 48000, 0);
    BM_CHECK_STR(tc_str(v, "devices.0.id"), "dummy:0");
    BM_CHECK(bm_json_bool(tc_path(v, "devices.0.present"), false));
    BM_CHECK_NEAR(tc_num(v, "rec.armed_channels"), 3, 0);
    BM_CHECK(tc_path(v, "rec.error") && bm_json_typeof(tc_path(v, "rec.error")) == BM_JSON_NULL);
    BM_CHECK(bm_json_typeof(tc_path(v, "disk.seconds_left")) == BM_JSON_NULL);
    BM_CHECK_NEAR(tc_num(v, "queues.commands_dropped"), 0, 0);
    bm_json_free(v);
    tc_response_free(&r);

    BM_CHECK_EQ_I(tc_status(d.port, "GET", "/api/nothing", NULL), 404);
    BM_CHECK_EQ_I(tc_status(d.port, "GET", "/api/", NULL), 404);
    BM_CHECK_EQ_I(tc_status(d.port, "GET", "/api/takes/1/automation.mid", NULL), 404);

    /* With a session: the export of take 4, and only that. */
    tc_ws *w = tc_client(d.port);
    BM_REQUIRE(w);
    EXPECT(w, "{\"op\":\"session.new\",\"name\":\"midi\"", "ack");
    char take[700];
    snprintf(take, sizeof take, "%s/midi/takes/0004", d.sessions);
    BM_CHECK_EQ_I(bm_fs_mkdir_p(take), BM_OK);
    write_file(take, "automation.mid", "MThd\0\0", 6);
    r = tc_http(d.port, "GET", "/api/takes/4/automation.mid", NULL);
    BM_CHECK(r.status == 200 && r.body_len == 6 && memcmp(r.body, "MThd\0\0", 6) == 0);
    BM_CHECK(tc_has_line(&r, "Content-Type: audio/midi"));
    BM_CHECK(r.all && strstr(r.all, "\r\nContent-Disposition: attachment"));
    tc_response_free(&r);
    static const char *const no[] = { "5", "0", "0004", "-4", "4x", "", "99999999999999999999", "%34" };
    for (size_t i = 0; i < BM_ARRAY_LEN(no); i++) {
        char target[100];
        snprintf(target, sizeof target, "/api/takes/%s/automation.mid", no[i]);
        BM_CHECK_EQ_I(tc_status(d.port, "GET", target, NULL), 404);
    }
    tc_ws_free(w);
    stop(&d);
}

BM_TEST(the_page_in_the_repository)
{
    char *want = NULL;
    size_t len;
    if (bm_fs_read_all("web/index.html", &want, &len, 1 << 22) != BM_OK) {
        printf("   (no web/index.html here: skipped)\n");
        return;
    }
    daemon_proc d;
    if (start(&d, "web", "2")) {
        tc_response r = tc_http(d.port, "GET", "/", NULL);
        BM_CHECK(r.status == 200 && r.body_len == len && memcmp(r.body, want, len) == 0);
        tc_response_free(&r);
    } else {
        BM_CHECK(!"started");
    }
    free(want);
    stop(&d);
}

/* ---- commands ---------------------------------------------------------------- */

static double ask_id(tc_ws *w, const char *body)
{
    bm_json *v = tc_ask(w, body);
    double id = !strcmp(tc_op(v), "ack") ? tc_num(v, "id") : -1;
    bm_json_free(v);
    return id;
}

/* The whole `state`, freshly asked for. */
static bm_json *get_state(tc_ws *w)
{
    bm_json_free(tc_ask(w, "{\"op\":\"state.get\""));
    return tc_wait(w, "state", 3000);
}

BM_TEST(message_basics)
{
    daemon_proc d;
    BM_REQUIRE(start(&d, NULL, "2"));
    tc_ws *w = tc_ws_open(d.port, NULL);
    BM_REQUIRE(w && w->http_status == 101);
    bm_json *v = tc_next(w, 3000);
    BM_CHECK_STR(tc_op(v), "hello");
    BM_CHECK_NEAR(tc_num(v, "proto"), 1, 0);
    BM_CHECK(tc_num(v, "client") >= 1);
    BM_CHECK_NEAR(tc_num(v, "limits.tracks"), 64, 0);
    BM_CHECK_NEAR(tc_num(v, "limits.buses"), 8, 0);
    BM_CHECK_NEAR(tc_num(v, "limits.inserts"), BM_MAX_INSERTS, 0);
    BM_CHECK_NEAR(tc_num(v, "limits.gain_min_db"), -60, 0);
    BM_CHECK_NEAR(tc_num(v, "limits.gain_max_db"), 12, 0);
    BM_CHECK_NEAR(tc_num(v, "limits.fader_taper"), 2, 0);
    BM_CHECK_NEAR(tc_num(v, "limits.meter_hz"), 30, 0);
    BM_CHECK_NEAR(tc_num(v, "limits.meter_floor_db"), -120, 0);
    BM_CHECK_STR(tc_str(v, "sessions_root"), d.sessions);
    bm_json_free(v);
    static const char *const rest[] = { "state", "transport", "take_mix", "midi", "devices", "status" };
    for (size_t i = 0; i < BM_ARRAY_LEN(rest); i++) {
        v = tc_next(w, 3000);
        BM_CHECK_STR(tc_op(v), rest[i]);
        if (i == 1) {
            BM_CHECK_STR(tc_str(v, "state"), "stopped");
            BM_CHECK(tc_num(v, "frame") == 0 && tc_num(v, "take") == 0 && tc_num(v, "length") == 0);
            BM_CHECK(tc_num(v, "recording_take") == 0 && tc_num(v, "sample_rate") == 48000);
            BM_CHECK(bm_json_bool(tc_path(v, "automation"), false));
        } else if (i == 2) {
            BM_CHECK(tc_num(v, "take") == 0 && bm_json_len(tc_path(v, "values")) == 0);
        } else if (i == 3) {
            BM_CHECK(tc_path(v, "learn") && bm_json_typeof(tc_path(v, "learn")) == BM_JSON_NULL);
            BM_CHECK_EQ_U(bm_json_len(tc_path(v, "mappings")), 0);
        } else if (i == 4) {
            BM_CHECK_STR(tc_str(v, "audio.0.id"), "dummy:0");
            BM_CHECK_NEAR(tc_num(v, "audio.0.in"), 2, 0);
            BM_CHECK(bm_json_len(tc_path(v, "audio.0.rates")) > 0);
            BM_CHECK(bm_json_bool(tc_path(v, "audio.0.default"), false));
            BM_CHECK_STR(tc_str(v, "midi.0.id"), "dummy-midi:0");
        }
        bm_json_free(v);
    }

    /* seq comes back exactly; errors without seq carry null. */
    static const struct { const char *msg, *op, *seq, *code; } t[] = {
        { "{\"op\":\"ping\",\"t\":1,\"seq\":0}", "ack", "0", NULL },
        { "{\"op\":\"ping\",\"t\":1,\"seq\":-7}", "ack", "-7", NULL },
        { "{\"op\":\"ping\",\"t\":1,\"seq\":9007199254740993}", "ack", "9007199254740993", NULL },
        { "{\"op\":\"nope\",\"seq\":5}", "error", "5", "unknown_op" },
        { "{\"op\":\"nope\"}", "error", "null", "unknown_op" },
        { "{\"seq\":6}", "error", "6", "bad_request" },
        { "{\"op\":7,\"seq\":8}", "error", "8", "bad_request" },
        { "{\"op\":\"ping\",\"t\":1,\"seq\":\"x\"}", "error", "null", "bad_request" },
        { "{\"op\":\"ping\",\"t\":1,\"seq\":1.5}", "error", "null", "bad_request" },
        { "{\"op\":\"ping\",\"seq\":9}", "error", "9", "bad_request" },
        { "not json", "error", "null", "bad_request" }, { "", "error", "null", "bad_request" },
        { "[]", "error", "null", "bad_request" }, { "{\"op\":\"ping\"", "error", "null", "bad_request" },
        { "{\"op\":\"track.remove\",\"id\":99999}", "error", "null", "not_found" },
    };
    for (size_t i = 0; i < BM_ARRAY_LEN(t); i++) {
        char want[64];
        tc_ws_text(w, t[i].msg);
        do {
            bm_json_free(tc_next(w, 3000));
        } while (w->opcode == 1 && !strstr((char *)w->data, "\"op\":\"ack\"") &&
                 !strstr((char *)w->data, "\"op\":\"error\""));
        snprintf(want, sizeof want, "{\"op\":\"%s\",\"seq\":%s", t[i].op, t[i].seq);
        BM_CHECK(w->opcode == 1 && !strncmp((char *)w->data, want, strlen(want)));
        if (t[i].code) {
            v = bm_json_parse((char *)w->data, w->data_len, NULL, 0);
            BM_CHECK_STR(tc_str(v, "code"), t[i].code);
            BM_CHECK(strlen(tc_str(v, "msg")) > 3);
            bm_json_free(v);
        }
    }
    /* Success without seq is silent; ping answers with any JSON value. */
    tc_ws_text(w, "{\"op\":\"ping\",\"t\":{\"a\":[1.5,null,\"\\u00e9\"]},\"extra\":1}");
    v = tc_next(w, 3000);
    while (v && !strcmp(tc_op(v), "status")) { bm_json_free(v); v = tc_next(w, 3000); }
    BM_CHECK_STR((char *)w->data, "{\"op\":\"pong\",\"t\":{\"a\":[1.5,null,\"\xc3\xa9\"]}}");
    bm_json_free(v);
    BM_CHECK(!w->bad);
    tc_ws_free(w);
    stop(&d);
}

BM_TEST(parameters_and_strips)
{
    daemon_proc d;
    BM_REQUIRE(start(&d, NULL, "1"));
    tc_ws *w = tc_client(d.port), *other = tc_client(d.port);
    BM_REQUIRE(w && other);
    char m[300];

    double tr = ask_id(w, "{\"op\":\"track.add\",\"name\":\"Kick \\ud83e\\udd41\",\"channels\":2,"
                          "\"input\":{\"device\":\"dummy:0\",\"channel\":0}");
    double bus = ask_id(w, "{\"op\":\"bus.add\",\"name\":\"Verb\"");
    BM_REQUIRE(tr > 0 && bus > 0 && tr != bus);

    /* Every parameter of 4.3, seen by the other client. */
    static const struct { const char *t, *p, *v; double want; } ps[] = {
        { "track", "gain", "-6.5", -6.5 }, { "track", "pan", "-0.25", -0.25 },
        { "track", "mute", "1", 1 }, { "track", "mute", "false", 0 }, { "track", "solo", "true", 1 },
        { "track", "send", "-12.5", -12.5 }, { "track", "send_pre", "1", 1 },
        { "track", "to_master", "0", 0 }, { "track", "arm", "0", 0 },
        { "bus", "gain", "3", 3 }, { "bus", "pan", "1", 1 }, { "bus", "mute", "true", 1 },
        { "bus", "solo", "1", 1 }, { "master", "gain", "-1", -1 }, { "master", "mute", "1", 1 },
        { "master", "gain", "-1000", -60 },
    };
    for (size_t i = 0; i < BM_ARRAY_LEN(ps); i++) {
        const bool send = !strncmp(ps[i].p, "send", 4), master = ps[i].t[0] == 'm';
        char id[32] = "", b[32] = "";
        if (!master) snprintf(id, sizeof id, ",\"id\":%.0f", ps[i].t[0] == 't' ? tr : bus);
        if (send) snprintf(b, sizeof b, ",\"bus\":%.0f", bus);
        snprintf(m, sizeof m, "{\"op\":\"param\",\"t\":\"%s\"%s,\"p\":\"%s\"%s,\"v\":%s", ps[i].t, id,
                 ps[i].p, b, ps[i].v);
        EXPECT(w, m, "ack");
        bm_json *v = tc_wait(other, "param", 3000);
        BM_CHECK_STR(tc_str(v, "t"), ps[i].t);
        BM_CHECK_STR(tc_str(v, "p"), ps[i].p);
        BM_CHECK_NEAR(tc_num(v, "v"), ps[i].want, 1e-6);
        BM_CHECK((tc_path(v, "id") == NULL) == master);
        BM_CHECK((tc_path(v, "bus") == NULL) == !send);
        bm_json_free(v);
    }
#define TRACK(rest) (snprintf(m, sizeof m, "{\"op\":\"param\",\"t\":\"track\",\"id\":%.0f," rest, tr), m)
    EXPECT(w, "{\"op\":\"param\",\"t\":\"track\",\"id\":9999,\"p\":\"gain\",\"v\":0", "not_found");
    EXPECT(w, "{\"op\":\"param\",\"t\":\"track\",\"id\":-1,\"p\":\"gain\",\"v\":0", "not_found");
    EXPECT(w, "{\"op\":\"param\",\"t\":\"master\",\"p\":\"pan\",\"v\":0", "invalid");
    EXPECT(w, "{\"op\":\"param\",\"t\":\"master\",\"p\":\"send\",\"v\":0", "invalid");
    EXPECT(w, "{\"op\":\"param\",\"t\":\"desk\",\"id\":1,\"p\":\"pan\",\"v\":0", "invalid");
    EXPECT(w, "{\"op\":\"param\",\"t\":\"track\",\"p\":\"gain\",\"v\":0", "bad_request");
    EXPECT(w, TRACK("\"p\":\"volume\",\"v\":0"), "invalid");
    EXPECT(w, TRACK("\"p\":\"send\",\"bus\":9999,\"v\":0"), "not_found");
    EXPECT(w, TRACK("\"p\":\"send\",\"v\":0"), "bad_request");
    EXPECT(w, TRACK("\"p\":\"gain\""), "bad_request");
    EXPECT(w, TRACK("\"p\":\"gain\",\"v\":\"0\""), "bad_request");
    EXPECT(w, TRACK("\"p\":\"gain\",\"v\":true"), "bad_request");
    EXPECT(w, TRACK("\"p\":5,\"v\":0"), "bad_request");
    EXPECT(w, TRACK("\"p\":\"source\",\"v\":1"), "invalid");       /* follows the selected take */
#undef TRACK

    bm_json *s = get_state(w);
    BM_CHECK_STR(tc_str(s, "tracks.1.name"), "Kick \xf0\x9f\xa5\x81");
    BM_CHECK_NEAR(tc_num(s, "tracks.1.gain"), -6.5, 0);
    BM_CHECK(bm_json_bool(tc_path(s, "tracks.1.solo"), false));      /* booleans here */
    BM_CHECK(!bm_json_bool(tc_path(s, "tracks.1.arm"), true));
    BM_CHECK_STR(tc_str(s, "tracks.1.source"), "live");
    BM_CHECK_NEAR(tc_num(s, "tracks.1.sends.2.bus"), bus, 0);
    BM_CHECK_NEAR(tc_num(s, "tracks.1.sends.2.level"), -12.5, 0);
    BM_CHECK(bm_json_bool(tc_path(s, "tracks.1.sends.2.pre"), false));
    BM_CHECK_STR(tc_str(s, "buses.2.name"), "Verb");
    BM_CHECK_NEAR(tc_num(s, "master.gain"), -60, 0);
    double rev = tc_num(s, "rev");
    bm_json_free(s);

    /* track.set / move, bus.set: each brings a `state` with a new rev. */
    snprintf(m, sizeof m, "{\"op\":\"track.set\",\"id\":%.0f,\"name\":"
             "\"0123456789012345678901234567890123456789012345\xe2\x82\xac\",\"channels\":1,"
             "\"input\":{\"device\":\"\",\"channel\":0}", tr);
    EXPECT(w, m, "ack");
    s = tc_wait(w, "state", 3000);
    BM_CHECK_STR(tc_str(s, "tracks.1.name"), "0123456789012345678901234567890123456789012345");
    BM_CHECK_NEAR(tc_num(s, "tracks.1.channels"), 1, 0);
    BM_CHECK_STR(tc_str(s, "tracks.1.input.device"), "");
    BM_CHECK(tc_num(s, "rev") > rev);
    bm_json_free(s);
    snprintf(m, sizeof m, "{\"op\":\"track.move\",\"id\":%.0f,\"index\":0", tr);
    EXPECT(w, m, "ack");
    s = tc_wait(w, "state", 3000);
    BM_CHECK_NEAR(tc_num(s, "tracks.0.id"), tr, 0);
    bm_json_free(s);
    snprintf(m, sizeof m, "{\"op\":\"bus.set\",\"id\":%.0f,\"name\":\"Plate\"", bus);
    EXPECT(w, m, "ack");
    s = tc_wait(w, "state", 3000);
    BM_CHECK_STR(tc_str(s, "buses.2.name"), "Plate");
    bm_json_free(s);

    EXPECT(w, "{\"op\":\"track.add\",\"channels\":3", "invalid");
    EXPECT(w, "{\"op\":\"track.add\",\"channels\":\"2\"", "bad_request");
    EXPECT(w, "{\"op\":\"track.add\",\"name\":7", "bad_request");
    EXPECT(w, "{\"op\":\"track.add\",\"input\":null", "bad_request");
    EXPECT(w, "{\"op\":\"track.add\",\"input\":{\"channel\":0}", "bad_request");
    EXPECT(w, "{\"op\":\"track.set\",\"id\":9999,\"name\":\"x\"", "not_found");
    EXPECT(w, "{\"op\":\"track.set\"", "bad_request");
    EXPECT(w, "{\"op\":\"track.move\",\"id\":9999,\"index\":0", "not_found");
    snprintf(m, sizeof m, "{\"op\":\"track.move\",\"id\":%.0f,\"index\":64", tr);
    EXPECT(w, m, "invalid");
    EXPECT(w, "{\"op\":\"bus.set\",\"id\":1", "bad_request");
    EXPECT(w, "{\"op\":\"bus.set\",\"id\":1,\"name\":\"\"", "invalid");
    EXPECT(w, "{\"op\":\"bus.remove\",\"id\":9999", "not_found");

    snprintf(m, sizeof m, "{\"op\":\"track.remove\",\"id\":%.0f", tr);
    EXPECT(w, m, "ack");
    EXPECT(w, m, "not_found");
    snprintf(m, sizeof m, "{\"op\":\"bus.remove\",\"id\":%.0f", bus);
    EXPECT(w, m, "ack");

    /* The limits. */
    int added = 0;
    const char *last = "ack";
    while (added < 100 && !strcmp(last = tc_result(w, "{\"op\":\"track.add\""), "ack")) added++;
    BM_CHECK_STR(last, "full");
    BM_CHECK_EQ_I(added, 63);
    added = 0;
    while (added < 20 && !strcmp(last = tc_result(w, "{\"op\":\"bus.add\""), "ack")) added++;
    BM_CHECK_STR(last, "full");
    BM_CHECK_EQ_I(added, 6);
    BM_CHECK(!w->bad && !other->bad);
    tc_ws_free(w);
    tc_ws_free(other);
    stop(&d);
}

BM_TEST(engine_transport_midi)
{
    daemon_proc d;
    BM_REQUIRE(start(&d, NULL, "2"));
    tc_ws *w = tc_client(d.port);
    BM_REQUIRE(w);

    EXPECT(w, "{\"op\":\"devices.get\"", "ack");
    bm_json *v = tc_wait(w, "devices", 3000);
    BM_CHECK_STR(tc_str(v, "audio.0.id"), "dummy:0");
    bm_json_free(v);

    /* engine */
    EXPECT(w, "{\"op\":\"engine.start\"", "state");
    EXPECT(w, "{\"op\":\"engine.set\",\"block_frames\":512,\"bit_depth\":16,"
              "\"clock_master\":\"dummy:0\",\"devices\":[{\"device\":\"dummy:0\",\"in_channels\":2,\"out_channels\":0}]", "ack");
    v = tc_wait(w, "state", 5000);
    BM_CHECK(bm_json_bool(tc_path(v, "engine.running"), false));
    BM_CHECK_NEAR(tc_num(v, "engine.block_frames"), 512, 0);
    BM_CHECK_NEAR(tc_num(v, "engine.bit_depth"), 16, 0);
    BM_CHECK_NEAR(tc_num(v, "engine.sample_rate"), 48000, 0);   /* not given: kept */
    BM_CHECK_STR(tc_str(v, "engine.clock_master"), "dummy:0");
    BM_CHECK_STR(tc_str(v, "engine.active_clock_master"), "dummy:0");
    BM_CHECK_EQ_U(bm_json_len(tc_path(v, "engine.devices")), 1);
    bm_json_free(v);
    EXPECT(w, "{\"op\":\"engine.set\",\"bit_depth\":20", "invalid");
    EXPECT(w, "{\"op\":\"engine.set\",\"bit_depth\":\"24\"", "bad_request");
    EXPECT(w, "{\"op\":\"engine.set\",\"devices\":{}", "bad_request");
    EXPECT(w, "{\"op\":\"engine.set\",\"devices\":[{\"device\":\"dummy:0\"},{\"device\":\"dummy:0\"}]", "invalid");
    EXPECT(w, "{\"op\":\"engine.set\",\"clock_master\":\"nowhere:1\"", "invalid");
    EXPECT(w, "{\"op\":\"engine.set\",\"extra\":{}", "bad_request");
    v = get_state(w);   /* the old settings run on */
    BM_CHECK(bm_json_bool(tc_path(v, "engine.running"), false));
    BM_CHECK_STR(tc_str(v, "engine.clock_master"), "dummy:0");
    bm_json_free(v);
    EXPECT(w, "{\"op\":\"engine.stop\"", "ack");
    v = tc_wait(w, "state", 3000);
    BM_CHECK(!bm_json_bool(tc_path(v, "engine.running"), true));
    BM_CHECK_EQ_U(bm_json_len(tc_path(v, "engine.inputs")), 0);
    bm_json_free(v);
    EXPECT(w, "{\"op\":\"transport.record\"", "state");
    EXPECT(w, "{\"op\":\"transport.play\"", "state");
    EXPECT(w, "{\"op\":\"engine.start\"", "ack");

    /* transport, without a session */
    EXPECT(w, "{\"op\":\"transport.record\"", "state");
    EXPECT(w, "{\"op\":\"transport.play\"", "not_found");
    EXPECT(w, "{\"op\":\"transport.play\",\"from\":-1", "invalid");
    EXPECT(w, "{\"op\":\"transport.play\",\"from\":\"0\"", "bad_request");
    EXPECT(w, "{\"op\":\"transport.stop\"", "ack");
    EXPECT(w, "{\"op\":\"transport.seek\",\"frame\":0", "not_found");
    EXPECT(w, "{\"op\":\"transport.seek\"", "bad_request");
    EXPECT(w, "{\"op\":\"take.select\",\"take\":7", "not_found");
    EXPECT(w, "{\"op\":\"take.select\"", "bad_request");
    EXPECT(w, "{\"op\":\"transport.set\",\"automation\":false", "ack");
    v = tc_wait(w, "transport", 3000);
    BM_CHECK(!bm_json_bool(tc_path(v, "automation"), true));
    bm_json_free(v);
    EXPECT(w, "{\"op\":\"transport.set\",\"automation\":0", "bad_request");
    EXPECT(w, "{\"op\":\"takes.get\"", "ack");
    v = tc_wait(w, "takes", 3000);
    BM_CHECK(v && bm_json_len(tc_path(v, "takes")) == 0);
    bm_json_free(v);

    /* recording and playback, as far as they are there */
    EXPECT(w, "{\"op\":\"session.new\",\"name\":\"rec\"", "ack");
    const char *rec = tc_result(w, "{\"op\":\"transport.record\"");
    BM_CHECK(one_of(rec, "ack,not_implemented"));
    if (!strcmp(rec, "ack")) {
        v = tc_wait(w, "transport", 3000);
        BM_CHECK_STR(tc_str(v, "state"), "recording");
        bm_json_free(v);
        EXPECT(w, "{\"op\":\"track.add\"", "state");
        EXPECT(w, "{\"op\":\"track.move\",\"id\":3,\"index\":0", "state");
        EXPECT(w, "{\"op\":\"bus.set\",\"id\":1,\"name\":\"x\"", "state");
        EXPECT(w, "{\"op\":\"transport.play\"", "state");
        EXPECT(w, "{\"op\":\"session.clone\",\"name\":\"during recording\"", "state");
        EXPECT(w, "{\"op\":\"session.close\"", "state");
        EXPECT(w, "{\"op\":\"engine.set\",\"block_frames\":256", "state");
        usleep(300000);
        EXPECT(w, "{\"op\":\"transport.stop\"", "ack");
        v = tc_wait(w, "takes", 10000);
        BM_CHECK_EQ_U(bm_json_len(tc_path(v, "takes")), 1);
        bm_json_free(v);
        /* Clone the current edit without requiring an explicit save. History
         * stays with the open session and does not travel with the copy. */
        EXPECT(w, "{\"op\":\"param\",\"t\":\"master\",\"p\":\"gain\",\"v\":-5.5", "ack");
        EXPECT(w, "{\"op\":\"session.clone\",\"name\":\"Full copy\",\"include_takes\":true", "ack");
        v = tc_wait(w, "notice", 5000);
        BM_CHECK_STR(tc_str(v, "msg"), "Session cloned: Full copy");
        bm_json_free(v);
        v = get_state(w);
        BM_CHECK_STR(tc_str(v, "session.name"), "rec");
        BM_CHECK(bm_json_bool(tc_path(v, "session.undo"), false));
        bm_json_free(v);
        char clone[1500];
        snprintf(clone, sizeof clone, "{\"op\":\"session.open\",\"dir\":\"%s/Full copy\"", d.sessions);
        EXPECT(w, clone, "ack");
        v = tc_wait(w, "takes", 3000);
        BM_CHECK_EQ_U(bm_json_len(tc_path(v, "takes")), 1);
        bm_json_free(v);
        v = get_state(w);
        BM_CHECK_STR(tc_str(v, "session.name"), "Full copy");
        BM_CHECK_NEAR(tc_num(v, "master.gain"), -5.5, 0);
        BM_CHECK(!bm_json_bool(tc_path(v, "session.undo"), true));
        bm_json_free(v);
        char linked[1024], target[1024], failed[1024];
        snprintf(linked, sizeof linked, "%s/Full copy/takes/0001/track-9999.wav", d.sessions);
        snprintf(target, sizeof target, "%s/target.wav", d.dir);
        BM_REQUIRE(write_file(d.dir, "target.wav", "untouched", 9));
        BM_REQUIRE(symlink(target, linked) == 0);
        EXPECT(w, "{\"op\":\"session.clone\",\"name\":\"Linked copy\",\"include_takes\":true", "ack");
        v = tc_wait(w, "notice", 5000);
        BM_CHECK_STR(tc_str(v, "msg"),
                     "Could not clone session Linked copy: a take contains a link or an unexpected file type");
        bm_json_free(v);
        snprintf(failed, sizeof failed, "%s/Linked copy", d.sessions);
        BM_CHECK_EQ_I(bm_fs_stat(failed, NULL), BM_ERR_NOT_FOUND);
        char link_target[1024];
        const ssize_t len = readlink(linked, link_target, sizeof link_target - 1);
        BM_REQUIRE(len >= 0);
        link_target[len] = '\0';
        BM_CHECK_STR(link_target, target);
        char *text = NULL;
        size_t bytes = 0;
        BM_REQUIRE(bm_fs_read_all(target, &text, &bytes, 64) == BM_OK);
        BM_CHECK_STR(text, "untouched");
        free(text);
        BM_CHECK_EQ_I(unlink(linked), 0);
        const char *play = tc_result(w, "{\"op\":\"transport.play\",\"from\":0");
        BM_CHECK(one_of(play, "ack,not_found,not_implemented"));
        EXPECT(w, "{\"op\":\"transport.stop\"", "ack");
    } else {
        printf("   (recording is not implemented yet: its sequence was not tested)\n");
    }

    /* MIDI learn */
    const char *learn = tc_result(w, "{\"op\":\"midi.learn\",\"t\":\"master\",\"p\":\"gain\"");
    BM_CHECK(one_of(learn, "ack,not_implemented"));
    if (!strcmp(learn, "ack")) {
        v = tc_wait(w, "midi", 3000);
        BM_CHECK_STR(tc_str(v, "learn.t"), "master");
        BM_CHECK_STR(tc_str(v, "learn.p"), "gain");
        bm_json_free(v);
    }
    EXPECT(w, "{\"op\":\"midi.learn.cancel\"", "ack,not_implemented");
    EXPECT(w, "{\"op\":\"midi.learn\",\"t\":\"track\",\"id\":3,\"p\":\"arm\"", "invalid");
    EXPECT(w, "{\"op\":\"midi.learn\",\"t\":\"track\",\"id\":3,\"p\":\"source\"", "invalid");
    EXPECT(w, "{\"op\":\"midi.learn\",\"t\":\"track\",\"id\":9999,\"p\":\"gain\"", "not_found");
    EXPECT(w, "{\"op\":\"midi.learn\",\"t\":\"track\",\"id\":3,\"p\":\"send\"", "bad_request");
    EXPECT(w, "{\"op\":\"midi.unmap\",\"t\":\"master\",\"p\":\"gain\"", "not_found");
    BM_CHECK(!w->bad);
    tc_ws_free(w);
    stop(&d);
}

BM_TEST(sessions)
{
    daemon_proc d;
    BM_REQUIRE(start(&d, NULL, "2"));
    tc_ws *w = tc_client(d.port), *other = tc_client(d.port);
    BM_REQUIRE(w && other);
    char m[1500];

    EXPECT(w, "{\"op\":\"session.list\"", "ack");
    bm_json *v = tc_wait(w, "sessions", 3000);
    BM_CHECK_STR(tc_str(v, "root"), d.sessions);
    BM_CHECK_EQ_U(bm_json_len(tc_path(v, "sessions")), 0);
    bm_json_free(v);
    EXPECT(w, "{\"op\":\"session.clone\",\"name\":\"no source\"", "state");
    EXPECT(w, "{\"op\":\"session.clone\"", "bad_request");
    EXPECT(w, "{\"op\":\"session.clone\",\"name\":\"x\",\"include_takes\":1", "bad_request");
    EXPECT(w, "{\"op\":\"session.save\"", "state");
    EXPECT(w, "{\"op\":\"session.new\"", "bad_request");
    EXPECT(w, "{\"op\":\"session.new\",\"name\":\"a\",\"dir\":\"/tmp/b\"", "bad_request");
    EXPECT(w, "{\"op\":\"session.new\",\"name\":5", "bad_request");
    static const char *const bad[] = { "", ".", "..", "a/b", "/tmp/x", "../x", "a\\nb", "a\\u0000b" };
    for (size_t i = 0; i < BM_ARRAY_LEN(bad); i++) {
        snprintf(m, sizeof m, "{\"op\":\"session.new\",\"name\":\"%s\"", bad[i]);
        EXPECT(w, m, "invalid");
    }
    EXPECT(w, "{\"op\":\"session.new\",\"dir\":\"relative/x\"", "invalid");
    EXPECT(w, "{\"op\":\"session.new\",\"name\":\"x\",\"bit_depth\":17", "invalid");

    EXPECT(w, "{\"op\":\"session.new\",\"name\":\"Friday \\u00e9\",\"sample_rate\":44100,\"bit_depth\":16",
           "ack");
    v = tc_wait(other, "state", 5000);
    while (v && !bm_json_bool(tc_path(v, "session.open"), false)) {
        bm_json_free(v);
        v = tc_wait(other, "state", 5000);
    }
    BM_CHECK_STR(tc_str(v, "session.name"), "Friday \xc3\xa9");
    BM_CHECK_NEAR(tc_num(v, "engine.sample_rate"), 44100, 0);
    BM_CHECK_NEAR(tc_num(v, "engine.bit_depth"), 16, 0);
    BM_CHECK(bm_json_bool(tc_path(v, "engine.running"), false));
    char dir[700];
    bm_strlcpy(dir, tc_str(v, "session.dir"), sizeof dir);
    bm_json_free(v);
    v = tc_wait(other, "takes", 3000);
    BM_CHECK(v != NULL);
    bm_json_free(v);
    EXPECT(w, "{\"op\":\"session.new\",\"name\":\"Friday \\u00e9\"", "exists");

    /* Open the active session again: the change is saved before the reload
     * and all clients get the loaded state. */
    EXPECT(w, "{\"op\":\"param\",\"t\":\"master\",\"p\":\"gain\",\"v\":-7.7", "ack");
    EXPECT(w, "{\"op\":\"session.save\"", "ack");
    EXPECT(w, "{\"op\":\"param\",\"t\":\"master\",\"p\":\"gain\",\"v\":3", "ack");
    snprintf(m, sizeof m, "{\"op\":\"session.open\",\"dir\":\"%s\"", dir);
    EXPECT(w, m, "ack");
    static const char *const follow[] = { "state", "transport", "midi", "takes" };
    for (size_t i = 0; i < BM_ARRAY_LEN(follow); i++) {
        v = tc_wait(w, follow[i], 5000);
        BM_CHECK_STR(tc_op(v), follow[i]);
        bm_json_free(v);
    }
    v = get_state(other);
    BM_CHECK_NEAR(tc_num(v, "master.gain"), 3, 0);
    BM_CHECK_STR(tc_str(v, "session.dir"), dir);
    bm_json_free(v);

    /* Change, close, open: a session is saved when it is closed (PROTOCOL
     * 5.6), so it comes back as it was left; its strips go with it and the
     * default mixer is left: no tracks, two buses, the master at 0 dB. */
    EXPECT(w, "{\"op\":\"param\",\"t\":\"master\",\"p\":\"gain\",\"v\":-4", "ack");
    v = get_state(w);
    BM_CHECK_EQ_U(bm_json_len(tc_path(v, "tracks")), 2);
    bm_json_free(v);
    EXPECT(w, "{\"op\":\"session.close\"", "ack");
    EXPECT(w, "{\"op\":\"session.save\"", "state");
    v = get_state(w);
    BM_CHECK(!bm_json_bool(tc_path(v, "session.open"), true));
    BM_CHECK_NEAR(tc_num(v, "master.gain"), 0, 0);
    BM_CHECK_EQ_U(bm_json_len(tc_path(v, "tracks")), 0);
    BM_CHECK_EQ_U(bm_json_len(tc_path(v, "buses")), BM_DEFAULT_BUSES);
    BM_CHECK_NEAR(tc_num(v, "engine.sample_rate"), 44100, 0);   /* the audio settings stay */
    bm_json_free(v);
    EXPECT(w, "{\"op\":\"param\",\"t\":\"master\",\"p\":\"gain\",\"v\":-20", "ack");
    EXPECT(w, m, "ack");
    v = tc_wait(w, "takes", 5000);
    bm_json_free(v);
    v = get_state(other);
    BM_CHECK_NEAR(tc_num(v, "master.gain"), -4, 0);
    BM_CHECK_EQ_U(bm_json_len(tc_path(v, "tracks")), 2);          /* the session's strips are back */
    bm_json_free(v);
    EXPECT(w, "{\"op\":\"param\",\"t\":\"master\",\"p\":\"gain\",\"v\":-7.7", "ack");
    EXPECT(w, "{\"op\":\"session.save\"", "ack");

    EXPECT(w, "{\"op\":\"session.list\"", "ack");
    v = tc_wait(w, "sessions", 3000);
    BM_CHECK_EQ_U(bm_json_len(tc_path(v, "sessions")), 1);
    BM_CHECK_STR(tc_str(v, "sessions.0.name"), "Friday \xc3\xa9");
    BM_CHECK_STR(tc_str(v, "sessions.0.dir"), dir);
    BM_CHECK(tc_num(v, "sessions.0.mtime_ms") > 1.5e12);
    bm_json_free(v);

    EXPECT(w, "{\"op\":\"session.open\",\"dir\":\"relative\"", "invalid");
    EXPECT(w, "{\"op\":\"session.open\"", "bad_request");
    EXPECT(w, "{\"op\":\"session.open\",\"dir\":\"/nowhere/at/all\"", "not_found");
    write_file(dir, "session.json", "{\"format\":1,", 12);
    EXPECT(w, m, "format");
    write_file(dir, "session.json", "{\"format\":2}", 12);
    EXPECT(w, m, "format");
    v = get_state(w);   /* a failed open leaves everything as it was */
    BM_CHECK_NEAR(tc_num(v, "master.gain"), -7.7, 0);
    bm_json_free(v);
    BM_CHECK(!w->bad && !other->bad);
    tc_ws_free(w);
    tc_ws_free(other);
    stop(&d);
}

/* ---- rates, resources --------------------------------------------------------- */

BM_TEST(meters_and_status_rate)
{
    daemon_proc d;
    BM_REQUIRE(start(&d, NULL, "16"));
    tc_ws *w[3];
    for (int i = 0; i < 3; i++) {
        w[i] = tc_client(d.port);
        BM_REQUIRE(w[i]);
    }
    /* One of the three reads nothing at all meanwhile. */
    int status = 0;
    unsigned before = w[0]->meters;
    uint64_t t0 = tc_ms();
    while (tc_ms() - t0 < 3000) {
        for (int i = 0; i < 2; i++) {
            int left = (int)(3000 - (tc_ms() - t0));
            bm_json *v = left > 0 ? tc_next(w[i], left < 20 ? left : 20) : NULL;
            if (v && i == 0 && !strcmp(tc_op(v), "status")) status++;
            bm_json_free(v);
        }
    }
    double seconds = (double)(tc_ms() - t0) / 1000.0;
    double rate = (double)(w[0]->meters - before) / seconds;
    printf("   (%.1f meter frames a second)\n", rate);
    BM_CHECK(rate >= 26.0 && rate <= 31.5);
    BM_CHECK(status >= 2 && status <= 4);

    /* The content: 16 mono tracks with a signal, stopped, engine running. */
    BM_REQUIRE(tc_ws_meters(w[0], 1000));
    BM_CHECK_EQ_U(w[0]->data_len, 36 + 8 * 16 + 4 * 2);
    const uint8_t *f = w[0]->data;
    BM_CHECK(f[0] == 1 && f[1] == 1 && f[2] == 0 && f[3] == 0);
    BM_CHECK(f[8] == 16 && f[9] == 0 && f[10] == 2 && f[11] == 0);
    uint64_t engine_frame = 0;
    for (int i = 7; i >= 0; i--) engine_frame = engine_frame << 8 | f[16 + i];
    BM_CHECK(engine_frame > 48000);
    for (int i = 0; i < 16; i++) BM_CHECK(f[32 + 8 * i + 2] == 0x00 && f[32 + 8 * i + 3] == 0x80);
    BM_CHECK(!w[0]->bad && !w[1]->bad);
    for (int i = 0; i < 3; i++) tc_ws_free(w[i]);
    stop(&d);
}

/* Open descriptors and resident memory (KiB) of the daemon; Linux only. */
static bool usage_of(pid_t pid, int *fds, long *rss_kib)
{
#if defined(__linux__)
    char path[64];
    snprintf(path, sizeof path, "/proc/%d/fd", (int)pid);
    DIR *dir = opendir(path);
    if (!dir) return false;
    *fds = 0;
    while (readdir(dir)) ++*fds;
    closedir(dir);
    snprintf(path, sizeof path, "/proc/%d/statm", (int)pid);
    FILE *f = fopen(path, "r");
    long total = 0, resident = 0;
    if (!f) return false;
    int n = fscanf(f, "%ld %ld", &total, &resident);
    fclose(f);
    *rss_kib = resident * (sysconf(_SC_PAGESIZE) / 1024);
    return n == 2;
#else
    (void)pid;
    *fds = 0;
    *rss_kib = 0;
    return false;
#endif
}

static void one_cycle(uint16_t port, int i)
{
    tc_ws *w = tc_ws_open(port, NULL);
    BM_CHECK(w && w->http_status == 101);
    if (w && w->http_status == 101) {
        if (i % 3 != 0) BM_CHECK(tc_greeting(w));
        if (i % 3 == 1) {
            tc_ws_text(w, "{\"op\":\"state.get\",\"seq\":1}");
            tc_ws_frame(w, 0x88, "\x03\xe8", 2);      /* a proper goodbye */
            while (tc_ws_recv(w, 1000, false) == 1) {}
        }
    }
    tc_ws_free(w);
    if (i % 4 == 0) BM_CHECK_EQ_I(tc_status(port, "GET", "/", NULL), 200);
}

BM_TEST(hundreds_of_connections_leave_nothing_behind)
{
    daemon_proc d;
    BM_REQUIRE(start(&d, NULL, "8"));
    int fds0 = 0, fds1 = 0;
    long rss0 = 0, rss1 = 0;
    for (int i = 0; i < 100; i++) one_cycle(d.port, i);       /* warm up */
    usleep(1500000);
    const bool known = usage_of(d.pid, &fds0, &rss0);
    for (int i = 0; i < 500; i++) one_cycle(d.port, i);
    usleep(1500000);
    usage_of(d.pid, &fds1, &rss1);
    if (known) {
        printf("   (descriptors %d -> %d, memory %ld -> %ld KiB)\n", fds0, fds1, rss0, rss1);
        BM_CHECK_EQ_I(fds1, fds0);
#if !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
        BM_CHECK(rss1 - rss0 < 1024);   /* the sanitizers keep freed memory */
#endif
    }
    tc_ws *w = tc_client(d.port);
    BM_CHECK(w != NULL);
    tc_ws_free(w);
    stop(&d);
}

BM_TEST(interactive_no_cards_and_engine_default)
{
    daemon_proc d;
    BM_REQUIRE(start(&d, NULL, "0"));
    tc_ws *w = tc_client(d.port);
    BM_REQUIRE(w);

    /* Fresh daemon with no project: engine is running and no audio cards are selected. */
    bm_json *v = get_state(w);
    BM_CHECK(!bm_json_bool(tc_path(v, "session.open"), true));
    BM_CHECK(bm_json_bool(tc_path(v, "engine.running"), false));
    BM_CHECK_STR(tc_str(v, "engine.clock_master"), "");
    BM_CHECK_EQ_U(bm_json_len(tc_path(v, "engine.devices")), 0);
    BM_CHECK_EQ_U(bm_json_len(tc_path(v, "engine.inputs")), 0);
    BM_CHECK_NEAR(tc_num(v, "engine.outputs"), 0, 0);
    bm_json_free(v);

    /* Adding an extra input card without a clock master is rejected in legacy form. */
    EXPECT(w, "{\"op\":\"engine.set\",\"extra\":[{\"device\":\"dummy:0\"}]", "invalid");

    /* Selecting an audio card makes it available immediately while running. */
    EXPECT(w, "{\"op\":\"engine.set\",\"devices\":[{\"device\":\"dummy:0\",\"in_channels\":0,\"out_channels\":0}],\"clock_master\":\"dummy:0\"", "ack");
    v = tc_wait(w, "state", 5000);
    BM_CHECK(bm_json_bool(tc_path(v, "engine.running"), false));
    BM_CHECK_STR(tc_str(v, "engine.clock_master"), "dummy:0");
    BM_CHECK_EQ_U(bm_json_len(tc_path(v, "engine.devices")), 1);
    BM_CHECK_EQ_U(bm_json_len(tc_path(v, "engine.inputs")), 1);
    bm_json_free(v);

    /* Save a session with dummy:0, then close: closing clears selected cards
     * while keeping the engine in the running state. */
    EXPECT(w, "{\"op\":\"session.new\",\"name\":\"DefaultOn\"", "ack");
    v = tc_wait(w, "state", 5000);
    char dir[700];
    bm_strlcpy(dir, tc_str(v, "session.dir"), sizeof dir);
    bm_json_free(v);

    EXPECT(w, "{\"op\":\"session.close\"", "ack");
    v = get_state(w);
    BM_CHECK(!bm_json_bool(tc_path(v, "session.open"), true));
    BM_CHECK(bm_json_bool(tc_path(v, "engine.running"), false));
    BM_CHECK_STR(tc_str(v, "engine.clock_master"), "");
    BM_CHECK_EQ_U(bm_json_len(tc_path(v, "engine.devices")), 0);
    BM_CHECK_EQ_U(bm_json_len(tc_path(v, "engine.inputs")), 0);
    bm_json_free(v);

    /* Stop engine explicitly, then open the saved session: opening enables
     * the engine by default so the configured audio is active right away. */
    EXPECT(w, "{\"op\":\"engine.stop\"", "ack");
    v = tc_wait(w, "state", 3000);
    BM_CHECK(!bm_json_bool(tc_path(v, "engine.running"), true));
    bm_json_free(v);

    char msg[800];
    snprintf(msg, sizeof msg, "{\"op\":\"session.open\",\"dir\":\"%s\"", dir);
    EXPECT(w, msg, "ack");
    v = get_state(w);
    BM_CHECK(bm_json_bool(tc_path(v, "session.open"), false));
    BM_CHECK(bm_json_bool(tc_path(v, "engine.running"), false));
    BM_CHECK_STR(tc_str(v, "engine.clock_master"), "dummy:0");
    BM_CHECK_EQ_U(bm_json_len(tc_path(v, "engine.devices")), 1);
    BM_CHECK_EQ_U(bm_json_len(tc_path(v, "engine.inputs")), 1);
    bm_json_free(v);

    tc_ws_free(w);
    stop(&d);
}

BM_TEST(goodbye_on_exit)
{
    daemon_proc d;
    BM_REQUIRE(start(&d, NULL, "2"));
    tc_ws *w = tc_client(d.port);
    BM_REQUIRE(w);
    kill(d.pid, SIGTERM);
    int op;
    while ((op = tc_ws_recv(w, 3000, false)) == 1) {}
    BM_CHECK_EQ_I(op, 8);
    BM_CHECK(w->data_len >= 2 && ((unsigned)w->data[0] << 8 | w->data[1]) == 1001);
    tc_ws_free(w);
    stop(&d);
}

int main(int argc, char **argv)
{
    static const bm_test_case cases[] = {
        BM_CASE(static_files), BM_CASE(nothing_outside_the_web_root), BM_CASE(refused_requests),
        BM_CASE(api_routes), BM_CASE(the_page_in_the_repository), BM_CASE(message_basics),
        BM_CASE(parameters_and_strips), BM_CASE(engine_transport_midi), BM_CASE(sessions),
        BM_CASE(interactive_no_cards_and_engine_default),
        BM_CASE(meters_and_status_rate), BM_CASE(hundreds_of_connections_leave_nothing_behind),
        BM_CASE(goodbye_on_exit),
    };
    const char *env = getenv("BM_DAEMON");
    if (env && *env) {
        bm_strlcpy(g_daemon, env, sizeof g_daemon);
    } else {
        /* build/tests/os/posix/test_breadmixd -> build/breadmixd */
        bm_strlcpy(g_daemon, argv[0], sizeof g_daemon - 12);
        for (int i = 0; i < 4; i++) {
            char *slash = strrchr(g_daemon, '/');
            if (slash) *slash = '\0';
        }
        strcat(g_daemon, "/breadmixd");
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    return bm_test_run("breadmixd", cases, BM_ARRAY_LEN(cases), argc, argv);
}
