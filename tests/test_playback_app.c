/*
 * The transport through the controller (bm_app.h): dummy backend, engine,
 * mixer, playback and the transport's state machine together, driven the
 * way the server drives them.
 *
 * The takes are made by test_playback_util.h (the automation capture is
 * another module).  Every track is panned hard left at 0 dB, where the
 * mixer passes a signal bit for bit, and the samples are small exact
 * numbers: so the left output must be the plain sum of the take's tracks,
 * exactly, at the frame the transport says it is at.
 */
#include "bm_test.h"
#include "bm_test_util.h"
#include "test_playback_util.h"

#include "breadmix/bm_app.h"
#include "breadmix/bm_audio_dummy.h"
#include "breadmix/bm_source_fade.h"
#include "breadmix/bm_take_mix.h"

#include <stdatomic.h>

#define RATE    48000u
#define BLOCK   256u
#define CAPTURE 3000000u
#define FADE    480u            /* bm_source_fade_frames(RATE) */

typedef struct afix {
    char              root[BM_PATH_LEN];
    char              session[BM_PATH_LEN];
    bm_audio_backend *audio;
    bm_app           *app;
    bm_model         *model;
    uint32_t          id[4];
    /* what the polls brought */
    int   n_transport, n_notice, n_warn, n_error, n_auto, n_takes;
    int   n_take_mix, n_take_param;
    char  last_notice[120];
    bm_app_event last_take;
} afix;

static void take_dir(const afix *f, uint32_t number, char *out, size_t len)
{
    char rel[32];
    snprintf(rel, sizeof rel, "takes/%04u", (unsigned)number);
    bm_path_join(out, len, f->session, rel);
}

static void poll(afix *f)
{
    bm_app_event ev[64];
    int n;
    while ((n = bm_app_poll(f->app, ev, 64)) > 0)
        for (int i = 0; i < n; i++) switch (ev[i].type) {
            case BM_APP_EVT_TRANSPORT: f->n_transport++; break;
            case BM_APP_EVT_TAKES: f->n_takes++; break;
            case BM_APP_EVT_NOTICE:
                f->n_notice++;
                if (ev[i].level == BM_LOG_WARN) f->n_warn++;
                if (ev[i].level == BM_LOG_ERROR) f->n_error++;
                bm_strlcpy(f->last_notice, ev[i].text, sizeof f->last_notice);
                break;
            case BM_APP_EVT_PARAM:
                if (ev[i].origin == BM_ORIGIN_AUTOMATION) f->n_auto++;
                break;
            case BM_APP_EVT_TAKE_MIX: f->n_take_mix++; break;
            case BM_APP_EVT_TAKE_PARAM:
                f->n_take_param++;
                f->last_take = ev[i];
                break;
            default: break;
            }
}

/* A session with four mono tracks, hard left. */
static bool afix_open(afix *f, bm_dummy_pace pace)
{
    memset(f, 0, sizeof *f);
    bm_log_set_level((bm_log_level)-1);          /* the notices are looked at as events */
    if (!bm_test_tmpdir(f->root, sizeof f->root, "pbapp")) return false;
    bm_dummy_options opt = { 0 };
    opt.pace = pace;
    opt.signal = BM_DUMMY_SIG_SILENCE;
    opt.capture_frames = pace == BM_DUMMY_PACE_MANUAL ? CAPTURE : 0;
    f->audio = bm_audio_dummy_create(&opt);
    bm_app_config cfg = { f->audio, NULL, f->root, NULL };
    f->app = bm_app_create(&cfg);
    f->model = malloc(sizeof *f->model);
    if (!f->audio || !f->app || !f->model) return false;
    bm_app_get_model(f->app, f->model);
    f->model->settings.n_devices = 1;
    bm_strlcpy(f->model->settings.devices[0].id, "dummy:0", sizeof f->model->settings.devices[0].id);
    bm_strlcpy(f->model->settings.clock_master, "dummy:0", sizeof f->model->settings.clock_master);
    if (bm_app_set_settings(f->app, &f->model->settings) != BM_OK) return false;
    if (bm_app_session_new(f->app, "s", RATE, 24) != BM_OK) return false;
    if (!bm_path_join(f->session, sizeof f->session, f->root, "s")) return false;
    for (int i = 0; i < 4; i++) {
        bm_input_ref in = { "dummy:0", (uint16_t)i };
        if (bm_app_track_add(f->app, NULL, 1, &in, &f->id[i]) != BM_OK) return false;
        bm_app_set_param(f->app, BM_STRIP_TRACK, f->id[i], BM_PARAM_PAN, 0, -1.0f, BM_ORIGIN_UI, 0);
    }
    if (bm_app_session_save(f->app) != BM_OK) return false;
    if (bm_app_engine_start(f->app) != BM_OK) return false;
    poll(f);
    return true;
}

static void afix_close(afix *f)
{
    bm_app_destroy(f->app);
    if (f->audio) f->audio->vt->destroy(f->audio);
    free(f->model);
    bm_test_rmtree(f->root);
    bm_log_set_level(BM_LOG_INFO);
}

static bool make_take(afix *f, uint32_t number, uint64_t frames, uint32_t rate, int64_t start_ms)
{
    char dir[BM_PATH_LEN];
    take_dir(f, number, dir, sizeof dir);
    const pbt_track tracks[] = { { f->id[0], 1 }, { f->id[1], 1 }, { f->id[2], 1 }, { f->id[3], 1 } };
    return pbt_make_take(dir, number, tracks, 4, frames, rate, 24, start_ms);
}

/* A sound card asks for a block every few milliseconds; a test that steps
 * blocks by hand asks as fast as the CPU goes.  So that the disk reader is
 * not outrun by the test itself, a block is stepped only when the reader
 * has it (or has reached the end of the take). */
static void wait_for_reader(afix *f)
{
    for (int i = 0; i < 50000; i++) {
        bm_status st;
        bm_app_get_status(f->app, &st);
        if (st.engine.transport_state != BM_TRANSPORT_PLAYING || !st.play.open) return;
        if (st.play.queued_frames >= BLOCK) return;
        bm_transport_info ti;
        bm_app_get_transport(f->app, &ti);
        if (!ti.loop && st.play.read_pos >= ti.take_length) return;   /* a loop has no end */
        bm_sleep_ns(50 * 1000);
    }
}

/* Manual pace: blocks, with the controller polled as the server polls it. */
static void advance(afix *f, uint32_t blocks)
{
    for (uint32_t i = 0; i < blocks; i++) {
        wait_for_reader(f);
        bm_audio_dummy_step(f->audio, 1);
        poll(f);
    }
}

static bm_engine_stats engine_stats(afix *f)
{
    bm_status st;
    bm_app_get_status(f->app, &st);
    return st.engine;
}

/* Blocks until the engine itself is in `state` (the disk may need a moment
 * before a play can start).  False after a long time. */
static bool until_engine(afix *f, bm_transport_state state)
{
    for (int i = 0; i < 4000; i++) {
        if (engine_stats(f).transport_state == (uint32_t)state) {
            poll(f);
            return true;
        }
        advance(f, 1);
        if (i > 200) bm_sleep_ns(200 * 1000);
    }
    return false;
}

/* The same, and the play must have begun at `from`.  Returns the engine
 * frame of take frame 0 of this play (as a signed offset). */
static bool until_playing_from(afix *f, bm_frames_t from, int64_t *offset)
{
    for (int i = 0; i < 4000; i++) {
        bm_engine_stats es = engine_stats(f);
        bm_transport_info ti;
        bm_app_get_transport(f->app, &ti);
        if (es.transport_state == BM_TRANSPORT_PLAYING && es.transport_frame >= from &&
            (es.transport_frame - from) % BLOCK == 0 && es.transport_frame - from < 64 * BLOCK &&
            ti.frame == es.transport_frame) {
            *offset = (int64_t)es.frames - (int64_t)es.transport_frame;
            return true;
        }
        advance(f, 1);
        if (i > 200) bm_sleep_ns(200 * 1000);
    }
    return false;
}

/* The left output against the sum of the take's tracks in `mask`, for the
 * take frames [from, to) of a play whose offset is known.  Returns the
 * number of samples that differ. */
static uint64_t audio_mismatches(afix *f, uint32_t take, int64_t offset, bm_frames_t from,
                                 bm_frames_t to, unsigned mask)
{
    uint32_t n = 0;
    const bm_sample_t *out = bm_audio_dummy_captured(f->audio, 0, &n);
    uint64_t bad = 0;
    if (!out) return to - from;
    for (bm_frames_t p = from; p < to; p++) {
        const int64_t at = offset + (int64_t)p;
        if (at < 0 || at >= (int64_t)n) {
            bad++;
            continue;
        }
        float want = 0.0f;
        for (int t = 0; t < 4; t++)
            if (mask & (1u << t)) want += pbt_sample(take, f->id[t], 0, p);
        if (out[at] != want) bad++;
    }
    return bad;
}

BM_TEST(play_stop_seek)
{
    afix f;
    BM_REQUIRE(afix_open(&f, BM_DUMMY_PACE_MANUAL));
    const bm_frames_t len = 60000;
    BM_REQUIRE(make_take(&f, 1, len, RATE, 1000));
    bm_transport_info ti;

    BM_CHECK_EQ_I(bm_app_take_select(f.app, 7), BM_ERR_NOT_FOUND);
    BM_REQUIRE(bm_app_take_select(f.app, 1) == BM_OK);
    bm_app_get_transport(f.app, &ti);
    BM_CHECK_EQ_U(ti.state, BM_TRANSPORT_STOPPED);
    BM_CHECK_EQ_U(ti.take, 1);
    BM_CHECK_EQ_U(ti.take_length, len);
    BM_CHECK_EQ_U(ti.frame, 0);
    BM_CHECK_EQ_U(ti.take_start, 0);
    BM_CHECK_EQ_U(ti.timeline_end, len);
    advance(&f, 10);                              /* the engine's own fade-in is over */

    /* Play: shown as playing at once; the engine follows. */
    f.n_transport = 0;
    BM_REQUIRE(bm_app_play(f.app, BM_FRAME_NOW) == BM_OK);
    bm_app_get_transport(f.app, &ti);
    BM_CHECK_EQ_U(ti.state, BM_TRANSPORT_PLAYING);
    int64_t off = 0;
    BM_REQUIRE(until_playing_from(&f, 0, &off));
    BM_CHECK(f.n_transport >= 1);
    BM_CHECK_EQ_I(bm_app_play(f.app, BM_FRAME_NOW), BM_OK);      /* it plays already */
    advance(&f, 40);
    bm_engine_stats es = engine_stats(&f);
    BM_CHECK_EQ_U(es.transport_state, BM_TRANSPORT_PLAYING);
    bm_app_get_transport(f.app, &ti);
    BM_CHECK_EQ_U(ti.frame, es.transport_frame);
    /* Every track from the same first frame, a 10 ms fade-in, then exact. */
    BM_CHECK_EQ_U(audio_mismatches(&f, 1, off, FADE, es.transport_frame, 15), 0);
    uint32_t ncap = 0;
    const bm_sample_t *out = bm_audio_dummy_captured(f.audio, 0, &ncap);
    BM_REQUIRE(out && off > 0);
    BM_CHECK(out[off - 1] == 0.0f);                              /* silence before the play */
    uint32_t bad = 0;
    for (uint32_t p = 0; p < FADE; p++) {
        float sum = 0.0f;
        for (int t = 0; t < 4; t++) sum += pbt_sample(1, f.id[t], 0, p);
        const float want = sum * (float)(p + 1) / (float)FADE;
        if (fabsf(out[off + p] - want) > 1e-6f) bad++;
    }
    BM_CHECK_EQ_U(bad, 0);

    /* Seek while playing: never shown as stopped, and then playing there. */
    BM_REQUIRE(bm_app_seek(f.app, 30000) == BM_OK);
    for (int i = 0; i < 60; i++) {
        bm_app_get_transport(f.app, &ti);
        BM_CHECK_EQ_U(ti.state, BM_TRANSPORT_PLAYING);
        if (engine_stats(&f).transport_state == BM_TRANSPORT_STOPPED) BM_CHECK_EQ_U(ti.frame, 30000);
        advance(&f, 1);
    }
    BM_REQUIRE(until_playing_from(&f, 30000, &off));
    advance(&f, 30);
    es = engine_stats(&f);
    BM_CHECK_EQ_U(audio_mismatches(&f, 1, off, 30000 + FADE, es.transport_frame, 15), 0);

    /* Stop: a fade-out, and the position is where it stopped. */
    BM_CHECK_EQ_I(bm_app_stop(f.app), BM_OK);
    bm_app_get_transport(f.app, &ti);
    BM_CHECK_EQ_U(ti.state, BM_TRANSPORT_STOPPED);
    BM_REQUIRE(until_engine(&f, BM_TRANSPORT_STOPPED));
    advance(&f, 3);
    bm_app_get_transport(f.app, &ti);
    es = engine_stats(&f);
    BM_CHECK_EQ_U(ti.state, BM_TRANSPORT_STOPPED);
    BM_CHECK_EQ_U(ti.frame, es.transport_frame);
    BM_CHECK(ti.frame > 30000 + 30 * BLOCK && ti.frame < 30000 + 200 * BLOCK);
    out = bm_audio_dummy_captured(f.audio, 0, &ncap);
    BM_CHECK(out[off + (int64_t)ti.frame - 1] == 0.0f);          /* faded to nothing */
    BM_CHECK(out[off + (int64_t)ti.frame - FADE + 3] != 0.0f);
    BM_CHECK_EQ_I(bm_app_stop(f.app), BM_OK);

    /* Seek while stopped moves the position and nothing else; play then
     * starts there (a frame that is not on a block boundary). */
    const uint64_t blocks_before = engine_stats(&f).blocks;
    BM_REQUIRE(bm_app_seek(f.app, 101) == BM_OK);
    bm_app_get_transport(f.app, &ti);
    BM_CHECK_EQ_U(ti.frame, 101);
    BM_CHECK_EQ_U(ti.state, BM_TRANSPORT_STOPPED);
    BM_CHECK_EQ_U(engine_stats(&f).blocks, blocks_before);
    BM_REQUIRE(bm_app_play(f.app, BM_FRAME_NOW) == BM_OK);
    BM_REQUIRE(until_playing_from(&f, 101, &off));
    advance(&f, 20);
    BM_CHECK_EQ_U(audio_mismatches(&f, 1, off, 101 + FADE, engine_stats(&f).transport_frame, 15), 0);

    /* Play with a position while playing is a seek. */
    BM_REQUIRE(bm_app_play(f.app, len - 20 * BLOCK) == BM_OK);
    BM_REQUIRE(until_playing_from(&f, len - 20 * BLOCK, &off));

    /* The take ends: stopped by itself, back at the start. */
    f.n_transport = 0;
    BM_REQUIRE(until_engine(&f, BM_TRANSPORT_STOPPED));
    advance(&f, 2);
    bm_app_get_transport(f.app, &ti);
    BM_CHECK_EQ_U(ti.state, BM_TRANSPORT_STOPPED);
    BM_CHECK_EQ_U(ti.frame, 0);
    BM_CHECK(f.n_transport >= 1);
    /* ... with the last 10 ms faded, and exact before that. */
    const uint32_t tail = BM_PLAYBACK_TAIL_MS * RATE / 1000u;
    BM_CHECK_EQ_U(audio_mismatches(&f, 1, off, len - 20 * BLOCK + FADE, len - tail, 15), 0);
    out = bm_audio_dummy_captured(f.audio, 0, &ncap);
    BM_CHECK(fabsf(out[off + (int64_t)len - 1]) < 0.001f);
    BM_CHECK(out[off + (int64_t)len] == 0.0f);

    /* Beyond the end: while stopped the position is the end, and play from
     * the end starts over; while playing the play is over at once. */
    BM_REQUIRE(bm_app_seek(f.app, len + 99999) == BM_OK);
    bm_app_get_transport(f.app, &ti);
    BM_CHECK_EQ_U(ti.frame, len);
    BM_REQUIRE(bm_app_play(f.app, BM_FRAME_NOW) == BM_OK);
    BM_REQUIRE(until_playing_from(&f, 0, &off));
    BM_REQUIRE(bm_app_seek(f.app, len + 5) == BM_OK);
    advance(&f, 4);
    BM_REQUIRE(until_engine(&f, BM_TRANSPORT_STOPPED));
    advance(&f, 2);
    bm_app_get_transport(f.app, &ti);
    BM_CHECK_EQ_U(ti.state, BM_TRANSPORT_STOPPED);
    BM_CHECK_EQ_U(ti.frame, 0);

    bm_status st;
    bm_app_get_status(f.app, &st);
    BM_CHECK_EQ_U(st.play.underruns, 0);
    BM_CHECK(st.play.open);
    BM_CHECK_EQ_I(f.n_warn + f.n_error, 0);
    afix_close(&f);
}

