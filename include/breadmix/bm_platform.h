/*
 * bm_platform.h - everything BreadMix asks of the operating system, apart
 * from audio and MIDI devices (bm_audio_backend.h, bm_midi_backend.h).
 *
 * SHARED, FROZEN (phase 1).  Implementations:
 *   src/os/posix/platform_posix.c    Linux and macOS
 *   src/os/windows/...               later
 *
 * The portable code (everything outside src/os/) includes no OS header;
 * `make lint` checks that.  Threads, clocks, files and sockets go through
 * the functions below.
 *
 * Unless a comment says "RT-safe", a function may block or allocate and
 * must not be called on the realtime audio thread.
 */
#ifndef BREADMIX_BM_PLATFORM_H
#define BREADMIX_BM_PLATFORM_H

#include "bm_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------------
 * Process
 * --------------------------------------------------------------------- */

/* Once at start-up, before any thread exists (ignores SIGPIPE, ...). */
int bm_platform_init(void);

/*
 * Catches the "please exit" signals (SIGINT, SIGTERM; Ctrl-C events on
 * Windows) and turns them into a flag.
 */
void bm_platform_install_stop_handler(void);
/* True after a stop signal or bm_platform_request_stop().  RT-safe. */
bool bm_platform_stop_requested(void);
void bm_platform_request_stop(void);

/* Number of CPUs available to the process (at least 1). */
unsigned bm_cpu_count(void);

/*
 * Locks the process's memory into RAM so the audio thread never waits for a
 * page (mlockall).  Returns BM_ERR_UNSUPPORTED, and locks nothing, when the
 * OS limit on locked memory is not unlimited: a partial lock would make
 * later allocations fail.
 */
int bm_mem_lock_all(void);

/* ------------------------------------------------------------------------
 * Time
 * --------------------------------------------------------------------- */

/* Monotonic clock in nanoseconds; the zero point is arbitrary.  RT-safe. */
uint64_t bm_time_ns(void);

/* Sleeps for a duration / until a bm_time_ns() value (returns at once if it
 * has passed).  Never on the audio thread of a real device. */
void bm_sleep_ns(uint64_t ns);
void bm_sleep_until_ns(uint64_t deadline_ns);

/* Wall clock: milliseconds since 1970-01-01 UTC (for file metadata only;
 * never for audio timing). */
int64_t bm_wallclock_ms(void);

/* ------------------------------------------------------------------------
 * Threads
 * --------------------------------------------------------------------- */

typedef enum bm_thread_prio {
    BM_PRIO_NORMAL   = 0,
    BM_PRIO_HIGH     = 1,  /* disk and MIDI threads: above normal threads  */
    BM_PRIO_REALTIME = 2   /* audio threads: realtime scheduling class     */
} bm_thread_prio;

typedef struct bm_thread bm_thread;
typedef void (*bm_thread_fn)(void *arg);

/*
 * Starts a thread running fn(arg).  `name` (up to 15 characters shown) is
 * for debuggers and `top -H`.  The priority is a request: when the OS
 * refuses (no realtime permission) the thread still runs, at the best
 * priority it could get; see bm_thread_priority.  NULL when the thread
 * cannot be created.
 */
bm_thread *bm_thread_create(const char *name, bm_thread_prio prio,
                            bm_thread_fn fn, void *arg);

/* Waits for the thread to return and frees it.  NULL is allowed. */
void bm_thread_join(bm_thread *t);

/* The priority the thread actually got (valid once the thread has started
 * running; bm_thread_create waits for that). */
bm_thread_prio bm_thread_priority(bm_thread *t);

/*
 * For threads the OS creates (a CoreAudio callback): asks for a priority
 * for the calling thread and returns the one it got.
 */
bm_thread_prio bm_thread_set_self_priority(bm_thread_prio prio);

/*
 * What the calling thread has gone through since it started, as the OS
 * counts it.  For tests and diagnostics of the realtime thread, which must
 * never wait and never fault: a block that took long with `preempted`
 * moved on was the scheduler's doing, one with `waits` or `page_faults`
 * moved on was the code's.  BM_ERR_UNSUPPORTED where the OS does not count
 * per thread.
 */
