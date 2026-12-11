/*
 * test_session.c - session.json: save, load, compare field by field;
 * defaults, clamping, damaged and truncated files; listing sessions and
 * takes.  The inserts' own cases are in test_session_inserts.c.
 */
#include "bm_test.h"
#include "bm_test_util.h"

#include "breadmix/bm_fx.h"
#include "breadmix/bm_json.h"
#include "breadmix/bm_session.h"

/* Effect `which` of the registry in a slot, every parameter at a value
 * inside its range that is not a round number.  Nothing without effects. */
static void fill_insert(bm_fx_slot_model *s, unsigned which, bool bypass)
{
    memset(s, 0, sizeof *s);
    if (bm_fx_count() == 0) return;
    const bm_fx_desc *d = bm_fx_at(which % bm_fx_count());
    bm_strlcpy(s->type, d->type, sizeof s->type);
    s->bypass = bypass;
    for (unsigned k = 0; k < d->n_params && k < BM_FX_MAX_PARAMS; k++) {
        const bm_fx_param_desc *p = &d->params[k];
        s->params[k] = p->min + (p->max - p->min) * (float)(k + 1) / (float)(d->n_params + 2);
        if (!strcmp(p->kind, "bool") || !strcmp(p->kind, "enum")) s->params[k] = roundf(s->params[k]);
    }
}

static void check_same_inserts(const bm_fx_slot_model *x, const bm_fx_slot_model *y)
{
    for (uint32_t i = 0; i < BM_INLINE_INSERTS; i++) {
        BM_CHECK_STR(x[i].type, y[i].type);
        if (!x[i].type[0]) {
            BM_CHECK(!y[i].bypass);
            continue;
        }
        BM_CHECK(x[i].bypass == y[i].bypass);
        const bm_fx_desc *d = bm_fx_find(x[i].type);
        BM_REQUIRE(d);
        for (unsigned k = 0; k < d->n_params && k < BM_FX_MAX_PARAMS; k++)
            BM_CHECK(x[i].params[k] == y[i].params[k]);
    }
}

/* A model in which every field differs from its default. */
static void fill_model(bm_model *m)
{
    bm_model_init(m);
    m->settings.sample_rate = 96000;
    m->settings.bit_depth = 16;
    m->settings.block_frames = 128;
    m->settings.n_devices = 3;
    bm_strlcpy(m->settings.clock_master, "alsa:Scarlett18i20:0", BM_ID_LEN);
    bm_strlcpy(m->settings.devices[0].id, "alsa:Scarlett18i20:0", BM_ID_LEN);
    bm_strlcpy(m->settings.devices[0].name, "Scarlett 18i20", BM_NAME_LEN);
    m->settings.devices[0].in_channels = 18;
    m->settings.devices[0].out_channels = 10;
    bm_strlcpy(m->settings.devices[1].id, "alsa:UMC1820:0", BM_ID_LEN);
    bm_strlcpy(m->settings.devices[1].name, "UMC1820", BM_NAME_LEN);
    m->settings.devices[1].in_channels = 8;
    bm_strlcpy(m->settings.devices[2].id, "alsa:PCH:0", BM_ID_LEN);
    m->master.n_outputs = 1;
    bm_output_ref_set_lr(&m->master.outputs[0], "alsa:Scarlett18i20:0", 2, 3);

    bm_model_add_bus(m, "Verb \"big\" \xc3\xa9\xe2\x82\xac");
    bm_model_remove_bus(m, m->buses[0].id);       /* slots and order differ now */
    bm_model_add_bus(m, "Delay\\");
    m->buses[0].gain_db = -3.3f;
    m->buses[1].pan = 0.1f;
    m->buses[1].mute = true;
    m->buses[2].solo = true;

    for (int i = 0; i < 5; i++) {
        bm_input_ref in;
        memset(&in, 0, sizeof in);
        if (i != 3) bm_strlcpy(in.device, i & 1 ? "alsa:UMC1820:0" : "alsa:Scarlett18i20:0", BM_ID_LEN);
        in.channel = (uint16_t)(i * 3);
        bm_model_add_track(m, i == 2 ? NULL : "Kick \xf0\x9f\xa5\x81", (uint8_t)(1 + (i & 1)), &in);
    }
    bm_model_remove_track(m, m->tracks[1].id);
    for (uint32_t i = 0; i < m->n_tracks; i++) {
        bm_track_model *t = &m->tracks[i];
        t->gain_db = -0.7f * (float)i;
        t->pan = 0.3f - 0.2f * (float)i;
        t->mute = i == 1;
        t->solo = i == 2;
        t->rec_arm = i != 0;
        t->to_master = i != 3;
        t->source = i == 1 ? BM_SOURCE_TAKE : BM_SOURCE_LIVE;
        for (uint32_t b = 0; b < m->n_buses; b++) {
            t->sends[m->buses[b].slot].level_db = -1.1f * (float)(i + 4 * b);
            t->sends[m->buses[b].slot].pre_fader = ((i + b) & 1) != 0;
        }
    }
    m->master.gain_db = 1.7f;
    m->master.mute = true;
    for (uint32_t i = 0; i < m->n_tracks; i++)
        fill_insert(&m->tracks[i].inserts[i % BM_INLINE_INSERTS], i, (i & 1) != 0);
    fill_insert(&m->tracks[0].inserts[BM_INLINE_INSERTS - 1], 1, true);
    fill_insert(&m->buses[1].inserts[0], 2, false);
    fill_insert(&m->master.inserts[0], 0, true);
    fill_insert(&m->master.inserts[BM_INLINE_INSERTS - 1], 1, false);

    bm_midi_mapping *mp = m->mappings;
    memset(mp, 0, 4 * sizeof *mp);
    bm_strlcpy(mp[0].port, "alsa:nanoKONTROL2:0", BM_ID_LEN);
    mp[0].cc = 16;
    mp[0].strip_kind = BM_STRIP_TRACK;
    mp[0].strip_id = m->tracks[1].id;
    mp[0].param = BM_PARAM_SEND;
    mp[0].index = (uint8_t)m->buses[2].slot;
    mp[1].channel = 15;
    mp[1].cc = 127;
    mp[1].strip_kind = BM_STRIP_MASTER;
    mp[1].param = BM_PARAM_GAIN;
    mp[2].cc = 7;
    mp[2].strip_kind = BM_STRIP_BUS;
    mp[2].strip_id = m->buses[0].id;
    mp[2].param = BM_PARAM_PAN;
    mp[3].cc = 8;
    mp[3].strip_kind = BM_STRIP_TRACK;
    mp[3].strip_id = m->tracks[0].id;
    mp[3].param = BM_PARAM_MUTE;
    m->n_mappings = 4;
    m->next_id = 77;
    bm_strlcpy(m->session_name, "Friday \"rehearsal\"", sizeof m->session_name);
}

