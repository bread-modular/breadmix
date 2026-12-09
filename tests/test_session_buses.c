/*
 * Bus widths and direct outs in session.json (docs/SESSION_FORMAT.md 3): a
 * bus's "channels" and "output"; sessions from before them; what is
 * malformed.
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
    if (!f->a || !f->b || !bm_test_tmpdir(f->root, sizeof f->root, "sessbus")) return false;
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

BM_TEST(output_references_are_zero_filled)
{
    bm_output_ref a, b;
    memset(&a, 0xAA, sizeof a);
    memset(&b, 0x55, sizeof b);
    BM_CHECK(bm_output_ref_set(&a, "alsa:USB:0", 6));
    BM_CHECK(bm_output_ref_set(&b, "alsa:USB:0", 6));
    BM_CHECK(memcmp(&a, &b, sizeof a) == 0);
    BM_CHECK_STR(a.device, "alsa:USB:0");
    BM_CHECK_EQ_U(a.channel, 6);
    /* the master has no channel */
    BM_CHECK(bm_output_ref_set(&a, "", 6) && a.device[0] == '\0' && a.channel == 0);
    BM_CHECK(bm_output_ref_set(&b, NULL, 3) && memcmp(&a, &b, sizeof a) == 0);
    /* an id that does not fit is refused, and leaves the master */
    char longid[BM_ID_LEN + 8];
    memset(longid, 'x', sizeof longid - 1);
    longid[sizeof longid - 1] = '\0';
    BM_CHECK(!bm_output_ref_set(&a, longid, 1));
    BM_CHECK(a.device[0] == '\0' && a.channel == 0);
}

BM_TEST(a_new_bus_is_stereo_on_the_master)
{
    bm_model *m = calloc(1, sizeof *m);
    BM_REQUIRE(m != NULL);
    bm_model_init(m);
    for (uint32_t i = 0; i < m->n_buses; i++) {
        BM_CHECK_EQ_U(m->buses[i].channels, 2);
        BM_CHECK(!bm_bus_is_direct(&m->buses[i]));
    }
    const int g = bm_model_add_group(m, NULL);
    BM_REQUIRE(g >= 0);
    BM_CHECK_EQ_U(m->buses[g].channels, 2);
    BM_CHECK(!bm_bus_is_direct(&m->buses[g]));
    /* a slot that is used again starts so too */
    m->buses[g].channels = 1;
    bm_output_ref_set(&m->buses[g].output, "dummy:0", 2);
    BM_REQUIRE(bm_model_remove_bus(m, m->buses[g].id) == BM_OK);
    const int again = bm_model_add_bus(m, NULL);
    BM_REQUIRE(again >= 0);
    BM_CHECK_EQ_U(m->buses[again].channels, 2);
    BM_CHECK(!bm_bus_is_direct(&m->buses[again]));
    free(m);
}

BM_TEST(width_and_output_are_saved_and_loaded)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    bm_model *m = f.a;
    bm_model_init(m);
    BM_REQUIRE(bm_model_add_track(m, NULL, 1, NULL) == 0);
    const int g = bm_model_add_group(m, "Drums");
    BM_REQUIRE(g == 2);
    m->buses[0].channels = 1;
    BM_REQUIRE(bm_output_ref_set(&m->buses[0].output, "alsa:USB:0", 2));
    BM_REQUIRE(bm_output_ref_set(&m->buses[g].output, "alsa:USB:0", 6));
    BM_REQUIRE(bm_session_save(f.dir, m) == BM_OK);

    char *text = NULL;
    size_t len = 0;
    BM_REQUIRE(bm_fs_read_all(f.file, &text, &len, 1 << 20) == BM_OK);
    char err[96];
    bm_json *root = bm_json_parse(text, len, err, sizeof err);
    BM_REQUIRE(root != NULL);
    const bm_json *buses = bm_json_get(root, "buses");
    int64_t v = -1;
    BM_CHECK(bm_json_int(bm_json_get(bm_json_at(buses, 0), "channels"), 0, 9, &v) && v == 1);
    BM_CHECK(bm_json_int(bm_json_get(bm_json_at(buses, 1), "channels"), 0, 9, &v) && v == 2);
    const bm_json *o0 = bm_json_get(bm_json_at(buses, 0), "output");
    const bm_json *o1 = bm_json_get(bm_json_at(buses, 1), "output");
    BM_CHECK_STR(bm_json_str(bm_json_get(o0, "device"), "?"), "alsa:USB:0");
    BM_CHECK(bm_json_int(bm_json_get(o0, "channel"), 0, 99, &v) && v == 2);
    BM_CHECK_STR(bm_json_str(bm_json_get(o1, "device"), "?"), "");          /* the master */
    bm_json_free(root);
    free(text);

    BM_REQUIRE(bm_session_load(f.dir, f.b) == BM_OK);
    const bm_model *b = f.b;
    BM_CHECK_EQ_U(b->n_buses, 3);
    BM_CHECK_EQ_U(b->buses[0].channels, 1);
    BM_CHECK_EQ_U(b->buses[1].channels, 2);
    BM_CHECK_EQ_U(b->buses[2].channels, 2);
    BM_CHECK_STR(b->buses[0].output.device, "alsa:USB:0");
    BM_CHECK_EQ_U(b->buses[0].output.channel, 2);
    BM_CHECK(!bm_bus_is_direct(&b->buses[1]));
    BM_CHECK_EQ_U(b->buses[2].output.channel, 6);
    BM_CHECK_EQ_U(b->buses[2].role, BM_BUS_ROLE_GROUP);
    /* what was loaded is what was saved, to the byte: an undo step compares them so */
    BM_CHECK(memcmp(&b->buses[0].output, &m->buses[0].output, sizeof m->buses[0].output) == 0);
    BM_CHECK(memcmp(&b->buses[1].output, &m->buses[1].output, sizeof m->buses[1].output) == 0);
    teardown(&f);
}

