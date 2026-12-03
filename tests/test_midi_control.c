/*
 * test_midi_control.c - controller mapping and learn through the dummy MIDI
 * backend, with a sink that only writes down what it is told; the taper.
 */
#include "bm_test.h"

#include "breadmix/bm_midi.h"
#include "breadmix/bm_platform.h"
#include "breadmix/bm_util.h"

#include <stdatomic.h>
#include <stdlib.h>

typedef struct spy {
    bm_midi_control *mc;
    int              sets, learns, ports;
    bm_midi_mapping  last_set, last_learned;
    float            value;
    bool             map_what_is_learned;   /* as bm_app does, from inside the callback */
} spy;

static void spy_set(void *user, const bm_midi_mapping *m, float value)
{
    spy *s = user;
    s->sets++;
    s->last_set = *m;
    s->value = value;
}

static void spy_learned(void *user, const bm_midi_mapping *m)
{
    spy *s = user;
    s->learns++;
    s->last_learned = *m;
    if (s->map_what_is_learned) bm_midi_control_set_mappings(s->mc, m, 1);
}

static void spy_ports(void *user)
{
    ((spy *)user)->ports++;
}

typedef struct fixture {
    bm_midi_backend *b;
    spy              s;
} fixture;

static bool setup(fixture *f)
{
    memset(f, 0, sizeof *f);
    f->b = bm_midi_dummy_create();
    const bm_midi_sink sink = { &f->s, spy_set, spy_learned, spy_ports };
    f->s.mc = bm_midi_control_create(f->b, &sink);
    return f->b && f->s.mc && bm_midi_control_start(f->s.mc) == BM_OK;
}

static void teardown(fixture *f)
{
    bm_midi_control_destroy(f->s.mc);
    f->b->vt->destroy(f->b);
}

static void cc(fixture *f, uint32_t port, uint8_t channel, uint8_t number, uint8_t value)
{
    const uint8_t b[] = { (uint8_t)(0xB0 | channel), number, value };
    BM_CHECK_EQ_I(bm_midi_dummy_inject(f->b, port, b, sizeof b), BM_OK);
}

static bm_midi_mapping map(const char *port, uint8_t channel, uint8_t number, bm_strip_kind kind,
                           uint32_t id, bm_param param, uint8_t index)
{
    bm_midi_mapping m;
    memset(&m, 0, sizeof m);
    bm_strlcpy(m.port, port, sizeof m.port);
    m.channel = channel;
    m.cc = number;
    m.strip_kind = (uint8_t)kind;
    m.strip_id = id;
    m.param = (uint8_t)param;
    m.index = index;
    return m;
}

BM_TEST(mapped_controllers)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    const bm_midi_mapping maps[] = {
        map("dummy-midi:0", 0, 7, BM_STRIP_TRACK, 3, BM_PARAM_GAIN, 0),
        map("dummy-midi:0", 0, 16, BM_STRIP_TRACK, 3, BM_PARAM_SEND, 1),
        map("", 0, 7, BM_STRIP_MASTER, 0, BM_PARAM_GAIN, 0),
        map("dummy-midi:1", 4, 20, BM_STRIP_TRACK, 5, BM_PARAM_MUTE, 0),
    };
    BM_CHECK_EQ_I(bm_midi_control_set_mappings(f.s.mc, maps, 4), BM_OK);

    cc(&f, 0, 0, 7, 127);
    BM_CHECK_EQ_I(f.s.sets, 1);
    BM_CHECK_EQ_I(f.s.last_set.strip_kind, BM_STRIP_TRACK);   /* the named port wins */
    BM_CHECK_NEAR(f.s.value, 12.0, 0);
    cc(&f, 1, 0, 7, 0);                                       /* "" = any port */
    BM_CHECK_EQ_I(f.s.last_set.strip_kind, BM_STRIP_MASTER);
    BM_CHECK_NEAR(f.s.value, -60.0, 0);
    cc(&f, 0, 0, 16, 64);
    BM_CHECK_EQ_I(f.s.last_set.param, BM_PARAM_SEND);
    BM_CHECK_EQ_I(f.s.last_set.index, 1);
    cc(&f, 1, 4, 20, 63);
    BM_CHECK_NEAR(f.s.value, 0.0, 0);
    cc(&f, 1, 4, 20, 64);
    BM_CHECK_NEAR(f.s.value, 1.0, 0);
    BM_CHECK_EQ_I(f.s.sets, 5);

    /* Another channel, controller or port: nothing. */
    cc(&f, 0, 1, 7, 1);
    cc(&f, 0, 0, 8, 1);
    cc(&f, 0, 4, 20, 1);
    const uint8_t notes[] = { 0x90, 7, 100, 0xE0, 7, 7, 0xC0, 7 };
    bm_midi_dummy_inject(f.b, 0, notes, sizeof notes);
    BM_CHECK_EQ_I(f.s.sets, 5);

    /* The two ports' streams do not mix: halves of messages on each. */
    const uint8_t a[] = { 0xB0, 7 }, b[] = { 0xB4, 20 }, va[] = { 10 }, vb[] = { 127 };
    bm_midi_dummy_inject(f.b, 0, a, 2);
    bm_midi_dummy_inject(f.b, 1, b, 2);
    bm_midi_dummy_inject(f.b, 0, va, 1);
    BM_CHECK_EQ_I(f.s.last_set.strip_id, 3);
    bm_midi_dummy_inject(f.b, 1, vb, 1);
    BM_CHECK_EQ_I(f.s.last_set.strip_id, 5);
    BM_CHECK_EQ_I(f.s.sets, 7);

    /* No mappings, no effect. */
    BM_CHECK_EQ_I(bm_midi_control_set_mappings(f.s.mc, NULL, 0), BM_OK);
    cc(&f, 0, 0, 7, 1);
    BM_CHECK_EQ_I(f.s.sets, 7);
    BM_CHECK_EQ_I(bm_midi_control_set_mappings(f.s.mc, maps, BM_MAX_MIDI_MAPPINGS + 1), BM_ERR_FULL);
    teardown(&f);
}

