/*
 * test_recorder.c - the recorder (bm_recorder.h): what a take looks like on
 * disk, sample-accurate start and stop, overload, a full disk, write
 * errors, and the path through the real engine.
 *
 * Every recorded sample is the dummy backend's counter signal, so a wrong,
 * missing or shifted sample is a wrong number.  Files are read back with
 * the independent reader of test_recorder_util.h.
 *
 * The full disk, the failing disk and the slow disk are made with the
 * platform layer's fault hook: no root, no real small file system needed.
 * (tests/os/posix/test_recorder_enospc.c repeats the full-disk case on a
 * real one where the OS allows.)
 */
#include "bm_test.h"
#include "bm_test_util.h"
#include "test_recorder_util.h"
#include "test_recorder_engine.h"

#include "breadmix/bm_rf64.h"
#include "breadmix/bm_session.h"

#include <stdatomic.h>

#define RATE  48000u
#define BLOCK 256u

static char g_root[BM_PATH_LEN];
static const char *g_take_root = g_root;   /* where takes go; the small-disk tests change it */
static unsigned g_take_no;

/* ---- a take fed by hand --------------------------------------------------
 *
 * The test thread plays the audio thread: it calls bm_recorder_rt_write
 * with block after block.  Take channel c carries counter(c, take frame).
 */

typedef struct fix {
    bm_recorder *r;
    bm_take_spec spec;
    uint32_t     n_chans;
    uint64_t     next_block;
    frame_span  *gaps;          /* blocks the recorder refused */
    size_t       n_gaps, cap_gaps;
    uint64_t     max_call_ns;   /* the longest bm_recorder_rt_write */
    uint64_t     refused;
} fix;

static void make_spec(bm_take_spec *s, uint32_t n_tracks, uint64_t stereo_mask, uint8_t bits)
{
    memset(s, 0, sizeof *s);
    take_path(s->dir, sizeof s->dir, g_take_root, ++g_take_no);
    for (int i = 0; i < 16; i++) s->take_uuid[i] = (uint8_t)(0x6f + 7 * i);
    s->start_unix_ms = 1796259301000ll;
    s->sample_rate = RATE;
    s->bit_depth = bits;
    s->n_tracks = n_tracks;
    for (uint32_t t = 0; t < n_tracks; t++) {
        s->tracks[t].track_id = 3 + 2 * t;
        s->tracks[t].channels = (stereo_mask >> t) & 1u ? 2 : 1;
        snprintf(s->tracks[t].name, sizeof s->tracks[t].name, "Track %u", (unsigned)t);
    }
}

static bool fix_open(fix *f, uint32_t n_tracks, uint64_t stereo_mask, uint8_t bits,
                     uint32_t ring_ms, uint32_t flush_ms)
{
    memset(f, 0, sizeof *f);
    make_spec(&f->spec, n_tracks, stereo_mask, bits);
    for (uint32_t t = 0; t < n_tracks; t++) f->n_chans += f->spec.tracks[t].channels;
    bm_recorder_config cfg = { RATE, BLOCK, f->n_chans, ring_ms, flush_ms };
    f->r = bm_recorder_create(&cfg);
    return f->r != NULL;
}

static void fix_close(fix *f)
{
    bm_recorder_destroy(f->r);
    free(f->gaps);
    memset(f, 0, sizeof *f);
}

/* One block.  `null_mask`: take channels handed over as NULL (no input). */
static bool fix_block(fix *f, uint64_t null_mask)
{
    static bm_sample_t buf[BM_MAX_TRACKS * 2][BLOCK];
    const bm_sample_t *chans[BM_MAX_TRACKS * 2];
    const uint64_t frame = f->next_block * BLOCK;
    for (uint32_t c = 0; c < f->n_chans; c++) {
        for (uint32_t i = 0; i < BLOCK; i++) buf[c][i] = counter_float(c, frame + i);
        chans[c] = (null_mask >> c) & 1u ? NULL : buf[c];
    }
    const uint64_t t0 = bm_time_ns();
    const bool ok = bm_recorder_rt_write(f->r, frame, BLOCK, chans, f->n_chans);
    const uint64_t dt = bm_time_ns() - t0;
    if (dt > f->max_call_ns) f->max_call_ns = dt;
    if (!ok) {
        f->refused++;
        if (f->n_gaps && f->gaps[f->n_gaps - 1].start + f->gaps[f->n_gaps - 1].len == frame) {
            f->gaps[f->n_gaps - 1].len += BLOCK;
        } else {
            if (f->n_gaps == f->cap_gaps) {
                f->cap_gaps = f->cap_gaps ? f->cap_gaps * 2 : 64;
                f->gaps = realloc(f->gaps, f->cap_gaps * sizeof *f->gaps);
                if (!f->gaps) abort();
            }
            f->gaps[f->n_gaps].start = frame;
            f->gaps[f->n_gaps].len = BLOCK;
            f->n_gaps++;
        }
    }
    f->next_block++;
    return ok;
}

/* Blocks at the speed of the disk: waits while the ring is half full, the
 * way the soak's throttle does, so nothing is refused. */
static void fix_feed(fix *f, uint32_t nblocks)
{
    for (uint32_t i = 0; i < nblocks; i++) {
        if ((i & 31) == 0) {
            bm_recorder_stats st;
            for (;;) {
                bm_recorder_get_stats(f->r, &st);
                if (st.ring_fill < 0.5f || st.error != BM_OK) break;
                bm_sleep_ns(200 * 1000);
            }
        }
        fix_block(f, 0);
    }
}

/* Every file of the take: valid, `frames` long, the counter signal with
 * silence exactly in the gaps.  Returns the number of files that are not. */
static uint32_t fix_verify(const fix *f, uint64_t frames, const frame_span *extra_gaps,
                           size_t n_extra)
{
    uint32_t wrong = 0, ch = 0;
    const frame_span *gaps = extra_gaps ? extra_gaps : f->gaps;
    const size_t n_gaps = extra_gaps ? n_extra : f->n_gaps;
    for (uint32_t t = 0; t < f->spec.n_tracks; t++) {
        char path[BM_PATH_LEN], msg[256];
        track_path(path, sizeof path, f->spec.dir, f->spec.tracks[t].track_id);
        track_expect x = { f->spec.tracks[t].channels, { ch, ch + 1 }, 0, frames, gaps, n_gaps };
        const uint64_t bad = verify_counter_track(path, &x, msg, sizeof msg);
        if (bad) {
            wrong++;
            fprintf(stderr, "    track %u: %llu wrong frames: %s\n",
                    (unsigned)f->spec.tracks[t].track_id, (unsigned long long)bad, msg);
        }
        ch += f->spec.tracks[t].channels;
    }
    return wrong;
}

static bool exists(const char *dir, const char *name)
{
    char path[BM_PATH_LEN];
    return bm_path_join(path, sizeof path, dir, name) && bm_fs_stat(path, NULL) == BM_OK;
}

typedef struct count_ctx {
    int n;
} count_ctx;

