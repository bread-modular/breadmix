/* CoreMIDI MIDI 1 input. Read and setup callbacks only hand work to our MIDI
 * thread, which owns the topology and serializes all calls into the parser. */
#include "breadmix/bm_midi_backend.h"
#include "breadmix/bm_platform.h"
#include "breadmix/bm_util.h"

#include <CoreMIDI/CoreMIDI.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <inttypes.h>
#include <limits.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Also allows this OS unit to be built before the public registry is wired. */
bm_midi_backend *bm_midi_coremidi_create(void);

#define CHUNK_BYTES 256u
#define QUEUE_CAP   1024u
#define RETRY_NS    UINT64_C(1000000000)

typedef struct source {
    MIDIEndpointRef ref;
    bm_midi_port_info info;
    uintptr_t connection;            /* identifies this connection, not the public id */
    bool connected;
    bool replacing;                  /* briefly hidden for a parser reset */
} source;

typedef struct chunk {
    uintptr_t connection;
    uint64_t time_ns;
    size_t len;
    uint8_t data[CHUNK_BYTES];
} chunk;

typedef struct coremidi {
    bm_midi_backend base;
    bm_midi_config cfg;
    MIDIPortRef port;
    bm_thread *thread;               /* lifecycle calls are serialized by the owner */
    pthread_cond_t wake;
    uintptr_t serial;                /* worker-private after start */

    /* Shared under hub_lock. Only the worker replaces the source table after
     * start; only it touches the connection state after publication. */
    struct coremidi *next;
    uintptr_t run;
    bool stopping, dirty;
    source *sources;
    int count;
    chunk queue[QUEUE_CAP];
    unsigned head, queued;
    bool overflow;
} coremidi;

/* Keep one process-wide client: Apple warns that disposing the last client
 * can prevent subsequent client creation. Stop still disposes the input port
 * and joins the worker. Refcons are opaque cookies, so neither a late native
 * callback nor a stale packet from an old connection can borrow freed state. */
static pthread_once_t hub_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t hub_lock = PTHREAD_MUTEX_INITIALIZER;
static MIDIClientRef client;
static OSStatus client_status;
static mach_timebase_info_data_t timebase;
static coremidi *active;
static uintptr_t next_run;

static void setup_changed(const MIDINotification *note)
{
    switch (note->messageID) {
    case kMIDIMsgSetupChanged:
    case kMIDIMsgObjectAdded:
    case kMIDIMsgObjectRemoved:
    case kMIDIMsgPropertyChanged:
        break;
    default:
        return;
    }
    pthread_mutex_lock(&hub_lock);
    for (coremidi *m = active; m; m = m->next) {
        m->dirty = true;
        pthread_cond_signal(&m->wake);
    }
    pthread_mutex_unlock(&hub_lock);
}

static void init_client(void)
{
    (void)mach_timebase_info(&timebase);
    /* The block API does not require a caller-owned CFRunLoop, unlike the
     * legacy C notification proc. The daemon does not run one. */
    client_status = MIDIClientCreateWithBlock(CFSTR("BreadMix"), &client,
        ^(const MIDINotification *note) { setup_changed(note); });
    if (client_status != noErr)
        bm_log(BM_LOG_WARN, "CoreMIDI client creation failed (%d)", (int)client_status);
}

static uint64_t packet_time(MIDITimeStamp stamp, uint64_t uptime, uint64_t now)
{
    if (!stamp || !timebase.denom) return now;
    /* mach_absolute_time / CLOCK_UPTIME_RAW excludes sleep; BreadMix's
     * monotonic clock includes it. Use the current offset between the clocks. */
    const __uint128_t ns = (__uint128_t)stamp * timebase.numer / timebase.denom;
    if (ns >= uptime) {
        const __uint128_t future = ns - uptime;
        return future <= UINT64_MAX - now ? now + (uint64_t)future : now;
    }
    const uint64_t age = uptime - (uint64_t)ns;
    return age <= now ? now - age : now;
}