BM_TEST(learn)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    bm_midi_mapping t = map("ignored", 9, 99, BM_STRIP_TRACK, 12, BM_PARAM_SEND, 2), got;
    BM_CHECK(!bm_midi_control_learning(f.s.mc, &got));
    BM_CHECK_EQ_I(bm_midi_control_learn(f.s.mc, &t), BM_OK);
    BM_CHECK(bm_midi_control_learning(f.s.mc, &got));
    BM_CHECK_EQ_I(got.strip_id, 12);
    BM_CHECK_STR(got.port, "");

    /* Notes, clocks, mode messages do not count; the first controller does
     * and is not applied itself. */
    const uint8_t other[] = { 0x90, 60, 100, 0xF8, 0xFE, 0xB0, 123, 0, 0xB0, 120, 0 };
    bm_midi_dummy_inject(f.b, 1, other, sizeof other);
    BM_CHECK_EQ_I(f.s.learns, 0);
    f.s.map_what_is_learned = true;
    cc(&f, 1, 5, 21, 77);
    BM_CHECK_EQ_I(f.s.learns, 1);
    BM_CHECK_EQ_I(f.s.sets, 0);
    BM_CHECK(!bm_midi_control_learning(f.s.mc, NULL));
    BM_CHECK_STR(f.s.last_learned.port, "dummy-midi:1");
    BM_CHECK_EQ_I(f.s.last_learned.channel, 5);
    BM_CHECK_EQ_I(f.s.last_learned.cc, 21);
    BM_CHECK_EQ_I(f.s.last_learned.strip_id, 12);
    BM_CHECK_EQ_I(f.s.last_learned.param, BM_PARAM_SEND);
    BM_CHECK_EQ_I(f.s.last_learned.index, 2);

    /* The next move of it works, also when both are in one piece of input. */
    BM_CHECK_EQ_I(bm_midi_control_learn(f.s.mc, &t), BM_OK);
    const uint8_t burst[] = { 0xB2, 30, 1, 30, 2, 30, 3 };
    bm_midi_dummy_inject(f.b, 0, burst, sizeof burst);
    BM_CHECK_EQ_I(f.s.learns, 2);
    BM_CHECK_EQ_I(f.s.sets, 2);
    BM_CHECK_NEAR(f.s.value, bm_cc_to_db(3), 0);

    /* Cancelled; armed twice = the second target; a bad target. */
    BM_CHECK_EQ_I(bm_midi_control_learn(f.s.mc, &t), BM_OK);
    BM_CHECK_EQ_I(bm_midi_control_learn(f.s.mc, NULL), BM_OK);
    BM_CHECK_EQ_I(bm_midi_control_learn(f.s.mc, NULL), BM_OK);
    cc(&f, 0, 3, 3, 3);
    BM_CHECK_EQ_I(f.s.learns, 2);
    bm_midi_control_learn(f.s.mc, &t);
    t.strip_id = 13;
    bm_midi_control_learn(f.s.mc, &t);
    cc(&f, 0, 3, 3, 3);
    BM_CHECK_EQ_I(f.s.last_learned.strip_id, 13);
    t = map("", 0, 0, BM_STRIP_MASTER, 0, BM_PARAM_SOLO, 0);
    BM_CHECK_EQ_I(bm_midi_control_learn(f.s.mc, &t), BM_ERR_INVALID);
    teardown(&f);
}