static bool count_cb(void *user, const char *name, bool is_dir)
{
    (void)name;
    (void)is_dir;
    ((count_ctx *)user)->n++;
    return true;
}

static int entries_in(const char *dir)
{
    count_ctx c = { 0 };
    if (bm_fs_list(dir, count_cb, &c) != BM_OK) return -1;
    return c.n;
}

/* ---- the disk that misbehaves --------------------------------------------- */

typedef struct fake_disk {
    atomic_bool          limited;          /* `budget` applies */
    atomic_uint_fast64_t budget;           /* audio bytes the disk still takes */
    atomic_bool          report_budget;    /* bm_fs_free_bytes answers with it */
    atomic_int           fail_write_nr;    /* the n-th audio write fails; 0 = none */
    atomic_int           fail_error;
    atomic_int           fail_headers;     /* header rewrites that fail; -1 = all */
    atomic_int           fail_syncs;       /* track file syncs that fail; -1 = all */
    atomic_int           fail_op_nr;       /* the n-th operation of any kind fails once */
    atomic_uint          sync_sleep_us;    /* a slow disk */
    atomic_bool          gate_closed;      /* audio writes wait while this is set */
    atomic_bool          at_gate;          /* ... and the disk thread is waiting there */
    char                 only[32];         /* fail_write_nr counts writes to this file */
    atomic_int           audio_writes, ops;
    atomic_bool          refused;          /* the disk has said no at least once */
} fake_disk;

static fake_disk g_disk;

static bool take_one(atomic_int *counter)
{
    int v = atomic_load(counter);
    if (v == 0) return false;
    if (v > 0) atomic_fetch_sub(counter, 1);
    return true;
}

static int disk_cb(void *user, bm_fs_fault *ft)
{
    fake_disk *d = user;
    if (ft->op == BM_FS_OP_FREE_BYTES) {
        if (atomic_load(&d->report_budget)) ft->size = atomic_load(&d->budget);
        return BM_OK;
    }
    const int nr = atomic_fetch_add(&d->ops, 1) + 1;
    if (nr == atomic_load(&d->fail_op_nr)) {
        atomic_store(&d->refused, true);
        return BM_ERR_IO;
    }
    const bool track = strstr(ft->path, "/track-") != NULL;
    if (ft->op == BM_FS_OP_SYNC && track) {
        const unsigned us = atomic_load(&d->sync_sleep_us);
        if (us) bm_sleep_ns((uint64_t)us * 1000u);
        if (take_one(&d->fail_syncs)) {
            atomic_store(&d->refused, true);
            return BM_ERR_IO;
        }
        return BM_OK;
    }
    if (ft->op != BM_FS_OP_WRITE || !track) return BM_OK;
    if (ft->offset == 0) {                           /* a header */
        if (take_one(&d->fail_headers)) {
            atomic_store(&d->refused, true);
            return BM_ERR_IO;
        }
        return BM_OK;
    }

    /* Audio. */
    while (atomic_load(&d->gate_closed)) {
        atomic_store(&d->at_gate, true);
        bm_sleep_ns(100 * 1000);
    }
    atomic_store(&d->at_gate, false);
    if (d->only[0] == '\0' || strstr(ft->path, d->only)) {
        const int n = atomic_fetch_add(&d->audio_writes, 1) + 1;
        if (n == atomic_load(&d->fail_write_nr)) {
            atomic_store(&d->refused, true);
            ft->size /= 3;                           /* a torn write */
            return atomic_load(&d->fail_error);
        }
    }
    if (atomic_load(&d->limited)) {
        const uint64_t b = atomic_load(&d->budget);
        if (ft->size > b) {
            ft->size = b;                            /* what still fits */
            atomic_store(&d->budget, 0);
            atomic_store(&d->refused, true);
            return BM_ERR_NO_SPACE;
        }
        atomic_store(&d->budget, b - ft->size);
    }
    return BM_OK;
}

static void disk_reset(void)
{
    bm_fs_set_fault_hook(NULL, NULL);
    memset(&g_disk, 0, sizeof g_disk);
}

static void disk_install(void)
{
    bm_fs_set_fault_hook(disk_cb, &g_disk);
}

/* ---- tests ---------------------------------------------------------------- */

