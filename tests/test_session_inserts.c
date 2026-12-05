/*
 * test_session_inserts.c - the "inserts" of tracks, buses and the master in
 * session.json (docs/SESSION_FORMAT.md, section 3): sessions without them,
 * what is left out or limited, what makes a file damaged.  Round trips of
 * full models are in test_session.c.  The effects are whatever the registry
 * (bm_fx.h) has, and the Compressor ("compressor", fully wet by default)
 * among them, apart from the Glue compressor.
 */
#include "bm_test.h"
#include "bm_test_util.h"

#include "breadmix/bm_fx.h"
#include "breadmix/bm_json.h"
#include "breadmix/bm_session.h"

typedef struct fixture {
    char      root[512], dir[600], file[700];
    bm_model *m;
} fixture;

static bool setup(fixture *f)
{
    memset(f, 0, sizeof *f);
    f->m = calloc(1, sizeof *f->m);
    if (!f->m || !bm_test_tmpdir(f->root, sizeof f->root, "session-inserts")) return false;
    snprintf(f->dir, sizeof f->dir, "%s/Friday", f->root);
    snprintf(f->file, sizeof f->file, "%s/session.json", f->dir);
    return bm_fs_mkdir_p(f->dir) == BM_OK;
}

static void teardown(fixture *f)
{
    bm_test_rmtree(f->root);
    free(f->m);
}

static int load_text(fixture *f, const char *text)
{
    BM_CHECK_EQ_I(bm_fs_write_atomic(f->file, text, strlen(text)), BM_OK);
    return bm_session_load(f->dir, f->m);
}

static bool all_empty(const bm_fx_slot_model *s)
{
    for (uint32_t i = 0; i < BM_INLINE_INSERTS; i++)
        if (s[i].type[0] || s[i].bypass) return false;
    return true;
}

/* Slot by slot, member by member (struct copies need not copy padding). */
static bool same_slots(const bm_fx_slot_model *a, const bm_fx_slot_model *b)
{
    for (uint32_t i = 0; i < BM_INLINE_INSERTS; i++) {
        if (strcmp(a[i].type, b[i].type) != 0 || a[i].bypass != b[i].bypass) return false;
        for (unsigned k = 0; k < BM_FX_MAX_PARAMS; k++)
            if (a[i].params[k] != b[i].params[k]) return false;
    }
    return true;
}

/* The effect with the most parameters: at least one, or the test cannot
 * say much. */
static const bm_fx_desc *richest(void)
{
    const bm_fx_desc *best = NULL;
    for (unsigned i = 0; i < bm_fx_count(); i++)
        if (!best || bm_fx_at(i)->n_params > best->n_params) best = bm_fx_at(i);
    return best;
}

/* What an earlier BreadMix wrote has no inserts: every slot is empty, also
 * in a model that had effects before it was loaded into. */
BM_TEST(sessions_without_inserts)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    const bm_fx_desc *d = richest();
    BM_REQUIRE(d);
    bm_strlcpy(f.m->master.inserts[0].type, d->type, BM_ID_LEN);
    BM_CHECK_EQ_I(load_text(&f, "{\"format\":1,\"buses\":[{\"id\":1,\"name\":\"Verb\"}],"
                                "\"tracks\":[{\"id\":2,\"name\":\"Kick\"},{\"id\":3}],"
                                "\"master\":{\"gain\":-1}}"), BM_OK);
    BM_REQUIRE(f.m->n_tracks == 2 && f.m->n_buses == 1);
    BM_CHECK(all_empty(f.m->tracks[0].inserts) && all_empty(f.m->tracks[1].inserts));
    BM_CHECK(all_empty(f.m->buses[0].inserts) && all_empty(f.m->master.inserts));

    /* Saved again, every strip says so. */
    BM_CHECK_EQ_I(bm_session_save(f.dir, f.m), BM_OK);
    char *text = NULL;
    size_t len;
    BM_REQUIRE(bm_fs_read_all(f.file, &text, &len, 1 << 20) == BM_OK);
    bm_json *root = bm_json_parse(text, len, NULL, 0);
    BM_REQUIRE(root);
    const bm_json *lists[] = { bm_json_get(bm_json_at(bm_json_get(root, "tracks"), 0), "inserts"),
                               bm_json_get(bm_json_at(bm_json_get(root, "buses"), 0), "inserts"),
                               bm_json_get(bm_json_get(root, "master"), "inserts") };
    for (size_t i = 0; i < BM_ARRAY_LEN(lists); i++) {
        BM_CHECK_EQ_U(bm_json_len(lists[i]), BM_INLINE_INSERTS);
        for (size_t k = 0; k < BM_INLINE_INSERTS; k++)
            BM_CHECK(bm_json_typeof(bm_json_at(lists[i], k)) == BM_JSON_NULL);
    }
    bm_json_free(root);
    free(text);
    teardown(&f);
}

