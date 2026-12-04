/*
 * test_render.c - a take mixed offline (bm_render.h): exact samples, cuts,
 * the end's fade, ranges that are slices of the whole render bit for bit
 * whatever the reads, the order of lane mutes, edits, automation and the
 * controls, stems and solo, errors, and renderers on several threads.
 *
 * That the render is what playback plays is in test_render_playback.c.
 */
#include "bm_test.h"
#include "bm_test_util.h"
#include "test_render_util.h"

#define RATE RT_RATE
#define TAIL (BM_PLAYBACK_TAIL_MS * RATE / 1000u)

static void model_flat(bm_model *m)
{
    for (uint32_t t = 0; t < m->n_tracks; t++) {
        bm_track_model *tm = &m->tracks[t];
        tm->gain_db = 0.0f;
        tm->pan = 0.0f;
        tm->mute = false;
        tm->solo = false;
        tm->to_master = true;
        for (uint32_t k = 0; k < BM_MAX_BUSES; k++) {
            tm->sends[k].level_db = BM_GAIN_MIN_DB;
            tm->sends[k].pre_fader = false;
        }
    }
    m->master.gain_db = 0.0f;
    m->master.mute = false;
}

/* What playback makes of the take's end. */
static float tail(float s, bm_frames_t p, bm_frames_t len)
{
    const bm_frames_t to_end = len - p;
    return to_end < TAIL ? s * ((float)to_end * (1.0f / (float)TAIL)) : s;
}

static uint64_t count_diff(const float *a, const float *b, size_t n, float *worst)
{
    uint64_t d = 0;
    float w = 0.0f;
    for (size_t i = 0; i < n; i++) {
        if (a[i] != b[i] && !(a[i] == 0.0f && b[i] == 0.0f)) d++;
        const float x = fabsf(a[i] - b[i]);
        if (x > w) w = x;
    }
    if (worst) *worst = w;
    return d;
}

/* ---- the samples ----------------------------------------------------------- */

BM_TEST(a_flat_mix_is_the_recorded_signal)
{
    static rt_fixture f;
    BM_REQUIRE(rt_fixture_make(&f, "render-flat", 3, 50000));
    model_flat(f.model);
    f.model->tracks[0].mute = true;
    f.model->tracks[1].mute = true;          /* track 2 alone: stereo, centre = unity */

    bm_render_spec spec = rt_spec(&f, BM_RENDER_MASTER, 0, 0, BM_FRAME_NOW);
    bm_render_info info;
    int rc;
    float *out = rt_render(&spec, 4096, &info, &rc);
    BM_REQUIRE(out != NULL);
    BM_CHECK_EQ_U(info.sample_rate, RATE);
    BM_CHECK_EQ_U(info.channels, 2);
    BM_CHECK_EQ_U(info.frames, 50000);
    BM_CHECK_EQ_U(info.take_length, 50000);
    BM_CHECK_EQ_U(info.n_tracks, 3);
    BM_CHECK_EQ_U(info.n_matched, 3);
    BM_CHECK(!info.has_automation);
    BM_CHECK(info.exact_start);
    const uint32_t id = f.tracks[2].id;
    uint64_t wrong = 0;
    for (bm_frames_t p = 0; p < 50000; p++) {
        if (out[2 * p] != tail(pbt_sample(1, id, 0, p), p, 50000)) wrong++;
        if (out[2 * p + 1] != tail(pbt_sample(1, id, 1, p), p, 50000)) wrong++;
    }
    BM_CHECK_EQ_U(wrong, 0);
    BM_CHECK(out[2 * 49999] != 0.0f || pbt_sample(1, id, 0, 49999) == 0.0f);
    free(out);

    /* A mono track panned hard left: the left side is the signal, the right
     * side nothing. */
    model_flat(f.model);
    f.model->tracks[1].mute = true;
    f.model->tracks[2].mute = true;
    f.model->tracks[0].pan = -1.0f;
    spec = rt_spec(&f, BM_RENDER_MASTER, 0, 1000, 3000);
    out = rt_render(&spec, 300, &info, &rc);
    BM_REQUIRE(out != NULL);
    wrong = 0;
    for (bm_frames_t p = 1000; p < 3000; p++) {
        if (out[2 * (p - 1000)] != pbt_sample(1, f.tracks[0].id, 0, p)) wrong++;
        if (out[2 * (p - 1000) + 1] != 0.0f) wrong++;
    }
    BM_CHECK_EQ_U(wrong, 0);
    free(out);
    rt_fixture_free(&f);
}

