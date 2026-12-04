/*
 * export_render.c - bm_export_render_source: an export's audio from the
 * offline renderer (bm_render.h, src/render/), one renderer per file.
 *
 * The Makefile defines BM_HAVE_RENDER when src/render/ is in the tree;
 * without it every open fails with BM_ERR_UNSUPPORTED, and the export says
 * so instead of the build failing.
 *
 * Exports are strict: a take whose files, edits, mix or automation cannot
 * be read completely is refused (BM_ERR_FORMAT, with the renderer's reason)
 * rather than exported with silence where playback would play some.
 */
#include "export_private.h"

#include "breadmix/bm_util.h"

#include <stdio.h>
#include <string.h>

#ifdef BM_HAVE_RENDER
#include "breadmix/bm_render.h"

static int render_open(void *user, const bm_export_request *rq, const bm_export_snapshot *snap,
                       bm_export_target target, void **handle, char *why, size_t why_len)
{
    (void)user;
    bm_render_spec spec;
    bm_render_info info;
    memset(&spec, 0, sizeof spec);
    memset(&info, 0, sizeof info);
    spec.session_dir = rq->session_dir;
    spec.take = rq->take;
    spec.target = target.kind == 0 ? BM_RENDER_MASTER : BM_RENDER_TRACK;
    spec.track_id = target.track_id;
    spec.from = rq->from;
    spec.to = rq->to;
    spec.model = &snap->model;
    spec.take_mix = &snap->take_mix;
    spec.muted = snap->muted;
    spec.n_muted = snap->n_muted;
    spec.automation = snap->automation;
    spec.strict = true;
    bm_render *r = NULL;
    int rc = bm_render_open(&r, &spec, &info);
    if (rc != BM_OK) {
        if (!why || !why_len) return rc;
        if (info.problem[0]) snprintf(why, why_len, "%s", info.problem);
        else if (info.edits_error != BM_OK) snprintf(why, why_len, "edits.json: %s", bm_strerror(info.edits_error));
        else if (info.mix_error != BM_OK) snprintf(why, why_len, "mix.json: %s", bm_strerror(info.mix_error));
        else if (info.automation_error != BM_OK)
            snprintf(why, why_len, "automation.bmal: %s", bm_strerror(info.automation_error));
        else if (rc == BM_ERR_NOT_FOUND && target.kind) snprintf(why, why_len, "the take has no file of this track as the mixer has it");
        return rc;
    }
    if (info.channels != 2 || info.frames != rq->to - rq->from) {
        bm_render_close(r);
        if (why && why_len) snprintf(why, why_len, "the renderer does not give the range asked for");
        return BM_ERR_FORMAT;
    }
    *handle = r;
    return BM_OK;
}

static int64_t render_read(void *handle, float *stereo, uint32_t max_frames)
{
    return bm_render_read((bm_render *)handle, stereo, max_frames);
}

static void render_close(void *handle)
{
    bm_render_close((bm_render *)handle);
}

bool bm_export_have_renderer(void) { return true; }

#else

static int render_open(void *user, const bm_export_request *rq, const bm_export_snapshot *snap,
                       bm_export_target target, void **handle, char *why, size_t why_len)
{
    (void)user, (void)rq, (void)snap, (void)target, (void)handle;
    if (why && why_len) snprintf(why, why_len, "this build has no offline renderer");
    return BM_ERR_UNSUPPORTED;
}

static int64_t render_read(void *handle, float *stereo, uint32_t max_frames)
{
    (void)handle, (void)stereo, (void)max_frames;
    return BM_ERR_UNSUPPORTED;
}

static void render_close(void *handle) { (void)handle; }

bool bm_export_have_renderer(void) { return false; }

#endif

const bm_export_source *bm_export_render_source(void)
{
    static const bm_export_source source = { NULL, render_open, render_read, render_close };
    return &source;
}