typedef struct bm_thread_usage {
    uint64_t page_faults;   /* with and without a read from the disk */
    uint64_t page_reads;    /* those of them that had to read from the disk */
    uint64_t waits;         /* the thread gave the CPU up: a lock, a sleep, a read */
    uint64_t preempted;     /* the CPU was taken from it */
} bm_thread_usage;

int bm_thread_self_usage(bm_thread_usage *out);

/* Mutex.  Not recursive.  Never taken on the realtime audio thread. */
typedef struct bm_mutex bm_mutex;
bm_mutex *bm_mutex_create(void);
void bm_mutex_destroy(bm_mutex *m);
void bm_mutex_lock(bm_mutex *m);
void bm_mutex_unlock(bm_mutex *m);

/* Condition variable, used with a bm_mutex. */
typedef struct bm_cond bm_cond;
bm_cond *bm_cond_create(void);
void bm_cond_destroy(bm_cond *c);
void bm_cond_wait(bm_cond *c, bm_mutex *m);
/* Returns false when the timeout passed without a signal. */
bool bm_cond_wait_ms(bm_cond *c, bm_mutex *m, uint32_t timeout_ms);
void bm_cond_signal(bm_cond *c);
void bm_cond_broadcast(bm_cond *c);

/* ------------------------------------------------------------------------
 * Files
 *
 * Paths are UTF-8 with '/' separators (the Windows layer converts).  All
 * functions return BM_OK or a bm_err; disk full is BM_ERR_NO_SPACE.
 * --------------------------------------------------------------------- */

enum {
    BM_FILE_READ   = 1u << 0,
    BM_FILE_WRITE  = 1u << 1,
    BM_FILE_CREATE = 1u << 2,   /* create if missing */
    BM_FILE_TRUNC  = 1u << 3,   /* empty it if it exists */
    BM_FILE_EXCL   = 1u << 4,   /* with CREATE: fail (BM_ERR_EXISTS) if it exists */
    BM_FILE_APPEND = 1u << 5,   /* every write goes to the end */
    BM_FILE_REGULAR = 1u << 6   /* open only a regular file, without following the final symlink */
};

enum { BM_SEEK_SET = 0, BM_SEEK_CUR = 1, BM_SEEK_END = 2 };

typedef struct bm_file bm_file;

int bm_file_open(bm_file **out, const char *path, unsigned flags);
void bm_file_close(bm_file *f);   /* NULL is allowed */

/* Reads up to n bytes at the file position.  Returns the count (less than n
 * only at the end of the file, 0 at the end) or a negative bm_err. */
int64_t bm_file_read(bm_file *f, void *buf, size_t n);
/* Writes all n bytes at the file position, or fails. */
int bm_file_write(bm_file *f, const void *buf, size_t n);

/* The same at an absolute offset, without moving the file position (the
 * recorder rewrites headers this way while it appends data). */
int64_t bm_file_pread(bm_file *f, void *buf, size_t n, uint64_t offset);
int bm_file_pwrite(bm_file *f, const void *buf, size_t n, uint64_t offset);

/* Returns the new position or a negative bm_err. */
int64_t bm_file_seek(bm_file *f, int64_t offset, int whence);
/* Size in bytes or a negative bm_err. */
int64_t bm_file_size(bm_file *f);
/* Cuts the file to `size` bytes, or extends it with zero bytes (as a hole
 * where the file system has them: no data is written). */
int bm_file_truncate(bm_file *f, uint64_t size);
/* Returns when the file's data is on the disk (fdatasync). */
int bm_file_sync(bm_file *f);

typedef struct bm_fs_info {
    bool     is_dir;
    bool     is_file;    /* a regular file: not a pipe, a socket, a device */
    uint64_t size;       /* bytes; 0 for directories */
    int64_t  mtime_ms;   /* modification time, ms since 1970 UTC */
} bm_fs_info;

