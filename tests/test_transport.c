/*
 * Unit tests for the transport's state machine (bm_transport.h) and the
 * session timeline.
 *
 * The machine is driven the way bm_app drives it, against a simulated
 * engine that behaves like src/engine/engine.c: commands take effect a
 * block later, in order; a record is ignored unless stopped, a play while
 * recording, a stop when stopped; a stop while playing takes a few blocks
 * (the fade); a take that ends stops the transport by itself.  The
 * simulation checks what the real system relies on: nothing is located
 * (the reader's ring refilled) unless the engine is stopped with nothing
 * on its way, and every recording is finished exactly once.
 */
#include "bm_test.h"

#include "breadmix/bm_transport.h"

#include <stdlib.h>

#define B 256u

typedef struct sim_cmd {
    bm_tp_do    what;
    bm_frames_t frame;
    uint32_t    epoch;
} sim_cmd;

typedef struct sim_evt {
    bm_transport_state state;
    bm_frames_t        frame;
    bool               by_itself;
} sim_evt;

typedef struct sim {
    /* the engine */
    bm_transport_state state;
    bm_frames_t pos, start;
    uint32_t    epoch;
    int         stopping;          /* blocks until a commanded stop is done; -1 = not stopping */
    sim_cmd     q[64];
    int         qn;
    sim_evt     ev[256];
    int         evn;
    /* the disk side: what was located */
    uint32_t    open_take, loc_take;
    bm_frames_t loc_frame;
    uint32_t    loc_epoch;
    int         loc_wait;          /* WAITs until it is ready */
    /* what bm_app would have done */
    uint32_t    recordings, finished;
    bm_frames_t rec_len, finished_len;
    /* knobs */
    uint64_t    rng;
    int         fail_send_pct, fail_locate_pct, max_ready_wait, max_fade_blocks;
    bm_frames_t take_len[8];
    /* violations */
    int         bad;
    uint32_t    plays, locates, stops;
} sim;

static uint32_t rnd(sim *s, uint32_t n)
{
    s->rng = s->rng * 6364136223846793005ull + 1442695040888963407ull;
    return n ? (uint32_t)(s->rng >> 33) % n : 0;
}

static void sim_init(sim *s, uint64_t seed)
{
    memset(s, 0, sizeof *s);
    s->state = BM_TRANSPORT_STOPPED;
    s->stopping = -1;
    s->rng = seed;
    s->max_fade_blocks = 2;
    for (int i = 0; i < 8; i++) s->take_len[i] = (bm_frames_t)(40 + 25 * i) * B;
}

static void sim_emit(sim *s, bm_frames_t frame, bool by_itself)
{
    if (s->evn == 256) {
        s->bad++;
        return;
    }
    s->ev[s->evn++] = (sim_evt){ s->state, frame, by_itself };
}

/* One block of the engine. */
static void sim_block(sim *s)
{
    for (int i = 0; i < s->qn; i++) {
        const sim_cmd *c = &s->q[i];
        switch (c->what) {
        case BM_TP_RECORD:
            if (s->state != BM_TRANSPORT_STOPPED) {
                s->bad++;                       /* the machine must never send this */
                break;
            }
            s->state = BM_TRANSPORT_RECORDING;
            s->pos = 0;
            s->recordings++;
            sim_emit(s, 0, false);
            break;
        case BM_TP_PLAY:
            if (s->state != BM_TRANSPORT_STOPPED) {
                s->bad++;
                break;
            }
            /* It must be the play that was located, on the take that is open. */
            if (c->epoch != s->loc_epoch || c->frame != s->loc_frame || s->open_take != s->loc_take)
                s->bad++;
            s->state = BM_TRANSPORT_PLAYING;
            s->pos = s->start = c->frame;
            s->epoch = c->epoch;
            s->plays++;
            sim_emit(s, s->pos, false);
            break;
        case BM_TP_STOP:
            if (s->state == BM_TRANSPORT_STOPPED) break;      /* ignored: no event */
            if (s->state == BM_TRANSPORT_PLAYING) {
                if (s->stopping < 0) s->stopping = (int)rnd(s, (uint32_t)s->max_fade_blocks + 1);
            } else {
                s->rec_len = s->pos;
                s->state = BM_TRANSPORT_STOPPED;
                sim_emit(s, s->pos, false);
            }
            break;
        default:
            s->bad++;
        }
    }
    s->qn = 0;

    if (s->state == BM_TRANSPORT_STOPPED) return;
    s->pos += B;
    if (s->state == BM_TRANSPORT_PLAYING) {
        const bool ended = s->pos >= s->take_len[s->open_take & 7];
        if (ended || s->stopping == 0) {
            const bool commanded = s->stopping >= 0;
            s->state = BM_TRANSPORT_STOPPED;
            s->stopping = -1;
            sim_emit(s, s->pos, !commanded);
        } else if (s->stopping > 0) {
            s->stopping--;
        }
    }
}

