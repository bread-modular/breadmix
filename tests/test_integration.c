/*
 * test_integration.c - the whole daemon as one product (phase 4a).
 *
 * What a user does, through bm_app and with every module real (see
 * test_integration_rig.h): a session, tracks, a third bus, every fader and
 * send bound to a controller by learn, a take recorded while the controller
 * moves all of them; then the files, the log and the .mid are compared with
 * what was played and sent, the take is played back and must be the mix
 * that was heard, the daemon goes, another one opens the session and plays
 * it again.  And the places where the modules meet: a take that cannot be
 * started, the session that saves itself, a strip that changes under a
 * running stream.
 *
 * tests/test_integration_long.c is the same walk at 8 hours and 16 tracks;
 * tests/web/acceptance.mjs the same through the page.
 */
#include "bm_test.h"
#include "bm_test_util.h"
#include "test_recorder_util.h"
#include "test_integration_rig.h"

#include "breadmix/bm_session.h"

#include <stdatomic.h>

static bool is_playing(const bm_transport_info *t, void *user)
{
    (void)user;
    return t->state == BM_TRANSPORT_PLAYING;
}

/* Steps until the engine itself plays (the position runs). */
static bool play_runs(irig *r)
{
    for (int i = 0; i < 4000; i++) {
        bm_app_get_status(r->app, &r->st);
        if (r->st.engine.transport_state == BM_TRANSPORT_PLAYING) return true;
        if (!ir_step(r)) return false;
        if (i % 4 == 3) bm_sleep_ns(200 * 1000);
    }
    return false;
}

/* Plays until the transport has stopped by itself or `blocks` are through. */
static void play_on(irig *r, uint64_t length, uint64_t blocks)
{
    for (uint64_t b = 0; b < blocks; b++) {
        ir_wait_for_reader(r, length);
        if (r->st.engine.transport_state != BM_TRANSPORT_PLAYING) break;
        BM_REQUIRE(ir_step(r));
    }
}

static uint32_t sources_on_take(irig *r, bm_model *m)
{
    uint32_t n = 0;
    bm_app_get_model(r->app, m);
    for (uint32_t t = 0; t < m->n_tracks; t++) n += m->tracks[t].source == BM_SOURCE_TAKE;
    return n;
}