BM_TEST(cuts_are_silent_with_playbacks_fades)
{
    static rt_fixture f;
    BM_REQUIRE(rt_fixture_make(&f, "render-cuts", 3, 60000));
    model_flat(f.model);
    f.model->tracks[0].mute = true;
    f.model->tracks[1].mute = true;
    const uint32_t id = f.tracks[2].id;
    bm_edits e;
    bm_edits_init(&e);
    bool changed;
    BM_REQUIRE(bm_edits_cut(&e, (bm_span){ 10000, 20000 }, &id, 1, &changed) == BM_OK);
    uint32_t all[3] = { f.tracks[0].id, f.tracks[1].id, id };
    BM_REQUIRE(bm_edits_cut(&e, (bm_span){ 30000, 30010 }, all, 3, &changed) == BM_OK);
    BM_REQUIRE(bm_edits_save(f.take_dir, &e) == BM_OK);
    bm_span *spans = NULL;
    const int n_spans = bm_edits_spans(&e, id, &spans);
    BM_REQUIRE(n_spans == 2);

    bm_render_spec spec = rt_spec(&f, BM_RENDER_MASTER, 0, 0, BM_FRAME_NOW);
    bm_render_info info;
    int rc;
    float *out = rt_render(&spec, 1500, &info, &rc);
    BM_REQUIRE(out != NULL);
    BM_CHECK_EQ_I(info.edits_error, BM_OK);
    const uint32_t F = bm_playback_cut_fade_frames(RATE);
    BM_CHECK_EQ_U(F, 240);
    float want[2][60000];
    for (uint32_t c = 0; c < 2; c++) {
        for (bm_frames_t p = 0; p < 60000; p++) want[c][p] = pbt_sample(1, id, c, p);
        /* in pieces, as a reader would: the fades depend on the frame only */
        for (bm_frames_t p = 0; p < 60000; p += 777)
            bm_playback_fade_cuts(want[c] + p, p, 60000 - p < 777 ? (uint32_t)(60000 - p) : 777,
                                  spans, n_spans, F);
        bm_playback_fade_tail(want[c], 0, 60000, 60000, TAIL);
    }
    uint64_t wrong = 0, silent = 0, whole = 0;
    for (bm_frames_t p = 0; p < 60000; p++)
        for (uint32_t c = 0; c < 2; c++) {
            const float s = out[2 * p + c];
            if (s != want[c][p]) wrong++;
            if ((p >= 10000 && p < 20000) || (p >= 30000 && p < 30010)) silent += s == 0.0f;
            if (p == 10000 - F - 1 || p == 20000 + F || p == 29000)
                whole += s == pbt_sample(1, id, c, p);
        }
    BM_CHECK_EQ_U(wrong, 0);
    BM_CHECK_EQ_U(silent, 2 * 10010);
    BM_CHECK_EQ_U(whole, 6);
    /* half way through the fade-out */
    BM_CHECK(fabsf(out[2 * (10000 - 120)]) < fabsf(pbt_sample(1, id, 0, 10000 - 120)));
    free(spans);
    bm_edits_free(&e);
    free(out);
    rt_fixture_free(&f);
}

/* ---- ranges --------------------------------------------------------------- */

