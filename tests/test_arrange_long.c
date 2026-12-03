/*
 * test_arrange_long.c - the arrangement view on a really long take: 8 hours
 * of 16 tracks (14 mono, 2 stereo) recorded through the engine and the
 * dummy backend, with dense automation, while the service follows; then
 * the caches are checked against the formula of the test signal and the
 * answers are timed.
 *
 * Only with BM_TEST_LONG=1 (make test-long).  BM_TEST_TMPDIR chooses the
 * disk (75 GB); with less room the take is shortened, and the output says
 * so.  BM_LONG_SECONDS overrides the length.  BM_ARR_BROWSER: a command
 * that is run with ARR_SESSION set to the session before it is deleted
 * (frame times in the browser: tests/web/arrange.mjs).
 */
#include "bm_test.h"
#include "bm_test_util.h"
#include "test_arrange_util.h"
#include "test_recorder_util.h"
#include "test_recorder_engine.h"

#include "../src/arrange/autoindex.h"
#include "../src/arrange/peaks.h"
#include "breadmix/bm_arrange.h"
#include "breadmix/bm_json.h"
#include "breadmix/bm_session.h"

#define TRACKS 16u

static uint64_t env_u64(const char *name, uint64_t fallback)
{
    const char *v = getenv(name);
    return v && *v ? strtoull(v, NULL, 10) : fallback;
}

static double ms_since(uint64_t t0)
{
    return (double)(bm_time_ns() - t0) / 1e6;
}

/* Resident memory of this process in MB, where /proc says so; else 0. */
static double rss_mb(void)
{
    char text[4096];
    bm_file *f;
    if (bm_file_open(&f, "/proc/self/status", BM_FILE_READ) != BM_OK) return 0;
    int64_t n = bm_file_read(f, text, sizeof text - 1);
    bm_file_close(f);
    text[n > 0 ? n : 0] = '\0';
    const char *at = strstr(text, "VmRSS:");
    return at ? (double)strtoul(at + 6, NULL, 10) / 1024.0 : 0;
}

static uint32_t rnd(void)
{
    static uint32_t s = 4711;
    s ^= s << 13;
    s ^= s >> 17;
    s ^= s << 5;
    return s;
}

/* ---- automation in step with the recording --------------------------------- */

typedef struct autogen {
    autolog_writer w;
    uint64_t next_tick, next_key;     /* frames */
    uint32_t n;
} autogen;

static float sweep(uint32_t t, uint32_t n)
{
    const uint32_t p = (n * (3 + t)) % 2000;
    return -60.0f + 72.0f * (float)(p < 1000 ? p : 2000 - p) / 1000.0f;
}

static void autogen_to(autogen *g, uint64_t frame)
{
    /* every track's fader 50 times a second, a send now and then */
    for (; g->next_tick < frame; g->next_tick += 960, g->n++) {
        if (g->next_tick >= g->next_key) {
            for (uint32_t t = 1; t <= TRACKS; t++)
                for (uint32_t p = 0; p < 3; p++) {
                    bm_auto_event e = { g->next_key, t, BM_STRIP_TRACK, p == 0 ? BM_PARAM_GAIN : BM_PARAM_SEND,
                                        BM_AUTO_KEYFRAME, 0, p == 0 ? sweep(t, g->n) : -20.0f, p ? 100 + p : 0 };
                    alw_put(&g->w, &e);
                }
            g->next_key += 60ull * 48000;
        }
        for (uint32_t t = 1; t <= TRACKS; t++) {
            bm_auto_event e = { g->next_tick, t, BM_STRIP_TRACK, BM_PARAM_GAIN, 0, 0, sweep(t, g->n), 0 };
            alw_put(&g->w, &e);
            if (g->n % 250 == t) {
                e = (bm_auto_event){ g->next_tick, t, BM_STRIP_TRACK, BM_PARAM_SEND, 0, 0, -(float)(g->n % 40), 101 + g->n % 2 };
                alw_put(&g->w, &e);
            }
        }
    }
    alw_flush(&g->w);
}

/* ---- asking -------------------------------------------------------------------- */

static bool ask(bm_arrange *a, const bm_arrange_query *q0, bm_arrange_reply *r)
{
    static uint64_t tag;
    bm_arrange_query *q = malloc(sizeof *q);
    if (!q) return false;
    *q = *q0;
    q->tag = ++tag;
    const bool sent = bm_arrange_submit(a, q);
    free(q);
    while (sent) {
        if (bm_arrange_collect(a, r) && r->tag == tag) return r->status == 200;
        bm_sleep_ns(100 * 1000);
    }
    return false;
}

