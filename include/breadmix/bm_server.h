/*
 * bm_server.h - the HTTP + WebSocket server for the web UI.
 *
 * OWNER: phase (d).  Implementation in src/server/ (HTTP parsing, WebSocket
 * framing, SHA-1, base64: all ours), tests in tests/test_http*.c,
 * test_ws*.c, test_sha1*.c, test_base64*.c, test_server*.c and
 * tests/os/posix/test_breadmixd.c (the whole daemon, end to end).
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
 *
 * While it runs it is the ONE consumer of bm_app_poll and
 * bm_app_read_meters: nobody else may call them.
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
    const char    *bind_ip;     /* NULL = "127.0.0.1": this machine only.  "0.0.0.0"
                                 * or an address of this machine: open to the
                                 * network, WITHOUT a password */
    uint16_t       port;        /* 0 = let the OS choose (tests) */
    const char    *web_root;    /* directory with index.html; NULL = "web" */

    /* Timeouts in milliseconds; 0 = the value of docs/PROTOCOL.md (given
     * here).  Tests shorten them. */
    uint32_t       ping_ms;     /* 10000: a WebSocket ping every so often */
    uint32_t       silence_ms;  /* 30000: drop a client not heard from, or */
                                /* one that takes nothing of what is sent  */
    uint32_t       request_ms;  /* 10000: to send a whole HTTP request */

    /* Exports (PROTOCOL.md 10): the LAME library for MP3; NULL = look in
     * the usual places, "" = no MP3. */
    const char    *mp3_lib;
    /* Tests: where exports get their audio; NULL = the offline renderer. */
    const struct bm_export_source *export_source;
} bm_server_config;

/* GLUE.  NULL when out of memory or the configuration is invalid. */
bm_server *bm_server_create(const bm_server_config *cfg);

/* GLUE.  Binds the port (BM_ERR_BUSY if taken, BM_ERR_INVALID if bind_ip is
 * not an address, BM_ERR_NOT_FOUND if not one of this machine) and starts
 * the server thread.  BM_ERR_STATE if it is running. */
int bm_server_start(bm_server *s);

/* GLUE.  The port it listens on (after start). */
uint16_t bm_server_port(bm_server *s);

/* Any thread.  Bytes of memory the arrangement view holds for its indexes
 * of the automation logs: the one part of the daemon's memory that grows
 * with what is recorded (an entry per lane that moves in every 512 records
 * of a log; nothing until a page asks for the view).  For a status line and
 * for tests. */
size_t bm_server_arrange_index_bytes(bm_server *s);

/* GLUE.  Closes every connection and joins the thread (it may finish a
 * command that is being carried out first).  NULL and "not started" are
 * allowed. */
void bm_server_stop(bm_server *s);

/* GLUE.  Implies stop.  NULL is allowed. */
void bm_server_destroy(bm_server *s);

#ifdef __cplusplus
}
#endif

#endif /* BREADMIX_BM_SERVER_H */
