/*
 * Bus widths, outputs and roles in session.json (docs/SESSION_FORMAT.md 3):
 * a bus's "channels", "outputs" and "role", the master's "outputs";
 * sessions from before them (one "output", or none); what is malformed.
 * And the model's own rules for output lists and for a bus that changes
 * between send bus and mix bus (bm_model.h).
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
    BM_CHECK_EQ_U(a.left, 6);
    /* the master has no channel */
    BM_CHECK(bm_output_ref_set(&a, "", 6) && a.device[0] == '\0' && a.left == 0);
    BM_CHECK(bm_output_ref_set(&b, NULL, 3) && memcmp(&a, &b, sizeof a) == 0);
    /* an id that does not fit is refused, and leaves the master */
    char longid[BM_ID_LEN + 8];
    memset(longid, 'x', sizeof longid - 1);
    longid[sizeof longid - 1] = '\0';
    BM_CHECK(!bm_output_ref_set(&a, longid, 1));
    BM_CHECK(a.device[0] == '\0' && a.left == 0);
}

BM_TEST(a_new_bus_is_stereo_on_the_master)
{
    bm_model *m = calloc(1, sizeof *m);
    BM_REQUIRE(m != NULL);
    bm_model_init(m);
    for (uint32_t i = 0; i < m->n_buses; i++) {
        BM_CHECK_EQ_U(m->buses[i].channels, 2);
        BM_CHECK(!!bm_bus_to_master(&m->buses[i]));
    }
    const int g = bm_model_add_group(m, NULL);
    BM_REQUIRE(g >= 0);
    BM_CHECK_EQ_U(m->buses[g].channels, 2);
    BM_CHECK(!!bm_bus_to_master(&m->buses[g]));
    /* a slot that is used again starts so too */
    m->buses[g].channels = 1;
    bm_output_ref_set(&m->buses[g].outputs[0], "dummy:0", 2);
    BM_REQUIRE(bm_model_remove_bus(m, m->buses[g].id) == BM_OK);
    const int again = bm_model_add_bus(m, NULL);
    BM_REQUIRE(again >= 0);
    BM_CHECK_EQ_U(m->buses[again].channels, 2);
    BM_CHECK(!!bm_bus_to_master(&m->buses[again]));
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
    BM_REQUIRE(bm_output_ref_set(&m->buses[0].outputs[0], "alsa:USB:0", 2));
    BM_REQUIRE(bm_output_ref_set(&m->buses[g].outputs[0], "alsa:USB:0", 6));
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
    /* a list of outputs, each with its two channels */
    const bm_json *l0 = bm_json_get(bm_json_at(buses, 0), "outputs");
    const bm_json *l1 = bm_json_get(bm_json_at(buses, 1), "outputs");
    BM_CHECK_EQ_U(bm_json_len(l0), 1);
    BM_CHECK_EQ_U(bm_json_len(l1), 1);
    BM_CHECK(bm_json_get(bm_json_at(buses, 0), "output") == NULL);
    const bm_json *o0 = bm_json_at(l0, 0), *o1 = bm_json_at(l1, 0);
    BM_CHECK_STR(bm_json_str(bm_json_get(o0, "device"), "?"), "alsa:USB:0");
    BM_CHECK(bm_json_int(bm_json_get(o0, "left"), 0, 99, &v) && v == 2);
    BM_CHECK(bm_json_int(bm_json_get(o0, "right"), 0, 99, &v) && v == 3);
    BM_CHECK_STR(bm_json_str(bm_json_get(o1, "device"), "?"), "");          /* the master */
    bm_json_free(root);
    free(text);

    BM_REQUIRE(bm_session_load(f.dir, f.b) == BM_OK);
    const bm_model *b = f.b;
    BM_CHECK_EQ_U(b->n_buses, 3);
    BM_CHECK_EQ_U(b->buses[0].channels, 1);
    BM_CHECK_EQ_U(b->buses[1].channels, 2);
    BM_CHECK_EQ_U(b->buses[2].channels, 2);
    BM_CHECK_STR(b->buses[0].outputs[0].device, "alsa:USB:0");
    BM_CHECK_EQ_U(b->buses[0].outputs[0].left, 2);
    BM_CHECK(!!bm_bus_to_master(&b->buses[1]));
    BM_CHECK_EQ_U(b->buses[2].outputs[0].left, 6);
    BM_CHECK_EQ_U(b->buses[2].role, BM_BUS_ROLE_GROUP);
    /* what was loaded is what was saved, to the byte: an undo step compares them so */
    BM_CHECK(memcmp(&b->buses[0].outputs[0], &m->buses[0].outputs[0], sizeof m->buses[0].outputs[0]) == 0);
    BM_CHECK(memcmp(&b->buses[1].outputs[0], &m->buses[1].outputs[0], sizeof m->buses[1].outputs[0]) == 0);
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
        BM_CHECK(!!bm_bus_to_master(&b->buses[i]));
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
    BM_CHECK_STR(b->buses[0].outputs[0].device, "alsa:X:0");
    BM_CHECK_EQ_U(b->buses[0].outputs[0].left, 0);
    for (int i = 1; i < 4; i++) {                 /* no card: the master, which has no channel */
        BM_CHECK(!!bm_bus_to_master(&b->buses[i]));
        BM_CHECK_EQ_U(b->buses[i].outputs[0].left, 0);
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
    BM_CHECK(!!bm_bus_to_master(&f.b->buses[0]));
    teardown(&f);
}

BM_TEST(output_lists_follow_their_rules)
{
    bm_output_ref src[BM_STRIP_OUTPUTS + 1], dst[BM_STRIP_OUTPUTS];
    uint8_t n = 9;
    memset(dst, 0x55, sizeof dst);
    /* any two channels of a card; the master has none */
    BM_CHECK(bm_output_ref_set_lr(&src[0], "alsa:USB:0", 7, 2));
    BM_CHECK_EQ_U(src[0].left, 7);
    BM_CHECK_EQ_U(src[0].right, 2);
    BM_CHECK(bm_output_ref_set_lr(&src[1], "", 7, 2) && src[1].left == 0 && src[1].right == 0);
    /* a pair from its first channel */
    BM_CHECK(bm_output_ref_set(&src[2], "alsa:USB:0", 4) && src[2].left == 4 && src[2].right == 5);
    BM_CHECK_EQ_I(bm_output_list_set(dst, &n, src, 3, false), BM_OK);
    BM_CHECK_EQ_U(n, 3);
    BM_CHECK(memcmp(dst, src, 3 * sizeof src[0]) == 0);
    bm_output_ref zero;
    memset(&zero, 0, sizeof zero);
    BM_CHECK(memcmp(&dst[3], &zero, sizeof zero) == 0);      /* the rest zero-filled */
    /* none at all is a list too */
    BM_CHECK_EQ_I(bm_output_list_set(dst, &n, NULL, 0, false), BM_OK);
    BM_CHECK_EQ_U(n, 0);
    BM_CHECK(memcmp(&dst[0], &zero, sizeof zero) == 0);

    /* refused, and nothing touched: the master twice, too many, the master
     * among the master's own, a channel that is none */
    n = 7;
    memset(dst, 0x55, sizeof dst);
    const bm_output_ref before = dst[0];
    src[2] = src[1];
    BM_CHECK_EQ_I(bm_output_list_set(dst, &n, src, 3, false), BM_ERR_INVALID);
    for (uint32_t i = 0; i <= BM_STRIP_OUTPUTS; i++) bm_output_ref_set(&src[i], "alsa:USB:0", (uint16_t)i);
    BM_CHECK_EQ_I(bm_output_list_set(dst, &n, src, BM_STRIP_OUTPUTS + 1, false), BM_ERR_FULL);
    BM_CHECK_EQ_I(bm_output_list_set(dst, &n, src, BM_STRIP_OUTPUTS + 1, true), BM_ERR_FULL);
    bm_output_ref_set(&src[1], "", 0);
    BM_CHECK_EQ_I(bm_output_list_set(dst, &n, src, 2, true), BM_ERR_INVALID);
    bm_output_ref_set_lr(&src[1], "alsa:USB:0", 0, BM_NO_INPUT);
    BM_CHECK_EQ_I(bm_output_list_set(dst, &n, src, 2, false), BM_ERR_INVALID);
    BM_CHECK(n == 7 && memcmp(&dst[0], &before, sizeof before) == 0);
    BM_CHECK_EQ_I(bm_output_list_set(dst, &n, src, 1, true), BM_OK);
    BM_CHECK_EQ_U(n, 1);
}

BM_TEST(a_bus_changes_between_send_and_mix)
{
    bm_model *m = calloc(1, sizeof *m);
    BM_REQUIRE(m != NULL);
    bm_model_init(m);
    BM_REQUIRE(bm_model_add_track(m, NULL, 1, NULL) == 0);
    BM_REQUIRE(bm_model_add_track(m, NULL, 2, NULL) == 1);
    const uint32_t bus = m->buses[0].id, other = m->buses[1].id, t0 = m->tracks[0].id;
    const uint16_t slot = m->buses[0].slot;
    BM_CHECK(!bm_bus_takes_outputs(m->buses[0].role));
    m->tracks[0].sends[slot].level_db = -3.0f;
    m->tracks[0].sends[slot].pre_fader = true;
    m->tracks[1].sends[m->buses[1].slot].level_db = -9.0f;
    /* a mapping of a send into it, of a send into the other bus, of its fader */
    m->n_mappings = 3;
    memset(m->mappings, 0, 3 * sizeof m->mappings[0]);
    m->mappings[0] = (bm_midi_mapping){ .cc = 1, .strip_kind = BM_STRIP_TRACK, .param = BM_PARAM_SEND,
                                        .index = (uint8_t)slot, .strip_id = t0 };
    m->mappings[1] = (bm_midi_mapping){ .cc = 2, .strip_kind = BM_STRIP_TRACK, .param = BM_PARAM_SEND,
                                        .index = (uint8_t)m->buses[1].slot, .strip_id = t0 };
    m->mappings[2] = (bm_midi_mapping){ .cc = 3, .strip_kind = BM_STRIP_BUS, .param = BM_PARAM_GAIN,
                                        .strip_id = bus };
    /* a send bus takes no main outputs */
    BM_CHECK_EQ_I(bm_model_set_group(m, t0, bus), BM_ERR_INVALID);

    const uint32_t rev = m->revision;
    BM_CHECK_EQ_I(bm_model_set_bus_role(m, bus, BM_BUS_ROLE_MIX), BM_OK);
    BM_CHECK_EQ_U(m->revision, rev);
    BM_CHECK_EQ_U(m->buses[0].role, BM_BUS_ROLE_MIX);
    BM_CHECK(bm_bus_takes_outputs(m->buses[0].role) && bm_model_slot_is_group(m, slot));
    BM_CHECK(m->tracks[0].sends[slot].level_db == BM_GAIN_MIN_DB && !m->tracks[0].sends[slot].pre_fader);
    BM_CHECK(m->tracks[1].sends[m->buses[1].slot].level_db == -9.0f);     /* the other bus: untouched */
    BM_CHECK_EQ_U(m->n_mappings, 2);
    BM_CHECK_EQ_U(m->mappings[0].cc, 2);
    BM_CHECK_EQ_U(m->mappings[1].cc, 3);
    float v;
    BM_CHECK_EQ_I(bm_model_get_param(m, BM_STRIP_TRACK, 0, BM_PARAM_SEND, slot, &v), BM_ERR_INVALID);
    /* tracks go to it like to a group, and it has its size */
    BM_CHECK_EQ_I(bm_model_set_group(m, t0, bus), BM_OK);
    BM_CHECK_EQ_I(bm_model_track_group(m, &m->tracks[0]), 0);
    BM_CHECK_EQ_I(bm_model_track_group(m, &m->tracks[1]), -1);
    BM_CHECK_EQ_U(bm_model_group_size(m, 0), 1);

    /* a send bus again: its tracks are on the master, its sends start off */
    BM_CHECK_EQ_I(bm_model_set_bus_role(m, bus, BM_BUS_ROLE_BUS), BM_OK);
    BM_CHECK_EQ_U(m->tracks[0].group_id, 0);
    BM_CHECK(m->tracks[0].sends[slot].level_db == BM_GAIN_MIN_DB);
    BM_CHECK_EQ_I(bm_model_get_param(m, BM_STRIP_TRACK, 0, BM_PARAM_SEND, slot, &v), BM_OK);
    BM_CHECK_EQ_I(bm_model_set_bus_role(m, bus, BM_BUS_ROLE_BUS), BM_OK);  /* as it is: nothing */

    /* a group stays one; no other role; no such bus */
    const int g = bm_model_add_group(m, NULL);
    BM_REQUIRE(g >= 0);
    BM_CHECK_EQ_I(bm_model_set_bus_role(m, m->buses[g].id, BM_BUS_ROLE_MIX), BM_ERR_INVALID);
    BM_CHECK_EQ_I(bm_model_set_bus_role(m, m->buses[g].id, BM_BUS_ROLE_BUS), BM_ERR_INVALID);
    BM_CHECK_EQ_I(bm_model_set_bus_role(m, other, BM_BUS_ROLE_GROUP), BM_ERR_INVALID);
    BM_CHECK_EQ_I(bm_model_set_bus_role(m, 7777, BM_BUS_ROLE_MIX), BM_ERR_NOT_FOUND);
    /* a mix bus that is removed sends its tracks to the master */
    BM_CHECK_EQ_I(bm_model_set_bus_role(m, other, BM_BUS_ROLE_MIX), BM_OK);
    BM_CHECK_EQ_I(bm_model_set_group(m, t0, other), BM_OK);
    BM_CHECK_EQ_I(bm_model_remove_bus(m, other), BM_OK);
    BM_CHECK_EQ_U(m->tracks[0].group_id, 0);
    free(m);
}

BM_TEST(output_lists_roles_and_the_masters_outputs_are_saved_and_loaded)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    bm_model *m = f.a;
    bm_model_init(m);
    BM_REQUIRE(bm_model_add_track(m, NULL, 1, NULL) == 0);
    BM_REQUIRE(bm_model_add_bus(m, "Empty") == 2);
    /* bus 0: the master and two direct outs, a mix bus with a track */
    m->buses[0].n_outputs = 3;
    BM_REQUIRE(bm_output_ref_set_lr(&m->buses[0].outputs[1], "alsa:USB:0", 7, 2));
    BM_REQUIRE(bm_output_ref_set_lr(&m->buses[0].outputs[2], "alsa:USB:0", 4, 4));
    BM_REQUIRE(bm_model_set_bus_role(m, m->buses[0].id, BM_BUS_ROLE_MIX) == BM_OK);
    BM_REQUIRE(bm_model_set_group(m, m->tracks[0].id, m->buses[0].id) == BM_OK);
    m->tracks[0].sends[m->buses[1].slot].level_db = -4.0f;
    /* bus 2: no output at all */
    m->buses[2].n_outputs = 0;
    /* the master: two further outputs */
    m->master.n_outputs = 2;
    BM_REQUIRE(bm_output_ref_set(&m->master.outputs[0], "alsa:USB:0", 2));
    BM_REQUIRE(bm_output_ref_set_lr(&m->master.outputs[1], "alsa:USB:0", 9, 8));
    BM_REQUIRE(bm_session_save(f.dir, m) == BM_OK);

    char *text = NULL;
    size_t len = 0;
    BM_REQUIRE(bm_fs_read_all(f.file, &text, &len, 1 << 20) == BM_OK);
    char err[96];
    bm_json *root = bm_json_parse(text, len, err, sizeof err);
    BM_REQUIRE(root != NULL);
    const bm_json *buses = bm_json_get(root, "buses");
    BM_CHECK_STR(bm_json_str(bm_json_get(bm_json_at(buses, 0), "role"), "?"), "mix");
    BM_CHECK_STR(bm_json_str(bm_json_get(bm_json_at(buses, 1), "role"), "?"), "return");
    BM_CHECK_EQ_U(bm_json_len(bm_json_get(bm_json_at(buses, 0), "outputs")), 3);
    BM_CHECK_EQ_U(bm_json_len(bm_json_get(bm_json_at(buses, 2), "outputs")), 0);
    BM_CHECK(bm_json_typeof(bm_json_get(bm_json_at(buses, 2), "outputs")) == BM_JSON_ARRAY);
    BM_CHECK_EQ_U(bm_json_len(bm_json_get(bm_json_get(root, "master"), "outputs")), 2);
    /* nothing sends to a mix bus: the track has one send, to the other bus */
    const bm_json *sends = bm_json_get(bm_json_at(bm_json_get(root, "tracks"), 0), "sends");
    BM_CHECK_EQ_U(bm_json_len(sends), 2);            /* buses 1 and 2 */
    bm_json_free(root);
    free(text);

    BM_REQUIRE(bm_session_load(f.dir, f.b) == BM_OK);
    const bm_model *b = f.b;
    BM_REQUIRE(b->n_buses == 3 && b->n_tracks == 1);
    BM_CHECK_EQ_U(b->buses[0].role, BM_BUS_ROLE_MIX);
    BM_CHECK_EQ_U(b->buses[0].n_outputs, 3);
    BM_CHECK(bm_bus_to_master(&b->buses[0]));
    BM_CHECK_EQ_U(b->buses[0].outputs[1].left, 7);
    BM_CHECK_EQ_U(b->buses[0].outputs[1].right, 2);
    BM_CHECK(memcmp(b->buses[0].outputs, m->buses[0].outputs, sizeof m->buses[0].outputs) == 0);
    BM_CHECK_EQ_U(b->buses[1].n_outputs, 1);
    BM_CHECK_EQ_U(b->buses[2].n_outputs, 0);
    BM_CHECK(!bm_bus_to_master(&b->buses[2]));
    BM_CHECK_EQ_U(b->tracks[0].group_id, b->buses[0].id);
    BM_CHECK(b->tracks[0].sends[b->buses[1].slot].level_db == -4.0f);
    BM_CHECK_EQ_U(b->master.n_outputs, 2);
    BM_CHECK(memcmp(b->master.outputs, m->master.outputs, sizeof m->master.outputs) == 0);
    teardown(&f);
}

