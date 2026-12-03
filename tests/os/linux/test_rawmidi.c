/*
 * test_rawmidi.c - the Linux MIDI backend's real thread on pseudo-devices:
 * named pipes called midiC<card>D<device> in a directory of the test's own,
 * described by a table in place of the control device's ioctls.  What the
 * pipes cannot show is the kernel's side (rawmidi_kernel.c); the last test
 * looks at the machine's own devices and says what it found.
 */
#define _GNU_SOURCE   /* O_CLOEXEC, pipe2 */

#include "bm_test.h"
#include "bm_test_util.h"

#include "../../../src/os/linux/midi/rawmidi.h"
#include "breadmix/bm_midi.h"

#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define CARDS 8

/* ---- the pretended kernel ------------------------------------------------ */

typedef struct fake {
    bm_mutex  *lock;                /* of card_id and n_sub */
    char       dir[512];
    char       card_id[CARDS][16];
    int        n_sub[CARDS];
    atomic_int refuse[CARDS];       /* errno that open_input answers, 0 = open */
    atomic_int opens;
    atomic_int mute;                /* describe() fails for a moment */
} fake;

static bool f_describe(void *user, int card, int device, rawmidi_desc *out)
{
    fake *f = user;
    memset(out, 0, sizeof *out);
    if (card < 0 || card >= CARDS || device != 0 || atomic_load(&f->mute)) return false;
    char id[16];
    bm_mutex_lock(f->lock);
    bm_strlcpy(id, f->card_id[card], sizeof id);
    out->n_sub = f->n_sub[card];
    bm_mutex_unlock(f->lock);
    bm_strlcpy(out->card_id, id, sizeof out->card_id);
    for (int s = 0; s < out->n_sub; s++)
        snprintf(out->name[s], sizeof out->name[s], "%s port %d", id, s + 1);
    return id[0] != '\0';
}

static void node_path(const fake *f, int card, char *out, size_t n)
{
    snprintf(out, n, "%s/midiC%dD0", f->dir, card);
}

static int f_open(void *user, int card, int device, int sub)
{
    fake *f = user;
    (void)device;
    (void)sub;
    atomic_fetch_add(&f->opens, 1);
    const int err = atomic_load(&f->refuse[card]);
    if (err) return -err;
    char path[600];
    node_path(f, card, path, sizeof path);
    const int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    return fd < 0 ? -errno : fd;
}

static uint64_t f_overruns(void *user, int fd)
{
    (void)user;
    (void)fd;
    return 0;
}

/* "Plugs in" a device as card number `card`. */
static void plug(fake *f, int card, const char *card_id, int n_sub)
{
    char path[600];
    bm_mutex_lock(f->lock);
    bm_strlcpy(f->card_id[card], card_id, sizeof f->card_id[card]);
    f->n_sub[card] = n_sub;
    bm_mutex_unlock(f->lock);
    node_path(f, card, path, sizeof path);
    BM_CHECK_EQ_I(mkfifo(path, 0600), 0);
}

/* The device's own end.  It can only be opened once the backend reads. */
static int device_end(const fake *f, int card)
{
    char path[600];
    node_path(f, card, path, sizeof path);
    for (int i = 0; i < 5000; i++) {
        const int fd = open(path, O_WRONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd >= 0) {
            fcntl(fd, F_SETFL, 0);                 /* writing may wait */
            return fd;
        }
        bm_sleep_ns(1000000);
    }
    return -1;
}

static void unplug(fake *f, int card, int fd)
{
    char path[600];
    node_path(f, card, path, sizeof path);
    unlink(path);
    if (fd >= 0) close(fd);
}

/* ---- what arrives -------------------------------------------------------- */

typedef struct sink {
    atomic_int  bytes[CARDS];       /* by the digit in the card id, "Dev<k>" */
    atomic_int  changes;
    atomic_uint last_time;
    atomic_int  order_errors;
    uint8_t     expect[CARDS];
    bool        check_order;
} sink;