typedef struct rig {
    bm_tp t;
    sim   s;
    bm_frames_t stopped_at;        /* where the engine last stopped a play by command */
    uint32_t    stopped_take;
    bool        have_stopped_at;
} rig;

/* What bm_app does with its lock held: take the engine's events, then do
 * what the machine asks until it asks for nothing (or cannot go on). */
static void run(rig *r)
{
    sim *s = &r->s;
    for (int i = 0; i < s->evn; i++) {
        bm_tp_result res;
        if (s->ev[i].state == BM_TRANSPORT_STOPPED && !s->ev[i].by_itself &&
            r->t.engine == BM_TRANSPORT_PLAYING) {
            r->stopped_at = s->ev[i].frame;
            r->stopped_take = s->open_take;
            r->have_stopped_at = true;
        }
        bm_tp_event(&r->t, s->ev[i].state, s->ev[i].frame, s->ev[i].by_itself, &res);
        if (res.finish_take) {
            s->finished++;
            s->finished_len = res.take_frames;
            if (res.take_frames != s->rec_len) s->bad++;
        }
    }
    s->evn = 0;

    for (int guard = 0; guard < 16; guard++) {
        bm_tp_step st;
        bm_tp_next(&r->t, &st);
        const bool idle = s->state == BM_TRANSPORT_STOPPED && s->qn == 0;
        switch (st.what) {
        case BM_TP_NOTHING:
            return;
        case BM_TP_STOP:
        case BM_TP_RECORD:
        case BM_TP_PLAY: {
            if (st.what != BM_TP_STOP && !idle) s->bad++;      /* only from a real stop */
            const bool ok = s->qn < 64 && (int)rnd(s, 100) >= s->fail_send_pct;
            if (ok) s->q[s->qn++] = (sim_cmd){ st.what, st.frame, st.epoch };
            if (ok && st.what == BM_TP_STOP) s->stops++;
            bm_tp_sent(&r->t, &st, ok);
            if (!ok) return;
            break;
        }
        case BM_TP_LOCATE:
            /* The ring is refilled: nobody may be reading or about to. */
            if (!idle) s->bad++;
            if ((int)rnd(s, 100) < s->fail_locate_pct) {
                bm_tp_located(&r->t, &st, BM_ERR_NOT_FOUND);
                break;
            }
            s->open_take = st.take;
            s->loc_take = st.take;
            s->loc_frame = st.frame;
            s->loc_epoch = st.epoch;
            s->loc_wait = (int)rnd(s, (uint32_t)s->max_ready_wait + 1);
            s->locates++;
            bm_tp_located(&r->t, &st, BM_OK);
            break;
        case BM_TP_WAIT:
            if (!idle) s->bad++;
            if (s->loc_wait > 0) {
                s->loc_wait--;
                bm_tp_ready(&r->t, false);
                return;
            }
            bm_tp_ready(&r->t, true);
            break;
        }
    }
    s->bad++;                                   /* it went round in circles */
}