/* Compares what the file stores; slots may differ and are translated. */
static void check_same(const bm_model *a, const bm_model *b)
{
    BM_CHECK_STR(a->session_name, b->session_name);
    BM_CHECK_EQ_U(a->next_id, b->next_id);
    const bm_settings *sa = &a->settings, *sb = &b->settings;
    BM_CHECK_EQ_U(sa->sample_rate, sb->sample_rate);
    BM_CHECK_EQ_U(sa->bit_depth, sb->bit_depth);
    BM_CHECK_EQ_U(sa->block_frames, sb->block_frames);
    BM_CHECK_STR(sa->clock_master, sb->clock_master);
    BM_CHECK_EQ_U(sa->n_devices, sb->n_devices);
    for (uint32_t i = 0; i < sa->n_devices; i++) {
        BM_CHECK_STR(sa->devices[i].id, sb->devices[i].id);
        BM_CHECK_STR(sa->devices[i].name, sb->devices[i].name);
        BM_CHECK_EQ_U(sa->devices[i].in_channels, sb->devices[i].in_channels);
        BM_CHECK_EQ_U(sa->devices[i].out_channels, sb->devices[i].out_channels);
    }

    BM_REQUIRE(a->n_buses == b->n_buses);
    for (uint32_t i = 0; i < a->n_buses; i++) {
        const bm_bus_model *x = &a->buses[i], *y = &b->buses[i];
        BM_CHECK_EQ_U(x->id, y->id);
        BM_CHECK_EQ_U(y->slot, i);
        BM_CHECK_STR(x->name, y->name);
        BM_CHECK(x->gain_db == y->gain_db && x->pan == y->pan);
        BM_CHECK(x->mute == y->mute && x->solo == y->solo);
        check_same_inserts(x->inserts, y->inserts);
    }
    BM_REQUIRE(a->n_tracks == b->n_tracks);
    for (uint32_t i = 0; i < a->n_tracks; i++) {
        const bm_track_model *x = &a->tracks[i], *y = &b->tracks[i];
        BM_CHECK_EQ_U(x->id, y->id);
        BM_CHECK_EQ_U(y->slot, i);
        BM_CHECK_EQ_U(x->channels, y->channels);
        BM_CHECK_EQ_U(x->source, y->source);
        BM_CHECK_STR(x->name, y->name);
        BM_CHECK_STR(x->input.device, y->input.device);
        BM_CHECK_EQ_U(x->input.channel, y->input.channel);
        BM_CHECK(x->gain_db == y->gain_db && x->pan == y->pan);
        BM_CHECK(x->mute == y->mute && x->solo == y->solo);
        BM_CHECK(x->rec_arm == y->rec_arm && x->to_master == y->to_master);
        for (uint32_t k = 0; k < a->n_buses; k++) {
            const bm_send_model *p = &x->sends[a->buses[k].slot], *q = &y->sends[b->buses[k].slot];
            BM_CHECK(p->level_db == q->level_db && p->pre_fader == q->pre_fader);
        }
        check_same_inserts(x->inserts, y->inserts);
    }
    BM_CHECK(a->master.gain_db == b->master.gain_db && a->master.mute == b->master.mute);
    check_same_inserts(a->master.inserts, b->master.inserts);

    BM_REQUIRE(a->n_mappings == b->n_mappings);
    for (uint32_t i = 0; i < a->n_mappings; i++) {
        const bm_midi_mapping *x = &a->mappings[i], *y = &b->mappings[i];
        BM_CHECK_STR(x->port, y->port);
        BM_CHECK(x->channel == y->channel && x->cc == y->cc);
        BM_CHECK(x->strip_kind == y->strip_kind && x->param == y->param);
        BM_CHECK_EQ_U(x->strip_id, y->strip_id);
        if (x->param == BM_PARAM_SEND)
            BM_CHECK_EQ_U(a->buses[bm_model_find_bus_slot(a, x->index)].id,
                          b->buses[bm_model_find_bus_slot(b, y->index)].id);
    }
}