BM_TEST(record_play_quit_open_play)
{
    enum { TRACKS = 6, TAKE_BLOCKS = 9000 };      /* 48 s */
    const uint64_t frames = (uint64_t)TAKE_BLOCKS * IR_BLOCK;
    char root[BM_PATH_LEN], take[BM_PATH_LEN], path[BM_PATH_LEN];
    BM_REQUIRE(bm_test_tmpdir(root, sizeof root, "integration"));
    bm_log_set_level(BM_LOG_WARN);
    static irig r;
    bm_model *m = malloc(sizeof *m);
    BM_REQUIRE(m != NULL);

    /* ---- a session, a third bus, learn ---- */
    BM_REQUIRE(ir_open_rig(&r, root, "web", TRACKS, 1u << 2, TAKE_BLOCKS + 16, true));
    BM_REQUIRE(bm_app_session_new(r.app, "walk", IR_RATE, 24) == BM_OK);
    uint32_t bus3 = 0;
    BM_REQUIRE(bm_app_bus_add(r.app, NULL, &bus3) == BM_OK);
    BM_REQUIRE(ir_read_model(&r, m));
    BM_CHECK_EQ_U(r.n_buses, 3);
    ir_cc_table(&r);
    BM_CHECK_EQ_U(r.n_cc, TRACKS + TRACKS * 3 + 3 + 1);
    BM_REQUIRE(ir_learn_all(&r));
    /* where the controller stands before the take: not where its first move goes */
    for (uint32_t p = 0; p < r.n_cc; p++)
        BM_REQUIRE(ir_send_cc(&r, (uint8_t)p, (uint8_t)((ir_cc_value(p, r.n_cc) + 60u) % 128u)));
    /* The last track is not armed: it is not recorded.  (And muted here:
     * what it would add to the mix is its input of that moment, which no
     * play can bring back.) */
    BM_CHECK_EQ_I(bm_app_set_param(r.app, BM_STRIP_TRACK, r.track_id[TRACKS - 1], BM_PARAM_REC_ARM, 0, 0.0f,
                                   BM_ORIGIN_UI, 0), BM_OK);
    BM_CHECK_EQ_I(bm_app_set_param(r.app, BM_STRIP_TRACK, r.track_id[TRACKS - 1], BM_PARAM_MUTE, 0, 1.0f,
                                   BM_ORIGIN_UI, 0), BM_OK);
    /* a mute and a solo by hand, which stay through the take */
    BM_CHECK_EQ_I(bm_app_set_param(r.app, BM_STRIP_TRACK, r.track_id[1], BM_PARAM_MUTE, 0, 1.0f, BM_ORIGIN_UI, 0), BM_OK);
    BM_REQUIRE(ir_steps(&r, 32));

    /* ---- the take ---- */
    const uint64_t frame0 = r.blocks * IR_BLOCK;
    BM_REQUIRE(bm_app_record(r.app) == BM_OK);
    r.rec_i = 0;
    r.tap_mode = IR_TAP_RECORD;
    uint64_t waited = 0;
    for (uint64_t b = 0; b < TAKE_BLOCKS; b++) {
        BM_REQUIRE(ir_inject_block(&r, b));
        BM_REQUIRE(ir_step(&r));
        if (b == 2000)      /* a switch thrown by the page in the middle: it is in the mix and in the log */
            BM_CHECK_EQ_I(bm_app_set_param(r.app, BM_STRIP_TRACK, r.track_id[0], BM_PARAM_SOLO, 0, 1.0f, BM_ORIGIN_UI, 0), BM_OK);
        if (b == 4000)
            BM_CHECK_EQ_I(bm_app_set_param(r.app, BM_STRIP_TRACK, r.track_id[0], BM_PARAM_SOLO, 0, 0.0f, BM_ORIGIN_UI, 0), BM_OK);
        if (b % 16 == 15) ir_wait_for_disk(&r, &waited);
    }
    r.tap_mode = IR_TAP_OFF;
    /* no strip can be changed while a take is recorded */
    BM_CHECK_EQ_I(bm_app_bus_add(r.app, NULL, NULL), BM_ERR_STATE);
    BM_CHECK_EQ_I(bm_app_play(r.app, BM_FRAME_NOW), BM_ERR_STATE);
    BM_CHECK_EQ_I(bm_app_stop(r.app), BM_OK);
    BM_REQUIRE(ir_step_until(&r, ir_is_stopped, NULL, 4000));

    bm_transport_info ti;
    bm_app_get_transport(r.app, &ti);
    BM_CHECK_EQ_U(ti.take, 1);
    BM_CHECK_EQ_U(ti.take_length, frames);
    bm_app_get_status(r.app, &r.st);
    BM_CHECK_EQ_U(r.st.rec.dropped_blocks, 0);
    BM_CHECK_EQ_U(r.st.engine.rec_dropped_blocks, 0);
    BM_CHECK_EQ_U(r.st.engine.ctl_dropped, 0);
    BM_CHECK_EQ_U(r.st.automation_dropped, 0);

    /* ---- what is on the disk ---- */
    take_path(take, sizeof take, r.session, 1);
    uint32_t wrong_files = 0;
    for (uint32_t t = 0; t < TRACKS; t++) {
        track_path(path, sizeof path, take, r.track_id[t]);
        if (t == TRACKS - 1) {
            BM_CHECK_EQ_I(bm_fs_stat(path, NULL), BM_ERR_NOT_FOUND);      /* not armed: no file */
            continue;
        }
        const track_expect x = { r.track_ch[t], { r.track_in[t], r.track_in[t] + 1 }, frame0, frames, NULL, 0 };
        char msg[256];
        const uint64_t bad = verify_counter_track(path, &x, msg, sizeof msg);
        if (bad) fprintf(stderr, "    track %u: %s\n", (unsigned)t + 1, msg);
        wrong_files += bad != 0;
    }
    BM_CHECK_EQ_U(wrong_files, 0);
    BM_CHECK(bm_path_join(path, sizeof path, take, "RECORDING") && bm_fs_stat(path, NULL) == BM_ERR_NOT_FOUND);
    BM_CHECK(bm_path_join(path, sizeof path, take, "master.wav") && bm_fs_stat(path, NULL) == BM_ERR_NOT_FOUND);

    const uint64_t moves = ir_moves_before(TAKE_BLOCKS);
    ir_log_result lr;
    BM_CHECK(ir_check_log(&r, take, frames, &lr));
    if (lr.wrong) fprintf(stderr, "    log: %s\n", lr.what);
    BM_CHECK_EQ_U(lr.wrong, 0);
    BM_CHECK_EQ_U(lr.moves, moves);
    BM_CHECK_EQ_U(lr.by_hand, 2);                         /* the solo, on and off */
    BM_CHECK_EQ_U(lr.bad_key, 0);
    BM_CHECK(lr.key_groups >= 1);

    /* The .mid of a log this long is made beside the rest: this waits for it. */
    BM_CHECK_EQ_I(bm_app_take_export_mid(r.app, 1), BM_OK);
    ir_mid_result mr;
    BM_CHECK(ir_check_mid(&r, take, moves, &mr));
    if (mr.wrong) fprintf(stderr, "    mid: %s\n", mr.what);
    BM_CHECK_EQ_U(mr.wrong, 0);
    BM_CHECK_EQ_U(mr.moves, moves);
    BM_CHECK_EQ_U(mr.by_hand, 2);
    BM_CHECK_EQ_U(mr.tracks, 1 + TRACKS + 3 + 1);
    printf("   take: %u tracks x %.0f s, %llu controller moves on %u parameters; log %llu records + %llu in %llu key frames; "
           ".mid %llu events in %u tracks\n", TRACKS - 1, (double)frames / IR_RATE, (unsigned long long)moves, (unsigned)r.n_cc,
           (unsigned long long)lr.moves, (unsigned long long)lr.key_records, (unsigned long long)lr.key_groups,
           (unsigned long long)mr.events, (unsigned)mr.tracks);

    /* The session saved itself: the mappings are in the file without a save. */
    BM_REQUIRE(bm_session_load(r.session, m) == BM_OK);
    BM_CHECK_EQ_U(m->n_mappings, r.n_cc);
    BM_CHECK_EQ_U(m->n_buses, 3);

    /* ---- played back: the mix that was heard ---- */
    BM_CHECK_EQ_U(sources_on_take(&r, m), TRACKS);                       /* the new take is selected */
    BM_CHECK_EQ_I(bm_app_seek(r.app, 0), BM_OK);
    BM_REQUIRE(ir_steps(&r, 16));
    r.tap_mode = IR_TAP_COMPARE;
    BM_CHECK_EQ_I(bm_app_play(r.app, BM_FRAME_NOW), BM_OK);
    BM_CHECK_EQ_I(bm_app_record(r.app), BM_ERR_STATE);                 /* no overdubbing */
    BM_CHECK_EQ_U(sources_on_take(&r, m), TRACKS);
    BM_CHECK_EQ_I(bm_app_take_select(r.app, 0), BM_ERR_STATE);           /* no LIVE while it plays */
    BM_REQUIRE(play_runs(&r));
    play_on(&r, frames, TAKE_BLOCKS + 64);
    BM_REQUIRE(ir_step_until(&r, ir_is_stopped, NULL, 4000));
    BM_CHECK(r.checked >= TAKE_BLOCKS - IR_SETTLE - 8);
    BM_CHECK_EQ_U(r.differ, 0);
    BM_CHECK_EQ_U(r.unaligned, 0);
    const uint64_t whole = r.checked;
    /* LIVE: the room is heard again */
    BM_REQUIRE(ir_steps(&r, 8));
    BM_CHECK_EQ_U(sources_on_take(&r, m), TRACKS);
    BM_CHECK_EQ_I(bm_app_take_select(r.app, 0), BM_OK);
    BM_CHECK_EQ_U(sources_on_take(&r, m), 0);
    bm_app_get_transport(r.app, &ti);
    BM_CHECK_EQ_U(ti.take, 0);
    BM_CHECK_EQ_I(bm_app_take_select(r.app, 1), BM_OK);
    BM_CHECK_EQ_U(sources_on_take(&r, m), TRACKS);
    bm_app_get_transport(r.app, &ti);
    BM_CHECK_EQ_U(ti.frame, 0);                                          /* back at the start */

    /* from other places, stopped and while it plays */
    static const uint32_t place[] = { 1280, 5003, 2222, 8600, 64 };      /* blocks */
    for (size_t i = 0; i < BM_ARRAY_LEN(place); i++) {
        const uint64_t plays = r.plays_seen;
        r.stop_coming = true;
        if (i % 2 == 0) {                 /* stop, go there, play */
            BM_CHECK_EQ_I(bm_app_stop(r.app), BM_OK);
            BM_REQUIRE(ir_step_until(&r, ir_is_stopped, NULL, 4000));
            BM_CHECK_EQ_I(bm_app_seek(r.app, (bm_frames_t)place[i] * IR_BLOCK), BM_OK);
            BM_CHECK_EQ_I(bm_app_play(r.app, BM_FRAME_NOW), BM_OK);
        } else {                          /* go there while it plays */
            BM_CHECK_EQ_I(bm_app_seek(r.app, (bm_frames_t)place[i] * IR_BLOCK), BM_OK);
        }
        BM_REQUIRE(ir_step_until(&r, is_playing, NULL, 4000));
        for (int k = 0; k < 4000 && r.plays_seen == plays; k++) {
            BM_REQUIRE(ir_step(&r));
            if (k % 4 == 3) bm_sleep_ns(200 * 1000);
        }
        BM_CHECK(r.plays_seen == plays + 1);
        BM_CHECK_EQ_U(r.play_from, (uint64_t)place[i] * IR_BLOCK);
        play_on(&r, frames, 420);
    }
    r.stop_coming = true;
    BM_CHECK_EQ_I(bm_app_stop(r.app), BM_OK);
    BM_REQUIRE(ir_step_until(&r, ir_is_stopped, NULL, 4000));
    r.tap_mode = IR_TAP_OFF;
    BM_CHECK(r.checked > whole + 5 * 250);
    BM_CHECK_EQ_U(r.differ, 0);
    for (uint64_t i = 0; i < r.differ && i < 8; i++)
        fprintf(stderr, "    a block that differs: take frame %llu (block %llu) of the play from frame %llu\n",
                (unsigned long long)r.differ_at[i], (unsigned long long)(r.differ_at[i] / IR_BLOCK),
                (unsigned long long)r.differ_play[i]);
    bm_app_get_status(r.app, &r.st);
    BM_CHECK_EQ_U(r.st.play.underruns, 0);
    BM_CHECK_EQ_U(r.st.play.read_errors, 0);
    BM_CHECK_EQ_U(r.st.play.auto_late, 0);
    printf("   played back: %llu blocks compared with the mix that was heard while recording (the whole take, then %u "
           "seeks): %llu differ\n", (unsigned long long)r.checked, (unsigned)BM_ARRAY_LEN(place), (unsigned long long)r.differ);

    /* ---- the daemon goes; another one opens the session ---- */
    BM_CHECK_EQ_I(bm_app_set_param(r.app, BM_STRIP_MASTER, 0, BM_PARAM_MUTE, 0, 0.0f, BM_ORIGIN_UI, 0), BM_OK);
    uint64_t *hash = r.hash;
    const uint64_t rec_i = r.rec_i;
    r.hash = NULL;
    ir_close_rig(&r);                                                    /* it saves the session as it goes */

    BM_REQUIRE(ir_open_rig(&r, root, "web", TRACKS, 1u << 2, 0, false));
    free(r.hash);
    r.hash = hash;
    r.hash_cap = TAKE_BLOCKS + 16;
    r.rec_i = rec_i;
    bm_strlcpy(path, root, sizeof path);
    BM_REQUIRE(bm_path_join(path, sizeof path, root, "walk"));
    BM_REQUIRE(bm_app_session_open(r.app, path) == BM_OK);
    BM_REQUIRE(ir_steps(&r, 8));
    BM_REQUIRE(ir_read_model(&r, m));
    ir_cc_table(&r);
    BM_CHECK_EQ_U(m->n_mappings, r.n_cc);
    BM_CHECK_EQ_U(m->n_buses, 3);
    BM_CHECK(m->tracks[1].mute);
    BM_CHECK(!m->tracks[TRACKS - 1].rec_arm);
    bm_app_get_transport(r.app, &ti);
    BM_CHECK_EQ_U(ti.take, 0);                                           /* a session opens in LIVE */
    BM_CHECK_EQ_U(sources_on_take(&r, m), 0);
    BM_CHECK_EQ_I(bm_app_take_select(r.app, 1), BM_OK);
    bm_app_get_transport(r.app, &ti);
    BM_CHECK_EQ_U(ti.take, 1);
    BM_CHECK_EQ_U(ti.take_length, frames);
    /* the controller is still bound */
    BM_REQUIRE(ir_send_cc(&r, 0, 127));
    bm_app_get_model(r.app, m);
    BM_CHECK_NEAR(m->tracks[0].gain_db, BM_GAIN_MAX_DB, 0);

    BM_CHECK_EQ_I(bm_app_seek(r.app, 0), BM_OK);
    BM_REQUIRE(ir_steps(&r, 16));
    r.tap_mode = IR_TAP_COMPARE;
    BM_CHECK_EQ_I(bm_app_play(r.app, BM_FRAME_NOW), BM_OK);
    BM_REQUIRE(play_runs(&r));
    play_on(&r, frames, TAKE_BLOCKS + 64);
    BM_REQUIRE(ir_step_until(&r, ir_is_stopped, NULL, 4000));
    r.tap_mode = IR_TAP_OFF;
    BM_CHECK(r.checked >= TAKE_BLOCKS - IR_SETTLE - 8);
    BM_CHECK_EQ_U(r.differ, 0);
    printf("   a new daemon, the session opened: %llu blocks of the take compared again: %llu differ\n",
           (unsigned long long)r.checked, (unsigned long long)r.differ);

    ir_close_rig(&r);
    free(m);
    bm_test_rmtree(root);
    bm_log_set_level(BM_LOG_INFO);
}