BM_TEST(take_layout_and_content)
{
    /* mono, stereo, mono (no input), mono, stereo */
    fix f;
    BM_REQUIRE(fix_open(&f, 5, 0x12, 24, 0, 0));
    bm_strlcpy(f.spec.tracks[0].name, "Kick", BM_NAME_LEN);
    bm_strlcpy(f.spec.tracks[1].name, "Over\"heads\\ \xc3\xa9\x01", BM_NAME_LEN);
    bm_strlcpy(f.spec.tracks[2].name, "bad \xff utf8 \xc3", BM_NAME_LEN);

    const bm_sample_t *none[1] = { NULL };
    BM_CHECK(!bm_recorder_rt_write(f.r, 0, BLOCK, none, 0));        /* no take: refused */
    BM_CHECK_EQ_I(bm_recorder_stop(f.r, 0), BM_ERR_STATE);
    bm_recorder_stats st;
    bm_recorder_get_stats(f.r, &st);
    BM_CHECK(!st.active && st.dropped_blocks == 0 && st.seconds_left < 0);

    BM_REQUIRE(bm_recorder_start(f.r, &f.spec) == BM_OK);
    BM_CHECK_EQ_I(bm_recorder_start(f.r, &f.spec), BM_ERR_STATE);

    /* Announced before any audio: marker, take.json, every file with its
     * header (SESSION_FORMAT.md 2). */
    BM_CHECK(exists(f.spec.dir, "RECORDING"));
    BM_CHECK(exists(f.spec.dir, "take.json"));
    BM_CHECK_EQ_I(entries_in(f.spec.dir), 7);
    for (uint32_t t = 0; t < 5; t++) {
        char path[BM_PATH_LEN];
        track_path(path, sizeof path, f.spec.dir, f.spec.tracks[t].track_id);
        bm_fs_info info;
        BM_CHECK_EQ_I(bm_fs_stat(path, &info), BM_OK);
        BM_CHECK_EQ_U(info.size, 128);
        bm_wav_ident id;
        bm_wav_format fmt;
        uint64_t frames = 99;
        BM_CHECK_EQ_I(bm_rf64_probe(path, &fmt, &id, &frames), BM_OK);
        BM_CHECK(frames == 0 && id.track_id == f.spec.tracks[t].track_id &&
                 fmt.channels == f.spec.tracks[t].channels && fmt.bit_depth == 24 &&
                 fmt.sample_rate == RATE && id.start_unix_ms == f.spec.start_unix_ms &&
                 memcmp(id.take_uuid, f.spec.take_uuid, 16) == 0);
    }
    {
        char path[BM_PATH_LEN];
        size_t len = 0;
        bm_path_join(path, sizeof path, f.spec.dir, "RECORDING");
        uint8_t *text = slurp(path, &len);
        BM_REQUIRE(text != NULL);
        BM_CHECK_STR((const char *)text, "breadmix recording\n"
                                         "uuid=6f767d848b9299a0a7aeb5bcc3cad1d8\n"
                                         "started_ms=1796259301000\n");
        free(text);

        char want[1024];
        snprintf(want, sizeof want,
                 "{\n"
                 "  \"format\": 1,\n"
                 "  \"app\": \"breadmix " BM_VERSION_STRING "\",\n"
                 "  \"take\": %u,\n"
                 "  \"uuid\": \"6f767d848b9299a0a7aeb5bcc3cad1d8\",\n"
                 "  \"start_ms\": 1796259301000,\n"
                 "  \"sample_rate\": 48000,\n"
                 "  \"bit_depth\": 24,\n"
                 "  \"tracks\": [\n"
                 "    {\"id\": 3, \"name\": \"Kick\", \"channels\": 1, \"file\": \"track-0003.wav\"},\n"
                 "    {\"id\": 5, \"name\": \"Over\\\"heads\\\\ \xc3\xa9\\u0001\", \"channels\": 2, \"file\": \"track-0005.wav\"},\n"
                 "    {\"id\": 7, \"name\": \"bad \\ufffd utf8 \\ufffd\", \"channels\": 1, \"file\": \"track-0007.wav\"},\n"
                 "    {\"id\": 9, \"name\": \"Track 3\", \"channels\": 1, \"file\": \"track-0009.wav\"},\n"
                 "    {\"id\": 11, \"name\": \"Track 4\", \"channels\": 2, \"file\": \"track-0011.wav\"}\n"
                 "  ]\n"
                 "}\n",
                 g_take_no);
        bm_path_join(path, sizeof path, f.spec.dir, "take.json");
        text = slurp(path, &len);
        BM_REQUIRE(text != NULL);
        BM_CHECK_STR((const char *)text, want);
        free(text);
    }

    /* Take channels: 0 | 1,2 | 3 | 4 | 5,6.  Channel 3 has no input. */
    const uint32_t nblocks = 3000;
    for (uint32_t i = 0; i < nblocks; i++) {
        if ((i & 63) == 0) {
            bm_recorder_get_stats(f.r, &st);
            while (st.ring_fill > 0.5f) {
                bm_sleep_ns(200 * 1000);
                bm_recorder_get_stats(f.r, &st);
            }
        }
        BM_CHECK(fix_block(&f, 1u << 3));
    }
    bm_recorder_get_stats(f.r, &st);
    BM_CHECK(st.active && st.error == BM_OK && st.disk_known && st.seconds_left > 0);
    BM_CHECK(exists(f.spec.dir, "RECORDING"));

    const uint64_t frames = (uint64_t)nblocks * BLOCK;
    BM_CHECK_EQ_I(bm_recorder_stop(f.r, frames), BM_OK);
    BM_CHECK(!exists(f.spec.dir, "RECORDING"));
    BM_CHECK(!exists(f.spec.dir, "RECOVERED"));
    BM_CHECK_EQ_I(entries_in(f.spec.dir), 6);

    bm_recorder_get_stats(f.r, &st);
    BM_CHECK(!st.active);
    BM_CHECK_EQ_U(st.frames_written, frames);
    BM_CHECK_EQ_U(st.bytes_written, frames * 7 * 3);
    BM_CHECK_EQ_U(st.dropped_blocks, 0);
    BM_CHECK_EQ_U(st.dropped_frames, 0);
    BM_CHECK_EQ_U(st.silence_frames, 0);
    BM_CHECK_EQ_I(st.error, BM_OK);
    BM_CHECK(st.ring_fill == 0.0f && st.ring_fill_peak > 0.0f);

    /* The track without input is silence from end to end; the others are
     * the counter signal. */
    const frame_span all = { 0, frames };
    uint32_t ch = 0;
    for (uint32_t t = 0; t < 5; t++) {
        char path[BM_PATH_LEN], msg[256];
        track_path(path, sizeof path, f.spec.dir, f.spec.tracks[t].track_id);
        track_expect x = { f.spec.tracks[t].channels, { ch, ch + 1 }, 0, frames,
                           t == 2 ? &all : NULL, t == 2 ? 1 : 0 };
        BM_CHECK_EQ_U(verify_counter_track(path, &x, msg, sizeof msg), 0);
        BM_CHECK_STR(msg, "");
        wavchk c;
        BM_REQUIRE(wavchk_open(&c, path));
        BM_CHECK(c.has_bmix && c.bmix_version == 1 && c.track_id == f.spec.tracks[t].track_id &&
                 c.start_ms == f.spec.start_unix_ms && c.rate == RATE && !c.rf64 &&
                 memcmp(c.uuid, f.spec.take_uuid, 16) == 0);
        wavchk_close(&c);
        ch += f.spec.tracks[t].channels;
    }

    /* What the session module (phase d) makes of the take: its JSON parser
     * reads take.json, escapes and all, and it takes the length from the
     * first track file through bm_rf64_open. */
    {
        static bm_take_entry takes[64];
        const int n = bm_session_list_takes(g_root, takes, 64);
        BM_CHECK(n >= 1 && n <= 64);
        bool found = false;
        for (int i = 0; i < n && i < 64; i++) {
            if (takes[i].number != g_take_no) continue;
            found = true;
            BM_CHECK_EQ_U(takes[i].length, frames);
            BM_CHECK_EQ_U(takes[i].sample_rate, RATE);
            BM_CHECK_EQ_U(takes[i].n_tracks, 5);
            BM_CHECK_EQ_I(takes[i].start_unix_ms, f.spec.start_unix_ms);
            BM_CHECK(!takes[i].recording && !takes[i].recovered);
        }
        BM_CHECK(found);
    }

    /* The verification itself: one flipped bit in 2.3 million samples, and
     * a file one frame short, must both be noticed. */
    {
        char path[BM_PATH_LEN], msg[256];
        track_path(path, sizeof path, f.spec.dir, 5);
        track_expect x = { 2, { 1, 2 }, 0, frames, NULL, 0 };
        bm_file *fh = NULL;
        BM_REQUIRE(bm_file_open(&fh, path, BM_FILE_READ | BM_FILE_WRITE) == BM_OK);
        uint8_t b = 0;
        const uint64_t at = 128 + 400000ull * 6 + 4;
        BM_CHECK_EQ_I(bm_file_pread(fh, &b, 1, at), 1);
        b ^= 0x10;
        BM_CHECK_EQ_I(bm_file_pwrite(fh, &b, 1, at), BM_OK);
        BM_CHECK_EQ_U(verify_counter_track(path, &x, msg, sizeof msg), 1);
        BM_CHECK(strstr(msg, "first wrong frame 400000") != NULL);
        b ^= 0x10;
        BM_CHECK_EQ_I(bm_file_pwrite(fh, &b, 1, at), BM_OK);
        bm_file_close(fh);
        BM_CHECK_EQ_U(verify_counter_track(path, &x, msg, sizeof msg), 0);
        x.frames = frames + 1;
        BM_CHECK_EQ_U(verify_counter_track(path, &x, msg, sizeof msg), UINT64_MAX);
        x.frames = frames;
        x.in_ch[1] = 3;                                  /* the wrong channel's signal */
        BM_CHECK_EQ_U(verify_counter_track(path, &x, msg, sizeof msg), frames);
    }

    /* The same directory again: never. */
    BM_CHECK_EQ_I(bm_recorder_start(f.r, &f.spec), BM_ERR_EXISTS);
    fix_close(&f);
}

