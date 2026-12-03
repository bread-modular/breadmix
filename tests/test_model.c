/* Unit tests for the session model helpers (bm_model.h). */
#include "bm_test.h"

#include "breadmix/bm_model.h"

#include <stdlib.h>

BM_TEST(model_defaults)
{
    bm_model *m = malloc(sizeof *m);
    BM_REQUIRE(m != NULL);
    bm_model_init(m);
    BM_CHECK_EQ_U(m->n_tracks, 0);
    BM_CHECK_EQ_U(m->n_buses, BM_DEFAULT_BUSES);
    BM_CHECK_STR(m->buses[0].name, "Bus 1");
    BM_CHECK_STR(m->buses[1].name, "Bus 2");
    BM_CHECK_EQ_U(m->settings.sample_rate, 48000);
    BM_CHECK_EQ_U(m->settings.bit_depth, 24);
    BM_CHECK_EQ_U(m->settings.out_left, 0);
    BM_CHECK_EQ_U(m->settings.out_right, 1);
    BM_CHECK_NEAR(m->master.gain_db, 0.0, 0);
    BM_CHECK(m->session_dir[0] == '\0');
    BM_CHECK(m->buses[0].id != m->buses[1].id && m->buses[0].id != 0);
    BM_CHECK(m->buses[0].slot != m->buses[1].slot);
    free(m);
}

BM_TEST(model_tracks_ids_and_slots)
{
    bm_model *m = malloc(sizeof *m);
    BM_REQUIRE(m != NULL);
    bm_model_init(m);
    uint32_t rev = m->revision;

    bm_input_ref in = { "dummy:0", 3 };
    int a = bm_model_add_track(m, "Kick", 1, &in);
    int b = bm_model_add_track(m, NULL, 2, NULL);
    int c = bm_model_add_track(m, "Bass", 1, NULL);
    BM_REQUIRE(a == 0 && b == 1 && c == 2);
    BM_CHECK(m->revision > rev);
    BM_CHECK_EQ_I(bm_model_add_track(m, "bad", 3, NULL), BM_ERR_INVALID);

    const bm_track_model *t = &m->tracks[0];
    BM_CHECK_STR(t->name, "Kick");
    BM_CHECK_STR(m->tracks[1].name, "Track 2");
    BM_CHECK_STR(t->input.device, "dummy:0");
    BM_CHECK_EQ_U(t->input.channel, 3);
    BM_CHECK(t->rec_arm && t->to_master && !t->mute && !t->solo);
    BM_CHECK_EQ_U(t->source, BM_SOURCE_LIVE);
    BM_CHECK_NEAR(t->gain_db, 0.0, 0);
    BM_CHECK_NEAR(t->sends[0].level_db, BM_GAIN_MIN_DB, 0);    /* sends start off */
    BM_CHECK(m->tracks[1].input.device[0] == '\0');

    uint32_t id_a = m->tracks[0].id, id_b = m->tracks[1].id, id_c = m->tracks[2].id;
    BM_CHECK(id_a != id_b && id_b != id_c);
    BM_CHECK_EQ_I(bm_model_find_track(m, id_b), 1);
    BM_CHECK_EQ_I(bm_model_find_track(m, 9999), -1);
    BM_CHECK_EQ_I(bm_model_find_track_slot(m, m->tracks[2].slot), 2);

    /* Removing keeps the others' order and slots; the freed slot is used
     * again, the id never. */
    uint16_t slot_b = m->tracks[1].slot, slot_c = m->tracks[2].slot;
    BM_CHECK_EQ_I(bm_model_remove_track(m, id_b), BM_OK);
    BM_CHECK_EQ_I(bm_model_remove_track(m, id_b), BM_ERR_NOT_FOUND);
    BM_CHECK_EQ_U(m->n_tracks, 2);
    BM_CHECK_EQ_U(m->tracks[1].id, id_c);
    BM_CHECK_EQ_U(m->tracks[1].slot, slot_c);
    int d = bm_model_add_track(m, "New", 1, NULL);
    BM_REQUIRE(d == 2);
    BM_CHECK_EQ_U(m->tracks[2].slot, slot_b);
    BM_CHECK(m->tracks[2].id != id_b && m->tracks[2].id > id_c);

    /* Capacity. */
    while (m->n_tracks < BM_MAX_TRACKS) BM_REQUIRE(bm_model_add_track(m, NULL, 1, NULL) >= 0);
    BM_CHECK_EQ_I(bm_model_add_track(m, NULL, 1, NULL), BM_ERR_FULL);
    bool used[BM_MAX_TRACKS] = { false };
    for (uint32_t i = 0; i < m->n_tracks; i++) {
        BM_REQUIRE(m->tracks[i].slot < BM_MAX_TRACKS);
        BM_CHECK(!used[m->tracks[i].slot]);                    /* slots are unique */
        used[m->tracks[i].slot] = true;
    }
    free(m);
}