static void on_input(void *user, const bm_midi_port_info *port, uint64_t time_ns,
                     const uint8_t *bytes, size_t n)
{
    sink *s = user;
    const int k = port->id[8] - '0';                /* "alsa:Dev3:0" */
    if (k < 0 || k >= CARDS) return;
    for (size_t i = 0; s->check_order && i < n; i++)
        if (bytes[i] != s->expect[k]++) atomic_fetch_add(&s->order_errors, 1);
    atomic_store(&s->last_time, (unsigned)(time_ns / 1000));
    atomic_fetch_add(&s->bytes[k], (int)n);
}

static void on_changed(void *user)
{
    atomic_fetch_add(&((sink *)user)->changes, 1);
}

typedef struct fixture {
    fake             f;
    sink             s;
    bm_midi_backend *b;
} fixture;

static bool setup(fixture *x, uint32_t retry_ms)
{
    memset(x, 0, sizeof *x);
    bm_platform_init();
    bm_log_set_level(BM_LOG_ERROR);
    if (!bm_test_tmpdir(x->f.dir, sizeof x->f.dir, "rawmidi")) return false;
    x->f.lock = bm_mutex_create();
    if (!x->f.lock) return false;
    const rawmidi_kernel k = { x->f.dir, &x->f, f_describe, f_open, f_overruns, 10, retry_ms };
    x->b = rawmidi_create_on(&k);
    return x->b != NULL;
}

static void teardown(fixture *x)
{
    x->b->vt->destroy(x->b);
    bm_mutex_destroy(x->f.lock);
    bm_test_rmtree(x->f.dir);
    bm_log_set_level(BM_LOG_INFO);
}

static bool wait_for(atomic_int *a, int at_least)
{
    for (int i = 0; i < 10000 && atomic_load(a) < at_least; i++) bm_sleep_ns(1000000);
    return atomic_load(a) >= at_least;
}

/* Waits until enumerate() reports exactly these ids and names ("" ends). */
static bool ports_are(fixture *x, const char *const *want)
{
    bm_midi_port_info p[CARDS * 2];
    int n = 0;
    for (int i = 0; i < 10000; i++) {
        n = x->b->vt->enumerate(x->b, p, CARDS * 2);
        int k = 0;
        bool ok = true;
        for (; want[k]; k++)
            ok = ok && k < n && strstr(want[k], p[k].id) == want[k] &&
                 strcmp(want[k] + strlen(p[k].id) + 1, p[k].name) == 0;
        if (ok && k == n) return true;
        bm_sleep_ns(1000000);
    }
    for (int i = 0; i < n; i++) fprintf(stderr, "    port %s|%s\n", p[i].id, p[i].name);
    return false;
}
#define PORTS(x, ...) ports_are((x), (const char *const[]){ __VA_ARGS__, NULL })
#define NO_PORTS(x)   ports_are((x), (const char *const[]){ NULL })

static bm_midi_config config(sink *s)
{
    const bm_midi_config c = { on_input, on_changed, s };
    return c;
}

/* ---- tests --------------------------------------------------------------- */

BM_TEST(several_at_once)
{
    fixture x;
    BM_REQUIRE(setup(&x, 2000));
    plug(&x.f, 2, "Dev2", 1);
    plug(&x.f, 1, "Dev1", 1);
    BM_CHECK(PORTS(&x, "alsa:Dev1:0|Dev1 port 1", "alsa:Dev2:0|Dev2 port 1"));   /* not started */
    const bm_midi_config c = config(&x.s);
    BM_REQUIRE(x.b->vt->start(x.b, &c) == BM_OK);
    BM_CHECK_EQ_I(x.b->vt->start(x.b, &c), BM_ERR_STATE);
    BM_CHECK(PORTS(&x, "alsa:Dev1:0|Dev1 port 1", "alsa:Dev2:0|Dev2 port 1"));

    const int d1 = device_end(&x.f, 1), d2 = device_end(&x.f, 2);
    BM_REQUIRE(d1 >= 0 && d2 >= 0);
    x.s.check_order = true;
    uint8_t chunk[300];
    enum { CHUNKS = 3000 };
    uint8_t v = 0;
    for (int i = 0; i < CHUNKS; i++) {
        for (size_t k = 0; k < sizeof chunk; k++) chunk[k] = v++;
        BM_CHECK_EQ_I(write(d1, chunk, sizeof chunk), sizeof chunk);
        BM_CHECK_EQ_I(write(d2, chunk, sizeof chunk), sizeof chunk);
    }
    BM_CHECK(wait_for(&x.s.bytes[1], CHUNKS * 300));
    BM_CHECK(wait_for(&x.s.bytes[2], CHUNKS * 300));
    BM_CHECK_EQ_I(atomic_load(&x.s.order_errors), 0);
    BM_CHECK_EQ_I(atomic_load(&x.s.changes), 0);

    /* Stop in the middle of input; nothing arrives afterwards. */
    BM_CHECK_EQ_I(write(d1, chunk, sizeof chunk), sizeof chunk);
    BM_CHECK_EQ_I(x.b->vt->stop(x.b), BM_OK);
    const int after = atomic_load(&x.s.bytes[1]);
    bm_sleep_ns(20000000);
    BM_CHECK_EQ_I(atomic_load(&x.s.bytes[1]), after);
    BM_CHECK_EQ_I(x.b->vt->stop(x.b), BM_OK);
    close(d1);
    close(d2);
    BM_CHECK_EQ_I(x.b->vt->start(x.b, &c), BM_OK);            /* and again */
    teardown(&x);
}