/* The files end where the engine says the take ends, whatever arrived:
 * shorter (cut), longer (silence), in the middle of a block, or nothing. */
BM_TEST(stop_is_sample_accurate)
{
    static const struct {
        uint32_t blocks;
        uint64_t take_frames;
    } cases[] = {
        { 100, 100 * BLOCK }, { 100, 100 * BLOCK - 1 }, { 100, 99 * BLOCK + 1 },
        { 100, 37 },          { 100, 0 },               { 100, 100 * BLOCK + 1 },
        { 100, 103 * BLOCK }, { 0, 0 },                 { 0, 1000 },
        { 3, 5000001 },       /* odd length, mono 24-bit: pad byte; long tail: a hole */
    };
    for (size_t k = 0; k < BM_ARRAY_LEN(cases); k++) {
        fix f;
        BM_REQUIRE(fix_open(&f, 3, 0x2, 24, 0, 0));
        BM_REQUIRE(bm_recorder_start(f.r, &f.spec) == BM_OK);
        fix_feed(&f, cases[k].blocks);
        const uint64_t fed = (uint64_t)cases[k].blocks * BLOCK, len = cases[k].take_frames;
        BM_CHECK_EQ_I(bm_recorder_stop(f.r, len), BM_OK);

        bm_recorder_stats st;
        bm_recorder_get_stats(f.r, &st);
        BM_CHECK_EQ_U(st.frames_written, len);
        BM_CHECK_EQ_U(st.silence_frames, len > fed ? len - fed : 0);
        BM_CHECK(!exists(f.spec.dir, "RECORDING"));

        const frame_span tail = { fed, len > fed ? len - fed : 0 };
        BM_CHECK_EQ_U(fix_verify(&f, len, &tail, 1), 0);
        fix_close(&f);
    }
}

BM_TEST(sixteen_bit_take)
{
    fix f;
    BM_REQUIRE(fix_open(&f, 2, 0x2, 16, 0, 0));
    BM_REQUIRE(bm_recorder_start(f.r, &f.spec) == BM_OK);
    fix_feed(&f, 400);
    const uint64_t frames = 400 * BLOCK;
    BM_CHECK_EQ_I(bm_recorder_stop(f.r, frames), BM_OK);

    /* 24-bit counter values rounded to 16 bits, half to even, clipped:
     * worked out here in integers. */
    uint32_t ch = 0, wrong = 0;
    for (uint32_t t = 0; t < 2; t++) {
        char path[BM_PATH_LEN];
        track_path(path, sizeof path, f.spec.dir, f.spec.tracks[t].track_id);
        wavchk c;
        BM_REQUIRE(wavchk_open(&c, path));
        BM_CHECK(c.bits == 16 && c.frames == frames && c.channels == f.spec.tracks[t].channels);
        static uint8_t raw[BLOCK * 4];
        for (uint64_t pos = 0; pos < frames; pos += BLOCK) {
            if (!wavchk_read_raw(&c, pos, raw, BLOCK)) { wrong++; break; }
            for (uint32_t i = 0; i < BLOCK; i++)
                for (uint32_t k = 0; k < c.channels; k++) {
                    const int32_t v = counter_s24(ch + k, pos + i);
                    int32_t q = (v - (((v % 256) + 256) % 256)) / 256;     /* floor(v / 256) */
                    const int32_t rem = v - q * 256;
                    if (rem > 128 || (rem == 128 && (q & 1))) q++;
                    if (q > 32767) q = 32767;
                    if (wavchk_sample(&c, raw + (size_t)i * c.block_align, k) != q) wrong++;
                }
        }
        wavchk_close(&c);
        ch += f.spec.tracks[t].channels;
    }
    BM_CHECK_EQ_U(wrong, 0);
    fix_close(&f);
}

BM_TEST(start_refuses_bad_specs)
{
    fix f;
    BM_REQUIRE(fix_open(&f, 4, 0, 24, 0, 0));
    bm_take_spec s = f.spec;

    #define REFUSED(stmt, err)                                              \
        do {                                                                \
            s = f.spec;                                                     \
            stmt;                                                           \
            BM_CHECK_EQ_I(bm_recorder_start(f.r, &s), err);                 \
            BM_CHECK_EQ_I(bm_fs_stat(f.spec.dir, NULL), BM_ERR_NOT_FOUND);  \
        } while (0)
    REFUSED(s.n_tracks = 0, BM_ERR_INVALID);
    REFUSED(s.n_tracks = BM_MAX_TRACKS + 1, BM_ERR_INVALID);
    REFUSED(s.bit_depth = 32, BM_ERR_INVALID);
    REFUSED(s.bit_depth = 8, BM_ERR_INVALID);
    REFUSED(s.sample_rate = 0, BM_ERR_INVALID);
    REFUSED(s.tracks[1].channels = 0, BM_ERR_INVALID);
    REFUSED(s.tracks[1].channels = 3, BM_ERR_INVALID);
    REFUSED(s.tracks[3].track_id = s.tracks[0].track_id, BM_ERR_INVALID);   /* one file twice */
    REFUSED(s.tracks[0].channels = 2, BM_ERR_INVALID);    /* 5 channels, recorder made for 4 */
    REFUSED(s.dir[0] = '\0', BM_ERR_INVALID);
    #undef REFUSED
    BM_CHECK_EQ_I(bm_recorder_start(f.r, NULL), BM_ERR_INVALID);

    /* Track ids above 9999 use more digits. */
    f.spec.tracks[3].track_id = 123456;
    BM_REQUIRE(bm_recorder_start(f.r, &f.spec) == BM_OK);
    BM_CHECK(exists(f.spec.dir, "track-123456.wav"));
    BM_CHECK_EQ_I(bm_recorder_stop(f.r, 0), BM_OK);

    /* Destroying a recorder with an open take closes the take properly, at
     * the audio that arrived. */
    make_spec(&f.spec, 4, 0, 24);
    BM_REQUIRE(bm_recorder_start(f.r, &f.spec) == BM_OK);
    fix_feed(&f, 50);
    bm_take_spec kept = f.spec;
    bm_recorder_destroy(f.r);
    f.r = NULL;
    f.spec = kept;
    BM_CHECK(!exists(f.spec.dir, "RECORDING"));
    BM_CHECK_EQ_U(fix_verify(&f, 50 * BLOCK, NULL, 0), 0);
    fix_close(&f);
}

/*
 * Overload, part 1: the disk stalls in every sync, far longer than the ring
 * can cover, while blocks keep coming.  Whatever the timing was, the result
 * must be exact: refused blocks are silence of exactly their length at
 * exactly their place in EVERY file, everything else is the signal, and all
 * counters agree.
 */