/* ---- a take that cannot be started ------------------------------------------ */

static atomic_int g_fail_log;

static int fail_the_log(void *user, bm_fs_fault *f)
{
    (void)user;
    if (atomic_load(&g_fail_log) && f->op == BM_FS_OP_OPEN && strstr(f->path, "automation.bmal")) return BM_ERR_IO;
    return BM_OK;
}

static bool any_take_cb(void *user, const char *name, bool is_dir)
{
    (void)name;
    (void)is_dir;
    ++*(int *)user;
    return true;
}

BM_TEST(a_take_that_cannot_start_leaves_nothing)
{
    char root[BM_PATH_LEN], takes[BM_PATH_LEN];
    BM_REQUIRE(bm_test_tmpdir(root, sizeof root, "integration"));
    bm_log_set_level(BM_LOG_ERROR);
    static irig r;
    bm_fs_set_fault_hook(fail_the_log, NULL);            /* before any thread runs */
    BM_REQUIRE(ir_open_rig(&r, root, NULL, 2, 0, 0, true));
    BM_REQUIRE(bm_app_session_new(r.app, "s", IR_RATE, 24) == BM_OK);
    bm_model *m = malloc(sizeof *m);
    BM_REQUIRE(m && ir_read_model(&r, m));
    BM_REQUIRE(bm_path_join(takes, sizeof takes, r.session, "takes"));

    atomic_store(&g_fail_log, 1);
    BM_CHECK_EQ_I(bm_app_record(r.app), BM_ERR_IO);
    atomic_store(&g_fail_log, 0);
    int entries = 0;
    bm_fs_list(takes, any_take_cb, &entries);
    BM_CHECK_EQ_I(entries, 0);                            /* no take of zero frames */
    bm_take_entry te[4];
    BM_CHECK_EQ_I(bm_session_list_takes(r.session, te, 4), 0);
    bm_transport_info ti;
    bm_app_get_transport(r.app, &ti);
    BM_CHECK_EQ_U(ti.state, BM_TRANSPORT_STOPPED);
    BM_CHECK_EQ_U(ti.recording_take, 0);

    /* and the next one is recorded as if nothing had been */
    BM_CHECK_EQ_I(bm_app_record(r.app), BM_OK);
    BM_REQUIRE(ir_steps(&r, 200));
    BM_CHECK_EQ_I(bm_app_stop(r.app), BM_OK);
    BM_REQUIRE(ir_step_until(&r, ir_is_stopped, NULL, 4000));
    BM_CHECK_EQ_I(bm_session_list_takes(r.session, te, 4), 1);
    BM_CHECK_EQ_U(te[0].number, 1);
    BM_CHECK_EQ_U(te[0].length, 200u * IR_BLOCK);

    ir_close_rig(&r);
    bm_fs_set_fault_hook(NULL, NULL);
    free(m);
    bm_test_rmtree(root);
    bm_log_set_level(BM_LOG_INFO);
}

