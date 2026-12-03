/*
 * Unit tests for the source fades (bm_source_fade.h).
 */
#include "bm_test.h"

#include "breadmix/bm_source_fade.h"

BM_TEST(fade_lengths)
{
    BM_CHECK_EQ_U(bm_source_fade_frames(48000), 480);
    BM_CHECK_EQ_U(bm_source_fade_frames(96000), 960);
    BM_CHECK_EQ_U(bm_source_fade_frames(44100), 441);
    BM_CHECK_EQ_U(bm_source_fade_frames(50), 1);
}

BM_TEST(gain_moves_in_a_straight_line_and_stops)
{
    const float step = 1.0f / 480.0f;
    BM_CHECK_NEAR(bm_fade_gain_after(0.0f, 1.0f, step, 1), step, 0);
    BM_CHECK_NEAR(bm_fade_gain_after(0.0f, 1.0f, step, 240), 0.5, 1e-6);
    BM_CHECK(bm_fade_gain_after(0.0f, 1.0f, step, 480) == 1.0f);
    BM_CHECK(bm_fade_gain_after(0.0f, 1.0f, step, 100000) == 1.0f);
    BM_CHECK(bm_fade_gain_after(1.0f, 0.0f, step, 480) == 0.0f);
    BM_CHECK(bm_fade_gain_after(0.25f, 0.0f, step, 500) == 0.0f);
    BM_CHECK(bm_fade_gain_after(0.7f, 0.7f, step, 64) == 0.7f);
    /* In blocks or in one go: the same place. */
    float g = 0.0f;
    for (int b = 0; b < 8; b++) g = bm_fade_gain_after(g, 1.0f, step, 64);
    BM_CHECK(g == 1.0f);
    g = 1.0f;
    for (int b = 0; b < 7; b++) g = bm_fade_gain_after(g, 0.0f, step, 64);
    BM_CHECK_NEAR(g, 1.0 - 448.0 / 480.0, 1e-6);
}

BM_TEST(mix_of_parts)
{
    enum { N = 64 };
    float a[N], b[N], out[N];
    for (int i = 0; i < N; i++) {
        a[i] = 0.5f;
        b[i] = -0.25f + 0.001f * (float)i;
        out[i] = 77.0f;
    }
    const float step = 1.0f / 32.0f;

    /* Nothing to hear: nothing is written. */
    bm_fade_part silent[3] = { { NULL, 1.0f, 1.0f }, { a, 0.0f, 0.0f }, { NULL, 0.5f, 0.0f } };
    BM_CHECK(!bm_fade_mix(out, N, silent, 3, step));
    BM_CHECK(out[0] == 77.0f && out[N - 1] == 77.0f);

    /* A crossfade of 32 samples inside a block of 64. */
    bm_fade_part x[2] = { { a, 1.0f, 0.0f }, { b, 0.0f, 1.0f } };
    BM_REQUIRE(bm_fade_mix(out, N, x, 2, step));
    int bad = 0;
    for (int i = 0; i < N; i++) {
        const float g = i + 1 >= 32 ? 1.0f : (float)(i + 1) / 32.0f;
        if (fabsf(out[i] - (a[i] * (1.0f - g) + b[i] * g)) > 1e-7f) bad++;
    }
    BM_CHECK_EQ_I(bad, 0);
    BM_CHECK(out[31] == b[31] && out[63] == b[63]);       /* at and after the end: exact */

    /* A fade that began in an earlier block goes on from where it was. */
    bm_fade_part y[1] = { { a, 0.75f, 0.0f } };
    BM_REQUIRE(bm_fade_mix(out, N, y, 1, step));
    BM_CHECK_NEAR(out[0], 0.5 * (0.75 - 1.0 / 32.0), 1e-7);
    BM_CHECK_NEAR(out[22], 0.5 * (0.75 - 23.0 / 32.0), 1e-7);
    BM_CHECK(out[23] == 0.0f && out[N - 1] == 0.0f);

    /* A gain that stands still is a plain gain; three parts add up. */
    bm_fade_part z[3] = { { a, 1.0f, 1.0f }, { b, 0.5f, 0.5f }, { a, 0.25f, 0.25f } };
    BM_REQUIRE(bm_fade_mix(out, N, z, 3, step));
    bad = 0;
    for (int i = 0; i < N; i++)
        if (fabsf(out[i] - (a[i] * 1.25f + b[i] * 0.5f)) > 1e-7f) bad++;
    BM_CHECK_EQ_I(bad, 0);
}

BM_TEST_MAIN("srcfade", BM_CASE(fade_lengths), BM_CASE(gain_moves_in_a_straight_line_and_stops),
             BM_CASE(mix_of_parts))
