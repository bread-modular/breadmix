/*
 * test_rf64.c - the WAV / RF64 writer, reader and repair (bm_rf64.h).
 *
 * Files are checked three ways: byte for byte against headers written out
 * by hand below, through the module's own reader, and through the
 * independent chunk-walking reader of test_recorder_util.h.  The file that
 * goes past 4 GiB is sparse (silence is written as a hole), so it takes
 * milliseconds and a few megabytes of real disk.
 */
#include "bm_test.h"
#include "bm_test_util.h"
#include "test_recorder_util.h"

#include "breadmix/bm_rf64.h"

static const uint8_t UUID[16] = { 0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
                                  0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f };
#define START_MS 1796259301000ll   /* 88 c6 65 39 a2 01 00 00 */

static bm_wav_ident ident_for(uint32_t track_id)
{
    bm_wav_ident id;
    id.track_id = track_id;
    memcpy(id.take_uuid, UUID, 16);
    id.start_unix_ms = START_MS;
    return id;
}

static char g_dir[BM_PATH_LEN];

static const char *tmp_file(const char *name)
{
    static char path[BM_PATH_LEN];
    bm_path_join(path, sizeof path, g_dir, name);
    bm_fs_remove(path);
    return path;
}

/* ---- headers, byte for byte ---------------------------------------------- */

/* Mono, 24 bits, 48 kHz, track 3, five frames: 15 audio bytes and a pad. */
static const uint8_t HEADER_MONO24_5[128] = {
    'R', 'I', 'F', 'F', 0x88, 0x00, 0x00, 0x00,          /* 120 + 15 + 1 */
    'W', 'A', 'V', 'E',
    'J', 'U', 'N', 'K', 28, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0,   0, 0, 0, 0, 0, 0, 0, 0,   0, 0, 0, 0, 0, 0, 0, 0,   0, 0, 0, 0,
    'f', 'm', 't', ' ', 16, 0, 0, 0,
    1, 0,                                                /* PCM */
    1, 0,                                                /* channels */
    0x80, 0xbb, 0x00, 0x00,                              /* 48000 */
    0x80, 0x32, 0x02, 0x00,                              /* 144000 bytes/s */
    3, 0,                                                /* block align */
    24, 0,
    'b', 'm', 'i', 'x', 40, 0, 0, 0,
    1, 0, 0, 0,                                          /* bmix version */
    3, 0, 0, 0,                                          /* track id */
    0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
    0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f,
    0x88, 0xc6, 0x65, 0x39, 0xa2, 0x01, 0x00, 0x00,      /* start, ms */
    0, 0, 0, 0,   0, 0, 0, 0,                            /* flags, reserved */
    'd', 'a', 't', 'a', 15, 0, 0, 0
};

BM_TEST(header_small_file_byte_exact)
{
    const char *path = tmp_file("small.wav");
    bm_wav_format fmt = { 48000, 1, 24 };
    bm_wav_ident id = ident_for(3);
    bm_rf64_writer *w = NULL;
    BM_REQUIRE(bm_rf64_create(&w, path, &fmt, &id) == BM_OK);

    /* Right after create: a complete, empty WAV file. */
    size_t len = 0;
    uint8_t *file = slurp(path, &len);
    BM_REQUIRE(file != NULL);
    BM_CHECK_EQ_U(len, 128);
    uint8_t empty[128];
    memcpy(empty, HEADER_MONO24_5, 128);
    empty[4] = 120;                    /* RIFF size with no audio */
    empty[124] = 0;
    BM_CHECK(memcmp(file, empty, 128) == 0);
    free(file);

    const bm_sample_t s[5] = { 0.0f, 1.0f / 8388608.0f, -1.0f / 8388608.0f, 0.5f, -1.0f };
    const bm_sample_t *chans[1] = { s };
    BM_CHECK_EQ_I(bm_rf64_write(w, chans, 5), BM_OK);
    BM_CHECK_EQ_U(bm_rf64_frames(w), 5);
    BM_CHECK_EQ_I(bm_rf64_close(w), BM_OK);

    file = slurp(path, &len);
    BM_REQUIRE(file != NULL);
    BM_CHECK_EQ_U(len, 128 + 15 + 1);
    BM_CHECK(memcmp(file, HEADER_MONO24_5, 128) == 0);
    static const uint8_t audio[16] = { 0x00, 0x00, 0x00,   0x01, 0x00, 0x00,   0xff, 0xff, 0xff,
                                       0x00, 0x00, 0x40,   0x00, 0x00, 0x80,   0x00 /* pad */ };
    BM_CHECK(memcmp(file + 128, audio, 16) == 0);
    free(file);

    wavchk c;
    BM_CHECK(wavchk_open(&c, path));
    BM_CHECK_STR(c.err, "");
    BM_CHECK_EQ_U(c.frames, 5);
    BM_CHECK_EQ_U(c.data_off, 128);
    BM_CHECK(c.has_bmix && c.track_id == 3 && c.start_ms == START_MS);
    BM_CHECK(memcmp(c.uuid, UUID, 16) == 0);
    wavchk_close(&c);
}

BM_TEST(header_stereo16_byte_exact)
{
    const char *path = tmp_file("st16.wav");
    bm_wav_format fmt = { 44100, 2, 16 };
    bm_wav_ident id = ident_for(12345);
    bm_rf64_writer *w = NULL;
    BM_REQUIRE(bm_rf64_create(&w, path, &fmt, &id) == BM_OK);
    const bm_sample_t l[3] = { 0.5f, -0.5f, 1.0f / 32768.0f };
    const bm_sample_t r[3] = { -1.0f, 1.0f, 0.0f };
    const bm_sample_t *chans[2] = { l, r };
    BM_CHECK_EQ_I(bm_rf64_write(w, chans, 3), BM_OK);
    BM_CHECK_EQ_I(bm_rf64_close(w), BM_OK);

    uint8_t want[128];
    memcpy(want, HEADER_MONO24_5, 128);
    want[4] = 120 + 12;                                   /* even: no pad */
    want[58] = 2;
    memcpy(want + 60, "\x44\xac\x00\x00", 4);             /* 44100 */
    memcpy(want + 64, "\x10\xb1\x02\x00", 4);             /* 176400 */
    want[68] = 4;
    want[70] = 16;
    memcpy(want + 84, "\x39\x30\x00\x00", 4);             /* 12345 */
    want[124] = 12;

    size_t len = 0;
    uint8_t *file = slurp(path, &len);
    BM_REQUIRE(file != NULL);
    BM_CHECK_EQ_U(len, 128 + 12);
    BM_CHECK(memcmp(file, want, 128) == 0);
    static const uint8_t audio[12] = { 0x00, 0x40, 0x00, 0x80,   0x00, 0xc0, 0xff, 0x7f,
                                       0x01, 0x00, 0x00, 0x00 };
    BM_CHECK(memcmp(file + 128, audio, 12) == 0);
    free(file);
}