/* What take frame `t` of track `id` sounds like at the play's frame `p` of a
 * play with the loop ls .. le (test_playback_loop.c has the same). */
static float loop_sample(uint32_t take, uint32_t id, bm_frames_t p, bm_frames_t ls, bm_frames_t le)
{
    const uint32_t F = BM_PLAYBACK_CUT_FADE_MS * RATE / 1000u;
    const bm_frames_t t = bm_loop_take_frame(p, ls, le);
    float v = pbt_sample(take, id, 0, t);
    if (t >= le - F) v *= (float)(le - t) / (float)(F + 1u);
    if (p >= le && t < ls + F) v *= (float)(t - ls + 1u) / (float)(F + 1u);
    return v;
}

BM_TEST(a_loop_plays_until_it_is_stopped)
{
    afix f;
    BM_REQUIRE(afix_open(&f, BM_DUMMY_PACE_MANUAL));
    const bm_frames_t len = 60000, ls = 10000, le = 20123;
    BM_REQUIRE(make_take(&f, 1, len, RATE, 1000));
    BM_REQUIRE(bm_app_take_select(f.app, 1) == BM_OK);
    advance(&f, 10);
    bm_transport_info ti;
    bm_app_get_transport(f.app, &ti);
    BM_CHECK(!ti.loop && ti.loop_start == 0 && ti.loop_end == 0);

    /* No loop to switch on yet, and none that is too short. */
    BM_CHECK_EQ_I(bm_app_set_loop(f.app, true, BM_FRAME_NOW, BM_FRAME_NOW), BM_ERR_INVALID);
    BM_CHECK_EQ_I(bm_app_set_loop(f.app, true, 500, 500), BM_ERR_INVALID);
    BM_CHECK_EQ_I(bm_app_set_loop(f.app, false, 500, 500 + RATE / 1000 * BM_LOOP_MIN_MS - 1),
                  BM_ERR_INVALID);
    f.n_transport = 0;
    BM_REQUIRE(bm_app_set_loop(f.app, true, ls, le) == BM_OK);
    poll(&f);
    BM_CHECK_EQ_I(f.n_transport, 1);
    bm_app_get_transport(f.app, &ti);
    BM_CHECK(ti.loop && ti.loop_start == ls && ti.loop_end == le);

    /* From before the loop: on to its end, then round and round, exact. */
    BM_REQUIRE(bm_app_play(f.app, 5000) == BM_OK);
    int64_t off = 0;
    BM_REQUIRE(until_playing_from(&f, 5000, &off));
    uint64_t outside = 0;
    for (int i = 0; i < 200; i++) {
        advance(&f, 1);
        const bm_engine_stats es = engine_stats(&f);
        bm_app_get_transport(f.app, &ti);
        if (es.transport_state != BM_TRANSPORT_PLAYING || ti.state != BM_TRANSPORT_PLAYING) outside++;
        if (es.frames - (bm_frames_t)off > le && (es.transport_frame < ls || es.transport_frame >= le))
            outside++;
        if (ti.frame != es.transport_frame) outside++;
    }
    BM_CHECK_EQ_U(outside, 0);
    const bm_frames_t played = engine_stats(&f).frames - (bm_frames_t)off;   /* the play's own frames */
    BM_REQUIRE(played > le + 3 * (le - ls));
    uint32_t n = 0;
    const bm_sample_t *out = bm_audio_dummy_captured(f.audio, 0, &n);
    BM_REQUIRE(out != NULL);
    uint64_t bad = 0;
    for (bm_frames_t p = 5000 + FADE; p < played; p++) {
        float want = 0.0f;
        for (int t = 0; t < 4; t++) want += loop_sample(1, f.id[t], p, ls, le);
        if (out[off + (int64_t)p] != want) bad++;
    }
    BM_CHECK_EQ_U(bad, 0);

    /* The loop switched off while it plays: the play goes on from where it
     * is (a seek there: a moment stopped), past the loop's end, and ends
     * with the take. */
    BM_REQUIRE(bm_app_set_loop(f.app, false, BM_FRAME_NOW, BM_FRAME_NOW) == BM_OK);
    bm_app_get_transport(f.app, &ti);
    BM_CHECK(!ti.loop && ti.loop_start == ls && ti.loop_end == le);
    BM_CHECK_EQ_U(ti.state, BM_TRANSPORT_PLAYING);
    BM_CHECK(ti.frame >= ls && ti.frame < le);
    bool passed = false;
    for (int i = 0; i < 800; i++) {
        advance(&f, 1);
        const bm_engine_stats now = engine_stats(&f);
        if (now.transport_state == BM_TRANSPORT_PLAYING && now.transport_frame > le + BLOCK) passed = true;
        if (passed && now.transport_state == BM_TRANSPORT_STOPPED) break;
    }
    BM_CHECK(passed);
    advance(&f, 2);
    bm_app_get_transport(f.app, &ti);
    BM_CHECK_EQ_U(ti.state, BM_TRANSPORT_STOPPED);
    BM_CHECK_EQ_U(ti.frame, 0);

    /* On again, from after the loop's end: no loop for that play. */
    BM_REQUIRE(bm_app_set_loop(f.app, true, BM_FRAME_NOW, BM_FRAME_NOW) == BM_OK);
    BM_REQUIRE(bm_app_play(f.app, len - 40 * BLOCK) == BM_OK);
    BM_REQUIRE(until_playing_from(&f, len - 40 * BLOCK, &off));
    BM_REQUIRE(until_engine(&f, BM_TRANSPORT_STOPPED));

    /* A loop set while it plays, around where it is: it loops there now.
     * The stop leaves the position inside the loop. */
    BM_REQUIRE(bm_app_play(f.app, 30000) == BM_OK);
    BM_REQUIRE(until_playing_from(&f, 30000, &off));
    BM_REQUIRE(bm_app_set_loop(f.app, true, 29000, 34000) == BM_OK);
    for (int i = 0; i < 300; i++) advance(&f, 1);
    BM_CHECK_EQ_U(engine_stats(&f).transport_state, BM_TRANSPORT_PLAYING);
    BM_CHECK_EQ_I(bm_app_stop(f.app), BM_OK);
    BM_REQUIRE(until_engine(&f, BM_TRANSPORT_STOPPED));
    advance(&f, 2);
    bm_app_get_transport(f.app, &ti);
    BM_CHECK(ti.frame >= 29000 && ti.frame < 34000);

    bm_status st;
    bm_app_get_status(f.app, &st);
    BM_CHECK_EQ_U(st.play.underruns, 0);
    BM_CHECK_EQ_I(f.n_warn + f.n_error, 0);

    /* Another session forgets it. */
    BM_REQUIRE(bm_app_session_new(f.app, "other", RATE, 24) == BM_OK);
    bm_app_get_transport(f.app, &ti);
    BM_CHECK(!ti.loop && ti.loop_start == 0 && ti.loop_end == 0);
    afix_close(&f);
}

BM_TEST(several_takes_on_the_timeline)
{
    afix f;
    BM_REQUIRE(afix_open(&f, BM_DUMMY_PACE_MANUAL));
    /* Takes lie end to end on the timeline, whatever the clock said when
     * they were recorded: 0, 20000, 50000. */
    const int64_t t0 = 1796259600000;
    BM_REQUIRE(make_take(&f, 1, 20000, RATE, t0));
    BM_REQUIRE(make_take(&f, 2, 30000, RATE, t0 + 2000));
    BM_REQUIRE(make_take(&f, 3, 10000, RATE, t0 + 2100));
    /* The session is opened as a user would: no take is selected. */
    BM_REQUIRE(bm_app_session_open(f.app, f.session) == BM_OK);
    poll(&f);
    bm_transport_info ti;
    bm_app_get_transport(f.app, &ti);
    BM_CHECK_EQ_U(ti.take, 0);
    BM_REQUIRE(bm_app_take_select(f.app, 3) == BM_OK);
    bm_app_get_transport(f.app, &ti);
    BM_CHECK_EQ_U(ti.take, 3);
    BM_CHECK_EQ_U(ti.take_start, 50000);
    BM_CHECK_EQ_U(ti.take_length, 10000);
    BM_CHECK_EQ_U(ti.timeline_end, 60000);
    advance(&f, 10);

    /* Into take 2 by timeline position. */
    BM_REQUIRE(bm_app_seek_timeline(f.app, 20000 + 5000) == BM_OK);
    bm_app_get_transport(f.app, &ti);
    BM_CHECK_EQ_U(ti.take, 2);
    BM_CHECK_EQ_U(ti.frame, 5000);
    BM_CHECK_EQ_U(ti.take_start, 20000);
    BM_REQUIRE(bm_app_play(f.app, BM_FRAME_NOW) == BM_OK);
    int64_t off = 0;
    BM_REQUIRE(until_playing_from(&f, 5000, &off));
    advance(&f, 12);
    BM_CHECK_EQ_U(audio_mismatches(&f, 2, off, 5000 + FADE, engine_stats(&f).transport_frame, 15), 0);

    /* While it plays: to take 1, the play goes on there. */
    BM_REQUIRE(bm_app_seek_timeline(f.app, 777) == BM_OK);
    bm_app_get_transport(f.app, &ti);
    BM_CHECK_EQ_U(ti.state, BM_TRANSPORT_PLAYING);
    BM_CHECK_EQ_U(ti.take, 1);
    BM_REQUIRE(until_playing_from(&f, 777, &off));
    advance(&f, 12);
    BM_CHECK_EQ_U(audio_mismatches(&f, 1, off, 777 + FADE, engine_stats(&f).transport_frame, 15), 0);
    bm_app_get_transport(f.app, &ti);
    BM_CHECK_EQ_U(ti.take, 1);
    BM_CHECK_EQ_U(ti.take_start, 0);

    /* The first frame of a take is that take's, not the end of the one
     * before it. */
    BM_REQUIRE(bm_app_seek_timeline(f.app, 20000) == BM_OK);
    BM_REQUIRE(until_playing_from(&f, 0, &off));
    bm_app_get_transport(f.app, &ti);
    BM_CHECK_EQ_U(ti.take, 2);
    advance(&f, 6);
    BM_CHECK_EQ_U(audio_mismatches(&f, 2, off, FADE, engine_stats(&f).transport_frame, 15), 0);

    /* Choosing a take while playing: from its start. */
    BM_REQUIRE(bm_app_take_select(f.app, 3) == BM_OK);
    BM_REQUIRE(until_playing_from(&f, 0, &off));
    bm_app_get_transport(f.app, &ti);
    BM_CHECK_EQ_U(ti.take, 3);
    advance(&f, 6);
    BM_CHECK_EQ_U(audio_mismatches(&f, 3, off, FADE, engine_stats(&f).transport_frame, 15), 0);

    /* Beyond the end of everything: the end of the last take, where the
     * play is over at once. */
    BM_REQUIRE(bm_app_seek_timeline(f.app, 99999999) == BM_OK);
    advance(&f, 4);
    BM_REQUIRE(until_engine(&f, BM_TRANSPORT_STOPPED));
    advance(&f, 2);
    bm_app_get_transport(f.app, &ti);
    BM_CHECK_EQ_U(ti.state, BM_TRANSPORT_STOPPED);
    BM_CHECK_EQ_U(ti.take, 3);
    BM_CHECK_EQ_I(f.n_warn + f.n_error, 0);
    afix_close(&f);
}

