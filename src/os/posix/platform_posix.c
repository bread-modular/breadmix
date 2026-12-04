/*
 * platform_posix.c - bm_platform.h for Linux and macOS.
 *
 * This file and its neighbours under src/os/ are the only places that may
 * include OS headers.
 */
#if defined(__linux__)
#define _GNU_SOURCE
#elif defined(__APPLE__)
#define _DARWIN_C_SOURCE
#else
#define _POSIX_C_SOURCE 200809L
#endif
#define _FILE_OFFSET_BITS 64

#include "breadmix/bm_platform.h"
#include "breadmix/bm_util.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

static int map_errno(int e)
{
    switch (e) {
    case 0:            return BM_OK;
    case ENOENT:
    case EADDRNOTAVAIL:
    case ENOTDIR:      return BM_ERR_NOT_FOUND;
    case EEXIST:
    case ENOTEMPTY:    return BM_ERR_EXISTS;
    case ENOSPC:
#ifdef EDQUOT
    case EDQUOT:
#endif
                       return BM_ERR_NO_SPACE;
    case EACCES:
    case EPERM:
    case EROFS:        return BM_ERR_ACCESS;
    case EBUSY:
    case EADDRINUSE:   return BM_ERR_BUSY;
    case ENOMEM:       return BM_ERR_NOMEM;
    case EINVAL:       return BM_ERR_INVALID;
    case EAGAIN:
#if defined(EWOULDBLOCK) && EWOULDBLOCK != EAGAIN
    case EWOULDBLOCK:
#endif
                       return BM_ERR_WOULD_BLOCK;
    case EPIPE:
    case ECONNRESET:
    case ECONNABORTED:
    case ENOTCONN:     return BM_ERR_CLOSED;
    case ECONNREFUSED: return BM_ERR_NOT_FOUND;
    case ETIMEDOUT:    return BM_ERR_TIMEOUT;
    default:           return BM_ERR_IO;
    }
}

/* ------------------------------------------------------------------------
 * Process
 * --------------------------------------------------------------------- */

static volatile sig_atomic_t g_stop;

static void on_stop_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

int bm_platform_init(void)
{
    /* A browser tab that goes away must not kill the daemon. */
    signal(SIGPIPE, SIG_IGN);
    /* As many open files as the system lets this process have: a take is a
     * file per track, read and written at once by several threads, and a
     * session is many takes.  (The usual soft limit is 1024.) */
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur < rl.rlim_max) {
        rl.rlim_cur = rl.rlim_max;
        (void)setrlimit(RLIMIT_NOFILE, &rl);
    }
    return BM_OK;
}

void bm_platform_install_stop_handler(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_stop_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
}

bool bm_platform_stop_requested(void)
{
    return g_stop != 0;
}

void bm_platform_request_stop(void)
{
    g_stop = 1;
}

unsigned bm_cpu_count(void)
{
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n < 1 ? 1u : (unsigned)n;
}

int bm_mem_lock_all(void)
{
    struct rlimit rl;
    if (getrlimit(RLIMIT_MEMLOCK, &rl) != 0) return BM_ERR_UNSUPPORTED;
    /* With a finite limit MCL_FUTURE turns every later allocation beyond it
     * into a failure.  Not locking is the safer of the two.  Whether the
     * limit holds for this process is asked of the kernel and not guessed
     * from the user id: "root" in a user namespace or in a container has
     * the id and not the privilege. */
    if (rl.rlim_cur != RLIM_INFINITY) {
        const size_t page = (size_t)sysconf(_SC_PAGESIZE);
        if (rl.rlim_cur > ((rlim_t)1 << 30)) return BM_ERR_UNSUPPORTED;
        const size_t n = (size_t)rl.rlim_cur + page;
        void *probe = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (probe == MAP_FAILED) return BM_ERR_UNSUPPORTED;
        const bool over_the_limit = mlock(probe, n) == 0;
        munmap(probe, n);
        if (!over_the_limit) return BM_ERR_UNSUPPORTED;
    }
    if (mlockall(MCL_CURRENT | MCL_FUTURE) != 0) {
        int e = errno;
        return e == ENOSYS || e == ENOTSUP ? BM_ERR_UNSUPPORTED : map_errno(e);
    }
    return BM_OK;
}

