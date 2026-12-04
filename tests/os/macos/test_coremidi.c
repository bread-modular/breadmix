/* Exercise the real CoreMIDI input port and notifications, without hardware. */
#include "bm_test.h"
#include "breadmix/bm_midi.h"
#include "breadmix/bm_platform.h"

#include <CoreMIDI/CoreMIDI.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdatomic.h>
#include <unistd.h>

bm_midi_backend *bm_midi_coremidi_create(void);

#define MS UINT64_C(1000000)
#define WAIT_NS (3000 * MS)

typedef struct sink {
    bm_midi_backend *backend;
    char id[BM_ID_LEN];
    pthread_mutex_t lock;
    pthread_t thread;
    bool have_thread, wrong_thread, present;
    atomic_bool hold_input, in_input;
    int changes, calls, n_cc;
    size_t n_bytes;
    uint8_t bytes[1024], values[8];
    uint64_t time_ns;
    bm_midi_parser parser;
} sink;

static void note_thread(sink *s)
{
    if (!s->have_thread) s->thread = pthread_self();
    else if (!pthread_equal(s->thread, pthread_self())) s->wrong_thread = true;
    s->have_thread = true;
}

static void receive(void *user, const bm_midi_port_info *port, uint64_t when,
                    const uint8_t *bytes, size_t n)
{
    sink *s = user;
    if (strcmp(port->id, s->id) != 0) return;
    pthread_mutex_lock(&s->lock);
    note_thread(s);
    s->calls++;
    s->time_ns = when;
    for (size_t i = 0; i < n; i++) {
        bm_midi_msg msg;
        if (s->n_bytes < sizeof s->bytes) s->bytes[s->n_bytes++] = bytes[i];
        if (bm_midi_parser_feed(&s->parser, bytes[i], &msg) && msg.status == 0xB2 &&
            msg.data1 == 7 && s->n_cc < (int)sizeof s->values)
            s->values[s->n_cc++] = msg.data2;
    }
    pthread_mutex_unlock(&s->lock);
    if (atomic_load(&s->hold_input)) {
        atomic_store(&s->in_input, true);
        while (atomic_load(&s->hold_input)) bm_sleep_ns(MS);
    }
}

static bool listed(bm_midi_backend *b, const char *id, const char *name)
{
    bm_midi_port_info ports[128];
    const int n = b->vt->enumerate(b, ports, (int)(sizeof ports / sizeof ports[0]));
    for (int i = 0; i < n && i < (int)(sizeof ports / sizeof ports[0]); i++)
        if (strcmp(ports[i].id, id) == 0 && (!name || strcmp(ports[i].name, name) == 0)) return true;
    return false;
}

static void changed(void *user)
{
    sink *s = user;
    /* Like bm_midi_control, enumerate inside the callback. */
    const bool present = listed(s->backend, s->id, NULL);
    pthread_mutex_lock(&s->lock);
    note_thread(s);
    if (!present) bm_midi_parser_init(&s->parser);
    s->present = present;
    s->changes++;
    pthread_mutex_unlock(&s->lock);
}

static bool wait_topology(sink *s, int since, bool present)
{
    const uint64_t end = bm_time_ns() + WAIT_NS;
    do {
        pthread_mutex_lock(&s->lock);
        const bool notified = s->changes > since && s->present == present;
        pthread_mutex_unlock(&s->lock);
        if (notified && listed(s->backend, s->id, NULL) == present) return true;
        bm_sleep_ns(MS);
    } while (bm_time_ns() < end);
    return false;
}

static bool wait_bytes(sink *s, size_t n)
{
    const uint64_t end = bm_time_ns() + WAIT_NS;
    do {
        pthread_mutex_lock(&s->lock);
        const bool enough = s->n_bytes >= n;
        pthread_mutex_unlock(&s->lock);
        if (enough) return true;
        bm_sleep_ns(MS);
    } while (bm_time_ns() < end);
    return false;
}

static bool wait_flag(atomic_bool *flag)
{
    const uint64_t end = bm_time_ns() + WAIT_NS;
    while (!atomic_load(flag) && bm_time_ns() < end) bm_sleep_ns(MS);
    return atomic_load(flag);
}

typedef struct stop_job {
    bm_midi_backend *backend;
    atomic_bool entered, returned;
    int status;
} stop_job;

