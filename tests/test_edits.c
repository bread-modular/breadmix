/*
 * What was deleted inside a take (bm_edits.h): the list, its file; and
 * deleting a whole take (bm_session.h).
 */
#include "bm_test.h"
#include "bm_test_util.h"
#include "test_playback_util.h"

#include "breadmix/bm_edits.h"
#include "breadmix/bm_session.h"

/* The cut list as a bit per (track, frame), the slow way. */
#define FRAMES 64u
#define TRACKS 4u

static void brute(const bm_edits *e, bool gone[TRACKS][FRAMES])
{
    memset(gone, 0, TRACKS * sizeof gone[0]);
    for (uint32_t i = 0; i < e->applied; i++)
        for (uint32_t k = 0; k < e->cut[i].n_tracks; k++)
            for (bm_frames_t p = e->cut[i].span.from; p < e->cut[i].span.to; p++)
                gone[e->cut[i].track[k] - 1][p] = true;
}

static void check_spans(const bm_edits *e)
{
    bool gone[TRACKS][FRAMES];
    brute(e, gone);
    for (uint32_t t = 0; t < TRACKS; t++) {
        bool now[FRAMES] = { 0 };
        bm_span *s;
        const int n = bm_edits_spans(e, t + 1, &s);
        BM_CHECK(n >= 0 && (n > 0) == (s != NULL));
        for (int i = 0; i < n; i++) {
            BM_CHECK(s[i].from < s[i].to);
            if (i) BM_CHECK(s[i].from > s[i - 1].to);
            for (bm_frames_t p = s[i].from; p < s[i].to; p++) now[p] = true;
        }
        BM_CHECK(memcmp(now, gone[t], sizeof now) == 0);
        free(s);
    }
}

BM_TEST(cut_undo_redo)
{
    pbt_rng r = { 5 };
    bm_edits e;
    bm_edits_init(&e);
    bool changed;
    uint32_t added = 0, refused = 0;
    for (int round = 0; round < 3000; round++) {
        const uint64_t what = pbt_below(&r, 10);
        bool before[TRACKS][FRAMES], after[TRACKS][FRAMES];
        brute(&e, before);
        const uint32_t n0 = e.n, a0 = e.applied;
        if (what < 4) {
            BM_CHECK_EQ_I(bm_edits_undo(&e), a0 > 0);
            BM_CHECK_EQ_U(e.applied, a0 ? a0 - 1 : 0);
            BM_CHECK_EQ_U(e.n, n0);
        } else if (what < 6) {
            BM_CHECK_EQ_I(bm_edits_redo(&e), a0 < n0);
        } else {
            uint32_t ids[TRACKS], n = 1 + (uint32_t)pbt_below(&r, TRACKS);
            for (uint32_t i = 0; i < n; i++) ids[i] = 1 + (uint32_t)pbt_below(&r, TRACKS);
            bm_span s;
            s.from = pbt_below(&r, FRAMES - 1);
            s.to = s.from + 1 + pbt_below(&r, FRAMES - s.from);
            BM_CHECK_EQ_I(bm_edits_cut(&e, s, ids, n, &changed), BM_OK);
            brute(&e, after);
            /* "changed" says whether anything is gone that was there. */
            BM_CHECK_EQ_I(changed, memcmp(before, after, sizeof before) != 0);
            BM_CHECK_EQ_U(e.applied, a0 + changed);
            if (changed) BM_CHECK_EQ_U(e.n, e.applied);          /* nothing to redo now */
            else BM_CHECK_EQ_U(e.n, n0);
            if (changed) added++; else refused++;
        }
        check_spans(&e);
    }
    BM_CHECK(added > 100 && refused > 20);
    const uint32_t one = 1;
    BM_CHECK_EQ_I(bm_edits_cut(&e, (bm_span){ 5, 5 }, &one, 1, &changed), BM_ERR_INVALID);
    BM_CHECK_EQ_I(bm_edits_cut(&e, (bm_span){ 5, 6 }, &one, 0, &changed), BM_ERR_INVALID);
    bm_edits_free(&e);

    /* The list is bounded. */
    for (uint32_t i = 0; i < BM_EDITS_MAX; i++)
        if (bm_edits_cut(&e, (bm_span){ 2 * i, 2 * i + 1 }, &one, 1, &changed) != BM_OK) BM_CHECK(false);
    BM_CHECK_EQ_I(bm_edits_cut(&e, (bm_span){ 1, 2 }, &one, 1, &changed), BM_ERR_FULL);
    BM_CHECK_EQ_U(e.n, BM_EDITS_MAX);
    bm_edits_free(&e);
}

