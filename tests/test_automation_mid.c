/*
 * test_automation_mid.c - automation.mid, read back with a parser that
 * knows nothing of the writer, and compared with the moves that were
 * captured: which strip, when (in samples) and what.
 */
#include "bm_test.h"
#include "bm_test_util.h"
#include "test_automation_util.h"

typedef struct fixture {
    char           dir[512], mid[600];
    bm_automation *a;
    bm_model       m;
} fixture;

static bool setup(fixture *f, uint32_t tracks, uint32_t rate)
{
    memset(f, 0, sizeof *f);
    bm_log_set_level(BM_LOG_ERROR);
    at_model(&f->m, tracks);
    const bm_automation_config c = { rate, 0 };
    f->a = bm_automation_create(&c);
    if (!f->a || !bm_test_tmpdir(f->dir, sizeof f->dir, "automid")) return false;
    snprintf(f->mid, sizeof f->mid, "%s/automation.mid", f->dir);
    return true;
}

static void teardown(fixture *f)
{
    bm_automation_destroy(f->a);
    bm_test_rmtree(f->dir);
    bm_log_set_level(BM_LOG_INFO);
}

static void move(fixture *f, bm_frames_t frame, bm_strip_kind kind, uint16_t slot, bm_param p,
                 uint8_t send, float v)
{
    const bm_ctl_msg m = bm_ctl_param(kind, slot, p, send, v, BM_ORIGIN_UI);
    while (bm_automation_queue_fill(f->a) > 0.5f) bm_sleep_ns(1000000);
    bm_automation_rt_capture(f->a, frame, &m);
}

static const mid_event *find(const mid_file *m, int track, uint8_t cc, size_t skip)
{
    for (size_t i = 0; i < m->n; i++)
        if (m->ev[i].track == track && m->ev[i].cc == cc && skip-- == 0) return &m->ev[i];
    return NULL;
}

#define EXPECT_EVENT(file, track, cc, k, t, v)                             \
    do {                                                                   \
        const mid_event *e_ = find(&(file), (track), (cc), (k));           \
        BM_CHECK(e_ != NULL);                                              \
        if (e_) {                                                          \
            BM_CHECK_EQ_U(e_->tick, (t));                                  \
            BM_CHECK_EQ_I(e_->value, (v));                                 \
            BM_CHECK_EQ_I(e_->channel, 0);                                 \
        }                                                                  \
    } while (0)

