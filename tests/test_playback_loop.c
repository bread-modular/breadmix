/*
 * Loop playback in the stream (bm_playback_set_loop): a play that begins
 * before the loop's end comes round to its start every time it reaches the
 * end, sample for sample, with the short fades of the seam, and never ends;
 * its automation begins every round with what the loop changed set back.
 * The test thread plays the part of the realtime thread, as in
 * test_playback.c.
 */
#include "bm_test.h"
#include "bm_test_util.h"
#include "test_playback_util.h"

#define RATE 48000u

typedef struct fixture {
    char         root[BM_PATH_LEN];
    char         dir[BM_PATH_LEN];
    bm_model    *model;
    bm_ctlq     *timed;
    bm_playback *pb;
    uint32_t     block;
    bm_sample_t *mem;
    bm_sample_t *bufs[BM_MAX_TRACKS][BM_MAX_TRACK_CHANNELS];
    uint32_t     id[2];             /* a mono and a stereo track */
} fixture;

static bool fixture_open(fixture *f, uint32_t block)
{
    memset(f, 0, sizeof *f);
    f->block = block;
    if (!bm_test_tmpdir(f->root, sizeof f->root, "pbloop")) return false;
    if (!bm_path_join(f->dir, sizeof f->dir, f->root, "takes/0001")) return false;
    f->model = calloc(1, sizeof *f->model);
    f->timed = bm_ctlq_create(8192);
    f->mem = calloc((size_t)BM_MAX_TRACKS * BM_MAX_TRACK_CHANNELS * block, sizeof *f->mem);
    if (!f->model || !f->timed || !f->mem) return false;
    for (uint32_t s = 0; s < BM_MAX_TRACKS; s++)
        for (uint32_t c = 0; c < BM_MAX_TRACK_CHANNELS; c++)
            f->bufs[s][c] = f->mem + ((size_t)s * BM_MAX_TRACK_CHANNELS + c) * block;
    bm_model_init(f->model);
    for (int i = 0; i < 2; i++) {
        int idx = bm_model_add_track(f->model, NULL, (uint8_t)(1 + i), NULL);
        if (idx < 0) return false;
        f->id[i] = f->model->tracks[idx].id;
    }
    bm_playback_config cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.sample_rate = RATE;
    cfg.block_frames = block;
    cfg.ring_ms = 300;
    cfg.timed_queue = f->timed;
    f->pb = bm_playback_create(&cfg);
    return f->pb != NULL;
}

static void fixture_close(fixture *f)
{
    bm_playback_destroy(f->pb);
    bm_ctlq_destroy(f->timed);
    free(f->model);
    free(f->mem);
    bm_test_rmtree(f->root);
}

static uint16_t slot_of(const fixture *f, uint32_t id)
{
    int i = bm_model_find_track(f->model, id);
    return i < 0 ? 0xFFFF : f->model->tracks[i].slot;
}

/* Waits until the reader has delivered the block at `pos` of the play (or
 * what there is of it before `end`). */
static bool wait_until(fixture *f, bm_frames_t pos, bm_frames_t end)
{
    const bm_frames_t want = pos + f->block < end ? pos + f->block : end;
    for (int i = 0; i < 20000; i++) {
        bm_playback_stats st;
        bm_playback_get_stats(f->pb, &st);
        if (st.read_pos >= want) return true;
        bm_sleep_ns(100 * 1000);
    }
    return false;
}

static bool wait_for(fixture *f, bm_frames_t pos)
{
    return wait_until(f, pos, BM_FRAME_NOW);
}

/* What frame `p` of a play with the loop ls .. le must be: the take's
 * sample at the take frame it stands for, faded out before the loop's end
 * and, after the first round, in again behind its start (the same
 * arithmetic as the reader's, so the comparison can be exact). */
static float expect_loop(uint32_t id, uint32_t ch, bm_frames_t p, bm_frames_t ls, bm_frames_t le)
{
    const uint32_t F = BM_PLAYBACK_CUT_FADE_MS * RATE / 1000u;
    const bm_frames_t t = bm_loop_take_frame(p, ls, le);
    float v = pbt_sample(1, id, ch, t);
    const bm_frames_t out_from = le > ls + F ? le - F : ls, in_to = ls + F < le ? ls + F : le;
    if (t >= out_from) v *= (float)(le - t) / (float)(F + 1u);
    if (p >= le && t < in_to) v *= (float)(t - ls + 1u) / (float)(F + 1u);
    return v;
}