BM_TEST(model_params)
{
    bm_model *m = malloc(sizeof *m);
    BM_REQUIRE(m != NULL);
    bm_model_init(m);
    BM_REQUIRE(bm_model_add_track(m, NULL, 1, NULL) == 0);
    uint16_t bus1 = m->buses[1].slot;
    float v = 0.0f;

    /* Which strip has which parameter. */
    BM_CHECK(bm_param_applies(BM_STRIP_TRACK, BM_PARAM_SEND));
    BM_CHECK(!bm_param_applies(BM_STRIP_BUS, BM_PARAM_SEND));
    BM_CHECK(!bm_param_applies(BM_STRIP_MASTER, BM_PARAM_PAN));
    BM_CHECK(!bm_param_applies(BM_STRIP_MASTER, BM_PARAM_SOLO));
    BM_CHECK(bm_param_applies(BM_STRIP_MASTER, BM_PARAM_MUTE));
    BM_CHECK(!bm_param_applies(BM_STRIP_BUS, BM_PARAM_REC_ARM));
    BM_CHECK(!bm_param_applies(BM_STRIP_TRACK, BM_PARAM_COUNT_));

    /* Every track parameter: set, read back; clamped. */
    BM_CHECK_EQ_I(bm_model_set_param(m, BM_STRIP_TRACK, 0, BM_PARAM_GAIN, 0, -7.5f), BM_OK);
    BM_CHECK_EQ_I(bm_model_get_param(m, BM_STRIP_TRACK, 0, BM_PARAM_GAIN, 0, &v), BM_OK);
    BM_CHECK_NEAR(v, -7.5, 0);
    BM_CHECK_EQ_I(bm_model_set_param(m, BM_STRIP_TRACK, 0, BM_PARAM_GAIN, 0, 99.0f), BM_OK);
    BM_CHECK_NEAR(m->tracks[0].gain_db, BM_GAIN_MAX_DB, 0);
    BM_CHECK_EQ_I(bm_model_set_param(m, BM_STRIP_TRACK, 0, BM_PARAM_PAN, 0, -3.0f), BM_OK);
    BM_CHECK_NEAR(m->tracks[0].pan, -1.0, 0);
    BM_CHECK_EQ_I(bm_model_set_param(m, BM_STRIP_TRACK, 0, BM_PARAM_MUTE, 0, 1.0f), BM_OK);
    BM_CHECK(m->tracks[0].mute);
    BM_CHECK_EQ_I(bm_model_set_param(m, BM_STRIP_TRACK, 0, BM_PARAM_SOLO, 0, 0.7f), BM_OK);
    BM_CHECK(m->tracks[0].solo);
    BM_CHECK_EQ_I(bm_model_set_param(m, BM_STRIP_TRACK, 0, BM_PARAM_TO_MASTER, 0, 0.0f), BM_OK);
    BM_CHECK(!m->tracks[0].to_master);
    BM_CHECK_EQ_I(bm_model_set_param(m, BM_STRIP_TRACK, 0, BM_PARAM_REC_ARM, 0, 0.0f), BM_OK);
    BM_CHECK(!m->tracks[0].rec_arm);
    BM_CHECK_EQ_I(bm_model_set_param(m, BM_STRIP_TRACK, 0, BM_PARAM_SOURCE, 0, 1.0f), BM_OK);
    BM_CHECK_EQ_U(m->tracks[0].source, BM_SOURCE_TAKE);
    BM_CHECK_EQ_I(bm_model_get_param(m, BM_STRIP_TRACK, 0, BM_PARAM_SOURCE, 0, &v), BM_OK);
    BM_CHECK_NEAR(v, 1.0, 0);

    /* Sends are per bus slot. */
    BM_CHECK_EQ_I(bm_model_set_param(m, BM_STRIP_TRACK, 0, BM_PARAM_SEND, bus1, -12.0f), BM_OK);
    BM_CHECK_EQ_I(bm_model_set_param(m, BM_STRIP_TRACK, 0, BM_PARAM_SEND_PRE, bus1, 1.0f), BM_OK);
    BM_CHECK_NEAR(m->tracks[0].sends[bus1].level_db, -12.0, 0);
    BM_CHECK(m->tracks[0].sends[bus1].pre_fader);
    BM_CHECK_NEAR(m->tracks[0].sends[m->buses[0].slot].level_db, BM_GAIN_MIN_DB, 0);
    BM_CHECK_EQ_I(bm_model_set_param(m, BM_STRIP_TRACK, 0, BM_PARAM_SEND, 5, 0.0f), BM_ERR_INVALID);
    BM_CHECK_EQ_I(bm_model_set_param(m, BM_STRIP_TRACK, 0, BM_PARAM_SEND, 99, 0.0f), BM_ERR_INVALID);

    /* Bus and master. */
    BM_CHECK_EQ_I(bm_model_set_param(m, BM_STRIP_BUS, 1, BM_PARAM_GAIN, 0, -70.0f), BM_OK);
    BM_CHECK_NEAR(m->buses[1].gain_db, BM_GAIN_MIN_DB, 0);
    BM_CHECK_EQ_I(bm_model_set_param(m, BM_STRIP_BUS, 1, BM_PARAM_SOLO, 0, 1.0f), BM_OK);
    BM_CHECK(m->buses[1].solo && !m->buses[0].solo);
    BM_CHECK_EQ_I(bm_model_set_param(m, BM_STRIP_MASTER, 0, BM_PARAM_GAIN, 0, -1.5f), BM_OK);
    BM_CHECK_NEAR(m->master.gain_db, -1.5, 0);
    BM_CHECK_EQ_I(bm_model_set_param(m, BM_STRIP_MASTER, 0, BM_PARAM_MUTE, 0, 1.0f), BM_OK);
    BM_CHECK(m->master.mute);

    /* What does not exist. */
    BM_CHECK_EQ_I(bm_model_set_param(m, BM_STRIP_MASTER, 0, BM_PARAM_PAN, 0, 0.0f), BM_ERR_INVALID);
    BM_CHECK_EQ_I(bm_model_set_param(m, BM_STRIP_TRACK, 7, BM_PARAM_GAIN, 0, 0.0f), BM_ERR_INVALID);
    BM_CHECK_EQ_I(bm_model_get_param(m, BM_STRIP_BUS, 2, BM_PARAM_GAIN, 0, &v), BM_ERR_INVALID);

    /* Clamping, NaN included. */
    BM_CHECK_NEAR(bm_param_clamp(BM_PARAM_SEND, -200.0f), BM_GAIN_MIN_DB, 0);
    BM_CHECK_NEAR(bm_param_clamp(BM_PARAM_PAN, 2.0f), 1.0, 0);
    BM_CHECK_NEAR(bm_param_clamp(BM_PARAM_MUTE, 0.49f), 0.0, 0);
    BM_CHECK_NEAR(bm_param_clamp(BM_PARAM_GAIN, nanf("")), 0.0, 0);
    free(m);
}