BM_TEST(a_range_is_the_slice_of_the_whole_render)
{
    static rt_fixture f;
    const bm_frames_t len = 10 * RATE;
    BM_REQUIRE(rt_fixture_make(&f, "render-slices", 5, len));
    rt_random_events(&f, 20261204, 0, len, 2400, -1);
    BM_REQUIRE(rt_write_log(&f, f.take_dir, NULL));
    BM_CHECK(f.n_ev > 300);

    bm_render_spec spec = rt_spec(&f, BM_RENDER_MASTER, 0, 0, BM_FRAME_NOW);
    bm_render_info info;
    int rc;
    float *whole = rt_render(&spec, 8192, &info, &rc);
    BM_REQUIRE(whole != NULL);
    BM_CHECK(info.has_automation);
    BM_CHECK_EQ_I(info.automation_error, BM_OK);
    float peak = 0.0f;
    for (size_t i = 0; i < 2 * (size_t)len; i++) peak = fmaxf(peak, fabsf(whole[i]));
    BM_CHECK(peak > 0.01f);

    /* The same whole, read in other pieces. */
    float *again = rt_render(&spec, 333, NULL, &rc);
    BM_REQUIRE(again != NULL);
    BM_CHECK(memcmp(whole, again, 2 * (size_t)len * sizeof *whole) == 0);
    free(again);

    pbt_rng rng = { 7 };
    uint64_t compared = 0, differ = 0, preroll = 0;
    int inexact = 0;
    for (int k = 0; k < 30; k++) {
        bm_frames_t from, to;
        if (k < 10) {
            /* on a change, one frame before, one after */
            from = f.ev[pbt_below(&rng, f.n_ev)].frame + (bm_frames_t)(k % 3) - 1;
            to = from + 1 + pbt_below(&rng, 20000);
        } else if (k < 14) {
            from = (bm_frames_t)(1 + k % 9) * RT_KEY - (k & 1);           /* on a key frame */
            to = from + 5000;
        } else {
            from = pbt_below(&rng, len - 1);
            to = from + 1 + pbt_below(&rng, len - from - 1);
        }
        if (to > len) to = len;
        if (from >= to) continue;
        const uint32_t chunk = k == 3 ? 1 : 1 + (uint32_t)pbt_below(&rng, 9000);
        if (chunk == 1 && to - from > 3000) to = from + 3000;
        spec = rt_spec(&f, BM_RENDER_MASTER, 0, from, to);
        float *part = rt_render(&spec, chunk, &info, &rc);
        BM_REQUIRE(part != NULL);
        BM_CHECK_EQ_U(info.frames, to - from);
        inexact += !info.exact_start;
        preroll += info.preroll_frames;
        compared += to - from;
        differ += count_diff(part, whole + 2 * from, 2 * (size_t)(to - from), NULL);
        free(part);
    }
    BM_CHECK_EQ_I(inexact, 0);
    BM_CHECK_EQ_U(differ, 0);
    printf("   %llu frames in 30 ranges compared with the whole render: %llu differ; "
           "pre-roll %.1f ms on average, %u changes in the log\n",
           (unsigned long long)compared, (unsigned long long)differ,
           (double)preroll / 30.0 * 1000.0 / RATE, (unsigned)f.n_ev);

    /* Stems are slices too. */
    spec = rt_spec(&f, BM_RENDER_TRACK, f.tracks[2].id, 0, BM_FRAME_NOW);
    float *stem = rt_render(&spec, 4000, NULL, &rc);
    BM_REQUIRE(stem != NULL);
    spec = rt_spec(&f, BM_RENDER_TRACK, f.tracks[2].id, 123457, 300000);
    float *part = rt_render(&spec, 999, NULL, &rc);
    BM_REQUIRE(part != NULL);
    BM_CHECK_EQ_U(count_diff(part, stem + 2 * 123457, 2 * (300000 - 123457), NULL), 0);
    free(part);
    free(stem);
    free(whole);
    rt_fixture_free(&f);
}

BM_TEST(automation_that_never_rests_is_close_and_then_exact)
{
    static rt_fixture f;
    const bm_frames_t len = 13 * RATE;
    BM_REQUIRE(rt_fixture_make(&f, "render-dense", 3, len));
    const int p = rt_param_find(&f, BM_STRIP_TRACK, f.tracks[0].id, BM_PARAM_GAIN, 0);
    rt_random_events(&f, 99, RATE / 2, 12 * RATE, 240, p);        /* a fader ridden for 11.5 s */
    BM_REQUIRE(rt_write_log(&f, f.take_dir, NULL));

    bm_render_spec spec = rt_spec(&f, BM_RENDER_MASTER, 0, 0, BM_FRAME_NOW);
    int rc;
    float *whole = rt_render(&spec, 8192, NULL, &rc);
    BM_REQUIRE(whole != NULL);
    const bm_frames_t from = 11 * RATE + 17;
    spec = rt_spec(&f, BM_RENDER_MASTER, 0, from, len);
    bm_render_info info;
    float *part = rt_render(&spec, 4096, &info, &rc);
    BM_REQUIRE(part != NULL);
    BM_CHECK(!info.exact_start);
    BM_CHECK_EQ_U(info.preroll_frames, (bm_frames_t)BM_RENDER_PREROLL_MS * RATE / 1000u);
    float worst;
    const uint64_t d = count_diff(part, whole + 2 * from, 2 * (size_t)(len - from), &worst);
    BM_CHECK(worst < 1e-5f);
    /* Once the fader rests, exactly the same. */
    const bm_frames_t rest = 12 * RATE + 1000;
    BM_CHECK_EQ_U(count_diff(part + 2 * (rest - from), whole + 2 * rest, 2 * (size_t)(len - rest), NULL), 0);
    printf("   10 s of a fader moved every 2.5 ms on average before the range: %llu samples "
           "differ, by %.3g at most\n", (unsigned long long)d, (double)worst);
    free(part);
    free(whole);
    rt_fixture_free(&f);
}