/* Plays `rounds` times round the loop (or to the end of a play that does
 * not loop) and checks every sample.  Returns the wrong ones. */
static uint64_t play_loop(fixture *f, bm_frames_t from, bm_frames_t ls, bm_frames_t le,
                          bm_frames_t len, uint32_t rounds, uint32_t epoch)
{
    if (bm_playback_locate(f->pb, from, epoch, false) != BM_OK) return UINT64_MAX;
    const bool loops = le > ls && from < le;
    const bm_frames_t until = loops ? le + (le - ls) * rounds : len;
    uint64_t bad = 0;
    for (bm_frames_t pos = from; pos < until; pos += f->block) {
        if (!wait_until(f, pos, loops ? BM_FRAME_NOW : len)) return UINT64_MAX;
        for (size_t i = 0; i < (size_t)BM_MAX_TRACKS * BM_MAX_TRACK_CHANNELS * f->block; i++)
            f->mem[i] = 99.0f;
        bm_playback_block blk = { pos, f->block, f->bufs, 0, false };
        bm_playback_rt_read(f->pb, &blk);
        if (loops && blk.end) bad++;                 /* a loop never ends */
        if (!loops && blk.end != (pos + f->block >= len)) bad++;
        for (uint32_t k = 0; k < 2; k++) {
            const uint16_t slot = slot_of(f, f->id[k]);
            if (!((blk.filled >> slot) & 1u)) {
                bad += f->block;
                continue;
            }
            for (uint32_t c = 0; c <= k; c++)
                for (uint32_t i = 0; i < f->block; i++) {
                    const bm_frames_t p = pos + i;
                    float want;
                    if (loops) {
                        want = expect_loop(f->id[k], c, p, ls, le);
                    } else {
                        const uint32_t tail = BM_PLAYBACK_TAIL_MS * RATE / 1000u;
                        want = p >= len ? 0.0f : pbt_sample(1, f->id[k], c, p);
                        if (p < len && len - p < tail) want *= (float)(len - p) * (1.0f / (float)tail);
                    }
                    if (f->bufs[slot][c][i] != want) bad++;
                }
        }
        if (blk.end) break;
    }
    return bad;
}

BM_TEST(a_loop_plays_round_and_round)
{
    static const uint32_t blocks[] = { 64, 256, 1000 };
    for (int b = 0; b < 3; b++) {
        fixture f;
        BM_REQUIRE(fixture_open(&f, blocks[b]));
        const bm_frames_t len = 150001;
        const pbt_track tracks[] = { { f.id[0], 1 }, { f.id[1], 2 } };
        BM_REQUIRE(pbt_make_take(f.dir, 1, tracks, 2, len, RATE, 24, 0));
        BM_REQUIRE(bm_playback_open(f.pb, f.dir, f.model, NULL) == BM_OK);

        /* loops that are not whole blocks, one shorter than a read and a
         * block, one shorter than its two fades, one up to the take's end */
        static const struct { bm_frames_t from, ls, le; } cases[] = {
            { 0, 10007, 30011 },  { 20000, 10007, 30011 }, { 12345, 12345, 12345 + 777 },
            { 5000, 40000, 40300 }, { 100000, 90000, 200000 }, { 1, 0, 9999 },
        };
        for (uint32_t k = 0; k < BM_ARRAY_LEN(cases); k++) {
            bm_frames_t es = 7, ee = 7;
            bm_playback_set_loop(f.pb, cases[k].ls, cases[k].le, &es, &ee);
            BM_CHECK_EQ_U(es, cases[k].ls);
            BM_CHECK_EQ_U(ee, cases[k].le < len ? cases[k].le : len);
            const uint64_t bad = play_loop(&f, cases[k].from, es, ee, len, 3, 10 + k);
            if (bad) BM_FAIL_("block %u, loop %u: %llu wrong samples", blocks[b], k,
                              (unsigned long long)bad);
        }

        /* A play that begins at or after the loop's end plays to the end. */
        bm_playback_set_loop(f.pb, 1000, 50000, NULL, NULL);
        BM_CHECK_EQ_U(play_loop(&f, 50000, 1000, 50000, len, 0, 30), 0);
        /* No loop: an empty one, and one that is switched off. */
        bm_frames_t es = 1, ee = 1;
        bm_playback_set_loop(f.pb, 5000, 5000, &es, &ee);
        BM_CHECK(es == 0 && ee == 0);
        BM_CHECK_EQ_U(play_loop(&f, 140000, 0, 0, len, 0, 31), 0);
        bm_playback_set_loop(f.pb, 0, 0, NULL, NULL);
        BM_CHECK_EQ_U(play_loop(&f, 145000, 0, 0, len, 0, 32), 0);

        bm_playback_stats st;
        bm_playback_get_stats(f.pb, &st);
        BM_CHECK_EQ_U(st.underruns, 0);
        BM_CHECK_EQ_U(st.read_errors, 0);
        fixture_close(&f);
    }
}