BM_TEST(header_rf64_switch_at_4gib)
{
    bm_wav_format mono = { 48000, 1, 24 };
    bm_wav_ident id = ident_for(3);
    uint8_t h[128];

    /* The largest plain mono file: 1431655724 frames, RIFF size ...fffc. */
    bm_rf64_build_header(h, &mono, &id, 1431655724ull, false);
    BM_CHECK(memcmp(h, "RIFF\xfc\xff\xff\xffWAVEJUNK", 16) == 0);
    BM_CHECK(memcmp(h + 124, "\x84\xff\xff\xff", 4) == 0);
    for (int i = 20; i < 48; i++) BM_CHECK_EQ_U(h[i], 0);

    /* One frame more: the audio is odd, the pad byte makes the RIFF size
     * exactly 2^32, which no longer fits. */
    bm_rf64_build_header(h, &mono, &id, 1431655725ull, false);
    uint8_t want[128];
    memcpy(want, HEADER_MONO24_5, 128);
    memcpy(want, "RF64\xff\xff\xff\xff", 8);
    memcpy(want + 12, "ds64", 4);
    memcpy(want + 20, "\x00\x00\x00\x00\x01\x00\x00\x00", 8);   /* RIFF size 2^32 */
    memcpy(want + 28, "\x87\xff\xff\xff\x00\x00\x00\x00", 8);   /* data bytes */
    memcpy(want + 36, "\x2d\x55\x55\x55\x00\x00\x00\x00", 8);   /* frames */
    memcpy(want + 124, "\xff\xff\xff\xff", 4);
    BM_CHECK(memcmp(h, want, 128) == 0);

    /* Stereo 24: 715827862 frames is the last plain one. */
    bm_wav_format st = { 48000, 2, 24 };
    bm_rf64_build_header(h, &st, &id, 715827862ull, false);
    BM_CHECK(memcmp(h, "RIFF", 4) == 0);
    bm_rf64_build_header(h, &st, &id, 715827863ull, false);
    BM_CHECK(memcmp(h, "RF64", 4) == 0);
    BM_CHECK_EQ_U(wavchk_le64(h + 28), 715827863ull * 6);

    /* "It is never switched back": a small file that was RF64 stays RF64,
     * with true 64-bit sizes. */
    bm_rf64_build_header(h, &mono, &id, 5, true);
    BM_CHECK(memcmp(h, "RF64\xff\xff\xff\xff", 8) == 0);
    BM_CHECK(memcmp(h + 12, "ds64", 4) == 0);
    BM_CHECK_EQ_U(wavchk_le64(h + 20), 136);
    BM_CHECK_EQ_U(wavchk_le64(h + 28), 15);
    BM_CHECK_EQ_U(wavchk_le64(h + 36), 5);

    /* And the parser reads all of that back. */
    bm_wav_format f2;
    bm_wav_ident id2;
    uint64_t frames = 0;
    bool rf64 = false;
    BM_CHECK_EQ_I(bm_rf64_parse_header(want, &f2, &id2, &frames, &rf64), BM_OK);
    BM_CHECK(rf64 && frames == 1431655725ull && f2.channels == 1 && f2.bit_depth == 24 &&
             f2.sample_rate == 48000 && id2.track_id == 3 && id2.start_unix_ms == START_MS);
    BM_CHECK(memcmp(id2.take_uuid, UUID, 16) == 0);
}

BM_TEST(header_parser_refuses_what_is_not_ours)
{
    uint8_t h[128];
    #define REFUSED(stmt)                                               \
        do {                                                            \
            memcpy(h, HEADER_MONO24_5, 128);                            \
            stmt;                                                       \
            BM_CHECK_EQ_I(bm_rf64_parse_header(h, NULL, NULL, NULL, NULL), BM_ERR_FORMAT); \
        } while (0)

    memcpy(h, HEADER_MONO24_5, 128);
    BM_CHECK_EQ_I(bm_rf64_parse_header(h, NULL, NULL, NULL, NULL), BM_OK);
    REFUSED(h[0] = 'X');
    REFUSED(memcpy(h, "RF64", 4));            /* RF64 needs ds64, not JUNK */
    REFUSED(memcpy(h + 12, "ds64", 4));       /* and the other way round */
    REFUSED(h[8] = 'w');
    REFUSED(h[16] = 24);
    REFUSED(h[48] = 'F');
    REFUSED(h[56] = 3);                       /* float format tag */
    REFUSED(h[58] = 3);                       /* three channels */
    REFUSED(h[58] = 0);
    REFUSED(memset(h + 60, 0, 4));            /* rate 0 */
    REFUSED(h[64] ^= 1);                      /* byte rate disagrees */
    REFUSED(h[68] = 4);                       /* block align disagrees */
    REFUSED(h[70] = 32);
    REFUSED(h[72] = 'B');
    REFUSED(h[80] = 2);                       /* a later bmix version */
    REFUSED(h[120] = 'D');
    #undef REFUSED
}

/* ---- float to PCM -------------------------------------------------------- */

/* Converts one value through a real file and returns the integer on disk. */
static int32_t through_file(float v, uint16_t bits)
{
    const char *path = tmp_file("one.wav");
    bm_wav_format fmt = { 48000, 1, bits };
    bm_wav_ident id = ident_for(1);
    bm_rf64_writer *w = NULL;
    if (bm_rf64_create(&w, path, &fmt, &id) != BM_OK) return INT32_MIN;
    const bm_sample_t *chans[1] = { &v };
    bm_rf64_write(w, chans, 1);
    bm_rf64_close(w);
    wavchk c;
    uint8_t raw[4] = { 0 };
    if (!wavchk_open(&c, path) || !wavchk_read_raw(&c, 0, raw, 1)) return INT32_MIN;
    int32_t s = wavchk_sample(&c, raw, 0);
    wavchk_close(&c);
    return s;
}

