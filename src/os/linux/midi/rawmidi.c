/*
 * rawmidi.c - the Linux MIDI backend: every raw MIDI input of the machine,
 * read by one thread.
 *
 * The thread sleeps in poll() on the open ports, on an inotify watch of
 * /dev/snd and on a pipe that stop() writes to.  It has no timer of its own:
 * only while a port refuses to open (another program has it, or udev has
 * not set its permissions yet) does it wake up every two seconds to try
 * again.
 *
 * A port's id is "alsa:<card id>:<device>", with ":<subdevice>" added for
 * the second and further sockets of a box.  The card id comes from the
 * device's name, not from its number, so a controller that returns on
 * another number has its old id, and its mappings work again.
 */
#define _GNU_SOURCE   /* O_CLOEXEC, pipe2 */

#include "rawmidi.h"

#include "breadmix/bm_platform.h"
#include "breadmix/bm_util.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <unistd.h>

#define MAX_PORTS 32
#define NEVER     UINT64_MAX
#define MS        1000000ull

typedef struct port {
    bm_midi_port_info info;     /* what the rest of the program sees */
    char     name[BM_NAME_LEN]; /* without a remark like "(in use)" */
    int      card, device, sub;
    int      fd;                /* -1 = not open */
    int      err;               /* errno of the last attempt to open it */
    uint64_t opened_ns;
    uint64_t not_before_ns;     /* no attempt to open it before */
} port;

typedef struct rawmidi {
    bm_midi_backend base;
    rawmidi_kernel  k;
    bm_midi_config  cfg;
    bm_thread      *thread;
    int             wake[2];    /* pipe: stop() writes, the thread polls */

    /* The thread's, except that it changes `ports` and `n_ports` only under
     * the lock, which is what lets enumerate() read them. */
    bm_mutex *lock;
    port      ports[MAX_PORTS];
    int       n_ports;
    int       ino;              /* inotify descriptor or -1 */
    int       watch;            /* its watch on k.dir or -1 */
    uint64_t  look_at_ns;       /* when to look for ports again */
    uint64_t  next_overrun_log_ns;
} rawmidi;

/* ---- finding ports ------------------------------------------------------- */

typedef struct scan {
    rawmidi *r;
    port     found[MAX_PORTS];
    int      n;
    bool     too_many;
    bool     unsure;            /* something did not answer: look again soon */
} scan;

/* The device (or, with card -1, the directory) does not answer now: out of
 * descriptors, permissions being changed.  Open ports of it are working and
 * stay; if it is really gone, reading them says so. */
static void keep_open_ports(scan *s, int card, int device)
{
    s->unsure = true;
    for (int i = 0; i < s->r->n_ports && s->n < MAX_PORTS; i++) {
        const port *p = &s->r->ports[i];
        if (p->fd >= 0 && (card < 0 || (p->card == card && p->device == device)))
            s->found[s->n++] = *p;
    }
}

static bool scan_entry(void *user, const char *file, bool is_dir)
{
    scan *s = user;
    int card, device, end = 0;
    if (is_dir || sscanf(file, "midiC%dD%d%n", &card, &device, &end) != 2 || file[end] != '\0')
        return true;
    rawmidi_desc d;
    if (!s->r->k.describe(s->r->k.user, card, device, &d)) {
        keep_open_ports(s, card, device);
        return true;
    }
    for (int sub = 0; sub < d.n_sub && sub < RAWMIDI_MAX_SUBDEVICES; sub++) {
        if (d.name[sub][0] == '\0') continue;
        if (s->n == MAX_PORTS) {
            s->too_many = true;
            return false;
        }
        port *p = &s->found[s->n++];
        memset(p, 0, sizeof *p);
        p->fd = -1;
        p->card = card;
        p->device = device;
        p->sub = sub;
        bm_strlcpy(p->name, d.name[sub], sizeof p->name);
        bm_strlcpy(p->info.name, d.name[sub], sizeof p->info.name);
        if (sub == 0) snprintf(p->info.id, sizeof p->info.id, "alsa:%s:%d", d.card_id, device);
        else snprintf(p->info.id, sizeof p->info.id, "alsa:%s:%d:%d", d.card_id, device, sub);
    }
    return true;
}