/* ---- what each parameter is ------------------------------------------------ */

static int g_skip = -1;
static bool skip_one(int p) { return p == g_skip; }

BM_TEST(lane_mutes_edits_automation_and_controls_in_that_order)
{
    static rt_fixture f;
    const bm_frames_t len = 3 * RATE;
    BM_REQUIRE(rt_fixture_make(&f, "render-order", 4, len));
    const uint32_t id0 = f.tracks[0].id;
    const int pg = rt_param_find(&f, BM_STRIP_TRACK, id0, BM_PARAM_GAIN, 0);
    BM_REQUIRE(pg >= 0);
    rt_random_events(&f, 5, 0, len, 1200, -1);
    uint32_t n_pg = 0;
    for (uint32_t i = 0; i < f.n_ev; i++) n_pg += f.ev[i].p == pg;
    BM_CHECK(n_pg > 10);
    static bm_model plain;
    plain = *f.model;
    int rc;

    /* References: the log without track 0's fader, the fader standing at
     * the control's value, or at -9 dB. */
    g_skip = pg;
    BM_REQUIRE(rt_write_log(&f, f.take_dir, skip_one));
    bm_render_spec spec = rt_spec(&f, BM_RENDER_MASTER, 0, 0, BM_FRAME_NOW);
    float *ref_control = rt_render(&spec, 4096, NULL, &rc);
    static bm_model at9;
    at9 = plain;
    at9.tracks[0].gain_db = -9.0f;
    spec.model = &at9;
    float *ref_edit = rt_render(&spec, 4096, NULL, &rc);
    BM_REQUIRE(ref_control && ref_edit);
    BM_CHECK(count_diff(ref_control, ref_edit, 2 * (size_t)len, NULL) > 0);

    BM_REQUIRE(rt_write_log(&f, f.take_dir, NULL));
    spec = rt_spec(&f, BM_RENDER_MASTER, 0, 0, BM_FRAME_NOW);
    float *full = rt_render(&spec, 4096, NULL, &rc);
    BM_REQUIRE(full != NULL);
    BM_CHECK(count_diff(full, ref_control, 2 * (size_t)len, NULL) > 0);

    /* A muted lane follows its control. */
    const bm_lane lane = { BM_STRIP_TRACK, BM_PARAM_GAIN, id0, 0 };
    spec.muted = &lane;
    spec.n_muted = 1;
    float *out = rt_render(&spec, 4096, NULL, &rc);
    BM_REQUIRE(out != NULL);
    BM_CHECK_EQ_U(count_diff(out, ref_control, 2 * (size_t)len, NULL), 0);
    free(out);

    /* An edit holds its value for the whole take ... */
    static bm_take_values tv;
    memset(&tv, 0, sizeof tv);
    tv.take = 1;
    tv.n = 2;
    tv.v[0] = (bm_take_value){ BM_STRIP_TRACK, BM_PARAM_GAIN, BM_TAKE_EDITED, id0, 0, -9.0f };
    /* a recorded value is not an edit */
    tv.v[1] = (bm_take_value){ BM_STRIP_MASTER, BM_PARAM_GAIN, BM_TAKE_RECORDED, 0, 0, -40.0f };
    spec.muted = NULL;
    spec.n_muted = 0;
    spec.take_mix = &tv;
    out = rt_render(&spec, 4096, NULL, &rc);
    BM_REQUIRE(out != NULL);
    BM_CHECK_EQ_U(count_diff(out, ref_edit, 2 * (size_t)len, NULL), 0);
    free(out);

    /* ... unless its lane is muted. */
    spec.muted = &lane;
    spec.n_muted = 1;
    out = rt_render(&spec, 4096, NULL, &rc);
    BM_REQUIRE(out != NULL);
    BM_CHECK_EQ_U(count_diff(out, ref_control, 2 * (size_t)len, NULL), 0);
    free(out);

    /* The take's mix.json, when the edits of another take (or none) are
     * given. */
    static bm_take_mix mix;
    mix.n = 0;
    BM_REQUIRE(bm_take_mix_set(&mix, BM_STRIP_TRACK, id0, BM_PARAM_GAIN, 0, -9.0f) == BM_OK);
    BM_REQUIRE(bm_take_mix_save(f.take_dir, &mix) == BM_OK);
    spec.muted = NULL;
    spec.n_muted = 0;
    tv.take = 2;
    for (int k = 0; k < 2; k++) {
        spec.take_mix = k ? &tv : NULL;
        bm_render_info info;
        out = rt_render(&spec, 4096, &info, &rc);
        BM_REQUIRE(out != NULL);
        BM_CHECK_EQ_I(info.mix_error, BM_OK);
        BM_CHECK_EQ_U(count_diff(out, ref_edit, 2 * (size_t)len, NULL), 0);
        free(out);
    }

    /* Without automation: the controls alone, no edit, no log. */
    spec.take_mix = NULL;
    spec.automation = false;
    float *off = rt_render(&spec, 4096, NULL, &rc);
    BM_REQUIRE(off != NULL);
    char path[BM_PATH_LEN];
    BM_REQUIRE(bm_path_join(path, sizeof path, f.take_dir, "automation.bmal"));
    BM_REQUIRE(bm_fs_remove(path) == BM_OK);
    BM_REQUIRE(bm_path_join(path, sizeof path, f.take_dir, BM_TAKE_MIX_FILE));
    BM_REQUIRE(bm_fs_remove(path) == BM_OK);
    spec.automation = true;
    bm_render_info info;
    out = rt_render(&spec, 4096, &info, &rc);
    BM_REQUIRE(out != NULL);
    BM_CHECK(!info.has_automation);
    BM_CHECK_EQ_I(info.automation_error, BM_OK);
    BM_CHECK_EQ_U(count_diff(out, off, 2 * (size_t)len, NULL), 0);
    BM_CHECK(count_diff(out, full, 2 * (size_t)len, NULL) > 0);
    free(out);
    free(off);
    free(full);
    free(ref_control);
    free(ref_edit);
    rt_fixture_free(&f);
}