BM_TEST(a_session_from_before_widths_loads_stereo_on_the_master)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    BM_CHECK_EQ_I(load_text(&f,
        "{\"format\":1,\"next_id\":9,"
        "\"buses\":[{\"id\":1,\"name\":\"Bus 1\"},{\"id\":2,\"name\":\"G\",\"role\":\"group\"}]}"), BM_OK);
    const bm_model *b = f.b;
    BM_CHECK_EQ_U(b->n_buses, 2);
    for (int i = 0; i < 2; i++) {
        BM_CHECK_EQ_U(b->buses[i].channels, 2);
        BM_CHECK(!bm_bus_is_direct(&b->buses[i]));
    }
    teardown(&f);
}

BM_TEST(parts_of_an_output_may_be_missing)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    BM_CHECK_EQ_I(load_text(&f,
        "{\"format\":1,\"next_id\":9,\"buses\":["
        "{\"id\":1,\"name\":\"a\",\"channels\":1,\"output\":{\"device\":\"alsa:X:0\"}},"
        "{\"id\":2,\"name\":\"b\",\"output\":{\"channel\":5}},"
        "{\"id\":3,\"name\":\"c\",\"output\":{\"device\":\"\",\"channel\":5}},"
        "{\"id\":4,\"name\":\"d\",\"output\":{}}]}"), BM_OK);
    const bm_model *b = f.b;
    BM_REQUIRE(b->n_buses == 4);
    BM_CHECK_EQ_U(b->buses[0].channels, 1);
    BM_CHECK_STR(b->buses[0].output.device, "alsa:X:0");
    BM_CHECK_EQ_U(b->buses[0].output.channel, 0);
    for (int i = 1; i < 4; i++) {                 /* no card: the master, which has no channel */
        BM_CHECK(!bm_bus_is_direct(&b->buses[i]));
        BM_CHECK_EQ_U(b->buses[i].output.channel, 0);
    }
    teardown(&f);
}

BM_TEST(a_malformed_width_or_output_is_damage)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    static const char *const bad[] = {
        "\"channels\":0", "\"channels\":3", "\"channels\":\"mono\"", "\"channels\":1.5",
        "\"output\":\"master\"", "\"output\":[]", "\"output\":{\"device\":7}",
        "\"output\":{\"device\":\"alsa:X:0\",\"channel\":-1}",
        "\"output\":{\"device\":\"alsa:X:0\",\"channel\":65535}",
    };
    for (size_t i = 0; i < BM_ARRAY_LEN(bad); i++) {
        char text[256];
        snprintf(text, sizeof text, "{\"format\":1,\"next_id\":9,\"buses\":[{\"id\":1,\"name\":\"a\",%s}]}",
                 bad[i]);
        if (load_text(&f, text) != BM_ERR_FORMAT) {
            BM_CHECK_EQ_I(load_text(&f, text), BM_ERR_FORMAT);
            fprintf(stderr, "      accepted: %s\n", bad[i]);
        }
    }
    /* an id too long for a card is left out with a warning, like a track's input */
    char text[512], longid[BM_ID_LEN + 8];
    memset(longid, 'x', sizeof longid - 1);
    longid[sizeof longid - 1] = '\0';
    snprintf(text, sizeof text,
             "{\"format\":1,\"next_id\":9,\"buses\":[{\"id\":1,\"name\":\"a\","
             "\"output\":{\"device\":\"%s\",\"channel\":2}}]}", longid);
    BM_CHECK_EQ_I(load_text(&f, text), BM_OK);
    BM_CHECK(!bm_bus_is_direct(&f.b->buses[0]));
    teardown(&f);
}

BM_TEST_MAIN("session_buses",
             BM_CASE(output_references_are_zero_filled),
             BM_CASE(a_new_bus_is_stereo_on_the_master),
             BM_CASE(width_and_output_are_saved_and_loaded),
             BM_CASE(a_session_from_before_widths_loads_stereo_on_the_master),
             BM_CASE(parts_of_an_output_may_be_missing),
             BM_CASE(a_malformed_width_or_output_is_damage))