/* ------------------------------------------------------------------------
 * Time
 * --------------------------------------------------------------------- */

uint64_t bm_time_ns(void)
{
#if defined(__APPLE__)
    /* Darwin's CLOCK_MONOTONIC ticks in microseconds, which can miss an
     * entire mixer block. RAW has finer resolution and still counts sleep. */
    return clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#endif
}

void bm_sleep_ns(uint64_t ns)
{
    struct timespec ts;
    ts.tv_sec = (time_t)(ns / 1000000000ull);
    ts.tv_nsec = (long)(ns % 1000000000ull);
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
    }
}

void bm_sleep_until_ns(uint64_t deadline_ns)
{
#if defined(__linux__)
    struct timespec ts;
    ts.tv_sec = (time_t)(deadline_ns / 1000000000ull);
    ts.tv_nsec = (long)(deadline_ns % 1000000000ull);
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR) {
    }
#else
    uint64_t now = bm_time_ns();
    if (deadline_ns > now) bm_sleep_ns(deadline_ns - now);
#endif
}

int64_t bm_wallclock_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 1000 + (int64_t)(ts.tv_nsec / 1000000);
}

/* ------------------------------------------------------------------------
 * Threads
 * --------------------------------------------------------------------- */

struct bm_thread {
    pthread_t       th;
    bm_thread_fn    fn;
    void           *arg;
    char            name[16];
    bm_thread_prio  want;
    bm_thread_prio  got;
    pthread_mutex_t mu;
    pthread_cond_t  cv;
    bool            started;
};

bm_thread_prio bm_thread_set_self_priority(bm_thread_prio prio)
{
    if (prio == BM_PRIO_NORMAL) return BM_PRIO_NORMAL;

    int lo = sched_get_priority_min(SCHED_FIFO);
    int hi = sched_get_priority_max(SCHED_FIFO);
    if (lo < 0 || hi < lo) return BM_PRIO_NORMAL;

    /* Linux: 1..99, so realtime = 69: above the kernel's threaded interrupt
     * handlers (50), which a USB sound card's own handler must not be made
     * to wait behind us for long, and well below the kernel's housekeeping
     * threads at 99.  High = 10: any realtime priority already runs before
     * every normal thread. */
    struct sched_param sp;
    memset(&sp, 0, sizeof sp);
    sp.sched_priority = prio == BM_PRIO_REALTIME ? lo + (hi - lo) * 7 / 10
                                                 : lo + (hi - lo) / 10;
    if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp) == 0) return prio;
    return BM_PRIO_NORMAL;
}

int bm_thread_self_usage(bm_thread_usage *out)
{
    memset(out, 0, sizeof *out);
#ifdef RUSAGE_THREAD
    struct rusage u;
    if (getrusage(RUSAGE_THREAD, &u) != 0) return map_errno(errno);
    out->page_faults = (uint64_t)u.ru_minflt + (uint64_t)u.ru_majflt;
    out->page_reads = (uint64_t)u.ru_majflt;
    out->waits = (uint64_t)u.ru_nvcsw;
    out->preempted = (uint64_t)u.ru_nivcsw;
    return BM_OK;
#else
    return BM_ERR_UNSUPPORTED;
#endif
}

static void *thread_trampoline(void *p)
{
    bm_thread *t = p;

#if defined(__linux__)
    pthread_setname_np(pthread_self(), t->name);
#elif defined(__APPLE__)
    pthread_setname_np(t->name);
#endif
    bm_thread_prio got = bm_thread_set_self_priority(t->want);

    /* A stack is mapped page by page as it is first used.  A realtime
     * thread uses its own here, before it has anything to do, as deep as
     * its work will go (and far beyond). */
    if (t->want == BM_PRIO_REALTIME) {
        volatile char stack[192 * 1024];
        for (size_t i = 0; i < sizeof stack; i += 1024) stack[i] = 0;
    }

    pthread_mutex_lock(&t->mu);
    t->got = got;
    t->started = true;
    pthread_cond_signal(&t->cv);
    pthread_mutex_unlock(&t->mu);

    t->fn(t->arg);
    return NULL;
}