typedef struct fixture {
    char      root[512], dir[600], file[700];
    bm_model *a, *b;
} fixture;

static bool setup(fixture *f)
{
    memset(f, 0, sizeof *f);
    f->a = calloc(1, sizeof *f->a);
    f->b = calloc(1, sizeof *f->b);
    if (!f->a || !f->b || !bm_test_tmpdir(f->root, sizeof f->root, "session")) return false;
    snprintf(f->dir, sizeof f->dir, "%s/Friday", f->root);
    snprintf(f->file, sizeof f->file, "%s/session.json", f->dir);
    return true;
}

static void teardown(fixture *f)
{
    bm_test_rmtree(f->root);
    free(f->a);
    free(f->b);
}

static void put_file(const char *path, const char *text, size_t len)
{
    bm_file *f = NULL;
    BM_REQUIRE(bm_file_open(&f, path, BM_FILE_WRITE | BM_FILE_CREATE | BM_FILE_TRUNC) == BM_OK);
    BM_CHECK_EQ_I(bm_file_write(f, text, len), BM_OK);
    bm_file_close(f);
}

/* Loads `text` as a session.json. */
static int load_text(fixture *f, const char *text)
{
    bm_fs_mkdir_p(f->dir);
    put_file(f->file, text, strlen(text));
    return bm_session_load(f->dir, f->b);
}

BM_TEST(save_and_load)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    fill_model(f.a);
    BM_CHECK_EQ_I(bm_session_create(f.dir, f.a), BM_OK);
    bm_fs_info info;
    char path[800];
    snprintf(path, sizeof path, "%s/takes", f.dir);
    BM_CHECK(bm_fs_stat(path, &info) == BM_OK && info.is_dir);
    snprintf(path, sizeof path, "%s.tmp", f.file);
    BM_CHECK_EQ_I(bm_fs_stat(path, NULL), BM_ERR_NOT_FOUND);

    BM_CHECK_EQ_I(bm_session_load(f.dir, f.b), BM_OK);
    BM_CHECK_STR(f.b->session_dir, f.dir);
    check_same(f.a, f.b);

    /* Saving what was loaded changes nothing; the old file is kept. */
    char *one = NULL, *two = NULL;
    size_t len;
    BM_CHECK_EQ_I(bm_fs_read_all(f.file, &one, &len, 1 << 20), BM_OK);
    BM_CHECK_EQ_I(bm_session_save(f.dir, f.b), BM_OK);
    snprintf(path, sizeof path, "%s.bak", f.file);
    BM_CHECK_EQ_I(bm_fs_read_all(path, &two, &len, 1 << 20), BM_OK);
    BM_CHECK(one && two && strcmp(one, two) == 0);
    free(one);
    free(two);
    bm_model *c = calloc(1, sizeof *c);
    BM_REQUIRE(c);
    BM_CHECK_EQ_I(bm_session_load(f.dir, c), BM_OK);
    check_same(f.a, c);

    /* A trailing slash is the same directory. */
    snprintf(path, sizeof path, "%s/", f.dir);
    BM_CHECK_EQ_I(bm_session_load(path, c), BM_OK);
    BM_CHECK_STR(c->session_dir, f.dir);
    free(c);
    teardown(&f);
}

BM_TEST(full_and_empty_models)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    bm_model_init(f.a);
    while (f.a->n_buses) bm_model_remove_bus(f.a, f.a->buses[0].id);
    bm_strlcpy(f.a->session_name, "Friday", BM_NAME_LEN);
    BM_CHECK_EQ_I(bm_session_create(f.dir, f.a), BM_OK);
    BM_CHECK_EQ_I(bm_session_load(f.dir, f.b), BM_OK);
    check_same(f.a, f.b);

    while (bm_model_add_bus(f.a, "A name that is as long as names may be, 47 bytes") >= 0) {}
    while (bm_model_add_track(f.a, "\x01\"\\\"\\\"\\\"\\\"\\\"\\\"\\\"\\\"\\\"", 2, NULL) >= 0) {}
    for (uint32_t i = 0; i < BM_MAX_MIDI_MAPPINGS; i++) {
        memset(&f.a->mappings[i], 0, sizeof f.a->mappings[i]);
        f.a->mappings[i].cc = (uint8_t)(i & 127);
        f.a->mappings[i].strip_kind = BM_STRIP_TRACK;
        f.a->mappings[i].strip_id = f.a->tracks[i % BM_MAX_TRACKS].id;
    }
    f.a->n_mappings = BM_MAX_MIDI_MAPPINGS;
    /* Every insert slot holds the effect with the most parameters. */
    unsigned most = 0;
    for (unsigned i = 1; i < bm_fx_count(); i++)
        if (bm_fx_at(i)->n_params > bm_fx_at(most)->n_params) most = i;
    for (uint32_t k = 0; k < BM_INLINE_INSERTS; k++) {
        for (uint32_t i = 0; i < f.a->n_tracks; i++) fill_insert(&f.a->tracks[i].inserts[k], most, true);
        for (uint32_t i = 0; i < f.a->n_buses; i++) fill_insert(&f.a->buses[i].inserts[k], most, false);
        fill_insert(&f.a->master.inserts[k], most, true);
    }
    BM_CHECK_EQ_I(bm_session_save(f.dir, f.a), BM_OK);
    BM_CHECK_EQ_I(bm_session_load(f.dir, f.b), BM_OK);
    check_same(f.a, f.b);
    teardown(&f);
}