/* ---- stems ------------------------------------------------------------------ */

BM_TEST(stems_add_up_to_the_master_and_follow_solo)
{
    static rt_fixture f;
    const bm_frames_t len = 4 * RATE;
    BM_REQUIRE(rt_fixture_make(&f, "render-stems", 5, len));
    /* No sends, no bus and master moves: the master is the tracks' sum. */
    model_flat(f.model);
    f.model->tracks[1].gain_db = -6.0f;
    f.model->tracks[3].to_master = false;
    for (int p = 0; p < f.n_params; p++) {
        if (f.params[p].param == BM_PARAM_SEND) f.initial[p] = BM_GAIN_MIN_DB;
        if (f.params[p].kind == BM_STRIP_MASTER && f.params[p].param == BM_PARAM_GAIN) f.initial[p] = 0.0f;
    }
    rt_random_events(&f, 11, 0, len, 1500, -1);
    uint32_t kept = 0, solos = 0;
    for (uint32_t i = 0; i < f.n_ev; i++) {
        const rt_param *pp = &f.params[f.ev[i].p];
        if (pp->kind != BM_STRIP_TRACK || pp->param == BM_PARAM_SEND) continue;
        solos += pp->param == BM_PARAM_SOLO && f.ev[i].v != 0.0f;
        f.ev[kept++] = f.ev[i];
    }
    f.n_ev = kept;
    BM_CHECK(solos > 0);
    BM_REQUIRE(rt_write_log(&f, f.take_dir, NULL));

    int rc;
    bm_render_spec spec = rt_spec(&f, BM_RENDER_MASTER, 0, 0, BM_FRAME_NOW);
    float *master = rt_render(&spec, 4096, NULL, &rc);
    BM_REQUIRE(master != NULL);
    float *sum = calloc(2 * (size_t)len, sizeof *sum);
    float *stem3 = NULL;
    BM_REQUIRE(sum != NULL);
    for (uint32_t t = 0; t < 5; t++) {
        spec = rt_spec(&f, BM_RENDER_TRACK, f.tracks[t].id, 0, BM_FRAME_NOW);
        bm_render_info info;
        float *stem = rt_render(&spec, 2048, &info, &rc);
        BM_REQUIRE(stem != NULL);
        BM_CHECK_EQ_U(info.n_matched, 5);
        if (t == 3) {
            stem3 = stem;                    /* not to the master: not in the sum */
            continue;
        }
        for (size_t i = 0; i < 2 * (size_t)len; i++) sum[i] += stem[i];
        free(stem);
    }
    float worst;
    count_diff(sum, master, 2 * (size_t)len, &worst);
    BM_CHECK(worst < 1e-6f);
    float peak3 = 0.0f;
    for (size_t i = 0; stem3 && i < 2 * (size_t)len; i++) peak3 = fmaxf(peak3, fabsf(stem3[i]));
    BM_CHECK(peak3 > 0.01f);
    free(stem3);
    printf("   the stems of 4 tracks add up to the master within %.3g; a track that does not go "
           "to the master has a stem all the same\n", (double)worst);

    /* Track 0 soloed for the whole take (an edit): the others' stems are
     * silent, its own is heard, and its mute does not stop it. */
    static bm_take_values tv;
    memset(&tv, 0, sizeof tv);
    tv.take = 1;
    for (uint32_t t = 0; t < 5; t++)
        tv.v[t] = (bm_take_value){ BM_STRIP_TRACK, BM_PARAM_SOLO, BM_TAKE_EDITED, f.tracks[t].id, 0,
                                   t == 0 ? 1.0f : 0.0f };
    tv.n = 5;
    spec = rt_spec(&f, BM_RENDER_TRACK, f.tracks[1].id, 0, BM_FRAME_NOW);
    spec.take_mix = &tv;
    float *other = rt_render(&spec, 4096, NULL, &rc);
    BM_REQUIRE(other != NULL);
    float peak = 0.0f;
    for (size_t i = 0; i < 2 * (size_t)len; i++) peak = fmaxf(peak, fabsf(other[i]));
    BM_CHECK(peak == 0.0f);
    free(other);

    spec.track_id = f.tracks[0].id;
    float *soloed = rt_render(&spec, 4096, NULL, &rc);
    tv.n = 6;
    tv.v[5] = (bm_take_value){ BM_STRIP_TRACK, BM_PARAM_MUTE, BM_TAKE_EDITED, f.tracks[0].id, 0, 1.0f };
    float *muted_soloed = rt_render(&spec, 4096, NULL, &rc);
    tv.v[5].param = BM_PARAM_GAIN;           /* and a plain fader edit, to see a change */
    tv.v[5].value = -20.0f;
    float *quieter = rt_render(&spec, 4096, NULL, &rc);
    BM_REQUIRE(soloed && muted_soloed && quieter);
    peak = 0.0f;
    for (size_t i = 0; i < 2 * (size_t)len; i++) peak = fmaxf(peak, fabsf(soloed[i]));
    BM_CHECK(peak > 0.01f);
    BM_CHECK_EQ_U(count_diff(soloed, muted_soloed, 2 * (size_t)len, NULL), 0);
    BM_CHECK(count_diff(soloed, quieter, 2 * (size_t)len, NULL) > 0);
    free(soloed);
    free(muted_soloed);
    free(quieter);
    free(sum);
    free(master);
    rt_fixture_free(&f);
}