/* A cut inside the loop is silence in every round. */
BM_TEST(cuts_inside_a_loop_stay_silent)
{
    fixture f;
    BM_REQUIRE(fixture_open(&f, 256));
    const bm_frames_t len = 100000;
    const pbt_track tracks[] = { { f.id[0], 1 }, { f.id[1], 2 } };
    BM_REQUIRE(pbt_make_take(f.dir, 1, tracks, 2, len, RATE, 24, 0));
    BM_REQUIRE(bm_playback_open(f.pb, f.dir, f.model, NULL) == BM_OK);
    bm_edits e;
    bm_edits_init(&e);
    bool changed = false;
    BM_REQUIRE(bm_edits_cut(&e, (bm_span){ 20000, 21000 }, f.id, 2, &changed) == BM_OK);
    BM_REQUIRE(bm_playback_set_edits(f.pb, &e) == BM_OK);
    bm_edits_free(&e);
    bm_playback_set_loop(f.pb, 10000, 30000, NULL, NULL);
    BM_REQUIRE(bm_playback_locate(f.pb, 15000, 1, false) == BM_OK);
    uint64_t loud = 0, seen = 0;
    const uint16_t slot = slot_of(&f, f.id[0]);
    for (bm_frames_t pos = 15000; pos < 15000 + 5 * 20000; pos += 256) {
        BM_REQUIRE(wait_for(&f, pos));
        bm_playback_block blk = { pos, 256, f.bufs, 0, false };
        bm_playback_rt_read(f.pb, &blk);
        BM_REQUIRE(!blk.end && ((blk.filled >> slot) & 1u));
        for (uint32_t i = 0; i < 256; i++) {
            const bm_frames_t t = bm_loop_take_frame(pos + i, 10000, 30000);
            if (t < 20000 || t >= 21000) continue;
            seen++;
            if (f.bufs[slot][0][i] != 0.0f) loud++;
        }
    }
    BM_CHECK_EQ_U(loud, 0);
    BM_CHECK(seen >= 4 * 1000);
    fixture_close(&f);
}

/* What the reader queued for the play of `epoch`.  Messages of an earlier
 * play that the reader pushed before it took up a locate are left out, as
 * the engine leaves them out. */
static uint32_t drain_timed(fixture *f, bm_ctl_msg *out, uint32_t max, uint32_t epoch)
{
    uint32_t n = 0;
    bm_ctl_msg m;
    while (bm_ctlq_pop(f->timed, &m))
        if (m.aux == epoch && n < max) out[n++] = m;
    return n;
}