/* Lets everything come to rest and checks that it did, and where. */
static void settle(rig *r)
{
    for (int i = 0; i < 400; i++) {
        run(r);
        if (bm_tp_settled(&r->t) && r->s.qn == 0 && r->s.evn == 0) break;
        sim_block(&r->s);
    }
    run(r);
    BM_CHECK(bm_tp_settled(&r->t));
    BM_CHECK_EQ_I(r->s.state, r->t.want);
    BM_CHECK_EQ_I(bm_tp_shown(&r->t), r->t.want);
    BM_CHECK_EQ_I(r->s.qn, 0);
    if (r->t.want == BM_TRANSPORT_PLAYING) {
        BM_CHECK_EQ_U(r->s.epoch, r->t.epoch);
        BM_CHECK_EQ_U(r->s.open_take, r->t.take);
        BM_CHECK_EQ_U(r->s.start, r->t.frame);
        BM_CHECK(bm_tp_engine_has_position(&r->t));
    } else if (r->t.want == BM_TRANSPORT_STOPPED) {
        BM_CHECK(bm_tp_idle(&r->t));
    }
    BM_CHECK_EQ_U(r->s.finished, r->s.recordings - (r->s.state == BM_TRANSPORT_RECORDING ? 1u : 0u));
    BM_CHECK_EQ_I(r->s.bad, 0);
}

static void rig_init(rig *r, uint64_t seed)
{
    memset(r, 0, sizeof *r);
    bm_tp_init(&r->t);
    sim_init(&r->s, seed);
}

static void blocks(rig *r, int n)
{
    for (int i = 0; i < n; i++) {
        sim_block(&r->s);
        run(r);
    }
}

BM_TEST(play_stop_and_position)
{
    rig r;
    rig_init(&r, 1);
    BM_CHECK(bm_tp_idle(&r.t) && bm_tp_settled(&r.t));
    BM_CHECK_EQ_I(bm_tp_shown(&r.t), BM_TRANSPORT_STOPPED);

    /* Seeking while stopped only moves the position: nothing is sent. */
    BM_CHECK_EQ_I(bm_tp_seek(&r.t, 2, 10 * B), BM_OK);
    run(&r);
    BM_CHECK_EQ_I(r.s.qn, 0);
    BM_CHECK_EQ_U(r.s.locates, 0);
    BM_CHECK(bm_tp_idle(&r.t));
    BM_CHECK_EQ_U(r.t.take, 2);
    BM_CHECK_EQ_U(r.t.frame, 10 * B);

    /* Play: shown at once, the engine follows. */
    BM_CHECK_EQ_I(bm_tp_play(&r.t, 2, 10 * B), BM_OK);
    BM_CHECK_EQ_I(bm_tp_shown(&r.t), BM_TRANSPORT_PLAYING);
    BM_CHECK(!bm_tp_settled(&r.t) && !bm_tp_engine_has_position(&r.t));
    run(&r);
    BM_CHECK_EQ_U(r.s.locates, 1);
    BM_CHECK_EQ_I(r.s.qn, 1);                          /* PLAY is on its way */
    BM_CHECK_EQ_I(r.s.state, BM_TRANSPORT_STOPPED);
    settle(&r);
    BM_CHECK_EQ_I(r.s.state, BM_TRANSPORT_PLAYING);
    BM_CHECK_EQ_U(r.s.start, 10 * B);

    /* Stop: the position is where the engine stopped. */
    blocks(&r, 5);
    BM_CHECK_EQ_I(bm_tp_stop(&r.t), BM_OK);
    BM_CHECK_EQ_I(bm_tp_shown(&r.t), BM_TRANSPORT_STOPPED);
    settle(&r);
    BM_REQUIRE(r.have_stopped_at);
    BM_CHECK_EQ_U(r.t.frame, r.stopped_at);
    BM_CHECK(r.t.frame >= 15 * B);
    BM_CHECK_EQ_U(r.t.take, 2);
    BM_CHECK_EQ_I(bm_tp_stop(&r.t), BM_OK);            /* again: nothing happens */
    run(&r);
    BM_CHECK_EQ_I(r.s.qn, 0);
}

