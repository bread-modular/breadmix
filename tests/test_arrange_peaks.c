/*
 * test_arrange_peaks.c - the peak cache against a brute-force scan of the
 * audio: complete files, files that are still growing, files cut short
 * after the cache had already seen more, caches that are damaged or left
 * over from a crash.
 */
#include "bm_test.h"
#include "bm_test_util.h"

#include "../src/arrange/peaks.h"
#include "breadmix/bm_rf64.h"

#include <stdint.h>
#include <stdlib.h>

/* ---- a track file with a known signal, kept as integers for the scan ---- */

typedef struct wave {
    char     dir[BM_PATH_LEN], path[BM_PATH_LEN], base[BM_PATH_LEN];
    uint16_t channels, bits;
    uint64_t frames;          /* in s[] */
    int32_t *s;               /* interleaved */
    bm_rf64_writer *w;
    uint64_t written;
} wave;

static uint32_t rnd_state = 12345;
static uint32_t rnd(void)
{
    rnd_state ^= rnd_state << 13;
    rnd_state ^= rnd_state >> 17;
    rnd_state ^= rnd_state << 5;
    return rnd_state;
}

static bool wave_open(wave *v, uint16_t channels, uint16_t bits, uint64_t frames)
{
    memset(v, 0, sizeof *v);
    if (!bm_test_tmpdir(v->dir, sizeof v->dir, "peaks")) return false;
    v->channels = channels;
    v->bits = bits;
    v->frames = frames;
    bm_path_join(v->path, sizeof v->path, v->dir, "track-0007.wav");
    bm_path_join(v->base, sizeof v->base, v->dir, "track-0007");
    v->s = malloc((size_t)(frames * channels) * sizeof *v->s);
    const int32_t full = bits == 24 ? 8388607 : 32767;
    uint32_t burst = 0;
    for (uint64_t i = 0; v->s && i < frames * channels; i++) {
        /* quiet noise, louder stretches, rare spikes up to full scale */
        if (burst == 0 && rnd() % 5000 == 0) burst = rnd() % 4000;
        int32_t amp = burst ? full / 3 : full / 200;
        if (burst) burst--;
        int32_t x = (int32_t)(rnd() % (uint32_t)(2 * amp + 1)) - amp;
        if (rnd() % 20000 == 0) x = (rnd() & 1u) ? full : -full - 1;
        v->s[i] = x;
    }
    bm_wav_format fmt = { 48000, channels, bits };
    bm_wav_ident id;
    memset(&id, 0, sizeof id);
    id.track_id = 7;
    for (int i = 0; i < 16; i++) id.take_uuid[i] = (uint8_t)(i + 1);
    return v->s && bm_rf64_create(&v->w, v->path, &fmt, &id) == BM_OK;
}

static bool wave_write(wave *v, uint64_t to)
{
    static bm_sample_t l[4096], r[4096];
    const bm_sample_t *ch[2] = { l, r };
    const float scale = v->bits == 24 ? 1.0f / BM_S24_SCALE : 1.0f / BM_S16_SCALE;
    while (v->written < to) {
        uint32_t n = to - v->written < 4096 ? (uint32_t)(to - v->written) : 4096;
        for (uint32_t i = 0; i < n; i++) {
            l[i] = (float)v->s[(v->written + i) * v->channels] * scale;
            if (v->channels == 2) r[i] = (float)v->s[(v->written + i) * 2 + 1] * scale;
        }
        if (bm_rf64_write(v->w, ch, n) != BM_OK) return false;
        v->written += n;
    }
    return bm_rf64_drain(v->w) == BM_OK;
}

static void wave_close(wave *v)
{
    if (v->w) bm_rf64_close(v->w);
    v->w = NULL;
    free(v->s);
    v->s = NULL;
    bm_test_rmtree(v->dir);
}

/* ---- the brute-force answer ------------------------------------------------ */