/* Fewer entries, null and "" are empty slots; values beyond the range are
 * limited, missing ones take the default, extra ones and effects this
 * build does not have are left out, and the rest of the session loads. */
BM_TEST(inserts_are_read_as_far_as_they_make_sense)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    const bm_fx_desc *d = richest();
    BM_REQUIRE(d && d->n_params >= 1);
    const unsigned n = d->n_params < BM_FX_MAX_PARAMS ? d->n_params : BM_FX_MAX_PARAMS;

    /* The track's: too low, too high (with two or more), the rest missing.
     * The bus's: every value in range and one too many (if it fits). */
    char low_high[64], full[2048];
    snprintf(low_high, sizeof low_high, n >= 2 ? "-1e300,1e300" : "-1e300");
    size_t at = 0;
    const unsigned given = n < BM_FX_MAX_PARAMS ? n + 1 : n;
    for (unsigned k = 0; k < given; k++)
        at += (size_t)snprintf(full + at, sizeof full - at, "%s%.9g", k ? "," : "",
                               k < n ? (double)d->params[k].min : 5.0);

    char text[8192];
    snprintf(text, sizeof text,
             "{\"format\":1,\"buses\":[{\"id\":1,\"inserts\":"
             "[{\"type\":\"%s\",\"params\":[%s]},{\"type\":\"\"},null]}],"
             "\"tracks\":[{\"id\":2,\"name\":\"Kick\",\"inserts\":"
             "[null,{\"type\":\"%s\",\"bypass\":true,\"params\":[%s]},"
             "{\"type\":\"no such effect\",\"bypass\":true,\"params\":[1,2,3]},"
             "{\"type\":\"%s\",\"future\":{\"x\":1}}]}],"
             "\"master\":{\"inserts\":[{\"type\":\"%s\",\"bypass\":false}]}}",
             d->type, full, d->type, low_high, d->type, d->type);
    bm_log_set_level(BM_LOG_ERROR);   /* it warns of what it leaves out */
    BM_CHECK_EQ_I(load_text(&f, text), BM_OK);
    bm_log_set_level(BM_LOG_INFO);
    BM_REQUIRE(f.m->n_tracks == 1 && f.m->n_buses == 1);

    const bm_fx_slot_model *t = f.m->tracks[0].inserts;
    BM_CHECK(!t[0].type[0] && !t[0].bypass);
    BM_CHECK_STR(t[1].type, d->type);
    BM_CHECK(t[1].bypass);
    BM_CHECK(t[1].params[0] == d->params[0].min);
    if (n >= 2) BM_CHECK(t[1].params[1] == d->params[1].max);
    for (unsigned k = 2; k < n; k++) BM_CHECK(t[1].params[k] == d->params[k].def);
    BM_CHECK(!t[2].type[0] && !t[2].bypass);   /* unknown effect: empty */
    BM_CHECK_STR(t[3].type, d->type);           /* no params: defaults */
    BM_CHECK(!t[3].bypass);
    for (unsigned k = 0; k < n; k++) BM_CHECK(t[3].params[k] == d->params[k].def);

    const bm_fx_slot_model *b = f.m->buses[0].inserts;
    BM_CHECK_STR(b[0].type, d->type);
    for (unsigned k = 0; k < n; k++) BM_CHECK(b[0].params[k] == d->params[k].min);
    for (unsigned k = n; k < BM_FX_MAX_PARAMS; k++) BM_CHECK(b[0].params[k] == 0.0f);
    for (uint32_t i = 1; i < BM_INLINE_INSERTS; i++) BM_CHECK(!b[i].type[0]);

    const bm_fx_slot_model *m = f.m->master.inserts;
    BM_CHECK_STR(m[0].type, d->type);
    for (uint32_t i = 1; i < BM_INLINE_INSERTS; i++) BM_CHECK(!m[i].type[0]);

    /* What was read is written back as it is now, and read the same. */
    BM_CHECK_EQ_I(bm_session_save(f.dir, f.m), BM_OK);
    bm_model *again = calloc(1, sizeof *again);
    BM_REQUIRE(again);
    BM_CHECK_EQ_I(bm_session_load(f.dir, again), BM_OK);
    BM_CHECK(same_slots(again->tracks[0].inserts, f.m->tracks[0].inserts));
    BM_CHECK(same_slots(again->buses[0].inserts, f.m->buses[0].inserts));
    BM_CHECK(same_slots(again->master.inserts, f.m->master.inserts));
    free(again);
    teardown(&f);
}