BM_TEST(edges_and_errors)
{
    afix f;
    BM_REQUIRE(afix_open(&f, BM_DUMMY_PACE_MANUAL));
    BM_REQUIRE(make_take(&f, 1, 200000, RATE, 1000));
    BM_REQUIRE(make_take(&f, 2, 20000, 44100, 9000));         /* another sample rate */
    BM_REQUIRE(make_take(&f, 3, 50000, RATE, 20000));
    char dir[BM_PATH_LEN], path[BM_PATH_LEN], name[40];
    take_dir(&f, 3, dir, sizeof dir);
    snprintf(name, sizeof name, "track-%04u.wav", (unsigned)f.id[2]);
    BM_REQUIRE(bm_path_join(path, sizeof path, dir, name));
    BM_CHECK_EQ_I(bm_fs_remove(path), BM_OK);                 /* take 3 lacks a file */
    bm_transport_info ti;
    advance(&f, 10);

    /* No take selected yet, nothing playing. */
    BM_CHECK_EQ_I(bm_app_play(f.app, 0), BM_ERR_NOT_FOUND);
    BM_CHECK_EQ_I(bm_app_seek_timeline(f.app, 5), BM_ERR_NOT_FOUND);   /* the takes are not known yet */

    /* A take of another sample rate can be selected, to look at it; playing
     * it is refused, with the reason. */
    BM_CHECK_EQ_I(bm_app_take_select(f.app, 2), BM_OK);
    bm_app_get_transport(f.app, &ti);
    BM_CHECK(ti.take == 2 && ti.frame == 0);
    BM_CHECK_EQ_I(bm_app_play(f.app, 0), BM_ERR_UNSUPPORTED);
    BM_CHECK_EQ_I(bm_app_seek(f.app, 100), BM_ERR_UNSUPPORTED);
    BM_REQUIRE(bm_app_take_select(f.app, 1) == BM_OK);
    BM_REQUIRE(bm_app_play(f.app, 0) == BM_OK);
    int64_t off = 0;
    BM_REQUIRE(until_playing_from(&f, 0, &off));
    advance(&f, 6);

    /* While playing: no recording, no other session, no new settings; the
     * play is not disturbed by the attempts. */
    BM_CHECK_EQ_I(bm_app_record(f.app), BM_ERR_STATE);
    BM_CHECK_EQ_I(bm_app_session_open(f.app, f.session), BM_ERR_STATE);
    BM_CHECK_EQ_I(bm_app_session_close(f.app), BM_ERR_STATE);
    BM_CHECK_EQ_I(bm_app_session_new(f.app, "other", 0, 0), BM_ERR_STATE);
    bm_app_get_model(f.app, f.model);
    BM_CHECK_EQ_I(bm_app_set_settings(f.app, &f.model->settings), BM_ERR_STATE);
    advance(&f, 6);
    bm_engine_stats es = engine_stats(&f);
    BM_CHECK_EQ_U(es.transport_state, BM_TRANSPORT_PLAYING);
    BM_CHECK_EQ_U(audio_mismatches(&f, 1, off, FADE, es.transport_frame, 15), 0);

    /* A track is removed while it plays: it fades out, the others go on. */
    const bm_frames_t removed_at = es.transport_frame;
    BM_REQUIRE(bm_app_track_remove(f.app, f.id[1]) == BM_OK);
    advance(&f, 30);
    es = engine_stats(&f);
    BM_CHECK_EQ_U(es.transport_state, BM_TRANSPORT_PLAYING);
    BM_CHECK_EQ_U(audio_mismatches(&f, 1, off, removed_at + 4 * BLOCK, es.transport_frame, 13), 0);
    /* (between the two, the removed track's 10 ms fade: no step in it) */
    uint32_t ncap = 0;
    const bm_sample_t *out = bm_audio_dummy_captured(f.audio, 0, &ncap);
    float biggest = 0.0f;
    for (bm_frames_t p = removed_at; p < removed_at + 4 * BLOCK; p++) {
        float with = 0.0f, without = 0.0f;
        for (int t = 0; t < 4; t++) {
            with += pbt_sample(1, f.id[t], 0, p);
            if (t != 1) without += pbt_sample(1, f.id[t], 0, p);
        }
        const float v = out[off + (int64_t)p], lo = with < without ? with : without,
                    hi = with < without ? without : with;
        if (v < lo - 1e-6f) biggest = fmaxf(biggest, lo - v);
        if (v > hi + 1e-6f) biggest = fmaxf(biggest, v - hi);
    }
    BM_CHECK(biggest == 0.0f);          /* always between "with" and "without" the track */

    /* To the take of another sample rate while playing: the play stops and
     * a notice says why. */
    f.n_error = 0;
    BM_CHECK_EQ_I(bm_app_take_select(f.app, 2), BM_OK);
    BM_REQUIRE(until_engine(&f, BM_TRANSPORT_STOPPED));
    advance(&f, 3);
    bm_app_get_transport(f.app, &ti);
    BM_CHECK_EQ_U(ti.state, BM_TRANSPORT_STOPPED);
    BM_CHECK_EQ_I(f.n_error, 1);
    BM_CHECK(strstr(f.last_notice, "sample rate") != NULL);
    BM_CHECK_EQ_I(bm_app_play(f.app, BM_FRAME_NOW), BM_ERR_UNSUPPORTED);

    /* A take with a missing file plays; the notice names the file. */
    f.n_warn = 0;
    BM_REQUIRE(bm_app_take_select(f.app, 3) == BM_OK);
    poll(&f);
    BM_CHECK_EQ_I(f.n_warn, 1);
    BM_CHECK(strstr(f.last_notice, name) != NULL);
    BM_REQUIRE(bm_app_play(f.app, 256) == BM_OK);
    BM_REQUIRE(until_playing_from(&f, 256, &off));
    advance(&f, 10);
    BM_CHECK_EQ_U(audio_mismatches(&f, 3, off, 256 + FADE, engine_stats(&f).transport_frame, 9), 0);

    /* The engine is stopped while it plays, and started again: stopped, the
     * take still selected, and it plays. */
    BM_CHECK_EQ_I(bm_app_engine_stop(f.app), BM_OK);
    bm_app_get_transport(f.app, &ti);
    BM_CHECK_EQ_U(ti.state, BM_TRANSPORT_STOPPED);
    BM_CHECK_EQ_U(ti.take, 3);
    BM_CHECK_EQ_I(bm_app_take_select(f.app, 1), BM_OK);              /* to look at it */
    BM_CHECK_EQ_I(bm_app_take_select(f.app, 8), BM_ERR_NOT_FOUND);
    bm_app_get_transport(f.app, &ti);
    BM_CHECK_EQ_U(ti.take, 1);
    BM_CHECK_EQ_I(bm_app_take_select(f.app, 3), BM_OK);
    BM_CHECK_EQ_I(bm_app_play(f.app, 0), BM_ERR_STATE);
    BM_REQUIRE(bm_app_engine_start(f.app) == BM_OK);
    advance(&f, 10);
    BM_REQUIRE(bm_app_play(f.app, 0) == BM_OK);
    BM_REQUIRE(until_playing_from(&f, 0, &off));
    advance(&f, 5);
    BM_CHECK_EQ_U(audio_mismatches(&f, 3, off, FADE, engine_stats(&f).transport_frame, 9), 0);

    /* The session is closed only when stopped; then nothing is selected. */
    BM_CHECK_EQ_I(bm_app_stop(f.app), BM_OK);
    BM_REQUIRE(until_engine(&f, BM_TRANSPORT_STOPPED));
    advance(&f, 2);
    BM_CHECK_EQ_I(bm_app_session_close(f.app), BM_OK);
    bm_app_get_transport(f.app, &ti);
    BM_CHECK_EQ_U(ti.take, 0);
    BM_CHECK_EQ_U(ti.timeline_end, 0);
    BM_CHECK_EQ_I(bm_app_play(f.app, 0), BM_ERR_NOT_FOUND);
    afix_close(&f);
}

static float model_param(afix *f, uint32_t id, bm_param p, uint32_t bus_slot)
{
    bm_app_get_model(f->app, f->model);
    float v = -999.0f;
    int i = bm_model_find_track(f->model, id);
    if (i >= 0) bm_model_get_param(f->model, BM_STRIP_TRACK, (uint32_t)i, p, bus_slot, &v);
    return v;
}

/* While a take plays, its faders, mutes and solos are heard and the mixer's
 * stay where the user has them; after the stop the mixer's are heard.  The
 * tracks are told apart by the exact sum (audio_mismatches): bit t of a mask
 * = track t is heard. */
BM_TEST(the_take_is_heard_and_the_mixer_stays)
{
    afix f;
    BM_REQUIRE(afix_open(&f, BM_DUMMY_PACE_MANUAL));
    BM_REQUIRE(make_take(&f, 1, 400000, RATE, 1000));
    char dir[BM_PATH_LEN];
    take_dir(&f, 1, dir, sizeof dir);
    pbt_log w;
    BM_REQUIRE(pbt_log_create(&w, dir, 1, RATE, 60 * RATE));
    for (int t = 0; t < 4; t++) {
        pbt_log_event(&w, 0, BM_STRIP_TRACK, f.id[t], BM_PARAM_GAIN, 0, 0.0f, true);
        pbt_log_event(&w, 0, BM_STRIP_TRACK, f.id[t], BM_PARAM_PAN, 0, -1.0f, true);
        pbt_log_event(&w, 0, BM_STRIP_TRACK, f.id[t], BM_PARAM_MUTE, 0, 0.0f, true);
        pbt_log_event(&w, 0, BM_STRIP_TRACK, f.id[t], BM_PARAM_SOLO, 0, 0.0f, true);
    }
    pbt_log_event(&w, 0, BM_STRIP_MASTER, 0, BM_PARAM_GAIN, 0, 0.0f, true);
    pbt_log_event(&w, 40000, BM_STRIP_TRACK, f.id[1], BM_PARAM_MUTE, 0, 1.0f, false);
    pbt_log_event(&w, 80000, BM_STRIP_TRACK, f.id[2], BM_PARAM_SOLO, 0, 1.0f, false);
    BM_REQUIRE(pbt_log_close(&w));

    /* The user's mix: track 1 muted, track 4 soloed, track 2's fader and
     * the master down.  Choosing the take and moving in it, stopped, leaves
     * all of it alone. */
    bm_app_set_param(f.app, BM_STRIP_TRACK, f.id[0], BM_PARAM_MUTE, 0, 1.0f, BM_ORIGIN_UI, 1);
    bm_app_set_param(f.app, BM_STRIP_TRACK, f.id[3], BM_PARAM_SOLO, 0, 1.0f, BM_ORIGIN_UI, 1);
    bm_app_set_param(f.app, BM_STRIP_TRACK, f.id[1], BM_PARAM_GAIN, 0, -9.0f, BM_ORIGIN_UI, 1);
    bm_app_set_param(f.app, BM_STRIP_MASTER, 0, BM_PARAM_GAIN, 0, -6.0f, BM_ORIGIN_UI, 1);
    poll(&f);
    f.n_auto = 0;
    BM_REQUIRE(bm_app_take_select(f.app, 1) == BM_OK);
    advance(&f, 10);
    BM_REQUIRE(bm_app_seek(f.app, 90000) == BM_OK);
    advance(&f, 10);
    BM_CHECK_NEAR(model_param(&f, f.id[0], BM_PARAM_MUTE, 0), 1.0, 0);
    BM_CHECK_NEAR(model_param(&f, f.id[1], BM_PARAM_MUTE, 0), 0.0, 0);
    BM_CHECK_NEAR(model_param(&f, f.id[2], BM_PARAM_SOLO, 0), 0.0, 0);
    BM_CHECK_NEAR(model_param(&f, f.id[3], BM_PARAM_SOLO, 0), 1.0, 0);

    /* Play: the take's own mix, with its mute and its solo. */
    const bm_frames_t settle = 4800;
    int64_t off = 0;
    BM_REQUIRE(bm_app_play(f.app, 0) == BM_OK);
    BM_REQUIRE(until_playing_from(&f, 0, &off));
    while (engine_stats(&f).transport_frame < 20000) advance(&f, 1);

    /* The user goes on mixing: the model has it at once, the take's sound
     * does not change. */
    bm_app_set_param(f.app, BM_STRIP_TRACK, f.id[0], BM_PARAM_MUTE, 0, 0.0f, BM_ORIGIN_MIDI, 0);
    bm_app_set_param(f.app, BM_STRIP_TRACK, f.id[1], BM_PARAM_GAIN, 0, 0.0f, BM_ORIGIN_MIDI, 0);
    bm_app_set_param(f.app, BM_STRIP_TRACK, f.id[2], BM_PARAM_MUTE, 0, 1.0f, BM_ORIGIN_UI, 1);
    bm_app_set_param(f.app, BM_STRIP_TRACK, f.id[3], BM_PARAM_SOLO, 0, 0.0f, BM_ORIGIN_UI, 1);
    bm_app_set_param(f.app, BM_STRIP_MASTER, 0, BM_PARAM_GAIN, 0, 0.0f, BM_ORIGIN_MIDI, 0);
    while (engine_stats(&f).transport_frame < 100000) advance(&f, 1);
    BM_CHECK_EQ_U(audio_mismatches(&f, 1, off, settle, 40000, 15), 0);
    BM_CHECK_EQ_U(audio_mismatches(&f, 1, off, 40000 + settle, 80000, 13), 0);
    BM_CHECK_EQ_U(audio_mismatches(&f, 1, off, 80000 + settle, 100000, 4), 0);
    BM_CHECK_NEAR(model_param(&f, f.id[0], BM_PARAM_MUTE, 0), 0.0, 0);
    BM_CHECK_NEAR(model_param(&f, f.id[1], BM_PARAM_GAIN, 0), 0.0, 0);
    BM_CHECK_NEAR(model_param(&f, f.id[1], BM_PARAM_MUTE, 0), 0.0, 0);
    BM_CHECK_NEAR(model_param(&f, f.id[2], BM_PARAM_MUTE, 0), 1.0, 0);
    BM_CHECK_NEAR(model_param(&f, f.id[2], BM_PARAM_SOLO, 0), 0.0, 0);

    /* A seek while playing: the take's values of that place, not the
     * user's. */
    BM_REQUIRE(bm_app_seek(f.app, 50000) == BM_OK);
    BM_REQUIRE(until_playing_from(&f, 50000, &off));
    while (engine_stats(&f).transport_frame < 70000) advance(&f, 1);
    BM_CHECK_EQ_U(audio_mismatches(&f, 1, off, 50000 + settle, 70000, 13), 0);
    BM_CHECK_EQ_I(f.n_auto, 0);                      /* no page ever saw a fader move by itself */

    /* Stopped, the mixer is the user's.  A play without automation shows
     * what it has: all but track 3, at 0 dB. */
    BM_REQUIRE(bm_app_stop(f.app) == BM_OK);
    BM_REQUIRE(until_engine(&f, BM_TRANSPORT_STOPPED));
    advance(&f, 10);
    BM_CHECK_EQ_I(bm_app_set_automation_replay(f.app, false), BM_OK);
    BM_REQUIRE(bm_app_play(f.app, 1000) == BM_OK);
    BM_REQUIRE(until_playing_from(&f, 1000, &off));
    while (engine_stats(&f).transport_frame < 10000) advance(&f, 1);
    BM_CHECK_EQ_U(audio_mismatches(&f, 1, off, 1000 + FADE, 10000, 11), 0);

    /* Without automation the controls are heard while the take plays. */
    bm_app_set_param(f.app, BM_STRIP_TRACK, f.id[0], BM_PARAM_MUTE, 0, 1.0f, BM_ORIGIN_UI, 1);
    const bm_frames_t at = engine_stats(&f).transport_frame;
    while (engine_stats(&f).transport_frame < at + 10000) advance(&f, 1);
    BM_CHECK_EQ_U(audio_mismatches(&f, 1, off, at + settle, at + 10000, 10), 0);

    /* A seek that is stopped before it plays gives the mixer back, too. */
    BM_CHECK_EQ_I(bm_app_set_automation_replay(f.app, true), BM_OK);
    BM_REQUIRE(bm_app_seek(f.app, 90000) == BM_OK);
    BM_REQUIRE(until_playing_from(&f, 90000, &off));
    advance(&f, 10);
    BM_REQUIRE(bm_app_seek(f.app, 45000) == BM_OK);
    BM_REQUIRE(bm_app_stop(f.app) == BM_OK);
    BM_REQUIRE(until_engine(&f, BM_TRANSPORT_STOPPED));
    advance(&f, 10);
    BM_CHECK_EQ_I(bm_app_set_automation_replay(f.app, false), BM_OK);
    BM_REQUIRE(bm_app_play(f.app, 1000) == BM_OK);
    BM_REQUIRE(until_playing_from(&f, 1000, &off));
    while (engine_stats(&f).transport_frame < 10000) advance(&f, 1);
    BM_CHECK_EQ_U(audio_mismatches(&f, 1, off, 1000 + FADE, 10000, 10), 0);
    BM_CHECK_EQ_I(f.n_auto, 0);

    bm_status st;
    bm_app_get_status(f.app, &st);
    BM_CHECK_EQ_U(st.play.auto_late, 0);
    BM_CHECK_EQ_U(st.engine.timed_dropped, 0);
    afix_close(&f);
}