BM_TEST(overload_gaps_are_silence_and_tracks_stay_aligned)
{
    disk_reset();
    atomic_store(&g_disk.sync_sleep_us, 60000);
    fix f;
    /* 6 channels in 4 files.  The ring holds 75 blocks; blocks arrive about
     * every half millisecond; every sync stalls the disk thread for 60 ms,
     * in which about 120 blocks arrive.  (Between two syncs the disk
     * thread empties the ring, so it is the single sync that must be too
     * long, not the round of four.) */
    BM_REQUIRE(fix_open(&f, 4, 0xA, 24, 400, 25));
    disk_install();
    BM_REQUIRE(bm_recorder_start(f.r, &f.spec) == BM_OK);

    const uint32_t nblocks = 3000;
    for (uint32_t i = 0; i < nblocks; i++) {
        fix_block(&f, 0);
        bm_sleep_ns(400 * 1000);
    }
    const uint64_t frames = (uint64_t)nblocks * BLOCK;
    bm_recorder_stats st;
    bm_recorder_get_stats(f.r, &st);
    BM_CHECK(st.ring_fill_peak > 0.8f);
    BM_CHECK_EQ_I(bm_recorder_stop(f.r, frames), BM_OK);
    disk_reset();

    bm_recorder_get_stats(f.r, &st);
    BM_CHECK(f.refused > 0);                       /* the test did overload it */
    BM_CHECK(f.refused < nblocks);                 /* and audio got through in between */
    BM_CHECK(f.n_gaps > 1);
    BM_CHECK_EQ_U(st.dropped_blocks, f.refused);
    BM_CHECK_EQ_U(st.dropped_frames, f.refused * BLOCK);
    BM_CHECK_EQ_U(st.silence_frames, f.refused * BLOCK);
    BM_CHECK_EQ_U(st.frames_written, frames);
    BM_CHECK_EQ_I(st.error, BM_OK);
    BM_CHECK_EQ_U(fix_verify(&f, frames, NULL, 0), 0);

    /* (How long one call took at most is printed, not asserted: on a busy
     * machine the scheduler can take the test thread away for longer than
     * the disk sleeps.  The next test has the hard assertion.) */
    printf("   overload: %llu of %u blocks refused in %zu gaps; longest rt_write %.1f us\n",
           (unsigned long long)f.refused, nblocks, f.n_gaps, (double)f.max_call_ns / 1000.0);
    fix_close(&f);
}

/*
 * Overload, part 2: the disk stops completely (the first audio write does
 * not return) while the audio thread offers thousands of blocks, then comes
 * back.  The audio thread must never be held, the blocks offered while the
 * ring was full must be silence, including the ones at the very end of the
 * take, which no later block reveals.
 */
BM_TEST(overload_disk_stalled_audio_thread_never_blocks)
{
    disk_reset();
    atomic_store(&g_disk.gate_closed, true);
    fix f;
    BM_REQUIRE(fix_open(&f, 8, 0, 24, 50, 5));
    disk_install();
    BM_REQUIRE(bm_recorder_start(f.r, &f.spec) == BM_OK);

    /* Until the disk thread is stuck in its first write and, after that, a
     * block is refused: from then on the ring is full and stays full. */
    uint32_t guard = 0;
    bool stuck_and_full = false;
    while (!stuck_and_full && guard++ < 400000) {
        const bool stuck = atomic_load(&g_disk.at_gate);
        const bool ok = fix_block(&f, 0);
        stuck_and_full = stuck && !ok;
        if (!stuck && (guard & 15) == 0) bm_sleep_ns(100 * 1000);
    }
    BM_REQUIRE(stuck_and_full);
    const uint64_t accepted_before = f.next_block - f.refused;

    /* The disk is dead.  5000 more blocks: all refused, all at once. */
    f.max_call_ns = 0;
    const uint64_t refused_before = f.refused;
    const uint64_t t0 = bm_time_ns();
    for (int i = 0; i < 5000; i++) fix_block(&f, 0);
    const uint64_t elapsed = bm_time_ns() - t0;
    BM_CHECK(atomic_load(&g_disk.at_gate));                    /* still stuck */
    BM_CHECK_EQ_U(f.refused - refused_before, 5000);
    /* The disk did not move for as long as this took, so a call that
     * waited for it would never have returned.  The bounds only leave room
     * for the scheduler. */
    BM_CHECK(f.max_call_ns < 100000000ull);
    BM_CHECK(elapsed < 2000000000ull);
    bm_recorder_stats st;
    bm_recorder_get_stats(f.r, &st);
    BM_CHECK_EQ_U(st.dropped_blocks, f.refused);
    BM_CHECK(st.ring_fill > 0.9f);
    printf("   stalled disk: 5000 blocks refused in %.2f ms, longest rt_write %.1f us\n",
           (double)elapsed / 1e6, (double)f.max_call_ns / 1000.0);

    /* The disk comes back; the take ends with its last blocks refused. */
    atomic_store(&g_disk.gate_closed, false);
    const uint64_t frames = f.next_block * BLOCK;
    BM_CHECK_EQ_I(bm_recorder_stop(f.r, frames), BM_OK);
    disk_reset();

    bm_recorder_get_stats(f.r, &st);
    BM_CHECK_EQ_U(st.dropped_blocks, f.refused);
    BM_CHECK_EQ_U(st.dropped_frames, f.refused * BLOCK);
    BM_CHECK_EQ_U(st.silence_frames, f.refused * BLOCK);
    BM_CHECK_EQ_U(st.frames_written, frames);
    BM_CHECK(f.gaps[f.n_gaps - 1].start + f.gaps[f.n_gaps - 1].len == frames);   /* a tail gap */
    BM_CHECK(accepted_before > 0);
    BM_CHECK_EQ_U(fix_verify(&f, frames, NULL, 0), 0);
    fix_close(&f);
}

/* Feeds until the recorder reports an error (or `max_blocks`).  Returns the
 * blocks offered. */
static uint32_t feed_until_error(fix *f, uint32_t max_blocks)
{
    bm_recorder_stats st;
    uint32_t i = 0;
    for (; i < max_blocks; i++) {
        bm_recorder_get_stats(f->r, &st);
        if (st.error != BM_OK) break;
        while (st.ring_fill > 0.5f && st.error == BM_OK) {
            bm_sleep_ns(200 * 1000);
            bm_recorder_get_stats(f->r, &st);
        }
        /* A recorder that stops refuses blocks from then on, but reports the
         * error only after it has closed the files, which takes as long as the
         * disk likes: do not use up `max_blocks` in that time. */
        if (!fix_block(f, 0)) bm_sleep_ns(200 * 1000);
    }
    /* Whatever is still on its way through the disk thread. */
    for (int w = 0; w < 5000; w++) {
        bm_recorder_get_stats(f->r, &st);
        if (st.error != BM_OK || st.ring_fill == 0.0f) break;
        bm_sleep_ns(1000 * 1000);
    }
    return i;
}

