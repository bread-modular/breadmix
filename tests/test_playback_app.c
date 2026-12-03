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
    char  last_notice[120];
    bm_app_event last_auto;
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
                if (ev[i].origin == BM_ORIGIN_AUTOMATION) {
                    f->n_auto++;
                    f->last_auto = ev[i];
                }
                break;
            default: break;
            }
}

/* A session with four mono tracks, hard left, listening to the take. */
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
    bm_app_config cfg = { f->audio, NULL, f->root };
    f->app = bm_app_create(&cfg);
    f->model = malloc(sizeof *f->model);
    if (!f->audio || !f->app || !f->model) return false;
    if (bm_app_session_new(f->app, "s", RATE, 24) != BM_OK) return false;
    if (!bm_path_join(f->session, sizeof f->session, f->root, "s")) return false;
    for (int i = 0; i < 4; i++) {
        bm_input_ref in = { "dummy:0", (uint16_t)i };
        if (bm_app_track_add(f->app, NULL, 1, &in, &f->id[i]) != BM_OK) return false;
        bm_app_set_param(f->app, BM_STRIP_TRACK, f->id[i], BM_PARAM_PAN, 0, -1.0f, BM_ORIGIN_UI, 0);
        bm_app_set_param(f->app, BM_STRIP_TRACK, f->id[i], BM_PARAM_SOURCE, 0, 1.0f, BM_ORIGIN_UI, 0);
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
        if (st.play.read_pos >= ti.take_length) return;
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
    /* The session is opened as a user would: the newest take is selected. */
    BM_REQUIRE(bm_app_session_open(f.app, f.session) == BM_OK);
    poll(&f);
    bm_transport_info ti;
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

BM_TEST(automation_moves_the_faders)
{
    afix f;
    BM_REQUIRE(afix_open(&f, BM_DUMMY_PACE_MANUAL));
    const bm_frames_t len = 400000;
    BM_REQUIRE(make_take(&f, 1, len, RATE, 1000));
    bm_app_get_model(f.app, f.model);
    const uint32_t bus = f.model->buses[0].id;
    const uint16_t bslot = f.model->buses[0].slot;
    char dir[BM_PATH_LEN];
    take_dir(&f, 1, dir, sizeof dir);
    pbt_log w;
    BM_REQUIRE(pbt_log_create(&w, dir, 1, RATE, 60 * RATE));
    for (int t = 0; t < 4; t++) {
        pbt_log_event(&w, 0, BM_STRIP_TRACK, f.id[t], BM_PARAM_GAIN, 0, -6.0f - (float)t, true);
        pbt_log_event(&w, 0, BM_STRIP_TRACK, f.id[t], BM_PARAM_MUTE, 0, 0.0f, true);
        pbt_log_event(&w, 0, BM_STRIP_TRACK, f.id[t], BM_PARAM_SEND, bus, -60.0f, true);
    }
    pbt_log_event(&w, 0, BM_STRIP_MASTER, 0, BM_PARAM_GAIN, 0, -1.0f, true);
    pbt_log_event(&w, 20000, BM_STRIP_TRACK, f.id[0], BM_PARAM_GAIN, 0, -12.0f, false);
    pbt_log_event(&w, 40000, BM_STRIP_TRACK, f.id[1], BM_PARAM_MUTE, 0, 1.0f, false);
    pbt_log_event(&w, 60000, BM_STRIP_TRACK, f.id[0], BM_PARAM_GAIN, 0, -20.0f, false);
    pbt_log_event(&w, 60000, BM_STRIP_TRACK, f.id[2], BM_PARAM_SEND, bus, -15.0f, false);
    pbt_log_event(&w, 300000, BM_STRIP_TRACK, f.id[0], BM_PARAM_GAIN, 0, -30.0f, false);
    BM_REQUIRE(pbt_log_close(&w));

    /* Choosing the take is a seek to its start: the mixer stands as the
     * take begins.  Only what differs from the mixer as it stood is
     * reported: four gains and the master; mutes and sends were where the
     * take has them. */
    f.n_auto = 0;
    BM_REQUIRE(bm_app_take_select(f.app, 1) == BM_OK);
    advance(&f, 10);
    BM_CHECK_NEAR(model_param(&f, f.id[0], BM_PARAM_GAIN, 0), -6.0, 0);
    BM_CHECK_EQ_I(f.n_auto, 5);

    /* A fader moved before Play is the take's again when it plays: the
     * take's values at frame 0 come first. */
    BM_REQUIRE(bm_app_set_param(f.app, BM_STRIP_TRACK, f.id[0], BM_PARAM_GAIN, 0, 3.0f,
                                BM_ORIGIN_UI, 1) == BM_OK);
    f.n_auto = 0;
    BM_REQUIRE(bm_app_play(f.app, 0) == BM_OK);
    int64_t off = 0;
    BM_REQUIRE(until_playing_from(&f, 0, &off));
    advance(&f, 4);
    BM_CHECK_NEAR(model_param(&f, f.id[0], BM_PARAM_GAIN, 0), -6.0, 0);
    BM_CHECK_NEAR(model_param(&f, f.id[3], BM_PARAM_GAIN, 0), -9.0, 0);
    bm_app_get_model(f.app, f.model);
    BM_CHECK_NEAR(f.model->master.gain_db, -1.0, 0);
    BM_CHECK_EQ_I(f.n_auto, 1);

    /* The fader of track 1 moves at 20000 ... */
    while (engine_stats(&f).transport_frame <= 20000) advance(&f, 1);
    advance(&f, 1);
    BM_CHECK_NEAR(model_param(&f, f.id[0], BM_PARAM_GAIN, 0), -12.0, 0);
    BM_CHECK_EQ_U(f.last_auto.strip_id, f.id[0]);
    BM_CHECK_NEAR(f.last_auto.value, -12.0, 0);

    /* ... and then the user takes it: -3 dB by hand.  The replay leaves it
     * alone from here (the change at 60000 does not come), and goes on
     * with the others. */
    BM_REQUIRE(bm_app_set_param(f.app, BM_STRIP_TRACK, f.id[0], BM_PARAM_GAIN, 0, -3.0f,
                                BM_ORIGIN_UI, 1) == BM_OK);
    while (engine_stats(&f).transport_frame <= 60000 + BLOCK) advance(&f, 1);
    advance(&f, 1);
    BM_CHECK_NEAR(model_param(&f, f.id[0], BM_PARAM_GAIN, 0), -3.0, 0);
    BM_CHECK_NEAR(model_param(&f, f.id[1], BM_PARAM_MUTE, 0), 1.0, 0);
    BM_CHECK_NEAR(model_param(&f, f.id[2], BM_PARAM_SEND, bslot), -15.0, 0);

    /* A seek gives every parameter the value it had there: also the one
     * that was taken over, and also backwards. */
    BM_REQUIRE(bm_app_seek(f.app, 30000) == BM_OK);
    BM_REQUIRE(until_playing_from(&f, 30000, &off));
    advance(&f, 3);
    BM_CHECK_NEAR(model_param(&f, f.id[0], BM_PARAM_GAIN, 0), -12.0, 0);
    BM_CHECK_NEAR(model_param(&f, f.id[1], BM_PARAM_MUTE, 0), 0.0, 0);
    BM_CHECK_NEAR(model_param(&f, f.id[2], BM_PARAM_SEND, bslot), -60.0, 0);
    BM_REQUIRE(bm_app_seek(f.app, 350000) == BM_OK);
    BM_REQUIRE(until_playing_from(&f, 350000, &off));
    advance(&f, 3);
    BM_CHECK_NEAR(model_param(&f, f.id[0], BM_PARAM_GAIN, 0), -30.0, 0);
    BM_CHECK_NEAR(model_param(&f, f.id[1], BM_PARAM_MUTE, 0), 1.0, 0);

    /* With the replay switched off a seek changes no fader. */
    BM_CHECK_EQ_I(bm_app_set_automation_replay(f.app, false), BM_OK);
    f.n_auto = 0;
    BM_REQUIRE(bm_app_seek(f.app, 1000) == BM_OK);
    BM_REQUIRE(until_playing_from(&f, 1000, &off));
    advance(&f, 5);
    BM_CHECK_EQ_I(f.n_auto, 0);
    BM_CHECK_NEAR(model_param(&f, f.id[0], BM_PARAM_GAIN, 0), -30.0, 0);

    /* A seek with the transport stopped shows the values of that place at
     * once: no play is needed to see where the faders stand. */
    BM_CHECK_EQ_I(bm_app_set_automation_replay(f.app, true), BM_OK);
    BM_REQUIRE(bm_app_stop(f.app) == BM_OK);
    for (int i = 0; i < 200; i++) {
        bm_transport_info ti;
        bm_app_get_transport(f.app, &ti);
        if (ti.state == BM_TRANSPORT_STOPPED) break;
        advance(&f, 1);
    }
    f.n_auto = 0;
    BM_REQUIRE(bm_app_seek(f.app, 30000) == BM_OK);
    for (int i = 0; i < 400 && f.n_auto < 3; i++) {
        advance(&f, 1);
        bm_sleep_ns(1000 * 1000);
    }
    bm_transport_info ti;
    bm_app_get_transport(f.app, &ti);
    BM_CHECK_EQ_I(ti.state, BM_TRANSPORT_STOPPED);
    BM_CHECK_EQ_U(ti.frame, 30000);
    BM_CHECK_NEAR(model_param(&f, f.id[0], BM_PARAM_GAIN, 0), -12.0, 0);
    BM_CHECK_NEAR(model_param(&f, f.id[1], BM_PARAM_MUTE, 0), 0.0, 0);
    BM_CHECK_NEAR(model_param(&f, f.id[2], BM_PARAM_SEND, bslot), -60.0, 0);
    BM_CHECK_EQ_I(f.n_auto, 3);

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
    /* Armed tracks hear their inputs while they are recorded. */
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

BM_TEST_MAIN("pb-app", BM_CASE(play_stop_seek), BM_CASE(several_takes_on_the_timeline),
             BM_CASE(edges_and_errors), BM_CASE(automation_moves_the_faders),
             BM_CASE(record_then_play), BM_CASE(deleted_parts_are_silent),
             BM_CASE(deleting_takes), BM_CASE(disk_trouble_is_reported),
             BM_CASE(many_clients_at_once),
             BM_CASE(seek_latency_at_real_time_pace))