/* What the left output should be at take frame p, with what was cut. */
static float with_cut(const afix *f, uint32_t take, bm_frames_t p, bm_span cut, unsigned mask)
{
    const uint32_t F = BM_PLAYBACK_CUT_FADE_MS * RATE / 1000u;
    float sum = 0.0f;
    for (unsigned t = 0; t < 4; t++) {
        float g = 1.0f;
        if (mask & (1u << t)) {
            if (p >= cut.from && p < cut.to) g = 0.0f;
            else if (p < cut.from && cut.from - p <= F) g = (float)(cut.from - p) / (float)(F + 1);
            else if (p >= cut.to && p - cut.to < F) g = (float)(p - cut.to + 1) / (float)(F + 1);
        }
        sum += pbt_sample(take, f->id[t], 0, p) * g;
    }
    return sum;
}

static uint64_t cut_mismatches(afix *f, int64_t offset, bm_frames_t from, bm_frames_t to, bm_span cut,
                               unsigned mask)
{
    uint32_t n = 0;
    const bm_sample_t *out = bm_audio_dummy_captured(f->audio, 0, &n);
    uint64_t bad = 0;
    for (bm_frames_t p = from; p < to; p++) {
        const int64_t at = offset + (int64_t)p;
        if (!out || at < 0 || at >= (int64_t)n ||
            fabsf(out[at] - with_cut(f, 1, p, cut, mask)) > 1e-6f)
            bad++;
    }
    return bad;
}

BM_TEST(deleted_parts_are_silent)
{
    afix f;
    BM_REQUIRE(afix_open(&f, BM_DUMMY_PACE_MANUAL));
    const bm_frames_t len = 400000;
    BM_REQUIRE(make_take(&f, 1, len, RATE, 1000));
    BM_REQUIRE(bm_app_take_select(f.app, 1) == BM_OK);
    advance(&f, 10);

    BM_CHECK_EQ_I(bm_app_take_cut(f.app, 7, 0, 10, NULL, 0), BM_ERR_NOT_FOUND);
    BM_CHECK_EQ_I(bm_app_take_cut(f.app, 1, 10, 10, NULL, 0), BM_ERR_INVALID);
    BM_CHECK_EQ_I(bm_app_take_cut(f.app, 1, len, len + 5, NULL, 0), BM_ERR_INVALID);
    const uint32_t stranger = 4711;
    BM_CHECK_EQ_I(bm_app_take_cut(f.app, 1, 0, 10, &stranger, 1), BM_ERR_NOT_FOUND);
    BM_CHECK_EQ_I(bm_app_take_undo(f.app, 1), BM_ERR_NOT_FOUND);
    BM_CHECK_EQ_I(bm_app_take_redo(f.app, 1), BM_ERR_NOT_FOUND);

    /* Two of the four tracks, a stretch that is on no block boundary. */
    const bm_span cut = { 20011, 33333 };
    const uint32_t two[2] = { f.id[0], f.id[2] };
    f.n_takes = 0;
    BM_REQUIRE(bm_app_take_cut(f.app, 1, cut.from, cut.to, two, 2) == BM_OK);
    poll(&f);
    BM_CHECK_EQ_I(f.n_takes, 1);
    BM_CHECK_EQ_I(bm_app_take_cut(f.app, 1, cut.from + 5, cut.to, two, 1), BM_OK);   /* gone already */
    poll(&f);
    BM_CHECK_EQ_I(f.n_takes, 1);

    int64_t off = 0;
    BM_REQUIRE(bm_app_play(f.app, 10001) == BM_OK);
    BM_REQUIRE(until_playing_from(&f, 10001, &off));
    advance(&f, 110);
    BM_CHECK(engine_stats(&f).transport_frame > cut.to + 2000);
    BM_CHECK_EQ_U(cut_mismatches(&f, off, 10001 + FADE, engine_stats(&f).transport_frame, cut, 5), 0);
    /* A play that begins inside it. */
    BM_REQUIRE(bm_app_seek(f.app, 25000) == BM_OK);
    BM_REQUIRE(until_playing_from(&f, 25000, &off));
    advance(&f, 50);
    BM_CHECK_EQ_U(cut_mismatches(&f, off, 25000 + FADE, engine_stats(&f).transport_frame, cut, 5), 0);

    /* While it plays: what was read ahead is read again, the play goes on
     * where it was. */
    const bm_frames_t at = engine_stats(&f).transport_frame;
    const bm_span next = { at + 3000, at + 9000 };
    BM_REQUIRE(bm_app_take_cut(f.app, 1, next.from, next.to, NULL, 0) == BM_OK);
    bm_transport_info ti;
    bm_app_get_transport(f.app, &ti);
    BM_CHECK_EQ_U(ti.state, BM_TRANSPORT_PLAYING);
    advance(&f, 20);
    BM_REQUIRE(until_engine(&f, BM_TRANSPORT_PLAYING));
    bm_engine_stats es = engine_stats(&f);
    off = (int64_t)es.frames - (int64_t)es.transport_frame;
    BM_CHECK(es.transport_frame >= at && es.transport_frame < at + 40 * BLOCK);
    while (engine_stats(&f).transport_frame < next.to + 2000) advance(&f, 1);
    BM_CHECK_EQ_U(cut_mismatches(&f, off, es.transport_frame > next.from ? es.transport_frame : next.from,
                                 next.to + 2000, next, 15), 0);
    BM_CHECK_EQ_I(bm_app_stop(f.app), BM_OK);
    BM_REQUIRE(until_engine(&f, BM_TRANSPORT_STOPPED));
    advance(&f, 3);

    /* The session is opened again: the cuts are still there.  Undo brings
     * the samples back exactly: the files were never touched. */
    BM_REQUIRE(bm_app_session_open(f.app, f.session) == BM_OK);
    advance(&f, 10);
    BM_REQUIRE(bm_app_take_select(f.app, 1) == BM_OK);
    BM_REQUIRE(bm_app_play(f.app, 19000) == BM_OK);
    BM_REQUIRE(until_playing_from(&f, 19000, &off));
    advance(&f, 30);
    BM_CHECK_EQ_U(cut_mismatches(&f, off, 19000 + FADE, engine_stats(&f).transport_frame, cut, 5), 0);
    BM_CHECK_EQ_I(bm_app_stop(f.app), BM_OK);
    BM_REQUIRE(until_engine(&f, BM_TRANSPORT_STOPPED));
    advance(&f, 3);
    BM_CHECK_EQ_I(bm_app_take_undo(f.app, 1), BM_OK);
    BM_CHECK_EQ_I(bm_app_take_undo(f.app, 1), BM_OK);
    BM_CHECK_EQ_I(bm_app_take_undo(f.app, 1), BM_ERR_NOT_FOUND);
    BM_REQUIRE(bm_app_play(f.app, 19000) == BM_OK);
    BM_REQUIRE(until_playing_from(&f, 19000, &off));
    advance(&f, 80);
    BM_CHECK_EQ_U(audio_mismatches(&f, 1, off, 19000 + FADE, engine_stats(&f).transport_frame, 15), 0);
    BM_CHECK_EQ_I(bm_app_take_redo(f.app, 1), BM_OK);

    /* A damaged list: the take plays as it was recorded, and it is said. */
    BM_CHECK_EQ_I(bm_app_stop(f.app), BM_OK);
    BM_REQUIRE(until_engine(&f, BM_TRANSPORT_STOPPED));
    advance(&f, 3);
    char dir[BM_PATH_LEN];
    take_dir(&f, 1, dir, sizeof dir);
    BM_REQUIRE(pbt_write_text(dir, "edits.json", "{\"format\":"));
    BM_REQUIRE(bm_app_session_open(f.app, f.session) == BM_OK);
    advance(&f, 10);
    BM_CHECK_EQ_I(f.n_warn, 0);
    BM_REQUIRE(bm_app_take_select(f.app, 1) == BM_OK);
    BM_REQUIRE(bm_app_play(f.app, 19000) == BM_OK);
    BM_REQUIRE(until_playing_from(&f, 19000, &off));
    advance(&f, 30);
    BM_CHECK_EQ_I(f.n_warn, 1);
    BM_CHECK_EQ_U(audio_mismatches(&f, 1, off, 19000 + FADE, engine_stats(&f).transport_frame, 15), 0);
    BM_CHECK_EQ_I(bm_app_take_cut(f.app, 1, 5, 10, NULL, 0), BM_ERR_FORMAT);
    bm_status st;
    bm_app_get_status(f.app, &st);
    BM_CHECK_EQ_U(st.play.underruns, 0);
    afix_close(&f);
}

BM_TEST(deleting_takes)
{
    afix f;
    BM_REQUIRE(afix_open(&f, BM_DUMMY_PACE_MANUAL));
    for (uint32_t n = 1; n <= 4; n++) BM_REQUIRE(make_take(&f, n, 10000 * n, RATE, 1000 * n));
    BM_REQUIRE(bm_app_session_open(f.app, f.session) == BM_OK);
    advance(&f, 10);
    bm_transport_info ti;
    BM_CHECK_EQ_I(bm_app_take_delete(f.app, 0), BM_ERR_NOT_FOUND);
    BM_CHECK_EQ_I(bm_app_take_delete(f.app, 9), BM_ERR_NOT_FOUND);

    /* Not while anything plays, also not another take. */
    BM_REQUIRE(bm_app_take_select(f.app, 2) == BM_OK);
    int64_t off;
    BM_REQUIRE(bm_app_play(f.app, 0) == BM_OK);
    BM_REQUIRE(until_playing_from(&f, 0, &off));
    BM_CHECK_EQ_I(bm_app_take_delete(f.app, 2), BM_ERR_STATE);
    BM_CHECK_EQ_I(bm_app_take_delete(f.app, 1), BM_ERR_STATE);
    BM_CHECK_EQ_I(bm_app_stop(f.app), BM_OK);
    BM_REQUIRE(until_engine(&f, BM_TRANSPORT_STOPPED));
    advance(&f, 3);

    /* The selected one, which playback has open: the one behind it is next. */
    char dir[BM_PATH_LEN];
    BM_CHECK_EQ_I(bm_app_take_delete(f.app, 2), BM_OK);
    take_dir(&f, 2, dir, sizeof dir);
    BM_CHECK_EQ_I(bm_fs_stat(dir, NULL), BM_ERR_NOT_FOUND);
    bm_app_get_transport(f.app, &ti);
    BM_CHECK(ti.take == 3 && ti.frame == 0 && ti.take_start == 10000 && ti.timeline_end == 80000);
    BM_REQUIRE(bm_app_play(f.app, BM_FRAME_NOW) == BM_OK);
    BM_REQUIRE(until_playing_from(&f, 0, &off));
    advance(&f, 20);
    BM_CHECK_EQ_U(audio_mismatches(&f, 3, off, FADE, engine_stats(&f).transport_frame, 15), 0);
    BM_CHECK_EQ_I(bm_app_stop(f.app), BM_OK);
    BM_REQUIRE(until_engine(&f, BM_TRANSPORT_STOPPED));
    advance(&f, 3);

    /* Another one: the selection stays.  The last one: the one before it.
     * An unfinished one: no. */
    BM_CHECK_EQ_I(bm_app_take_delete(f.app, 1), BM_OK);
    bm_app_get_transport(f.app, &ti);
    BM_CHECK(ti.take == 3 && ti.take_start == 0);
    BM_REQUIRE(bm_app_take_select(f.app, 4) == BM_OK);
    advance(&f, 3);
    BM_CHECK_EQ_I(bm_app_take_delete(f.app, 4), BM_OK);
    bm_app_get_transport(f.app, &ti);
    BM_CHECK_EQ_U(ti.take, 3);
    take_dir(&f, 3, dir, sizeof dir);
    BM_REQUIRE(pbt_write_text(dir, "RECORDING", "x"));
    BM_REQUIRE(make_take(&f, 5, 500, RATE, 9000));
    BM_CHECK_EQ_I(bm_app_take_select(f.app, 5), BM_OK);               /* lists them again */
    BM_CHECK_EQ_I(bm_app_take_delete(f.app, 3), BM_ERR_STATE);
    BM_CHECK_EQ_I(bm_app_take_cut(f.app, 3, 0, 5, NULL, 0), BM_ERR_STATE);
    char marker[BM_PATH_LEN];
    BM_REQUIRE(bm_path_join(marker, sizeof marker, dir, "RECORDING") && bm_fs_remove(marker) == BM_OK);
    BM_CHECK_EQ_I(bm_app_take_delete(f.app, 5), BM_OK);
    BM_CHECK_EQ_I(bm_app_take_delete(f.app, 3), BM_OK);
    bm_app_get_transport(f.app, &ti);
    BM_CHECK(ti.take == 0 && ti.take_length == 0 && ti.timeline_end == 0);
    BM_CHECK_EQ_I(bm_app_play(f.app, 0), BM_ERR_NOT_FOUND);
    BM_CHECK_EQ_I(f.n_warn + f.n_error, 0);
    afix_close(&f);
}

/* An edit of the mix that is not saved yet goes with the take, and a new
 * take of the same number has nothing of it.  Cuts and the mix live side by
 * side in one take. */