static void brute(const wave *v, uint64_t known, uint32_t k, uint64_t first, uint32_t n,
                  int16_t *out)
{
    const uint16_t bytes = (uint16_t)(v->bits / 8);
    for (uint32_t col = 0; col < n; col++)
        for (uint16_t c = 0; c < v->channels; c++) {
            const uint64_t a = (first + col) << k, e = (first + col + 1) << k;
            int32_t lo = INT32_MAX, hi = INT32_MIN;
            for (uint64_t f = a; f < e && f < known; f++) {
                int32_t x = v->s[f * v->channels + c];
                if (x < lo) lo = x;
                if (x > hi) hi = x;
            }
            int16_t *o = out + ((size_t)col * v->channels + c) * 2;
            if (a >= known) {
                o[0] = BM_PK_NONE_MIN;
                o[1] = BM_PK_NONE_MAX;
            } else {
                o[0] = bm_pk_floor16(lo, bytes);
                o[1] = bm_pk_ceil16(hi, bytes);
            }
        }
}

/* Compares a set of ranges at every resolution that matters. */
static void check_all(const wave *v, const bm_pk_view *view, uint64_t known, const char *what)
{
    enum { N = 700 };
    static int16_t got[N * 4], want[N * 4];
    static const uint32_t ks[] = { 0, 1, 3, 5, 7, 8, 9, 11, 12, 13, 15, 16, 17, 19, 22 };
    for (size_t i = 0; i < BM_ARRAY_LEN(ks); i++) {
        const uint32_t k = ks[i];
        const uint64_t cols = (known >> k) + 2;
        uint64_t starts[5] = { 0, cols / 3, cols > N ? cols - N : 0, cols > 10 ? cols - 10 : 0,
                               rnd() % (cols + 1) };
        for (int s = 0; s < 5; s++) {
            uint64_t seen = 0;
            uint32_t n = (uint32_t)(cols - starts[s] + 3 < N ? cols - starts[s] + 3 : N);
            int rc = bm_pk_query(view, k, starts[s], n, got, &seen);
            BM_CHECK_EQ_I(rc, BM_OK);
            if (rc != BM_OK) return;
            BM_CHECK(seen <= v->written);
            const uint64_t basis = k < 8 ? seen : known;
            brute(v, basis, k, starts[s], n, want);
            if (memcmp(got, want, (size_t)n * v->channels * 4) != 0) {
                BM_FAIL_("%s: %u ch %u bit, k %u from column %llu: differs", what, v->channels,
                         v->bits, (unsigned)k, (unsigned long long)starts[s]);
                return;
            }
            bm_test_checks_++;
        }
    }
}

static bm_pk_view view_of(const wave *v, const bm_pk_builder *b, bool complete, uint64_t frames)
{
    bm_pk_view w;
    memset(&w, 0, sizeof w);
    bm_strlcpy(w.audio, v->path, sizeof w.audio);
    bm_strlcpy(w.base, v->base, sizeof w.base);
    w.channels = v->channels;
    w.complete = complete;
    bm_pk_bins(b, w.bins);
    w.frames = complete ? frames : w.bins[0] << BM_PK_SHIFT(0);
    return w;
}

/* ---- the tests ----------------------------------------------------------------- */

BM_TEST(complete_files)
{
    static const uint64_t lengths[] = { 1, 255, 256, 4096, 65536, 65537, 300000, 1000003 };
    static const uint16_t formats[][2] = { { 1, 24 }, { 2, 24 }, { 1, 16 }, { 2, 16 } };
    for (size_t f = 0; f < BM_ARRAY_LEN(formats); f++)
        for (size_t i = 0; i < BM_ARRAY_LEN(lengths); i++) {
            wave v;
            bm_pk_builder *b;
            BM_REQUIRE(wave_open(&v, formats[f][0], formats[f][1], lengths[i]));
            BM_REQUIRE(wave_write(&v, v.frames));
            BM_CHECK_EQ_I(bm_rf64_close(v.w), BM_OK);   /* with its pad byte */
            v.w = NULL;
            BM_REQUIRE(bm_pk_begin(&b, v.path, v.base) == BM_OK);
            BM_CHECK_EQ_I(bm_pk_finish(b, v.frames), BM_OK);
            bm_pk_view w = view_of(&v, b, true, v.frames);
            bm_pk_audio a;
            BM_REQUIRE(bm_pk_audio_open(&a, v.path) == BM_OK);
            BM_CHECK(bm_pk_valid(v.base, &a, v.frames));
            BM_CHECK(!bm_pk_valid(v.base, &a, v.frames - 1));
            BM_CHECK(!bm_pk_valid(v.base, &a, v.frames + 1));
            BM_CHECK_EQ_U(bm_pk_audio_frames(&a), v.frames);
            bm_pk_audio_close(&a);
            bm_pk_end(b);
            check_all(&v, &w, v.frames, "complete");
            wave_close(&v);
        }
}