bm_thread *bm_thread_create(const char *name, bm_thread_prio prio,
                            bm_thread_fn fn, void *arg)
{
    if (!fn) return NULL;
    bm_thread *t = calloc(1, sizeof *t);
    if (!t) return NULL;
    t->fn = fn;
    t->arg = arg;
    t->want = prio;
    snprintf(t->name, sizeof t->name, "%s", name ? name : "bm");
    pthread_mutex_init(&t->mu, NULL);
    pthread_cond_init(&t->cv, NULL);

    if (pthread_create(&t->th, NULL, thread_trampoline, t) != 0) {
        pthread_cond_destroy(&t->cv);
        pthread_mutex_destroy(&t->mu);
        free(t);
        return NULL;
    }
    pthread_mutex_lock(&t->mu);
    while (!t->started) pthread_cond_wait(&t->cv, &t->mu);
    pthread_mutex_unlock(&t->mu);
    return t;
}

void bm_thread_join(bm_thread *t)
{
    if (!t) return;
    pthread_join(t->th, NULL);
    pthread_cond_destroy(&t->cv);
    pthread_mutex_destroy(&t->mu);
    free(t);
}

bm_thread_prio bm_thread_priority(bm_thread *t)
{
    pthread_mutex_lock(&t->mu);
    bm_thread_prio got = t->got;
    pthread_mutex_unlock(&t->mu);
    return got;
}

struct bm_mutex {
    pthread_mutex_t m;
};

bm_mutex *bm_mutex_create(void)
{
    bm_mutex *m = calloc(1, sizeof *m);
    if (!m) return NULL;
    if (pthread_mutex_init(&m->m, NULL) != 0) {
        free(m);
        return NULL;
    }
    return m;
}

void bm_mutex_destroy(bm_mutex *m)
{
    if (!m) return;
    pthread_mutex_destroy(&m->m);
    free(m);
}

void bm_mutex_lock(bm_mutex *m)
{
    pthread_mutex_lock(&m->m);
}

void bm_mutex_unlock(bm_mutex *m)
{
    pthread_mutex_unlock(&m->m);
}

struct bm_cond {
    pthread_cond_t c;
};

bm_cond *bm_cond_create(void)
{
    bm_cond *c = calloc(1, sizeof *c);
    if (!c) return NULL;
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
#if !defined(__APPLE__)
    /* Timeouts must not jump when the wall clock is set. */
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
#endif
    int rc = pthread_cond_init(&c->c, &attr);
    pthread_condattr_destroy(&attr);
    if (rc != 0) {
        free(c);
        return NULL;
    }
    return c;
}

void bm_cond_destroy(bm_cond *c)
{
    if (!c) return;
    pthread_cond_destroy(&c->c);
    free(c);
}

void bm_cond_wait(bm_cond *c, bm_mutex *m)
{
    pthread_cond_wait(&c->c, &m->m);
}

bool bm_cond_wait_ms(bm_cond *c, bm_mutex *m, uint32_t timeout_ms)
{
    struct timespec ts;
#if defined(__APPLE__)
    clock_gettime(CLOCK_REALTIME, &ts);
#else
    clock_gettime(CLOCK_MONOTONIC, &ts);
#endif
    ts.tv_sec += (time_t)(timeout_ms / 1000u);
    ts.tv_nsec += (long)(timeout_ms % 1000u) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_nsec -= 1000000000L;
        ts.tv_sec += 1;
    }
    return pthread_cond_timedwait(&c->c, &m->m, &ts) == 0;
}

void bm_cond_signal(bm_cond *c)
{
    pthread_cond_signal(&c->c);
}

void bm_cond_broadcast(bm_cond *c)
{
    pthread_cond_broadcast(&c->c);
}

/* ------------------------------------------------------------------------
 * Files
 * --------------------------------------------------------------------- */

struct bm_file {
    int  fd;
    char path[];   /* as given to bm_file_open (for the fault hook) */
};

/* Fault injection (bm_fs_set_fault_hook).  The pair is written only while
 * no file function runs; the atomic makes the common case, no hook, one
 * load. */
