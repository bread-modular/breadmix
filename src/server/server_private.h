/*
 * server_private.h - what the files of src/server/ share:
 *
 *   server.c     life cycle, the thread's loop, events -> broadcasts,
 *                meters, status, timers
 *   conn.c       one connection: output queue, reading, HTTP routes, the
 *                upgrade, WebSocket events
 *   commands.c   client -> server messages -> bm_app calls
 *   messages.c   server -> client messages
 *   arrange_routes.c   the arrangement view (PROTOCOL.md 9)
 *   export_routes.c    exports: commands, downloads, `exports` (PROTOCOL.md 10)
 *   dirs.c       the folders of the disk, for the page's folder picker
 *
 * Everything here runs on the server thread.
 */
#ifndef BM_SERVER_PRIVATE_H
#define BM_SERVER_PRIVATE_H

#include "breadmix/bm_app.h"
#include "breadmix/bm_json.h"
#include "breadmix/bm_platform.h"
#include "breadmix/bm_server.h"
#include "http.h"
#include "meter_frame.h"
#include "ws.h"

#include <stdatomic.h>

#define BM_PROTO            1
#define BM_WS_MAX_CLIENTS   BM_INSERT_METER_WATCHES
#define BM_WS_MAX_MESSAGE   (64u * 1024u)
#define BM_MAX_CONNS        40             /* of them at most 8 WebSockets */
#define BM_OUT_MAX          (2u * 1024u * 1024u)   /* queued for one client */
#define BM_OUT_PAUSE        (256u * 1024u) /* above this, read no commands */
#define BM_PUMP_EVERY       64u            /* commands; bm_app holds 512 events */
#define BM_SEND_BUFFER      (128u * 1024u) /* of the OS, per connection */
#define BM_LINGER_MS        1000u          /* for a peer to take the last words */
#define BM_FILE_CHUNK       (64u * 1024u)

/* In the `client` number of bm_app_set_param: the value was clamped, so the
 * sender is to hear of it like everyone else. */
#define BM_CLIENT_CLAMPED   0x80000000u

/* ---- output queue -------------------------------------------------------- */

/* What a waiting message is about.  A newer message with the same topic
 * makes an older one that has not been started superfluous. */
typedef enum bm_topic_type {
    BM_TOPIC_NONE = 0,    /* never replaced: answers, notices, HTTP */
    BM_TOPIC_STATE, BM_TOPIC_PARAM, BM_TOPIC_TRANSPORT, BM_TOPIC_MIDI, BM_TOPIC_DEVICES,
    BM_TOPIC_STATUS, BM_TOPIC_TAKES, BM_TOPIC_PONG, BM_TOPIC_PING, BM_TOPIC_METERS,
    BM_TOPIC_INSERT_METER,
    BM_TOPIC_ARRANGE, BM_TOPIC_TAKE_MIX, BM_TOPIC_TAKE_PARAM, BM_TOPIC_SESSION_HISTORY,
    BM_TOPIC_EXPORTS
} bm_topic_type;

typedef struct bm_topic {
    uint8_t  type;
    uint8_t  kind, param;         /* BM_TOPIC_PARAM, BM_TOPIC_TAKE_PARAM */
    uint32_t strip_id, bus_id;
} bm_topic;

typedef struct bm_out_msg {
    struct bm_out_msg *next;
    bm_topic topic;
    size_t   len, off;            /* off > 0: partly sent */
    uint8_t  data[];
} bm_out_msg;

/* ---- connections ---------------------------------------------------------- */

typedef enum bm_conn_mode {
    BM_CONN_REQUEST,     /* HTTP, the request is not complete */
    BM_CONN_WAIT,        /* HTTP, another thread is working out the answer */
    BM_CONN_RESPOND,     /* HTTP, sending the answer */
    BM_CONN_WS,
    BM_CONN_LINGER       /* all is said; waiting for the peer to close */
} bm_conn_mode;

typedef struct bm_conn {
    bm_socket   *sock;
    bm_conn_mode mode;
    bool         dead;            /* close it at the end of this round */
    bool         finishing;       /* close once the queue is sent; read nothing
                                   * that matters any more */
    bool         greeted;         /* WebSocket: got its first messages */
    uint32_t     id;              /* `client` of hello */
    uint32_t     meter_watch;      /* 1-based RT watch index; 0 = no subscription */
    uint32_t     meter_seq;
    bm_insert_meter_request meter_req;
    bool         meter_inactive_sent;
    uint64_t     opened_ns, last_rx_ns, last_ping_ns, deadline_ns;
    uint64_t     blocked_ns;      /* since when the peer takes nothing; 0 = it does */

    char        *in;              /* HTTP: BM_HTTP_MAX_HEAD bytes */
    size_t       in_len;
    bm_ws_rx     rx;

    bm_out_msg  *out_head, *out_tail;
    size_t       out_bytes;
    bm_file     *file;            /* HTTP: the body still to be sent */
    uint64_t     file_left;
    uint64_t     tag;             /* BM_CONN_WAIT: of the query */
} bm_conn;