BM_TEST(create_refuses_used_directories)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    bm_model_init(f.a);
    BM_CHECK_EQ_I(bm_fs_mkdir_p(f.dir), BM_OK);
    BM_CHECK_EQ_I(bm_session_create(f.dir, f.a), BM_OK);       /* empty is fine */
    BM_CHECK_EQ_I(bm_session_create(f.dir, f.a), BM_ERR_EXISTS);
    char path[800];
    snprintf(path, sizeof path, "%s/file", f.root);
    put_file(path, "x", 1);
    BM_CHECK_EQ_I(bm_session_create(path, f.a), BM_ERR_EXISTS);
    BM_CHECK(bm_session_create("", f.a) != BM_OK);
    BM_CHECK(bm_session_create("/proc/nowhere/x", f.a) != BM_OK);
    snprintf(path, sizeof path, "%s/a/b/c", f.root);           /* parents are made */
    BM_CHECK_EQ_I(bm_session_create(path, f.a), BM_OK);
    BM_CHECK_EQ_I(bm_session_load(path, f.b), BM_OK);
    teardown(&f);
}

BM_TEST(missing_members_take_defaults)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    BM_CHECK_EQ_I(load_text(&f, "{\"format\":1}"), BM_OK);
    BM_CHECK_STR(f.b->session_name, "Friday");
    BM_CHECK_EQ_U(f.b->settings.sample_rate, BM_DEFAULT_SAMPLE_RATE);
    BM_CHECK_EQ_U(f.b->settings.n_devices, 0);
    BM_CHECK_EQ_U(f.b->master.n_outputs, 0);
    BM_CHECK_EQ_U(f.b->n_tracks, 0);
    BM_CHECK_EQ_U(f.b->n_buses, BM_DEFAULT_BUSES);

    /* Legacy settings (master + extra + out) auto-migrate to devices[] + clock_master + master.outputs. */
    BM_CHECK_EQ_I(load_text(&f,
        "{\"format\":1,\"settings\":{\"sample_rate\":48000,\"bit_depth\":24,\"block_frames\":256,"
        "\"master\":{\"device\":\"alsa:ES9:0\",\"in_channels\":8},"
        "\"extra\":[{\"device\":\"alsa:HP:0\",\"in_channels\":0}],"
        "\"out\":[2,3]},"
        "\"master\":{\"gain\":0,\"mute\":false,\"outputs\":[{\"device\":\"alsa:ES9:0\",\"left\":4,\"right\":5}]}}"), BM_OK);
    BM_CHECK_EQ_U(f.b->settings.n_devices, 2);
    BM_CHECK_STR(f.b->settings.clock_master, "alsa:ES9:0");
    BM_CHECK_STR(f.b->settings.devices[0].id, "alsa:ES9:0");
    BM_CHECK_EQ_U(f.b->settings.devices[0].in_channels, 8);
    BM_CHECK_STR(f.b->settings.devices[1].id, "alsa:HP:0");
    BM_CHECK_EQ_U(f.b->master.n_outputs, 2);
    BM_CHECK_STR(f.b->master.outputs[0].device, "alsa:ES9:0");
    BM_CHECK_EQ_U(f.b->master.outputs[0].left, 2);
    BM_CHECK_EQ_U(f.b->master.outputs[0].right, 3);
    BM_CHECK_EQ_U(f.b->master.outputs[1].left, 4);
    BM_CHECK_EQ_U(f.b->master.outputs[1].right, 5);

    /* Tracks use the ids the default buses would have had. */
    BM_CHECK_EQ_I(load_text(&f, "{\"format\":1,\"future\":{\"x\":[1]},\"next_id\":2,"
                                "\"tracks\":[{\"id\":1},{\"id\":9,\"new\":true}]}"), BM_OK);
    BM_CHECK_EQ_U(f.b->n_tracks, 2);
    BM_CHECK_STR(f.b->tracks[0].name, "Track 1");
    BM_CHECK(f.b->tracks[0].rec_arm && f.b->tracks[0].to_master);
    BM_CHECK_EQ_U(f.b->tracks[0].channels, 1);
    BM_CHECK(f.b->tracks[0].sends[0].level_db == BM_GAIN_MIN_DB);
    BM_CHECK_EQ_U(f.b->n_buses, 2);
    for (uint32_t i = 0; i < f.b->n_buses; i++) {
        BM_CHECK(bm_model_find_track(f.b, f.b->buses[i].id) < 0);
        BM_CHECK(f.b->buses[i].id < f.b->next_id);
    }
    BM_CHECK(f.b->next_id > 9);

    /* next_id is never below an id in use. */
    BM_CHECK_EQ_I(load_text(&f, "{\"format\":1,\"buses\":[],\"next_id\":2,"
                                "\"tracks\":[{\"id\":40}]}"), BM_OK);
    BM_CHECK_EQ_U(f.b->next_id, 41);
    BM_CHECK_EQ_U(f.b->n_buses, 0);
    teardown(&f);
}