static void read_packets(const MIDIPacketList *list, void *read_ctx, void *conn_ctx)
{
    const uintptr_t run = (uintptr_t)read_ctx, conn = (uintptr_t)conn_ctx;
    if (!conn) return;
    const uint64_t uptime = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    const uint64_t now = bm_time_ns();

    pthread_mutex_lock(&hub_lock);
    coremidi *m = active;
    while (m && m->run != run) m = m->next;
    if (m) {
        const MIDIPacket *p = &list->packet[0];
        for (UInt32 i = 0; i < list->numPackets; i++, p = MIDIPacketNext(p)) {
            size_t left = p->length;
            const size_t chunks = (left + CHUNK_BYTES - 1) / CHUNK_BYTES;
            if (chunks > QUEUE_CAP - m->queued) {
                m->overflow = true;
                break;
            }
            const uint64_t when = packet_time(p->timeStamp, uptime, now);
            /* Packed CoreMIDI packets can have more than the nominal data[256]. */
            const uint8_t *data = (const uint8_t *)(const void *)p + offsetof(MIDIPacket, data);
            while (left) {
                chunk *c = &m->queue[(m->head + m->queued++) % QUEUE_CAP];
                c->connection = conn;
                c->time_ns = when;
                c->len = left < CHUNK_BYTES ? left : CHUNK_BYTES;
                memcpy(c->data, data, c->len);
                data += c->len;
                left -= c->len;
            }
        }
        pthread_cond_signal(&m->wake);
    }
    pthread_mutex_unlock(&hub_lock);
}

/* ---- CoreMIDI topology -------------------------------------------------- */

static void copy_name(MIDIEndpointRef ref, char name[BM_NAME_LEN])
{
    CFStringRef s = NULL;
    if (MIDIObjectGetStringProperty(ref, kMIDIPropertyDisplayName, &s) != noErr)
        (void)MIDIObjectGetStringProperty(ref, kMIDIPropertyName, &s);
    if (s) {
        CFIndex used = 0;
        /* Truncate at a character boundary, not in the middle of UTF-8. */
        CFStringGetBytes(s, CFRangeMake(0, CFStringGetLength(s)), kCFStringEncodingUTF8,
                         '?', false, (UInt8 *)name, BM_NAME_LEN - 1, &used);
        name[used] = '\0';
        CFRelease(s);
    }
    if (!name[0]) memcpy(name, "MIDI Input", sizeof "MIDI Input");
}

static int by_id(const void *a, const void *b)
{
    const source *x = a, *y = b;
    return strcmp(x->info.id, y->info.id);
}

static int scan_sources(source **out)
{
    const ItemCount count = MIDIGetNumberOfSources();
    if (count > INT_MAX || count > SIZE_MAX / sizeof(source)) return BM_ERR_NOMEM;
    source *found = count ? calloc(count, sizeof *found) : NULL;
    if (count && !found) return BM_ERR_NOMEM;
    int n = 0;
    for (ItemCount i = 0; i < count; i++) {
        const MIDIEndpointRef ref = MIDIGetSource(i);
        if (!ref) continue;
        SInt32 offline, uid;
        if (MIDIObjectGetIntegerProperty(ref, kMIDIPropertyOffline, &offline) == noErr && offline)
            continue;
        /* Never persist a transient endpoint ref or index. */
        if (MIDIObjectGetIntegerProperty(ref, kMIDIPropertyUniqueID, &uid) != noErr) continue;
        source *s = &found[n++];
        s->ref = ref;
        snprintf(s->info.id, sizeof s->info.id, "coremidi:%" PRId32, (int32_t)uid);
        copy_name(ref, s->info.name);
    }
    if (n > 1) {
        qsort(found, (size_t)n, sizeof *found, by_id);
        /* A hotplug during the OS scan can shift indices underneath us. */
        for (int i = 1; i < n; i++) {
            if (by_id(&found[i - 1], &found[i]) != 0) continue;
            free(found);
            return BM_ERR_BUSY;
        }
    }
    *out = found;
    return n;
}

/* Publish the new snapshot before notifying the parser, and reuse connections
 * for inputs that stayed so their running status is not interrupted. */