struct bm_server {
    bm_server_config cfg;
    char        web_root[BM_PATH_LEN];
    char        bind_ip[16];
    char        lan_name[256];    /* this machine's name; "" if not known */
    const char *lan;              /* lan_name, or NULL: only this machine (http.h) */
    bm_app     *app;
    bm_socket  *listener;
    uint16_t    port;
    bm_thread  *thread;
    atomic_bool stop;

    bm_conn    *conns[BM_MAX_CONNS];
    uint32_t    n_conns;
    uint32_t    next_id;
    uint64_t    now_ns;
    uint64_t    accept_after_ns;  /* pause after an accept that failed */
    uint64_t    awake_ns;         /* when this thread last came back from its wait */

    bm_json_out *json;            /* the message being written */
    bm_model    *model;           /* scratch: the last copy taken */
    bm_take_values *take;         /* the same */
    bm_lane        *lanes;        /* the same: BM_LANES_MAX muted lanes */
    char         backend[16];

    /* what the clients were last told */
    char             *state_text;       /* the last broadcast `state`; NULL if  */
                                        /* a `param` has gone out after it      */
    bm_transport_info transport;
    bool              transport_sent;
    bool              transport_due;    /* say it with the next state */
    bool              clamp_seen;       /* see cmd_param */
    unsigned          since_pump;       /* commands carried out */

    /* meters */
    bm_meter_layout   layout;
    bm_meter_snapshot meters;
    bool              meters_waiting;
    uint64_t          meters_due_ns;
    bool              insert_watches_used;

    /* status */
    uint64_t status_due_ns, status_check_ns;
    uint64_t status_counters;
    float    load_peak;

    /* names of the open devices, for `state`: looked up when the set of
     * open devices changes */
    char     dev_ids[BM_MAX_DEVICES][BM_ID_LEN];
    char     dev_names[BM_MAX_DEVICES][BM_NAME_LEN];
    uint32_t dev_count;

    struct bm_arrange_hook *arrange;   /* arrange_routes.c */
    struct bm_export_hook  *export;    /* export_routes.c */
};

/* ---- conn.c ---------------------------------------------------------------- */

bm_conn *bm_conn_create(bm_socket *sock, uint64_t now_ns);
void bm_conn_destroy(bm_conn *c);

/* BM_POLL_* the connection is waiting for. */
uint8_t bm_conn_wants(const bm_conn *c);
/* Reads and handles what came in. */
void bm_conn_read(bm_server *s, bm_conn *c);
/* Sends what the socket takes. */
void bm_conn_flush(bm_server *s, bm_conn *c);
/* Timeouts. */
void bm_conn_tick(bm_server *s, bm_conn *c);

/* Queue one WebSocket frame. */
void bm_conn_send_ws(bm_server *s, bm_conn *c, int opcode, bm_topic topic, const void *data,
                     size_t len);
/* Queue the message just written to s->json. */
void bm_conn_send_json(bm_server *s, bm_conn *c, bm_topic topic);
/* Say goodbye with a status and close once that is sent. */
void bm_conn_close_ws(bm_server *s, bm_conn *c, uint16_t status, const char *reason);
/* Takes back a meter frame of which nothing was sent. */
void bm_conn_drop_unsent_meters(bm_conn *c, bm_topic_type kind);

/* For routes outside conn.c: ends the request with an error or with these
 * bytes (copied). */
void bm_conn_respond_error(bm_conn *c, int status);
void bm_conn_respond_bytes(bm_conn *c, int status, const char *type, const void *body, size_t len);
/* A regular file, sent from the disk BM_FILE_CHUNK at a time (404 if it is
 * not one).  `extra`: more header lines, each ending in "\r\n", or NULL. */
void bm_conn_respond_file(bm_conn *c, const char *path, const char *type, const char *extra);

/* ---- arrange_routes.c: the arrangement view's routes and message (PROTOCOL.md 9) --- */

bool bm_server_arrange_create(bm_server *s);   /* false: no arrangement view, the rest works */
void bm_server_arrange_destroy(bm_server *s);
/* The session, the takes or the transport changed. */
void bm_server_arrange_changed(bm_server *s);
/* True if the path was one of ours (and is answered, or being worked on). */
bool bm_server_arrange_route(bm_server *s, bm_conn *c, const bm_http_request *req);
/* The client of a waiting request has gone. */
void bm_server_arrange_cancel(bm_server *s, const bm_conn *c);
/* Once a round: tells the pages of changes, sends finished answers. */
void bm_server_arrange_tick(bm_server *s);