/* Switches and choices are whole numbers, as the effect hears them. */
BM_TEST(switches_and_choices_are_whole)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    unsigned tested = 0;
    for (unsigned i = 0; i < bm_fx_count(); i++) {
        const bm_fx_desc *d = bm_fx_at(i);
        for (unsigned k = 0; k < d->n_params && k < BM_FX_MAX_PARAMS; k++) {
            const bm_fx_param_desc *p = &d->params[k];
            if ((strcmp(p->kind, "bool") != 0 && strcmp(p->kind, "enum") != 0) ||
                p->max < p->min + 1.0f)
                continue;
            /* min + 0.6 at k, the defaults before it */
            char text[2048];
            size_t at = (size_t)snprintf(text, sizeof text, "{\"format\":1,\"master\":{"
                                         "\"inserts\":[{\"type\":\"%s\",\"params\":[", d->type);
            for (unsigned j = 0; j <= k; j++)
                at += (size_t)snprintf(text + at, sizeof text - at, "%s%.9g", j ? "," : "",
                                       j < k ? (double)d->params[j].def : (double)p->min + 0.6);
            snprintf(text + at, sizeof text - at, "]}]}}");
            BM_CHECK_EQ_I(load_text(&f, text), BM_OK);
            BM_CHECK(f.m->master.inserts[0].params[k] == p->min + 1.0f);
            tested++;
        }
    }
    if (tested == 0) bm_test_checks_++;   /* no effect has one: nothing to see */
    teardown(&f);
}