static _Atomic(bm_fs_fault_fn) g_fault_fn;
static void *g_fault_user;

void bm_fs_set_fault_hook(bm_fs_fault_fn fn, void *user)
{
    atomic_store(&g_fault_fn, (bm_fs_fault_fn)0);
    g_fault_user = user;
    atomic_store(&g_fault_fn, fn);
}

/* BM_OK = go on.  *size is the request's byte count (or the value a
 * FREE_BYTES hook may replace) and may be NULL. */
static int fault_check(bm_fs_op op, const char *path, uint64_t offset, uint64_t *size)
{
    bm_fs_fault_fn fn = atomic_load_explicit(&g_fault_fn, memory_order_acquire);
    if (!fn) return BM_OK;
    bm_fs_fault ft = { op, path, offset, size ? *size : 0 };
    const uint64_t asked = ft.size;
    int rc = fn(g_fault_user, &ft);
    if (size) {
        if (op != BM_FS_OP_WRITE) *size = ft.size;
        else if (rc != BM_OK) *size = ft.size < asked ? ft.size : 0;   /* the part still written */
    }
    return rc;
}

/* The read hook (bm_fs_set_read_hook): a pair of its own. */
static _Atomic(bm_fs_fault_fn) g_read_fn;
static void *g_read_user;

void bm_fs_set_read_hook(bm_fs_fault_fn fn, void *user)
{
    atomic_store(&g_read_fn, (bm_fs_fault_fn)0);
    g_read_user = user;
    atomic_store(&g_read_fn, fn);
}

static int read_check(const char *path, uint64_t offset, size_t n)
{
    bm_fs_fault_fn fn = atomic_load_explicit(&g_read_fn, memory_order_acquire);
    if (!fn) return BM_OK;
    bm_fs_fault ft = { BM_FS_OP_READ, path, offset, n };
    return fn(g_read_user, &ft);
}

int bm_file_open(bm_file **out, const char *path, unsigned flags)
{
    if (!out || !path) return BM_ERR_INVALID;
    *out = NULL;

    int oflags = O_CLOEXEC;
    if ((flags & BM_FILE_READ) && (flags & BM_FILE_WRITE)) oflags |= O_RDWR;
    else if (flags & BM_FILE_WRITE) oflags |= O_WRONLY;
    else if (flags & BM_FILE_READ) oflags |= O_RDONLY;
    else return BM_ERR_INVALID;
    if (flags & BM_FILE_CREATE) oflags |= O_CREAT;
    if (flags & BM_FILE_TRUNC) oflags |= O_TRUNC;
    if (flags & BM_FILE_EXCL) oflags |= O_EXCL;
    if (flags & BM_FILE_APPEND) oflags |= O_APPEND;
    if (flags & BM_FILE_REGULAR) oflags |= O_NOFOLLOW | O_NONBLOCK;

    if (flags & (BM_FILE_WRITE | BM_FILE_CREATE)) {
        int frc = fault_check(BM_FS_OP_OPEN, path, 0, NULL);
        if (frc != BM_OK) return frc;
    }

    int fd;
    do {
        fd = open(path, oflags, 0644);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0) return map_errno(errno);
    if (flags & BM_FILE_REGULAR) {
        struct stat st;
        int rc = fstat(fd, &st) != 0 ? map_errno(errno)
                 : S_ISREG(st.st_mode) ? BM_OK : BM_ERR_INVALID;
        if (rc != BM_OK) { close(fd); return rc; }
    }

    const size_t plen = strlen(path) + 1;
    bm_file *f = malloc(sizeof *f + plen);
    if (!f) {
        close(fd);
        return BM_ERR_NOMEM;
    }
    f->fd = fd;
    memcpy(f->path, path, plen);
    *out = f;
    return BM_OK;
}

void bm_file_close(bm_file *f)
{
    if (!f) return;
    close(f->fd);
    free(f);
}