/* ---- export_routes.c: exports (PROTOCOL.md 10) ------------------------------- */

struct bm_export;
/* What export.start asked for, its members checked for type (commands.c). */
typedef struct bm_export_start {
    uint32_t    take;
    uint8_t     what;             /* bm_export_what */
    bool        with_master;
    uint32_t    track_id;
    bool        has_from, has_to;
    bm_frames_t from, to;
    uint8_t     format;           /* bm_export_format */
    uint8_t     bits;
    uint16_t    kbps;
} bm_export_start;

bool bm_server_export_create(bm_server *s, const struct bm_export_source *source);
void bm_server_export_destroy(bm_server *s);
struct bm_export *bm_server_exporter(bm_server *s);              /* NULL without */
/* Checks the request against the open session and queues it: BM_OK and
 * the export's id, or a bm_err and why in English. */
int bm_server_export_start(bm_server *s, const bm_export_start *in, uint32_t *id, char *why,
                           size_t why_len);
/* True if the path was one of ours (and is answered). */
bool bm_server_export_route(bm_server *s, bm_conn *c, const bm_http_request *req);
/* The session changed. */
void bm_server_export_changed(bm_server *s);
/* Once a round: tells the pages of changes. */
void bm_server_export_tick(bm_server *s);

/* ---- server.c --------------------------------------------------------------- */

/* Turns everything bm_app reports into broadcasts. */
void bm_server_pump(bm_server *s);
/* The message in s->json to every client (except one; NULL = none). */
void bm_server_broadcast(bm_server *s, bm_topic topic, const bm_conn *except);
uint32_t bm_server_ws_count(const bm_server *s);
/* `state` to every client, also when it is the same as the last one: for
 * changes that bm_app reports with no event (inserts).  Pump first. */
void bm_server_broadcast_state(bm_server *s);

/* ---- messages.c: each writes one whole message to s->json ------------------- */

void bm_msg_hello(bm_server *s, const bm_conn *c);
void bm_msg_insert_meter(bm_server *s, const bm_conn *c, const bm_insert_meter_stream *stream,
                         const bm_dynamics_meter *m);
void bm_msg_session_history(bm_server *s);
void bm_msg_state(bm_server *s);        /* reads the model, sets the layout */
void bm_msg_param(bm_server *s, uint8_t kind, uint32_t strip_id, uint8_t param, uint32_t bus_id,
                  float value, uint8_t origin);
void bm_msg_transport(bm_server *s, const bm_transport_info *t);
void bm_msg_take_mix(bm_server *s);
void bm_msg_take_param(bm_server *s, const bm_take_value *v);
void bm_msg_midi(bm_server *s);
void bm_msg_devices(bm_server *s);
void bm_msg_status(bm_server *s, const bm_status *st);
void bm_msg_sessions(bm_server *s);
void bm_msg_takes(bm_server *s);
void bm_msg_notice(bm_server *s, uint8_t level, const char *text);
void bm_msg_version(bm_server *s);

/* bm_app_get_status, keeping the highest load between two `status`
 * messages however often it is asked in between. */
void bm_server_get_status(bm_server *s, bm_status *st);

/* ---- dirs.c ------------------------------------------------------------------ */

typedef struct bm_dir_entry {
    char name[256];
    bool session;      /* it holds a session.json */
} bm_dir_entry;

typedef struct bm_dirs {
    char          path[BM_PATH_LEN];   /* absolute, without "." and ".." */
    bm_dir_entry *e;                   /* by name */
    size_t        n;
    bool          more;                /* there were more than were listed */
} bm_dirs;

/* `path` absolute, written without "//", "." and ".." (by the text alone,
 * as a page walks up and down).  BM_ERR_INVALID when it is not. */
int bm_dirs_normalise(const char *path, char *out, size_t outlen);
/* The visible folders in `path`.  BM_ERR_NOT_FOUND, BM_ERR_INVALID (not a
 * folder, a relative path), BM_ERR_ACCESS; bm_dirs_free afterwards. */
int bm_dirs_read(const char *path, bm_dirs *d);
void bm_dirs_free(bm_dirs *d);
/* messages.c: the `dirs` message of a listing. */
void bm_msg_dirs(bm_server *s, const bm_dirs *d);

/* ---- commands.c -------------------------------------------------------------- */

void bm_server_command(bm_server *s, bm_conn *c, const char *text, size_t len);
/* hello, state, transport, take_mix, midi, devices, status */
void bm_server_greet(bm_server *s, bm_conn *c);

#endif /* BM_SERVER_PRIVATE_H */