static bool refresh(coremidi *m)
{
    source *found = NULL;
    const int n = scan_sources(&found);
    if (n < 0) return false;

    source *old = m->sources;
    const int old_n = m->count;
    bool changed = n != old_n;
    for (int i = 0; i < n && !changed; i++)
        changed = found[i].ref != old[i].ref || by_id(&found[i], &old[i]) != 0 ||
                   strcmp(found[i].info.name, old[i].info.name) != 0;

    /* Both lists are sorted by their CoreMIDI unique IDs. */
    int i = 0, j = 0;
    bool replaced = false;
    while (i < old_n || j < n) {
        const int cmp = i == old_n ? 1 : j == n ? -1 : by_id(&old[i], &found[j]);
        if (cmp == 0 && old[i].ref == found[j].ref) {
            found[j].connected = old[i].connected;
            found[j].connection = old[i].connection;
        } else if (cmp <= 0) {
            if (old[i].connected) (void)MIDIPortDisconnectSource(m->port, old[i].ref);
            if (cmp == 0) found[j].replacing = replaced = true;
        }
        if (cmp <= 0) i++;
        if (cmp >= 0) j++;
    }

    pthread_mutex_lock(&hub_lock);
    m->sources = found;
    m->count = n;
    pthread_mutex_unlock(&hub_lock);
    free(old);

    /* If removal and re-add arrived together, let the parser observe the
     * old connection as gone before showing its replacement under the same
     * ID. Other still-present ports retain their parser state. */
    if (replaced) {
        if (m->cfg.on_ports_changed) m->cfg.on_ports_changed(m->cfg.user);
        pthread_mutex_lock(&hub_lock);
        for (i = 0; i < n; i++) found[i].replacing = false;
        pthread_mutex_unlock(&hub_lock);
    }

    for (i = 0; i < n; i++) {
        source *s = &found[i];
        if (s->connected) continue;
        const bool first = s->connection == 0;
        if (first) s->connection = ++m->serial;
        const OSStatus rc = MIDIPortConnectSource(m->port, s->ref, (void *)s->connection);
        if (rc == noErr) s->connected = true;
        else if (first) bm_log(BM_LOG_WARN, "CoreMIDI could not connect %s (%d); retrying",
                               s->info.id, (int)rc);
    }
    return changed;
}

/* ---- worker and backend interface --------------------------------------- */

static void worker(void *arg)
{
    coremidi *m = arg;
    /* Some CoreMIDI setups coalesce or omit notifications (including local
     * virtual endpoints). Reconcile periodically as a fallback and retry
     * unsuccessful connections on the same pass. */
    uint64_t deadline = bm_time_ns() + RETRY_NS;
    uint64_t log_after = 0;
    for (;;) {
        chunk c;
        pthread_mutex_lock(&hub_lock);
        bool look = false;
        while (!m->stopping) {
            const uint64_t now = bm_time_ns();
            look = m->dirty || now >= deadline;
            if (look || m->queued || m->overflow) break;
            const uint64_t ns = deadline - now;
            const struct timespec wait = { (time_t)(ns / RETRY_NS), (long)(ns % RETRY_NS) };
            (void)pthread_cond_timedwait_relative_np(&m->wake, &hub_lock, &wait);
        }
        const bool stopping = m->stopping, lost = m->overflow;
        m->overflow = false;
        c.len = 0;
        if (look) m->dirty = false;
        else if (m->queued) {
            c = m->queue[m->head];
            m->head = (m->head + 1) % QUEUE_CAP;
            m->queued--;
        }
        pthread_mutex_unlock(&hub_lock);
        if (stopping) return;

        if (lost && bm_time_ns() >= log_after) {
            bm_log(BM_LOG_WARN, "CoreMIDI input queue full; dropped incoming MIDI packets");
            log_after = bm_time_ns() + RETRY_NS;
        }
        if (look) {
            const bool changed = refresh(m);
            deadline = bm_time_ns() + RETRY_NS;
            if (changed && m->cfg.on_ports_changed) m->cfg.on_ports_changed(m->cfg.user);
        } else if (c.len) {
            for (int i = 0; i < m->count; i++) {
                const source *s = &m->sources[i];
                if (!s->connected || s->connection != c.connection) continue;
                m->cfg.on_input(m->cfg.user, &s->info, c.time_ns, c.data, c.len);
                break;
            }
        }
    }
}