BM_TEST(the_mix_goes_with_the_take)
{
    static bm_take_values mix;
    afix f;
    BM_REQUIRE(afix_open(&f, BM_DUMMY_PACE_MANUAL));
    for (uint32_t n = 1; n <= 2; n++) BM_REQUIRE(make_take(&f, n, 50000, RATE, 1000 * n));
    BM_REQUIRE(bm_app_session_open(f.app, f.session) == BM_OK);
    advance(&f, 10);
    BM_REQUIRE(bm_app_take_select(f.app, 2) == BM_OK);
    BM_CHECK_EQ_I(bm_app_take_set_param(f.app, BM_STRIP_TRACK, f.id[0], BM_PARAM_MUTE, 0, 1.0f, 1), BM_OK);
    BM_CHECK_EQ_I(bm_app_take_cut(f.app, 2, 100, 900, NULL, 0), BM_OK);
    BM_CHECK_EQ_I(bm_app_take_undo(f.app, 2), BM_OK);
    bm_app_get_take_mix(f.app, &mix);
    BM_CHECK(mix.take == 2 && mix.n == 1 && mix.v[0].source == BM_TAKE_EDITED);

    /* Deleted at once, with another take selected meanwhile or not. */
    BM_CHECK_EQ_I(bm_app_take_delete(f.app, 2), BM_OK);
    BM_REQUIRE(make_take(&f, 2, 50000, RATE, 3000));
    BM_REQUIRE(bm_app_take_select(f.app, 2) == BM_OK);
    bm_app_get_take_mix(f.app, &mix);
    BM_CHECK(mix.take == 2 && mix.n == 0);
    BM_CHECK_EQ_I(bm_app_take_set_param(f.app, BM_STRIP_TRACK, f.id[0], BM_PARAM_MUTE, 0, 1.0f, 1), BM_OK);
    BM_REQUIRE(bm_app_take_select(f.app, 1) == BM_OK);
    BM_CHECK_EQ_I(bm_app_take_delete(f.app, 2), BM_OK);
    bm_app_get_take_mix(f.app, &mix);
    BM_CHECK(mix.take == 1 && mix.n == 0);
    bm_sleep_ns(600 * 1000000ull);
    poll(&f);
    char dir[BM_PATH_LEN];
    take_dir(&f, 2, dir, sizeof dir);
    BM_CHECK_EQ_I(bm_fs_stat(dir, NULL), BM_ERR_NOT_FOUND);
    BM_CHECK_EQ_I(f.n_warn + f.n_error, 0);
    afix_close(&f);
}

/* The take's mix beside the live one: what it shows at each place, edits
 * that are heard in the take and nowhere else, and their file. */
static bm_take_values mix_now;

static int take_value(afix *f, bm_strip_kind kind, uint32_t id, bm_param p, float *v)
{
    bm_app_get_take_mix(f->app, &mix_now);
    for (uint32_t i = 0; i < mix_now.n; i++) {
        const bm_take_value *t = &mix_now.v[i];
        if (t->strip_kind != kind || t->strip_id != id || t->param != p) continue;
        *v = t->value;
        return t->source;
    }
    *v = -1000.0f;
    return BM_TAKE_NONE;
}

BM_TEST(session_undo_restores_recorded_send_at_the_playhead)
{
    afix f;
    BM_REQUIRE(afix_open(&f, BM_DUMMY_PACE_MANUAL));
    uint32_t bus;
    BM_REQUIRE(bm_app_bus_add(f.app, "Recorded send bus", &bus) == BM_OK);
    BM_REQUIRE(make_take(&f, 1, 100000, RATE, 1000));
    char dir[BM_PATH_LEN];
    take_dir(&f, 1, dir, sizeof dir);
    pbt_log w;
    BM_REQUIRE(pbt_log_create(&w, dir, 1, RATE, 60 * RATE));
    pbt_log_event(&w, 0, BM_STRIP_TRACK, f.id[0], BM_PARAM_SEND, bus, -6.0f, true);
    BM_REQUIRE(pbt_log_close(&w));
    BM_REQUIRE(bm_app_take_select(f.app, 1) == BM_OK);
    BM_REQUIRE(bm_app_take_set_param(f.app, BM_STRIP_TRACK, f.id[0], BM_PARAM_GAIN, 0, -3.0f, 1) == BM_OK);
    BM_REQUIRE(bm_app_bus_remove(f.app, bus) == BM_OK);
    bm_app_get_take_mix(f.app, &mix_now);
    BM_CHECK_EQ_U(mix_now.n, 1);
    BM_REQUIRE(bm_app_session_step(f.app, false) == BM_OK);
    bm_app_get_take_mix(f.app, &mix_now);
    BM_CHECK_EQ_U(mix_now.take, 1);
    bool send = false;
    for (uint32_t i = 0; i < mix_now.n; i++) {
        bm_take_value *v = &mix_now.v[i];
        if (v->param == BM_PARAM_SEND && v->strip_id == f.id[0] && v->bus_id == bus) {
            send = true;
            BM_CHECK_EQ_I(v->source, BM_TAKE_RECORDED);
            BM_CHECK_NEAR(v->value, -6.0f, 0);
        }
    }
    BM_CHECK(send);
    float gain;
    BM_CHECK_EQ_I(take_value(&f, BM_STRIP_TRACK, f.id[0], BM_PARAM_GAIN, &gain), BM_TAKE_EDITED);
    BM_CHECK_NEAR(gain, -3.0f, 0);
    afix_close(&f);
}

BM_TEST(history_interleaves_mixer_cuts_and_take_overrides)
{
    afix f;
    BM_REQUIRE(afix_open(&f, BM_DUMMY_PACE_MANUAL));
    BM_REQUIRE(make_take(&f, 1, 4000, RATE, 1000));
    BM_REQUIRE(make_take(&f, 2, 4000, RATE, 2000));
    const uint32_t id = f.id[0];
    const bm_strip_kind track = BM_STRIP_TRACK;
    char dir[BM_PATH_LEN];
    take_dir(&f, 1, dir, sizeof dir);
    BM_REQUIRE(bm_app_take_select(f.app, 1) == BM_OK);
    BM_REQUIRE(bm_app_take_set_param_edit(f.app, track, id, BM_PARAM_GAIN, 0, -4, 1, "g") == BM_OK);
    BM_REQUIRE(bm_app_take_set_param_edit(f.app, track, id, BM_PARAM_GAIN, 0, -8, 1, "g") == BM_OK);
    BM_REQUIRE(bm_app_take_cut(f.app, 1, 100, 300, &id, 1) == BM_OK);
    BM_REQUIRE(bm_app_set_param(f.app, track, id, BM_PARAM_GAIN, 0, -5, BM_ORIGIN_UI, 2) == BM_OK);
    BM_REQUIRE(bm_app_take_reset_param(f.app, track, id, BM_PARAM_GAIN, 0) == BM_OK);
    BM_REQUIRE(bm_app_take_select(f.app, 2) == BM_OK);
    BM_REQUIRE(bm_app_seek(f.app, 75) == BM_OK);

    static bm_take_mix mix;
    bm_edits cuts = { 0 };
    BM_REQUIRE(bm_app_session_step(f.app, false) == BM_OK); /* per-param reset */
    BM_REQUIRE(bm_take_mix_load(dir, &mix) == BM_OK && mix.n == 1);
    BM_CHECK_NEAR(mix.edit[0].value, -8, 0);
    BM_REQUIRE(bm_app_session_step(f.app, false) == BM_OK); /* live fader */
    BM_CHECK_NEAR(model_param(&f, id, BM_PARAM_GAIN, 0), 0, 0);
    BM_REQUIRE(bm_app_session_step(f.app, false) == BM_OK); /* cut */
    BM_REQUIRE(bm_edits_load(dir, &cuts) == BM_OK);
    BM_CHECK_EQ_U(cuts.n, 0);
    bm_edits_free(&cuts);
    BM_REQUIRE(bm_app_session_step(f.app, false) == BM_OK); /* both take fader moves */
    BM_REQUIRE(bm_take_mix_load(dir, &mix) == BM_OK);
    BM_CHECK_EQ_U(mix.n, 0);
    bm_transport_info t;
    bm_app_get_transport(f.app, &t);
    BM_CHECK_EQ_U(t.take, 2);
    BM_CHECK_EQ_U(t.frame, 75);

    BM_REQUIRE(bm_app_session_step(f.app, true) == BM_OK);
    BM_REQUIRE(bm_app_session_step(f.app, true) == BM_OK);
    BM_REQUIRE(bm_edits_load(dir, &cuts) == BM_OK && cuts.applied == 1);
    BM_CHECK_EQ_U(cuts.cut[0].span.from, 100);
    bm_edits_free(&cuts);
    BM_REQUIRE(bm_app_session_step(f.app, true) == BM_OK);
    BM_CHECK_NEAR(model_param(&f, id, BM_PARAM_GAIN, 0), -5, 0);
    BM_REQUIRE(bm_app_session_step(f.app, true) == BM_OK);
    BM_REQUIRE(bm_take_mix_load(dir, &mix) == BM_OK);
    BM_CHECK_EQ_U(mix.n, 0);

    /* A legacy take undo and a cut that displaces its redo suffix are both
     * journalled. Reversing the branch restores the original suffix. */
    BM_REQUIRE(bm_app_take_undo(f.app, 1) == BM_OK);
    BM_REQUIRE(bm_app_take_cut(f.app, 1, 700, 900, &id, 1) == BM_OK);
    BM_REQUIRE(bm_app_session_step(f.app, false) == BM_OK);
    BM_REQUIRE(bm_app_session_step(f.app, false) == BM_OK);
    BM_REQUIRE(bm_edits_load(dir, &cuts) == BM_OK && cuts.applied == 1);
    BM_CHECK_EQ_U(cuts.cut[0].span.from, 100);
    bm_edits_free(&cuts);

    BM_REQUIRE(bm_app_take_select(f.app, 1) == BM_OK);
    BM_REQUIRE(bm_app_take_set_param(f.app, track, id, BM_PARAM_GAIN, 0, -3, 1) == BM_OK);
    BM_REQUIRE(bm_app_take_set_param(f.app, track, id, BM_PARAM_MUTE, 0, 1, 1) == BM_OK);
    BM_REQUIRE(bm_app_take_reset(f.app) == BM_OK);
    BM_REQUIRE(bm_app_session_step(f.app, false) == BM_OK);
    float gain;
    BM_CHECK_EQ_I(take_value(&f, track, id, BM_PARAM_GAIN, &gain), BM_TAKE_EDITED);
    BM_CHECK_NEAR(gain, -3, 0);
    BM_REQUIRE(bm_take_mix_load(dir, &mix) == BM_OK);
    BM_CHECK_EQ_U(mix.n, 2);
    BM_REQUIRE(bm_app_session_step(f.app, true) == BM_OK);
    BM_REQUIRE(bm_app_take_delete(f.app, 1) == BM_OK);
    BM_REQUIRE(make_take(&f, 1, 4000, RATE, 3000));
    BM_REQUIRE(bm_app_session_step(f.app, false) == BM_OK); /* skips deleted take: undo live fader */
    BM_CHECK_NEAR(model_param(&f, id, BM_PARAM_GAIN, 0), 0, 0);
    BM_REQUIRE(bm_take_mix_load(dir, &mix) == BM_OK);
    BM_CHECK_EQ_U(mix.n, 0);
    afix_close(&f);
}