/* After an error stop: the take is finished, valid, equal in length and
 * exact as far as it goes.  Returns that length. */
static uint64_t check_stopped_take(fix *f, int want_error, bool want_marker_gone)
{
    bm_recorder_stats st;
    bm_recorder_get_stats(f->r, &st);
    BM_CHECK_EQ_I(st.error, want_error);
    BM_CHECK(st.active);                              /* until the control side stops it */

    /* From now on blocks are refused at once, and say so. */
    const uint64_t refused_before = f->refused;
    for (int i = 0; i < 10; i++) BM_CHECK(!fix_block(f, 0));
    BM_CHECK_EQ_U(f->refused - refused_before, 10);

    const uint64_t len = st.frames_written;
    BM_CHECK_EQ_I(bm_recorder_stop(f->r, f->next_block * BLOCK), want_error);
    bm_recorder_get_stats(f->r, &st);
    BM_CHECK(!st.active);
    BM_CHECK_EQ_U(st.frames_written, len);
    BM_CHECK_EQ_I(st.error, want_error);
    BM_CHECK_EQ_I(exists(f->spec.dir, "RECORDING"), !want_marker_gone);
    return len;
}

/* The disk runs low: the take is stopped while there is still room, with
 * everything that was received on disk, before any write has failed. */
BM_TEST(disk_nearly_full_stops_the_take_cleanly)
{
    disk_reset();
    atomic_store(&g_disk.limited, true);
    atomic_store(&g_disk.report_budget, true);
    atomic_store(&g_disk.budget, 24u << 20);            /* a 24 MiB disk */
    fix f;
    BM_REQUIRE(fix_open(&f, 4, 0x1, 24, 0, 0));         /* 5 channels: 15 bytes a frame */
    bm_recorder_set_disk_reserve(f.r, 6u << 20);
    disk_install();
    BM_REQUIRE(bm_recorder_start(f.r, &f.spec) == BM_OK);

    bm_recorder_stats st;
    bm_recorder_get_stats(f.r, &st);
    BM_CHECK(st.disk_known);
    BM_CHECK_EQ_U(st.disk_free_bytes, 24u << 20);
    BM_CHECK_NEAR(st.seconds_left, (double)(18u << 20) / (15.0 * RATE), 1e-6);

    const uint32_t offered = feed_until_error(&f, 2000000);
    BM_CHECK(offered < 2000000);
    const uint64_t len = check_stopped_take(&f, BM_ERR_NO_SPACE, true);
    const bool disk_refused = atomic_load(&g_disk.refused);
    const uint64_t left = atomic_load(&g_disk.budget);
    disk_reset();

    BM_CHECK(!disk_refused);                 /* stopped BEFORE the disk was full */
    BM_CHECK(len > 0);
    BM_CHECK(len * 15 <= (24u << 20));
    BM_CHECK_EQ_U(left, (24u << 20) - len * 15);
    BM_CHECK(left <= (6u << 20));            /* it did use the disk down to the reserve */
    BM_CHECK(left >= (2u << 20));            /* and kept clear of the edge */
    BM_CHECK_EQ_U(fix_verify(&f, len, NULL, 0), 0);
    BM_CHECK_EQ_U(f.n_gaps, 1);              /* only the blocks offered after the stop */
    printf("   nearly full: stopped at frame %llu with %.1f MiB of 24 left, reserve 6\n",
           (unsigned long long)len, (double)left / 1048576.0);

    /* A new take on that disk is refused before anything is created. */
    disk_reset();
    atomic_store(&g_disk.report_budget, true);
    atomic_store(&g_disk.budget, 5u << 20);
    disk_install();
    make_spec(&f.spec, 4, 0x1, 24);
    BM_CHECK_EQ_I(bm_recorder_start(f.r, &f.spec), BM_ERR_NO_SPACE);
    BM_CHECK_EQ_I(bm_fs_stat(f.spec.dir, NULL), BM_ERR_NOT_FOUND);
    disk_reset();
    fix_close(&f);
}

/* The disk is full although it claimed to have room (a quota, another
 * program): a write fails half way with ENOSPC. */
BM_TEST(disk_full_enospc_leaves_a_valid_take)
{
    disk_reset();
    atomic_store(&g_disk.limited, true);
    atomic_store(&g_disk.budget, (9u << 20) + 12345);
    fix f;
    BM_REQUIRE(fix_open(&f, 6, 0x4, 24, 0, 0));
    bm_recorder_set_disk_reserve(f.r, 1);               /* the watch sees nothing coming */
    disk_install();
    BM_REQUIRE(bm_recorder_start(f.r, &f.spec) == BM_OK);
    feed_until_error(&f, 2000000);
    const uint64_t len = check_stopped_take(&f, BM_ERR_NO_SPACE, true);
    BM_CHECK(atomic_load(&g_disk.refused));
    disk_reset();

    BM_CHECK(len > 0);
    BM_CHECK_EQ_U(fix_verify(&f, len, NULL, 0), 0);     /* all six files, equal, exact */
    fix_close(&f);
}

/* An I/O error on one file in the middle of a take, as a torn write. */
BM_TEST(write_error_eio_leaves_a_valid_take)
{
    for (int variant = 0; variant < 3; variant++) {
        disk_reset();
        fix f;
        BM_REQUIRE(fix_open(&f, 5, 0x3, 24, 0, variant == 2 ? 5 : 0));
        if (variant == 0) {
            /* the third audio write to track 9 */
            bm_strlcpy(g_disk.only, "track-0009", sizeof g_disk.only);
            atomic_store(&g_disk.fail_write_nr, 3);
            atomic_store(&g_disk.fail_error, BM_ERR_IO);
        } else if (variant == 1) {
            /* the very first audio write of the take */
            atomic_store(&g_disk.fail_write_nr, 1);
            atomic_store(&g_disk.fail_error, BM_ERR_IO);
        }
        disk_install();
        BM_REQUIRE(bm_recorder_start(f.r, &f.spec) == BM_OK);
        if (variant == 2) {
            /* a sync fails at some flush, once */
            fix_feed(&f, 200);
            atomic_store(&g_disk.fail_syncs, 1);
        }
        feed_until_error(&f, variant == 2 ? 200000 : 2000000);
        const uint64_t len = check_stopped_take(&f, BM_ERR_IO, true);
        BM_CHECK(atomic_load(&g_disk.refused));
        disk_reset();

        if (variant == 0) BM_CHECK(len > 0);          /* two writes of that file went through */
        if (variant == 1) BM_CHECK_EQ_U(len, 0);
        BM_CHECK_EQ_U(fix_verify(&f, len, NULL, 0), 0);
        fix_close(&f);
    }
}

/* The disk fails so badly that the files cannot even be closed properly:
 * the marker stays, stop reports it, and the recovery pass finishes the job
 * when the disk works again. */