/* The same question for all tracks; ms. */
static double ask_peaks(bm_arrange *a, uint32_t k, uint64_t first, uint32_t n, bm_arrange_reply *r)
{
    bm_arrange_query *q = calloc(1, sizeof *q);
    q->type = BM_ARRANGE_PEAKS;
    q->take = 1;
    q->k = k;
    q->first = first;
    q->n_cols = n;
    q->n_list = TRACKS;
    for (uint32_t t = 0; t < TRACKS; t++) q->track[t] = t + 1;
    const uint64_t t0 = bm_time_ns();
    BM_CHECK(ask(a, q, r));
    free(q);
    return ms_since(t0);
}

static double ask_auto(bm_arrange *a, uint32_t k, uint64_t first, uint32_t n, size_t *bytes)
{
    bm_arrange_query *q = calloc(1, sizeof *q);
    bm_arrange_reply r = { 0 };
    q->type = BM_ARRANGE_AUTO;
    q->take = 1;
    q->k = k;
    q->first = first;
    q->n_cols = n;
    q->n_list = TRACKS;
    for (uint32_t t = 0; t < TRACKS; t++) q->lane[t] = (bm_arrange_lane){ BM_STRIP_TRACK, BM_PARAM_GAIN, t + 1, 0 };
    const uint64_t t0 = bm_time_ns();
    BM_CHECK(ask(a, q, &r));
    *bytes = r.len;
    free(r.body);
    free(q);
    return ms_since(t0);
}

static bool wait_idle(bm_arrange *a, uint32_t seconds)
{
    for (uint32_t i = 0; i < seconds * 50; i++) {
        if (bm_arrange_idle(a)) return true;
        bm_sleep_ns(20 * 1000000ull);
    }
    return false;
}

/* ---- the counter signal's min and max over a stretch, without looking at it ------- */

static void counter_range(uint32_t in_ch, uint64_t from, uint64_t n, int32_t *lo, int32_t *hi)
{
    const uint64_t v = (from + 1000003ull * in_ch) & 0xFFFFFFu;
    if (v + n > 0x1000000u) {
        *lo = -0x800000;
        *hi = 0x7FFFFF;
    } else {
        *lo = (int32_t)v - 0x800000;
        *hi = (int32_t)(v + n - 1) - 0x800000;
    }
}

/* Whether a reply has all its columns, of every track.  A service that has just
 * started finds the caches one after the other. */
static bool all_ready(const rec_engine *x, const bm_arrange_reply *r, uint32_t n)
{
    size_t at = 24;
    for (uint32_t t = 0; t < TRACKS; t++) {
        if (at + 24 > r->len || r->body[at + 5] != 2) return false;
        at += 24 + (size_t)n * x->track_ch[t] * 4;
    }
    return at == r->len;
}

/* Every column of a reply to ask_peaks; the number of wrong ones. */
static uint64_t wrong_columns(const rec_engine *x, const bm_arrange_reply *r, uint32_t k, uint64_t first,
                              uint32_t n, uint64_t frames)
{
    uint64_t wrong = 0;
    const uint8_t *p = r->body + 24, *end = r->body + r->len;
    for (uint32_t t = 0; t < TRACKS; t++) {
        const uint32_t ch = x->track_ch[t];
        if (p + 24 + (size_t)n * ch * 4 > end || p[5] != 2 || wavchk_le32(p + 8) != n) return UINT64_MAX;
        p += 24;
        for (uint32_t c = 0; c < n; c++)
            for (uint32_t q = 0; q < ch; q++, p += 4) {
                const uint64_t from = (first + c) << k;
                const int16_t lo = (int16_t)(uint16_t)(p[0] | p[1] << 8), hi = (int16_t)(uint16_t)(p[2] | p[3] << 8);
                if (from >= frames) {
                    wrong += lo != BM_PK_NONE_MIN || hi != BM_PK_NONE_MAX;
                    continue;
                }
                const uint64_t len = frames - from < 1ull << k ? frames - from : 1ull << k;
                int32_t a, b;
                counter_range(x->track_in[t][q], from, len, &a, &b);
                wrong += lo != bm_pk_floor16(a, 3) || hi != bm_pk_ceil16(b, 3);
            }
    }
    return wrong;
}