static void stop_worker(void *user)
{
    stop_job *job = user;
    atomic_store(&job->entered, true);
    job->status = job->backend->vt->stop(job->backend);
    atomic_store(&job->returned, true);
}

static OSStatus send_packets(MIDIEndpointRef ref, const uint8_t *a, size_t na,
                             const uint8_t *b, size_t nb)
{
    _Alignas(MIDIPacketList) uint8_t storage[2048];
    MIDIPacketList *list = (MIDIPacketList *)(void *)storage;
    MIDIPacket *p = MIDIPacketListInit(list);
    p = MIDIPacketListAdd(list, sizeof storage, p, mach_absolute_time(), na, a);
    if (p && nb) p = MIDIPacketListAdd(list, sizeof storage, p, mach_absolute_time(), nb, b);
    return p ? MIDIReceived(ref, list) : kMIDIMessageSendErr;
}

BM_TEST(interface)
{
    bm_midi_backend *b = bm_midi_coremidi_create();
    BM_REQUIRE(b);
    BM_CHECK_STR(b->vt->name, "coremidi");
    BM_CHECK_EQ_I(b->vt->enumerate(b, NULL, 1), BM_ERR_INVALID);
    BM_CHECK_EQ_I(b->vt->enumerate(b, NULL, -1), BM_ERR_INVALID);
    BM_CHECK_EQ_I(b->vt->start(b, NULL), BM_ERR_INVALID);
    BM_CHECK_EQ_I(b->vt->start(b, &(bm_midi_config){0}), BM_ERR_INVALID);
    BM_CHECK_EQ_I(b->vt->stop(b), BM_OK);
    b->vt->destroy(b);
}