BM_TEST(by_example)
{
    fixture f;
    BM_REQUIRE(setup(&f, 2, 48000));
    bm_strlcpy(f.m.tracks[0].name, "Kick \xC3\xA9", BM_NAME_LEN);
    f.m.tracks[0].gain_db = 12.0f;
    f.m.tracks[1].pan = -1.0f;
    bm_strlcpy(f.m.buses[1].name, "Reverb", BM_NAME_LEN);
    BM_REQUIRE(bm_automation_start(f.a, f.dir, &f.m, k_uuid, 0) == BM_OK);
    move(&f, 48000, BM_STRIP_TRACK, f.m.tracks[0].slot, BM_PARAM_GAIN, 0, -60.0f);   /* 1 s */
    move(&f, 48000, BM_STRIP_TRACK, f.m.tracks[0].slot, BM_PARAM_MUTE, 0, 1.0f);
    move(&f, 96000, BM_STRIP_TRACK, f.m.tracks[1].slot, BM_PARAM_SEND, (uint8_t)f.m.buses[1].slot,
         bm_cc_to_db(100));
    move(&f, 96001, BM_STRIP_TRACK, f.m.tracks[1].slot, BM_PARAM_SEND, (uint8_t)f.m.buses[1].slot,
         bm_cc_to_db(100) + 0.01f);                                                 /* same CC */
    move(&f, 144000, BM_STRIP_BUS, f.m.buses[1].slot, BM_PARAM_SOLO, 0, 1.0f);
    move(&f, 48000 * 90, BM_STRIP_MASTER, 0, BM_PARAM_GAIN, 0, bm_cc_to_db(5));
    BM_CHECK_EQ_I(bm_automation_stop(f.a, 48000 * 200), BM_OK);
    BM_REQUIRE(bm_automation_export_mid(f.dir, 48000, &f.m, 7) == BM_OK);

    mid_file m;
    if (!mid_read(&m, f.mid)) fprintf(stderr, "    %s\n", m.err);
    BM_CHECK_STR(m.err, "");
    BM_CHECK_EQ_I(m.format, 1);
    BM_CHECK_EQ_I(m.division, 960);
    BM_CHECK_EQ_U(m.tempo_us, 500000);
    BM_CHECK_STR(m.text, "BreadMix take 7");
    BM_REQUIRE(m.tracks == 6);                    /* tempo, 2 tracks, 2 buses, master */
    BM_CHECK_STR(m.name[1], "Kick \xC3\xA9");
    BM_CHECK_STR(m.name[2], "Track 2");
    BM_CHECK_STR(m.name[3], "Bus 1");
    BM_CHECK_STR(m.name[4], "Reverb");
    BM_CHECK_STR(m.name[5], "Master");

    /* The values at the start, mapped or not, then the moves. */
    EXPECT_EVENT(m, 1, 7, 0, 0, 127);
    EXPECT_EVENT(m, 1, 7, 1, 1920, 0);
    EXPECT_EVENT(m, 1, 10, 0, 0, 64);
    EXPECT_EVENT(m, 2, 10, 0, 0, 0);
    EXPECT_EVENT(m, 1, 12, 0, 0, 0);
    EXPECT_EVENT(m, 1, 12, 1, 1920, 127);
    EXPECT_EVENT(m, 2, 21, 0, 0, 0);
    EXPECT_EVENT(m, 2, 21, 1, 3840, 100);
    BM_CHECK(find(&m, 2, 21, 2) == NULL);
    EXPECT_EVENT(m, 4, 13, 1, 5760, 127);
    EXPECT_EVENT(m, 5, 7, 1, 90 * 1920, 5);
    BM_CHECK_EQ_U(m.n, 2 * 6 + 2 * 4 + 2 + 5);    /* the minute's key frames are not in it */
    mid_free(&m);

    /* Again, later, with other strips in the session: replaced; a bus that
     * is gone takes its sends along, a track that is gone keeps its moves. */
    bm_model_remove_track(&f.m, f.m.tracks[0].id);
    bm_model_remove_bus(&f.m, f.m.buses[0].id);
    BM_REQUIRE(bm_automation_export_mid(f.dir, 0, &f.m, 7) == BM_OK);
    BM_CHECK(mid_read(&m, f.mid));
    BM_REQUIRE(m.tracks == 6);
    BM_CHECK_STR(m.name[1], "Track 2");
    BM_CHECK(strncmp(m.name[2], "track ", 6) == 0);
    BM_CHECK_STR(m.name[3], "Reverb");
    BM_CHECK(strncmp(m.name[4], "bus ", 4) == 0);
    EXPECT_EVENT(m, 1, 20, 1, 3840, 100);
    BM_CHECK(find(&m, 1, 21, 0) == NULL);
    EXPECT_EVENT(m, 2, 7, 1, 1920, 0);
    mid_free(&m);
    char tmp[620];
    snprintf(tmp, sizeof tmp, "%s.tmp", f.mid);
    BM_CHECK_EQ_I(bm_fs_stat(tmp, NULL), BM_ERR_NOT_FOUND);
    teardown(&f);
}

/* Random moves over ten hours: every event of the file belongs to a move
 * within half a tick (12.5 samples at 48 kHz), in order, none missing. */
static void roundtrip(uint32_t rate)
{
    enum { TRACKS = 4, MOVES = 200000 };
    fixture f;
    BM_REQUIRE(setup(&f, TRACKS, rate));
    BM_REQUIRE(bm_automation_start(f.a, f.dir, &f.m, k_uuid, 0) == BM_OK);
    static struct { bm_frames_t frame; uint8_t cc; } mv[TRACKS][MOVES];
    static uint32_t n[TRACKS];
    uint8_t last[TRACKS];
    for (int t = 0; t < TRACKS; t++) n[t] = 0, last[t] = bm_db_to_cc(0.0f);
    uint64_t s = rate;
    bm_frames_t at = 0;
    for (int i = 0; i < MOVES; i++) {
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        at += s % (uint64_t)(rate / 3);
        const int t = (int)(s >> 40) % TRACKS;
        const uint8_t cc = (uint8_t)((s >> 50) & 0x7F);
        move(&f, at, BM_STRIP_TRACK, f.m.tracks[t].slot, BM_PARAM_GAIN, 0, bm_cc_to_db(cc));
        if (cc != last[t]) {
            mv[t][n[t]].frame = at;
            mv[t][n[t]++].cc = cc;
            last[t] = cc;
        }
    }
    BM_CHECK_EQ_I(bm_automation_stop(f.a, at + 1), BM_OK);
    BM_REQUIRE(bm_automation_export_mid(f.dir, rate, &f.m, 1) == BM_OK);
    mid_file m;
    if (!mid_read(&m, f.mid)) fprintf(stderr, "    %s\n", m.err);
    BM_REQUIRE(m.err[0] == '\0');
    uint32_t got[TRACKS] = { 0 };
    uint64_t wrong = 0;
    double worst = 0.0;
    for (size_t i = 0; i < m.n; i++) {
        const mid_event *e = &m.ev[i];
        if (e->cc != 7 || e->track < 1 || e->track > TRACKS || e->tick == 0) continue;
        const int t = e->track - 1;
        if (got[t] >= n[t]) {
            wrong++;
            continue;
        }
        const double sec = (double)e->tick / m.division * m.tempo_us / 1e6;
        const double off = fabs(sec - (double)mv[t][got[t]].frame / rate) * rate;
        if (off > worst) worst = off;
        wrong += e->value != mv[t][got[t]].cc;
        got[t]++;
    }
    for (int t = 0; t < TRACKS; t++) BM_CHECK_EQ_U(got[t], n[t]);
    BM_CHECK_EQ_U(wrong, 0);
    BM_CHECK(worst <= (double)rate / 1920.0 / 2.0 + 0.01);
    printf("   .mid at %u Hz: %u moves over %.1f h, worst offset %.1f samples (%.2f ms)\n",
           (unsigned)rate, (unsigned)MOVES, (double)at / rate / 3600.0, worst, worst * 1e3 / rate);
    mid_free(&m);
    teardown(&f);
}