/* ---- the session saves itself -------------------------------------------------- */

BM_TEST(the_session_is_saved_without_being_asked)
{
    char root[BM_PATH_LEN], dir[BM_PATH_LEN];
    BM_REQUIRE(bm_test_tmpdir(root, sizeof root, "integration"));
    bm_log_set_level(BM_LOG_ERROR);
    static irig r;
    bm_model *m = malloc(sizeof *m);
    BM_REQUIRE(m && ir_open_rig(&r, root, NULL, 2, 0, 0, true));
    BM_REQUIRE(bm_app_session_new(r.app, "s", IR_RATE, 24) == BM_OK);
    BM_REQUIRE(ir_read_model(&r, m));
    bm_strlcpy(dir, r.session, sizeof dir);

    /* when a take starts: a crash during the take still has the mixer */
    BM_CHECK_EQ_I(bm_app_set_param(r.app, BM_STRIP_MASTER, 0, BM_PARAM_GAIN, 0, -11.0f, BM_ORIGIN_UI, 0), BM_OK);
    BM_REQUIRE(bm_session_load(dir, m) == BM_OK);
    BM_CHECK_NEAR(m->master.gain_db, 0.0f, 0);
    BM_CHECK_EQ_I(bm_app_record(r.app), BM_OK);
    BM_REQUIRE(bm_session_load(dir, m) == BM_OK);
    BM_CHECK_NEAR(m->master.gain_db, -11.0f, 0);
    /* when it stops */
    BM_REQUIRE(ir_steps(&r, 50));
    BM_CHECK_EQ_I(bm_app_set_param(r.app, BM_STRIP_MASTER, 0, BM_PARAM_GAIN, 0, -12.0f, BM_ORIGIN_UI, 0), BM_OK);
    BM_CHECK_EQ_I(bm_app_stop(r.app), BM_OK);
    BM_REQUIRE(ir_step_until(&r, ir_is_stopped, NULL, 4000));
    BM_REQUIRE(bm_session_load(dir, m) == BM_OK);
    BM_CHECK_NEAR(m->master.gain_db, -12.0f, 0);
    /* when it is closed */
    BM_CHECK_EQ_I(bm_app_set_param(r.app, BM_STRIP_MASTER, 0, BM_PARAM_GAIN, 0, -13.0f, BM_ORIGIN_UI, 0), BM_OK);
    BM_CHECK_EQ_I(bm_app_session_close(r.app), BM_OK);
    /* and its strips go with it: the default mixer on the same engine */
    bm_app_get_model(r.app, m);
    BM_CHECK(m->session_dir[0] == '\0');
    BM_CHECK_EQ_U(m->n_tracks, 0);
    BM_CHECK_EQ_U(m->n_buses, BM_DEFAULT_BUSES);
    BM_CHECK_EQ_U(m->n_mappings, 0);
    BM_CHECK_NEAR(m->master.gain_db, 0.0f, 0);
    BM_CHECK_EQ_U(m->settings.sample_rate, IR_RATE);
    BM_CHECK(bm_app_engine_running(r.app));
    BM_REQUIRE(bm_session_load(dir, m) == BM_OK);
    BM_CHECK_NEAR(m->master.gain_db, -13.0f, 0);
    BM_CHECK_EQ_U(m->n_tracks, 2);
    /* Reopening the active session flushes pending edits before the reload. */
    BM_CHECK_EQ_I(bm_app_session_open(r.app, dir), BM_OK);
    bm_app_get_model(r.app, m);
    BM_CHECK_EQ_U(m->n_tracks, 2);                        /* the session's strips are back */
    BM_CHECK_EQ_I(bm_app_set_param(r.app, BM_STRIP_MASTER, 0, BM_PARAM_GAIN, 0, -14.0f, BM_ORIGIN_UI, 0), BM_OK);
    BM_CHECK_EQ_I(bm_app_session_open(r.app, dir), BM_OK);
    bm_app_get_model(r.app, m);
    BM_CHECK_NEAR(m->master.gain_db, -14.0f, 0);
    BM_REQUIRE(bm_session_load(dir, m) == BM_OK);
    BM_CHECK_NEAR(m->master.gain_db, -14.0f, 0);
    bool undo, redo;
    bm_app_session_history(r.app, &undo, &redo);
    BM_CHECK(!undo && !redo);
    /* when the daemon exits */
    BM_CHECK_EQ_I(bm_app_set_param(r.app, BM_STRIP_MASTER, 0, BM_PARAM_GAIN, 0, -15.0f, BM_ORIGIN_UI, 0), BM_OK);
    ir_close_rig(&r);
    BM_REQUIRE(bm_session_load(dir, m) == BM_OK);
    BM_CHECK_NEAR(m->master.gain_db, -15.0f, 0);

    free(m);
    bm_test_rmtree(root);
    bm_log_set_level(BM_LOG_INFO);
}