BM_TEST(automation_comes_round_with_the_loop)
{
    fixture f;
    BM_REQUIRE(fixture_open(&f, 256));
    const bm_frames_t len = 200000;
    const pbt_track tracks[] = { { f.id[0], 1 }, { f.id[1], 2 } };
    BM_REQUIRE(pbt_make_take(f.dir, 1, tracks, 2, len, RATE, 24, 0));
    pbt_log w;
    BM_REQUIRE(pbt_log_create(&w, f.dir, 1, RATE, 60 * RATE));
    pbt_log_event(&w, 0, BM_STRIP_TRACK, f.id[0], BM_PARAM_GAIN, 0, -1.0f, true);
    pbt_log_event(&w, 0, BM_STRIP_TRACK, f.id[1], BM_PARAM_PAN, 0, 0.0f, true);
    pbt_log_event(&w, 0, BM_STRIP_MASTER, 0, BM_PARAM_GAIN, 0, -3.0f, true);
    pbt_log_event(&w, 2000, BM_STRIP_TRACK, f.id[1], BM_PARAM_PAN, 0, 0.5f, false);  /* before the loop */
    pbt_log_event(&w, 4000, BM_STRIP_TRACK, f.id[0], BM_PARAM_GAIN, 0, -2.0f, false); /* on its start */
    pbt_log_event(&w, 5000, BM_STRIP_TRACK, f.id[0], BM_PARAM_GAIN, 0, -6.0f, false);
    pbt_log_event(&w, 12000, BM_STRIP_TRACK, f.id[0], BM_PARAM_GAIN, 0, -9.0f, false);
    pbt_log_event(&w, 20000, BM_STRIP_MASTER, 0, BM_PARAM_MUTE, 0, 1.0f, false);     /* on its end */
    pbt_log_event(&w, 30000, BM_STRIP_MASTER, 0, BM_PARAM_GAIN, 0, -20.0f, false);   /* after it */
    BM_REQUIRE(pbt_log_close(&w));
    BM_REQUIRE(bm_playback_open(f.pb, f.dir, f.model, NULL) == BM_OK);

    const bm_frames_t ls = 4000, le = 20000, L = le - ls;
    bm_playback_set_loop(f.pb, ls, le, NULL, NULL);
    BM_REQUIRE(bm_playback_locate(f.pb, 0, 9, true) == BM_OK);

    bm_ctl_msg m[256];
    uint32_t n = 0;
    for (bm_frames_t pos = 0; pos < le + 4 * L; pos += 256) {
        BM_REQUIRE(wait_for(&f, pos));
        bm_playback_block blk = { pos, 256, f.bufs, 0, false };
        bm_playback_rt_read(f.pb, &blk);
        n += drain_timed(&f, m + n, 256 - n, 9);
    }
    /* What must have come, in this order, up to the play's frame le + 4 L:
     * the state at 0, the first round, then every round: the gain back to
     * its value at the loop's start (the only thing the loop changes), and
     * the loop's events moved by the rounds before. */
    const uint16_t s0 = slot_of(&f, f.id[0]);
    typedef struct { bm_frames_t frame; uint8_t kind; uint16_t slot; uint8_t param; float v; } want;
    want exp[64];
    uint32_t ne = 0;
    exp[ne++] = (want){ 0, BM_STRIP_TRACK, s0, BM_PARAM_GAIN, -1.0f };
    exp[ne++] = (want){ 0, BM_STRIP_TRACK, slot_of(&f, f.id[1]), BM_PARAM_PAN, 0.0f };
    exp[ne++] = (want){ 0, BM_STRIP_MASTER, 0, BM_PARAM_GAIN, -3.0f };
    exp[ne++] = (want){ 2000, BM_STRIP_TRACK, slot_of(&f, f.id[1]), BM_PARAM_PAN, 0.5f };
    exp[ne++] = (want){ 4000, BM_STRIP_TRACK, s0, BM_PARAM_GAIN, -2.0f };
    exp[ne++] = (want){ 5000, BM_STRIP_TRACK, s0, BM_PARAM_GAIN, -6.0f };
    exp[ne++] = (want){ 12000, BM_STRIP_TRACK, s0, BM_PARAM_GAIN, -9.0f };
    for (uint32_t r = 1; r <= 4; r++) {
        const bm_frames_t shift = r * L;
        exp[ne++] = (want){ ls + shift, BM_STRIP_TRACK, s0, BM_PARAM_GAIN, -2.0f };
        exp[ne++] = (want){ 5000 + shift, BM_STRIP_TRACK, s0, BM_PARAM_GAIN, -6.0f };
        exp[ne++] = (want){ 12000 + shift, BM_STRIP_TRACK, s0, BM_PARAM_GAIN, -9.0f };
    }
    /* The read-ahead may have queued a round further: only the frames
     * before the end of what was played are compared. */
    uint32_t got = 0;
    for (uint32_t i = 0; i < n; i++)
        if (m[i].frame < le + 4 * L) got++;
    BM_CHECK_EQ_U(got, ne);
    for (uint32_t i = 0; i < ne && i < n; i++) {
        BM_CHECK_EQ_U(m[i].frame, exp[i].frame);
        BM_CHECK_EQ_U(m[i].strip_kind, exp[i].kind);
        BM_CHECK_EQ_U(m[i].strip, exp[i].slot);
        BM_CHECK_EQ_U(m[i].param, exp[i].param);
        BM_CHECK_NEAR(m[i].value.f, exp[i].v, 0);
        BM_CHECK_EQ_U(m[i].aux, 9);
    }
    for (uint32_t i = 1; i < n; i++) BM_CHECK(m[i].frame >= m[i - 1].frame);

    /* From inside the loop: the state there, the rest of the round, then
     * round after round as before. */
    BM_REQUIRE(bm_playback_locate(f.pb, 13000, 10, true) == BM_OK);
    n = 0;
    for (bm_frames_t pos = 13000; pos < le + L; pos += 256) {
        BM_REQUIRE(wait_for(&f, pos));
        bm_playback_block blk = { pos, 256, f.bufs, 0, false };
        bm_playback_rt_read(f.pb, &blk);
        n += drain_timed(&f, m + n, 256 - n, 10);
    }
    BM_REQUIRE(n >= 6);
    BM_CHECK_EQ_U(m[0].frame, 13000);
    BM_CHECK_NEAR(m[0].value.f, -9.0, 0);
    BM_CHECK_EQ_U(m[3].frame, le);                   /* the round begins: gain back */
    BM_CHECK_NEAR(m[3].value.f, -2.0, 0);
    BM_CHECK_EQ_U(m[4].frame, le + 1000);
    BM_CHECK_EQ_U(m[5].frame, le + 8000);
    bm_playback_stats st;
    bm_playback_get_stats(f.pb, &st);
    BM_CHECK_EQ_U(st.auto_late, 0);
    fixture_close(&f);
}