BM_TEST(the_mix_of_the_take_is_edited)
{
    const bm_strip_kind TRK = BM_STRIP_TRACK;
    afix f;
    BM_REQUIRE(afix_open(&f, BM_DUMMY_PACE_MANUAL));
    float v;
    BM_CHECK_EQ_I(take_value(&f, TRK, f.id[0], BM_PARAM_GAIN, &v), BM_TAKE_NONE);
    BM_CHECK_EQ_U(mix_now.take, 0);
    BM_CHECK_EQ_I(bm_app_take_set_param(f.app, TRK, f.id[0], BM_PARAM_MUTE, 0, 1.0f, 1), BM_ERR_NOT_FOUND);
    BM_CHECK_EQ_I(bm_app_take_reset(f.app), BM_ERR_NOT_FOUND);

    BM_REQUIRE(make_take(&f, 1, 400000, RATE, 1000));
    BM_REQUIRE(make_take(&f, 2, 100000, RATE, 2000));
    char dir[BM_PATH_LEN], file[BM_PATH_LEN];
    take_dir(&f, 1, dir, sizeof dir);
    BM_REQUIRE(bm_path_join(file, sizeof file, dir, "mix.json"));
    pbt_log w;
    BM_REQUIRE(pbt_log_create(&w, dir, 1, RATE, 60 * RATE));
    for (int t = 0; t < 4; t++) {
        pbt_log_event(&w, 0, TRK, f.id[t], BM_PARAM_GAIN, 0, 0.0f, true);
        pbt_log_event(&w, 0, TRK, f.id[t], BM_PARAM_PAN, 0, -1.0f, true);
        pbt_log_event(&w, 0, TRK, f.id[t], BM_PARAM_MUTE, 0, 0.0f, true);
        pbt_log_event(&w, 0, TRK, f.id[t], BM_PARAM_SOLO, 0, 0.0f, true);
    }
    pbt_log_event(&w, 40000, TRK, f.id[1], BM_PARAM_MUTE, 0, 1.0f, false);
    pbt_log_event(&w, 80000, TRK, f.id[2], BM_PARAM_MUTE, 0, 1.0f, false);
    BM_REQUIRE(pbt_log_close(&w));

    /* The recorded values of the place; the live ones are not among them. */
    bm_app_set_param(f.app, TRK, f.id[0], BM_PARAM_GAIN, 0, -9.0f, BM_ORIGIN_UI, 1);
    BM_REQUIRE(bm_app_take_select(f.app, 1) == BM_OK);
    f.n_take_mix = 0;
    poll(&f);
    BM_CHECK_EQ_I(f.n_take_mix, 1);
    BM_CHECK_EQ_I(take_value(&f, TRK, f.id[0], BM_PARAM_GAIN, &v), BM_TAKE_RECORDED);
    BM_CHECK_NEAR(v, 0.0, 0);
    BM_CHECK_EQ_U(mix_now.take, 1);
    BM_CHECK_EQ_U(mix_now.n, 16);
    BM_CHECK_EQ_I(take_value(&f, BM_STRIP_MASTER, 0, BM_PARAM_GAIN, &v), BM_TAKE_NONE);
    BM_CHECK_EQ_I(take_value(&f, TRK, f.id[1], BM_PARAM_MUTE, &v), BM_TAKE_RECORDED);
    BM_CHECK_NEAR(v, 0.0, 0);
    BM_REQUIRE(bm_app_seek(f.app, 50000) == BM_OK);
    poll(&f);
    BM_CHECK_EQ_I(f.n_take_mix, 2);
    BM_CHECK_EQ_I(take_value(&f, TRK, f.id[1], BM_PARAM_MUTE, &v), BM_TAKE_RECORDED);
    BM_CHECK_NEAR(v, 1.0, 0);

    /* Edits: what makes no sense, and one that does. */
    BM_CHECK_EQ_I(bm_app_take_set_param(f.app, TRK, f.id[0], BM_PARAM_REC_ARM, 0, 1.0f, 1), BM_ERR_INVALID);
    BM_CHECK_EQ_I(bm_app_take_set_param(f.app, TRK, 9999, BM_PARAM_MUTE, 0, 1.0f, 1), BM_ERR_NOT_FOUND);
    BM_CHECK_EQ_I(bm_app_take_set_param(f.app, TRK, f.id[0], BM_PARAM_SEND, 9999, 1.0f, 1), BM_ERR_NOT_FOUND);
    BM_CHECK_EQ_I(bm_app_take_reset_param(f.app, TRK, f.id[0], BM_PARAM_MUTE, 0), BM_ERR_NOT_FOUND);
    f.n_take_param = 0;
    BM_CHECK_EQ_I(bm_app_take_set_param(f.app, TRK, f.id[0], BM_PARAM_MUTE, 0, 1.0f, 7), BM_OK);
    BM_CHECK_EQ_I(bm_app_take_set_param(f.app, TRK, f.id[0], BM_PARAM_MUTE, 0, 1.0f, 7), BM_OK);
    BM_CHECK_EQ_I(bm_app_take_set_param(f.app, TRK, f.id[1], BM_PARAM_MUTE, 0, 0.0f, 7), BM_OK);
    poll(&f);
    BM_CHECK_EQ_I(f.n_take_param, 2);
    BM_CHECK_EQ_U(f.last_take.strip_id, f.id[1]);
    BM_CHECK_EQ_U(f.last_take.client, 7);
    BM_CHECK_EQ_U(f.last_take.take_source, BM_TAKE_EDITED);
    BM_CHECK_EQ_I(take_value(&f, TRK, f.id[0], BM_PARAM_MUTE, &v), BM_TAKE_EDITED);
    BM_CHECK_NEAR(model_param(&f, f.id[0], BM_PARAM_MUTE, 0), 0.0, 0);      /* live: as it was */

    /* Heard in the take from its first sample: without track 1, and with
     * track 2 although its mute was recorded. */
    const bm_frames_t settle = 4800;
    int64_t off = 0;
    BM_REQUIRE(bm_app_play(f.app, 0) == BM_OK);
    BM_REQUIRE(until_playing_from(&f, 0, &off));
    while (engine_stats(&f).transport_frame < 90000) advance(&f, 1);
    BM_CHECK_EQ_U(audio_mismatches(&f, 1, off, settle, 80000, 14), 0);
    BM_CHECK_EQ_U(audio_mismatches(&f, 1, off, 80000 + settle, 90000, 10), 0);
    /* The page followed the automation, and not under an edit. */
    BM_CHECK_EQ_I(take_value(&f, TRK, f.id[2], BM_PARAM_MUTE, &v), BM_TAKE_RECORDED);
    BM_CHECK_NEAR(v, 1.0, 0);
    BM_CHECK_EQ_I(take_value(&f, TRK, f.id[1], BM_PARAM_MUTE, &v), BM_TAKE_EDITED);
    BM_CHECK_NEAR(v, 0.0, 0);

    /* At its end the take is back at its start, and so is its mix. */
    BM_REQUIRE(bm_app_play(f.app, 0) == BM_OK);
    BM_REQUIRE(until_playing_from(&f, 0, &off));
    BM_REQUIRE(bm_app_seek(f.app, 0) == BM_OK);
    BM_REQUIRE(until_playing_from(&f, 0, &off));
    while (engine_stats(&f).transport_state == BM_TRANSPORT_PLAYING) advance(&f, 1);
    advance(&f, 2);
    BM_CHECK_EQ_I(take_value(&f, TRK, f.id[2], BM_PARAM_MUTE, &v), BM_TAKE_RECORDED);
    BM_CHECK_NEAR(v, 0.0, 0);
    BM_REQUIRE(bm_app_play(f.app, 90000) == BM_OK);
    BM_REQUIRE(until_playing_from(&f, 90000, &off));

    /* Changed while it plays: track 4 alone, then as recorded. */
    BM_CHECK_EQ_I(bm_app_take_set_param(f.app, TRK, f.id[3], BM_PARAM_SOLO, 0, 1.0f, 7), BM_OK);
    bm_frames_t at = engine_stats(&f).transport_frame;
    while (engine_stats(&f).transport_frame < at + 10000) advance(&f, 1);
    BM_CHECK_EQ_U(audio_mismatches(&f, 1, off, at + settle, at + 10000, 8), 0);
    BM_CHECK_EQ_I(bm_app_take_reset_param(f.app, TRK, f.id[3], BM_PARAM_SOLO, 0), BM_OK);
    BM_CHECK_EQ_I(bm_app_take_reset_param(f.app, TRK, f.id[1], BM_PARAM_MUTE, 0), BM_OK);
    at = engine_stats(&f).transport_frame;
    while (engine_stats(&f).transport_frame < at + 10000) advance(&f, 1);
    BM_CHECK_EQ_U(audio_mismatches(&f, 1, off, at + settle, at + 10000, 8), 0);
    BM_CHECK_EQ_I(take_value(&f, TRK, f.id[1], BM_PARAM_MUTE, &v), BM_TAKE_RECORDED);
    BM_CHECK_NEAR(v, 1.0, 0);
    BM_CHECK_EQ_I(bm_app_take_reset(f.app), BM_OK);
    at = engine_stats(&f).transport_frame;
    while (engine_stats(&f).transport_frame < at + 10000) advance(&f, 1);
    BM_CHECK_EQ_U(audio_mismatches(&f, 1, off, at + settle, at + 10000, 9), 0);

    /* With AUTOMATION off the take goes through the live mix: no edits. */
    BM_CHECK_EQ_I(bm_app_take_set_param(f.app, TRK, f.id[1], BM_PARAM_MUTE, 0, 1.0f, 7), BM_OK);
    BM_CHECK_EQ_I(bm_app_set_param(f.app, TRK, f.id[0], BM_PARAM_GAIN, 0, 0.0f, BM_ORIGIN_UI, 1), BM_OK);
    BM_REQUIRE(bm_app_stop(f.app) == BM_OK);
    BM_REQUIRE(until_engine(&f, BM_TRANSPORT_STOPPED));
    advance(&f, 10);
    BM_CHECK_EQ_I(bm_app_set_automation_replay(f.app, false), BM_OK);
    BM_REQUIRE(bm_app_play(f.app, 1000) == BM_OK);
    BM_REQUIRE(until_playing_from(&f, 1000, &off));
    BM_CHECK_EQ_I(bm_app_take_set_param(f.app, TRK, f.id[2], BM_PARAM_MUTE, 0, 1.0f, 7), BM_OK);
    while (engine_stats(&f).transport_frame < 20000) advance(&f, 1);
    BM_CHECK_EQ_U(audio_mismatches(&f, 1, off, 1000 + settle, 20000, 15), 0);
    BM_CHECK_EQ_I(bm_app_set_automation_replay(f.app, true), BM_OK);

    /* On to another take in the middle of it: that one has no edits. */
    BM_REQUIRE(bm_app_take_select(f.app, 2) == BM_OK);
    BM_REQUIRE(until_playing_from(&f, 0, &off));
    while (engine_stats(&f).transport_frame < 20000) advance(&f, 1);
    BM_CHECK_EQ_U(audio_mismatches(&f, 2, off, settle, 20000, 15), 0);
    bm_app_get_take_mix(f.app, &mix_now);
    BM_CHECK_EQ_U(mix_now.take, 2);
    BM_CHECK_EQ_U(mix_now.n, 0);
    BM_REQUIRE(bm_app_stop(f.app) == BM_OK);
    BM_REQUIRE(until_engine(&f, BM_TRANSPORT_STOPPED));

    /* Take 1's are in its file, and back when the session is opened again. */
    BM_CHECK_EQ_I(bm_fs_stat(file, NULL), BM_OK);
    BM_REQUIRE(bm_app_session_open(f.app, f.session) == BM_OK);
    BM_REQUIRE(bm_app_take_select(f.app, 1) == BM_OK);
    BM_CHECK_EQ_I(take_value(&f, TRK, f.id[1], BM_PARAM_MUTE, &v), BM_TAKE_EDITED);
    BM_CHECK_EQ_I(take_value(&f, TRK, f.id[2], BM_PARAM_MUTE, &v), BM_TAKE_EDITED);
    BM_CHECK_EQ_I(take_value(&f, TRK, f.id[0], BM_PARAM_MUTE, &v), BM_TAKE_RECORDED);

    /* All taken back: the file goes, some time after the change. */
    BM_CHECK_EQ_I(bm_app_take_reset(f.app), BM_OK);
    for (int i = 0; i < 300 && bm_fs_stat(file, NULL) == BM_OK; i++) {
        bm_sleep_ns(10 * 1000 * 1000);
        poll(&f);
    }
    BM_CHECK_EQ_I(bm_fs_stat(file, NULL), BM_ERR_NOT_FOUND);

    /* Not while recording. */
    BM_CHECK_EQ_I(bm_app_take_set_param(f.app, BM_STRIP_MASTER, 0, BM_PARAM_GAIN, 0, -2.0f, 7), BM_OK);
    BM_REQUIRE(bm_app_record(f.app) == BM_OK);
    BM_REQUIRE(until_engine(&f, BM_TRANSPORT_RECORDING));
    BM_CHECK_EQ_I(bm_app_take_set_param(f.app, TRK, f.id[0], BM_PARAM_MUTE, 0, 1.0f, 7), BM_ERR_STATE);
    BM_CHECK_EQ_I(bm_app_take_reset(f.app), BM_ERR_STATE);
    BM_REQUIRE(bm_app_stop(f.app) == BM_OK);
    BM_REQUIRE(until_engine(&f, BM_TRANSPORT_STOPPED));
    advance(&f, 2);
    BM_CHECK_EQ_I(f.n_error, 0);
    afix_close(&f);
}

/* Manual audio does not consume RT controls until stepped. Rec-arm changes
 * fill that queue without touching the take, playback audio or history. */
static uint32_t queue_rec_arm_changes(afix *f, uint32_t limit)
{
    float arm = model_param(f, f->id[0], BM_PARAM_REC_ARM, 0);
    for (uint32_t n = 0; n < limit; n++) {
        arm = 1.0f - arm;
        const int rc = bm_app_set_param(f->app, BM_STRIP_TRACK, f->id[0], BM_PARAM_REC_ARM, 0,
                                        arm, BM_ORIGIN_INTERNAL, 0);
        if (rc == BM_ERR_FULL) return n;
        if (rc != BM_OK) {
            BM_CHECK_EQ_I(rc, BM_OK);
            return n;
        }
    }
    return limit;
}

static void take_edit_under_queue_pressure(bool bulk)
{
    const bm_strip_kind trk = BM_STRIP_TRACK;
    afix f;
    BM_REQUIRE(afix_open(&f, BM_DUMMY_PACE_MANUAL));
    BM_REQUIRE(make_take(&f, 1, 100000, RATE, 1000));
    BM_REQUIRE(bm_app_take_select(f.app, 1) == BM_OK);
    for (int i = 0; i < 3; i++)
        BM_REQUIRE(bm_app_take_set_param(f.app, trk, f.id[i], BM_PARAM_MUTE, 0, 1.0f, 1) == BM_OK);
    /* Undo the third mute, leaving a redo entry and saving the first two. */
    BM_REQUIRE(bm_app_session_step(f.app, false) == BM_OK);
    BM_REQUIRE(bm_app_play(f.app, 0) == BM_OK);
    int64_t off;
    BM_REQUIRE(until_playing_from(&f, 0, &off));
    advance(&f, 8);
    const uint32_t cap = queue_rec_arm_changes(&f, 65536);
    BM_REQUIRE(cap > 2 && cap < 65536);
    if (bulk) {
        advance(&f, 1);
        /* Only one slot is free, but both overrides have to be reset. */
        BM_REQUIRE(queue_rec_arm_changes(&f, cap - 1) == cap - 1);
    }
    float v;
    BM_CHECK_EQ_I(take_value(&f, trk, f.id[0], BM_PARAM_MUTE, &v), BM_TAKE_EDITED);
    poll(&f);
    const int params = f.n_take_param, mixes = f.n_take_mix;
    if (bulk) {
        BM_CHECK_EQ_I(bm_app_take_reset(f.app), BM_ERR_FULL);
    } else {
        BM_CHECK_EQ_I(bm_app_take_set_param(f.app, trk, f.id[0], BM_PARAM_MUTE, 0, 0.0f, 1), BM_ERR_FULL);
        BM_CHECK_EQ_I(bm_app_take_set_param(f.app, trk, f.id[2], BM_PARAM_MUTE, 0, 1.0f, 1), BM_ERR_FULL);
        BM_CHECK_EQ_I(bm_app_take_reset_param(f.app, trk, f.id[1], BM_PARAM_MUTE, 0), BM_ERR_FULL);
    }
    poll(&f);
    BM_CHECK_EQ_I(f.n_take_param, params);
    BM_CHECK_EQ_I(f.n_take_mix, mixes);
    for (int i = 0; i < 2; i++) {
        BM_CHECK_EQ_I(take_value(&f, trk, f.id[i], BM_PARAM_MUTE, &v), BM_TAKE_EDITED);
        BM_CHECK_NEAR(v, 1, 0);
    }
    BM_CHECK_EQ_I(take_value(&f, trk, f.id[2], BM_PARAM_MUTE, &v), BM_TAKE_NONE);

    /* Draining must not apply even the first reset of a rejected batch. */
    bm_frames_t at = engine_stats(&f).transport_frame;
    advance(&f, 8);
    BM_CHECK_EQ_U(audio_mismatches(&f, 1, off, at + FADE, at + 8 * BLOCK, 12), 0);
    BM_REQUIRE(bm_app_stop(f.app) == BM_OK);
    BM_REQUIRE(until_engine(&f, BM_TRANSPORT_STOPPED));
    BM_REQUIRE(bm_app_take_select(f.app, 0) == BM_OK);
    advance(&f, 2);
    bm_app_get_take_mix(f.app, &mix_now);  /* follow selection and flush pending mix saves */
    BM_CHECK_EQ_U(mix_now.take, 0);
    char dir[BM_PATH_LEN];
    take_dir(&f, 1, dir, sizeof dir);
    bm_take_mix mix;
    BM_REQUIRE(bm_take_mix_load(dir, &mix) == BM_OK);
    BM_CHECK_EQ_U(mix.n, 2);
    for (int i = 0; i < 2; i++) {
        const bm_mix_edit *e = bm_take_mix_find(&mix, trk, f.id[i], BM_PARAM_MUTE, 0);
        BM_CHECK(e && e->value == 1.0f);
    }
    BM_REQUIRE(bm_app_session_step(f.app, true) == BM_OK);    /* the original redo survived */
    BM_REQUIRE(bm_take_mix_load(dir, &mix) == BM_OK);
    BM_CHECK(bm_take_mix_find(&mix, trk, f.id[2], BM_PARAM_MUTE, 0) != NULL);
    BM_REQUIRE(bm_app_session_step(f.app, false) == BM_OK);

    if (bulk) {
        BM_REQUIRE(bm_app_take_select(f.app, 1) == BM_OK);
        BM_REQUIRE(bm_app_play(f.app, 0) == BM_OK);
        BM_REQUIRE(until_playing_from(&f, 0, &off));
        advance(&f, 8);
        BM_REQUIRE(queue_rec_arm_changes(&f, cap - 2) == cap - 2);
        BM_REQUIRE(bm_app_take_reset(f.app) == BM_OK);  /* exactly enough room */
        at = engine_stats(&f).transport_frame;
        advance(&f, 8);
        BM_CHECK_EQ_U(audio_mismatches(&f, 1, off, at + FADE, at + 8 * BLOCK, 15), 0);
        BM_REQUIRE(bm_app_stop(f.app) == BM_OK);
        BM_REQUIRE(until_engine(&f, BM_TRANSPORT_STOPPED));
        BM_REQUIRE(bm_app_take_select(f.app, 0) == BM_OK);
        advance(&f, 2);
        bm_app_get_take_mix(f.app, &mix_now);
        BM_CHECK_EQ_U(mix_now.take, 0);
        BM_REQUIRE(bm_take_mix_load(dir, &mix) == BM_OK);
        BM_CHECK_EQ_U(mix.n, 0);
        BM_REQUIRE(bm_app_session_step(f.app, false) == BM_OK);  /* one undo restores both */
        BM_REQUIRE(bm_take_mix_load(dir, &mix) == BM_OK);
        BM_CHECK_EQ_U(mix.n, 2);
    }
    afix_close(&f);
}

