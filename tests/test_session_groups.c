/*
 * Groups in session.json (docs/SESSION_FORMAT.md 3): a bus's "role", a
 * track's "group_id"; sessions from before groups; references that point at
 * nothing.
 */
#include "bm_test.h"
#include "bm_test_util.h"

#include "breadmix/bm_json.h"
#include "breadmix/bm_session.h"

#include <stdlib.h>

typedef struct fixture {
    char      root[512], dir[600], file[700];
    bm_model *a, *b;
} fixture;

static bool setup(fixture *f)
{
    memset(f, 0, sizeof *f);
    bm_log_set_level((bm_log_level)-1);          /* the warnings and errors are expected */
    f->a = calloc(1, sizeof *f->a);
    f->b = calloc(1, sizeof *f->b);
    if (!f->a || !f->b || !bm_test_tmpdir(f->root, sizeof f->root, "sessgrp")) return false;
    snprintf(f->dir, sizeof f->dir, "%s/s", f->root);
    snprintf(f->file, sizeof f->file, "%s/session.json", f->dir);
    return bm_fs_mkdir_p(f->dir) == BM_OK;
}

static void teardown(fixture *f)
{
    bm_test_rmtree(f->root);
    free(f->a);
    free(f->b);
    bm_log_set_level(BM_LOG_INFO);
}

static int load_text(fixture *f, const char *text)
{
    bm_file *fp = NULL;
    if (bm_file_open(&fp, f->file, BM_FILE_WRITE | BM_FILE_CREATE | BM_FILE_TRUNC) != BM_OK) return BM_ERR_IO;
    const int rc = bm_file_write(fp, text, strlen(text));
    bm_file_close(fp);
    return rc != BM_OK ? rc : bm_session_load(f->dir, f->b);
}

BM_TEST(groups_are_saved_and_loaded)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    bm_model *m = f.a;
    bm_model_init(m);
    for (int i = 0; i < 4; i++) BM_REQUIRE(bm_model_add_track(m, NULL, 1, NULL) == i);
    const int g = bm_model_add_group(m, "Drums");
    BM_REQUIRE(g == 2);
    m->buses[g].gain_db = -4.0f;
    m->buses[g].mute = true;
    const uint32_t gid = m->buses[g].id;
    BM_REQUIRE(bm_model_set_group(m, m->tracks[0].id, gid) == BM_OK);
    BM_REQUIRE(bm_model_set_group(m, m->tracks[3].id, gid) == BM_OK);
    m->tracks[0].sends[m->buses[1].slot].level_db = -7.0f;   /* a member's send stays */
    m->mappings[m->n_mappings++] = (bm_midi_mapping){ "", 1, 7, BM_STRIP_BUS, BM_PARAM_GAIN, 0, gid };
    BM_REQUIRE(bm_session_save(f.dir, m) == BM_OK);

    /* What the file says: the role, the group, no send to the group. */
    char *text = NULL;
    size_t len = 0;
    BM_REQUIRE(bm_fs_read_all(f.file, &text, &len, 1 << 20) == BM_OK);
    char err[96];
    bm_json *root = bm_json_parse(text, len, err, sizeof err);
    BM_REQUIRE(root != NULL);
    const bm_json *buses = bm_json_get(root, "buses"), *tracks = bm_json_get(root, "tracks");
    BM_CHECK_STR(bm_json_str(bm_json_get(bm_json_at(buses, 0), "role"), ""), "return");
    BM_CHECK_STR(bm_json_str(bm_json_get(bm_json_at(buses, 2), "role"), ""), "group");
    int64_t v = -1;
    BM_CHECK(bm_json_int(bm_json_get(bm_json_at(tracks, 0), "group_id"), 0, UINT32_MAX, &v) && v == gid);
    BM_CHECK(bm_json_int(bm_json_get(bm_json_at(tracks, 1), "group_id"), 0, UINT32_MAX, &v) && v == 0);
    const bm_json *sends = bm_json_get(bm_json_at(tracks, 0), "sends");
    BM_CHECK_EQ_U(bm_json_len(sends), 2);                     /* the two buses, not the group */
    for (size_t i = 0; i < bm_json_len(sends); i++)
        BM_CHECK(bm_json_int(bm_json_get(bm_json_at(sends, i), "bus"), 0, UINT32_MAX, &v) && v != gid);
    bm_json_free(root);
    free(text);

    BM_REQUIRE(bm_session_load(f.dir, f.b) == BM_OK);
    const bm_model *b = f.b;
    BM_CHECK_EQ_U(b->n_buses, 3);
    BM_CHECK_EQ_U(b->buses[2].id, gid);
    BM_CHECK_EQ_U(b->buses[2].role, BM_BUS_ROLE_GROUP);
    BM_CHECK_EQ_U(b->buses[0].role, BM_BUS_ROLE_BUS);
    BM_CHECK_STR(b->buses[2].name, "Drums");
    BM_CHECK_NEAR(b->buses[2].gain_db, -4.0, 0);
    BM_CHECK(b->buses[2].mute);
    BM_CHECK_EQ_U(b->tracks[0].group_id, gid);
    BM_CHECK_EQ_U(b->tracks[1].group_id, 0);
    BM_CHECK_EQ_U(b->tracks[3].group_id, gid);
    BM_CHECK_EQ_U(bm_model_group_size(b, 2), 2);
    BM_CHECK_NEAR(b->tracks[0].sends[b->buses[1].slot].level_db, -7.0, 0);
    BM_CHECK_EQ_U(b->n_mappings, 1);
    BM_CHECK_EQ_U(b->mappings[0].strip_id, gid);
    BM_CHECK_EQ_U(b->next_id, m->next_id);
    teardown(&f);
}