static int enumerate(bm_midi_backend *b, bm_midi_port_info *out, int max)
{
    if (max < 0 || (max && !out)) return BM_ERR_INVALID;
    coremidi *m = (coremidi *)b;
    pthread_mutex_lock(&hub_lock);
    const bool running = m->run != 0;
    int n = 0;
    for (int i = 0; running && i < m->count; i++) {
        if (m->sources[i].replacing) continue;
        if (n < max) out[n] = m->sources[i].info;
        n++;
    }
    pthread_mutex_unlock(&hub_lock);
    if (running) return n;

    pthread_once(&hub_once, init_client);
    if (client_status != noErr) return BM_ERR_IO;
    source *found = NULL;
    n = scan_sources(&found);
    for (int i = 0; i < n && i < max; i++) out[i] = found[i].info;
    free(found);
    return n;
}

static int stop(bm_midi_backend *b)
{
    coremidi *m = (coremidi *)b;
    if (!m->port) return BM_OK;
    pthread_mutex_lock(&hub_lock);
    coremidi **p = &active;
    while (*p && *p != m) p = &(*p)->next;
    if (*p) *p = m->next;
    m->run = 0;
    m->stopping = true;
    pthread_cond_signal(&m->wake);
    pthread_mutex_unlock(&hub_lock);

    if (m->thread) bm_thread_join(m->thread);
    m->thread = NULL;
    const OSStatus rc = MIDIPortDispose(m->port);
    m->port = 0;
    free(m->sources);
    m->sources = NULL;
    m->count = 0;
    m->dirty = m->stopping = m->overflow = false;
    m->queued = m->head = 0;
    m->cfg = (bm_midi_config){0};
    if (rc != noErr && rc != kMIDIInvalidPort) {
        bm_log(BM_LOG_WARN, "CoreMIDI input port disposal failed (%d)", (int)rc);
        return BM_ERR_IO;
    }
    return BM_OK;
}

static int start(bm_midi_backend *b, const bm_midi_config *cfg)
{
    coremidi *m = (coremidi *)b;
    if (!cfg || !cfg->on_input) return BM_ERR_INVALID;
    if (m->port) return BM_ERR_STATE;
    pthread_once(&hub_once, init_client);
    if (client_status != noErr) return BM_ERR_IO;
    pthread_mutex_lock(&hub_lock);
    const uintptr_t run = ++next_run;
    pthread_mutex_unlock(&hub_lock);

    const OSStatus rc = MIDIInputPortCreate(client, CFSTR("BreadMix input"), read_packets,
                                           (void *)run, &m->port);
    if (rc != noErr) {
        bm_log(BM_LOG_WARN, "CoreMIDI input port creation failed (%d)", (int)rc);
        m->port = 0;
        return BM_ERR_IO;
    }
    m->cfg = *cfg;
    pthread_mutex_lock(&hub_lock);
    m->run = run;
    m->next = active;
    active = m;
    pthread_mutex_unlock(&hub_lock);

    m->serial = 0;
    (void)refresh(m);
    m->thread = bm_thread_create("bm-midi", BM_PRIO_HIGH, worker, m);
    if (m->thread) return BM_OK;
    (void)stop(b);
    return BM_ERR;
}

static void destroy(bm_midi_backend *b)
{
    coremidi *m = (coremidi *)b;
    (void)stop(b);
    pthread_cond_destroy(&m->wake);
    free(m);
}

static const bm_midi_backend_vtbl vtbl = { "coremidi", enumerate, start, stop, destroy };

bm_midi_backend *bm_midi_coremidi_create(void)
{
    coremidi *m = calloc(1, sizeof *m);
    if (!m) return NULL;
    if (pthread_cond_init(&m->wake, NULL) != 0) {
        free(m);
        return NULL;
    }
    m->base.vt = &vtbl;
    return &m->base;
}