BM_TEST(growing_file)
{
    wave v;
    bm_pk_builder *b;
    BM_REQUIRE(wave_open(&v, 2, 24, 900001));
    BM_REQUIRE(bm_pk_begin(&b, v.path, v.base) == BM_OK);
    uint64_t done = 0;
    while (done < v.frames) {
        /* the recorder is ahead by a random amount, we follow in pieces */
        uint64_t to = v.written + rnd() % 60000 + 1;
        if (to > v.frames) to = v.frames;
        BM_REQUIRE(wave_write(&v, to));
        const uint64_t have = (uint64_t)bm_pk_audio_frames(bm_pk_source(b));
        BM_CHECK_EQ_U(have, v.written);
        uint64_t upto = done + rnd() % (have - done + 1);
        int64_t n = bm_pk_feed(b, upto, rnd() % 3 ? SIZE_MAX : 100000);
        BM_CHECK(n >= 0);
        done = bm_pk_frames(b);
        bm_pk_view w = view_of(&v, b, false, 0);
        BM_CHECK_EQ_U(w.frames, done / 256 * 256);
        check_all(&v, &w, w.frames, "growing");
        if (to == v.frames && done == v.frames) break;
        if (to == v.frames && upto == have) continue;
    }
    BM_CHECK_EQ_I(bm_pk_finish(b, v.frames), BM_OK);
    bm_pk_view w = view_of(&v, b, true, v.frames);
    bm_pk_end(b);
    check_all(&v, &w, v.frames, "finished");
    wave_close(&v);
}

/* The recorder cut the file: the cache has seen frames that are gone. */
BM_TEST(cut_after_seen)
{
    static const uint64_t cuts[] = { 0, 100, 65535, 65536, 200000, 399999 };
    for (size_t i = 0; i < BM_ARRAY_LEN(cuts); i++) {
        wave v;
        bm_pk_builder *b;
        BM_REQUIRE(wave_open(&v, 1, 24, 400000));
        BM_REQUIRE(wave_write(&v, v.frames));
        BM_REQUIRE(bm_pk_begin(&b, v.path, v.base) == BM_OK);
        BM_CHECK(bm_pk_feed(b, v.frames, SIZE_MAX) == (int64_t)v.frames);
        BM_CHECK_EQ_I(bm_rf64_close_at(v.w, cuts[i]), BM_OK);
        v.w = NULL;
        v.written = cuts[i];
        BM_CHECK_EQ_I(bm_pk_finish(b, cuts[i]), BM_OK);
        bm_pk_audio a;
        BM_REQUIRE(bm_pk_audio_open(&a, v.path) == BM_OK);
        BM_CHECK(bm_pk_valid(v.base, &a, cuts[i]));
        bm_pk_audio_close(&a);
        bm_pk_view w = view_of(&v, b, true, cuts[i]);
        bm_pk_end(b);
        check_all(&v, &w, cuts[i], "cut");
        wave_close(&v);
    }
}

/* The daemon died: the cache is there but not marked complete.  It must not
 * be believed, and building it again must give the right answer. */