/* BM_ERR_NOT_FOUND when the path does not exist. */
int bm_fs_stat(const char *path, bm_fs_info *out);
/* Like stat, but a symlink itself is neither a regular file nor a directory. */
int bm_fs_lstat(const char *path, bm_fs_info *out);
/* Resolves an existing path to its canonical absolute path. */
int bm_fs_realpath(const char *path, char *out, size_t len);
/* Makes one new directory; fails if any entry already has this name. */
int bm_fs_mkdir(const char *path);
/* Creates the directory and its missing parents.  OK if it exists. */
int bm_fs_mkdir_p(const char *path);
/* Removes a file or an empty directory. */
int bm_fs_remove(const char *path);
/* Atomically replaces `to` with `from` (same file system). */
int bm_fs_rename(const char *from, const char *to);
/* Makes created / renamed / removed entries of a directory durable. */
int bm_fs_sync_dir(const char *dir);
/* Bytes an unprivileged process can still write on the path's volume. */
int bm_fs_free_bytes(const char *path, uint64_t *out);

/* Called for each entry except "." and ".."; return false to stop. */
typedef bool (*bm_fs_list_fn)(void *user, const char *name, bool is_dir);
/* Lists a directory, in no particular order. */
int bm_fs_list(const char *dir, bm_fs_list_fn fn, void *user);

/* The user's home directory, without a trailing slash. */
int bm_fs_home(char *buf, size_t buflen);

/*
 * Shared libraries that are used when they are there (the MP3 encoder,
 * src/export/): never a build dependency.  bm_dl_open tries the names in
 * order, the way the OS's loader finds them (bare names: its search path),
 * and returns NULL when none loads.  bm_dl_sym: NULL when the symbol is
 * missing.  Not for the realtime thread.
 */
typedef struct bm_dl bm_dl;
bm_dl *bm_dl_open(const char *const *names, size_t n);
void *bm_dl_sym(bm_dl *lib, const char *symbol);
void bm_dl_close(bm_dl *lib);   /* NULL is allowed */

/*
 * Fault injection, for tests of the code that must survive a full or
 * failing disk (the recorder, the recovery pass).  While a hook is set it
 * is asked before every operation below that changes the disk, on the
 * thread that makes the call:
 *
 *   it returns BM_OK      the operation is carried out as usual;
 *   it returns a bm_err   the operation fails with that error and does
 *                         nothing, except that a BM_FS_OP_WRITE first
 *                         writes the leading bytes the hook allowed (a
 *                         disk that fills up in the middle of a write).
 *
 * BM_FS_OP_FREE_BYTES is asked after the real call: `size` holds the true
 * answer and the hook may replace it (a small disk without having one).
 * The hook may also sleep (a slow disk).  It must not call the file
 * functions itself.
 */
typedef enum bm_fs_op {
    BM_FS_OP_OPEN = 0,     /* bm_file_open with BM_FILE_WRITE or _CREATE     */
    BM_FS_OP_WRITE,        /* bm_file_write, bm_file_pwrite                  */
    BM_FS_OP_TRUNCATE,     /* bm_file_truncate; `offset` = the new size      */
    BM_FS_OP_SYNC,         /* bm_file_sync                                   */
    BM_FS_OP_MKDIR,        /* bm_fs_mkdir_p                                  */
    BM_FS_OP_REMOVE,       /* bm_fs_remove                                   */
    BM_FS_OP_RENAME,       /* bm_fs_rename; `path` = the old name            */
    BM_FS_OP_SYNC_DIR,     /* bm_fs_sync_dir                                 */
    BM_FS_OP_FREE_BYTES,   /* bm_fs_free_bytes                               */
    BM_FS_OP_READ          /* bm_file_read, bm_file_pread: read hook only    */
} bm_fs_op;

typedef struct bm_fs_fault {
    bm_fs_op    op;
    const char *path;      /* the file or directory the call is about        */
    uint64_t    offset;    /* WRITE: where (UINT64_MAX = at the file         */
                           /* position); TRUNCATE: the new size              */
    uint64_t    size;      /* WRITE: bytes asked for.  A hook that fails the */
                           /* call may lower it to the bytes that are still  */
                           /* written; left alone, none are.                 */
                           /* FREE_BYTES: see above                          */
} bm_fs_fault;