int64_t bm_file_read(bm_file *f, void *buf, size_t n)
{
    const int frc = read_check(f->path, UINT64_MAX, n);
    if (frc != BM_OK) return frc;
    size_t got = 0;
    while (got < n) {
        ssize_t r = read(f->fd, (char *)buf + got, n - got);
        if (r < 0) {
            if (errno == EINTR) continue;
            return map_errno(errno);
        }
        if (r == 0) break;
        got += (size_t)r;
    }
    return (int64_t)got;
}

int bm_file_write(bm_file *f, const void *buf, size_t n)
{
    uint64_t allowed = n;
    const int frc = fault_check(BM_FS_OP_WRITE, f->path, UINT64_MAX, &allowed);
    if (frc != BM_OK) n = (size_t)allowed;   /* the part that still "fits" */

    size_t done = 0;
    while (done < n) {
        ssize_t r = write(f->fd, (const char *)buf + done, n - done);
        if (r < 0) {
            if (errno == EINTR) continue;
            return map_errno(errno);
        }
        done += (size_t)r;
    }
    return frc;
}

int64_t bm_file_pread(bm_file *f, void *buf, size_t n, uint64_t offset)
{
    const int frc = read_check(f->path, offset, n);
    if (frc != BM_OK) return frc;
    size_t got = 0;
    while (got < n) {
        ssize_t r = pread(f->fd, (char *)buf + got, n - got, (off_t)(offset + got));
        if (r < 0) {
            if (errno == EINTR) continue;
            return map_errno(errno);
        }
        if (r == 0) break;
        got += (size_t)r;
    }
    return (int64_t)got;
}

int bm_file_pwrite(bm_file *f, const void *buf, size_t n, uint64_t offset)
{
    uint64_t allowed = n;
    const int frc = fault_check(BM_FS_OP_WRITE, f->path, offset, &allowed);
    if (frc != BM_OK) n = (size_t)allowed;

    size_t done = 0;
    while (done < n) {
        ssize_t r = pwrite(f->fd, (const char *)buf + done, n - done,
                           (off_t)(offset + done));
        if (r < 0) {
            if (errno == EINTR) continue;
            return map_errno(errno);
        }
        done += (size_t)r;
    }
    return frc;
}

int64_t bm_file_seek(bm_file *f, int64_t offset, int whence)
{
    int w = whence == BM_SEEK_SET ? SEEK_SET : whence == BM_SEEK_CUR ? SEEK_CUR : SEEK_END;
    off_t pos = lseek(f->fd, (off_t)offset, w);
    if (pos < 0) return map_errno(errno);
    return (int64_t)pos;
}

int64_t bm_file_size(bm_file *f)
{
    struct stat st;
    if (fstat(f->fd, &st) != 0) return map_errno(errno);
    return (int64_t)st.st_size;
}

int bm_file_truncate(bm_file *f, uint64_t size)
{
    const int frc = fault_check(BM_FS_OP_TRUNCATE, f->path, size, NULL);
    if (frc != BM_OK) return frc;

    int rc;
    do {
        rc = ftruncate(f->fd, (off_t)size);
    } while (rc != 0 && errno == EINTR);
    return rc == 0 ? BM_OK : map_errno(errno);
}

int bm_file_sync(bm_file *f)
{
    const int frc = fault_check(BM_FS_OP_SYNC, f->path, 0, NULL);
    if (frc != BM_OK) return frc;

    int rc;
    do {
#if defined(__APPLE__)
        /* fsync on macOS leaves the data in the drive's cache. */
        rc = fcntl(f->fd, F_FULLFSYNC);
        if (rc != 0) rc = fsync(f->fd);
#else
        rc = fdatasync(f->fd);
#endif
    } while (rc != 0 && errno == EINTR);
    return rc == 0 ? BM_OK : map_errno(errno);
}

static int fs_stat(const char *path, bm_fs_info *out, bool follow)
{
    struct stat st;
    if ((follow ? stat(path, &st) : lstat(path, &st)) != 0) return map_errno(errno);
    if (out) {
        out->is_dir = S_ISDIR(st.st_mode);
        out->is_file = S_ISREG(st.st_mode);
        out->size = out->is_dir ? 0 : (uint64_t)st.st_size;
        out->mtime_ms = (int64_t)st.st_mtime * 1000;
    }
    return BM_OK;
}