BM_TEST(crash_then_rebuild)
{
    wave v;
    bm_pk_builder *b;
    BM_REQUIRE(wave_open(&v, 2, 16, 500000));
    BM_REQUIRE(wave_write(&v, v.frames));
    BM_REQUIRE(bm_pk_begin(&b, v.path, v.base) == BM_OK);
    BM_CHECK(bm_pk_feed(b, 330000, SIZE_MAX) == 330000);
    bm_pk_end(b);                                        /* no finish */

    /* what the crash may leave: cut files, pages of zeros at the end */
    char path[BM_PATH_LEN + 8];
    bm_file *f;
    snprintf(path, sizeof path, "%s.p0", v.base);
    BM_REQUIRE(bm_file_open(&f, path, BM_FILE_READ | BM_FILE_WRITE) == BM_OK);
    BM_CHECK_EQ_I(bm_file_truncate(f, 2000), BM_OK);
    BM_CHECK_EQ_I(bm_file_truncate(f, 90000), BM_OK);
    bm_file_close(f);

    bm_pk_audio a;
    BM_REQUIRE(bm_pk_audio_open(&a, v.path) == BM_OK);
    BM_CHECK(!bm_pk_valid(v.base, &a, 330000));
    /* recovery cut the audio to 301234 frames */
    uint64_t keep = 301234;
    BM_CHECK_EQ_I(bm_rf64_close(v.w), BM_OK);
    v.w = NULL;
    BM_CHECK_EQ_I(bm_rf64_repair(v.path, &keep), BM_OK);
    BM_CHECK_EQ_U(keep, 301234);
    v.written = keep;
    BM_REQUIRE(bm_pk_begin(&b, v.path, v.base) == BM_OK);
    BM_CHECK_EQ_I(bm_pk_finish(b, keep), BM_OK);
    BM_CHECK(bm_pk_valid(v.base, &a, keep));
    bm_pk_audio_close(&a);
    bm_pk_view w = view_of(&v, b, true, keep);
    bm_pk_end(b);
    check_all(&v, &w, keep, "rebuilt");

    /* a damaged level is noticed */
    snprintf(path, sizeof path, "%s.p1", v.base);
    BM_REQUIRE(bm_file_open(&f, path, BM_FILE_READ | BM_FILE_WRITE) == BM_OK);
    BM_CHECK_EQ_I(bm_file_truncate(f, 70), BM_OK);
    bm_file_close(f);
    BM_REQUIRE(bm_pk_audio_open(&a, v.path) == BM_OK);
    BM_CHECK(!bm_pk_valid(v.base, &a, keep));
    bm_pk_audio_close(&a);
    /* and a query on it fails instead of inventing something */
    static int16_t out[64];
    BM_CHECK(bm_pk_query(&w, 12, 0, 16, out, NULL) != BM_OK);
    wave_close(&v);
}

BM_TEST(rounding_and_bad_input)
{
    BM_CHECK_EQ_I(bm_pk_floor16(-1, 3), -1);
    BM_CHECK_EQ_I(bm_pk_ceil16(-1, 3), 0);
    BM_CHECK_EQ_I(bm_pk_floor16(1, 3), 0);
    BM_CHECK_EQ_I(bm_pk_ceil16(1, 3), 1);
    BM_CHECK_EQ_I(bm_pk_floor16(-8388608, 3), -32768);
    BM_CHECK_EQ_I(bm_pk_ceil16(8388607, 3), 32767);
    BM_CHECK_EQ_I(bm_pk_floor16(-256, 3), -1);
    BM_CHECK_EQ_I(bm_pk_ceil16(-256, 3), -1);
    BM_CHECK_EQ_I(bm_pk_floor16(-32768, 2), -32768);

    wave v;
    BM_REQUIRE(wave_open(&v, 1, 24, 1000));
    BM_REQUIRE(wave_write(&v, 1000));
    bm_pk_builder *b;
    char missing[BM_PATH_LEN];
    bm_path_join(missing, sizeof missing, v.dir, "none.wav");
    BM_CHECK_EQ_I(bm_pk_begin(&b, missing, v.base), BM_ERR_NOT_FOUND);
    BM_CHECK(b == NULL);
    BM_REQUIRE(bm_pk_begin(&b, v.path, v.base) == BM_OK);
    /* more than there is: an error, not a wrong answer */
    BM_CHECK(bm_pk_feed(b, 5000, SIZE_MAX) < 0);
    BM_CHECK(bm_pk_finish(b, 1000) < 0);
    bm_pk_view w = view_of(&v, b, false, 0);
    static int16_t out[8];
    BM_CHECK_EQ_I(bm_pk_query(&w, 31, 0, 2, out, NULL), BM_ERR_INVALID);
    BM_CHECK_EQ_I(bm_pk_query(&w, 8, UINT64_MAX / 2, 2, out, NULL), BM_ERR_INVALID);
    bm_pk_end(b);
    wave_close(&v);
}

BM_TEST_MAIN("arr-peaks", BM_CASE(complete_files), BM_CASE(growing_file), BM_CASE(cut_after_seen),
             BM_CASE(crash_then_rebuild), BM_CASE(rounding_and_bad_input))
