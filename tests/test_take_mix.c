/*
 * test_take_mix.c - the edits of a take's mix (bm_take_mix.h): set, take
 * back, the file there and back, damaged and foreign files.
 */
#include "bm_test.h"
#include "bm_test_util.h"

#include "breadmix/bm_platform.h"
#include "breadmix/bm_take_mix.h"

static bm_take_mix mix, other;

#define TRK BM_STRIP_TRACK

BM_TEST(set_and_unset)
{
    mix.n = 0;
    BM_CHECK(bm_take_mix_find(&mix, TRK, 3, BM_PARAM_MUTE, 0) == NULL);
    BM_CHECK_EQ_I(bm_take_mix_set(&mix, TRK, 3, BM_PARAM_MUTE, 0, 1.0f), BM_OK);
    BM_CHECK_EQ_I(bm_take_mix_set(&mix, TRK, 3, BM_PARAM_SEND, 7, -12.0f), BM_OK);
    BM_CHECK_EQ_I(bm_take_mix_set(&mix, TRK, 3, BM_PARAM_SEND, 8, 99.0f), BM_OK);
    BM_CHECK_EQ_I(bm_take_mix_set(&mix, BM_STRIP_BUS, 3, BM_PARAM_MUTE, 0, 0.0f), BM_OK);
    BM_CHECK_EQ_I(bm_take_mix_set(&mix, BM_STRIP_MASTER, 0, BM_PARAM_GAIN, 0, -3.3f), BM_OK);
    BM_CHECK_EQ_I(bm_take_mix_set(&mix, TRK, 3, BM_PARAM_MUTE, 0, 0.0f), BM_OK);
    BM_CHECK_EQ_U(mix.n, 5);
    BM_REQUIRE(bm_take_mix_find(&mix, TRK, 3, BM_PARAM_MUTE, 0) != NULL);
    BM_CHECK_NEAR(bm_take_mix_find(&mix, TRK, 3, BM_PARAM_MUTE, 0)->value, 0.0, 0);
    BM_CHECK_NEAR(bm_take_mix_find(&mix, TRK, 3, BM_PARAM_SEND, 8)->value, BM_GAIN_MAX_DB, 0);

    /* Only what the log holds, and only what the strip has. */
    BM_CHECK_EQ_I(bm_take_mix_set(&mix, TRK, 3, BM_PARAM_REC_ARM, 0, 1.0f), BM_ERR_INVALID);
    BM_CHECK_EQ_I(bm_take_mix_set(&mix, TRK, 3, BM_PARAM_TO_MASTER, 0, 1.0f), BM_ERR_INVALID);
    BM_CHECK_EQ_I(bm_take_mix_set(&mix, BM_STRIP_MASTER, 0, BM_PARAM_SOLO, 0, 1.0f), BM_ERR_INVALID);
    BM_CHECK_EQ_I(bm_take_mix_set(&mix, TRK, 3, BM_PARAM_GAIN, 0, (float)NAN), BM_ERR_INVALID);
    BM_CHECK_EQ_U(mix.n, 5);

    BM_CHECK(bm_take_mix_unset(&mix, TRK, 3, BM_PARAM_SEND, 7));
    BM_CHECK(!bm_take_mix_unset(&mix, TRK, 3, BM_PARAM_SEND, 7));
    BM_CHECK_EQ_U(mix.n, 4);
    BM_CHECK(bm_take_mix_find(&mix, TRK, 3, BM_PARAM_SEND, 8) != NULL);

    mix.n = 0;
    for (uint32_t i = 0; i < BM_TAKE_MIX_MAX; i++)
        if (bm_take_mix_set(&mix, TRK, i + 1, BM_PARAM_GAIN, 0, 0.0f) != BM_OK) break;
    BM_CHECK_EQ_U(mix.n, BM_TAKE_MIX_MAX);
    BM_CHECK_EQ_I(bm_take_mix_set(&mix, TRK, 99999, BM_PARAM_GAIN, 0, 0.0f), BM_ERR_FULL);
    BM_CHECK_EQ_I(bm_take_mix_set(&mix, TRK, 1, BM_PARAM_GAIN, 0, 1.0f), BM_OK);
}

static void write_file(const char *dir, const char *text)
{
    char path[BM_PATH_LEN];
    BM_REQUIRE(bm_path_join(path, sizeof path, dir, BM_TAKE_MIX_FILE));
    BM_REQUIRE(bm_fs_write_atomic(path, text, strlen(text)) == BM_OK);
}