static int by_place(const void *a, const void *b)
{
    const port *x = a, *y = b;
    if (x->card != y->card) return x->card < y->card ? -1 : 1;
    if (x->device != y->device) return x->device < y->device ? -1 : 1;
    return x->sub - y->sub;
}

static scan *scan_ports(rawmidi *r)
{
    scan *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    s->r = r;
    const int rc = bm_fs_list(r->k.dir, scan_entry, s);
    if (rc != BM_OK && rc != BM_ERR_NOT_FOUND) {   /* not there = no ports */
        s->n = 0;
        keep_open_ports(s, -1, 0);
    }
    qsort(s->found, (size_t)s->n, sizeof s->found[0], by_place);
    return s;
}

/* ---- the thread ---------------------------------------------------------- */

/* Tries to open a port.  The first refusal of its kind is logged; the
 * port's name then says why it is silent. */
static void open_port(rawmidi *r, port *p, uint64_t now)
{
    if (p->fd >= 0 || now < p->not_before_ns) return;
    const int fd = r->k.open_input(r->k.user, p->card, p->device, p->sub);
    const char *why = NULL;
    if (fd >= 0) {
        p->fd = fd;
        p->err = 0;
        p->opened_ns = now;
        bm_log(BM_LOG_INFO, "MIDI input: %s (%s)", p->name, p->info.id);
    } else {
        p->not_before_ns = now + r->k.retry_ms * MS;
        why = fd == -EBUSY ? " (in use)" : fd == -EACCES || fd == -EPERM ? " (no permission)"
                                                                         : " (not working)";
        if (p->err != -fd)
            bm_log(BM_LOG_WARN, "MIDI input %s (%s) cannot be opened: %s; trying again", p->name,
                   p->info.id, strerror(-fd));
        p->err = -fd;
    }
    snprintf(p->info.name, sizeof p->info.name, "%.*s%s",
             (int)(sizeof p->info.name - 1 - (why ? strlen(why) : 0)), p->name, why ? why : "");
}

/*
 * Compares the ports there are with the ports we have: closes what is gone,
 * opens what is new or could not be opened before.  Returns whether what
 * enumerate() reports has changed.
 */
static bool look(rawmidi *r)
{
    const uint64_t now = bm_time_ns();
    r->look_at_ns = NEVER;
    if (r->ino >= 0 && r->watch < 0)
        r->watch = inotify_add_watch(r->ino, r->k.dir,
                                     IN_CREATE | IN_DELETE | IN_ATTRIB | IN_MOVED_TO |
                                         IN_MOVED_FROM | IN_DELETE_SELF | IN_ONLYDIR);
    scan *s = scan_ports(r);
    if (!s) {
        r->look_at_ns = now + r->k.retry_ms * MS;
        return false;
    }
    if (s->too_many)
        bm_log(BM_LOG_WARN, "more than %d MIDI inputs: the rest is ignored", MAX_PORTS);

    /* A port we had, in the same place, goes on as it was. */
    bool kept[MAX_PORTS] = { false };
    for (int i = 0; i < s->n; i++)
        for (int k = 0; k < r->n_ports; k++) {
            port *old = &r->ports[k], *p = &s->found[i];
            if (kept[k] || strcmp(old->info.id, p->info.id) != 0 || old->card != p->card) continue;
            kept[k] = true;
            *p = *old;
        }
    for (int k = 0; k < r->n_ports; k++) {
        if (kept[k]) continue;
        bm_log(BM_LOG_INFO, "MIDI input gone: %s (%s)", r->ports[k].name, r->ports[k].info.id);
        if (r->ports[k].fd >= 0) close(r->ports[k].fd);
    }
    for (int i = 0; i < s->n; i++) {
        open_port(r, &s->found[i], now);
        const port *p = &s->found[i];
        if (p->fd < 0 && p->not_before_ns < r->look_at_ns) r->look_at_ns = p->not_before_ns;
    }
    /* Nobody tells us about new ports: look from time to time. */
    if ((r->watch < 0 || s->unsure) && r->look_at_ns > now + r->k.retry_ms * MS)
        r->look_at_ns = now + r->k.retry_ms * MS;

    bool changed = s->n != r->n_ports;
    for (int i = 0; i < s->n && !changed; i++)
        changed = strcmp(s->found[i].info.id, r->ports[i].info.id) != 0 ||
                  strcmp(s->found[i].info.name, r->ports[i].info.name) != 0 ||
                  s->found[i].card != r->ports[i].card;

    bm_mutex_lock(r->lock);
    memcpy(r->ports, s->found, sizeof r->ports);
    r->n_ports = s->n;
    bm_mutex_unlock(r->lock);
    free(s);
    return changed;
}