BM_TEST(levels_are_clamped_and_dangling_references_dropped)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    bm_log_set_level(BM_LOG_ERROR);   /* it warns about each, as it should */
    BM_CHECK_EQ_I(load_text(&f,
        "{\"format\":1,\"buses\":[{\"id\":5,\"gain\":1e300,\"pan\":-7}],"
        "\"tracks\":[{\"id\":3,\"gain\":-1e300,\"pan\":2,\"name\":"
        "\"0123456789012345678901234567890123456789012345\xe2\x82\xac\","
        "\"sends\":[{\"bus\":5,\"level\":99},{\"bus\":6,\"level\":0}]}],"
        "\"master\":{\"gain\":12.5},"
        "\"midi\":{\"mappings\":["
        "{\"port\":\"\",\"channel\":0,\"cc\":1,\"t\":\"track\",\"id\":99,\"p\":\"gain\"},"
        "{\"port\":\"\",\"channel\":0,\"cc\":2,\"t\":\"track\",\"id\":3,\"p\":\"send\",\"bus\":6},"
        "{\"port\":\"\",\"channel\":0,\"cc\":3,\"t\":\"master\",\"p\":\"pan\"},"
        "{\"port\":\"\",\"channel\":0,\"cc\":4,\"t\":\"track\",\"id\":3,\"p\":\"gain\"}]}}"), BM_OK);
    bm_log_set_level(BM_LOG_INFO);
    BM_REQUIRE(f.b->n_buses == 1 && f.b->n_tracks == 1);
    BM_CHECK(f.b->buses[0].gain_db == BM_GAIN_MAX_DB && f.b->buses[0].pan == -1.0f);
    BM_CHECK(f.b->tracks[0].gain_db == BM_GAIN_MIN_DB && f.b->tracks[0].pan == 1.0f);
    BM_CHECK(f.b->tracks[0].sends[0].level_db == BM_GAIN_MAX_DB);
    BM_CHECK(f.b->master.gain_db == BM_GAIN_MAX_DB);
    /* 46 bytes + half a euro sign: cut before it. */
    BM_CHECK_STR(f.b->tracks[0].name, "0123456789012345678901234567890123456789012345");
    BM_REQUIRE(f.b->n_mappings == 1);
    BM_CHECK_EQ_U(f.b->mappings[0].cc, 4);
    teardown(&f);
}

BM_TEST(damaged_files)
{
    static const char *const bad[] = {
        "", " ", "{", "null", "[]", "1", "\"format\"", "{}", "{\"format\":0}", "{\"format\":2}",
        "{\"format\":-1}", "{\"format\":1.5}", "{\"format\":\"1\"}", "{\"format\":99999999999}",
        "{\"format\":1}x", "{\"format\":1,\"name\":5}", "{\"format\":1,\"name\":\"\xff\"}",
        "{\"format\":1,\"next_id\":0}", "{\"format\":1,\"next_id\":1e30}",
        "{\"format\":1,\"settings\":[]}", "{\"format\":1,\"settings\":{\"sample_rate\":0}}",
        "{\"format\":1,\"settings\":{\"bit_depth\":20}}",
        "{\"format\":1,\"settings\":{\"block_frames\":99999}}",
        "{\"format\":1,\"settings\":{\"out\":[0]}}", "{\"format\":1,\"settings\":{\"out\":[0,-1]}}",
        "{\"format\":1,\"settings\":{\"master\":\"x\"}}",
        "{\"format\":1,\"settings\":{\"extra\":[{},{},{},{},{},{},{},{}]}}",
        "{\"format\":1,\"tracks\":{}}", "{\"format\":1,\"tracks\":[1]}",
        "{\"format\":1,\"tracks\":[{}]}", "{\"format\":1,\"tracks\":[{\"id\":0}]}",
        "{\"format\":1,\"tracks\":[{\"id\":4294967295}]}",
        "{\"format\":1,\"tracks\":[{\"id\":7},{\"id\":7}]}",
        "{\"format\":1,\"buses\":[{\"id\":7}],\"tracks\":[{\"id\":7}]}",
        "{\"format\":1,\"tracks\":[{\"id\":7,\"channels\":3}]}",
        "{\"format\":1,\"tracks\":[{\"id\":7,\"gain\":\"0\"}]}",
        "{\"format\":1,\"tracks\":[{\"id\":7,\"mute\":1}]}",
        "{\"format\":1,\"tracks\":[{\"id\":7,\"source\":\"tape\"}]}",
        "{\"format\":1,\"tracks\":[{\"id\":7,\"input\":\"x\"}]}",
        "{\"format\":1,\"tracks\":[{\"id\":7,\"input\":{\"channel\":-1}}]}",
        "{\"format\":1,\"tracks\":[{\"id\":7,\"sends\":[{}]}]}",
        ("{\"format\":1,\"buses\":[{\"id\":1},{\"id\":2},{\"id\":3},{\"id\":4},{\"id\":5},"
         "{\"id\":6},{\"id\":7},{\"id\":8},{\"id\":9}]}"),
        "{\"format\":1,\"master\":3}", "{\"format\":1,\"midi\":[]}",
        "{\"format\":1,\"midi\":{\"mappings\":[{}]}}",
        "{\"format\":1,\"midi\":{\"mappings\":[{\"channel\":16,\"cc\":0,\"t\":\"master\",\"p\":\"gain\"}]}}",
        "{\"format\":1,\"midi\":{\"mappings\":[{\"channel\":0,\"cc\":128,\"t\":\"master\",\"p\":\"gain\"}]}}",
    };
    fixture f;
    BM_REQUIRE(setup(&f));
    bm_log_set_level((bm_log_level)-1);   /* one line each would be too much */
    for (size_t i = 0; i < BM_ARRAY_LEN(bad); i++) {
        int rc = load_text(&f, bad[i]);
        bm_test_checks_++;
        if (rc != BM_ERR_FORMAT) BM_FAIL_("%s -> %s", bad[i], bm_strerror(rc));
    }
    BM_CHECK_EQ_I(bm_session_load(f.root, f.b), BM_ERR_NOT_FOUND);
    snprintf(f.file, sizeof f.file, "%s/nowhere", f.root);
    BM_CHECK_EQ_I(bm_session_load(f.file, f.b), BM_ERR_NOT_FOUND);
    bm_log_set_level(BM_LOG_INFO);
    teardown(&f);
}