BM_TEST(loop_state_of_the_log)
{
    /* bm_replay_log_tell / _rewind: the same events again. */
    char root[BM_PATH_LEN];
    BM_REQUIRE(bm_test_tmpdir(root, sizeof root, "pbloopl"));
    pbt_log w;
    BM_REQUIRE(pbt_log_create(&w, root, 1, RATE, 60 * RATE));
    pbt_log_event(&w, 0, BM_STRIP_MASTER, 0, BM_PARAM_GAIN, 0, -3.0f, true);
    for (int i = 1; i <= 10; i++)
        pbt_log_event(&w, (bm_frames_t)i * 100, BM_STRIP_MASTER, 0, BM_PARAM_GAIN, 0, (float)-i, false);
    BM_REQUIRE(pbt_log_close(&w));
    bm_replay_log *log = NULL;
    BM_REQUIRE(bm_replay_log_open(&log, root) == BM_OK);
    bm_auto_event st[4], ev;
    BM_REQUIRE(bm_replay_log_seek(log, 350, st, 4, NULL) == 1);
    const uint64_t at = bm_replay_log_tell(log);
    for (int round = 0; round < 3; round++) {
        for (int i = 4; i <= 10; i++) {
            BM_REQUIRE(bm_replay_log_peek(log, &ev) == BM_OK);
            BM_CHECK_EQ_U(ev.frame, (bm_frames_t)i * 100);
            if (i == 4) BM_CHECK_EQ_U(bm_replay_log_tell(log), at);     /* a peek does not move it */
            bm_replay_log_advance(log);
        }
        BM_CHECK_EQ_I(bm_replay_log_peek(log, &ev), BM_ERR_NOT_FOUND);
        bm_replay_log_rewind(log, at);
    }
    bm_replay_log_rewind(log, UINT64_MAX);
    BM_CHECK_EQ_I(bm_replay_log_peek(log, &ev), BM_ERR_NOT_FOUND);
    bm_replay_log_close(log);
    BM_CHECK_EQ_U(bm_replay_log_tell(NULL), 0);
    bm_test_rmtree(root);
}

BM_TEST_MAIN("playback_loop", BM_CASE(a_loop_plays_round_and_round),
             BM_CASE(cuts_inside_a_loop_stay_silent),
             BM_CASE(automation_comes_round_with_the_loop), BM_CASE(loop_state_of_the_log))