BM_TEST(sockets_of_one_box)
{
    fixture x;
    BM_REQUIRE(setup(&x, 2000));
    plug(&x.f, 3, "Dev3", 2);
    const bm_midi_config c = config(&x.s);
    BM_REQUIRE(x.b->vt->start(x.b, &c) == BM_OK);
    BM_CHECK(PORTS(&x, "alsa:Dev3:0|Dev3 port 1", "alsa:Dev3:0:1|Dev3 port 2"));
    teardown(&x);
}

/* A controller mapped through the real control module, unplugged, plugged in
 * again as another card number, with another device around. */
typedef struct moves {
    atomic_int n;
    float      last;
} moves;

static void mv_set(void *user, const bm_midi_mapping *m, float value)
{
    (void)m;
    moves *v = user;
    v->last = value;
    atomic_fetch_add(&v->n, 1);
}
static void mv_learned(void *user, const bm_midi_mapping *m)
{
    (void)user;
    (void)m;
}

BM_TEST(replug_keeps_the_mapping)
{
    fixture x;
    BM_REQUIRE(setup(&x, 2000));
    moves v;
    memset(&v, 0, sizeof v);
    const bm_midi_sink snk = { &v, mv_set, mv_learned, NULL };
    bm_midi_control *mc = bm_midi_control_create(x.b, &snk);
    BM_REQUIRE(mc);
    bm_midi_mapping m;
    memset(&m, 0, sizeof m);
    bm_strlcpy(m.port, "alsa:Dev5:0", sizeof m.port);
    m.cc = 7;
    m.strip_id = 1;
    bm_midi_control_set_mappings(mc, &m, 1);
    BM_REQUIRE(bm_midi_control_start(mc) == BM_OK);
    BM_CHECK(NO_PORTS(&x));

    const uint8_t cc[] = { 0xB0, 7, 127 };
    plug(&x.f, 1, "Dev5", 1);                                  /* after start */
    BM_CHECK(PORTS(&x, "alsa:Dev5:0|Dev5 port 1"));
    int d = device_end(&x.f, 1);
    BM_CHECK_EQ_I(write(d, cc, 3), 3);
    BM_CHECK(wait_for(&v.n, 1));
    BM_CHECK_NEAR(v.last, 12.0, 0);

    BM_CHECK_EQ_I(write(d, cc, 2), 2);                         /* half a message, then gone */
    bm_sleep_ns(5000000);
    unplug(&x.f, 1, d);
    BM_CHECK(NO_PORTS(&x));
    for (int round = 0; round < 10; round++) {
        const int card = 2 + round % 3;
        plug(&x.f, card, "Dev5", 1);
        d = device_end(&x.f, card);
        BM_REQUIRE(d >= 0);
        BM_CHECK(PORTS(&x, "alsa:Dev5:0|Dev5 port 1"));
        if (round == 4) plug(&x.f, 6, "Dev6", 1);
        BM_CHECK_EQ_I(write(d, cc, 3), 3);
        BM_CHECK(wait_for(&v.n, 2 + round));
        unplug(&x.f, card, d);
        if (round == 4) {
            BM_CHECK(PORTS(&x, "alsa:Dev6:0|Dev6 port 1"));
            unplug(&x.f, 6, -1);
        }
        BM_CHECK(NO_PORTS(&x));
    }
    BM_CHECK_EQ_I(atomic_load(&v.n), 11);
    bm_midi_control_destroy(mc);
    teardown(&x);
}