BM_TEST(single_take_edits_on_a_full_queue)
{
    take_edit_under_queue_pressure(false);
}

BM_TEST(bulk_take_reset_on_a_partly_full_queue)
{
    take_edit_under_queue_pressure(true);
}

/* Record through the controller, when the automation module can (it is a
 * stub until its phase is merged): the take is selected afterwards and
 * plays; while it records, play and seek are refused. */
BM_TEST(record_then_play)
{
    afix f;
    BM_REQUIRE(afix_open(&f, BM_DUMMY_PACE_MANUAL));
    advance(&f, 10);
    for (int i = 0; i < 4; i++)
        bm_app_set_param(f.app, BM_STRIP_TRACK, f.id[i], BM_PARAM_REC_ARM, 0, 1.0f, BM_ORIGIN_UI, 0);
    int rc = bm_app_record(f.app);
    if (rc == BM_ERR_NOT_IMPLEMENTED) {
        printf("   (recording through bm_app needs the automation module, which is a stub here: "
               "record-then-play is tested at engine level in test_playback_roundtrip)\n");
        afix_close(&f);
        return;
    }
    BM_REQUIRE(rc == BM_OK);
    bm_transport_info ti;
    bm_app_get_transport(f.app, &ti);
    BM_CHECK_EQ_U(ti.state, BM_TRANSPORT_RECORDING);
    BM_CHECK_EQ_U(ti.recording_take, 1);
    /* Every track is its input while a take is recorded. */
    bm_app_get_model(f.app, f.model);
    for (uint32_t i = 0; i < f.model->n_tracks; i++)
        BM_CHECK_EQ_U(f.model->tracks[i].source, BM_SOURCE_LIVE);
    BM_REQUIRE(until_engine(&f, BM_TRANSPORT_RECORDING));
    BM_CHECK_EQ_I(bm_app_play(f.app, 0), BM_ERR_STATE);
    BM_CHECK_EQ_I(bm_app_seek(f.app, 0), BM_ERR_STATE);
    BM_CHECK_EQ_I(bm_app_take_select(f.app, 1), BM_ERR_STATE);
    BM_CHECK_EQ_I(bm_app_take_delete(f.app, 1), BM_ERR_STATE);
    BM_CHECK_EQ_I(bm_app_take_cut(f.app, 1, 0, 100, NULL, 0), BM_ERR_STATE);
    BM_CHECK_EQ_I(bm_app_record(f.app), BM_ERR_STATE);
    advance(&f, 200);
    bm_app_get_transport(f.app, &ti);
    BM_CHECK(ti.frame >= 199 * BLOCK);

    BM_CHECK_EQ_I(bm_app_stop(f.app), BM_OK);
    BM_CHECK_EQ_I(bm_app_play(f.app, 0), BM_ERR_STATE);        /* not before it has stopped */
    BM_REQUIRE(until_engine(&f, BM_TRANSPORT_STOPPED));
    advance(&f, 2);
    bm_app_get_transport(f.app, &ti);
    BM_CHECK_EQ_U(ti.state, BM_TRANSPORT_STOPPED);
    BM_CHECK_EQ_U(ti.recording_take, 0);
    BM_CHECK_EQ_U(ti.take, 1);
    BM_CHECK(ti.take_length >= 200 * BLOCK);
    BM_CHECK(f.n_takes >= 1);

    BM_REQUIRE(bm_app_play(f.app, 0) == BM_OK);
    int64_t off = 0;
    BM_REQUIRE(until_playing_from(&f, 0, &off));
    advance(&f, 20);
    BM_CHECK_EQ_U(engine_stats(&f).transport_state, BM_TRANSPORT_PLAYING);
    afix_close(&f);
}

/* A disk that is slow and then fails, under bm_app: the user is told. */
typedef struct bad_disk {
    char     fail_name[40];
    uint64_t fail_from, fail_to;     /* byte offsets in that file */
} bad_disk;

static int bad_disk_cb(void *user, bm_fs_fault *ft)
{
    bad_disk *d = user;
    if (ft->op != BM_FS_OP_READ || !strstr(ft->path, "track-")) return BM_OK;
    if (strstr(ft->path, d->fail_name) && ft->offset != UINT64_MAX && ft->offset >= d->fail_from &&
        ft->offset < d->fail_to)
        return BM_ERR_IO;
    bm_sleep_ns(3 * 1000 * 1000);
    return BM_OK;
}

BM_TEST(disk_trouble_is_reported)
{
    afix f;
    BM_REQUIRE(afix_open(&f, BM_DUMMY_PACE_MANUAL));
    BM_REQUIRE(make_take(&f, 1, 600000, RATE, 1000));
    BM_REQUIRE(bm_app_take_select(f.app, 1) == BM_OK);
    advance(&f, 10);
    BM_REQUIRE(bm_app_play(f.app, 0) == BM_OK);
    int64_t off = 0;
    BM_REQUIRE(until_playing_from(&f, 0, &off));
    advance(&f, 4);
    BM_CHECK_EQ_I(bm_app_stop(f.app), BM_OK);
    BM_REQUIRE(until_engine(&f, BM_TRANSPORT_STOPPED));
    advance(&f, 2);
    BM_CHECK_EQ_I(f.n_warn + f.n_error, 0);

    /* From here every read of a track file takes 3 ms, and one stretch of
     * one file cannot be read at all.  The blocks are stepped without
     * waiting for the reader, as a sound card would not wait. */
    bad_disk d;
    snprintf(d.fail_name, sizeof d.fail_name, "track-%04u.wav", (unsigned)f.id[1]);
    d.fail_from = 128 + 3 * 100000;
    d.fail_to = 128 + 3 * 300000;
    bm_fs_set_read_hook(bad_disk_cb, &d);        /* stopped: the reader is idle */
    BM_REQUIRE(bm_app_play(f.app, 90000) == BM_OK);
    for (int i = 0; i < 1500; i++) {
        bm_audio_dummy_step(f.audio, 1);
        poll(&f);
        bm_sleep_ns(200 * 1000);                 /* 25 times a sound card's pace */
    }
    bm_status st;
    bm_app_get_status(f.app, &st);
    BM_CHECK(st.play.underruns > 0);
    BM_CHECK(st.play.read_errors > 0);
    BM_CHECK(st.play.underrun_frames == st.play.underruns * BLOCK);
    BM_CHECK_EQ_I(f.n_warn + f.n_error, 0);      /* told once, when the play is over */
    BM_CHECK_EQ_I(bm_app_stop(f.app), BM_OK);
    for (int i = 0; i < 200 && engine_stats(&f).transport_state != BM_TRANSPORT_STOPPED; i++) {
        bm_audio_dummy_step(f.audio, 1);
        poll(&f);
    }
    poll(&f);
    BM_CHECK_EQ_I(f.n_warn, 1);                  /* "the disk fell behind; N blocks were silent" */
    BM_CHECK_EQ_I(f.n_error, 1);                 /* "reading the take failed N times" */
    BM_CHECK(strstr(f.last_notice, "fail") != NULL);

    BM_CHECK_EQ_I(bm_app_engine_stop(f.app), BM_OK);
    bm_fs_set_read_hook(NULL, NULL);
    afix_close(&f);
}

/* Several clients at once, all with their own idea of what the transport
 * should do, while the stream runs as fast as it can. */
typedef struct hammer {
    afix      *f;
    uint64_t   seed;
    atomic_int errors;
} hammer;

static void hammer_main(void *arg)
{
    hammer *h = arg;
    pbt_rng rng = { h->seed };
    for (int i = 0; i < 250; i++) {
        int rc = BM_OK;
        switch (pbt_below(&rng, 8)) {
        case 0: rc = bm_app_play(h->f->app, BM_FRAME_NOW); break;
        case 1: rc = bm_app_play(h->f->app, pbt_below(&rng, 90000)); break;
        case 2:
        case 3: rc = bm_app_seek(h->f->app, pbt_below(&rng, 100000)); break;
        case 4: rc = bm_app_seek_timeline(h->f->app, pbt_below(&rng, 400000)); break;
        case 5: rc = bm_app_stop(h->f->app); break;
        case 6: rc = bm_app_take_select(h->f->app, 1 + (uint32_t)pbt_below(&rng, 3)); break;
        default: {
            bm_transport_info ti;
            bm_app_get_transport(h->f->app, &ti);
            if (ti.state == BM_TRANSPORT_RECORDING) atomic_fetch_add(&h->errors, 1);
            break;
        }
        }
        /* Nothing here may be refused: nobody records. */
        if (rc != BM_OK) atomic_fetch_add(&h->errors, 1);
        if (pbt_below(&rng, 4) == 0) bm_sleep_ns(pbt_below(&rng, 400) * 1000);
    }
}

BM_TEST(many_clients_at_once)
{
    afix f;
    BM_REQUIRE(afix_open(&f, BM_DUMMY_PACE_REALTIME));
    BM_REQUIRE(make_take(&f, 1, 100000, RATE, 1000));
    BM_REQUIRE(make_take(&f, 2, 100000, RATE, 5000));
    BM_REQUIRE(make_take(&f, 3, 100000, RATE, 9000));
    BM_REQUIRE(bm_app_take_select(f.app, 1) == BM_OK);

    enum { THREADS = 4 };
    hammer h[THREADS];
    bm_thread *th[THREADS];
    for (int i = 0; i < THREADS; i++) {
        h[i].f = &f;
        h[i].seed = 100 + (uint64_t)i;
        atomic_init(&h[i].errors, 0);
        th[i] = bm_thread_create("hammer", BM_PRIO_NORMAL, hammer_main, &h[i]);
        BM_REQUIRE(th[i] != NULL);
    }
    /* The server's part: poll. */
    for (int i = 0; i < 300; i++) {
        poll(&f);
        bm_sleep_ns(1000 * 1000);
    }
    for (int i = 0; i < THREADS; i++) {
        bm_thread_join(th[i]);
        BM_CHECK_EQ_I(atomic_load(&h[i].errors), 0);
    }

    /* Whatever they did: the last word is obeyed.  Stop, and it stops;
     * play, and it plays what is selected. */
    BM_CHECK_EQ_I(bm_app_stop(f.app), BM_OK);
    bool stopped = false;
    for (int i = 0; i < 3000 && !stopped; i++) {
        poll(&f);
        bm_transport_info ti;
        bm_app_get_transport(f.app, &ti);
        stopped = ti.state == BM_TRANSPORT_STOPPED &&
                  engine_stats(&f).transport_state == BM_TRANSPORT_STOPPED;
        if (!stopped) bm_sleep_ns(1000 * 1000);
    }
    BM_CHECK(stopped);
    BM_REQUIRE(bm_app_take_select(f.app, 2) == BM_OK);
    BM_REQUIRE(bm_app_play(f.app, 4096) == BM_OK);
    bool playing = false;
    for (int i = 0; i < 3000 && !playing; i++) {
        poll(&f);
        bm_engine_stats es = engine_stats(&f);
        playing = es.transport_state == BM_TRANSPORT_PLAYING && es.transport_frame >= 4096;
        if (!playing) bm_sleep_ns(1000 * 1000);
    }
    BM_CHECK(playing);
    bm_status st;
    bm_app_get_status(f.app, &st);
    BM_CHECK_EQ_U(st.engine.ctl_dropped, 0);
    BM_CHECK_EQ_U(st.engine.timed_dropped, 0);
    afix_close(&f);
}

/* How long a seek takes while playing, at a sound card's pace: from the
 * call until the engine plays at the new position. */
BM_TEST(seek_latency_at_real_time_pace)
{
    afix f;
    BM_REQUIRE(afix_open(&f, BM_DUMMY_PACE_REALTIME));
    const bm_frames_t len = 20ull * 60 * RATE;                 /* 20 minutes: 690 MB */
    char dir[BM_PATH_LEN];
    take_dir(&f, 1, dir, sizeof dir);
    const pbt_track tracks[] = { { f.id[0], 1 }, { f.id[1], 1 }, { f.id[2], 1 }, { f.id[3], 1 } };
    BM_REQUIRE(bm_fs_mkdir_p(dir) == BM_OK);
    BM_REQUIRE(pbt_write_take_json(dir, 1, tracks, 4, RATE, 24, 0));
    for (int t = 0; t < 4; t++)                                /* holes: nothing to write */
        BM_REQUIRE(pbt_write_track(dir, 1, &tracks[t], len, RATE, 24, len - 1000, 0));
    BM_REQUIRE(bm_app_take_select(f.app, 1) == BM_OK);
    BM_REQUIRE(bm_app_play(f.app, 0) == BM_OK);

    pbt_rng rng = { 4 };
    double worst = 0.0, sum = 0.0;
    int done = 0;
    for (int k = 0; k < 12; k++) {
        /* let it play a little, polling like the server */
        for (int i = 0; i < 40; i++) {
            poll(&f);
            bm_sleep_ns(1000 * 1000);
        }
        const bm_frames_t target = pbt_below(&rng, len - 10 * RATE);
        const uint64_t t0 = bm_time_ns();
        BM_REQUIRE(bm_app_seek(f.app, target) == BM_OK);
        bool there = false;
        for (int i = 0; i < 4000 && !there; i++) {
            poll(&f);
            bm_engine_stats es = engine_stats(&f);
            bm_transport_info ti;
            bm_app_get_transport(f.app, &ti);
            there = es.transport_state == BM_TRANSPORT_PLAYING && es.transport_frame >= target &&
                    es.transport_frame < target + RATE && ti.frame == es.transport_frame;
            if (!there) bm_sleep_ns(500 * 1000);
        }
        BM_CHECK(there);
        const double ms = (double)(bm_time_ns() - t0) / 1e6;
        if (ms > worst) worst = ms;
        sum += ms;
        done++;
    }
    bm_status st;
    bm_app_get_status(f.app, &st);
    printf("   seek while playing, real-time pace, polled every 0.5 ms: %.1f ms on average, "
           "%.1f ms worst (10 ms of that is the fade-out); underruns %llu\n",
           sum / done, worst, (unsigned long long)st.play.underruns);
    BM_CHECK(worst < 500.0);
    BM_CHECK_EQ_U(st.play.underruns, 0);
    afix_close(&f);
}