/* ---- errors -------------------------------------------------------------------- */

static int fail_track_reads(void *user, bm_fs_fault *ft)
{
    (void)user;
    return ft->op == BM_FS_OP_READ && strstr(ft->path, "track-") ? BM_ERR_IO : BM_OK;
}

BM_TEST(errors_are_said_and_safe)
{
    static rt_fixture f;
    BM_REQUIRE(rt_fixture_make(&f, "render-errors", 3, 20000));
    rt_random_events(&f, 3, 0, 20000, 2000, -1);
    BM_REQUIRE(rt_write_log(&f, f.take_dir, NULL));
    bm_render *r = (bm_render *)&f;          /* must be overwritten */
    bm_render_info info;

    bm_render_spec spec = rt_spec(&f, BM_RENDER_MASTER, 0, 0, BM_FRAME_NOW);
    BM_CHECK_EQ_I(bm_render_open(NULL, &spec, &info), BM_ERR_INVALID);
    BM_CHECK_EQ_I(bm_render_open(&r, NULL, &info), BM_ERR_INVALID);
    BM_CHECK(r == NULL);
    spec.model = NULL;
    BM_CHECK_EQ_I(bm_render_open(&r, &spec, NULL), BM_ERR_INVALID);
    spec = rt_spec(&f, BM_RENDER_MASTER, 0, 0, BM_FRAME_NOW);
    spec.take = 0;
    BM_CHECK_EQ_I(bm_render_open(&r, &spec, NULL), BM_ERR_INVALID);
    spec.take = 1;
    spec.target = 7;
    BM_CHECK_EQ_I(bm_render_open(&r, &spec, NULL), BM_ERR_INVALID);
    spec = rt_spec(&f, BM_RENDER_MASTER, 0, 500, 500);
    BM_CHECK_EQ_I(bm_render_open(&r, &spec, &info), BM_ERR_INVALID);
    spec.to = 20001;
    BM_CHECK_EQ_I(bm_render_open(&r, &spec, &info), BM_ERR_INVALID);
    BM_CHECK_EQ_U(info.take_length, 20000);                  /* said all the same */
    spec.from = 20000;
    spec.to = BM_FRAME_NOW;
    BM_CHECK_EQ_I(bm_render_open(&r, &spec, NULL), BM_ERR_INVALID);
    spec = rt_spec(&f, BM_RENDER_MASTER, 0, 19999, 20000);    /* the last frame alone */
    BM_REQUIRE(bm_render_open(&r, &spec, &info) == BM_OK);
    float two[4];
    BM_CHECK_EQ_I((int)bm_render_read(r, NULL, 1), BM_ERR_INVALID);
    BM_CHECK_EQ_I((int)bm_render_read(r, two, 0), BM_ERR_INVALID);
    BM_CHECK_EQ_I((int)bm_render_read(r, two, 2), 1);
    BM_CHECK_EQ_I((int)bm_render_read(r, two, 2), 0);
    BM_CHECK_EQ_U(bm_render_position(r), 1);
    bm_render_close(r);
    bm_render_close(NULL);

    spec = rt_spec(&f, BM_RENDER_MASTER, 0, 0, BM_FRAME_NOW);
    spec.take = 2;
    BM_CHECK_EQ_I(bm_render_open(&r, &spec, NULL), BM_ERR_NOT_FOUND);
    spec = rt_spec(&f, BM_RENDER_TRACK, 9999, 0, BM_FRAME_NOW);
    BM_CHECK_EQ_I(bm_render_open(&r, &spec, NULL), BM_ERR_NOT_FOUND);
    static bm_model more;
    more = *f.model;
    const int extra = bm_model_add_track(&more, NULL, 1, NULL);   /* in the model, not in the take */
    BM_REQUIRE(extra >= 0);
    spec.model = &more;
    spec.track_id = more.tracks[extra].id;
    BM_CHECK_EQ_I(bm_render_open(&r, &spec, &info), BM_ERR_NOT_FOUND);
    spec.target = BM_RENDER_MASTER;          /* the master plays it as silence */
    BM_REQUIRE(bm_render_open(&r, &spec, &info) == BM_OK);
    BM_CHECK_EQ_U(info.n_matched, 3);
    bm_render_close(r);

    bm_frames_t frames = 0;
    uint32_t rate = 0;
    BM_CHECK_EQ_I(bm_render_take_length(f.root, 1, &frames, &rate), BM_OK);
    BM_CHECK_EQ_U(frames, 20000);
    BM_CHECK_EQ_U(rate, RATE);
    BM_CHECK_EQ_I(bm_render_take_length(f.root, 3, &frames, &rate), BM_ERR_NOT_FOUND);
    BM_CHECK_EQ_I(bm_render_take_length(NULL, 1, &frames, &rate), BM_ERR_INVALID);

    /* A take still being recorded. */
    BM_REQUIRE(pbt_write_text(f.take_dir, "RECORDING", ""));
    spec = rt_spec(&f, BM_RENDER_MASTER, 0, 0, BM_FRAME_NOW);
    BM_CHECK_EQ_I(bm_render_open(&r, &spec, NULL), BM_ERR_STATE);
    char path[BM_PATH_LEN];
    BM_REQUIRE(bm_path_join(path, sizeof path, f.take_dir, "RECORDING"));
    BM_REQUIRE(bm_fs_remove(path) == BM_OK);

    /* Damaged companions: played as playback plays them, or refused. */
    const char *const files[] = { BM_TAKE_MIX_FILE, BM_EDITS_FILE, "automation.bmal" };
    for (int k = 0; k < 3; k++) {
        BM_REQUIRE(pbt_write_text(f.take_dir, files[k], "{\"format\":1,\"edits\":["));
        spec.strict = false;
        BM_CHECK_EQ_I(bm_render_open(&r, &spec, &info), BM_OK);
        bm_render_close(r);
        BM_CHECK_EQ_I(k == 0 ? info.mix_error : k == 1 ? info.edits_error : info.automation_error,
                      BM_ERR_FORMAT);
        spec.strict = true;
        BM_CHECK_EQ_I(bm_render_open(&r, &spec, &info), BM_ERR_FORMAT);
        BM_REQUIRE(bm_path_join(path, sizeof path, f.take_dir, files[k]));
        BM_REQUIRE(bm_fs_remove(path) == BM_OK);
    }
    /* A track file that take.json names is missing. */
    char name[40];
    snprintf(name, sizeof name, "track-%04u.wav", (unsigned)f.tracks[1].id);
    BM_REQUIRE(bm_path_join(path, sizeof path, f.take_dir, name));
    BM_REQUIRE(bm_fs_remove(path) == BM_OK);
    spec.strict = false;
    BM_CHECK_EQ_I(bm_render_open(&r, &spec, &info), BM_OK);
    BM_CHECK_EQ_U(info.n_unreadable, 1);
    BM_CHECK(strstr(info.problem, name) != NULL);
    bm_render_close(r);
    spec.strict = true;
    BM_CHECK_EQ_I(bm_render_open(&r, &spec, &info), BM_ERR_FORMAT);
    spec.strict = false;

    /* A disk that fails during the render: an error, and it stays one. */
    BM_REQUIRE(bm_render_open(&r, &spec, &info) == BM_OK);
    float *buf = malloc(2 * 4096 * sizeof *buf);
    BM_REQUIRE(buf != NULL);
    BM_CHECK_EQ_I((int)bm_render_read(r, buf, 4096), 4096);
    bm_fs_set_read_hook(fail_track_reads, NULL);
    BM_CHECK_EQ_I((int)bm_render_read(r, buf, 4096), BM_ERR_IO);
    bm_fs_set_read_hook(NULL, NULL);
    BM_CHECK_EQ_I((int)bm_render_read(r, buf, 4096), BM_ERR_IO);
    bm_render_close(r);
    free(buf);
    rt_fixture_free(&f);
}

