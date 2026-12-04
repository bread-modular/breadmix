/*
 * Groups in the session model (bm_model.h): a bus with BM_BUS_ROLE_GROUP,
 * membership by track id, no sends to a group, ids that are never reused.
 */
#include "bm_test.h"

#include "breadmix/bm_model.h"

#include <stdlib.h>

BM_TEST(a_group_is_a_bus_that_takes_no_sends)
{
    bm_model *m = malloc(sizeof *m);
    BM_REQUIRE(m != NULL);
    bm_model_init(m);
    for (int i = 0; i < 3; i++) BM_REQUIRE(bm_model_add_track(m, NULL, 1, NULL) == i);
    m->tracks[0].sends[2].level_db = -3.0f;          /* left over in the slot to come */
    const uint32_t rev = m->revision;

    const int g = bm_model_add_group(m, NULL);
    BM_REQUIRE(g == 2);
    const bm_bus_model *b = &m->buses[g];
    BM_CHECK_EQ_U(b->role, BM_BUS_ROLE_GROUP);
    BM_CHECK_STR(b->name, "Group 1");
    BM_CHECK_EQ_U(b->slot, 2);
    BM_CHECK_EQ_U(b->id, 6);                         /* 2 buses, 3 tracks before it */
    BM_CHECK(m->revision > rev);
    BM_CHECK(bm_model_slot_is_group(m, 2));
    BM_CHECK(!bm_model_slot_is_group(m, 0));
    BM_CHECK(!bm_model_slot_is_group(m, 5));          /* nothing there */
    BM_CHECK_NEAR(m->tracks[0].sends[2].level_db, BM_GAIN_MIN_DB, 0);
    BM_CHECK_EQ_U(m->buses[0].role, BM_BUS_ROLE_BUS);
    BM_CHECK_EQ_I(bm_model_add_group(m, "Drums"), 3);
    BM_CHECK_STR(m->buses[3].name, "Drums");
    BM_CHECK_EQ_I(bm_model_add_group(m, ""), 4);
    BM_CHECK_STR(m->buses[4].name, "Group 3");

    /* The parameters of a bus; no send of any track to it. */
    float v;
    BM_CHECK(bm_param_applies(BM_STRIP_BUS, BM_PARAM_GAIN));
    BM_CHECK_EQ_I(bm_model_set_param(m, BM_STRIP_BUS, (uint32_t)g, BM_PARAM_GAIN, 0, -4.0f), BM_OK);
    BM_CHECK_EQ_I(bm_model_set_param(m, BM_STRIP_BUS, (uint32_t)g, BM_PARAM_SOLO, 0, 1.0f), BM_OK);
    BM_CHECK_NEAR(m->buses[g].gain_db, -4.0, 0);
    BM_CHECK(m->buses[g].solo);
    BM_CHECK_EQ_I(bm_model_set_param(m, BM_STRIP_TRACK, 0, BM_PARAM_SEND, 2, 0.0f), BM_ERR_INVALID);
    BM_CHECK_EQ_I(bm_model_set_param(m, BM_STRIP_TRACK, 0, BM_PARAM_SEND_PRE, 2, 1.0f), BM_ERR_INVALID);
    BM_CHECK_EQ_I(bm_model_get_param(m, BM_STRIP_TRACK, 0, BM_PARAM_SEND, 2, &v), BM_ERR_INVALID);
    BM_CHECK_EQ_I(bm_model_set_param(m, BM_STRIP_TRACK, 0, BM_PARAM_SEND, 1, -6.0f), BM_OK);

    /* Groups and buses share the slots. */
    BM_CHECK(bm_model_add_bus(m, NULL) >= 0);
    BM_CHECK(bm_model_add_group(m, NULL) >= 0);
    BM_CHECK(bm_model_add_bus(m, NULL) >= 0);
    BM_CHECK_EQ_U(m->n_buses, BM_MAX_BUSES);
    BM_CHECK_EQ_I(bm_model_add_group(m, NULL), BM_ERR_FULL);
    BM_CHECK_EQ_I(bm_model_add_bus(m, NULL), BM_ERR_FULL);
    free(m);
}