static void add_mapping(bm_model *m, uint8_t kind, uint32_t id, uint8_t param, uint8_t index,
                        uint8_t cc)
{
    bm_midi_mapping *mp = &m->mappings[m->n_mappings++];
    memset(mp, 0, sizeof *mp);
    mp->strip_kind = kind;
    mp->strip_id = id;
    mp->param = param;
    mp->index = index;
    mp->cc = cc;
}

BM_TEST(model_buses_and_mappings)
{
    bm_model *m = malloc(sizeof *m);
    BM_REQUIRE(m != NULL);
    bm_model_init(m);
    BM_REQUIRE(bm_model_add_track(m, NULL, 1, NULL) == 0);
    BM_REQUIRE(bm_model_add_track(m, NULL, 1, NULL) == 1);
    uint32_t t0 = m->tracks[0].id, t1 = m->tracks[1].id;
    uint32_t b0 = m->buses[0].id, b1 = m->buses[1].id;
    uint8_t s0 = (uint8_t)m->buses[0].slot, s1 = (uint8_t)m->buses[1].slot;

    m->tracks[0].sends[s1].level_db = -3.0f;
    add_mapping(m, BM_STRIP_TRACK, t0, BM_PARAM_GAIN, 0, 1);
    add_mapping(m, BM_STRIP_TRACK, t0, BM_PARAM_SEND, s0, 2);
    add_mapping(m, BM_STRIP_TRACK, t1, BM_PARAM_SEND, s1, 3);
    add_mapping(m, BM_STRIP_BUS, b1, BM_PARAM_GAIN, 0, 4);
    add_mapping(m, BM_STRIP_MASTER, 0, BM_PARAM_GAIN, 0, 5);

    /* Removing bus 2 drops its fader mapping and every send into it, and
     * switches those sends off. */
    BM_CHECK_EQ_I(bm_model_remove_bus(m, b1), BM_OK);
    BM_CHECK_EQ_U(m->n_buses, 1);
    BM_CHECK_EQ_U(m->n_mappings, 3);
    BM_CHECK_EQ_U(m->mappings[0].cc, 1);
    BM_CHECK_EQ_U(m->mappings[1].cc, 2);
    BM_CHECK_EQ_U(m->mappings[2].cc, 5);
    BM_CHECK_NEAR(m->tracks[0].sends[s1].level_db, BM_GAIN_MIN_DB, 0);
    BM_CHECK_EQ_I(bm_model_remove_bus(m, b1), BM_ERR_NOT_FOUND);

    /* Removing a track drops its mappings, not the others'. */
    BM_CHECK_EQ_I(bm_model_remove_track(m, t0), BM_OK);
    BM_CHECK_EQ_U(m->n_mappings, 1);
    BM_CHECK_EQ_U(m->mappings[0].cc, 5);

    /* A new bus takes the free slot with a new id; sends into it are off. */
    int nb = bm_model_add_bus(m, "Reverb");
    BM_REQUIRE(nb == 1);
    BM_CHECK_EQ_U(m->buses[1].slot, s1);
    BM_CHECK(m->buses[1].id != b1 && m->buses[1].id != b0);
    BM_CHECK_STR(m->buses[1].name, "Reverb");
    BM_CHECK_EQ_I(bm_model_find_bus(m, b0), 0);
    BM_CHECK_EQ_I(bm_model_find_bus_slot(m, s1), 1);
    while (m->n_buses < BM_MAX_BUSES) BM_REQUIRE(bm_model_add_bus(m, NULL) >= 0);
    BM_CHECK_EQ_I(bm_model_add_bus(m, NULL), BM_ERR_FULL);
    free(m);
}

BM_TEST_MAIN("model",
             BM_CASE(model_defaults),
             BM_CASE(model_tracks_ids_and_slots),
             BM_CASE(model_params),
             BM_CASE(model_buses_and_mappings))