BM_TEST(life_cycle)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    BM_CHECK_EQ_I(bm_midi_control_start(f.s.mc), BM_ERR_STATE);
    BM_CHECK_EQ_I(bm_midi_control_stop(f.s.mc), BM_OK);
    const uint8_t b[] = { 0xB0, 1, 1 };
    BM_CHECK_EQ_I(bm_midi_dummy_inject(f.b, 0, b, 3), BM_ERR_STATE);
    const bm_midi_mapping t = map("", 0, 0, BM_STRIP_MASTER, 0, BM_PARAM_GAIN, 0);
    BM_CHECK_EQ_I(bm_midi_control_learn(f.s.mc, &t), BM_ERR_UNSUPPORTED);
    BM_CHECK_EQ_I(bm_midi_control_start(f.s.mc), BM_OK);
    BM_CHECK_EQ_I(bm_midi_control_learn(f.s.mc, &t), BM_OK);
    teardown(&f);

    const bm_midi_sink none = { 0 };
    BM_CHECK(bm_midi_control_create(NULL, &none) == NULL);
    const bm_midi_sink sink = { &f.s, spy_set, spy_learned, NULL };
    bm_midi_control *mc = bm_midi_control_create(NULL, &sink);
    BM_REQUIRE(mc);
    BM_CHECK_EQ_I(bm_midi_control_start(mc), BM_ERR_UNSUPPORTED);
    bm_midi_control_destroy(mc);
}

/* A backend whose set of ports the test changes. */
typedef struct plug_backend {
    bm_midi_backend   base;
    bm_midi_config    cfg;
    bm_midi_port_info ports[40];
    int               n;
} plug_backend;

static int plug_enumerate(bm_midi_backend *b, bm_midi_port_info *out, int max)
{
    plug_backend *p = (plug_backend *)b;
    for (int i = 0; i < p->n && i < max; i++) out[i] = p->ports[i];
    return p->n;
}
static int plug_start(bm_midi_backend *b, const bm_midi_config *cfg)
{
    ((plug_backend *)b)->cfg = *cfg;
    return BM_OK;
}
static int plug_stop(bm_midi_backend *b)
{
    (void)b;
    return BM_OK;
}
static void plug_destroy(bm_midi_backend *b)
{
    (void)b;
}

static void feed(plug_backend *p, int port, const uint8_t *b, size_t n)
{
    p->cfg.on_input(p->cfg.user, &p->ports[port], 0, b, n);
}

BM_TEST(unplugged_in_the_middle_of_a_message)
{
    static const bm_midi_backend_vtbl vt = { "plug", plug_enumerate, plug_start, plug_stop,
                                             plug_destroy };
    plug_backend p;
    memset(&p, 0, sizeof p);
    p.base.vt = &vt;
    for (int i = 0; i < 40; i++)
        snprintf(p.ports[i].id, sizeof p.ports[i].id, "plug:%d", i);
    p.n = 2;
    spy s;
    memset(&s, 0, sizeof s);
    const bm_midi_sink sink = { &s, spy_set, spy_learned, spy_ports };
    s.mc = bm_midi_control_create(&p.base, &sink);
    BM_REQUIRE(s.mc && bm_midi_control_start(s.mc) == BM_OK);
    const bm_midi_mapping maps[] = { map("plug:0", 0, 7, BM_STRIP_TRACK, 1, BM_PARAM_GAIN, 0),
                                     map("plug:1", 0, 7, BM_STRIP_TRACK, 2, BM_PARAM_GAIN, 0) };
    bm_midi_control_set_mappings(s.mc, maps, 2);

    const uint8_t half[] = { 0xB0, 7 }, value[] = { 100 }, whole[] = { 0xB0, 7, 5 };
    feed(&p, 0, half, 2);
    feed(&p, 1, half, 2);
    p.n = 1;                                             /* port 1 goes */
    p.cfg.on_ports_changed(p.cfg.user);
    BM_CHECK_EQ_I(s.ports, 1);
    feed(&p, 0, value, 1);                               /* port 0 did not notice */
    BM_CHECK_EQ_I(s.sets, 1);
    p.n = 2;                                             /* port 1 returns */
    p.cfg.on_ports_changed(p.cfg.user);
    feed(&p, 1, value, 1);                               /* not the rest of the old one */
    BM_CHECK_EQ_I(s.sets, 1);
    feed(&p, 1, whole, 3);                               /* its mapping still works */
    BM_CHECK_EQ_I(s.sets, 2);
    BM_CHECK_EQ_I(s.last_set.strip_id, 2);

    /* More ports than there are parsers: nothing breaks. */
    p.n = 40;
    p.cfg.on_ports_changed(p.cfg.user);
    for (int round = 0; round < 3; round++)
        for (int i = 0; i < 40; i++) feed(&p, i, whole, 3);
    BM_CHECK_EQ_I(s.sets, 8);
    bm_midi_control_destroy(s.mc);
}