BM_TEST(the_file)
{
    char dir[BM_PATH_LEN];
    BM_REQUIRE(bm_test_tmpdir(dir, sizeof dir, "edits"));
    bm_edits e, f;
    bool changed;
    const uint32_t ids[3] = { 3, 12345, 4000000000u };
    BM_CHECK_EQ_I(bm_edits_load(dir, &e), BM_OK);                 /* none: no cuts */
    BM_CHECK_EQ_U(e.n, 0);
    BM_CHECK_EQ_I(bm_edits_cut(&e, (bm_span){ 0, 1ull << 40 }, ids, 3, &changed), BM_OK);
    BM_CHECK_EQ_I(bm_edits_cut(&e, (bm_span){ 7, 9 }, ids + 1, 1, &changed), BM_OK);
    BM_CHECK(!changed);
    BM_CHECK_EQ_I(bm_edits_cut(&e, (bm_span){ 1ull << 40, 1ull << 41 }, ids, 1, &changed), BM_OK);
    BM_CHECK(bm_edits_undo(&e));
    BM_CHECK_EQ_I(bm_edits_save(dir, &e), BM_OK);
    BM_CHECK_EQ_I(bm_edits_load(dir, &f), BM_OK);
    BM_CHECK(bm_edits_equal(&e, &f));
    BM_CHECK(f.n == 2 && f.applied == 1);
    BM_CHECK(bm_edits_redo(&f));                                  /* also after a restart */
    BM_CHECK(!bm_edits_equal(&e, &f));
    bm_edits g;
    BM_CHECK(bm_edits_copy(&g, &f) && bm_edits_equal(&g, &f));
    bm_edits_free(&g);
    bm_edits_free(&f);
    bm_edits_free(&e);

    static const char *const bad[] = {
        "", "{", "[]", "{\"format\":2,\"applied\":0,\"cuts\":[]}", "{\"format\":1,\"cuts\":[]}",
        "{\"format\":1,\"applied\":1,\"cuts\":[]}",
        "{\"format\":1,\"applied\":0,\"cuts\":[{\"from\":5,\"to\":5,\"tracks\":[1]}]}",
        "{\"format\":1,\"applied\":0,\"cuts\":[{\"from\":-1,\"to\":5,\"tracks\":[1]}]}",
        "{\"format\":1,\"applied\":0,\"cuts\":[{\"from\":1,\"to\":5,\"tracks\":[]}]}",
        "{\"format\":1,\"applied\":0,\"cuts\":[{\"from\":1,\"to\":5,\"tracks\":[0]}]}",
        "{\"format\":1,\"applied\":0,\"cuts\":[7]}",
    };
    for (size_t i = 0; i < BM_ARRAY_LEN(bad); i++) {
        BM_REQUIRE(pbt_write_text(dir, BM_EDITS_FILE, bad[i]));
        BM_CHECK_EQ_I(bm_edits_load(dir, &f), BM_ERR_FORMAT);
        BM_CHECK(f.n == 0 && f.cut == NULL);
    }
    bm_test_rmtree(dir);
}

BM_TEST(deleting_a_take)
{
    char root[BM_PATH_LEN], dir[BM_PATH_LEN], path[BM_PATH_LEN], trash[BM_PATH_LEN];
    BM_REQUIRE(bm_test_tmpdir(root, sizeof root, "takedel"));
    const pbt_track tracks[2] = { { 3, 1 }, { 4, 2 } };
    for (uint32_t n = 1; n <= 3; n++) {
        char rel[32];
        snprintf(rel, sizeof rel, "takes/%04u", (unsigned)n);
        BM_REQUIRE(bm_path_join(dir, sizeof dir, root, rel));
        BM_REQUIRE(pbt_make_take(dir, n, tracks, 2, 1000, 48000, 24, 1000 * n));
    }
    uint32_t ids[4] = { 0 };
    BM_CHECK_EQ_I(bm_session_take_tracks(dir, ids, 4), 2);
    BM_CHECK(ids[0] == 3 && ids[1] == 4);

    BM_CHECK_EQ_I(bm_session_take_discard(root, 9, trash, sizeof trash), BM_ERR_NOT_FOUND);
    BM_CHECK_EQ_I(bm_session_take_discard(root, 2, trash, sizeof trash), BM_OK);
    /* Gone at once, as a whole. */
    bm_take_entry e[4];
    BM_CHECK_EQ_I(bm_session_list_takes(root, e, 4), 2);
    BM_CHECK(e[0].number == 1 && e[1].number == 3);
    BM_CHECK_EQ_I(bm_fs_stat(trash, NULL), BM_OK);
    BM_CHECK_EQ_I(bm_session_trash_remove(trash), BM_OK);
    BM_CHECK_EQ_I(bm_fs_stat(trash, NULL), BM_ERR_NOT_FOUND);

    /* A crash between the two steps: the next opening cleans up.  A
     * directory in a take is not ours and is not entered. */
    BM_CHECK_EQ_I(bm_session_take_discard(root, 1, trash, sizeof trash), BM_OK);
    bm_session_trash_empty(root);
    BM_CHECK_EQ_I(bm_fs_stat(trash, NULL), BM_ERR_NOT_FOUND);
    BM_REQUIRE(bm_path_join(path, sizeof path, dir, "mine") && bm_fs_mkdir_p(path) == BM_OK);
    BM_REQUIRE(pbt_write_text(path, "notes.txt", "keep"));
    BM_CHECK_EQ_I(bm_session_take_discard(root, 3, trash, sizeof trash), BM_OK);
    bm_log_set_level((bm_log_level)-1);
    BM_CHECK(bm_session_trash_remove(trash) != BM_OK);
    bm_log_set_level(BM_LOG_INFO);
    BM_REQUIRE(bm_path_join(path, sizeof path, trash, "mine/notes.txt"));
    BM_CHECK_EQ_I(bm_fs_stat(path, NULL), BM_OK);
    BM_REQUIRE(bm_path_join(path, sizeof path, trash, "track-0003.wav"));
    BM_CHECK_EQ_I(bm_fs_stat(path, NULL), BM_ERR_NOT_FOUND);
    BM_CHECK_EQ_I(bm_session_list_takes(root, e, 4), 0);
    bm_test_rmtree(root);
}

BM_TEST_MAIN("edits", BM_CASE(cut_undo_redo), BM_CASE(the_file), BM_CASE(deleting_a_take))