BM_TEST(failed_close_keeps_the_marker_for_recovery)
{
    disk_reset();
    fix f;
    BM_REQUIRE(fix_open(&f, 3, 0, 24, 0, 5));
    disk_install();
    BM_REQUIRE(bm_recorder_start(f.r, &f.spec) == BM_OK);
    fix_feed(&f, 300);
    atomic_store(&g_disk.fail_headers, -1);              /* from now on, every header */
    feed_until_error(&f, 200000);
    const uint64_t len = check_stopped_take(&f, BM_ERR_IO, false);
    disk_reset();

    BM_CHECK(exists(f.spec.dir, "RECORDING"));
    bm_recover_report rep;
    BM_CHECK_EQ_I(bm_recover_take(f.spec.dir, &rep), BM_OK);
    BM_CHECK_EQ_U(rep.takes_repaired, 1);
    BM_CHECK_EQ_U(rep.files_repaired, 3);
    BM_CHECK_EQ_U(rep.frames_kept, len);
    BM_CHECK(!exists(f.spec.dir, "RECORDING") && exists(f.spec.dir, "RECOVERED"));
    BM_CHECK_EQ_U(fix_verify(&f, rep.frames_kept, NULL, 0), 0);
    fix_close(&f);
}

/* Any single failure while a take is being created: start reports it and
 * leaves nothing behind; the next attempt works. */
BM_TEST(failed_start_leaves_nothing_behind)
{
    fix f;
    BM_REQUIRE(fix_open(&f, 4, 0x5, 24, 0, 0));

    /* How many disk operations does a start make? */
    disk_reset();
    disk_install();
    make_spec(&f.spec, 4, 0x5, 24);
    BM_REQUIRE(bm_recorder_start(f.r, &f.spec) == BM_OK);
    const int ops = atomic_load(&g_disk.ops);
    BM_CHECK_EQ_I(bm_recorder_stop(f.r, 0), BM_OK);
    disk_reset();
    BM_CHECK(ops > 15);

    int failed = 0;
    for (int k = 1; k <= ops; k++) {
        disk_reset();
        atomic_store(&g_disk.fail_op_nr, k);
        disk_install();
        make_spec(&f.spec, 4, 0x5, 24);
        const int rc = bm_recorder_start(f.r, &f.spec);
        disk_reset();
        if (rc == BM_OK) {
            /* (the op count can differ by one or two: the takes/ directory
             * exists from the second start on) */
            BM_CHECK_EQ_I(bm_recorder_stop(f.r, 0), BM_OK);
            continue;
        }
        failed++;
        BM_CHECK_EQ_I(rc, BM_ERR_IO);
        BM_CHECK_EQ_I(bm_fs_stat(f.spec.dir, NULL), BM_ERR_NOT_FOUND);
        bm_recorder_stats st;
        bm_recorder_get_stats(f.r, &st);
        BM_CHECK(!st.active);
    }
    BM_CHECK(failed >= ops - 2);

    make_spec(&f.spec, 4, 0x5, 24);
    BM_REQUIRE(bm_recorder_start(f.r, &f.spec) == BM_OK);
    fix_feed(&f, 20);
    BM_CHECK_EQ_I(bm_recorder_stop(f.r, 20 * BLOCK), BM_OK);
    BM_CHECK_EQ_U(fix_verify(&f, 20 * BLOCK, NULL, 0), 0);
    fix_close(&f);
}

BM_TEST(time_left_for_a_take)
{
    disk_reset();
    atomic_store(&g_disk.report_budget, true);
    atomic_store(&g_disk.budget, 10ull << 30);           /* 10 GiB free */
    disk_install();

    /* 16 mono tracks, 24 bits, 48 kHz: 2 304 000 bytes a second. */
    const uint64_t reserve = bm_recorder_default_reserve(48000, 24, 16);
    BM_CHECK_EQ_U(reserve, (64ull << 20) + 10ull * 2304000);
    uint64_t free_bytes = 0;
    double seconds = 0;
    char dir[BM_PATH_LEN];
    bm_path_join(dir, sizeof dir, g_root, "takes/not/there/yet");
    BM_CHECK_EQ_I(bm_recorder_time_left(dir, 48000, 24, 16, &free_bytes, &seconds), BM_OK);
    BM_CHECK_EQ_U(free_bytes, 10ull << 30);
    BM_CHECK_NEAR(seconds, (double)((10ull << 30) - reserve) / 2304000.0, 1e-6);
    BM_CHECK_EQ_I(bm_recorder_time_left(g_root, 48000, 24, 0, NULL, &seconds), BM_OK);
    BM_CHECK(seconds < 0);                               /* nothing armed */
    atomic_store(&g_disk.budget, 1000);
    BM_CHECK_EQ_I(bm_recorder_time_left(g_root, 48000, 24, 16, NULL, &seconds), BM_OK);
    BM_CHECK(seconds == 0.0);
    disk_reset();
}

/*
 * Through the real engine, dummy backend in fast mode: two takes on one
 * stream.  The second starts at an engine frame that is not 0, so the test
 * also shows that every file starts on the frame at which the engine
 * switched to recording and ends on the frame at which it stopped.
 */
BM_TEST(engine_fast_mode_takes_are_sample_exact)
{
    rec_engine x;
    /* 16 tracks, four of them stereo: 20 channels. */
    BM_REQUIRE(rec_engine_open(&x, 16, 0x8888, BM_DUMMY_PACE_FAST, 0, 0, 100));
    BM_REQUIRE(x.backend->vt->start(x.backend) == BM_OK);

    const uint64_t want[2] = { 30ull * RATE, 7ull * RATE + 12345 };
    for (int take = 0; take < 2; take++) {
        char dir[BM_PATH_LEN];
        take_path(dir, sizeof dir, g_root, ++g_take_no);
        bm_take_spec spec;
        rec_engine_spec(&x, &spec, dir, 24);
        BM_REQUIRE(bm_recorder_start(x.rec, &spec) == BM_OK);
        BM_REQUIRE(rec_engine_transport(&x, BM_CTL_TRANSPORT_RECORD));

        bm_ctl_msg ev;
        BM_REQUIRE(rec_engine_wait_transport(&x, BM_TRANSPORT_RECORDING, &ev, 20000));
        const uint64_t frame0 = ev.frame;                /* engine frame of take frame 0 */
        BM_CHECK_EQ_U(ev.data.u64, 0);
        if (take == 1) BM_CHECK(frame0 > want[0]);

        bm_engine_stats es;
        do {
            bm_sleep_ns(500 * 1000);
            bm_engine_get_stats(x.engine, &es);
        } while (es.frames < frame0 + want[take]);
        BM_REQUIRE(rec_engine_transport(&x, BM_CTL_TRANSPORT_STOP));
        BM_REQUIRE(rec_engine_wait_transport(&x, BM_TRANSPORT_STOPPED, &ev, 20000));
        const uint64_t frames = ev.data.u64;             /* what the engine counted */
        BM_CHECK(frames >= want[take] && frames % BLOCK == 0);
        BM_CHECK_EQ_U(ev.frame, frame0 + frames);

        BM_CHECK_EQ_I(bm_recorder_stop(x.rec, frames), BM_OK);
        bm_recorder_stats st;
        bm_recorder_get_stats(x.rec, &st);
        bm_engine_get_stats(x.engine, &es);
        BM_CHECK_EQ_U(st.frames_written, frames);
        BM_CHECK_EQ_U(st.bytes_written, frames * 20 * 3);
        BM_CHECK_EQ_U(st.dropped_blocks, 0);
        BM_CHECK_EQ_U(es.rec_dropped_blocks, 0);
        BM_CHECK_EQ_I(st.error, BM_OK);
        BM_CHECK(!exists(dir, "RECORDING"));
        BM_CHECK_EQ_U(rec_engine_verify(&x, dir, frame0, frames), 0);
    }
    x.backend->vt->stop(x.backend);
    rec_engine_close(&x);
}