int bm_fs_stat(const char *path, bm_fs_info *out) { return fs_stat(path, out, true); }
int bm_fs_lstat(const char *path, bm_fs_info *out) { return fs_stat(path, out, false); }

int bm_fs_realpath(const char *path, char *out, size_t len)
{
    char *resolved = realpath(path, NULL);
    if (!resolved) return map_errno(errno);
    int rc = bm_strlcpy(out, resolved, len) ? BM_OK : BM_ERR_INVALID;
    free(resolved);
    return rc;
}

int bm_fs_mkdir(const char *path)
{
    const int rc = fault_check(BM_FS_OP_MKDIR, path, 0, NULL);
    if (rc != BM_OK) return rc;
    return mkdir(path, 0755) == 0 ? BM_OK : map_errno(errno);
}

int bm_fs_mkdir_p(const char *path)
{
    if (!path || !*path) return BM_ERR_INVALID;
    size_t len = strlen(path);
    if (len >= BM_PATH_LEN) return BM_ERR_INVALID;

    const int frc = fault_check(BM_FS_OP_MKDIR, path, 0, NULL);
    if (frc != BM_OK) return frc;

    char tmp[BM_PATH_LEN];
    memcpy(tmp, path, len + 1);
    while (len > 1 && tmp[len - 1] == '/') tmp[--len] = '\0';

    for (size_t i = 1; i <= len; i++) {
        if (tmp[i] != '/' && tmp[i] != '\0') continue;
        char keep = tmp[i];
        tmp[i] = '\0';
        if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return map_errno(errno);
        tmp[i] = keep;
    }
    struct stat st;
    if (stat(tmp, &st) != 0) return map_errno(errno);
    return S_ISDIR(st.st_mode) ? BM_OK : BM_ERR_EXISTS;
}

int bm_fs_remove(const char *path)
{
    const int frc = fault_check(BM_FS_OP_REMOVE, path, 0, NULL);
    if (frc != BM_OK) return frc;
    return remove(path) == 0 ? BM_OK : map_errno(errno);
}

int bm_fs_rename(const char *from, const char *to)
{
    const int frc = fault_check(BM_FS_OP_RENAME, from, 0, NULL);
    if (frc != BM_OK) return frc;
    return rename(from, to) == 0 ? BM_OK : map_errno(errno);
}

int bm_fs_sync_dir(const char *dir)
{
    const int frc = fault_check(BM_FS_OP_SYNC_DIR, dir, 0, NULL);
    if (frc != BM_OK) return frc;

    int fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return map_errno(errno);
    int rc = fsync(fd);
    int e = errno;
    close(fd);
    return rc == 0 ? BM_OK : map_errno(e);
}

int bm_fs_free_bytes(const char *path, uint64_t *out)
{
    struct statvfs sv;
    if (statvfs(path, &sv) != 0) return map_errno(errno);
    *out = (uint64_t)sv.f_bavail * (uint64_t)sv.f_frsize;
    return fault_check(BM_FS_OP_FREE_BYTES, path, 0, out);
}

int bm_fs_list(const char *dir, bm_fs_list_fn fn, void *user)
{
    DIR *d = opendir(dir);
    if (!d) return map_errno(errno);

    struct dirent *de;
    int rc = BM_OK;
    for (;;) {
        errno = 0;
        de = readdir(d);
        if (!de) { if (errno) rc = map_errno(errno); break; }
        const char *name = de->d_name;
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) continue;
        struct stat st;
        bool is_dir = fstatat(dirfd(d), name, &st, 0) == 0 && S_ISDIR(st.st_mode);
        if (!fn(user, name, is_dir)) break;
    }
    closedir(d);
    return rc;
}

int bm_fs_home(char *buf, size_t buflen)
{
    const char *home = getenv("HOME");
    if (!home || !*home) return BM_ERR_NOT_FOUND;
    size_t len = strlen(home);
    while (len > 1 && home[len - 1] == '/') len--;
    if (len + 1 > buflen) return BM_ERR_INVALID;
    memcpy(buf, home, len);
    buf[len] = '\0';
    return BM_OK;
}