/* ---- the taper ------------------------------------------------------------- */

/* What the page computes in web/js/levels.js: PROTOCOL.md, 4.1. */
static double page_position_to_db(double x)
{
    return -60.0 + 72.0 * pow(x, 1.0 / 2.0);
}

BM_TEST(taper)
{
    double before = -1000.0;
    for (int v = 0; v <= 127; v++) {
        const double db = (double)bm_midi_cc_to_value(BM_PARAM_GAIN, (uint8_t)v);
        BM_CHECK_NEAR(db, page_position_to_db(v / 127.0), 1e-4);
        BM_CHECK_NEAR(db, (double)bm_midi_cc_to_value(BM_PARAM_SEND, (uint8_t)v), 0);
        BM_CHECK(db > before);
        before = db;
        BM_CHECK_EQ_I(bm_db_to_cc((float)db), v);           /* and back, all 128 */
    }
    BM_CHECK_NEAR(bm_midi_cc_to_value(BM_PARAM_GAIN, 0), -60.0, 0);
    BM_CHECK_NEAR(bm_midi_cc_to_value(BM_PARAM_GAIN, 127), 12.0, 0);

    BM_CHECK_NEAR(bm_midi_cc_to_value(BM_PARAM_PAN, 0), -1.0, 0);
    BM_CHECK_NEAR(bm_midi_cc_to_value(BM_PARAM_PAN, 64), 0.0, 0);
    BM_CHECK_NEAR(bm_midi_cc_to_value(BM_PARAM_PAN, 127), 1.0, 0);
    for (int v = 1; v <= 127; v++)
        BM_CHECK(bm_midi_cc_to_value(BM_PARAM_PAN, (uint8_t)v) >
                 bm_midi_cc_to_value(BM_PARAM_PAN, (uint8_t)(v - 1)));
}

/* ---- two threads --------------------------------------------------------- */

typedef struct mover {
    fixture    *f;
    atomic_bool stop;
} mover;

static void mover_thread(void *arg)
{
    mover *m = arg;
    uint8_t v = 0;
    while (!atomic_load(&m->stop)) {
        const uint8_t b[] = { 0xB0, 7, (uint8_t)(v++ & 0x7F) };
        bm_midi_dummy_inject(m->f->b, 0, b, sizeof b);
    }
}

/* Mappings and learn change while the controller moves (for tsan). */
BM_TEST(changes_while_moving)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    mover m = { .f = &f };
    atomic_init(&m.stop, false);
    bm_thread *t = bm_thread_create("mover", BM_PRIO_NORMAL, mover_thread, &m);
    BM_REQUIRE(t);
    const bm_midi_mapping a = map("dummy-midi:0", 0, 7, BM_STRIP_TRACK, 1, BM_PARAM_GAIN, 0);
    for (int i = 0; i < 2000; i++) {
        bm_midi_control_set_mappings(f.s.mc, &a, (uint32_t)(i & 1));
        if (i % 16 == 0) bm_midi_control_learn(f.s.mc, &a);
        if (i % 64 == 0) bm_sleep_ns(100000);
    }
    atomic_store(&m.stop, true);
    bm_thread_join(t);
    BM_CHECK(f.s.sets > 0 && f.s.learns > 0);
    teardown(&f);
}

BM_TEST_MAIN("midi control",
             BM_CASE(mapped_controllers),
             BM_CASE(learn),
             BM_CASE(life_cycle),
             BM_CASE(unplugged_in_the_middle_of_a_message),
             BM_CASE(taper),
             BM_CASE(changes_while_moving))