BM_TEST(times_and_values_48000) { roundtrip(48000); }
BM_TEST(times_and_values_44100) { roundtrip(44100); }
BM_TEST(times_and_values_96000) { roundtrip(96000); }

BM_TEST(extremes)
{
    /* A rest longer than one delta time can say (38 hours). */
    fixture f;
    BM_REQUIRE(setup(&f, 1, 48000));
    BM_REQUIRE(bm_automation_start(f.a, f.dir, &f.m, k_uuid, 0) == BM_OK);
    const bm_frames_t late = (bm_frames_t)48000 * 3600 * 100;
    move(&f, late, BM_STRIP_TRACK, 0, BM_PARAM_GAIN, 0, -60.0f);
    BM_CHECK_EQ_I(bm_automation_stop(f.a, late + 1), BM_OK);
    BM_REQUIRE(bm_automation_export_mid(f.dir, 48000, &f.m, 1) == BM_OK);
    mid_file m;
    BM_CHECK(mid_read(&m, f.mid));
    EXPECT_EVENT(m, 1, 7, 1, (uint64_t)1920 * 3600 * 100, 0);
    mid_free(&m);

    /* No log, an empty log, a directory that is not there. */
    char path[600];
    snprintf(path, sizeof path, "%s/automation.bmal", f.dir);
    bm_fs_remove(path);
    bm_fs_remove(f.mid);
    BM_CHECK_EQ_I(bm_automation_export_mid(f.dir, 48000, &f.m, 1), BM_ERR_NOT_FOUND);
    BM_CHECK_EQ_I(bm_automation_export_mid("/nonexistent/x", 48000, &f.m, 1), BM_ERR_NOT_FOUND);
    BM_CHECK_EQ_I(bm_fs_stat(f.mid, NULL), BM_ERR_NOT_FOUND);
    BM_REQUIRE(bm_automation_start(f.a, f.dir, &f.m, k_uuid, 0) == BM_OK);
    BM_CHECK_EQ_I(bm_automation_stop(f.a, 0), BM_OK);
    BM_CHECK_EQ_I(bm_automation_export_mid(f.dir, 48000, &f.m, 1), BM_OK);
    BM_CHECK(mid_read(&m, f.mid));
    BM_CHECK_EQ_I(m.tracks, 1);
    mid_free(&m);
    teardown(&f);
}

/* Every controller value comes back as itself, so a hardware move exports
 * as what the hardware sent. */
BM_TEST(values)
{
    for (int v = 0; v <= 127; v++) {
        BM_CHECK_EQ_I(bm_db_to_cc(bm_cc_to_db((uint8_t)v)), v);
        const float pan = v <= 64 ? ((float)v - 64.0f) / 64.0f : ((float)v - 64.0f) / 63.0f;
        BM_CHECK_EQ_I(lrintf((pan + 1.0f) * 63.5f), v);
    }
}

BM_TEST_MAIN("mid export",
             BM_CASE(by_example),
             BM_CASE(times_and_values_48000),
             BM_CASE(times_and_values_44100),
             BM_CASE(times_and_values_96000),
             BM_CASE(extremes),
             BM_CASE(values))