BM_TEST(refused_ports_are_tried_again)
{
    fixture x;
    BM_REQUIRE(setup(&x, 100));
    plug(&x.f, 1, "Dev1", 1);
    atomic_store(&x.f.refuse[1], EBUSY);
    const bm_midi_config c = config(&x.s);
    BM_REQUIRE(x.b->vt->start(x.b, &c) == BM_OK);
    BM_CHECK(PORTS(&x, "alsa:Dev1:0|Dev1 port 1 (in use)"));
    atomic_store(&x.f.refuse[1], 0);                           /* the other program ended */
    BM_CHECK(PORTS(&x, "alsa:Dev1:0|Dev1 port 1"));
    BM_CHECK(atomic_load(&x.s.changes) >= 1);
    teardown(&x);

    /* udev sets the permissions a moment after the node appears: the change
     * is noticed, not waited for. */
    BM_REQUIRE(setup(&x, 60000));
    BM_REQUIRE(x.b->vt->start(x.b, &c) == BM_OK);
    atomic_store(&x.f.refuse[4], EACCES);
    plug(&x.f, 4, "Dev4", 1);
    BM_CHECK(PORTS(&x, "alsa:Dev4:0|Dev4 port 1 (no permission)"));
    atomic_store(&x.f.refuse[4], 0);
    char path[600];
    node_path(&x.f, 4, path, sizeof path);
    BM_CHECK_EQ_I(chmod(path, 0660), 0);
    BM_CHECK(PORTS(&x, "alsa:Dev4:0|Dev4 port 1"));
    teardown(&x);
}

/* A control device that does not answer for a moment (no descriptor left, the
 * permissions being changed) must not cost a port that works. */
BM_TEST(a_working_port_survives_a_failed_look)
{
    fixture x;
    BM_REQUIRE(setup(&x, 50));
    plug(&x.f, 1, "Dev1", 1);
    const bm_midi_config c = config(&x.s);
    BM_REQUIRE(x.b->vt->start(x.b, &c) == BM_OK);
    const int d = device_end(&x.f, 1);
    BM_REQUIRE(d >= 0);
    atomic_store(&x.f.mute, 1);
    char path[600];
    node_path(&x.f, 1, path, sizeof path);
    BM_CHECK_EQ_I(chmod(path, 0660), 0);                       /* a look */
    bm_sleep_ns(200000000);
    const uint8_t cc[] = { 0xB0, 7, 1 };
    BM_CHECK_EQ_I(write(d, cc, 3), 3);
    BM_CHECK(wait_for(&x.s.bytes[1], 3));
    BM_CHECK(PORTS(&x, "alsa:Dev1:0|Dev1 port 1"));
    atomic_store(&x.f.mute, 0);
    BM_CHECK(PORTS(&x, "alsa:Dev1:0|Dev1 port 1"));
    /* Really gone while nothing answers: noticed all the same. */
    atomic_store(&x.f.mute, 1);
    unplug(&x.f, 1, d);
    BM_CHECK(NO_PORTS(&x));
    teardown(&x);
}

/* The directory itself may come and go (no sound card at all). */
BM_TEST(no_directory)
{
    fixture x;
    BM_REQUIRE(setup(&x, 20));
    BM_REQUIRE(rmdir(x.f.dir) == 0);
    const bm_midi_config c = config(&x.s);
    BM_REQUIRE(x.b->vt->start(x.b, &c) == BM_OK);
    BM_CHECK(NO_PORTS(&x));
    BM_REQUIRE(mkdir(x.f.dir, 0700) == 0);
    plug(&x.f, 1, "Dev1", 1);
    BM_CHECK(PORTS(&x, "alsa:Dev1:0|Dev1 port 1"));
    const int d = device_end(&x.f, 1);
    unplug(&x.f, 1, d);
    BM_CHECK(NO_PORTS(&x));
    BM_REQUIRE(rmdir(x.f.dir) == 0);
    bm_sleep_ns(50000000);
    BM_REQUIRE(mkdir(x.f.dir, 0700) == 0);
    plug(&x.f, 2, "Dev2", 1);
    BM_CHECK(PORTS(&x, "alsa:Dev2:0|Dev2 port 1"));
    teardown(&x);
}