/* ---- a strip that changes under a running stream --------------------------------- */

BM_TEST(session_edit_history)
{
    char root[BM_PATH_LEN];
    BM_REQUIRE(bm_test_tmpdir(root, sizeof root, "integration"));
    static irig r;
    bm_model *m = malloc(sizeof *m);
    BM_REQUIRE(m && ir_open_rig(&r, root, NULL, 2, 0, 0, true));
    BM_REQUIRE(bm_app_session_new(r.app, "history", IR_RATE, 24) == BM_OK);
    BM_REQUIRE(ir_read_model(&r, m));
    const uint32_t track = m->tracks[0].id;
    const uint32_t bus = m->buses[0].id;
    int rc;
    for (int i = 1; i <= 5; i++) {
        rc = bm_app_set_param_gesture(r.app, BM_STRIP_TRACK, track, BM_PARAM_GAIN, 0,
                                      (float)-i, BM_ORIGIN_UI, 1, 21);
        BM_CHECK_EQ_I(rc, BM_OK);
    }
    /* Idle polling persists changes without manual save, close, or a take. */
    for (int i = 0; i < 200; i++) {
        bm_app_event ev[16];
        (void)bm_app_poll(r.app, ev, 16);
        BM_REQUIRE(bm_session_load(r.session, m) == BM_OK);
        if (m->tracks[0].gain_db == -5.0f) break;
        bm_sleep_ns(5ull * 1000000u);
    }
    BM_CHECK_NEAR(m->tracks[0].gain_db, -5.0f, 0);
    BM_CHECK_EQ_I(bm_app_session_step(r.app, false), BM_OK);
    bm_app_get_model(r.app, m);
    BM_CHECK_NEAR(m->tracks[0].gain_db, 0.0f, 0);
    BM_CHECK_EQ_I(bm_app_session_step(r.app, false), BM_ERR_STATE);
    BM_CHECK_EQ_I(bm_app_session_step(r.app, true), BM_OK);
    bm_app_get_model(r.app, m);
    BM_CHECK_NEAR(m->tracks[0].gain_db, -5.0f, 0);

    BM_CHECK_EQ_I(bm_app_set_param(r.app, BM_STRIP_TRACK, track, BM_PARAM_SEND, bus, -9.0f, BM_ORIGIN_UI, 1), BM_OK);
    BM_CHECK_EQ_I(bm_app_bus_remove(r.app, bus), BM_OK);
    bm_app_get_model(r.app, m);
    const uint32_t rev = m->revision, next = m->next_id;
    BM_CHECK_EQ_I(bm_app_session_step(r.app, false), BM_OK);
    bm_app_get_model(r.app, m);
    BM_REQUIRE(bm_model_find_bus(m, bus) >= 0);
    BM_CHECK(m->revision > rev);
    BM_CHECK_EQ_U(m->next_id, next);
    BM_CHECK_NEAR(m->tracks[0].sends[m->buses[0].slot].level_db, -9.0f, 0);
    BM_CHECK_EQ_I(bm_app_session_step(r.app, true), BM_OK);
    bm_app_get_model(r.app, m);
    BM_CHECK(bm_model_find_bus(m, bus) < 0);
    BM_CHECK_EQ_I(bm_app_session_step(r.app, false), BM_OK);
    BM_CHECK_EQ_I(bm_app_track_configure(r.app, track, "new name", 0, NULL), BM_OK);
    BM_CHECK_EQ_I(bm_app_session_step(r.app, true), BM_ERR_STATE);

    bm_app_get_model(r.app, m);
    bm_settings set = m->settings;
    set.bit_depth = 16;
    BM_CHECK_EQ_I(bm_app_set_settings(r.app, &set), BM_OK);
    BM_CHECK_EQ_I(bm_app_session_step(r.app, false), BM_OK);
    bm_app_get_model(r.app, m);
    BM_CHECK_EQ_U(m->settings.bit_depth, 24);
    BM_CHECK_EQ_I(bm_app_session_step(r.app, true), BM_OK);
    bm_app_get_model(r.app, m);
    BM_CHECK_EQ_U(m->settings.bit_depth, 16);
    BM_CHECK_EQ_I(bm_app_session_close(r.app), BM_OK);
    bool undo, redo;
    bm_app_session_history(r.app, &undo, &redo);
    BM_CHECK(!undo && !redo);
    free(m);
    ir_close_rig(&r);
    bm_test_rmtree(root);
}