static uint64_t dir_bytes(const char *dir);
static bool add_bytes(void *user, const char *name, bool is_dir)
{
    void **u = user;
    char path[BM_PATH_LEN];
    bm_fs_info info;
    if (!bm_path_join(path, sizeof path, u[0], name)) return true;
    if (is_dir) *(uint64_t *)u[1] += dir_bytes(path);
    else if (bm_fs_stat(path, &info) == BM_OK) *(uint64_t *)u[1] += info.size;
    return true;
}
static uint64_t dir_bytes(const char *dir)
{
    uint64_t sum = 0;
    char copy[BM_PATH_LEN];
    bm_strlcpy(copy, dir, sizeof copy);
    void *u[2] = { copy, &sum };
    bm_fs_list(dir, add_bytes, u);
    return sum;
}

static bool make_session(const char *root)
{
    bm_model *m = calloc(1, sizeof *m);
    if (!m) return false;
    bm_model_init(m);
    /* the ids of the take: tracks 1..16, buses 101 and 102 */
    while (m->n_buses < 2) bm_model_add_bus(m, NULL);
    for (uint32_t t = 0; t < TRACKS; t++) bm_model_add_track(m, NULL, t % 8 == 7 ? 2 : 1, NULL);
    for (uint32_t t = 0; t < TRACKS; t++) m->tracks[t].id = t + 1;
    for (uint32_t b = 0; b < 2; b++) m->buses[b].id = 101 + b;
    m->next_id = 200;
    const int rc = bm_session_create(root, m);
    free(m);
    return rc == BM_OK;
}