BM_TEST(float_to_pcm_rounding_and_clipping)
{
    const float q = 1.0f / 8388608.0f;   /* one 24-bit step */

    /* Round to nearest, ties to even: no bias, no DC offset. */
    BM_CHECK_EQ_I(through_file(0.5f * q, 24), 0);
    BM_CHECK_EQ_I(through_file(1.5f * q, 24), 2);
    BM_CHECK_EQ_I(through_file(2.5f * q, 24), 2);
    BM_CHECK_EQ_I(through_file(3.5f * q, 24), 4);
    BM_CHECK_EQ_I(through_file(-0.5f * q, 24), 0);
    BM_CHECK_EQ_I(through_file(-1.5f * q, 24), -2);
    BM_CHECK_EQ_I(through_file(-2.5f * q, 24), -2);
    BM_CHECK_EQ_I(through_file(0.49f * q, 24), 0);
    BM_CHECK_EQ_I(through_file(0.51f * q, 24), 1);
    BM_CHECK_EQ_I(through_file(-0.51f * q, 24), -1);
    BM_CHECK_EQ_I(through_file(1000.25f * q, 24), 1000);
    BM_CHECK_EQ_I(through_file(1000.75f * q, 24), 1001);

    /* Clipping: full scale is not symmetric, and nothing wraps. */
    BM_CHECK_EQ_I(through_file(8388607.0f * q, 24), 8388607);
    BM_CHECK_EQ_I(through_file(1.0f, 24), 8388607);
    BM_CHECK_EQ_I(through_file(1.0000001f, 24), 8388607);
    BM_CHECK_EQ_I(through_file(4.0f, 24), 8388607);
    BM_CHECK_EQ_I(through_file(1e30f, 24), 8388607);
    BM_CHECK_EQ_I(through_file(INFINITY, 24), 8388607);
    BM_CHECK_EQ_I(through_file(-1.0f, 24), -8388608);
    BM_CHECK_EQ_I(through_file(-8388607.0f * q, 24), -8388607);
    BM_CHECK_EQ_I(through_file(-1.5f, 24), -8388608);
    BM_CHECK_EQ_I(through_file(-INFINITY, 24), -8388608);
    BM_CHECK_EQ_I(through_file(NAN, 24), -8388608);      /* as bm_float_to_s24 defines */
    BM_CHECK_EQ_I(through_file(0.0f, 24), 0);
    BM_CHECK_EQ_I(through_file(-0.0f, 24), 0);

    const float q16 = 1.0f / 32768.0f;
    BM_CHECK_EQ_I(through_file(0.5f * q16, 16), 0);
    BM_CHECK_EQ_I(through_file(1.5f * q16, 16), 2);
    BM_CHECK_EQ_I(through_file(-1.5f * q16, 16), -2);
    BM_CHECK_EQ_I(through_file(0.75f * q16, 16), 1);
    BM_CHECK_EQ_I(through_file(1.0f, 16), 32767);
    BM_CHECK_EQ_I(through_file(-1.0f, 16), -32768);
    BM_CHECK_EQ_I(through_file(-7.0f, 16), -32768);
    BM_CHECK_EQ_I(through_file(NAN, 16), -32768);
    BM_CHECK_EQ_I(through_file(12345.0f * q16, 16), 12345);
}

/* Every one of the 2^24 values a 24-bit converter can deliver goes to disk
 * and comes back as the same number: the path is transparent. */
BM_TEST(float_to_pcm_all_24_bit_values_exact)
{
    const char *path = tmp_file("all24.wav");
    bm_wav_format fmt = { 48000, 1, 24 };
    bm_wav_ident id = ident_for(1);
    bm_rf64_writer *w = NULL;
    BM_REQUIRE(bm_rf64_create(&w, path, &fmt, &id) == BM_OK);

    enum { N = 1 << 24, STEP = 5003 };   /* odd chunk: buffer edges move around */
    bm_sample_t *buf = malloc(STEP * sizeof *buf);
    BM_REQUIRE(buf != NULL);
    for (uint32_t pos = 0; pos < N; pos += STEP) {
        const uint32_t n = N - pos < STEP ? N - pos : STEP;
        for (uint32_t i = 0; i < n; i++) buf[i] = bm_s24_to_float((int32_t)(pos + i) - 0x800000);
        const bm_sample_t *chans[1] = { buf };
        if (bm_rf64_write(w, chans, n) != BM_OK) break;
    }
    BM_CHECK_EQ_U(bm_rf64_frames(w), N);
    BM_CHECK_EQ_I(bm_rf64_close(w), BM_OK);

    /* On disk, through the independent reader. */
    wavchk c;
    BM_REQUIRE(wavchk_open(&c, path));
    BM_CHECK_EQ_U(c.frames, N);
    uint8_t *raw = malloc(STEP * 3);
    BM_REQUIRE(raw != NULL);
    uint32_t wrong = 0;
    for (uint32_t pos = 0; pos < N; pos += STEP) {
        const uint32_t n = N - pos < STEP ? N - pos : STEP;
        if (!wavchk_read_raw(&c, pos, raw, n)) { wrong++; break; }
        for (uint32_t i = 0; i < n; i++)
            if (wavchk_sample(&c, raw + 3 * i, 0) != (int32_t)(pos + i) - 0x800000) wrong++;
    }
    BM_CHECK_EQ_U(wrong, 0);
    wavchk_close(&c);
    free(raw);

    /* And back to float through the module's reader. */
    bm_rf64_reader *r = NULL;
    uint64_t frames = 0;
    BM_REQUIRE(bm_rf64_open(&r, path, NULL, NULL, &frames) == BM_OK);
    BM_CHECK_EQ_U(frames, N);
    wrong = 0;
    for (uint32_t pos = 0; pos < N; pos += STEP) {
        const uint32_t n = N - pos < STEP ? N - pos : STEP;
        bm_sample_t *chans[1] = { buf };
        if (bm_rf64_read(r, pos, chans, STEP) != (int64_t)n) { wrong++; break; }
        for (uint32_t i = 0; i < n; i++)
            if (buf[i] != bm_s24_to_float((int32_t)(pos + i) - 0x800000)) wrong++;
    }
    BM_CHECK_EQ_U(wrong, 0);
    bm_rf64_reader_close(r);
    free(buf);
    bm_fs_remove(path);
}

/* ---- writing and reading ------------------------------------------------- */

/* A value that depends on the frame and the channel, on the 16-bit grid so
 * that it is exact in both sample sizes. */
static float pattern(uint64_t frame, uint32_t ch)
{
    return (float)((int32_t)((frame * 7919u + ch * 104729u) % 65536u) - 32768) / 32768.0f;
}