BM_TEST(history_keeps_the_latest_five_hundred_steps)
{
    char root[BM_PATH_LEN];
    BM_REQUIRE(bm_test_tmpdir(root, sizeof root, "integration"));
    static irig r;
    BM_REQUIRE(ir_open_rig(&r, root, NULL, 1, 0, 0, false));
    BM_REQUIRE(bm_app_engine_stop(r.app) == BM_OK);
    bool undo, redo;
    for (int i = 0; i < 501; i++)
        BM_REQUIRE(bm_app_set_param(r.app, BM_STRIP_MASTER, 0, BM_PARAM_GAIN, 0,
                                    i % 2 ? -2 : -1, BM_ORIGIN_UI, 1) == BM_OK);
    for (int i = 0; i < 500; i++) BM_REQUIRE(bm_app_session_step(r.app, false) == BM_OK);
    bm_app_session_history(r.app, &undo, &redo);
    BM_CHECK(!undo && redo);
    BM_CHECK_EQ_I(bm_app_session_step(r.app, false), BM_ERR_STATE);
    bm_model *m = malloc(sizeof *m);
    BM_REQUIRE(m);
    bm_app_get_model(r.app, m);
    BM_CHECK_NEAR(m->master.gain_db, -1, 0);
    BM_REQUIRE(bm_app_set_param(r.app, BM_STRIP_MASTER, 0, BM_PARAM_GAIN, 0, -3, BM_ORIGIN_UI, 1) == BM_OK);
    bm_app_session_history(r.app, &undo, &redo);
    BM_CHECK(undo && !redo);
    free(m);
    ir_close_rig(&r);
    bm_test_rmtree(root);
}