/* The port does not answer any more: it was unplugged (then its node goes
 * too, and the look that follows drops it), or it is broken. */
static void lost_port(rawmidi *r, port *p)
{
    const uint64_t now = bm_time_ns();
    close(p->fd);
    p->fd = -1;
    /* One that fails as soon as it is opened must not make us spin. */
    p->not_before_ns = now - p->opened_ns < 1000 * MS ? now + r->k.retry_ms * MS : 0;
    r->look_at_ns = now;
}

static void read_port(rawmidi *r, port *p)
{
    uint8_t buf[512];
    /* A port that never runs dry must not keep the others waiting. */
    for (int round = 0; round < 8; round++) {
        const ssize_t n = read(p->fd, buf, sizeof buf);
        if (n > 0) {
            r->cfg.on_input(r->cfg.user, &p->info, bm_time_ns(), buf, (size_t)n);
            if ((size_t)n == sizeof buf) continue;
        } else if (n == 0 || (errno != EAGAIN && errno != EINTR)) {
            lost_port(r, p);
            return;
        }
        break;
    }
    const uint64_t lost = r->k.overruns(r->k.user, p->fd);
    const uint64_t now = bm_time_ns();
    if (lost && now >= r->next_overrun_log_ns) {
        r->next_overrun_log_ns = now + 10000 * MS;
        bm_log(BM_LOG_WARN, "MIDI input %s: %llu bytes were lost, the MIDI thread was too late",
               p->info.id, (unsigned long long)lost);
    }
}

/* Empties the inotify descriptor; true when one of the changes may concern
 * us (not every PCM node, and a card has many). */
static bool read_changes(rawmidi *r)
{
    _Alignas(struct inotify_event) char buf[4096];
    bool ours = false;
    ssize_t n;
    while ((n = read(r->ino, buf, sizeof buf)) > 0)
        for (ssize_t at = 0; at < n;) {
            const struct inotify_event *ev = (const struct inotify_event *)(const void *)(buf + at);
            if (ev->mask & (IN_DELETE_SELF | IN_IGNORED | IN_Q_OVERFLOW)) {
                /* The last sound card went and took the directory along. */
                if (ev->mask & IN_IGNORED) r->watch = -1;
                ours = true;
            }
            if (ev->len && (strncmp(ev->name, "midiC", 5) == 0 ||
                            strncmp(ev->name, "controlC", 8) == 0))
                ours = true;
            at += (ssize_t)sizeof *ev + (ssize_t)ev->len;
        }
    return ours;
}

static void thread_main(void *arg)
{
    rawmidi *r = arg;
    for (;;) {
        uint64_t now = bm_time_ns();
        if (now >= r->look_at_ns) {
            if (look(r) && r->cfg.on_ports_changed) r->cfg.on_ports_changed(r->cfg.user);
            continue;
        }

        struct pollfd pfd[2 + MAX_PORTS];
        int which[MAX_PORTS], n = 0;
        pfd[0] = (struct pollfd){ r->wake[0], POLLIN, 0 };
        pfd[1] = (struct pollfd){ r->ino, POLLIN, 0 };   /* -1 is ignored by poll */
        for (int i = 0; i < r->n_ports; i++) {
            if (r->ports[i].fd < 0) continue;
            pfd[2 + n] = (struct pollfd){ r->ports[i].fd, POLLIN, 0 };
            which[n++] = i;
        }
        int timeout = -1;
        if (r->look_at_ns != NEVER) {
            const uint64_t ms = (r->look_at_ns - now + MS - 1) / MS;
            timeout = ms > INT_MAX ? INT_MAX : (int)ms;
        }
        if (poll(pfd, (nfds_t)(2 + n), timeout) < 0) {
            if (errno != EINTR) bm_sleep_ns(100 * MS);   /* out of memory: do not spin */
            continue;
        }
        if (pfd[0].revents) return;
        if (pfd[1].revents && read_changes(r)) {
            now = bm_time_ns();
            r->look_at_ns = now + r->k.settle_ms * MS;
            /* udev has just changed something: refused ports get another
             * chance now. */
            for (int i = 0; i < r->n_ports; i++) r->ports[i].not_before_ns = 0;
        }
        for (int k = 0; k < n; k++) {
            if (pfd[2 + k].revents & POLLIN) read_port(r, &r->ports[which[k]]);
            else if (pfd[2 + k].revents) lost_port(r, &r->ports[which[k]]);
        }
    }
}