BM_TEST(file)
{
    char dir[BM_PATH_LEN], path[BM_PATH_LEN];
    BM_REQUIRE(bm_test_tmpdir(dir, sizeof dir, "takemix"));
    BM_REQUIRE(bm_path_join(path, sizeof path, dir, BM_TAKE_MIX_FILE));

    /* No file: no edits, and saving none makes none. */
    other.n = 5;
    BM_CHECK_EQ_I(bm_take_mix_load(dir, &other), BM_OK);
    BM_CHECK_EQ_U(other.n, 0);
    BM_CHECK_EQ_I(bm_take_mix_save(dir, &other), BM_OK);
    BM_CHECK_EQ_I(bm_fs_stat(path, NULL), BM_ERR_NOT_FOUND);

    /* A full one, there and back. */
    mix.n = 0;
    for (uint32_t i = 0; i < BM_TAKE_MIX_MAX - 3; i++)
        BM_REQUIRE(bm_take_mix_set(&mix, TRK, 4000000000u + i, BM_PARAM_SEND, 4000000000u + i,
                                   -0.7f * (float)(i % 80)) == BM_OK);
    bm_take_mix_set(&mix, TRK, 1, BM_PARAM_SOLO, 0, 1.0f);
    bm_take_mix_set(&mix, BM_STRIP_BUS, 2, BM_PARAM_PAN, 0, 0.1f);
    bm_take_mix_set(&mix, BM_STRIP_MASTER, 0, BM_PARAM_MUTE, 0, 1.0f);
    BM_CHECK_EQ_I(bm_take_mix_save(dir, &mix), BM_OK);
    BM_CHECK_EQ_I(bm_take_mix_load(dir, &other), BM_OK);
    BM_CHECK_EQ_U(other.n, mix.n);
    uint32_t bad = 0;
    for (uint32_t i = 0; i < mix.n; i++) {
        const bm_mix_edit *a = &mix.edit[i], *b = &other.edit[i];
        bad += a->strip_kind != b->strip_kind || a->param != b->param ||
               a->strip_id != b->strip_id || a->bus_id != b->bus_id || a->value != b->value;
    }
    BM_CHECK_EQ_U(bad, 0);

    /* The last edit taken back: the file goes. */
    mix.n = 0;
    BM_CHECK_EQ_I(bm_take_mix_save(dir, &mix), BM_OK);
    BM_CHECK_EQ_I(bm_fs_stat(path, NULL), BM_ERR_NOT_FOUND);

    /* Entries that make no sense are left out, the others count. */
    write_file(dir, "{\"format\":1,\"more\":1,\"edits\":["
                    "{\"t\":\"track\",\"id\":4,\"p\":\"mute\",\"v\":1},"
                    "{\"t\":\"track\",\"id\":4,\"p\":\"arm\",\"v\":1},"
                    "{\"t\":\"track\",\"p\":\"mute\",\"v\":1},"
                    "{\"t\":\"track\",\"id\":4,\"p\":\"send\",\"v\":1},"
                    "{\"t\":\"track\",\"id\":4,\"p\":\"gain\",\"v\":1e300},"
                    "{\"t\":\"track\",\"id\":4,\"p\":\"gain\",\"v\":\"loud\"},"
                    "{\"t\":\"drum\",\"id\":4,\"p\":\"gain\",\"v\":1},7,null,"
                    "{\"t\":\"master\",\"p\":\"gain\",\"v\":-400}]}");
    BM_CHECK_EQ_I(bm_take_mix_load(dir, &other), BM_OK);
    BM_CHECK_EQ_U(other.n, 2);
    BM_CHECK_NEAR(other.edit[1].value, BM_GAIN_MIN_DB, 0);

    const char *const broken[] = { "", "[]", "{\"format\":1}", "{\"format\":2,\"edits\":[]}",
                                   "{\"format\":1,\"edits\":[{\"t\":\"track\"" };
    for (size_t i = 0; i < BM_ARRAY_LEN(broken); i++) {
        write_file(dir, broken[i]);
        other.n = 5;
        BM_CHECK_EQ_I(bm_take_mix_load(dir, &other), BM_ERR_FORMAT);
        BM_CHECK_EQ_U(other.n, 0);
    }
    bm_test_rmtree(dir);
}

BM_TEST_MAIN("take-mix", BM_CASE(set_and_unset), BM_CASE(file))