/* A muted track on a loud input has its channel count changed again and
 * again while the stream runs back to back: nothing of it is ever heard.
 * (Every change is a strip's configuration followed by all its values.
 * bm_app announces them to the audio thread as one group; the mixer for
 * its part keeps a strip's values when only the width changes.  This test
 * guards what the user hears, with either of the two.) */
BM_TEST(a_muted_track_stays_silent_when_it_is_changed)
{
    bm_dummy_options o;
    memset(&o, 0, sizeof o);
    o.pace = BM_DUMMY_PACE_FAST;
    o.signal = BM_DUMMY_SIG_SINE;
    o.amplitude = 0.9f;
    o.n_devices = 1;
    o.in_channels[0] = 2;
    bm_audio_backend *audio = bm_audio_dummy_create(&o);
    bm_app_config ac = { audio, NULL, "/nonexistent/breadmix-sessions", NULL };
    bm_app *app = bm_app_create(&ac);
    BM_REQUIRE(audio && app);
    bm_settings set = { .sample_rate = BM_DEFAULT_SAMPLE_RATE, .bit_depth = BM_DEFAULT_BIT_DEPTH,
                        .block_frames = BM_DEFAULT_BLOCK_FRAMES, .n_devices = 1,
                        .devices = { { .id = "dummy:0" } }, .clock_master = "dummy:0" };
    BM_REQUIRE(bm_app_set_settings(app, &set) == BM_OK);
    uint32_t id = 0;
    bm_input_ref in = { "dummy:0", 0 };
    BM_REQUIRE(bm_app_track_add(app, NULL, 1, &in, &id) == BM_OK);
    BM_REQUIRE(bm_app_set_param(app, BM_STRIP_TRACK, id, BM_PARAM_MUTE, 0, 1.0f, BM_ORIGIN_UI, 0) == BM_OK);
    BM_REQUIRE(bm_app_engine_start(app) == BM_OK);
    static bm_app_event ev[64];
    static bm_meter_snapshot snap;
    bm_status *st = malloc(sizeof *st);
    BM_REQUIRE(st != NULL);
    /* At least 4000 changes and for at least 0.3 s, and until the stream
     * has done 1000 blocks beside them (under a sanitizer that takes
     * longer: the count decides, not the clock). */
    const uint64_t t0 = bm_time_ns(), until = t0 + 300ull * 1000000ull, give_up = t0 + 60ull * 1000000000ull;
    int changes = 0;
    uint64_t blocks_done = 0;
    for (int i = 0; (i < 4000 || bm_time_ns() < until || blocks_done <= 1000) && bm_time_ns() < give_up; i++, changes++) {
        BM_REQUIRE(bm_app_track_configure(app, id, NULL, (uint8_t)(1 + i % 2), NULL) == BM_OK);
        while (bm_app_poll(app, ev, 64) > 0) {
        }
        while (bm_app_read_meters(app, &snap)) {
        }
        if (i % 64 == 63) {
            bm_app_get_status(app, st);
            blocks_done = st->engine.blocks;
        }
    }
    bm_app_get_status(app, st);
    BM_CHECK(st->engine.blocks > 1000);
    BM_CHECK_EQ_U(st->engine.ctl_dropped, 0);
    BM_CHECK_NEAR(bm_audio_dummy_output_peak(audio, 0), 0.0f, 0);
    BM_CHECK_NEAR(bm_audio_dummy_output_peak(audio, 1), 0.0f, 0);
    printf("   %d changes of a muted track's channel count in %llu blocks: output peak %g\n", changes,
           (unsigned long long)st->engine.blocks, (double)bm_audio_dummy_output_peak(audio, 0));
    free(st);
    bm_app_destroy(app);
    audio->vt->destroy(audio);
}

BM_TEST_MAIN("integration", BM_CASE(record_play_quit_open_play), BM_CASE(a_take_that_cannot_start_leaves_nothing),
             BM_CASE(the_session_is_saved_without_being_asked), BM_CASE(session_edit_history), BM_CASE(history_keeps_the_latest_five_hundred_steps), BM_CASE(a_muted_track_stays_silent_when_it_is_changed))