BM_TEST(write_read_all_formats)
{
    static const bm_wav_format fmts[] = {
        { 48000, 1, 24 }, { 48000, 2, 24 }, { 44100, 1, 16 }, { 96000, 2, 16 }
    };
    /* More than two buffers of 1 MiB, in chunks of awkward sizes. */
    const uint64_t total = 800000;
    enum { MAXN = 4099 };
    static bm_sample_t a[MAXN], b[MAXN];

    for (size_t k = 0; k < BM_ARRAY_LEN(fmts); k++) {
        const char *path = tmp_file("fmt.wav");
        bm_wav_ident id = ident_for((uint32_t)k + 1);
        bm_rf64_writer *w = NULL;
        BM_REQUIRE(bm_rf64_create(&w, path, &fmts[k], &id) == BM_OK);
        bm_rf64_writer *w2 = w;
        BM_CHECK_EQ_I(bm_rf64_create(&w2, path, &fmts[k], &id), BM_ERR_EXISTS);
        BM_CHECK(w2 == NULL);                  /* never over an existing take */

        uint64_t pos = 0;
        uint32_t n = 1;
        bool flushed = false;
        while (pos < total) {
            if (n > total - pos) n = (uint32_t)(total - pos);
            for (uint32_t i = 0; i < n; i++) {
                a[i] = pattern(pos + i, 0);
                b[i] = pattern(pos + i, 1);
            }
            const bm_sample_t *chans[2] = { a, b };
            BM_CHECK_EQ_I(bm_rf64_write(w, chans, n), BM_OK);
            pos += n;
            n = n * 3 % MAXN + 1;

            if (!flushed && pos > total / 2) {
                /* A flush in the middle: the header on disk describes
                 * every frame so far, and all of them are in the file. */
                flushed = true;
                BM_CHECK_EQ_I(bm_rf64_flush(w), BM_OK);
                BM_CHECK_EQ_U(bm_rf64_frames_on_disk(w), pos);
                uint8_t h[128];
                bm_file *f = NULL;
                BM_REQUIRE(bm_file_open(&f, path, BM_FILE_READ) == BM_OK);
                BM_CHECK_EQ_I(bm_file_pread(f, h, 128, 0), 128);
                uint64_t hf = 0;
                BM_CHECK_EQ_I(bm_rf64_parse_header(h, NULL, NULL, &hf, NULL), BM_OK);
                BM_CHECK_EQ_U(hf, pos);
                const uint64_t ba = fmts[k].channels * fmts[k].bit_depth / 8u;
                BM_CHECK_EQ_U(bm_file_size(f), 128 + pos * ba);
                bm_file_close(f);
                uint64_t pf = 0;
                BM_CHECK_EQ_I(bm_rf64_probe(path, NULL, NULL, &pf), BM_OK);
                BM_CHECK_EQ_U(pf, pos);
            }
        }
        BM_CHECK_EQ_U(bm_rf64_frames(w), total);
        BM_CHECK_EQ_I(bm_rf64_close(w), BM_OK);

        wavchk c;
        BM_REQUIRE(wavchk_open(&c, path));
        BM_CHECK_EQ_U(c.frames, total);
        BM_CHECK_EQ_U(c.channels, fmts[k].channels);
        BM_CHECK_EQ_U(c.bits, fmts[k].bit_depth);
        BM_CHECK_EQ_U(c.rate, fmts[k].sample_rate);
        BM_CHECK_EQ_U(c.track_id, k + 1);
        BM_CHECK(!c.rf64);

        bm_rf64_reader *r = NULL;
        bm_wav_format rf;
        bm_wav_ident rid;
        uint64_t frames = 0;
        BM_REQUIRE(bm_rf64_open(&r, path, &rf, &rid, &frames) == BM_OK);
        BM_CHECK(rf.channels == fmts[k].channels && rf.bit_depth == fmts[k].bit_depth &&
                 rf.sample_rate == fmts[k].sample_rate && frames == total);
        BM_CHECK(rid.track_id == k + 1 && rid.start_unix_ms == START_MS);

        const int32_t scale = fmts[k].bit_depth == 24 ? 256 : 1;
        static uint8_t raw[MAXN * 6];
        uint32_t wrong = 0;
        for (pos = 0; pos < total; pos += MAXN) {
            const uint32_t m = total - pos < MAXN ? (uint32_t)(total - pos) : (uint32_t)MAXN;
            bm_sample_t *chans[2] = { a, b };
            if (bm_rf64_read(r, pos, chans, MAXN) != (int64_t)m) { wrong++; break; }
            if (!wavchk_read_raw(&c, pos, raw, m)) { wrong++; break; }
            for (uint32_t i = 0; i < m; i++)
                for (uint32_t ch = 0; ch < fmts[k].channels; ch++) {
                    const float want = pattern(pos + i, ch);
                    if ((ch ? b : a)[i] != want) wrong++;
                    if (wavchk_sample(&c, raw + (size_t)i * c.block_align, ch) !=
                        (int32_t)(want * 32768.0f) * scale)
                        wrong++;
                }
        }
        BM_CHECK_EQ_U(wrong, 0);
        bm_sample_t *chans[2] = { a, b };
        BM_CHECK_EQ_I(bm_rf64_read(r, total, chans, 10), 0);          /* at the end */
        BM_CHECK_EQ_I(bm_rf64_read(r, total - 3, chans, 10), 3);      /* across it */
        BM_CHECK_EQ_I(bm_rf64_read(r, total + 99, chans, 10), 0);
        bm_rf64_reader_close(r);
        wavchk_close(&c);
        bm_fs_remove(path);
    }
}

BM_TEST(silence_and_null_channels)
{
    const char *path = tmp_file("silence.wav");
    bm_wav_format fmt = { 48000, 2, 24 };
    bm_wav_ident id = ident_for(9);
    bm_rf64_writer *w = NULL;
    BM_REQUIRE(bm_rf64_create(&w, path, &fmt, &id) == BM_OK);

    enum { N = 1000 };
    static bm_sample_t a[N];
    for (int i = 0; i < N; i++) a[i] = bm_s24_to_float(i + 1);
    const bm_sample_t *both[2] = { a, a };
    const bm_sample_t *left_only[2] = { a, NULL };

    /* audio | short silence | audio, right channel absent | long silence
     * (longer than the buffer: a hole) | audio | silence at the very end */
    const uint64_t long_gap = 3u * BM_RF64_BUFFER_BYTES;
    BM_CHECK_EQ_I(bm_rf64_write(w, both, N), BM_OK);
    BM_CHECK_EQ_I(bm_rf64_write_silence(w, 77), BM_OK);
    BM_CHECK_EQ_I(bm_rf64_write(w, left_only, N), BM_OK);
    BM_CHECK_EQ_I(bm_rf64_write_silence(w, long_gap), BM_OK);
    BM_CHECK_EQ_U(bm_rf64_frames_on_disk(w), 2 * N + 77 + long_gap);
    {
        /* The hole is in the file's size at once: recovery measures by it. */
        uint64_t pf = 0;
        BM_CHECK_EQ_I(bm_rf64_probe(path, NULL, NULL, &pf), BM_OK);
        BM_CHECK_EQ_U(pf, 2 * N + 77 + long_gap);
    }
    BM_CHECK_EQ_I(bm_rf64_write(w, both, N), BM_OK);
    BM_CHECK_EQ_I(bm_rf64_write_silence(w, long_gap + 5), BM_OK);
    const uint64_t total = 3 * N + 77 + 2 * long_gap + 5;
    BM_CHECK_EQ_U(bm_rf64_frames(w), total);
    BM_CHECK_EQ_I(bm_rf64_close(w), BM_OK);

    wavchk c;
    BM_REQUIRE(wavchk_open(&c, path));
    BM_CHECK_EQ_U(c.frames, total);
    uint32_t wrong = 0;
    static uint8_t raw[4096 * 6];
    for (uint64_t pos = 0; pos < total; pos += 4096) {
        const size_t m = total - pos < 4096 ? (size_t)(total - pos) : 4096;
        if (!wavchk_read_raw(&c, pos, raw, m)) { wrong++; break; }
        for (size_t i = 0; i < m; i++) {
            const uint64_t fr = pos + i;
            int32_t l = 0, r = 0;
            if (fr < N) l = r = (int32_t)fr + 1;
            else if (fr >= N + 77 && fr < 2 * N + 77) l = (int32_t)(fr - N - 77) + 1;
            else if (fr >= 2 * N + 77 + long_gap && fr < 3 * N + 77 + long_gap)
                l = r = (int32_t)(fr - 2 * N - 77 - long_gap) + 1;
            if (wavchk_sample(&c, raw + i * 6, 0) != l || wavchk_sample(&c, raw + i * 6, 1) != r)
                wrong++;
        }
    }
    BM_CHECK_EQ_U(wrong, 0);
    wavchk_close(&c);
    bm_fs_remove(path);
}

