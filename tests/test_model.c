/* Unit tests for the session model helpers (bm_model.h). */
#include "bm_test.h"

#include "breadmix/bm_model.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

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
    BM_CHECK_EQ_U(m->settings.n_devices, 0);
    BM_CHECK_STR(m->settings.clock_master, "");
    BM_CHECK_EQ_U(m->master.n_outputs, 0);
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

BM_TEST(model_insert_slots)
{
    bm_model *m = malloc(sizeof *m);
    BM_REQUIRE(m != NULL);
    memset(m, 0x5a, sizeof *m);
    bm_model_init(m);
    bm_fx_slot_model zero;
    memset(&zero, 0, sizeof zero);
    BM_CHECK(memcmp(m->master.inserts, &zero, sizeof zero) == 0);
    for (uint32_t b = 0; b < m->n_buses; b++)
        for (uint32_t k = 0; k < BM_INLINE_INSERTS; k++)
            BM_CHECK(memcmp(&m->buses[b].inserts[k], &zero, sizeof zero) == 0);

    /* New strips come with empty slots, also where an old one was. */
    m->tracks[0].inserts[2].type[0] = 'x';
    m->tracks[1].inserts[3].bypass = true;
    const int t = bm_model_add_track(m, "A", 2, NULL);
    BM_REQUIRE(t == 0);
    for (uint32_t k = 0; k < BM_INLINE_INSERTS; k++)
        BM_CHECK(memcmp(&m->tracks[0].inserts[k], &zero, sizeof zero) == 0);
    const int t2 = bm_model_add_track(m, "B", 1, NULL);
    BM_REQUIRE(t2 == 1);
    BM_CHECK(memcmp(&m->tracks[1].inserts[3], &zero, sizeof zero) == 0);

    /* The accessor. */
    BM_CHECK(bm_model_inserts(m, BM_STRIP_TRACK, 1) == m->tracks[1].inserts);
    BM_CHECK(bm_model_inserts(m, BM_STRIP_TRACK, 2) == NULL);
    BM_CHECK(bm_model_inserts(m, BM_STRIP_BUS, 0) == m->buses[0].inserts);
    BM_CHECK(bm_model_inserts(m, BM_STRIP_BUS, m->n_buses) == NULL);
    BM_CHECK(bm_model_inserts(m, BM_STRIP_MASTER, 77) == m->master.inserts);
    BM_CHECK(bm_model_inserts(m, (bm_strip_kind)9, 0) == NULL);
    BM_CHECK(bm_model_inserts_c(m, BM_STRIP_TRACK, 0) == m->tracks[0].inserts);

    /* A slot made for an effect: its name zero-filled, its defaults within
     * range, switches and choices whole. */
    static const bm_fx_param_desc params[] = {
        { "level", "Level", "dB", "lin", "", -12.0f, 12.0f, 3.0f, 0.0f },
        { "on", "On", "", "bool", "", 0.0f, 1.0f, 1.0f, 1.0f },
        { "mode", "Mode", "", "enum", "a,b,c", 0.0f, 2.0f, 2.0f, 1.0f },
        { "odd", "Odd", "", "lin", "", 0.0f, 1.0f, 5.0f, 0.0f },   /* a default out of range */
    };
    static const bm_fx_desc desc = { "toy", "Toy", 4, params };
    bm_fx_slot_model *s = &m->tracks[1].inserts[1];
    memset(s, 0x77, sizeof *s);
    bm_model_insert_init(s, &desc);
    BM_CHECK_STR(s->type, "toy");
    for (size_t i = strlen("toy"); i < sizeof s->type; i++) BM_CHECK(s->type[i] == '\0');
    BM_CHECK(!s->bypass);
    BM_CHECK(s->params[0] == 3.0f && s->params[1] == 1.0f && s->params[2] == 2.0f);
    BM_CHECK(s->params[3] == 1.0f);
    for (uint32_t i = 4; i < BM_FX_MAX_PARAMS; i++) BM_CHECK(s->params[i] == 0.0f);
    BM_CHECK(bm_model_insert_clamp(&desc, 0, 100.0f) == 12.0f);
    BM_CHECK(bm_model_insert_clamp(&desc, 0, -100.0f) == -12.0f);
    BM_CHECK(bm_model_insert_clamp(&desc, 0, 0.3f) == 0.3f);
    BM_CHECK(bm_model_insert_clamp(&desc, 0, nanf("")) == 3.0f);
    BM_CHECK(bm_model_insert_clamp(&desc, 1, 0.4f) == 0.0f);
    BM_CHECK(bm_model_insert_clamp(&desc, 1, 0.5f) == 1.0f);
    BM_CHECK(bm_model_insert_clamp(&desc, 2, 1.4f) == 1.0f);
    BM_CHECK(bm_model_insert_clamp(&desc, 2, 7.0f) == 2.0f);
    bm_model_insert_init(s, NULL);
    BM_CHECK(memcmp(s, &zero, sizeof zero) == 0);

    /* A removed track takes its slots along; the others keep theirs. */
    bm_model_insert_init(&m->tracks[1].inserts[0], &desc);
    BM_CHECK_EQ_I(bm_model_remove_track(m, m->tracks[0].id), BM_OK);
    BM_CHECK_STR(m->tracks[0].name, "B");
    BM_CHECK_STR(m->tracks[0].inserts[0].type, "toy");
    free(m);
}

BM_TEST_MAIN("model",
             BM_CASE(model_defaults),
             BM_CASE(model_tracks_ids_and_slots),
             BM_CASE(model_params),
             BM_CASE(model_buses_and_mappings),
             BM_CASE(model_insert_slots))