BM_TEST(seek_while_playing_is_stop_locate_play)
{
    rig r;
    rig_init(&r, 2);
    r.s.max_ready_wait = 3;
    BM_CHECK_EQ_I(bm_tp_play(&r.t, 1, 0), BM_OK);
    settle(&r);
    const uint32_t plays = r.s.plays;

    BM_CHECK_EQ_I(bm_tp_seek(&r.t, 1, 20 * B), BM_OK);
    BM_CHECK_EQ_I(bm_tp_shown(&r.t), BM_TRANSPORT_PLAYING);   /* never shown as stopped */
    run(&r);
    BM_CHECK_EQ_U(r.s.locates, 1);                     /* not before the engine has stopped */
    for (int i = 0; i < 40 && !bm_tp_settled(&r.t); i++) {
        sim_block(&r.s);
        run(&r);
        BM_CHECK_EQ_I(bm_tp_shown(&r.t), BM_TRANSPORT_PLAYING);
    }
    settle(&r);
    BM_CHECK_EQ_U(r.s.plays, plays + 1);
    BM_CHECK_EQ_U(r.s.start, 20 * B);

    /* Five seeks before the engine has seen the first: one more play, at
     * the last position, on the take asked for last. */
    for (uint32_t k = 1; k <= 5; k++) BM_CHECK_EQ_I(bm_tp_seek(&r.t, k, k * 3 * B), BM_OK);
    settle(&r);
    BM_CHECK_EQ_U(r.s.plays, plays + 2);
    BM_CHECK_EQ_U(r.s.start, 15 * B);
    BM_CHECK_EQ_U(r.s.open_take, 5);

    /* Seek, then stop before it got anywhere: stopped at the seek target. */
    BM_CHECK_EQ_I(bm_tp_seek(&r.t, 3, 7 * B), BM_OK);
    BM_CHECK_EQ_I(bm_tp_stop(&r.t), BM_OK);
    settle(&r);
    BM_CHECK_EQ_U(r.t.take, 3);
    BM_CHECK_EQ_U(r.t.frame, 7 * B);
    BM_CHECK_EQ_U(r.s.plays, plays + 2);

    /* Stop, then play before the stop was confirmed. */
    BM_CHECK_EQ_I(bm_tp_play(&r.t, 3, 7 * B), BM_OK);
    settle(&r);
    BM_CHECK_EQ_I(bm_tp_stop(&r.t), BM_OK);
    run(&r);
    BM_CHECK_EQ_I(bm_tp_play(&r.t, 4, B), BM_OK);
    settle(&r);
    BM_CHECK_EQ_I(r.s.state, BM_TRANSPORT_PLAYING);
    BM_CHECK_EQ_U(r.s.open_take, 4);
}