/* ---- past 4 GiB ---------------------------------------------------------- */

static void fill_counter(bm_sample_t *out, uint32_t in_ch, uint64_t frame, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) out[i] = counter_float(in_ch, frame + i);
}

/* Reads [pos, pos + n) both ways and counts frames that are not the counter
 * signal (or not silence, when `silent`). */
static uint32_t check_region(wavchk *c, bm_rf64_reader *r, uint64_t pos, uint32_t n, bool silent)
{
    static uint8_t raw[8192 * 6];
    static bm_sample_t a[8192], b[8192];
    uint32_t wrong = 0;
    while (n > 0) {
        const uint32_t m = n < 8192 ? n : 8192;
        bm_sample_t *chans[2] = { a, b };
        if (!wavchk_read_raw(c, pos, raw, m)) return wrong + 1000000;
        if (bm_rf64_read(r, pos, chans, m) != (int64_t)m) return wrong + 2000000;
        for (uint32_t i = 0; i < m; i++)
            for (uint32_t ch = 0; ch < c->channels; ch++) {
                const int32_t want = silent ? 0 : counter_s24(ch, pos + i);
                if (wavchk_sample(c, raw + (size_t)i * c->block_align, ch) != want) wrong++;
                if ((ch ? b : a)[i] != (float)want / 8388608.0f) wrong++;
            }
        pos += m;
        n -= m;
    }
    return wrong;
}

/*
 * One file taken past 4 GiB with the real writer: counter signal at the
 * start, silence (a hole) up to shortly before the 4 GiB line, counter
 * signal across the line with a flush on either side of it, more silence,
 * counter signal at the end.  Frame n always carries counter(n), so a
 * sample that landed at the wrong 64-bit offset cannot go unnoticed.
 */