static double cpu_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
    return (double)ts.tv_sec * 1e3 + (double)ts.tv_nsec / 1e6;
}

BM_TEST(sleeps_when_nothing_moves)
{
    fixture x;
    BM_REQUIRE(setup(&x, 2000));
    plug(&x.f, 1, "Dev1", 1);
    plug(&x.f, 2, "Dev2", 1);
    const bm_midi_config c = config(&x.s);
    BM_REQUIRE(x.b->vt->start(x.b, &c) == BM_OK);
    const int d = device_end(&x.f, 1);
    BM_REQUIRE(d >= 0);

    double before = cpu_ms();
    bm_sleep_ns(1000000000);
    const double idle = cpu_ms() - before;
    BM_CHECK(idle < 20.0);

    /* And with a port that refuses, one attempt per two seconds. */
    atomic_store(&x.f.refuse[2], EBUSY);
    unplug(&x.f, 2, -1);
    BM_CHECK(PORTS(&x, "alsa:Dev1:0|Dev1 port 1"));
    plug(&x.f, 2, "Dev2", 1);
    BM_CHECK(PORTS(&x, "alsa:Dev1:0|Dev1 port 1", "alsa:Dev2:0|Dev2 port 1 (in use)"));
    bm_sleep_ns(50000000);
    const int opens = atomic_load(&x.f.opens);
    before = cpu_ms();
    bm_sleep_ns(1000000000);
    const double refused = cpu_ms() - before;
    BM_CHECK(atomic_load(&x.f.opens) - opens <= 1);
    BM_CHECK(refused < 20.0);

    /* How long a byte takes from the device to the callback. */
    uint32_t worst = 0;
    uint64_t sum = 0;
    enum { ROUNDS = 500 };
    for (int i = 0; i < ROUNDS; i++) {
        const uint8_t cc[] = { 0xB0, 7, 1 };
        const int have = atomic_load(&x.s.bytes[1]);
        const uint32_t t0 = (uint32_t)(bm_time_ns() / 1000);
        if (write(d, cc, 3) != 3 || !wait_for(&x.s.bytes[1], have + 3)) break;
        const uint32_t us = (uint32_t)atomic_load(&x.s.last_time) - t0;
        sum += us;
        if (us > worst) worst = us;
    }
    printf("   CPU time in 1 s: %.2f ms idle, %.2f ms with a refused port; device to callback: "
           "mean %.0f us, worst %u us\n", idle, refused, (double)sum / ROUNDS, (unsigned)worst);
    close(d);
    teardown(&x);
}

/* The machine's own devices, through the real kernel interface. */
BM_TEST(this_machine)
{
    bm_midi_backend *b = bm_midi_rawmidi_create();
    BM_REQUIRE(b);
    bm_midi_port_info p[32];
    const int n = b->vt->enumerate(b, p, 32);
    BM_CHECK(n >= 0);
    sink s;
    memset(&s, 0, sizeof s);
    const bm_midi_config c = config(&s);
    BM_CHECK_EQ_I(b->vt->start(b, &c), BM_OK);
    BM_CHECK_EQ_I(b->vt->enumerate(b, p, 32), n);
    if (n == 0) printf("   no raw MIDI device on this machine: the kernel side is NOT tested\n");
    for (int i = 0; i < n && i < 32; i++) printf("   MIDI input %s  %s\n", p[i].id, p[i].name);
    b->vt->destroy(b);
}

BM_TEST_MAIN("rawmidi",
             BM_CASE(several_at_once),
             BM_CASE(sockets_of_one_box),
             BM_CASE(replug_keeps_the_mapping),
             BM_CASE(refused_ports_are_tried_again),
             BM_CASE(a_working_port_survives_a_failed_look),
             BM_CASE(no_directory),
             BM_CASE(sleeps_when_nothing_moves),
             BM_CASE(this_machine))