BM_TEST(no_overdubbing)
{
    rig r;
    rig_init(&r, 3);

    /* Record only from a full stop. */
    BM_CHECK_EQ_I(bm_tp_play(&r.t, 1, 0), BM_OK);
    BM_CHECK_EQ_I(bm_tp_record(&r.t), BM_ERR_STATE);           /* play wanted */
    settle(&r);
    BM_CHECK_EQ_I(bm_tp_record(&r.t), BM_ERR_STATE);           /* playing */
    BM_CHECK_EQ_I(bm_tp_stop(&r.t), BM_OK);
    BM_CHECK_EQ_I(bm_tp_record(&r.t), BM_ERR_STATE);           /* stop not confirmed yet */
    run(&r);
    BM_CHECK_EQ_I(bm_tp_record(&r.t), BM_ERR_STATE);
    settle(&r);
    BM_CHECK_EQ_I(bm_tp_record(&r.t), BM_OK);
    BM_CHECK_EQ_I(bm_tp_shown(&r.t), BM_TRANSPORT_RECORDING);

    /* While a recording is wanted, starting or running: no play, no seek,
     * no second record. */
    BM_CHECK_EQ_I(bm_tp_play(&r.t, 1, 0), BM_ERR_STATE);
    BM_CHECK_EQ_I(bm_tp_record(&r.t), BM_ERR_STATE);
    run(&r);
    BM_CHECK_EQ_I(bm_tp_seek(&r.t, 1, B), BM_ERR_STATE);
    settle(&r);
    BM_CHECK_EQ_I(r.s.state, BM_TRANSPORT_RECORDING);
    BM_CHECK_EQ_I(bm_tp_play(&r.t, 1, 0), BM_ERR_STATE);
    BM_CHECK_EQ_I(bm_tp_seek(&r.t, 1, B), BM_ERR_STATE);
    blocks(&r, 9);

    /* Stop: still shown as recording until the engine has confirmed, and
     * nothing else may start until then. */
    BM_CHECK_EQ_I(bm_tp_stop(&r.t), BM_OK);
    BM_CHECK_EQ_I(bm_tp_shown(&r.t), BM_TRANSPORT_RECORDING);
    BM_CHECK_EQ_I(bm_tp_play(&r.t, 1, 0), BM_ERR_STATE);
    run(&r);
    BM_CHECK_EQ_I(bm_tp_play(&r.t, 1, 0), BM_ERR_STATE);
    BM_CHECK_EQ_U(r.s.finished, 0);
    settle(&r);
    BM_CHECK_EQ_U(r.s.finished, 1);
    BM_CHECK_EQ_U(r.s.finished_len, r.s.rec_len);
    BM_CHECK_EQ_U(r.s.finished_len, 10 * B);      /* the block it started in and nine more */
    BM_CHECK_EQ_I(bm_tp_shown(&r.t), BM_TRANSPORT_STOPPED);
    BM_CHECK_EQ_I(bm_tp_play(&r.t, 1, 0), BM_OK);
    settle(&r);

    /* A record that cannot be sent is given up, not left pending. */
    BM_CHECK_EQ_I(bm_tp_stop(&r.t), BM_OK);
    settle(&r);
    r.s.fail_send_pct = 100;
    BM_CHECK_EQ_I(bm_tp_record(&r.t), BM_OK);
    run(&r);
    BM_CHECK(bm_tp_idle(&r.t));
    r.s.fail_send_pct = 0;
    settle(&r);
    BM_CHECK_EQ_U(r.s.recordings, 1);
}