BM_TEST(damaged_inserts)
{
    const bm_fx_desc *d = richest();
    BM_REQUIRE(d);
    /* %s is a type the registry has. */
    static const char *const bad[] = {
        "{\"format\":1,\"tracks\":[{\"id\":2,\"inserts\":{}}]}",
        "{\"format\":1,\"tracks\":[{\"id\":2,\"inserts\":\"%s\"}]}",
        "{\"format\":1,\"tracks\":[{\"id\":2,\"inserts\":[1]}]}",
        "{\"format\":1,\"tracks\":[{\"id\":2,\"inserts\":[\"%s\"]}]}",
        "{\"format\":1,\"tracks\":[{\"id\":2,\"inserts\":[[]]}]}",
        "{\"format\":1,\"tracks\":[{\"id\":2,\"inserts\":[{}]}]}",
        "{\"format\":1,\"tracks\":[{\"id\":2,\"inserts\":[{\"type\":7}]}]}",
        "{\"format\":1,\"tracks\":[{\"id\":2,\"inserts\":[{\"type\":null}]}]}",
        "{\"format\":1,\"tracks\":[{\"id\":2,\"inserts\":[{\"type\":\"%s\\u0000\"}]}]}",
        "{\"format\":1,\"tracks\":[{\"id\":2,\"inserts\":[{\"type\":\"%s\",\"bypass\":1}]}]}",
        "{\"format\":1,\"tracks\":[{\"id\":2,\"inserts\":[{\"type\":\"%s\",\"params\":{}}]}]}",
        "{\"format\":1,\"tracks\":[{\"id\":2,\"inserts\":[{\"type\":\"%s\",\"params\":[\"1\"]}]}]}",
        "{\"format\":1,\"tracks\":[{\"id\":2,\"inserts\":[{\"type\":\"%s\",\"params\":[null]}]}]}",
        "{\"format\":1,\"tracks\":[{\"id\":2,\"inserts\":[{\"type\":\"%s\",\"params\":[true]}]}]}",
        /* malformed is malformed, also for an effect that is not known */
        "{\"format\":1,\"tracks\":[{\"id\":2,\"inserts\":[{\"type\":\"nothing\",\"params\":[\"x\"]}]}]}",
        "{\"format\":1,\"tracks\":[{\"id\":2,\"inserts\":[{\"type\":\"nothing\",\"bypass\":\"no\"}]}]}",
        "{\"format\":1,\"buses\":[{\"id\":1,\"inserts\":[{\"type\":\"%s\",\"bypass\":null}]}]}",
        "{\"format\":1,\"buses\":[{\"id\":1,\"inserts\":7}]}",
        "{\"format\":1,\"master\":{\"inserts\":[{\"type\":\"%s\",\"params\":[1,[2]]}]}}",
        "{\"format\":1,\"master\":{\"inserts\":null}}",
    };
    fixture f;
    BM_REQUIRE(setup(&f));
    char text[512];
    bm_log_set_level((bm_log_level)-1);
    for (size_t i = 0; i < BM_ARRAY_LEN(bad); i++) {
        /* A format string with one %s or none. */
        const char *pct = strstr(bad[i], "%s");
        if (pct) snprintf(text, sizeof text, "%.*s%s%s", (int)(pct - bad[i]), bad[i], d->type, pct + 2);
        else bm_strlcpy(text, bad[i], sizeof text);
        int rc = load_text(&f, text);
        bm_test_checks_++;
        if (rc != BM_ERR_FORMAT) BM_FAIL_("%s -> %s", text, bm_strerror(rc));
    }

    /* One position beyond the address guard, even if all entries are empty. */
    size_t end = (size_t)snprintf(text, sizeof text, "{\"format\":1,\"master\":{\"inserts\":[");
    for (unsigned k = 0; k <= BM_MAX_INSERTS; k++)
        end += (size_t)snprintf(text + end, sizeof text - end, "%snull", k ? "," : "");
    snprintf(text + end, sizeof text - end, "]}}");
    BM_CHECK_EQ_I(load_text(&f, text), BM_ERR_FORMAT);

    /* More values than any effect can have. */
    size_t at = (size_t)snprintf(text, sizeof text,
                                 "{\"format\":1,\"master\":{\"inserts\":[{\"type\":\"%s\",\"params\":[",
                                 d->type);
    for (int k = 0; k <= BM_FX_MAX_PARAMS; k++)
        at += (size_t)snprintf(text + at, sizeof text - at, "%s0", k ? "," : "");
    snprintf(text + at, sizeof text - at, "]}]}}");
    BM_CHECK_EQ_I(load_text(&f, text), BM_ERR_FORMAT);
    bm_log_set_level(BM_LOG_INFO);
    teardown(&f);
}

/* Every slot of every strip at its fullest still makes a file a session
 * can be: written, read and the same. */
