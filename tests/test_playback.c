/*
 * Unit tests for the playback stream (bm_playback.h): opening takes, the
 * reader thread, the ring and the realtime read, without an engine.  The
 * test thread plays the part of the realtime thread.
 *
 * Takes come from test_playback_util.h: every sample is a number that
 * depends on take, track, channel and frame, so a sample that is one frame
 * off, or from another track, is seen.
 */
#include "bm_test.h"
#include "bm_test_util.h"
#include "test_playback_util.h"

#include "breadmix/bm_recorder.h"

#define RATE 48000u

typedef struct fixture {
    char         root[BM_PATH_LEN];
    char         dir[BM_PATH_LEN];      /* the take */
    bm_model    *model;
    bm_ctlq     *timed;
    bm_playback *pb;
    uint32_t     block;
    bm_sample_t *mem;
    bm_sample_t *bufs[BM_MAX_TRACKS][BM_MAX_TRACK_CHANNELS];
    uint32_t     id[8];                 /* ids of the model's tracks */
} fixture;

/* A model with tracks: mono, stereo, mono, stereo.  Ids in f->id. */
static bool fixture_open(fixture *f, uint32_t block, uint32_t ring_ms)
{
    memset(f, 0, sizeof *f);
    f->block = block;
    if (!bm_test_tmpdir(f->root, sizeof f->root, "pb")) return false;
    if (!bm_path_join(f->dir, sizeof f->dir, f->root, "takes/0001")) return false;
    f->model = calloc(1, sizeof *f->model);
    f->timed = bm_ctlq_create(8192);
    f->mem = calloc((size_t)BM_MAX_TRACKS * BM_MAX_TRACK_CHANNELS * block, sizeof *f->mem);
    if (!f->model || !f->timed || !f->mem) return false;
    for (uint32_t s = 0; s < BM_MAX_TRACKS; s++)
        for (uint32_t c = 0; c < BM_MAX_TRACK_CHANNELS; c++)
            f->bufs[s][c] = f->mem + ((size_t)s * BM_MAX_TRACK_CHANNELS + c) * block;
    bm_model_init(f->model);
    for (int i = 0; i < 4; i++) {
        int idx = bm_model_add_track(f->model, NULL, (uint8_t)(1 + (i & 1)), NULL);
        if (idx < 0) return false;
        f->id[i] = f->model->tracks[idx].id;
    }
    bm_playback_config cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.sample_rate = RATE;
    cfg.block_frames = block;
    cfg.ring_ms = ring_ms;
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

/* Waits until the reader has delivered the block at `pos` (or the end). */
static bool wait_for(fixture *f, bm_frames_t pos, bm_frames_t take_len)
{
    bm_frames_t want = pos + f->block;
    if (want > take_len) want = take_len;
    for (int i = 0; i < 20000; i++) {
        bm_playback_stats st;
        bm_playback_get_stats(f->pb, &st);
        if (st.read_pos >= want) return true;
        bm_sleep_ns(100 * 1000);
    }
    return false;
}

static void poison(fixture *f)
{
    const size_t n = (size_t)BM_MAX_TRACKS * BM_MAX_TRACK_CHANNELS * f->block;
    for (size_t i = 0; i < n; i++) f->mem[i] = 99.0f;
}

/* What the block at `pos` must hold for a track: the take's samples, the
 * fade over the take's last 10 ms, silence after its end. */
static float expect_sample(uint32_t take, uint32_t id, uint32_t ch, bm_frames_t p, bm_frames_t len)
{
    if (p >= len) return 0.0f;
    const uint32_t tail = BM_PLAYBACK_TAIL_MS * RATE / 1000u;
    float v = pbt_sample(take, id, ch, p);
    if (len - p < tail) v *= (float)(len - p) * (1.0f / (float)tail);
    return v;
}

/* Reads one block as the realtime thread would and checks every sample of
 * the tracks in `ids`.  Returns the number of wrong samples. */
static uint64_t read_and_check(fixture *f, bm_frames_t pos, bm_frames_t len, uint32_t take,
                               const uint32_t *ids, const uint32_t *chans, uint32_t n_ids,
                               bm_playback_block *blk)
{
    poison(f);
    blk->take_frame = pos;
    blk->nframes = f->block;
    blk->bufs = f->bufs;
    blk->filled = 0;
    blk->end = false;
    bm_playback_rt_read(f->pb, blk);
    uint64_t bad = 0;
    for (uint32_t k = 0; k < n_ids; k++) {
        const uint16_t slot = slot_of(f, ids[k]);
        if (slot == 0xFFFF || !((blk->filled >> slot) & 1u)) {
            bad += f->block;
            continue;
        }
        for (uint32_t c = 0; c < chans[k]; c++)
            for (uint32_t i = 0; i < f->block; i++)
                if (f->bufs[slot][c][i] != expect_sample(take, ids[k], c, pos + i, len)) bad++;
    }
    return bad;
}

BM_TEST(open_matches_files_to_tracks)
{
    fixture f;
    BM_REQUIRE(fixture_open(&f, 256, 0));
    bm_take_info info;

    BM_CHECK_EQ_I(bm_playback_open(f.pb, f.dir, f.model, &info), BM_ERR_NOT_FOUND);
    BM_CHECK_EQ_I(bm_playback_locate(f.pb, 0, 1, true), BM_ERR_STATE);
    BM_REQUIRE(bm_fs_mkdir_p(f.dir) == BM_OK);
    BM_CHECK_EQ_I(bm_playback_open(f.pb, f.dir, f.model, &info), BM_ERR_NOT_FOUND);   /* empty */

    /* Files for: track 0 (mono), track 1 (stereo), track 2 as a STEREO file
     * (the track is mono), and a track that the model does not have. */
    const pbt_track tracks[] = { { f.id[0], 1 }, { f.id[1], 2 }, { f.id[2], 2 }, { 999, 1 } };
    BM_REQUIRE(pbt_make_take(f.dir, 1, tracks, 4, 20000, RATE, 24, 1000));
    BM_REQUIRE(bm_playback_open(f.pb, f.dir, f.model, &info) == BM_OK);
    BM_CHECK_EQ_U(info.sample_rate, RATE);
    BM_CHECK_EQ_U(info.bit_depth, 24);
    BM_CHECK_EQ_U(info.length, 20000);
    BM_CHECK_EQ_U(info.n_tracks, 4);
    BM_CHECK_EQ_U(info.n_matched, 2);
    BM_CHECK(!info.has_automation && !info.recovered);
    BM_CHECK_EQ_U(info.n_unreadable, 0);
    BM_CHECK_EQ_U(info.n_short, 0);
    BM_CHECK_STR(info.problem, "");
    bm_playback_stats st;
    bm_playback_get_stats(f.pb, &st);
    BM_CHECK(st.open);

    /* Only the matched tracks get audio. */
    BM_REQUIRE(bm_playback_locate(f.pb, 0, 1, true) == BM_OK);
    bm_playback_block blk;
    const uint32_t ids[] = { f.id[0], f.id[1] }, ch[] = { 1, 2 };
    BM_CHECK_EQ_U(read_and_check(&f, 0, 20000, 1, ids, ch, 2, &blk), 0);
    BM_CHECK_EQ_U(blk.filled, (1ull << slot_of(&f, f.id[0])) | (1ull << slot_of(&f, f.id[1])));
    BM_CHECK(!blk.end);
    BM_CHECK(f.bufs[slot_of(&f, f.id[2])][0][0] == 99.0f);     /* untouched */

    /* A take that is still marked as being recorded is not played. */
    BM_REQUIRE(pbt_write_text(f.dir, "RECORDING", "x\n"));
    BM_CHECK_EQ_I(bm_playback_open(f.pb, f.dir, f.model, &info), BM_ERR_STATE);
    bm_playback_get_stats(f.pb, &st);
    BM_CHECK(!st.open);                                 /* the old take was closed */
    char path[BM_PATH_LEN];
    BM_REQUIRE(bm_path_join(path, sizeof path, f.dir, "RECORDING"));
    bm_fs_remove(path);

    bm_playback_close(f.pb);
    bm_playback_close(f.pb);                            /* twice is fine */
    fixture_close(&f);
}

BM_TEST(open_with_missing_and_damaged_files)
{
    fixture f;
    BM_REQUIRE(fixture_open(&f, 256, 0));
    bm_take_info info;
    char path[BM_PATH_LEN];
    const pbt_track tracks[] = { { f.id[0], 1 }, { f.id[1], 2 }, { f.id[2], 1 }, { f.id[3], 2 } };
    BM_REQUIRE(pbt_make_take(f.dir, 1, tracks, 4, 30000, RATE, 24, 1000));

    /* One file gone: take.json still names it. */
    char name[40];
    snprintf(name, sizeof name, "track-%04u.wav", (unsigned)f.id[1]);
    BM_REQUIRE(bm_path_join(path, sizeof path, f.dir, name));
    BM_CHECK_EQ_I(bm_fs_remove(path), BM_OK);
    BM_REQUIRE(bm_playback_open(f.pb, f.dir, f.model, &info) == BM_OK);
    BM_CHECK_EQ_U(info.n_tracks, 3);
    BM_CHECK_EQ_U(info.n_unreadable, 1);
    BM_CHECK(strstr(info.problem, name) && strstr(info.problem, "missing"));

    /* One file that is not a track file, one of another take, one cut short. */
    BM_REQUIRE(bm_fs_write_atomic(path, "not a wav file at all, really", 29) == BM_OK);
    BM_REQUIRE(pbt_write_track(f.root, 2, &tracks[2], 30000, RATE, 24, 0, 0));
    char from[BM_PATH_LEN], to[BM_PATH_LEN];
    snprintf(name, sizeof name, "track-%04u.wav", (unsigned)f.id[2]);
    BM_REQUIRE(bm_path_join(from, sizeof from, f.root, name));
    BM_REQUIRE(bm_path_join(to, sizeof to, f.dir, name));
    BM_CHECK_EQ_I(bm_fs_rename(from, to), BM_OK);
    snprintf(name, sizeof name, "track-%04u.wav", (unsigned)f.id[3]);
    BM_REQUIRE(bm_path_join(path, sizeof path, f.dir, name));
    bm_file *fh = NULL;
    BM_REQUIRE(bm_file_open(&fh, path, BM_FILE_READ | BM_FILE_WRITE) == BM_OK);
    BM_CHECK_EQ_I(bm_file_truncate(fh, 128 + 10000 * 6), BM_OK);
    bm_file_close(fh);

    BM_REQUIRE(bm_playback_open(f.pb, f.dir, f.model, &info) == BM_OK);
    BM_CHECK_EQ_U(info.n_tracks, 2);
    BM_CHECK_EQ_U(info.n_unreadable, 2);
    BM_CHECK_EQ_U(info.n_short, 1);
    BM_CHECK_EQ_U(info.length, 30000);          /* the longest file decides */

    /* The short file plays what it has, then silence; the whole one plays. */
    BM_REQUIRE(bm_playback_locate(f.pb, 9984, 1, true) == BM_OK);
    bm_playback_block blk;
    const uint32_t ids[] = { f.id[0] }, ch[] = { 1 };
    BM_CHECK_EQ_U(read_and_check(&f, 9984, 30000, 1, ids, ch, 1, &blk), 0);
    const uint16_t s3 = slot_of(&f, f.id[3]);
    BM_CHECK((blk.filled >> s3) & 1u);
    BM_CHECK(f.bufs[s3][0][15] == pbt_sample(1, f.id[3], 0, 9999));
    BM_CHECK(f.bufs[s3][1][15] == pbt_sample(1, f.id[3], 1, 9999));
    BM_CHECK(f.bufs[s3][0][16] == 0.0f && f.bufs[s3][1][255] == 0.0f);
    BM_CHECK(!((blk.filled >> slot_of(&f, f.id[1])) & 1u));
    BM_CHECK(!((blk.filled >> slot_of(&f, f.id[2])) & 1u));

    /* Nothing readable at all. */
    snprintf(name, sizeof name, "track-%04u.wav", (unsigned)f.id[0]);
    BM_REQUIRE(bm_path_join(path, sizeof path, f.dir, name));
    BM_CHECK_EQ_I(bm_fs_remove(path), BM_OK);
    snprintf(name, sizeof name, "track-%04u.wav", (unsigned)f.id[3]);
    BM_REQUIRE(bm_path_join(path, sizeof path, f.dir, name));
    BM_CHECK_EQ_I(bm_fs_remove(path), BM_OK);
    BM_CHECK_EQ_I(bm_playback_open(f.pb, f.dir, f.model, &info), BM_ERR_FORMAT);
    BM_CHECK(info.n_unreadable >= 2);
    fixture_close(&f);
}

BM_TEST(take_of_another_sample_rate_is_refused)
{
    fixture f;
    BM_REQUIRE(fixture_open(&f, 256, 0));
    const pbt_track tracks[] = { { f.id[0], 1 } };
    BM_REQUIRE(pbt_make_take(f.dir, 1, tracks, 1, 5000, 44100, 24, 0));
    bm_take_info info;
    BM_CHECK_EQ_I(bm_playback_open(f.pb, f.dir, f.model, &info), BM_ERR_UNSUPPORTED);
    BM_CHECK_EQ_U(info.sample_rate, 44100);     /* for the message */
    bm_playback_stats st;
    bm_playback_get_stats(f.pb, &st);
    BM_CHECK(!st.open);
    fixture_close(&f);
}

/* Plays from `start` to the end and checks every sample of every track. */
static void play_to_end(fixture *f, bm_frames_t start, bm_frames_t len, uint32_t epoch,
                        const uint32_t *ids, const uint32_t *ch, uint32_t n_ids)
{
    BM_REQUIRE(bm_playback_locate(f->pb, start, epoch, false) == BM_OK);
    uint64_t bad = 0, blocks = 0, bad_end = 0;
    bm_playback_block blk;
    for (bm_frames_t pos = start;; pos += f->block) {
        if (!wait_for(f, pos, len)) {
            BM_FAIL_("the reader did not deliver frame %llu", (unsigned long long)pos);
            return;
        }
        bad += read_and_check(f, pos, len, 1, ids, ch, n_ids, &blk);
        blocks++;
        const bool last = pos + f->block >= len;
        if (blk.end != last) bad_end++;
        if (last) break;
    }
    BM_CHECK_EQ_U(bad, 0);
    BM_CHECK_EQ_U(bad_end, 0);
    /* Past the end: nothing, and "end" again. */
    blk.take_frame = len + 5;
    blk.nframes = f->block;
    blk.bufs = f->bufs;
    bm_playback_rt_read(f->pb, &blk);
    BM_CHECK(blk.end && blk.filled == 0);
    (void)blocks;
}

BM_TEST(plays_every_sample_from_any_position)
{
    static const uint32_t blocks[] = { 64, 256, 1000 };
    for (int b = 0; b < 3; b++) {
        fixture f;
        BM_REQUIRE(fixture_open(&f, blocks[b], 500));
        const bm_frames_t len = 150001;                 /* not a whole number of blocks */
        const pbt_track tracks[] = { { f.id[0], 1 }, { f.id[1], 2 }, { f.id[2], 1 }, { f.id[3], 2 } };
        const uint32_t ids[] = { f.id[0], f.id[1], f.id[2], f.id[3] }, ch[] = { 1, 2, 1, 2 };
        BM_REQUIRE(pbt_make_take(f.dir, 1, tracks, 4, len, RATE, 24, 0));
        bm_take_info info;
        BM_REQUIRE(bm_playback_open(f.pb, f.dir, f.model, &info) == BM_OK);
        BM_CHECK_EQ_U(info.n_matched, 4);

        pbt_rng rng = { 77 + (uint64_t)b };
        const bm_frames_t starts[] = { 0, 1, len - 1, len - blocks[b], len - blocks[b] - 1,
                                       len - 479, pbt_below(&rng, len), pbt_below(&rng, len),
                                       pbt_below(&rng, len) };
        for (uint32_t k = 0; k < BM_ARRAY_LEN(starts); k++)
            play_to_end(&f, starts[k], len, 10 + k, ids, ch, 4);

        /* A position beyond the end is ready at once and plays nothing. */
        BM_CHECK_EQ_I(bm_playback_locate(f.pb, len + 1000, 99, false), BM_OK);
        bm_playback_block blk = { len + 1000, blocks[b], f.bufs, 0, false };
        bm_playback_rt_read(f.pb, &blk);
        BM_CHECK(blk.end && blk.filled == 0);

        bm_playback_stats st;
        bm_playback_get_stats(f.pb, &st);
        BM_CHECK_EQ_U(st.underruns, 0);
        BM_CHECK_EQ_U(st.read_errors, 0);
        BM_CHECK_EQ_U(st.late_records, 0);
        fixture_close(&f);
    }
}

BM_TEST(sixteen_bit_takes_play)
{
    fixture f;
    BM_REQUIRE(fixture_open(&f, 256, 500));
    const bm_frames_t len = 30000;
    const pbt_track tracks[] = { { f.id[0], 1 }, { f.id[1], 2 } };
    BM_REQUIRE(pbt_make_take(f.dir, 1, tracks, 2, len, RATE, 16, 0));
    bm_take_info info;
    BM_REQUIRE(bm_playback_open(f.pb, f.dir, f.model, &info) == BM_OK);
    BM_CHECK_EQ_U(info.bit_depth, 16);
    BM_REQUIRE(bm_playback_locate(f.pb, 512, 1, false) == BM_OK);
    bm_playback_block blk = { 512, 256, f.bufs, 0, false };
    bm_playback_rt_read(f.pb, &blk);
    const uint16_t s = slot_of(&f, f.id[1]);
    BM_REQUIRE((blk.filled >> s) & 1u);
    uint32_t bad = 0;
    for (uint32_t i = 0; i < 256; i++)
        for (uint32_t c = 0; c < 2; c++) {
            /* what a 16-bit file keeps of the 24-bit number */
            const float want = bm_s16_to_float(bm_float_to_s16(pbt_sample(1, f.id[1], c, 512 + i)));
            if (f.bufs[s][c][i] != want) bad++;
        }
    BM_CHECK_EQ_U(bad, 0);
    fixture_close(&f);
}

/* A file that has passed 4 GiB (RF64) next to one that has not (RIFF), in
 * one take: positions beyond 32 bits of bytes.  The files are holes up to
 * their last second, so this costs neither time nor disk. */
BM_TEST(riff_and_rf64_files_play_together)
{
    fixture f;
    BM_REQUIRE(fixture_open(&f, 256, 500));
    const bm_frames_t len = 1500000000ull;              /* 8 h 40 min at 48 kHz */
    const bm_frames_t audio = len - 48000;
    /* 24-bit mono: 4.5 GB, RF64.  A second track whose file is 16-bit in a
     * take of its own would stay RIFF, but one take has one format: so the
     * RIFF case is a second, shorter take below. */
    const pbt_track tracks[] = { { f.id[0], 1 }, { f.id[1], 2 } };
    BM_REQUIRE(bm_fs_mkdir_p(f.dir) == BM_OK);
    BM_REQUIRE(pbt_write_take_json(f.dir, 1, tracks, 2, RATE, 24, 0));
    BM_REQUIRE(pbt_write_track(f.dir, 1, &tracks[0], len, RATE, 24, audio, 0));
    BM_REQUIRE(pbt_write_track(f.dir, 1, &tracks[1], len, RATE, 24, audio, 0));
    char path[BM_PATH_LEN], name[40];
    snprintf(name, sizeof name, "track-%04u.wav", (unsigned)f.id[0]);
    BM_REQUIRE(bm_path_join(path, sizeof path, f.dir, name));
    uint8_t magic[4];
    bm_file *fh = NULL;
    BM_REQUIRE(bm_file_open(&fh, path, BM_FILE_READ) == BM_OK);
    BM_CHECK_EQ_I(bm_file_pread(fh, magic, 4, 0), 4);
    BM_CHECK(memcmp(magic, "RF64", 4) == 0);
    BM_CHECK(bm_file_size(fh) > (int64_t)4 << 30);
    bm_file_close(fh);

    bm_take_info info;
    BM_REQUIRE(bm_playback_open(f.pb, f.dir, f.model, &info) == BM_OK);
    BM_CHECK_EQ_U(info.length, len);

    /* In the hole: silence, delivered as audio. */
    const uint32_t ids[] = { f.id[0], f.id[1] }, ch[] = { 1, 2 };
    BM_REQUIRE(bm_playback_locate(f.pb, 1400000000ull, 1, false) == BM_OK);
    bm_playback_block blk = { 1400000000ull, 256, f.bufs, 0, false };
    poison(&f);
    bm_playback_rt_read(f.pb, &blk);
    BM_CHECK((blk.filled >> slot_of(&f, f.id[0])) & 1u);
    BM_CHECK(f.bufs[slot_of(&f, f.id[0])][0][0] == 0.0f && f.bufs[slot_of(&f, f.id[1])][1][255] == 0.0f);

    /* Across the start of the audio, far beyond 4 GiB, and to the end. */
    const bm_frames_t start = audio - 256 * 3 - 17;
    BM_REQUIRE(bm_playback_locate(f.pb, start, 2, false) == BM_OK);
    uint64_t bad = 0;
    for (bm_frames_t pos = start; pos < len; pos += 256) {
        BM_REQUIRE(wait_for(&f, pos, len));
        poison(&f);
        blk = (bm_playback_block){ pos, 256, f.bufs, 0, false };
        bm_playback_rt_read(f.pb, &blk);
        for (uint32_t k = 0; k < 2; k++) {
            const uint16_t s = slot_of(&f, ids[k]);
            for (uint32_t c = 0; c < ch[k]; c++)
                for (uint32_t i = 0; i < 256; i++) {
                    const bm_frames_t p = pos + i;
                    const float want = p < audio ? 0.0f : expect_sample(1, ids[k], c, p, len);
                    if (f.bufs[s][c][i] != want) bad++;
                }
        }
    }
    BM_CHECK_EQ_U(bad, 0);
    bm_playback_close(f.pb);
    bm_test_rmtree(f.dir);

    /* The same tracks in a short take: plain RIFF. */
    BM_REQUIRE(pbt_make_take(f.dir, 1, tracks, 2, 40000, RATE, 24, 0));
    BM_REQUIRE(bm_file_open(&fh, path, BM_FILE_READ) == BM_OK);
    BM_CHECK_EQ_I(bm_file_pread(fh, magic, 4, 0), 4);
    BM_CHECK(memcmp(magic, "RIFF", 4) == 0);
    bm_file_close(fh);
    BM_REQUIRE(bm_playback_open(f.pb, f.dir, f.model, &info) == BM_OK);
    play_to_end(&f, 0, 40000, 3, ids, ch, 2);
    fixture_close(&f);
}

/* A take that was cut off by a crash and repaired by the recovery pass. */
BM_TEST(recovered_take_plays)
{
    fixture f;
    bm_log_set_level(BM_LOG_ERROR);                     /* the recovery pass reports what it did */
    BM_REQUIRE(fixture_open(&f, 256, 500));
    const pbt_track tracks[] = { { f.id[0], 1 }, { f.id[1], 2 }, { f.id[2], 1 } };
    BM_REQUIRE(bm_fs_mkdir_p(f.dir) == BM_OK);
    BM_REQUIRE(pbt_write_take_json(f.dir, 1, tracks, 3, RATE, 24, 0));
    /* The files got differently far before the crash. */
    BM_REQUIRE(pbt_write_track(f.dir, 1, &tracks[0], 50000, RATE, 24, 0, 0));
    BM_REQUIRE(pbt_write_track(f.dir, 1, &tracks[1], 48211, RATE, 24, 0, 0));
    BM_REQUIRE(pbt_write_track(f.dir, 1, &tracks[2], 49000, RATE, 24, 0, 0));
    BM_REQUIRE(pbt_write_text(f.dir, "RECORDING", "crashed\n"));
    /* Its log runs past the audio that survived. */
    pbt_log w;
    BM_REQUIRE(pbt_log_create(&w, f.dir, 1, RATE, 60 * RATE));
    pbt_log_event(&w, 0, BM_STRIP_TRACK, f.id[0], BM_PARAM_GAIN, 0, -3.0f, true);
    pbt_log_event(&w, 1000, BM_STRIP_TRACK, f.id[0], BM_PARAM_GAIN, 0, -4.0f, false);
    pbt_log_event(&w, 49500, BM_STRIP_TRACK, f.id[0], BM_PARAM_GAIN, 0, -5.0f, false);
    BM_REQUIRE(pbt_log_close(&w));

    bm_take_info info;
    BM_CHECK_EQ_I(bm_playback_open(f.pb, f.dir, f.model, &info), BM_ERR_STATE);
    bm_recover_report rep;
    BM_REQUIRE(bm_recover_take(f.dir, &rep) == BM_OK);
    BM_REQUIRE(bm_playback_open(f.pb, f.dir, f.model, &info) == BM_OK);
    BM_CHECK(info.recovered);
    BM_CHECK(info.has_automation);
    BM_CHECK_EQ_U(info.length, 48211);
    BM_CHECK_EQ_U(info.n_short, 0);
    const uint32_t ids[] = { f.id[0], f.id[1], f.id[2] }, ch[] = { 1, 2, 1 };
    play_to_end(&f, 0, 48211, 1, ids, ch, 3);
    play_to_end(&f, 40000, 48211, 2, ids, ch, 3);
    fixture_close(&f);
}

BM_TEST(removed_track_stops_and_others_go_on)
{
    fixture f;
    BM_REQUIRE(fixture_open(&f, 256, 500));
    const bm_frames_t len = 100000;
    const pbt_track tracks[] = { { f.id[0], 1 }, { f.id[1], 2 } };
    BM_REQUIRE(pbt_make_take(f.dir, 1, tracks, 2, len, RATE, 24, 0));
    BM_REQUIRE(bm_playback_open(f.pb, f.dir, f.model, NULL) == BM_OK);
    BM_REQUIRE(bm_playback_locate(f.pb, 0, 1, false) == BM_OK);

    bm_playback_block blk;
    const uint32_t both[] = { f.id[0], f.id[1] }, ch[] = { 1, 2 };
    const uint16_t s0 = slot_of(&f, f.id[0]), s1 = slot_of(&f, f.id[1]);
    BM_CHECK_EQ_U(read_and_check(&f, 0, len, 1, both, ch, 2, &blk), 0);

    /* Track 1 is removed while it plays; a new track takes its slot. */
    BM_CHECK_EQ_I(bm_model_remove_track(f.model, f.id[1]), BM_OK);
    int idx = bm_model_add_track(f.model, "new", 2, NULL);
    BM_REQUIRE(idx >= 0);
    BM_CHECK_EQ_U(f.model->tracks[idx].slot, s1);       /* the slot is used again */
    bm_playback_set_model(f.pb, f.model);
    BM_REQUIRE(wait_for(&f, 256, len));
    const uint32_t one[] = { f.id[0] };
    BM_CHECK_EQ_U(read_and_check(&f, 256, len, 1, one, ch, 1, &blk), 0);
    BM_CHECK_EQ_U(blk.filled, 1ull << s0);              /* nothing for the new track */
    BM_CHECK(f.bufs[s1][0][0] == 99.0f);
    fixture_close(&f);
}

/* A disk that takes its time over every read. */
static int slow_read_cb(void *user, bm_fs_fault *ft)
{
    (void)user;
    if (ft->op == BM_FS_OP_READ && strstr(ft->path, "track-")) bm_sleep_ns(4 * 1000 * 1000);
    return BM_OK;
}

/* The "realtime thread" reads faster than this disk delivers, so blocks are
 * missing; then it waits and the audio must be back at the right frames. */
BM_TEST(missing_blocks_are_counted_and_the_stream_stays_in_sync)
{
    fixture f;
    BM_REQUIRE(fixture_open(&f, 256, 500));
    const bm_frames_t len = 3000000;
    const pbt_track tracks[] = { { f.id[0], 1 }, { f.id[1], 2 }, { f.id[2], 1 }, { f.id[3], 2 } };
    const uint32_t ids[] = { f.id[0], f.id[1], f.id[2], f.id[3] }, ch[] = { 1, 2, 1, 2 };
    BM_REQUIRE(pbt_make_take(f.dir, 1, tracks, 4, len, RATE, 24, 0));
    BM_REQUIRE(bm_playback_open(f.pb, f.dir, f.model, NULL) == BM_OK);
    bm_fs_set_read_hook(slow_read_cb, NULL);            /* the reader is idle: no take is located */
    BM_REQUIRE(bm_playback_locate(f.pb, 1000, 1, false) == BM_OK);

    uint64_t missing = 0, wrong = 0, delivered = 0, recovered_after_gap = 0;
    bool gap = false;
    bm_frames_t pos = 1000;
    bm_playback_block blk;
    for (int round = 0; round < 6; round++) {
        /* 600 blocks with no pause: far more than the ring holds. */
        for (int k = 0; k < 600; k++, pos += 256) {
            poison(&f);
            blk = (bm_playback_block){ pos, 256, f.bufs, 0, false };
            bm_playback_rt_read(f.pb, &blk);
            if (blk.filled == 0) {
                missing++;
                gap = true;
                continue;
            }
            delivered++;
            if (gap) recovered_after_gap++;
            /* In its place, sample for sample; only the block that follows a
             * gap is faded in. */
            for (uint32_t t = 0; t < 4; t++) {
                const uint16_t s = slot_of(&f, ids[t]);
                for (uint32_t c = 0; c < ch[t]; c++)
                    for (uint32_t i = 0; i < 256; i++) {
                        float want = pbt_sample(1, ids[t], c, pos + i);
                        if (gap) want *= (float)(i + 1) * (1.0f / 256.0f);
                        if (f.bufs[s][c][i] != want) wrong++;
                    }
            }
            gap = false;
        }
        bm_sleep_ns(120 * 1000 * 1000);                 /* the disk catches up */
    }
    bm_playback_stats st;
    bm_playback_get_stats(f.pb, &st);
    bm_playback_close(f.pb);
    bm_fs_set_read_hook(NULL, NULL);
    BM_CHECK(missing > 0);
    BM_CHECK(delivered > 0);
    BM_CHECK(recovered_after_gap > 0);
    BM_CHECK_EQ_U(wrong, 0);
    BM_CHECK_EQ_U(st.underruns, missing);
    BM_CHECK_EQ_U(st.underrun_frames, missing * 256);
    BM_CHECK(st.ring_fill_min < 0.01f);
    printf("   %llu blocks asked for without waiting: %llu missing, %llu in place "
           "(%llu times back after a gap), %llu read too late\n",
           (unsigned long long)(missing + delivered), (unsigned long long)missing,
           (unsigned long long)delivered, (unsigned long long)recovered_after_gap,
           (unsigned long long)st.late_records);
    fixture_close(&f);
}

static uint32_t drain_timed(fixture *f, bm_ctl_msg *out, uint32_t max)
{
    uint32_t n = 0;
    bm_ctl_msg m;
    while (bm_ctlq_pop(f->timed, &m))
        if (n < max) out[n++] = m;
    return n;
}

BM_TEST(automation_goes_to_the_timed_queue)
{
    fixture f;
    BM_REQUIRE(fixture_open(&f, 256, 500));
    const bm_frames_t len = 200000;
    const pbt_track tracks[] = { { f.id[0], 1 }, { f.id[1], 2 } };
    BM_REQUIRE(pbt_make_take(f.dir, 1, tracks, 2, len, RATE, 24, 0));
    const uint32_t bus1 = f.model->buses[0].id, bus2 = f.model->buses[1].id;
    const uint16_t bslot2 = f.model->buses[1].slot;

    pbt_log w;
    BM_REQUIRE(pbt_log_create(&w, f.dir, 1, RATE, 60 * RATE));
    /* key frame at 0 */
    pbt_log_event(&w, 0, BM_STRIP_TRACK, f.id[0], BM_PARAM_GAIN, 0, -1.0f, true);
    pbt_log_event(&w, 0, BM_STRIP_TRACK, f.id[0], BM_PARAM_SEND, bus2, -30.0f, true);
    pbt_log_event(&w, 0, BM_STRIP_TRACK, 4242, BM_PARAM_GAIN, 0, -2.0f, true);       /* a track that is gone */
    pbt_log_event(&w, 0, BM_STRIP_BUS, bus1, BM_PARAM_MUTE, 0, 0.0f, true);
    pbt_log_event(&w, 0, BM_STRIP_MASTER, 0, BM_PARAM_GAIN, 0, -3.0f, true);
    /* changes */
    pbt_log_event(&w, 500, BM_STRIP_TRACK, f.id[0], BM_PARAM_GAIN, 0, -6.0f, false);
    pbt_log_event(&w, 9000, BM_STRIP_TRACK, f.id[0], BM_PARAM_SEND, bus2, -12.0f, false);
    pbt_log_event(&w, 9000, BM_STRIP_TRACK, f.id[0], BM_PARAM_SEND, 777, -12.0f, false);   /* no such bus */
    pbt_log_event(&w, 9100, BM_STRIP_TRACK, 4242, BM_PARAM_PAN, 0, 0.5f, false);
    pbt_log_event(&w, 9200, BM_STRIP_BUS, bus1, BM_PARAM_MUTE, 0, 1.0f, false);
    pbt_log_event(&w, 9300, BM_STRIP_TRACK, f.id[1], BM_PARAM_SOURCE, 0, 1.0f, false);     /* not automation */
    pbt_log_event(&w, 150000, BM_STRIP_MASTER, 0, BM_PARAM_MUTE, 0, 1.0f, false);
    pbt_log_event(&w, len + 10, BM_STRIP_MASTER, 0, BM_PARAM_GAIN, 0, -40.0f, false);      /* past the end */
    BM_REQUIRE(pbt_log_close(&w));

    bm_take_info info;
    BM_REQUIRE(bm_playback_open(f.pb, f.dir, f.model, &info) == BM_OK);
    BM_CHECK(info.has_automation);

    /* Without replay nothing is queued. */
    bm_ctl_msg m[64];
    BM_REQUIRE(bm_playback_locate(f.pb, 8000, 4, false) == BM_OK);
    BM_CHECK_EQ_U(drain_timed(&f, m, 64), 0);

    /* From frame 8000: the state there (the track that is gone left out),
     * all on frame 8000, then the events the read-ahead has reached. */
    BM_REQUIRE(bm_playback_locate(f.pb, 8000, 5, true) == BM_OK);
    uint32_t n = drain_timed(&f, m, 64);
    BM_REQUIRE(n >= 6);
    for (uint32_t i = 0; i < n; i++) {
        BM_CHECK_EQ_U(m[i].type, BM_CTL_PARAM);
        BM_CHECK_EQ_U(m[i].aux, 5);
        BM_CHECK_EQ_U(m[i].origin, BM_ORIGIN_AUTOMATION);
    }
    BM_CHECK_EQ_U(m[0].frame, 8000);
    BM_CHECK_EQ_U(m[0].strip_kind, BM_STRIP_TRACK);
    BM_CHECK_EQ_U(m[0].strip, slot_of(&f, f.id[0]));
    BM_CHECK_EQ_U(m[0].param, BM_PARAM_GAIN);
    BM_CHECK_NEAR(m[0].value.f, -6.0, 0);               /* the change at 500 is in the state */
    BM_CHECK_EQ_U(m[1].param, BM_PARAM_SEND);
    BM_CHECK_EQ_U(m[1].index, bslot2);
    BM_CHECK_NEAR(m[1].value.f, -30.0, 0);
    BM_CHECK_EQ_U(m[2].strip_kind, BM_STRIP_BUS);
    BM_CHECK_EQ_U(m[2].strip, f.model->buses[0].slot);
    BM_CHECK_EQ_U(m[3].strip_kind, BM_STRIP_MASTER);
    BM_CHECK_NEAR(m[3].value.f, -3.0, 0);
    BM_CHECK_EQ_U(m[3].frame, 8000);
    BM_CHECK_EQ_U(m[4].frame, 9000);                    /* the send; the one to no bus is skipped */
    BM_CHECK_NEAR(m[4].value.f, -12.0, 0);
    BM_CHECK_EQ_U(m[5].frame, 9200);
    BM_CHECK_EQ_U(m[5].strip_kind, BM_STRIP_BUS);
    BM_CHECK_EQ_U(n, 6);                                /* 150000 is beyond the read-ahead */

    /* The event at 150000 comes when the play gets near it. */
    bm_playback_block blk;
    uint32_t late_seen = 0;
    for (bm_frames_t pos = 8000; pos + 256 <= len; pos += 256) {
        BM_REQUIRE(wait_for(&f, pos, len));
        blk = (bm_playback_block){ pos, 256, f.bufs, 0, false };
        bm_playback_rt_read(f.pb, &blk);
        n = drain_timed(&f, m, 64);
        for (uint32_t i = 0; i < n; i++) {
            BM_CHECK_EQ_U(m[i].frame, 150000);
            BM_CHECK_EQ_U(m[i].strip_kind, BM_STRIP_MASTER);
            BM_CHECK_EQ_U(m[i].param, BM_PARAM_MUTE);
            BM_CHECK(pos < 150000);                     /* before it is due */
            late_seen++;
        }
    }
    BM_CHECK_EQ_U(late_seen, 1);
    bm_playback_stats st;
    bm_playback_get_stats(f.pb, &st);
    BM_CHECK_EQ_U(st.auto_late, 0);
    BM_CHECK_EQ_U(st.auto_events, 7);

    /* A track that was removed since: its events stop. */
    BM_CHECK_EQ_I(bm_model_remove_track(f.model, f.id[0]), BM_OK);
    bm_playback_set_model(f.pb, f.model);
    BM_REQUIRE(bm_playback_locate(f.pb, 0, 6, true) == BM_OK);
    BM_REQUIRE(wait_for(&f, 9200, len));                /* the read-ahead has passed 9200 */
    n = drain_timed(&f, m, 64);
    for (uint32_t i = 0; i < n; i++) {
        BM_CHECK(m[i].strip_kind != BM_STRIP_TRACK);
        BM_CHECK_EQ_U(m[i].aux, 6);
    }
    BM_CHECK_EQ_U(n, 3);                                /* bus mute, master gain, bus mute at 9200 */
    fixture_close(&f);
}

BM_TEST(create_checks_its_configuration)
{
    bm_playback_config cfg;
    memset(&cfg, 0, sizeof cfg);
    BM_CHECK(bm_playback_create(NULL) == NULL);
    BM_CHECK(bm_playback_create(&cfg) == NULL);
    cfg.sample_rate = RATE;
    cfg.block_frames = BM_MAX_BLOCK + 1;
    BM_CHECK(bm_playback_create(&cfg) == NULL);
    cfg.block_frames = BM_MAX_BLOCK;
    bm_playback *pb = bm_playback_create(&cfg);         /* no timed queue: allowed */
    BM_REQUIRE(pb != NULL);
    bm_playback_stats st;
    bm_playback_get_stats(pb, &st);
    BM_CHECK(!st.open);
    BM_CHECK_EQ_I(bm_playback_locate(pb, 0, 1, true), BM_ERR_STATE);
    BM_CHECK(!bm_playback_wait_ready(pb, 0));
    bm_playback_block blk = { 0, BM_MAX_BLOCK, NULL, 7, false };
    bm_playback_rt_read(pb, &blk);                      /* nothing open: the end */
    BM_CHECK(blk.end && blk.filled == 0);
    bm_playback_destroy(pb);
    bm_playback_destroy(NULL);
}

BM_TEST_MAIN("playback", BM_CASE(open_matches_files_to_tracks),
             BM_CASE(open_with_missing_and_damaged_files),
             BM_CASE(take_of_another_sample_rate_is_refused),
             BM_CASE(plays_every_sample_from_any_position), BM_CASE(sixteen_bit_takes_play),
             BM_CASE(riff_and_rf64_files_play_together), BM_CASE(recovered_take_plays),
             BM_CASE(removed_track_stops_and_others_go_on),
             BM_CASE(missing_blocks_are_counted_and_the_stream_stays_in_sync),
             BM_CASE(automation_goes_to_the_timed_queue), BM_CASE(create_checks_its_configuration))