BM_TEST(long_take_in_the_arrangement)
{
    if (env_u64("BM_TEST_LONG", 0) == 0) {
        printf("   (the 8 h take in the arrangement view: skipped, runs with BM_TEST_LONG=1 / make test-long)\n");
        return;
    }
    uint64_t seconds = env_u64("BM_LONG_SECONDS", 28800);
    const uint64_t stereo = 1ull << 7 | 1ull << 15;
    const uint64_t byte_rate = 48000ull * 3 * (TRACKS + 2);
    char tmp[BM_PATH_LEN], root[BM_PATH_LEN], dir[BM_PATH_LEN], cache[BM_PATH_LEN], log_path[BM_PATH_LEN];
    BM_REQUIRE(bm_test_tmpdir(tmp, sizeof tmp, "arrlong"));
    bm_path_join(root, sizeof root, tmp, "session");
    take_path(dir, sizeof dir, root, 1);
    bm_path_join(cache, sizeof cache, root, "cache");
    bm_path_join(log_path, sizeof log_path, dir, "automation.bmal");
    uint64_t free_bytes = 0;
    BM_REQUIRE(bm_fs_free_bytes(tmp, &free_bytes) == BM_OK);
    const uint64_t keep = 20ull << 30;
    if (free_bytes < keep + 100 * byte_rate) {
        printf("   SKIPPED: only %.1f GB free in %s\n", (double)free_bytes / 1e9, tmp);
        bm_test_rmtree(tmp);
        return;
    }
    const uint64_t asked = seconds;
    if (seconds * byte_rate > (free_bytes - keep) / 100 * 98) seconds = (free_bytes - keep) / 100 * 98 / byte_rate;
    const uint64_t total = seconds * 48000;
    printf("   %.2f h x %u tracks (%u channels), %.1f GB%s\n", (double)seconds / 3600, (unsigned)TRACKS,
           (unsigned)TRACKS + 2, (double)(seconds * byte_rate) / 1e9, seconds < asked ? "  ** REDUCED: the disk is too small **" : "");
    fflush(stdout);
    BM_REQUIRE(make_session(root));

    rec_engine x;
    BM_REQUIRE(rec_engine_open(&x, TRACKS, stereo, BM_DUMMY_PACE_FAST, total, 0, 0));
    static bm_take_spec spec;
    rec_engine_spec(&x, &spec, dir, 24);
    bm_arrange *a = bm_arrange_create(NULL);
    BM_REQUIRE(a != NULL);
    bm_arrange_state st = { .sample_rate = 48000, .recording_take = 1 };
    bm_strlcpy(st.session_dir, root, sizeof st.session_dir);
    BM_REQUIRE(bm_recorder_start(x.rec, &spec) == BM_OK);
    autogen *g = calloc(1, sizeof *g);
    BM_REQUIRE(g && alw_open(&g->w, dir, 48000, spec.take_uuid, spec.start_unix_ms));
    g->next_key = 0;
    BM_CHECK(rec_engine_transport(&x, BM_CTL_TRANSPORT_RECORD));
    BM_CHECK_EQ_I(x.backend->vt->start(x.backend), BM_OK);
    bm_arrange_update(a, &st);

    /* ---- recording, with the service following and a page looking on ---- */
    const uint64_t t0 = bm_time_ns();
    bm_recorder_stats rs;
    bm_arrange_reply r;
    uint32_t looks = 0, live_wrong = 0;
    double live_worst = 0;
    while (bm_audio_dummy_wait(x.backend, 100) == BM_ERR_TIMEOUT) {
        bm_recorder_get_stats(x.rec, &rs);
        if (rs.error != BM_OK) break;
        autogen_to(g, rs.frames_written);
        memset(&r, 0, sizeof r);
        const double ms = ask_peaks(a, 14, rnd() % 200, 500, &r);
        live_worst = ms > live_worst ? ms : live_worst;
        looks++;
        live_wrong += r.status != 200;
        free(r.body);
    }
    x.backend->vt->stop(x.backend);
    bm_engine_stats es;
    bm_engine_get_stats(x.engine, &es);
    const uint64_t frames = es.transport_frame;
    autogen_to(g, frames);
    BM_CHECK(alw_close(&g->w));
    const uint64_t records = g->w.records;
    BM_CHECK_EQ_I(bm_recorder_stop(x.rec, frames), BM_OK);
    const double write_s = ms_since(t0) / 1000;
    bm_recorder_get_stats(x.rec, &rs);
    BM_CHECK_EQ_U(rs.dropped_blocks, 0);
    BM_CHECK_EQ_U(es.rec_dropped_blocks, 0);
    BM_CHECK_EQ_U(rs.frames_written, total);
    BM_CHECK_EQ_I(rs.error, BM_OK);
    BM_CHECK_EQ_U(live_wrong, 0);
    printf("   recorded in %.1f s (%.0f MB/s, %.0f x real time, ring peak %.0f %%, 0 dropped) with %llu automation records (%.0f MB); "
           "%u looks of a page meanwhile, slowest %.1f ms\n",
           write_s, (double)rs.bytes_written / 1e6 / write_s, (double)seconds / write_s, 100.0 * rs.ring_fill_peak,
           (unsigned long long)records, (double)records * 24 / 1e6, (unsigned)looks, live_worst);
    fflush(stdout);

    /* ---- the rest of the cache, after the recording ---- */
    const uint64_t t1 = bm_time_ns();
    st.recording_take = 0;
    bm_arrange_update(a, &st);
    BM_CHECK(wait_idle(a, 3600));
    printf("   caches complete %.1f s after the stop (recorded this fast, the service cannot keep up: it takes at most "
           "35 x real time)\n", ms_since(t1) / 1000);
    const uint64_t audio = rs.bytes_written, cache_bytes = dir_bytes(cache);
    printf("   peak cache %.1f MB for %.1f GB of audio: %.2f %%\n", (double)cache_bytes / 1e6, (double)audio / 1e9,
           100.0 * (double)cache_bytes / (double)audio);
    BM_CHECK((double)cache_bytes < 0.01 * (double)audio);
    fflush(stdout);

    /* ---- a daemon that has just started ---- */
    bm_arrange_destroy(a);
    a = bm_arrange_create(NULL);
    const uint64_t t2 = bm_time_ns();
    bm_arrange_update(a, &st);
    uint32_t k = 0;
    while ((frames >> k) > 1500) k++;
    double first_ms = 0;
    for (;;) {
        memset(&r, 0, sizeof r);
        bm_arrange_query *q = calloc(1, sizeof *q);
        q->type = BM_ARRANGE_PEAKS;
        q->take = 1;
        q->k = k;
        q->n_cols = 1500;
        q->n_list = TRACKS;
        for (uint32_t t = 0; t < TRACKS; t++) q->track[t] = t + 1;
        const bool ok = ask(a, q, &r);
        free(q);
        first_ms = ms_since(t2);
        if (ok && all_ready(&x, &r, 1500)) break;
        free(r.body);
        if (first_ms > 60000) break;
        bm_sleep_ns(1000000);
    }
    BM_CHECK_EQ_U(wrong_columns(&x, &r, k, 0, 1500, frames), 0);
    printf("   a new daemon: first whole-session waveform of all 16 tracks after %.1f ms (%.0f kB)\n", first_ms, (double)r.len / 1000);
    free(r.body);

    /* ---- every resolution, checked against the formula, timed ---- */
    static const uint32_t ks[] = { 0, 2, 5, 7, 8, 11, 12, 15, 16, 18, 20 };
    uint64_t wrong = 0, cols = 0;
    for (size_t i = 0; i < BM_ARRAY_LEN(ks); i++) {
        double sum = 0, worst = 0;
        size_t len = 0;
        for (int n = 0; n < 12; n++) {
            const uint64_t all = (frames >> ks[i]) + 1;
            const uint64_t first = n == 0 ? 0 : n == 1 && all > 1600 ? all - 1600 : (uint64_t)rnd() * rnd() % all;
            memset(&r, 0, sizeof r);
            const double ms = ask_peaks(a, ks[i], first, 1600, &r);
            sum += ms;
            worst = ms > worst ? ms : worst;
            const uint64_t w = wrong_columns(&x, &r, ks[i], first, 1600, frames);
            wrong += w;
            cols += 1600 * TRACKS;
            len = r.len;
            free(r.body);
        }
        printf("     k = %2u (%7.1f ms a column): 1600 columns of 16 tracks in %5.1f ms on average, worst %5.1f ms, %.0f kB\n",
               (unsigned)ks[i], (double)(1ull << ks[i]) / 48.0, sum / 12, worst, (double)len / 1000);
    }
    BM_CHECK_EQ_U(wrong, 0);
    printf("   %llu columns compared with the formula of the signal: %llu wrong\n", (unsigned long long)cols, (unsigned long long)wrong);
    fflush(stdout);

    /* ---- the automation ---- */
    /* (a service of its own: the one above has had the index since its first
     * answer) */
    size_t bytes;
    bm_arrange_destroy(a);
    a = bm_arrange_create(NULL);
    bm_arrange_update(a, &st);
    const uint64_t t3 = bm_time_ns();
    for (;;) {
        bm_arrange_query *q = calloc(1, sizeof *q);
        q->type = BM_ARRANGE_LAYOUT;
        memset(&r, 0, sizeof r);
        BM_CHECK(ask(a, q, &r));
        free(q);
        bm_json *v = bm_json_parse((char *)r.body, r.len, NULL, 0);
        const char *state = bm_json_str(bm_json_get(bm_json_at(bm_json_get(v, "takes"), 0), "auto"), "");
        const bool ready = !strcmp(state, "ready");
        bm_json_free(v);
        free(r.body);
        if (ready || ms_since(t3) > 600000) break;
        bm_sleep_ns(5 * 1000000ull);
    }
    printf("   automation: index of %llu records ready after %.0f ms, %.1f MB of memory (%.1f %% of the log)\n",
           (unsigned long long)records, ms_since(t3), (double)bm_arrange_index_bytes(a) / 1e6,
           100.0 * (double)bm_arrange_index_bytes(a) / (double)(records * 24));
    for (int n = 0; n < 4; n++) {
        static const uint32_t ka[] = { 20, 16, 12, 6 };
        double ms = 0, worst = 0;
        for (int i = 0; i < 10; i++) {
            const uint64_t all = (frames >> ka[n]) + 1;
            const double one = ask_auto(a, ka[n], i == 0 ? 0 : rnd() % all, 1600, &bytes);
            ms += one;
            worst = one > worst ? one : worst;
        }
        printf("     k = %2u: 1600 columns of 16 sweeping faders in %5.1f ms on average, worst %5.1f ms, %.0f kB\n", (unsigned)ka[n], ms / 10, worst,
               (double)bytes / 1000);
    }
    BM_CHECK(wait_idle(a, 60));
    printf("   memory of this process now (with the engine and the recorder's ring): %.0f MB\n", rss_mb());
    fflush(stdout);
    bm_arrange_destroy(a);

    /* ---- the same in a browser ---- */
    const char *cmd = getenv("BM_ARR_BROWSER");
    if (cmd && *cmd) {
        char line[2 * BM_PATH_LEN];
        snprintf(line, sizeof line, "ARR_SESSION='%s' %s", root, cmd);
        fflush(stdout);
        BM_CHECK_EQ_I(system(line), 0);
    }
    free(g);
    rec_engine_close(&x);
    bm_test_rmtree(tmp);
    BM_CHECK_EQ_I(bm_fs_stat(tmp, NULL), BM_ERR_NOT_FOUND);
}

BM_TEST_MAIN("arr-long", BM_CASE(long_take_in_the_arrangement))