/* ---- threads -------------------------------------------------------------------- */

typedef struct job {
    const bm_render_spec *spec;
    float *out;
} job;

static void job_main(void *arg)
{
    job *j = arg;
    j->out = rt_render(j->spec, 2000, NULL, NULL);
}

BM_TEST(renderers_on_several_threads_give_the_same_bits)
{
    static rt_fixture f;
    const bm_frames_t len = 2 * RATE;
    BM_REQUIRE(rt_fixture_make(&f, "render-threads", 6, len));
    rt_random_events(&f, 77, 0, len, 1000, -1);
    BM_REQUIRE(rt_write_log(&f, f.take_dir, NULL));
    bm_render_spec master = rt_spec(&f, BM_RENDER_MASTER, 0, 0, BM_FRAME_NOW);
    bm_render_spec stem = rt_spec(&f, BM_RENDER_TRACK, f.tracks[4].id, 1000, len);
    float *want_master = rt_render(&master, 4096, NULL, NULL);
    float *want_stem = rt_render(&stem, 4096, NULL, NULL);
    BM_REQUIRE(want_master && want_stem);

    job jobs[4] = { { &master, NULL }, { &stem, NULL }, { &master, NULL }, { &stem, NULL } };
    bm_thread *th[4];
    for (int i = 0; i < 4; i++) th[i] = bm_thread_create("bm-rtest", BM_PRIO_NORMAL, job_main, &jobs[i]);
    for (int i = 0; i < 4; i++) {
        BM_REQUIRE(th[i] != NULL);
        bm_thread_join(th[i]);
    }
    for (int i = 0; i < 4; i++) {
        BM_REQUIRE(jobs[i].out != NULL);
        const float *want = i % 2 ? want_stem : want_master;
        const size_t n = i % 2 ? 2 * (size_t)(len - 1000) : 2 * (size_t)len;
        BM_CHECK(memcmp(jobs[i].out, want, n * sizeof *want) == 0);
        free(jobs[i].out);
    }
    free(want_master);
    free(want_stem);
    rt_fixture_free(&f);
}

BM_TEST_MAIN("render",
             BM_CASE(a_flat_mix_is_the_recorded_signal),
             BM_CASE(cuts_are_silent_with_playbacks_fades),
             BM_CASE(a_range_is_the_slice_of_the_whole_render),
             BM_CASE(automation_that_never_rests_is_close_and_then_exact),
             BM_CASE(lane_mutes_edits_automation_and_controls_in_that_order),
             BM_CASE(stems_add_up_to_the_master_and_follow_solo),
             BM_CASE(errors_are_said_and_safe),
             BM_CASE(renderers_on_several_threads_give_the_same_bits))