BM_TEST(end_of_take_races)
{
    /* The take ends by itself; nothing else going on: stopped, rewound. */
    rig r;
    rig_init(&r, 4);
    const bm_frames_t len = r.s.take_len[1];
    BM_CHECK_EQ_I(bm_tp_play(&r.t, 1, len - 4 * B), BM_OK);
    settle(&r);
    blocks(&r, 6);
    BM_CHECK(bm_tp_idle(&r.t));
    BM_CHECK_EQ_I(r.s.state, BM_TRANSPORT_STOPPED);
    BM_CHECK_EQ_U(r.t.take, 1);
    BM_CHECK_EQ_U(r.t.frame, 0);

    /* The take ends in the very block before a stop arrives: the stop gets
     * no answer, and nothing waits for one. */
    for (int order = 0; order < 2; order++) {
        rig_init(&r, 5 + (uint64_t)order);
        BM_CHECK_EQ_I(bm_tp_play(&r.t, 1, len - 3 * B), BM_OK);
        settle(&r);
        sim_block(&r.s);
        sim_block(&r.s);
        if (order == 0) {
            sim_block(&r.s);                    /* ended; the event is not read yet */
            BM_CHECK_EQ_I(r.s.state, BM_TRANSPORT_STOPPED);
            BM_CHECK_EQ_I(bm_tp_stop(&r.t), BM_OK);
            bm_tp_step st;
            bm_tp_next(&r.t, &st);              /* it still believes the engine plays */
            BM_CHECK_EQ_I(st.what, BM_TP_STOP);
            r.s.q[r.s.qn++] = (sim_cmd){ BM_TP_STOP, 0, 0 };
            bm_tp_sent(&r.t, &st, true);
        } else {
            BM_CHECK_EQ_I(bm_tp_stop(&r.t), BM_OK);
            run(&r);                            /* STOP sent; the take ends during the fade */
            r.s.max_fade_blocks = 5;
        }
        settle(&r);
        BM_CHECK(bm_tp_idle(&r.t));
        BM_CHECK_EQ_I(bm_tp_record(&r.t), BM_OK);      /* nothing is stuck */
        settle(&r);
        BM_CHECK_EQ_I(r.s.state, BM_TRANSPORT_RECORDING);
    }

    /* The take ends while a seek is on its way: the seek wins. */
    rig_init(&r, 8);
    BM_CHECK_EQ_I(bm_tp_play(&r.t, 1, len - 2 * B), BM_OK);
    settle(&r);
    sim_block(&r.s);
    sim_block(&r.s);                            /* ended, unread */
    BM_CHECK_EQ_I(r.s.state, BM_TRANSPORT_STOPPED);
    BM_CHECK_EQ_I(bm_tp_seek(&r.t, 2, 5 * B), BM_OK);
    settle(&r);
    BM_CHECK_EQ_I(r.s.state, BM_TRANSPORT_PLAYING);
    BM_CHECK_EQ_U(r.s.open_take, 2);
    BM_CHECK_EQ_U(r.s.start, 5 * B);
}

BM_TEST(take_that_cannot_be_opened)
{
    rig r;
    rig_init(&r, 9);
    r.s.fail_locate_pct = 100;
    BM_CHECK_EQ_I(bm_tp_play(&r.t, 6, 3 * B), BM_OK);
    run(&r);
    BM_CHECK(bm_tp_idle(&r.t));                 /* the wish to play is over */
    BM_CHECK_EQ_U(r.t.take, 6);                 /* the position stays */
    BM_CHECK_EQ_U(r.t.frame, 3 * B);
    settle(&r);
    BM_CHECK_EQ_U(r.s.plays, 0);

    /* While playing another take: that play stops, and stays stopped. */
    r.s.fail_locate_pct = 0;
    BM_CHECK_EQ_I(bm_tp_play(&r.t, 1, 0), BM_OK);
    settle(&r);
    r.s.fail_locate_pct = 100;
    BM_CHECK_EQ_I(bm_tp_seek(&r.t, 6, 0), BM_OK);
    settle(&r);
    BM_CHECK(bm_tp_idle(&r.t));
    BM_CHECK_EQ_I(r.s.state, BM_TRANSPORT_STOPPED);
}

BM_TEST(lost_event_is_made_good)
{
    rig r;
    rig_init(&r, 10);
    BM_CHECK_EQ_I(bm_tp_play(&r.t, 1, 0), BM_OK);
    settle(&r);
    BM_CHECK_EQ_I(bm_tp_stop(&r.t), BM_OK);
    run(&r);
    for (int i = 0; i < 8; i++) sim_block(&r.s);
    BM_CHECK_EQ_I(r.s.state, BM_TRANSPORT_STOPPED);
    r.s.evn = 0;                                /* the event never arrives */
    run(&r);
    BM_CHECK(!bm_tp_settled(&r.t));             /* still waiting */
    bm_tp_result res;
    bm_tp_resync(&r.t, r.s.state, r.s.pos, &res);
    BM_CHECK(bm_tp_idle(&r.t));
    BM_CHECK_EQ_U(r.t.frame, r.s.pos);

    /* The same for a recording: its take is finished all the same. */
    BM_CHECK_EQ_I(bm_tp_record(&r.t), BM_OK);
    settle(&r);
    blocks(&r, 4);
    BM_CHECK_EQ_I(bm_tp_stop(&r.t), BM_OK);
    run(&r);
    sim_block(&r.s);
    r.s.evn = 0;
    bm_tp_resync(&r.t, r.s.state, r.s.pos, &res);
    BM_CHECK(res.finish_take);
    BM_CHECK_EQ_U(res.take_frames, 5 * B);
    BM_CHECK(bm_tp_idle(&r.t));
}