static void past_4gib(uint16_t channels)
{
    const char *path = tmp_file("big.wav");
    bm_wav_format fmt = { 48000, channels, 24 };
    const uint64_t ba = 3u * channels;
    bm_wav_ident id = ident_for(40 + channels);
    bm_rf64_writer *w = NULL;
    BM_REQUIRE(bm_rf64_create(&w, path, &fmt, &id) == BM_OK);

    enum { N = 6000 };
    static bm_sample_t a[N], b[N];
    const bm_sample_t *chans[2] = { a, b };
    #define WRITE_COUNTER(count)                                                   \
        for (uint64_t left_ = (count); left_ > 0;) {                               \
            const uint32_t n_ = left_ < N ? (uint32_t)left_ : (uint32_t)N;         \
            fill_counter(a, 0, bm_rf64_frames(w), n_);                             \
            fill_counter(b, 1, bm_rf64_frames(w), n_);                             \
            BM_REQUIRE(bm_rf64_write(w, chans, n_) == BM_OK);                      \
            left_ -= n_;                                                           \
        }
    #define HEADER_ON_DISK(is_rf64_, frames_)                                      \
        do {                                                                       \
            uint8_t h_[128];                                                       \
            bm_file *f_ = NULL;                                                    \
            BM_REQUIRE(bm_file_open(&f_, path, BM_FILE_READ) == BM_OK);            \
            BM_CHECK_EQ_I(bm_file_pread(f_, h_, 128, 0), 128);                     \
            bm_file_close(f_);                                                     \
            bool rf_ = false;                                                      \
            uint64_t fr_ = 0;                                                      \
            BM_CHECK_EQ_I(bm_rf64_parse_header(h_, NULL, NULL, &fr_, &rf_), BM_OK); \
            BM_CHECK_EQ_I(rf_, is_rf64_);                                          \
            BM_CHECK_EQ_U(fr_, frames_);                                           \
        } while (0)

    /* The last frame count that is still a plain WAV file. */
    uint64_t last_plain = (0xFFFFFFFFull - 120) / ba;
    if ((last_plain * ba & 1u) && 120 + last_plain * ba + 1 > 0xFFFFFFFFull) last_plain--;
    const uint64_t near = last_plain - 250000;         /* 250000 frames before the line */
    const uint64_t far_total = 0x140000000ull / ba;    /* 5 GiB of audio */

    WRITE_COUNTER(100000);
    BM_REQUIRE(bm_rf64_write_silence(w, near - 100000) == BM_OK);
    WRITE_COUNTER(last_plain - near);                  /* up to the line exactly */
    BM_CHECK_EQ_U(bm_rf64_frames(w), last_plain);
    BM_CHECK_EQ_I(bm_rf64_flush(w), BM_OK);
    HEADER_ON_DISK(false, last_plain);

    WRITE_COUNTER(1);                                  /* the frame that does not fit */
    BM_CHECK_EQ_I(bm_rf64_flush(w), BM_OK);
    HEADER_ON_DISK(true, last_plain + 1);

    WRITE_COUNTER(249999);
    BM_CHECK_EQ_I(bm_rf64_flush(w), BM_OK);
    HEADER_ON_DISK(true, last_plain + 250000);
    const uint64_t after = bm_rf64_frames(w);
    BM_REQUIRE(bm_rf64_write_silence(w, far_total - 100000 - after) == BM_OK);
    WRITE_COUNTER(100000);
    BM_CHECK_EQ_U(bm_rf64_frames(w), far_total);
    BM_CHECK_EQ_I(bm_rf64_close(w), BM_OK);

    wavchk c;
    BM_REQUIRE(wavchk_open(&c, path));
    BM_CHECK(c.rf64);
    BM_CHECK_EQ_U(c.frames, far_total);
    BM_CHECK_EQ_U(c.file_size, 128 + far_total * ba + (far_total * ba & 1u));
    BM_CHECK(c.file_size > 0x140000000ull);
    BM_CHECK_EQ_U(c.track_id, 40 + channels);

    bm_rf64_reader *r = NULL;
    uint64_t frames = 0;
    BM_REQUIRE(bm_rf64_open(&r, path, NULL, NULL, &frames) == BM_OK);
    BM_CHECK_EQ_U(frames, far_total);

    /* Both ends. */
    BM_CHECK_EQ_U(check_region(&c, r, 0, 100000, false), 0);
    BM_CHECK_EQ_U(check_region(&c, r, far_total - 100000, 100000, false), 0);
    /* Half a million frames around the 4 GiB line: where a 32-bit offset
     * would wrap, and where the file turned into RF64. */
    BM_CHECK_EQ_U(check_region(&c, r, near, 500000, false), 0);
    /* The frame whose bytes straddle file offset 2^32. */
    const uint64_t straddle = (0x100000000ull - 128) / ba;
    BM_CHECK(straddle > near && straddle < near + 500000);
    BM_CHECK_EQ_U(check_region(&c, r, straddle - 2, 5, false), 0);
    /* The holes are silence, right up to their edges. */
    BM_CHECK_EQ_U(check_region(&c, r, 100000, 50000, true), 0);
    BM_CHECK_EQ_U(check_region(&c, r, near - 50000, 50000, true), 0);
    BM_CHECK_EQ_U(check_region(&c, r, near + 500000, 50000, true), 0);
    BM_CHECK_EQ_U(check_region(&c, r, far_total - 150000, 50000, true), 0);
    BM_CHECK_EQ_U(check_region(&c, r, 0x80000000ull / ba, 20000, true), 0);
    bm_rf64_reader_close(r);
    wavchk_close(&c);

    /* Repair above 4 GiB: cut in the middle of a frame, as a crash would
     * leave it, with a header that is far behind. */
    bm_file *f = NULL;
    BM_REQUIRE(bm_file_open(&f, path, BM_FILE_READ | BM_FILE_WRITE) == BM_OK);
    const uint64_t cut_frames = last_plain + 123457;
    BM_CHECK_EQ_I(bm_file_truncate(f, 128 + cut_frames * ba + 2), BM_OK);
    uint8_t stale[128];
    bm_rf64_build_header(stale, &fmt, &id, 1000, false);
    BM_CHECK_EQ_I(bm_file_pwrite(f, stale, 128, 0), BM_OK);
    bm_file_close(f);

    uint64_t keep = UINT64_MAX;
    BM_CHECK_EQ_I(bm_rf64_repair(path, &keep), BM_OK);
    BM_CHECK_EQ_U(keep, cut_frames);
    BM_REQUIRE(wavchk_open(&c, path));
    BM_CHECK(c.rf64);
    BM_CHECK_EQ_U(c.frames, cut_frames);
    BM_REQUIRE(bm_rf64_open(&r, path, NULL, NULL, &frames) == BM_OK);
    BM_CHECK_EQ_U(check_region(&c, r, cut_frames - 100000, 100000, false), 0);
    bm_rf64_reader_close(r);
    wavchk_close(&c);

    /* Repairing again changes nothing. */
    keep = UINT64_MAX;
    BM_CHECK_EQ_I(bm_rf64_repair(path, &keep), BM_OK);
    BM_CHECK_EQ_U(keep, cut_frames);

    /* Cut below the line (another track of the take was shorter): by the
     * rule of SESSION_FORMAT 5.2 the file is a plain WAV again. */
    keep = last_plain - 5;
    BM_CHECK_EQ_I(bm_rf64_repair(path, &keep), BM_OK);
    BM_CHECK_EQ_U(keep, last_plain - 5);
    BM_REQUIRE(wavchk_open(&c, path));
    BM_CHECK(!c.rf64);
    BM_CHECK_EQ_U(c.frames, last_plain - 5);
    BM_REQUIRE(bm_rf64_open(&r, path, NULL, NULL, &frames) == BM_OK);
    BM_CHECK_EQ_U(check_region(&c, r, last_plain - 5 - 100000, 100000, false), 0);
    bm_rf64_reader_close(r);
    wavchk_close(&c);
    bm_fs_remove(path);
    #undef WRITE_COUNTER
    #undef HEADER_ON_DISK
}

BM_TEST(past_4gib_mono)
{
    past_4gib(1);
}

BM_TEST(past_4gib_stereo)
{
    past_4gib(2);
}

/* ---- repair -------------------------------------------------------------- */