/* ------------------------------------------------------------------------
 * Shared libraries
 * --------------------------------------------------------------------- */

bm_dl *bm_dl_open(const char *const *names, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        if (!names[i] || !names[i][0]) continue;
        void *h = dlopen(names[i], RTLD_NOW | RTLD_LOCAL);
        if (h) return (bm_dl *)h;
    }
    return NULL;
}

void *bm_dl_sym(bm_dl *lib, const char *symbol)
{
    return lib ? dlsym((void *)lib, symbol) : NULL;
}

void bm_dl_close(bm_dl *lib)
{
    if (lib) dlclose((void *)lib);
}

/* ------------------------------------------------------------------------
 * Sockets
 * --------------------------------------------------------------------- */

struct bm_socket {
    int fd;
};

static int set_nonblocking(int fd)
{
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) != 0) return map_errno(errno);
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    return BM_OK;
}

static void tune_stream(int fd)
{
    int one = 1;
    /* Fader moves and meter frames are small and must not wait for Nagle. */
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
#ifdef SO_NOSIGPIPE
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
}

static int wrap_socket(int fd, bm_socket **out)
{
    bm_socket *s = malloc(sizeof *s);
    if (!s) {
        close(fd);
        return BM_ERR_NOMEM;
    }
    s->fd = fd;
    *out = s;
    return BM_OK;
}

static int make_addr(const char *ip, uint16_t port, struct sockaddr_in *sa)
{
    memset(sa, 0, sizeof *sa);
    sa->sin_family = AF_INET;
    sa->sin_port = htons(port);
    return inet_pton(AF_INET, ip, &sa->sin_addr) == 1 ? BM_OK : BM_ERR_INVALID;
}

int bm_tcp_listen(bm_socket **out, const char *ip, uint16_t port)
{
    if (!out || !ip) return BM_ERR_INVALID;
    *out = NULL;

    struct sockaddr_in sa;
    int rc = make_addr(ip, port, &sa);
    if (rc != BM_OK) return rc;

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return map_errno(errno);

    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (bind(fd, (struct sockaddr *)&sa, sizeof sa) != 0 || listen(fd, 16) != 0) {
        rc = map_errno(errno);
        close(fd);
        return rc;
    }
    rc = set_nonblocking(fd);
    if (rc != BM_OK) {
        close(fd);
        return rc;
    }
    return wrap_socket(fd, out);
}

uint16_t bm_tcp_port(bm_socket *listener)
{
    struct sockaddr_in sa;
    socklen_t len = sizeof sa;
    if (getsockname(listener->fd, (struct sockaddr *)&sa, &len) != 0) return 0;
    return ntohs(sa.sin_port);
}

int bm_net_hostname(char *buf, size_t buflen)
{
    if (!buf || buflen == 0) return BM_ERR_INVALID;
    if (gethostname(buf, buflen) != 0) return map_errno(errno);
    buf[buflen - 1] = '\0';   /* not promised when the name was cut */
    return BM_OK;
}

int bm_net_addresses(char (*out)[16], int max)
{
    struct ifaddrs *list = NULL;
    int n = 0;
    if (getifaddrs(&list) != 0) return 0;
    for (const struct ifaddrs *a = list; a && n < max; a = a->ifa_next) {
        if (!a->ifa_addr || a->ifa_addr->sa_family != AF_INET) continue;
        if (!(a->ifa_flags & IFF_UP) || (a->ifa_flags & IFF_LOOPBACK)) continue;
        struct sockaddr_in sa;
        memcpy(&sa, a->ifa_addr, sizeof sa);
        if (inet_ntop(AF_INET, &sa.sin_addr, out[n], 16)) n++;
    }
    freeifaddrs(list);
    return n;
}

int bm_tcp_accept(bm_socket *listener, bm_socket **out)
{
    *out = NULL;
    int fd;
    do {
        fd = accept(listener->fd, NULL, NULL);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0) return map_errno(errno);

    int rc = set_nonblocking(fd);
    if (rc != BM_OK) {
        close(fd);
        return rc;
    }
    tune_stream(fd);
    return wrap_socket(fd, out);
}