BM_TEST(a_session_from_before_groups_loads_as_it_was)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    BM_CHECK_EQ_I(load_text(&f,
        "{\"format\":1,\"next_id\":9,"
        "\"tracks\":[{\"id\":3,\"name\":\"Kick\",\"channels\":1,\"to_master\":true,"
        "             \"sends\":[{\"bus\":1,\"level\":-12,\"pre\":false},{\"bus\":2,\"level\":-60,\"pre\":true}]}],"
        "\"buses\":[{\"id\":1,\"name\":\"Bus 1\"},{\"id\":2,\"name\":\"Bus 2\"}]}"), BM_OK);
    const bm_model *b = f.b;
    BM_CHECK_EQ_U(b->n_buses, 2);
    BM_CHECK_EQ_U(b->buses[0].role, BM_BUS_ROLE_BUS);
    BM_CHECK_EQ_U(b->buses[1].role, BM_BUS_ROLE_BUS);
    BM_CHECK_EQ_U(b->tracks[0].group_id, 0);
    BM_CHECK_NEAR(b->tracks[0].sends[b->buses[0].slot].level_db, -12.0, 0);
    BM_CHECK(b->tracks[0].sends[b->buses[1].slot].pre_fader);
    teardown(&f);
}

BM_TEST(references_that_point_at_nothing_are_left_out)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    /* Track 3 in a bus that is no group, track 4 in a group that is not
     * there, track 5 sends to the group: each of these is left out; a
     * mapping of a send to the group too, one of its fader stays. */
    BM_CHECK_EQ_I(load_text(&f,
        "{\"format\":1,\"next_id\":20,"
        "\"buses\":[{\"id\":1,\"name\":\"Rev\",\"role\":\"return\"},"
        "           {\"id\":2,\"name\":\"Drums\",\"role\":\"group\",\"gain\":-3}],"
        "\"tracks\":[{\"id\":3,\"channels\":1,\"group_id\":1},"
        "            {\"id\":4,\"channels\":1,\"group_id\":17},"
        "            {\"id\":5,\"channels\":1,\"group_id\":2,"
        "             \"sends\":[{\"bus\":2,\"level\":0},{\"bus\":1,\"level\":-6}]}],"
        "\"midi\":{\"mappings\":["
        "   {\"port\":\"\",\"channel\":0,\"cc\":1,\"t\":\"track\",\"id\":5,\"p\":\"send\",\"bus\":2},"
        "   {\"port\":\"\",\"channel\":0,\"cc\":2,\"t\":\"bus\",\"id\":2,\"p\":\"gain\"}]}}"), BM_OK);
    const bm_model *b = f.b;
    BM_CHECK_EQ_U(b->tracks[0].group_id, 0);
    BM_CHECK_EQ_U(b->tracks[1].group_id, 0);
    BM_CHECK_EQ_U(b->tracks[2].group_id, 2);
    BM_CHECK_NEAR(b->tracks[2].sends[b->buses[1].slot].level_db, BM_GAIN_MIN_DB, 0);
    BM_CHECK_NEAR(b->tracks[2].sends[b->buses[0].slot].level_db, -6.0, 0);
    BM_CHECK_EQ_U(b->n_mappings, 1);
    BM_CHECK_EQ_U(b->mappings[0].strip_kind, BM_STRIP_BUS);

    /* A role that is neither: the file is damaged. */
    BM_CHECK_EQ_I(load_text(&f, "{\"format\":1,\"buses\":[{\"id\":1,\"role\":\"vca\"}]}"), BM_ERR_FORMAT);
    BM_CHECK_EQ_I(load_text(&f, "{\"format\":1,\"buses\":[{\"id\":1,\"role\":7}]}"), BM_ERR_FORMAT);
    BM_CHECK_EQ_I(load_text(&f, "{\"format\":1,\"buses\":[{\"id\":1}],"
                                "\"tracks\":[{\"id\":2,\"group_id\":-1}]}"), BM_ERR_FORMAT);
    teardown(&f);
}

BM_TEST_MAIN("session_groups",
             BM_CASE(groups_are_saved_and_loaded),
             BM_CASE(a_session_from_before_groups_loads_as_it_was),
             BM_CASE(references_that_point_at_nothing_are_left_out))