BM_TEST(virtual_source)
{
    bm_platform_init();
    bm_midi_backend *b = bm_midi_coremidi_create();
    BM_REQUIRE(b);
    MIDIClientRef client = 0;
    MIDIEndpointRef ref = 0;
    sink s = { .backend = b, .lock = PTHREAD_MUTEX_INITIALIZER };
    const bm_midi_config cfg = { receive, changed, &s };
    char tag[BM_NAME_LEN];
    snprintf(tag, sizeof tag, "BreadMix virtual test %d", (int)getpid());
    CFStringRef name = CFStringCreateWithCString(NULL, tag, kCFStringEncodingUTF8);
    SInt32 uid = 0;
    BM_CHECK(name);
    if (!name) goto done;
    OSStatus rc = MIDIClientCreate(CFSTR("BreadMix test sender"), NULL, NULL, &client);
    if (rc == noErr) rc = MIDISourceCreate(client, name, &ref);
    if (rc != noErr) {
        printf("   SKIP virtual CoreMIDI source unavailable (OSStatus %d)\n", (int)rc);
        goto done;
    }
    rc = MIDIObjectGetIntegerProperty(ref, kMIDIPropertyUniqueID, &uid);
    BM_CHECK_EQ_I(rc, noErr);
    if (rc != noErr) goto done;
    snprintf(s.id, sizeof s.id, "coremidi:%d", (int)uid);
    BM_CHECK(listed(b, s.id, tag));
    BM_CHECK(b->vt->enumerate(b, NULL, 0) >= 1);
    const int started = b->vt->start(b, &cfg);
    BM_CHECK_EQ_I(started, BM_OK);
    if (started != BM_OK) goto done;
    BM_CHECK_EQ_I(b->vt->start(b, &cfg), BM_ERR_STATE);

    /* Two native packets, one parser stream, with a realtime message.
     * CoreMIDI requires complete messages and normalizes running status. */
    const uint8_t first[] = { 0xB2, 7, 12 };
    const uint8_t second[] = { 0xF8, 0xB2, 7, 44 };
    uint8_t sysex[300] = { 0xF0 };
    memset(sysex + 1, 0x23, sizeof sysex - 2);
    sysex[sizeof sysex - 1] = 0xF7;
    const uint64_t before = bm_time_ns();
    BM_CHECK_EQ_I(send_packets(ref, first, sizeof first, second, sizeof second), noErr);
    BM_CHECK(wait_bytes(&s, sizeof first + sizeof second));
    pthread_mutex_lock(&s.lock);
    BM_CHECK_EQ_I(s.n_bytes, sizeof first + sizeof second);
    BM_CHECK(memcmp(s.bytes, first, sizeof first) == 0);
    BM_CHECK(memcmp(s.bytes + sizeof first, second, sizeof second) == 0);
    BM_CHECK_EQ_I(s.n_cc, 2);
    BM_CHECK_EQ_I(s.values[0], 12);
    BM_CHECK_EQ_I(s.values[1], 44);
    BM_CHECK(s.time_ns + MS >= before && s.time_ns <= bm_time_ns() + MS);
    BM_CHECK(s.have_thread && !pthread_equal(s.thread, pthread_self()));
    pthread_mutex_unlock(&s.lock);

    BM_CHECK_EQ_I(send_packets(ref, sysex, sizeof sysex, NULL, 0), noErr);
    BM_CHECK(wait_bytes(&s, sizeof first + sizeof second + sizeof sysex));
    pthread_mutex_lock(&s.lock);
    BM_CHECK(memcmp(s.bytes + sizeof first + sizeof second, sysex, sizeof sysex) == 0);
    int changes = s.changes;
    pthread_mutex_unlock(&s.lock);

    BM_CHECK_EQ_I(MIDIEndpointDispose(ref), noErr);
    ref = 0;
    BM_CHECK(wait_topology(&s, changes, false));
    pthread_mutex_lock(&s.lock);
    changes = s.changes;
    pthread_mutex_unlock(&s.lock);
    rc = MIDISourceCreate(client, name, &ref);
    BM_CHECK_EQ_I(rc, noErr);
    if (rc != noErr) goto done;
    rc = MIDIObjectSetIntegerProperty(ref, kMIDIPropertyUniqueID, uid);
    BM_CHECK_EQ_I(rc, noErr);
    if (rc != noErr) goto done;
    BM_CHECK(wait_topology(&s, changes, true));
    BM_CHECK(listed(b, s.id, tag));
    const size_t before_replug = sizeof first + sizeof second + sizeof sysex;
    BM_CHECK_EQ_I(send_packets(ref, first, sizeof first, NULL, 0), noErr);
    BM_CHECK(wait_bytes(&s, before_replug + sizeof first));
    atomic_store(&s.hold_input, true);
    BM_CHECK_EQ_I(send_packets(ref, first, sizeof first, NULL, 0), noErr);
    BM_CHECK(wait_flag(&s.in_input));
    stop_job job = { .backend = b };
    bm_thread *stopper = bm_thread_create("bm-test-stop", BM_PRIO_NORMAL, stop_worker, &job);
    BM_CHECK(stopper);
    if (stopper) {
        BM_CHECK(wait_flag(&job.entered));
        bm_sleep_ns(30 * MS);
        BM_CHECK(!atomic_load(&job.returned));
    }
    atomic_store(&s.hold_input, false);
    if (stopper) {
        bm_thread_join(stopper);
        BM_CHECK_EQ_I(job.status, BM_OK);
    }
    BM_CHECK_EQ_I(b->vt->stop(b), BM_OK);
    const int stopped_calls = s.calls;
    BM_CHECK_EQ_I(send_packets(ref, first, sizeof first, NULL, 0), noErr);
    bm_sleep_ns(30 * MS);
    pthread_mutex_lock(&s.lock);
    BM_CHECK_EQ_I(s.calls, stopped_calls);
    BM_CHECK(!s.wrong_thread);
    s.have_thread = false;
    pthread_mutex_unlock(&s.lock);

    const size_t stopped_bytes = s.n_bytes;
    const int restarted = b->vt->start(b, &cfg);
    BM_CHECK_EQ_I(restarted, BM_OK);
    if (restarted != BM_OK) goto done;
    BM_CHECK_EQ_I(send_packets(ref, first, sizeof first, NULL, 0), noErr);
    BM_CHECK(wait_bytes(&s, stopped_bytes + sizeof first));
    b->vt->destroy(b);    /* implicit stop */
    b = NULL;
    const int destroyed_calls = s.calls;
    BM_CHECK_EQ_I(send_packets(ref, first, sizeof first, NULL, 0), noErr);
    bm_sleep_ns(30 * MS);
    BM_CHECK_EQ_I(s.calls, destroyed_calls);

done:
    if (b) b->vt->destroy(b);
    if (ref) MIDIEndpointDispose(ref);
    if (client) MIDIClientDispose(client);
    if (name) CFRelease(name);
    pthread_mutex_destroy(&s.lock);
}

BM_TEST_MAIN("coremidi", BM_CASE(interface), BM_CASE(virtual_source))