/* Commands in any order, from several users at once, with sends that fail,
 * takes that cannot be opened, a slow disk and takes that end. */
BM_TEST(random_commands_never_break_it)
{
    uint64_t total_cmds = 0, total_plays = 0, total_recs = 0, total_locates = 0;
    const int failures_before = bm_test_failures_;
    for (uint64_t seed = 1; seed <= 400; seed++) {
        rig r;
        rig_init(&r, seed * 7919);
        sim *s = &r.s;
        s->fail_send_pct = seed % 4 == 0 ? 3 : 0;
        s->fail_locate_pct = seed % 5 == 0 ? 4 : 0;
        s->max_ready_wait = (int)(seed % 6);
        s->max_fade_blocks = (int)(seed % 4);

        for (int step = 0; step < 600; step++) {
            /* a burst of commands with no block in between, or one command */
            const int burst = rnd(s, 10) == 0 ? 1 + (int)rnd(s, 6) : 1;
            for (int k = 0; k < burst; k++) {
                const uint32_t take = 1 + rnd(s, 6);
                const bm_frames_t len = s->take_len[take & 7];
                /* near the end now and then, so takes do end */
                const bm_frames_t frame = rnd(s, 4) == 0 ? len - (1 + rnd(s, 4)) * B
                                                         : (bm_frames_t)rnd(s, (uint32_t)(len / B)) * B;
                const bm_transport_state shown = bm_tp_shown(&r.t);
                int rc = BM_OK;
                switch (rnd(s, 9)) {
                case 0:
                case 1:
                    rc = bm_tp_play(&r.t, take, frame);
                    if ((rc == BM_OK) != (shown != BM_TRANSPORT_RECORDING)) s->bad++;
                    break;
                case 2:
                case 3:
                case 4:
                    rc = bm_tp_seek(&r.t, take, frame);
                    if ((rc == BM_OK) != (shown != BM_TRANSPORT_RECORDING)) s->bad++;
                    break;
                case 5:
                case 6:
                    rc = bm_tp_stop(&r.t);
                    if (rc != BM_OK) s->bad++;
                    break;
                case 7:
                    rc = bm_tp_record(&r.t);
                    /* allowed exactly when everything really is at rest */
                    if ((rc == BM_OK) != (shown == BM_TRANSPORT_STOPPED &&
                                          r.t.engine == BM_TRANSPORT_STOPPED &&
                                          r.t.in_flight == BM_TP_NOTHING))
                        s->bad++;
                    break;
                default:
                    break;                      /* nothing: time passes */
                }
                total_cmds++;
                /* What is shown follows the command at once. */
                if (rc == BM_OK && bm_tp_shown(&r.t) == BM_TRANSPORT_RECORDING &&
                    shown == BM_TRANSPORT_PLAYING)
                    s->bad++;
                if (rnd(s, 3) == 0) run(&r);     /* another caller gets the lock in between */
            }
            run(&r);
            const int nb = (int)rnd(s, 4);
            for (int b = 0; b < nb; b++) {
                sim_block(s);
                if (rnd(s, 2)) run(&r);           /* events are not always read at once */
            }
            /* The recording counts never disagree by more than the one running. */
            if (s->finished > s->recordings || s->recordings - s->finished > 1) s->bad++;
            if (step % 97 == 96) settle(&r);
        }
        settle(&r);
        if (bm_test_failures_ != failures_before) {
            fprintf(stderr, "    (seed %llu)\n", (unsigned long long)seed);
            break;
        }
        total_plays += s->plays;
        total_recs += s->recordings;
        total_locates += s->locates;
    }
    printf("   %llu random commands: %llu plays, %llu locates, %llu recordings, none out of order\n",
           (unsigned long long)total_cmds, (unsigned long long)total_plays,
           (unsigned long long)total_locates, (unsigned long long)total_recs);
}