/* ---- the interface ------------------------------------------------------- */

static int rm_enumerate(bm_midi_backend *b, bm_midi_port_info *out, int max)
{
    rawmidi *r = (rawmidi *)b;
    bm_mutex_lock(r->lock);
    const bool running = r->wake[0] >= 0;
    int n = r->n_ports;
    for (int i = 0; running && i < n && i < max; i++) out[i] = r->ports[i].info;
    bm_mutex_unlock(r->lock);
    if (running) return n;

    scan *s = scan_ports(r);
    if (!s) return BM_ERR_NOMEM;
    n = s->n;
    for (int i = 0; i < n && i < max; i++) out[i] = s->found[i].info;
    free(s);
    return n;
}

static void close_all(rawmidi *r)
{
    for (int i = 0; i < r->n_ports; i++)
        if (r->ports[i].fd >= 0) close(r->ports[i].fd);
    if (r->ino >= 0) close(r->ino);
    for (int i = 0; i < 2; i++)
        if (r->wake[i] >= 0) close(r->wake[i]);
    bm_mutex_lock(r->lock);
    r->n_ports = 0;
    r->ino = r->watch = r->wake[0] = r->wake[1] = -1;
    bm_mutex_unlock(r->lock);
}

static int rm_start(bm_midi_backend *b, const bm_midi_config *cfg)
{
    rawmidi *r = (rawmidi *)b;
    if (!cfg || !cfg->on_input) return BM_ERR_INVALID;
    if (r->thread) return BM_ERR_STATE;
    int wake[2];
    if (pipe2(wake, O_CLOEXEC | O_NONBLOCK) != 0) return BM_ERR;
    bm_mutex_lock(r->lock);
    r->wake[0] = wake[0];
    r->wake[1] = wake[1];
    r->ino = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);   /* -1: we look every retry_ms */
    r->watch = -1;
    bm_mutex_unlock(r->lock);
    r->cfg = *cfg;
    r->next_overrun_log_ns = 0;

    /* The ports that are there now are open when start returns. */
    (void)look(r);
    r->thread = bm_thread_create("bm-midi", BM_PRIO_HIGH, thread_main, r);
    if (r->thread) return BM_OK;
    close_all(r);
    return BM_ERR_NOMEM;
}

static int rm_stop(bm_midi_backend *b)
{
    rawmidi *r = (rawmidi *)b;
    if (!r->thread) return BM_OK;
    const ssize_t w = write(r->wake[1], "x", 1);
    (void)w;   /* a full pipe wakes the thread just as well */
    bm_thread_join(r->thread);
    r->thread = NULL;
    close_all(r);
    return BM_OK;
}

static void rm_destroy(bm_midi_backend *b)
{
    rawmidi *r = (rawmidi *)b;
    if (!r) return;
    rm_stop(b);
    bm_mutex_destroy(r->lock);
    free(r);
}

static const bm_midi_backend_vtbl k_vtbl = {
    "alsa-rawmidi", rm_enumerate, rm_start, rm_stop, rm_destroy,
};

bm_midi_backend *rawmidi_create_on(const rawmidi_kernel *k)
{
    rawmidi *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->base.vt = &k_vtbl;
    r->k = *k;
    r->ino = r->watch = r->wake[0] = r->wake[1] = -1;
    r->look_at_ns = NEVER;
    r->lock = bm_mutex_create();
    if (!r->lock) {
        free(r);
        return NULL;
    }
    return &r->base;
}

bm_midi_backend *bm_midi_rawmidi_create(void)
{
    return rawmidi_create_on(&rawmidi_linux);
}
