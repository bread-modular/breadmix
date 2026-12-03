/*
 * bm_server.h - the HTTP + WebSocket server for the web UI.
 *
 * OWNER: phase (d).  Implementation in src/server/ (HTTP parsing, WebSocket
 * framing, SHA-1, base64: all ours), tests in tests/test_http*.c,
 * test_ws*.c, test_sha1*.c, test_base64*.c, test_server*.c.  Phase 1 ships
 * a stub.
 *
 * The signatures marked GLUE are called by src/daemon/main.c and must keep
 * their shape; anything else may be added.
 *
 * What it serves is fixed by docs/PROTOCOL.md.  Everything that changes
 * state goes through bm_app (bm_app.h): commands become bm_app_* calls,
 * bm_app's events become broadcasts, meter snapshots become binary frames.
 * Besides bm_app it uses only the read-only listings bm_session_list and
 * bm_session_list_takes, bm_json, bm_err_code, the platform layer, and file
 * reads under the web root and the open session's directory
 * (docs/ARCHITECTURE.md, section 15).  One thread, non-blocking sockets,
 * bm_socket_poll.
 */
#ifndef BREADMIX_BM_SERVER_H
#define BREADMIX_BM_SERVER_H

#include "bm_types.h"

#ifdef __cplusplus
extern "C" {
#endif

struct bm_app;

typedef struct bm_server bm_server;

typedef struct bm_server_config {
    struct bm_app *app;
    const char    *bind_ip;     /* NULL = "127.0.0.1"; nothing else in v1 */
    uint16_t       port;        /* 0 = let the OS choose (tests) */
    const char    *web_root;    /* directory with index.html; NULL = "web" */
} bm_server_config;

/* GLUE.  NULL when out of memory or the configuration is invalid. */
bm_server *bm_server_create(const bm_server_config *cfg);

/* GLUE.  Binds the port (BM_ERR_BUSY if taken) and starts the server
 * thread. */
int bm_server_start(bm_server *s);

/* GLUE.  The port it listens on (after start). */
uint16_t bm_server_port(bm_server *s);

/* GLUE.  Closes every connection and joins the thread.  NULL and "not
 * started" are allowed. */
void bm_server_stop(bm_server *s);

/* GLUE.  Implies stop.  NULL is allowed. */
void bm_server_destroy(bm_server *s);

#ifdef __cplusplus
}
#endif

#endif /* BREADMIX_BM_SERVER_H */