/* Every truncation of a real file is refused, except where only the last
 * newline or nothing is missing; random damage never crashes. */
BM_TEST(truncated_and_garbled_files)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    fill_model(f.a);
    BM_REQUIRE(bm_session_create(f.dir, f.a) == BM_OK);
    char *text = NULL;
    size_t len;
    BM_REQUIRE(bm_fs_read_all(f.file, &text, &len, 1 << 20) == BM_OK);
    bm_log_set_level((bm_log_level)-1);
    for (size_t n = 0; n + 1 < len; n += 1 + len / 400) {
        put_file(f.file, text, n);
        BM_CHECK_EQ_I(bm_session_load(f.dir, f.b), BM_ERR_FORMAT);
    }
    uint32_t seed = 7;
    char *copy = malloc(len);
    BM_REQUIRE(copy);
    for (int round = 0; round < 400; round++) {
        memcpy(copy, text, len);
        for (int k = 0; k < 3; k++) {
            seed = seed * 1664525u + 1013904223u;
            copy[(seed >> 8) % len] = "0\"{}[],:9-x\xff"[(seed >> 4) % 12];
        }
        put_file(f.file, copy, len);
        int rc = bm_session_load(f.dir, f.b);
        BM_CHECK(rc == BM_OK || rc == BM_ERR_FORMAT);
        if (rc == BM_OK) {   /* what was accepted can be saved and read again */
            BM_CHECK_EQ_I(bm_session_save(f.dir, f.b), BM_OK);
            BM_CHECK_EQ_I(bm_session_load(f.dir, f.a), BM_OK);
        }
    }
    bm_log_set_level(BM_LOG_INFO);
    free(copy);
    free(text);
    teardown(&f);
}

/* A save that cannot finish leaves the session as it was. */
BM_TEST(failed_save_keeps_the_old_file)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    fill_model(f.a);
    BM_REQUIRE(bm_session_create(f.dir, f.a) == BM_OK);
    char tmp[800], blocker[900];
    snprintf(tmp, sizeof tmp, "%s.tmp", f.file);
    snprintf(blocker, sizeof blocker, "%s/x", tmp);
    BM_REQUIRE(bm_fs_mkdir_p(blocker) == BM_OK);   /* the temporary name is taken */
    bm_model_init(f.b);
    BM_CHECK(bm_session_save(f.dir, f.b) != BM_OK);
    BM_CHECK_EQ_I(bm_session_load(f.dir, f.b), BM_OK);
    check_same(f.a, f.b);
    teardown(&f);
}

/* Half-written leftovers of a crash are ignored and replaced. */
BM_TEST(leftover_temporary_file)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    fill_model(f.a);
    BM_REQUIRE(bm_session_create(f.dir, f.a) == BM_OK);
    char tmp[800];
    snprintf(tmp, sizeof tmp, "%s.tmp", f.file);
    put_file(tmp, "{\"format\":1,\"na", 14);
    BM_CHECK_EQ_I(bm_session_load(f.dir, f.b), BM_OK);
    check_same(f.a, f.b);
    BM_CHECK_EQ_I(bm_session_save(f.dir, f.a), BM_OK);
    BM_CHECK_EQ_I(bm_fs_stat(tmp, NULL), BM_ERR_NOT_FOUND);
    teardown(&f);
}

BM_TEST(listing_sessions)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    bm_session_entry e[4];
    char path[800];
    BM_CHECK_EQ_I(bm_session_list(f.root, e, 4), 0);
    snprintf(path, sizeof path, "%s/not/there", f.root);
    BM_CHECK_EQ_I(bm_session_list(path, e, 4), 0);

    bm_model_init(f.a);
    static const char *const names[] = { "one", "two", "three" };
    for (int i = 0; i < 3; i++) {
        snprintf(path, sizeof path, "%s/%s", f.root, names[i]);
        bm_strlcpy(f.a->session_name, i == 1 ? "Shown \xc3\xa9" : names[i], BM_NAME_LEN);
        BM_CHECK_EQ_I(bm_session_create(path, f.a), BM_OK);
    }
    snprintf(path, sizeof path, "%s/no session", f.root);
    BM_CHECK_EQ_I(bm_fs_mkdir_p(path), BM_OK);
    snprintf(path, sizeof path, "%s/file", f.root);
    put_file(path, "x", 1);
    snprintf(path, sizeof path, "%s/three/session.json", f.root);
    put_file(path, "damaged", 7);

    BM_CHECK_EQ_I(bm_session_list(f.root, e, 4), 3);
    int seen = 0;
    for (int i = 0; i < 3; i++) {
        BM_CHECK(e[i].mtime_ms > 1500000000000);
        if (i) BM_CHECK(e[i - 1].mtime_ms >= e[i].mtime_ms);
        if (strstr(e[i].dir, "/two")) BM_CHECK_STR(e[i].name, "Shown \xc3\xa9");
        if (strstr(e[i].dir, "/three")) BM_CHECK_STR(e[i].name, "three");
        if (strstr(e[i].dir, "/one")) seen++;
    }
    BM_CHECK_EQ_I(seen, 1);
    BM_CHECK_EQ_I(bm_session_list(f.root, e, 1), 3);   /* more than fit */
    BM_CHECK_EQ_I(bm_session_list(f.root, NULL, 0), 3);
    teardown(&f);
}