/*
 * The two full-disk cases again, on a REAL small file system: no fault
 * hook, the errors come from the kernel.  Needs BM_TEST_SMALLFS to name an
 * empty directory on a file system of about 32 MiB; `make test-long` makes
 * one without root (a tmpfs in a user namespace).  Skipped otherwise.
 */
static const char *small_fs(void)
{
    const char *d = getenv("BM_TEST_SMALLFS");
    if (!d || !*d) {
        printf("   (real small file system: skipped, BM_TEST_SMALLFS not set; make test-long sets it)\n");
        return NULL;
    }
    return d;
}

BM_TEST(small_disk_real_low_space_stop)
{
    const char *d = small_fs();
    if (!d) return;
    disk_reset();
    uint64_t free0 = 0;
    BM_REQUIRE(bm_fs_free_bytes(d, &free0) == BM_OK);
    BM_REQUIRE(free0 > (16u << 20) && free0 < (256u << 20));
    g_take_root = d;
    fix f;
    BM_REQUIRE(fix_open(&f, 4, 0x1, 24, 0, 0));
    g_take_root = g_root;
    bm_recorder_set_disk_reserve(f.r, 8u << 20);
    BM_REQUIRE(bm_recorder_start(f.r, &f.spec) == BM_OK);
    feed_until_error(&f, 4000000);
    const uint64_t len = check_stopped_take(&f, BM_ERR_NO_SPACE, true);
    uint64_t free1 = 0;
    BM_CHECK_EQ_I(bm_fs_free_bytes(d, &free1), BM_OK);
    BM_CHECK(len > 0);
    BM_CHECK(free1 > (2u << 20));                        /* never got near the edge */
    BM_CHECK(free1 <= (8u << 20) + 65536);               /* and used what it could */
    BM_CHECK_EQ_U(fix_verify(&f, len, NULL, 0), 0);
    printf("   real %.0f MiB disk, reserve 8 MiB: take stopped at frame %llu with %.1f MiB free\n",
           (double)free0 / 1048576.0, (unsigned long long)len, (double)free1 / 1048576.0);
    bm_test_rmtree(f.spec.dir);
    fix_close(&f);
}

BM_TEST(small_disk_real_enospc)
{
    const char *d = small_fs();
    if (!d) return;
    disk_reset();
    uint64_t free0 = 0;
    BM_REQUIRE(bm_fs_free_bytes(d, &free0) == BM_OK);
    BM_REQUIRE(free0 > (16u << 20) && free0 < (256u << 20));
    g_take_root = d;
    fix f;
    BM_REQUIRE(fix_open(&f, 6, 0x4, 24, 0, 0));
    bm_recorder_set_disk_reserve(f.r, 1);                /* run straight into the wall */
    BM_REQUIRE(bm_recorder_start(f.r, &f.spec) == BM_OK);
    feed_until_error(&f, 4000000);
    const uint64_t len = check_stopped_take(&f, BM_ERR_NO_SPACE, true);
    BM_CHECK(len > 0);
    BM_CHECK(len * 21 <= free0);
    BM_CHECK_EQ_U(fix_verify(&f, len, NULL, 0), 0);
    uint64_t free1 = 0;
    BM_CHECK_EQ_I(bm_fs_free_bytes(d, &free1), BM_OK);
    printf("   real %.0f MiB disk, no reserve: ENOSPC, take valid at frame %llu, %.2f MiB free\n",
           (double)free0 / 1048576.0, (unsigned long long)len, (double)free1 / 1048576.0);

    /* On the disk that is now full a new take cannot be created, and its
     * half-made directory does not stay. */
    bm_take_spec full = f.spec;
    make_spec(&f.spec, 6, 0x4, 24);
    const int rc = bm_recorder_start(f.r, &f.spec);
    if (rc == BM_OK) {
        /* (the truncation after the error gave some blocks back) */
        feed_until_error(&f, 4000000);
        bm_recorder_stop(f.r, f.next_block * BLOCK);
        bm_test_rmtree(f.spec.dir);
    } else {
        BM_CHECK_EQ_I(rc, BM_ERR_NO_SPACE);
        BM_CHECK_EQ_I(bm_fs_stat(f.spec.dir, NULL), BM_ERR_NOT_FOUND);
    }
    g_take_root = g_root;
    bm_test_rmtree(full.dir);
    char takes[BM_PATH_LEN];
    if (bm_path_join(takes, sizeof takes, d, "takes")) bm_fs_remove(takes);
    fix_close(&f);
}

int main(int argc, char **argv)
{
    static const bm_test_case cases[] = {
        BM_CASE(take_layout_and_content),
        BM_CASE(stop_is_sample_accurate),
        BM_CASE(sixteen_bit_take),
        BM_CASE(start_refuses_bad_specs),
        BM_CASE(overload_gaps_are_silence_and_tracks_stay_aligned),
        BM_CASE(overload_disk_stalled_audio_thread_never_blocks),
        BM_CASE(disk_nearly_full_stops_the_take_cleanly),
        BM_CASE(disk_full_enospc_leaves_a_valid_take),
        BM_CASE(write_error_eio_leaves_a_valid_take),
        BM_CASE(failed_close_keeps_the_marker_for_recovery),
        BM_CASE(failed_start_leaves_nothing_behind),
        BM_CASE(time_left_for_a_take),
        BM_CASE(engine_fast_mode_takes_are_sample_exact),
        BM_CASE(small_disk_real_low_space_stop),
        BM_CASE(small_disk_real_enospc),
    };
    if (!bm_test_tmpdir(g_root, sizeof g_root, "recorder")) {
        fprintf(stderr, "cannot create a temporary directory\n");
        return 1;
    }
    /* The errors these tests provoke are reported through return values
     * and statistics, which is what is checked; keep the log quiet. */
    bm_log_set_level((bm_log_level)-1);
    int rc = bm_test_run("recorder", cases, BM_ARRAY_LEN(cases), argc, argv);
    disk_reset();

    bm_test_rmtree(g_root);
    if (bm_fs_stat(g_root, NULL) != BM_ERR_NOT_FOUND) {
        fprintf(stderr, "test output was not removed: %s\n", g_root);
        rc = 1;
    }
    return rc;
}