BM_TEST(outputs_of_an_edited_file_are_read_with_care)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    /* "outputs" counts when both are there; "channel" is a pair; a send to
     * a mix bus is left out; no "outputs" of the master: none */
    BM_CHECK_EQ_I(load_text(&f,
        "{\"format\":1,\"next_id\":9,\"buses\":["
        "{\"id\":1,\"name\":\"a\",\"role\":\"mix\",\"output\":{\"device\":\"alsa:X:0\",\"channel\":4},"
        "\"outputs\":[{\"device\":\"alsa:X:0\",\"channel\":2},{\"device\":\"\"}]},"
        "{\"id\":2,\"name\":\"b\",\"outputs\":[]},"
        "{\"id\":4,\"name\":\"c\",\"outputs\":[{\"device\":\"alsa:X:0\",\"left\":6}]}],"
        "\"tracks\":[{\"id\":3,\"name\":\"t\",\"channels\":1,\"group_id\":1,"
        "\"sends\":[{\"bus\":1,\"level\":-3,\"pre\":false}]}],"
        "\"master\":{\"gain\":0,\"mute\":false}}"), BM_OK);
    const bm_model *b = f.b;
    BM_REQUIRE(b->n_buses == 3 && b->n_tracks == 1);
    BM_CHECK_EQ_U(b->buses[2].outputs[0].left, 6);             /* no "right": the next output */
    BM_CHECK_EQ_U(b->buses[2].outputs[0].right, 7);
    BM_CHECK_EQ_U(b->buses[0].n_outputs, 2);
    BM_CHECK_EQ_U(b->buses[0].outputs[0].left, 2);
    BM_CHECK_EQ_U(b->buses[0].outputs[0].right, 3);
    BM_CHECK(bm_bus_to_master(&b->buses[0]));
    BM_CHECK_EQ_U(b->buses[1].n_outputs, 0);
    BM_CHECK_EQ_U(b->tracks[0].group_id, 1);
    BM_CHECK(b->tracks[0].sends[b->buses[0].slot].level_db == BM_GAIN_MIN_DB);
    BM_CHECK_EQ_U(b->master.n_outputs, 0);

    static const char *const bad[] = {
        "\"buses\":[{\"id\":1,\"name\":\"a\",\"outputs\":{}}]",
        "\"buses\":[{\"id\":1,\"name\":\"a\",\"outputs\":[7]}]",
        "\"buses\":[{\"id\":1,\"name\":\"a\",\"outputs\":[{\"device\":\"\"},{\"device\":\"\"}]}]",
        "\"buses\":[{\"id\":1,\"name\":\"a\",\"outputs\":[{\"device\":\"x\",\"left\":1,\"right\":65535}]}]",
        "\"buses\":[{\"id\":1,\"name\":\"a\",\"outputs\":[{\"device\":\"x\",\"left\":-1,\"right\":0}]}]",
        "\"buses\":[{\"id\":1,\"name\":\"a\",\"outputs\":[{},{\"device\":\"x\"},{\"device\":\"x\"},{\"device\":\"x\"},{\"device\":\"x\"}]}]",
        "\"buses\":[{\"id\":1,\"name\":\"a\",\"role\":\"aux\"}]",
        "\"master\":{\"outputs\":7}",
        "\"master\":{\"outputs\":[{\"device\":\"\"}]}",
        "\"master\":{\"outputs\":[{\"device\":\"x\"},{\"device\":\"x\"},{\"device\":\"x\"},{\"device\":\"x\"},{\"device\":\"x\"}]}",
    };
    for (size_t i = 0; i < BM_ARRAY_LEN(bad); i++) {
        char text[512];
        snprintf(text, sizeof text, "{\"format\":1,\"next_id\":9,%s}", bad[i]);
        if (load_text(&f, text) != BM_ERR_FORMAT) {
            BM_CHECK_EQ_I(load_text(&f, text), BM_ERR_FORMAT);
            fprintf(stderr, "      accepted: %s\n", bad[i]);
        }
    }
    teardown(&f);
}

BM_TEST_MAIN("session_buses",
             BM_CASE(output_references_are_zero_filled),
             BM_CASE(a_new_bus_is_stereo_on_the_master),
             BM_CASE(width_and_output_are_saved_and_loaded),
             BM_CASE(a_session_from_before_widths_loads_stereo_on_the_master),
             BM_CASE(parts_of_an_output_may_be_missing),
             BM_CASE(a_malformed_width_or_output_is_damage),
             BM_CASE(output_lists_follow_their_rules),
             BM_CASE(a_bus_changes_between_send_and_mix),
             BM_CASE(output_lists_roles_and_the_masters_outputs_are_saved_and_loaded),
             BM_CASE(outputs_of_an_edited_file_are_read_with_care))