int bm_tcp_connect(bm_socket **out, const char *ip, uint16_t port,
                   uint32_t timeout_ms)
{
    if (!out || !ip) return BM_ERR_INVALID;
    *out = NULL;

    struct sockaddr_in sa;
    int rc = make_addr(ip, port, &sa);
    if (rc != BM_OK) return rc;

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return map_errno(errno);
    rc = set_nonblocking(fd);
    if (rc != BM_OK) {
        close(fd);
        return rc;
    }

    if (connect(fd, (struct sockaddr *)&sa, sizeof sa) != 0) {
        if (errno != EINPROGRESS && errno != EINTR) {
            rc = map_errno(errno);
            close(fd);
            return rc;
        }
        struct pollfd pfd = { .fd = fd, .events = POLLOUT, .revents = 0 };
        int pr;
        do {
            pr = poll(&pfd, 1, (int)timeout_ms);
        } while (pr < 0 && errno == EINTR);
        int soerr = 0;
        socklen_t len = sizeof soerr;
        if (pr > 0) getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &len);
        if (pr <= 0 || soerr != 0) {
            rc = pr == 0 ? BM_ERR_TIMEOUT : map_errno(pr < 0 ? errno : soerr);
            close(fd);
            return rc;
        }
    }
    tune_stream(fd);
    return wrap_socket(fd, out);
}

int64_t bm_socket_recv(bm_socket *s, void *buf, size_t n)
{
    if (n == 0) return 0;
    for (;;) {
        ssize_t r = recv(s->fd, buf, n, 0);
        if (r > 0) return (int64_t)r;
        if (r == 0) return BM_ERR_CLOSED;
        if (errno == EINTR) continue;
        return map_errno(errno);
    }
}

int64_t bm_socket_send(bm_socket *s, const void *buf, size_t n)
{
    if (n == 0) return 0;
#ifdef MSG_NOSIGNAL
    const int flags = MSG_NOSIGNAL;
#else
    const int flags = 0;
#endif
    for (;;) {
        ssize_t r = send(s->fd, buf, n, flags);
        if (r > 0) return (int64_t)r;
        if (r < 0 && errno == EINTR) continue;
        return r == 0 ? BM_ERR_WOULD_BLOCK : map_errno(errno);
    }
}

int bm_socket_shutdown_write(bm_socket *s)
{
    return shutdown(s->fd, SHUT_WR) == 0 ? BM_OK : map_errno(errno);
}

int bm_socket_set_send_buffer(bm_socket *s, uint32_t bytes)
{
    int n = bytes > 0x3FFFFFFFu ? 0x3FFFFFFF : (int)bytes;
    return setsockopt(s->fd, SOL_SOCKET, SO_SNDBUF, &n, sizeof n) == 0 ? BM_OK
                                                                       : map_errno(errno);
}

void bm_socket_close(bm_socket *s)
{
    if (!s) return;
    close(s->fd);
    free(s);
}

int bm_socket_poll(bm_poll_item *items, uint32_t n, int timeout_ms)
{
    if (n > BM_POLL_MAX || (n > 0 && !items)) return BM_ERR_INVALID;

    struct pollfd fds[BM_POLL_MAX];
    for (uint32_t i = 0; i < n; i++) {
        fds[i].fd = items[i].sock ? items[i].sock->fd : -1;
        fds[i].events = 0;
        fds[i].revents = 0;
        if (items[i].want & BM_POLL_READ) fds[i].events |= POLLIN;
        if (items[i].want & BM_POLL_WRITE) fds[i].events |= POLLOUT;
        items[i].got = 0;
    }

    int rc = poll(fds, (nfds_t)n, timeout_ms);
    if (rc < 0) return errno == EINTR ? 0 : map_errno(errno);

    int ready = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint8_t got = 0;
        if (fds[i].revents & POLLIN) got |= BM_POLL_READ;
        if (fds[i].revents & POLLOUT) got |= BM_POLL_WRITE;
        if (fds[i].revents & (POLLERR | POLLHUP | POLLNVAL)) got |= BM_POLL_ERROR;
        items[i].got = got;
        if (got) ready++;
    }
    return ready;
}