BM_TEST(listing_takes)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    bm_take_entry e[8];
    bm_model_init(f.a);
    BM_REQUIRE(bm_session_create(f.dir, f.a) == BM_OK);
    BM_CHECK_EQ_I(bm_session_list_takes(f.dir, e, 8), 0);

    static const char *const dirs[] = { "0002", "0001", "10000", "7", "00003", "0000", "abc", "0004" };
    char path[900];
    for (size_t i = 0; i < BM_ARRAY_LEN(dirs); i++) {
        snprintf(path, sizeof path, "%s/takes/%s", f.dir, dirs[i]);
        BM_CHECK_EQ_I(bm_fs_mkdir_p(path), BM_OK);
    }
    snprintf(path, sizeof path, "%s/takes/0002/take.json", f.dir);
    const char *json = "{\"format\":1,\"take\":2,\"uuid\":\"00\",\"start_ms\":1796259301000,"
                       "\"sample_rate\":48000,\"bit_depth\":24,\"tracks\":["
                       "{\"id\":3,\"name\":\"Kick\",\"channels\":1,\"file\":\"track-0003.wav\"},"
                       "{\"id\":4,\"name\":\"OH\",\"channels\":2,\"file\":\"track-0004.wav\"}]}";
    put_file(path, json, strlen(json));
    snprintf(path, sizeof path, "%s/takes/0002/RECOVERED", f.dir);
    put_file(path, "x", 1);
    snprintf(path, sizeof path, "%s/takes/0004/RECORDING", f.dir);
    put_file(path, "x", 1);
    snprintf(path, sizeof path, "%s/takes/0004/take.json", f.dir);
    put_file(path, "{\"tracks\":[{\"file\":\"../../x\"}", 30);

    BM_REQUIRE(bm_session_list_takes(f.dir, e, 8) == 4);
    BM_CHECK(e[0].number == 1 && e[1].number == 2 && e[2].number == 4 && e[3].number == 10000);
    BM_CHECK_EQ_I(e[1].start_unix_ms, 1796259301000);
    BM_CHECK_EQ_U(e[1].sample_rate, 48000);
    BM_CHECK_EQ_U(e[1].n_tracks, 2);
    BM_CHECK_EQ_U(e[1].length, 0);          /* no track file */
    BM_CHECK(e[1].recovered && !e[1].recording);
    BM_CHECK(e[2].recording && !e[2].recovered && e[2].n_tracks == 0);
    BM_CHECK(strstr(e[3].dir, "/takes/10000") != NULL);
    BM_CHECK_STR(e[1].name, "");
    BM_CHECK_EQ_I(bm_session_take_rename(e[2].dir, "Unfinished"), BM_ERR_STATE);
    BM_CHECK_EQ_I(bm_session_take_rename(e[1].dir, "   "), BM_ERR_INVALID);
    BM_CHECK_EQ_I(bm_session_take_rename(e[1].dir, "two\nlines"), BM_ERR_INVALID);
    char long_name[BM_NAME_LEN + 1];
    memset(long_name, 'a', BM_NAME_LEN);
    long_name[BM_NAME_LEN] = '\0';
    BM_CHECK_EQ_I(bm_session_take_rename(e[1].dir, long_name), BM_ERR_INVALID);
    long_name[BM_NAME_LEN - 1] = '\0';
    BM_REQUIRE(bm_session_take_rename(e[1].dir, long_name) == BM_OK);
    BM_REQUIRE(bm_session_take_rename(e[1].dir, "Piano / \"id\xc3\xa9\" slow") == BM_OK);
    BM_REQUIRE(bm_session_list_takes(f.dir, e, 8) == 4);
    BM_CHECK_STR(e[1].name, "Piano / \"id\xc3\xa9\" slow");
    BM_CHECK(e[1].number == 2 && e[1].recovered && e[1].n_tracks == 2);
    BM_CHECK_EQ_I(bm_session_list_takes(f.dir, e, 1), 4);
    teardown(&f);
}

static int fail_clone_audio(void *arg, bm_fs_fault *fault)
{
    (void)arg;
    return fault->op == BM_FS_OP_WRITE && strstr(fault->path, "/failed/takes/0002/track-")
         ? BM_ERR_NO_SPACE : BM_OK;
}