BM_TEST(timeline_layout)
{
    bm_take_entry t[5];
    memset(t, 0, sizeof t);
    bm_frames_t at[5];
    BM_CHECK_EQ_U(bm_timeline_layout(t, 0, 48000, at), 0);
    BM_CHECK_EQ_U(bm_timeline_next_start(t, 0, 48000, 123456789), 0);

    /* Take 1 at 10:00:00.000 for 10 s; take 2 at 10:00:30.500; take 3
     * "before" take 2 ended (the clock was set back): right after it; take
     * 4 at another sample rate; take 5 of unknown length. */
    const int64_t t0 = 1796259600000;
    t[0] = (bm_take_entry){ .number = 1, .start_unix_ms = t0, .length = 480000, .sample_rate = 48000 };
    t[1] = (bm_take_entry){ .number = 2, .start_unix_ms = t0 + 30500, .length = 96000, .sample_rate = 48000 };
    t[2] = (bm_take_entry){ .number = 3, .start_unix_ms = t0 + 31000, .length = 48000, .sample_rate = 48000 };
    t[3] = (bm_take_entry){ .number = 4, .start_unix_ms = t0 + 60000, .length = 44100, .sample_rate = 44100 };
    t[4] = (bm_take_entry){ .number = 7, .start_unix_ms = t0 + 3600000, .length = 0, .sample_rate = 48000 };
    const bm_frames_t end = bm_timeline_layout(t, 5, 48000, at);
    BM_CHECK_EQ_U(at[0], 0);
    BM_CHECK_EQ_U(at[1], 30500 * 48);
    BM_CHECK_EQ_U(at[2], 30500 * 48 + 96000);
    BM_CHECK_EQ_U(at[3], 60000 * 48);
    BM_CHECK_EQ_U(bm_timeline_length(&t[3], 48000), 48000);
    BM_CHECK_EQ_U(at[4], 3600000ull * 48);
    BM_CHECK_EQ_U(end, 3600000ull * 48);
    BM_CHECK_EQ_U(bm_timeline_layout(t, 4, 48000, NULL), 60000 * 48 + 48000);

    /* Where the next recording will lie. */
    BM_CHECK_EQ_U(bm_timeline_next_start(t, 4, 48000, t0 + 90000), 90000 * 48);
    BM_CHECK_EQ_U(bm_timeline_next_start(t, 4, 48000, t0 + 60500), 60000 * 48 + 48000);
    BM_CHECK_EQ_U(bm_timeline_next_start(t, 4, 48000, t0 - 5000), 60000 * 48 + 48000);

    /* Four days later, at 96 kHz: no overflow. */
    t[1].start_unix_ms = t0 + 4ll * 86400 * 1000 + 1;
    bm_timeline_layout(t, 2, 96000, at);
    BM_CHECK_EQ_U(at[1], 4ull * 86400 * 96000 + 96);
}

BM_TEST_MAIN("transport", BM_CASE(play_stop_and_position),
             BM_CASE(seek_while_playing_is_stop_locate_play), BM_CASE(no_overdubbing),
             BM_CASE(end_of_take_races), BM_CASE(take_that_cannot_be_opened),
             BM_CASE(lost_event_is_made_good), BM_CASE(random_commands_never_break_it),
             BM_CASE(timeline_layout))