BM_TEST(membership_is_by_id_and_exclusive)
{
    bm_model *m = malloc(sizeof *m);
    BM_REQUIRE(m != NULL);
    bm_model_init(m);
    for (int i = 0; i < 4; i++) BM_REQUIRE(bm_model_add_track(m, NULL, 1, NULL) == i);
    const uint32_t t0 = m->tracks[0].id, t2 = m->tracks[2].id, t3 = m->tracks[3].id;
    const int ga = bm_model_add_group(m, "A"), gb = bm_model_add_group(m, "B");
    BM_REQUIRE(ga >= 0 && gb >= 0);
    const uint32_t a = m->buses[ga].id, b = m->buses[gb].id, bus = m->buses[0].id;

    BM_CHECK_EQ_U(m->tracks[0].group_id, 0);          /* new tracks feed the master */
    BM_CHECK_EQ_I(bm_model_track_group(m, &m->tracks[0]), -1);
    const uint32_t rev = m->revision;
    BM_CHECK_EQ_I(bm_model_set_group(m, t0, a), BM_OK);
    BM_CHECK_EQ_I(bm_model_set_group(m, t2, a), BM_OK);
    BM_CHECK_EQ_U(m->revision, rev);
    BM_CHECK_EQ_I(bm_model_track_group(m, &m->tracks[0]), ga);
    BM_CHECK_EQ_U(bm_model_group_size(m, (uint32_t)ga), 2);
    BM_CHECK_EQ_U(bm_model_group_size(m, (uint32_t)gb), 0);
    BM_CHECK_EQ_U(bm_model_group_size(m, 0), 0);      /* a bus has no members */

    /* One group at a time: joining B leaves A. */
    BM_CHECK_EQ_I(bm_model_set_group(m, t0, b), BM_OK);
    BM_CHECK_EQ_U(bm_model_group_size(m, (uint32_t)ga), 1);
    BM_CHECK_EQ_U(bm_model_group_size(m, (uint32_t)gb), 1);
    BM_CHECK_EQ_I(bm_model_set_group(m, t0, 0), BM_OK);
    BM_CHECK_EQ_U(m->tracks[0].group_id, 0);

    /* Errors change nothing. */
    BM_CHECK_EQ_I(bm_model_set_group(m, 999, a), BM_ERR_NOT_FOUND);
    BM_CHECK_EQ_I(bm_model_set_group(m, t3, 999), BM_ERR_NOT_FOUND);
    BM_CHECK_EQ_I(bm_model_set_group(m, t3, bus), BM_ERR_INVALID);   /* a bus is no group */
    BM_CHECK_EQ_I(bm_model_set_group(m, t3, t2), BM_ERR_NOT_FOUND);  /* nor is a track */
    BM_CHECK_EQ_U(m->tracks[3].group_id, 0);

    /* Not by position: moving the display order changes nothing. */
    bm_track_model tmp = m->tracks[0];
    m->tracks[0] = m->tracks[2];
    m->tracks[2] = tmp;
    BM_CHECK_EQ_U(m->tracks[0].group_id, a);
    BM_CHECK_EQ_U(bm_model_group_size(m, (uint32_t)ga), 1);

    /* A member that is removed leaves its group. */
    BM_CHECK_EQ_I(bm_model_remove_track(m, t2), BM_OK);
    BM_CHECK_EQ_U(bm_model_group_size(m, (uint32_t)ga), 0);
    free(m);
}

BM_TEST(a_group_that_is_removed_frees_its_members)
{
    bm_model *m = malloc(sizeof *m);
    BM_REQUIRE(m != NULL);
    bm_model_init(m);
    for (int i = 0; i < 3; i++) BM_REQUIRE(bm_model_add_track(m, NULL, 1, NULL) == i);
    const int g = bm_model_add_group(m, NULL);
    BM_REQUIRE(g >= 0);
    const uint32_t gid = m->buses[g].id;
    const uint16_t slot = m->buses[g].slot;
    for (int i = 0; i < 2; i++) BM_REQUIRE(bm_model_set_group(m, m->tracks[i].id, gid) == BM_OK);
    m->tracks[2].sends[m->buses[1].slot].level_db = -9.0f;
    /* a mapping on the group's fader */
    m->mappings[m->n_mappings++] = (bm_midi_mapping){ "", 0, 7, BM_STRIP_BUS, BM_PARAM_GAIN, 0, gid };

    BM_CHECK_EQ_I(bm_model_remove_bus(m, gid), BM_OK);
    for (int i = 0; i < 3; i++) BM_CHECK_EQ_U(m->tracks[i].group_id, 0);
    BM_CHECK_EQ_U(m->n_mappings, 0);
    BM_CHECK_NEAR(m->tracks[2].sends[m->buses[1].slot].level_db, -9.0, 0);   /* sends stay */
    BM_CHECK_EQ_U(m->n_tracks, 3);                                            /* tracks stay */

    /* The id is not used again; the slot is. */
    const int again = bm_model_add_group(m, NULL);
    BM_REQUIRE(again >= 0);
    BM_CHECK(m->buses[again].id != gid);
    BM_CHECK_EQ_U(m->buses[again].slot, slot);
    BM_CHECK_EQ_U(bm_model_group_size(m, (uint32_t)again), 0);
    /* A group_id that names nothing (an edited file) means the master. */
    m->tracks[0].group_id = gid;
    BM_CHECK_EQ_I(bm_model_track_group(m, &m->tracks[0]), -1);
    free(m);
}

BM_TEST_MAIN("model_groups",
             BM_CASE(a_group_is_a_bus_that_takes_no_sends),
             BM_CASE(membership_is_by_id_and_exclusive),
             BM_CASE(a_group_that_is_removed_frees_its_members))