BM_TEST(the_largest_session)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    const bm_fx_desc *d = richest();
    BM_REQUIRE(d);
    bm_model *m = f.m;
    bm_model_init(m);
    while (bm_model_add_bus(m, NULL) >= 0) {}
    while (bm_model_add_track(m, NULL, 2, NULL) >= 0) {}
    BM_REQUIRE(m->n_tracks == BM_MAX_TRACKS && m->n_buses == BM_MAX_BUSES);
    for (uint32_t s = 0; s < BM_INLINE_INSERTS; s++) {
        bm_fx_slot_model in;
        memset(&in, 0, sizeof in);
        bm_strlcpy(in.type, d->type, sizeof in.type);
        in.bypass = (s & 1) != 0;
        for (unsigned k = 0; k < d->n_params && k < BM_FX_MAX_PARAMS; k++)
            in.params[k] = bm_clampf(-1.0f / 3.0f * (float)(k + 1) * 1234.5678f, d->params[k].min,
                                     d->params[k].max);
        for (uint32_t i = 0; i < m->n_tracks; i++) m->tracks[i].inserts[s] = in;
        for (uint32_t i = 0; i < m->n_buses; i++) m->buses[i].inserts[s] = in;
        m->master.inserts[s] = in;
    }
    bm_fx_slot_model extra;
    bm_model_insert_init(&extra, bm_fx_find("compressor"));
    extra.bypass = true;
    extra.sidechain = true;
    extra.key_track = m->tracks[0].id;
    BM_CHECK_EQ_I(bm_model_insert_store(m, BM_STRIP_MASTER, 0, BM_MAX_INSERTS - 1, &extra), BM_OK);
    BM_CHECK_EQ_I(bm_model_insert_store(m, BM_STRIP_BUS, 0, 4, &extra), BM_OK);
    extra.sidechain = false;
    extra.key_track = 0;
    for (uint32_t i = 0; i < BM_EXTRA_INSERTS - 2; i++)
        BM_CHECK_EQ_I(bm_model_insert_store(m, BM_STRIP_TRACK, i % m->n_tracks, 5 + i / m->n_tracks,
                                           &extra), BM_OK);
    BM_CHECK_EQ_I(bm_model_insert_store(m, BM_STRIP_MASTER, 0, 4, &extra), BM_ERR_FULL);
    BM_CHECK_EQ_I(bm_session_save(f.dir, m), BM_OK);
    bm_fs_info info;
    BM_REQUIRE(bm_fs_stat(f.file, &info) == BM_OK);
    BM_CHECK(info.size < 1024 * 1024);   /* far below what a reader takes */

    bm_model *b = calloc(1, sizeof *b);
    BM_REQUIRE(b);
    BM_CHECK_EQ_I(bm_session_load(f.dir, b), BM_OK);
    for (uint32_t i = 0; i < m->n_tracks; i++)
        BM_CHECK(same_slots(m->tracks[i].inserts, b->tracks[i].inserts));
    for (uint32_t i = 0; i < m->n_buses; i++)
        BM_CHECK(same_slots(m->buses[i].inserts, b->buses[i].inserts));
    BM_CHECK(same_slots(m->master.inserts, b->master.inserts));
    BM_CHECK_EQ_U(b->n_extra_inserts, BM_EXTRA_INSERTS);
    const bm_fx_slot_model *keyed = bm_model_insert_at(b, BM_STRIP_MASTER, 0, BM_MAX_INSERTS - 1);
    BM_REQUIRE(keyed);
    BM_CHECK(keyed->sidechain && keyed->bypass);
    BM_CHECK_EQ_U(keyed->key_track, m->tracks[0].id);
    BM_CHECK(!bm_model_insert_at(b, BM_STRIP_MASTER, 0, 4));
    BM_CHECK_EQ_I(bm_model_remove_track(b, b->tracks[0].id), BM_OK);
    BM_CHECK(b->n_extra_inserts < BM_EXTRA_INSERTS);
    BM_CHECK_EQ_I(bm_model_insert_store(b, BM_STRIP_MASTER, 0, 4, &extra), BM_OK);
    BM_CHECK_EQ_U(m->n_extra_inserts, BM_EXTRA_INSERTS);
    free(b);
    teardown(&f);
}

/* The Glue compressor, whatever its type is called; NULL if there is none. */
static const bm_fx_desc *glue_compressor(void)
{
    for (unsigned i = 0; i < bm_fx_count(); i++) {
        const char *l = bm_fx_at(i)->label;
        if (l && strncmp(l, "Glue", 4) == 0) return bm_fx_at(i);
    }
    return NULL;
}

/* A slot holds `d` at its defaults, switched in. */
static bool at_defaults(const bm_fx_slot_model *s, const bm_fx_desc *d)
{
    if (strcmp(s->type, d->type) != 0 || s->bypass) return false;
    for (unsigned k = 0; k < d->n_params && k < BM_FX_MAX_PARAMS; k++)
        if (s->params[k] != d->params[k].def) return false;
    return true;
}

/* "compressor" names the Compressor (fully wet by default: its defaults are
 * the registry's), as written by hand in SESSION_FORMAT.md, and the Glue
 * compressor beside it stays another effect with its own settings. */