/* A muted automation lane is not heard: its parameter follows the user's
 * control, at once while the take plays, and is the take's again when the
 * lane is heard again.  An edit of a muted lane is not heard either. */
BM_TEST(muted_lanes_follow_the_controls)
{
    const bm_strip_kind TRK = BM_STRIP_TRACK;
    afix f;
    BM_REQUIRE(afix_open(&f, BM_DUMMY_PACE_MANUAL));
    BM_REQUIRE(make_take(&f, 1, 400000, RATE, 1000));
    char dir[BM_PATH_LEN];
    take_dir(&f, 1, dir, sizeof dir);
    pbt_log w;
    BM_REQUIRE(pbt_log_create(&w, dir, 1, RATE, 60 * RATE));
    for (int t = 0; t < 4; t++) {
        pbt_log_event(&w, 0, TRK, f.id[t], BM_PARAM_GAIN, 0, 0.0f, true);
        pbt_log_event(&w, 0, TRK, f.id[t], BM_PARAM_PAN, 0, -1.0f, true);
        pbt_log_event(&w, 0, TRK, f.id[t], BM_PARAM_MUTE, 0, 0.0f, true);
        pbt_log_event(&w, 0, TRK, f.id[t], BM_PARAM_SOLO, 0, 0.0f, true);
    }
    pbt_log_event(&w, 40000, TRK, f.id[1], BM_PARAM_MUTE, 0, 1.0f, false);
    BM_REQUIRE(pbt_log_close(&w));

    /* What has no lane, or is not there. */
    BM_CHECK_EQ_I(bm_app_lane_mute(f.app, TRK, f.id[0], BM_PARAM_REC_ARM, 0, true), BM_ERR_INVALID);
    BM_CHECK_EQ_I(bm_app_lane_mute(f.app, BM_STRIP_MASTER, 0, BM_PARAM_PAN, 0, true), BM_ERR_INVALID);
    BM_CHECK_EQ_I(bm_app_lane_mute(f.app, TRK, 9999, BM_PARAM_MUTE, 0, true), BM_ERR_NOT_FOUND);
    BM_CHECK_EQ_I(bm_app_lane_mute(f.app, TRK, f.id[0], BM_PARAM_SEND, 9999, true), BM_ERR_NOT_FOUND);

    /* The live mix: track 2 muted.  Track 1's recorded mute is left out,
     * and track 3's edit (muted) with it. */
    bm_app_set_param(f.app, TRK, f.id[2], BM_PARAM_MUTE, 0, 1.0f, BM_ORIGIN_UI, 1);
    BM_REQUIRE(bm_app_take_select(f.app, 1) == BM_OK);
    BM_CHECK_EQ_I(bm_app_take_set_param(f.app, TRK, f.id[3], BM_PARAM_MUTE, 0, 1.0f, 7), BM_OK);
    poll(&f);
    f.n_transport = 0;
    BM_CHECK_EQ_I(bm_app_lane_mute(f.app, TRK, f.id[1], BM_PARAM_MUTE, 0, true), BM_OK);
    BM_CHECK_EQ_I(bm_app_lane_mute(f.app, TRK, f.id[1], BM_PARAM_MUTE, 0, true), BM_OK);   /* already */
    BM_CHECK_EQ_I(bm_app_lane_mute(f.app, TRK, f.id[3], BM_PARAM_MUTE, 0, true), BM_OK);
    poll(&f);
    BM_CHECK_EQ_I(f.n_transport, 2);
    bm_transport_info ti;
    bm_app_get_transport(f.app, &ti);
    BM_CHECK_EQ_U(ti.lanes_muted, 2);
    bm_lane lanes[4];
    BM_CHECK_EQ_I(bm_app_get_muted_lanes(f.app, lanes, 4), 2);
    BM_CHECK_EQ_U(lanes[0].strip_id, f.id[1]);
    BM_CHECK_EQ_U(lanes[0].param, BM_PARAM_MUTE);
    BM_CHECK_EQ_I(bm_app_get_muted_lanes(f.app, lanes, 1), 1);

    const bm_frames_t settle = 4800;
    int64_t off = 0;
    BM_REQUIRE(bm_app_play(f.app, 0) == BM_OK);
    BM_REQUIRE(until_playing_from(&f, 0, &off));
    while (engine_stats(&f).transport_frame < 60000) advance(&f, 1);
    BM_CHECK_EQ_U(audio_mismatches(&f, 1, off, settle, 60000, 15), 0);

    /* Muted while it plays: track 2 goes to its control (muted). */
    BM_CHECK_EQ_I(bm_app_lane_mute(f.app, TRK, f.id[2], BM_PARAM_MUTE, 0, true), BM_OK);
    bm_frames_t at = engine_stats(&f).transport_frame;
    while (engine_stats(&f).transport_frame < at + 10000) advance(&f, 1);
    BM_CHECK_EQ_U(audio_mismatches(&f, 1, off, at + settle, at + 10000, 11), 0);

    /* Heard again: track 1 has its recorded mute by now, track 3 its edit. */
    BM_CHECK_EQ_I(bm_app_lane_mute(f.app, TRK, f.id[1], BM_PARAM_MUTE, 0, false), BM_OK);
    BM_CHECK_EQ_I(bm_app_lane_mute(f.app, TRK, f.id[3], BM_PARAM_MUTE, 0, false), BM_OK);
    at = engine_stats(&f).transport_frame;
    while (engine_stats(&f).transport_frame < at + 10000) advance(&f, 1);
    BM_CHECK_EQ_U(audio_mismatches(&f, 1, off, at + settle, at + 10000, 1), 0);

    /* Every lane at once: track 2 is the take's again (not muted). */
    BM_CHECK_EQ_I(bm_app_lanes_unmute(f.app), BM_OK);
    at = engine_stats(&f).transport_frame;
    while (engine_stats(&f).transport_frame < at + 10000) advance(&f, 1);
    BM_CHECK_EQ_U(audio_mismatches(&f, 1, off, at + settle, at + 10000, 5), 0);
    bm_app_get_transport(f.app, &ti);
    BM_CHECK_EQ_U(ti.lanes_muted, 0);

    /* A play that begins with a muted lane has it muted from the start. */
    BM_CHECK_EQ_I(bm_app_lane_mute(f.app, TRK, f.id[3], BM_PARAM_MUTE, 0, true), BM_OK);
    BM_REQUIRE(bm_app_stop(f.app) == BM_OK);
    BM_REQUIRE(until_engine(&f, BM_TRANSPORT_STOPPED));
    advance(&f, 10);
    BM_REQUIRE(bm_app_play(f.app, 50000) == BM_OK);
    BM_REQUIRE(until_playing_from(&f, 50000, &off));
    while (engine_stats(&f).transport_frame < 70000) advance(&f, 1);
    BM_CHECK_EQ_U(audio_mismatches(&f, 1, off, 50000 + settle, 70000, 13), 0);
    BM_CHECK_EQ_I(f.n_auto, 0);                      /* the controls never moved by themselves */

    bm_status st;
    bm_app_get_status(f.app, &st);
    BM_CHECK_EQ_U(st.play.auto_late, 0);
    BM_CHECK_EQ_U(st.engine.timed_dropped, 0);
    afix_close(&f);
}

/* Loop playback with muted automation lanes (the two features together):
 * the loop's automation comes round each time, but a muted lane is not
 * put back to the take's value at the loop's start; it stays with its
 * control the whole way. */
BM_TEST(a_muted_lane_stays_muted_round_the_loop)
{
    const bm_strip_kind TRK = BM_STRIP_TRACK;
    const bm_frames_t len = 60000, ls = 10000, le = 30000, cut = 20000, settle = 4800;
    const uint32_t F = BM_PLAYBACK_CUT_FADE_MS * RATE / 1000u;
    afix f;
    BM_REQUIRE(afix_open(&f, BM_DUMMY_PACE_MANUAL));
    BM_REQUIRE(make_take(&f, 1, len, RATE, 1000));
    char dir[BM_PATH_LEN];
    take_dir(&f, 1, dir, sizeof dir);
    pbt_log w;
    BM_REQUIRE(pbt_log_create(&w, dir, 1, RATE, 60 * RATE));
    for (int t = 0; t < 4; t++) {
        pbt_log_event(&w, 0, TRK, f.id[t], BM_PARAM_GAIN, 0, 0.0f, true);
        pbt_log_event(&w, 0, TRK, f.id[t], BM_PARAM_PAN, 0, -1.0f, true);
        pbt_log_event(&w, 0, TRK, f.id[t], BM_PARAM_MUTE, 0, 0.0f, true);
        pbt_log_event(&w, 0, TRK, f.id[t], BM_PARAM_SOLO, 0, 0.0f, true);
    }
    /* Inside the loop: track 1 is muted halfway, so each round puts it back. */
    pbt_log_event(&w, cut, TRK, f.id[1], BM_PARAM_MUTE, 0, 1.0f, false);
    BM_REQUIRE(pbt_log_close(&w));

    /* Track 2 is muted by hand and its lane is muted: the take's "not
     * muted", recorded at 0 and put back at every round, is never heard. */
    bm_app_set_param(f.app, TRK, f.id[2], BM_PARAM_MUTE, 0, 1.0f, BM_ORIGIN_UI, 1);
    BM_REQUIRE(bm_app_take_select(f.app, 1) == BM_OK);
    BM_REQUIRE(bm_app_lane_mute(f.app, TRK, f.id[2], BM_PARAM_MUTE, 0, true) == BM_OK);
    BM_REQUIRE(bm_app_set_loop(f.app, true, ls, le) == BM_OK);
    advance(&f, 10);

    int64_t off = 0;
    BM_REQUIRE(bm_app_play(f.app, 5000) == BM_OK);
    BM_REQUIRE(until_playing_from(&f, 5000, &off));
    while (engine_stats(&f).frames - (bm_frames_t)off < le + 3 * (le - ls) + BLOCK) advance(&f, 1);
    bm_transport_info ti;
    bm_app_get_transport(f.app, &ti);
    BM_CHECK_EQ_U(ti.state, BM_TRANSPORT_PLAYING);
    BM_CHECK_EQ_U(ti.lanes_muted, 1);

    uint32_t n = 0;
    const bm_sample_t *out = bm_audio_dummy_captured(f.audio, 0, &n);
    BM_REQUIRE(out != NULL);
    uint64_t bad = 0, checked = 0, rounds_heard = 0;
    for (bm_frames_t p = le; p < le + 3 * (le - ls); p++) {        /* after the first jump */
        const bm_frames_t t = bm_loop_take_frame(p, ls, le);
        unsigned mask;
        if (t >= ls + settle && t < cut) mask = 0x1 | 0x2 | 0x8;   /* track 1 back, track 2 not */
        else if (t >= cut + settle && t < le - F) mask = 0x1 | 0x8;
        else continue;                                             /* ramps and the jump's fades */
        float want = 0.0f;
        for (int k = 0; k < 4; k++)
            if (mask & (1u << k)) want += pbt_sample(1, f.id[k], 0, t);
        if (out[off + (int64_t)p] != want) bad++;
        if (mask & 0x2 && t == cut - 1) rounds_heard++;
        checked++;
    }
    BM_CHECK(checked > 3 * (le - ls) / 2);                         /* about half of each round */
    BM_CHECK_EQ_U(rounds_heard, 3);
    BM_CHECK_EQ_U(bad, 0);

    /* The lane heard again while it loops: track 2 is the take's again. */
    BM_REQUIRE(bm_app_lanes_unmute(f.app) == BM_OK);
    const bm_frames_t from = engine_stats(&f).frames - (bm_frames_t)off;
    while (engine_stats(&f).frames - (bm_frames_t)off < from + 2 * (le - ls)) advance(&f, 1);
    bad = 0;
    checked = 0;
    for (bm_frames_t p = from + (le - ls); p < from + 2 * (le - ls); p++) {   /* a round later */
        const bm_frames_t t = bm_loop_take_frame(p, ls, le);
        if (!(t >= ls + settle && t < cut)) continue;
        float want = 0.0f;
        for (int k = 0; k < 4; k++) want += pbt_sample(1, f.id[k], 0, t);
        if (out[off + (int64_t)p] != want) bad++;
        checked++;
    }
    BM_CHECK(checked > 0);
    BM_CHECK_EQ_U(bad, 0);

    BM_CHECK_EQ_I(bm_app_stop(f.app), BM_OK);
    BM_REQUIRE(until_engine(&f, BM_TRANSPORT_STOPPED));
    bm_status st;
    bm_app_get_status(f.app, &st);
    BM_CHECK_EQ_U(st.play.underruns, 0);
    BM_CHECK_EQ_U(st.play.auto_late, 0);
    BM_CHECK_EQ_U(st.engine.timed_dropped, 0);
    BM_CHECK_EQ_I(f.n_warn + f.n_error, 0);
    afix_close(&f);
}

BM_TEST_MAIN("pb-app", BM_CASE(play_stop_seek), BM_CASE(a_loop_plays_until_it_is_stopped),
             BM_CASE(several_takes_on_the_timeline),
             BM_CASE(edges_and_errors), BM_CASE(the_take_is_heard_and_the_mixer_stays),
             BM_CASE(session_undo_restores_recorded_send_at_the_playhead),
             BM_CASE(history_interleaves_mixer_cuts_and_take_overrides), BM_CASE(the_mix_of_the_take_is_edited), BM_CASE(muted_lanes_follow_the_controls),
             BM_CASE(single_take_edits_on_a_full_queue), BM_CASE(bulk_take_reset_on_a_partly_full_queue),
             BM_CASE(a_muted_lane_stays_muted_round_the_loop),
             BM_CASE(record_then_play),
             BM_CASE(deleted_parts_are_silent), BM_CASE(deleting_takes),
             BM_CASE(the_mix_goes_with_the_take),
             BM_CASE(disk_trouble_is_reported),
             BM_CASE(many_clients_at_once),
             BM_CASE(seek_latency_at_real_time_pace))