BM_TEST(repair_small_files)
{
    const char *path = tmp_file("repair.wav");
    bm_wav_format fmt = { 48000, 1, 24 };
    bm_wav_ident id = ident_for(5);
    bm_rf64_writer *w = NULL;
    BM_REQUIRE(bm_rf64_create(&w, path, &fmt, &id) == BM_OK);
    enum { N = 1001 };
    static bm_sample_t a[N];
    fill_counter(a, 0, 0, N);
    const bm_sample_t *chans[1] = { a };
    BM_CHECK_EQ_I(bm_rf64_write(w, chans, 500), BM_OK);
    BM_CHECK_EQ_I(bm_rf64_flush(w), BM_OK);              /* header says 500 */
    BM_CHECK_EQ_I(bm_rf64_write(w, chans + 0, N), BM_OK);
    BM_CHECK_EQ_I(bm_rf64_drain(w), BM_OK);              /* 1501 frames in the file */

    /* The process "dies" here: the file is left as it is.  Copy it. */
    size_t len = 0;
    uint8_t *crashed = slurp(path, &len);
    BM_REQUIRE(crashed != NULL);
    BM_CHECK_EQ_U(len, 128 + 1501 * 3);
    BM_CHECK_EQ_I(bm_rf64_close(w), BM_OK);

    /* Torn at every byte position of the last frames: always repaired to
     * the whole frames that are there. */
    for (size_t cut = 0; cut <= 7; cut++) {
        const char *p2 = tmp_file("torn.wav");
        BM_REQUIRE(bm_fs_write_atomic(p2, crashed, len - cut) == BM_OK);
        uint64_t pf = 0;
        BM_CHECK_EQ_I(bm_rf64_probe(p2, NULL, NULL, &pf), BM_OK);
        BM_CHECK_EQ_U(pf, (len - cut - 128) / 3);
        uint64_t keep = UINT64_MAX;
        BM_CHECK_EQ_I(bm_rf64_repair(p2, &keep), BM_OK);
        BM_CHECK_EQ_U(keep, (len - cut - 128) / 3);
        wavchk c;
        BM_REQUIRE(wavchk_open(&c, p2));       /* pad byte, sizes: all checked */
        BM_CHECK_EQ_U(c.frames, keep);
        wavchk_close(&c);
        /* Again, now with the pad byte in the size: the same answer. */
        uint64_t again = UINT64_MAX;
        BM_CHECK_EQ_I(bm_rf64_repair(p2, &again), BM_OK);
        BM_CHECK_EQ_U(again, keep);
        /* Cut to a common length. */
        uint64_t common = 700;
        BM_CHECK_EQ_I(bm_rf64_repair(p2, &common), BM_OK);
        BM_CHECK_EQ_U(common, 700);
        BM_REQUIRE(wavchk_open(&c, p2));
        BM_CHECK_EQ_U(c.frames, 700);
        BM_CHECK_EQ_U(c.file_size, 128 + 2100);
        wavchk_close(&c);
        /* Asking for more than there is keeps what there is. */
        common = 5000;
        BM_CHECK_EQ_I(bm_rf64_repair(p2, &common), BM_OK);
        BM_CHECK_EQ_U(common, 700);
        bm_fs_remove(p2);
    }
    free(crashed);

    /* Not ours, too short, missing. */
    const char *junk = tmp_file("junk.wav");
    BM_REQUIRE(bm_fs_write_atomic(junk, "RIFF....WAVEfmt ", 16) == BM_OK);
    uint64_t keep = UINT64_MAX;
    BM_CHECK_EQ_I(bm_rf64_repair(junk, &keep), BM_ERR_FORMAT);
    BM_CHECK_EQ_I(bm_rf64_probe(junk, NULL, NULL, NULL), BM_ERR_FORMAT);
    bm_rf64_reader *r = NULL;
    BM_CHECK_EQ_I(bm_rf64_open(&r, junk, NULL, NULL, NULL), BM_ERR_FORMAT);
    BM_REQUIRE(bm_fs_write_atomic(junk, "", 0) == BM_OK);
    BM_CHECK_EQ_I(bm_rf64_repair(junk, &keep), BM_ERR_FORMAT);
    bm_fs_remove(junk);
    BM_CHECK_EQ_I(bm_rf64_repair(junk, &keep), BM_ERR_NOT_FOUND);
    BM_CHECK_EQ_I(bm_rf64_open(&r, junk, NULL, NULL, NULL), BM_ERR_NOT_FOUND);
    bm_fs_remove(path);
}

/* ---- write errors -------------------------------------------------------- */

typedef struct fault_plan {
    uint64_t budget;        /* bytes of audio the "disk" still takes */
    int      error;         /* what it says when it is full */
    int      writes;        /* data writes seen */
    bool     fail_sync;
    bool     fail_header;   /* writes at offset 0 */
} fault_plan;

static int fault_cb(void *user, bm_fs_fault *ft)
{
    fault_plan *p = user;
    if (ft->op == BM_FS_OP_SYNC && p->fail_sync) return BM_ERR_IO;
    if (ft->op != BM_FS_OP_WRITE) return BM_OK;
    if (ft->offset == 0) return p->fail_header ? BM_ERR_IO : BM_OK;
    p->writes++;
    if (ft->size <= p->budget) {
        p->budget -= ft->size;
        return BM_OK;
    }
    ft->size = p->budget;   /* the part that still fits is written */
    p->budget = 0;
    return p->error;
}

BM_TEST(write_error_leaves_a_valid_file)
{
    static const int errors[] = { BM_ERR_NO_SPACE, BM_ERR_IO };
    for (size_t e = 0; e < BM_ARRAY_LEN(errors); e++) {
        const char *path = tmp_file("full.wav");
        bm_wav_format fmt = { 48000, 1, 24 };
        bm_wav_ident id = ident_for(8);
        bm_rf64_writer *w = NULL;
        BM_REQUIRE(bm_rf64_create(&w, path, &fmt, &id) == BM_OK);

        /* Room for two and a half buffers; the third write stops half way. */
        const uint64_t buf_frames = BM_RF64_BUFFER_BYTES / 3;
        fault_plan plan = { 2 * buf_frames * 3 + 100001, errors[e], 0, false, false };
        bm_fs_set_fault_hook(fault_cb, &plan);

        enum { N = 4096 };
        static bm_sample_t a[N];
        const bm_sample_t *chans[1] = { a };
        int rc = BM_OK;
        uint64_t offered = 0;
        while (rc == BM_OK && offered < 10 * buf_frames) {
            fill_counter(a, 0, offered, N);
            rc = bm_rf64_write(w, chans, N);
            offered += N;
        }
        BM_CHECK_EQ_I(rc, errors[e]);
        BM_CHECK_EQ_I(plan.writes, 3);
        /* What the writer vouches for is what the disk took in whole
         * chunks; the torn chunk does not count. */
        BM_CHECK_EQ_U(bm_rf64_frames_on_disk(w), 2 * buf_frames);
        BM_CHECK_EQ_U(bm_rf64_frames(w), 2 * buf_frames);
        /* It stays failed. */
        BM_CHECK_EQ_I(bm_rf64_write(w, chans, N), errors[e]);
        BM_CHECK_EQ_I(bm_rf64_write_silence(w, 10), errors[e]);
        BM_CHECK_EQ_I(bm_rf64_flush(w), errors[e]);
        BM_CHECK_EQ_I(plan.writes, 3);                    /* and writes nothing more */
        {
            bm_fs_info info;
            BM_CHECK_EQ_I(bm_fs_stat(path, &info), BM_OK);
            BM_CHECK_EQ_U(info.size, 128 + 2 * buf_frames * 3 + 100001);   /* torn */
        }
        /* Closing reports the error and still leaves a valid file. */
        BM_CHECK_EQ_I(bm_rf64_close(w), errors[e]);
        bm_fs_set_fault_hook(NULL, NULL);

        track_expect x = { 1, { 0, 0 }, 0, 2 * buf_frames, NULL, 0 };
        char msg[256];
        BM_CHECK_EQ_U(verify_counter_track(path, &x, msg, sizeof msg), 0);
        BM_CHECK_STR(msg, "");
        bm_fs_remove(path);
    }
}

