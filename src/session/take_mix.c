/*
 * take_mix.c - the edits of a take's mix and their file (see bm_take_mix.h).
 */
#include "breadmix/bm_take_mix.h"

#include "breadmix/bm_json.h"
#include "breadmix/bm_model.h"
#include "breadmix/bm_platform.h"
#include "breadmix/bm_util.h"
#include "model_json.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define MIX_FORMAT    1
#define MIX_MAX_BYTES (1u << 20)        /* BM_TAKE_MIX_MAX edits are 150 KB */

static int find(const bm_take_mix *m, uint8_t kind, uint32_t strip_id, uint8_t param,
                uint32_t bus_id)
{
    for (uint32_t i = 0; i < m->n; i++) {
        const bm_mix_edit *e = &m->edit[i];
        if (e->strip_id == strip_id && e->param == param && e->strip_kind == kind &&
            e->bus_id == bus_id)
            return (int)i;
    }
    return -1;
}

const bm_mix_edit *bm_take_mix_find(const bm_take_mix *m, uint8_t kind, uint32_t strip_id,
                                    uint8_t param, uint32_t bus_id)
{
    const int i = find(m, kind, strip_id, param, bus_id);
    return i < 0 ? NULL : &m->edit[i];
}

int bm_take_mix_set(bm_take_mix *m, uint8_t kind, uint32_t strip_id, uint8_t param,
                    uint32_t bus_id, float value)
{
    if (!bm_param_is_automatable((bm_param)param) || !isfinite(value) ||
        !bm_param_applies((bm_strip_kind)kind, (bm_param)param))
        return BM_ERR_INVALID;
    int i = find(m, kind, strip_id, param, bus_id);
    if (i < 0) {
        if (m->n >= BM_TAKE_MIX_MAX) return BM_ERR_FULL;
        i = (int)m->n++;
        m->edit[i] = (bm_mix_edit){ kind, param, strip_id, bus_id, 0.0f };
    }
    m->edit[i].value = bm_param_clamp((bm_param)param, value);
    return BM_OK;
}

bool bm_take_mix_unset(bm_take_mix *m, uint8_t kind, uint32_t strip_id, uint8_t param,
                       uint32_t bus_id)
{
    const int i = find(m, kind, strip_id, param, bus_id);
    if (i < 0) return false;
    m->n--;
    memmove(&m->edit[i], &m->edit[i + 1], (m->n - (uint32_t)i) * sizeof m->edit[0]);
    return true;
}

static void parse_edit(const bm_json *v, bm_take_mix *out)
{
    bm_strip_kind kind;
    bm_param param;
    int64_t id = 0, bus = 0;
    const bm_json *val = bm_json_get(v, "v");
    if (!bm_strip_kind_parse(bm_json_str(bm_json_get(v, "t"), ""), &kind) ||
        !bm_param_parse(bm_json_str(bm_json_get(v, "p"), ""), &param) ||
        bm_json_typeof(val) != BM_JSON_NUMBER)
        return;
    if (kind != BM_STRIP_MASTER && !bm_json_int(bm_json_get(v, "id"), 1, UINT32_MAX, &id)) return;
    if (bm_param_is_send(param) && !bm_json_int(bm_json_get(v, "bus"), 1, UINT32_MAX, &bus)) return;
    const double d = bm_json_num(val, 0.0);
    if (!(fabs(d) < 1e6)) return;
    (void)bm_take_mix_set(out, (uint8_t)kind, (uint32_t)id, (uint8_t)param, (uint32_t)bus, (float)d);
}

int bm_take_mix_load(const char *take_dir, bm_take_mix *out)
{
    char path[BM_PATH_LEN];
    char *text = NULL;
    size_t len = 0;
    int64_t format;
    out->n = 0;
    if (!bm_path_join(path, sizeof path, take_dir, BM_TAKE_MIX_FILE)) return BM_ERR_INVALID;
    int rc = bm_fs_read_all(path, &text, &len, MIX_MAX_BYTES);
    if (rc == BM_ERR_NOT_FOUND) return BM_OK;
    if (rc != BM_OK) return rc;
    bm_json *v = bm_json_parse(text, len, NULL, 0);
    free(text);
    const bm_json *edits = bm_json_get(v, "edits");
    if (!bm_json_int(bm_json_get(v, "format"), 1, MIX_FORMAT, &format) ||
        bm_json_typeof(edits) != BM_JSON_ARRAY)
        rc = BM_ERR_FORMAT;
    for (size_t i = 0; rc == BM_OK && i < bm_json_len(edits); i++)
        parse_edit(bm_json_at(edits, i), out);
    bm_json_free(v);
    return rc;
}

int bm_take_mix_save(const char *take_dir, const bm_take_mix *m)
{
    char path[BM_PATH_LEN];
    if (!bm_path_join(path, sizeof path, take_dir, BM_TAKE_MIX_FILE)) return BM_ERR_INVALID;
    if (m->n == 0) {
        const int gone = bm_fs_remove(path);
        return gone == BM_ERR_NOT_FOUND ? BM_OK : gone;
    }
    bm_json_out *o = bm_json_out_create();
    if (!o) return BM_ERR_NOMEM;
    bm_json_out_indent(o, 2);
    bm_json_begin_object(o);
    bm_json_key(o, "format");
    bm_json_put_int(o, MIX_FORMAT);
    bm_json_key(o, "edits");
    bm_json_begin_array(o);
    for (uint32_t i = 0; i < m->n; i++) {
        const bm_mix_edit *e = &m->edit[i];
        bm_json_begin_object(o);
        bm_json_put_target(o, e->strip_kind, e->strip_id, e->param, e->bus_id);
        bm_json_key(o, "v");
        bm_json_put_float(o, e->value);
        bm_json_end_object(o);
    }
    bm_json_end_array(o);
    bm_json_end_object(o);
    size_t len = 0;
    const char *text = bm_json_out_text(o, &len);
    const int rc = text ? bm_fs_write_atomic(path, text, len) : BM_ERR_NOMEM;
    bm_json_out_destroy(o);
    return rc;
}