BM_TEST(clone_sessions)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    fill_model(f.a);
    BM_REQUIRE(bm_session_create(f.dir, f.a) == BM_OK);
    char dir[BM_PATH_LEN], path[BM_PATH_LEN], source[BM_PATH_LEN];
    snprintf(dir, sizeof dir, "%s/takes/0002", f.dir);
    BM_REQUIRE(bm_fs_mkdir_p(dir) == BM_OK);
    static const char *const files[] = { "take.json", "mix.json", "edits.json", "automation.bmal",
                                        "automation.mid", "RECOVERED", "track-0003.wav" };
    for (size_t i = 0; i < BM_ARRAY_LEN(files); i++) {
        BM_REQUIRE(bm_path_join(path, sizeof path, dir, files[i]));
        put_file(path, files[i], strlen(files[i]));
    }
    BM_REQUIRE(bm_session_take_rename(dir, "Recorded piano") == BM_OK);
    BM_REQUIRE(bm_path_join(source, sizeof source, dir, "track-0003.wav"));
    BM_REQUIRE(bm_path_join(path, sizeof path, dir, "automation.mid.tmp"));
    put_file(path, "not copied", 10);
    snprintf(path, sizeof path, "%s/takes/.deleted-0001", f.dir);
    BM_REQUIRE(bm_fs_mkdir_p(path) == BM_OK);
    snprintf(path, sizeof path, "%s/takes", f.dir);
    BM_CHECK_EQ_I(bm_session_clone(path, "0003", f.dir, f.a, true), BM_ERR_INVALID);
    snprintf(path, sizeof path, "%s/existing", f.root);
    BM_REQUIRE(bm_fs_mkdir_p(path) == BM_OK);
    BM_CHECK_EQ_I(bm_session_clone(f.root, "existing", f.dir, f.a, false), BM_ERR_EXISTS);
    BM_CHECK_EQ_I(bm_fs_stat(path, NULL), BM_OK);

    bm_strlcpy(f.a->session_name, "Mixer only", sizeof f.a->session_name);
    BM_REQUIRE(bm_session_clone(f.root, "Mixer only", f.dir, f.a, false) == BM_OK);
    snprintf(dir, sizeof dir, "%s/Mixer only", f.root);
    BM_REQUIRE(bm_session_load(dir, f.b) == BM_OK);
    check_same(f.a, f.b);
    BM_CHECK_EQ_I(bm_session_list_takes(dir, NULL, 0), 0);

    bm_strlcpy(f.a->session_name, "With takes", sizeof f.a->session_name);
    BM_REQUIRE(bm_session_clone(f.root, "With takes", f.dir, f.a, true) == BM_OK);
    snprintf(dir, sizeof dir, "%s/With takes", f.root);
    BM_REQUIRE(bm_session_load(dir, f.b) == BM_OK);
    check_same(f.a, f.b);
    bm_take_entry take;
    BM_CHECK_EQ_I(bm_session_list_takes(dir, &take, 1), 1);
    BM_CHECK_EQ_U(take.number, 2);
    BM_CHECK_STR(take.name, "Recorded piano");
    for (size_t i = 0; i < BM_ARRAY_LEN(files); i++) {
        BM_REQUIRE(bm_path_join(path, sizeof path, take.dir, files[i]));
        char *text = NULL;
        size_t size = 0;
        BM_REQUIRE(bm_fs_read_all(path, &text, &size, 64) == BM_OK);
        BM_CHECK_STR(text, files[i]);
        free(text);
    }
    put_file(path, "edited", 6);   /* changing the cloned WAV cannot change the source */
    char *text = NULL;
    size_t size = 0;
    BM_REQUIRE(bm_fs_read_all(source, &text, &size, 64) == BM_OK);
    BM_CHECK_STR(text, "track-0003.wav");
    free(text);
    BM_REQUIRE(bm_path_join(path, sizeof path, take.dir, "automation.mid.tmp"));
    BM_CHECK_EQ_I(bm_fs_stat(path, NULL), BM_ERR_NOT_FOUND);
    BM_REQUIRE(bm_path_join(path, sizeof path, dir, "takes/.deleted-0001"));
    BM_CHECK_EQ_I(bm_fs_stat(path, NULL), BM_ERR_NOT_FOUND);

    bm_fs_set_fault_hook(fail_clone_audio, NULL);
    const int rc = bm_session_clone(f.root, "failed", f.dir, f.a, true);
    bm_fs_set_fault_hook(NULL, NULL);
    BM_CHECK_EQ_I(rc, BM_ERR_NO_SPACE);
    snprintf(path, sizeof path, "%s/failed", f.root);
    BM_CHECK_EQ_I(bm_fs_stat(path, NULL), BM_ERR_NOT_FOUND);
    BM_CHECK_EQ_I(bm_session_load(f.dir, f.b), BM_OK);
    BM_CHECK_STR(f.b->session_name, "Friday \"rehearsal\"");
    teardown(&f);
}

BM_TEST_MAIN("session", BM_CASE(save_and_load), BM_CASE(full_and_empty_models),
             BM_CASE(create_refuses_used_directories), BM_CASE(missing_members_take_defaults),
             BM_CASE(levels_are_clamped_and_dangling_references_dropped), BM_CASE(damaged_files),
             BM_CASE(truncated_and_garbled_files), BM_CASE(failed_save_keeps_the_old_file),
             BM_CASE(leftover_temporary_file), BM_CASE(listing_sessions), BM_CASE(listing_takes),
             BM_CASE(clone_sessions))