typedef int (*bm_fs_fault_fn)(void *user, bm_fs_fault *fault);

/* Sets the hook (NULL removes it).  Only while no other thread is inside a
 * file function: before the threads under test start, after they ended. */
void bm_fs_set_fault_hook(bm_fs_fault_fn fn, void *user);

/*
 * The same for reading, as a hook of its own so that the hooks of the
 * writing tests never see a read: while it is set it is asked before every
 * bm_file_read and bm_file_pread with BM_FS_OP_READ (`offset` as for a
 * write, `size` = the bytes asked for).  It may sleep (a slow disk) and may
 * fail the call with a bm_err (a failing disk); nothing is read then.  The
 * same rule for when it may be set.
 */
void bm_fs_set_read_hook(bm_fs_fault_fn fn, void *user);

/* ------------------------------------------------------------------------
 * Sockets (TCP over IPv4, for the HTTP / WebSocket server)
 *
 * Every socket is non-blocking.  bm_socket_poll is the only place a server
 * thread waits.
 * --------------------------------------------------------------------- */

typedef struct bm_socket bm_socket;

/* Listens on ip:port (ip as dotted decimal, "127.0.0.1").  Port 0 lets the
 * OS choose one (tests); bm_tcp_port tells which. */
int bm_tcp_listen(bm_socket **out, const char *ip, uint16_t port);
uint16_t bm_tcp_port(bm_socket *listener);

/* This machine's name. */
int bm_net_hostname(char *buf, size_t buflen);

/* The IPv4 addresses other machines may reach this one by (interfaces that
 * are up, without loopback), as dotted decimal.  Returns how many, <= max. */
int bm_net_addresses(char (*out)[16], int max);

/* Takes one waiting connection; BM_ERR_WOULD_BLOCK when there is none. */
int bm_tcp_accept(bm_socket *listener, bm_socket **out);

/* Connects (waiting up to timeout_ms).  For tests and tools. */
int bm_tcp_connect(bm_socket **out, const char *ip, uint16_t port,
                   uint32_t timeout_ms);

/*
 * Returns the number of bytes received / sent (1..n; a send may take fewer
 * than n), or BM_ERR_WOULD_BLOCK, or BM_ERR_CLOSED when the peer has closed
 * or reset the connection, or another negative bm_err.  Never returns 0
 * unless n is 0.
 */
int64_t bm_socket_recv(bm_socket *s, void *buf, size_t n);
int64_t bm_socket_send(bm_socket *s, const void *buf, size_t n);

/*
 * Ends the sending direction: the peer reads what was sent, then the end.
 * Receiving goes on.  A server that closes right after an answer while
 * input is still unread would make the OS reset the connection, and the
 * peer may never see the answer; so: shut down, read to the end, close.
 */
int bm_socket_shutdown_write(bm_socket *s);

/*
 * Limits how much the OS queues for sending on this connection (roughly;
 * the OS may round).  With a small queue "no room to send" comes soon after
 * the peer stops reading, instead of after megabytes of old data.
 */
int bm_socket_set_send_buffer(bm_socket *s, uint32_t bytes);

void bm_socket_close(bm_socket *s);   /* NULL is allowed */

enum {
    BM_POLL_READ  = 1u << 0,   /* data to read, or a connection to accept */
    BM_POLL_WRITE = 1u << 1,   /* room to send */
    BM_POLL_ERROR = 1u << 2    /* (result only) error or hang-up */
};

#define BM_POLL_MAX 64

typedef struct bm_poll_item {
    bm_socket *sock;
    uint8_t    want;   /* BM_POLL_READ | BM_POLL_WRITE */
    uint8_t    got;    /* filled in by bm_socket_poll */
} bm_poll_item;

/*
 * Waits up to timeout_ms (0 = just look, negative = forever) for any of the
 * n sockets (n <= BM_POLL_MAX).  Returns how many have a non-zero `got`,
 * 0 on timeout, or a negative bm_err.
 */
int bm_socket_poll(bm_poll_item *items, uint32_t n, int timeout_ms);

#ifdef __cplusplus
}
#endif

#endif /* BREADMIX_BM_PLATFORM_H */