BM_TEST(close_at_cuts_to_a_common_length)
{
    const char *path = tmp_file("closeat.wav");
    bm_wav_format fmt = { 48000, 2, 24 };
    bm_wav_ident id = ident_for(8);
    enum { N = 5000 };
    static bm_sample_t a[N], b[N];
    fill_counter(a, 0, 0, N);
    fill_counter(b, 1, 0, N);
    const bm_sample_t *chans[2] = { a, b };

    /* (frames on disk, frames buffered, close at) */
    static const uint32_t cases[][3] = {
        { 3000, 2000, 5000 }, { 3000, 2000, 4999 }, { 3000, 2000, 3001 },
        { 3000, 2000, 3000 }, { 3000, 2000, 1 },    { 3000, 2000, 0 },
        { 0, 5000, 2501 },    { 5000, 0, 2501 }
    };
    for (size_t k = 0; k < BM_ARRAY_LEN(cases); k++) {
        bm_fs_remove(path);
        bm_rf64_writer *w = NULL;
        BM_REQUIRE(bm_rf64_create(&w, path, &fmt, &id) == BM_OK);
        if (cases[k][0]) {
            BM_CHECK_EQ_I(bm_rf64_write(w, chans, cases[k][0]), BM_OK);
            BM_CHECK_EQ_I(bm_rf64_flush(w), BM_OK);
        }
        if (cases[k][1]) {
            const bm_sample_t *rest[2] = { a + cases[k][0], b + cases[k][0] };
            BM_CHECK_EQ_I(bm_rf64_write(w, rest, cases[k][1]), BM_OK);
        }
        BM_CHECK_EQ_I(bm_rf64_close_at(w, cases[k][2]), BM_OK);
        track_expect x = { 2, { 0, 1 }, 0, cases[k][2], NULL, 0 };
        char msg[256];
        BM_CHECK_EQ_U(verify_counter_track(path, &x, msg, sizeof msg), 0);
        BM_CHECK_STR(msg, "");
    }

    /* More than was written: refused, and the file is closed valid at what
     * it has. */
    bm_fs_remove(path);
    bm_rf64_writer *w = NULL;
    BM_REQUIRE(bm_rf64_create(&w, path, &fmt, &id) == BM_OK);
    BM_CHECK_EQ_I(bm_rf64_write(w, chans, 100), BM_OK);
    BM_CHECK_EQ_I(bm_rf64_close_at(w, 101), BM_ERR_INVALID);
    track_expect x = { 2, { 0, 1 }, 0, 100, NULL, 0 };
    char msg[256];
    BM_CHECK_EQ_U(verify_counter_track(path, &x, msg, sizeof msg), 0);
    BM_CHECK_EQ_I(bm_rf64_close(NULL), BM_OK);
    BM_CHECK_EQ_I(bm_rf64_close_at(NULL, 5), BM_OK);
    bm_fs_remove(path);
}

BM_TEST(header_and_sync_errors_are_reported)
{
    const char *path = tmp_file("hdrfail.wav");
    bm_wav_format fmt = { 48000, 1, 16 };
    bm_wav_ident id = ident_for(8);
    static bm_sample_t a[100];
    const bm_sample_t *chans[1] = { a };

    fault_plan plan = { UINT64_MAX, BM_ERR_IO, 0, true, false };
    bm_rf64_writer *w = NULL;
    BM_REQUIRE(bm_rf64_create(&w, path, &fmt, &id) == BM_OK);
    BM_CHECK_EQ_I(bm_rf64_write(w, chans, 100), BM_OK);
    bm_fs_set_fault_hook(fault_cb, &plan);
    BM_CHECK_EQ_I(bm_rf64_flush(w), BM_ERR_IO);          /* the sync failed */
    BM_CHECK_EQ_I(bm_rf64_write(w, chans, 100), BM_ERR_IO);
    BM_CHECK_EQ_I(bm_rf64_close(w), BM_ERR_IO);
    bm_fs_set_fault_hook(NULL, NULL);
    bm_fs_remove(path);

    plan.fail_sync = false;
    plan.fail_header = true;
    BM_REQUIRE(bm_rf64_create(&w, path, &fmt, &id) == BM_OK);
    BM_CHECK_EQ_I(bm_rf64_write(w, chans, 100), BM_OK);
    bm_fs_set_fault_hook(fault_cb, &plan);
    BM_CHECK_EQ_I(bm_rf64_flush(w), BM_ERR_IO);
    BM_CHECK_EQ_I(bm_rf64_close(w), BM_ERR_IO);
    bm_fs_set_fault_hook(NULL, NULL);
    /* The header on disk is the one from create (0 frames), the audio is
     * there: exactly the state the repair is for. */
    uint64_t keep = UINT64_MAX;
    BM_CHECK_EQ_I(bm_rf64_repair(path, &keep), BM_OK);
    BM_CHECK_EQ_U(keep, 100);

    /* A file that cannot even get its first header is not left behind. */
    bm_fs_remove(path);
    bm_fs_set_fault_hook(fault_cb, &plan);
    BM_CHECK_EQ_I(bm_rf64_create(&w, path, &fmt, &id), BM_ERR_IO);
    bm_fs_set_fault_hook(NULL, NULL);
    BM_CHECK(w == NULL);
    BM_CHECK_EQ_I(bm_fs_stat(path, NULL), BM_ERR_NOT_FOUND);

    bm_wav_format bad = { 48000, 3, 24 };
    BM_CHECK_EQ_I(bm_rf64_create(&w, path, &bad, &id), BM_ERR_INVALID);
    bad.channels = 1;
    bad.bit_depth = 32;
    BM_CHECK_EQ_I(bm_rf64_create(&w, path, &bad, &id), BM_ERR_INVALID);
}

static void setup(void)
{
    if (!bm_test_tmpdir(g_dir, sizeof g_dir, "rf64")) {
        fprintf(stderr, "cannot create a temporary directory\n");
        exit(1);
    }
}

int main(int argc, char **argv)
{
    static const bm_test_case cases[] = {
        BM_CASE(header_small_file_byte_exact),
        BM_CASE(header_stereo16_byte_exact),
        BM_CASE(header_rf64_switch_at_4gib),
        BM_CASE(header_parser_refuses_what_is_not_ours),
        BM_CASE(float_to_pcm_rounding_and_clipping),
        BM_CASE(float_to_pcm_all_24_bit_values_exact),
        BM_CASE(write_read_all_formats),
        BM_CASE(silence_and_null_channels),
        BM_CASE(past_4gib_mono),
        BM_CASE(past_4gib_stereo),
        BM_CASE(repair_small_files),
        BM_CASE(write_error_leaves_a_valid_file),
        BM_CASE(close_at_cuts_to_a_common_length),
        BM_CASE(header_and_sync_errors_are_reported),
    };
    setup();
    int rc = bm_test_run("rf64", cases, BM_ARRAY_LEN(cases), argc, argv);
    bm_test_rmtree(g_dir);
    return rc;
}