BM_TEST(the_compressor_by_its_name)
{
    fixture f;
    BM_REQUIRE(setup(&f));
    const bm_fx_desc *c = bm_fx_find("compressor"), *g = glue_compressor();
    BM_REQUIRE(c);
    BM_CHECK_STR(c->label, "Compressor");
    BM_CHECK(c != g);
    BM_REQUIRE(c->n_params >= 1);
    unsigned labelled = 0;
    for (unsigned i = 0; i < bm_fx_count(); i++)
        labelled += bm_fx_at(i)->label && !strcmp(bm_fx_at(i)->label, "Compressor");
    BM_CHECK_EQ_U(labelled, 1);

    /* The bus: "compressor" alone, then the Glue compressor at its defaults.
     * The master: a Compressor bypassed with its first value at the
     * minimum.  The track: the label is not a type, so an empty slot. */
    char text[1024];
    snprintf(text, sizeof text,
             "{\"format\":1,\"buses\":[{\"id\":1,\"inserts\":"
             "[{\"type\":\"compressor\"}%s%s%s]}],"
             "\"tracks\":[{\"id\":2,\"inserts\":[{\"type\":\"Compressor\"}]}],"
             "\"master\":{\"inserts\":[null,{\"type\":\"compressor\",\"bypass\":true,"
             "\"params\":[%.9g]}]}}",
             g ? ",{\"type\":\"" : "", g ? g->type : "", g ? "\"}" : "",
             (double)c->params[0].min);
    bm_log_set_level(BM_LOG_ERROR);   /* it warns of the unknown "Compressor" */
    BM_CHECK_EQ_I(load_text(&f, text), BM_OK);
    bm_log_set_level(BM_LOG_INFO);
    BM_REQUIRE(f.m->n_buses == 1 && f.m->n_tracks == 1);
    BM_CHECK(at_defaults(&f.m->buses[0].inserts[0], c));
    if (g) BM_CHECK(at_defaults(&f.m->buses[0].inserts[1], g));
    BM_CHECK(all_empty(f.m->tracks[0].inserts));
    const bm_fx_slot_model *m = &f.m->master.inserts[1];
    BM_CHECK_STR(m->type, "compressor");
    BM_CHECK(m->bypass);
    BM_CHECK(m->params[0] == c->params[0].min);
    for (unsigned k = 1; k < c->n_params && k < BM_FX_MAX_PARAMS; k++)
        BM_CHECK(m->params[k] == c->params[k].def);

    /* Written by its type, every value, and read back the same. */
    BM_CHECK_EQ_I(bm_session_save(f.dir, f.m), BM_OK);
    char *saved = NULL;
    size_t len;
    BM_REQUIRE(bm_fs_read_all(f.file, &saved, &len, 1 << 20) == BM_OK);
    bm_json *root = bm_json_parse(saved, len, NULL, 0);
    free(saved);
    BM_REQUIRE(root);
    const bm_json *slot = bm_json_at(bm_json_get(bm_json_at(bm_json_get(root, "buses"), 0),
                                                 "inserts"), 0);
    BM_CHECK_STR(bm_json_str(bm_json_get(slot, "type"), ""), "compressor");
    BM_CHECK_EQ_U(bm_json_len(bm_json_get(slot, "params")),
                  c->n_params < BM_FX_MAX_PARAMS ? c->n_params : BM_FX_MAX_PARAMS);
    bm_json_free(root);
    bm_model *again = calloc(1, sizeof *again);
    BM_REQUIRE(again);
    BM_CHECK_EQ_I(bm_session_load(f.dir, again), BM_OK);
    BM_CHECK(same_slots(again->buses[0].inserts, f.m->buses[0].inserts));
    BM_CHECK(same_slots(again->master.inserts, f.m->master.inserts));
    free(again);
    teardown(&f);
}

BM_TEST_MAIN("session_inserts", BM_CASE(sessions_without_inserts),
             BM_CASE(inserts_are_read_as_far_as_they_make_sense),
             BM_CASE(switches_and_choices_are_whole), BM_CASE(damaged_inserts),
             BM_CASE(the_largest_session), BM_CASE(the_compressor_by_its_name))
