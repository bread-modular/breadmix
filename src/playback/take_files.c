/*
 * take_files.c - a take's track files as playback finds them, and the
 * fades playback puts on them (bm_playback.h, "Shared with offline
 * rendering").
 *
 * bm_playback_open and the offline renderer (bm_render.h) both open a take
 * through bm_take_files_open and fade its cuts and its end through the
 * functions here, so what is rendered is what is played.  No state, no
 * thread: the fades are pure functions of the frame and are safe on the
 * realtime thread.
 */
#include "breadmix/bm_playback.h"

#include "breadmix/bm_json.h"
#include "breadmix/bm_platform.h"
#include "breadmix/bm_rf64.h"
#include "breadmix/bm_util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TF_TAKE_JSON_MAX (1u << 20)

typedef struct cand {
    char     name[40];
    uint32_t id;             /* from take.json; 0 = found in the directory */
} cand;

typedef struct cand_list {
    cand     c[BM_MAX_TRACKS];
    uint32_t n;
    uint32_t dropped;
} cand_list;

static bool is_track_name(const char *name)
{
    const size_t len = strlen(name);
    if (len < 11 || len >= sizeof ((cand *)0)->name) return false;
    if (strncmp(name, "track-", 6) != 0 || strcmp(name + len - 4, ".wav") != 0) return false;
    for (size_t i = 6; i < len - 4; i++)
        if (name[i] < '0' || name[i] > '9') return false;
    return true;
}

static bool cand_add(cand_list *l, const char *name, uint32_t id)
{
    for (uint32_t i = 0; i < l->n; i++)
        if (strcmp(l->c[i].name, name) == 0) return true;
    if (l->n == BM_MAX_TRACKS) {
        l->dropped++;
        return false;
    }
    bm_strlcpy(l->c[l->n].name, name, sizeof l->c[l->n].name);
    l->c[l->n].id = id;
    l->n++;
    return true;
}

static bool list_cb(void *user, const char *name, bool is_dir)
{
    if (!is_dir && is_track_name(name)) cand_add(user, name, 0);
    return true;
}

static int cand_cmp(const void *a, const void *b)
{
    const cand *x = a, *y = b;
    /* Numerically, which for these names is: shorter first, then by text. */
    const size_t lx = strlen(x->name), ly = strlen(y->name);
    if (lx != ly) return lx < ly ? -1 : 1;
    return strcmp(x->name, y->name);
}

static bool hex16(const char *s, uint8_t out[16])
{
    if (!s || strlen(s) != 32) return false;
    for (int i = 0; i < 32; i++) {
        const char ch = s[i];
        int v = ch >= '0' && ch <= '9' ? ch - '0' : ch >= 'a' && ch <= 'f' ? ch - 'a' + 10 : -1;
        if (v < 0) return false;
        out[i / 2] = (uint8_t)(i % 2 ? out[i / 2] | v : v << 4);
    }
    return true;
}

/* What take.json says the take holds.  A take without it, or with one that
 * cannot be read, is played from the files that are there. */
static void read_take_json(const char *dir, cand_list *l, uint8_t uuid[16], bool *have_uuid)
{
    char path[BM_PATH_LEN];
    char *text = NULL;
    size_t len = 0;
    if (!bm_path_join(path, sizeof path, dir, "take.json") ||
        bm_fs_read_all(path, &text, &len, TF_TAKE_JSON_MAX) != BM_OK)
        return;
    bm_json *v = bm_json_parse(text, len, NULL, 0);
    free(text);
    if (!v) return;
    *have_uuid = hex16(bm_json_str(bm_json_get(v, "uuid"), NULL), uuid);
    const bm_json *tracks = bm_json_get(v, "tracks");
    for (size_t i = 0; i < bm_json_len(tracks); i++) {
        const bm_json *t = bm_json_at(tracks, i);
        int64_t id = 0;
        if (!bm_json_int(bm_json_get(t, "id"), 1, UINT32_MAX, &id)) continue;
        const char *file = bm_json_str(bm_json_get(t, "file"), NULL);
        char name[40];
        if (!file || !is_track_name(file)) {
            snprintf(name, sizeof name, "track-%04u.wav", (unsigned)id);
            file = name;
        }
        cand_add(l, file, (uint32_t)id);
    }
    bm_json_free(v);
}

static void note_problem(bm_take_info *info, const char *name, const char *what)
{
    if (info->problem[0] == '\0') snprintf(info->problem, sizeof info->problem, "%s %s", name, what);
}


void bm_take_files_close(bm_take_files *tf)
{
    if (!tf) return;
    for (uint32_t f = 0; f < tf->n; f++) bm_rf64_reader_close(tf->file[f].r);
    memset(tf, 0, sizeof *tf);
}

int bm_take_files_open(bm_take_files *tf, const char *take_dir, uint32_t sample_rate,
                       bm_take_info *info_out)
{
    bm_take_info info;
    memset(&info, 0, sizeof info);
    if (info_out) *info_out = info;
    if (!tf) return BM_ERR_INVALID;
    memset(tf, 0, sizeof *tf);
    if (!take_dir) return BM_ERR_INVALID;

    char path[BM_PATH_LEN];
    bm_fs_info fi;
    if (bm_fs_stat(take_dir, &fi) != BM_OK || !fi.is_dir) return BM_ERR_NOT_FOUND;
    /* An unfinished take is repaired before it is played (SESSION_FORMAT 9). */
    if (bm_path_join(path, sizeof path, take_dir, "RECORDING") && bm_fs_stat(path, NULL) == BM_OK)
        return BM_ERR_STATE;
    info.recovered = bm_path_join(path, sizeof path, take_dir, "RECOVERED") &&
                     bm_fs_stat(path, NULL) == BM_OK;

    cand_list *cl = calloc(1, sizeof *cl);
    if (!cl) return BM_ERR_NOMEM;
    uint8_t uuid[16] = { 0 };
    bool have_uuid = false;
    read_take_json(take_dir, cl, uuid, &have_uuid);
    bm_fs_list(take_dir, list_cb, cl);
    qsort(cl->c, cl->n, sizeof cl->c[0], cand_cmp);

    int rc = BM_OK;
    bool other_rate = false;
    for (uint32_t i = 0; i < cl->n; i++) {
        const cand *c = &cl->c[i];
        bm_take_file *tfile = &tf->file[tf->n];
        bm_wav_format fmt;
        bm_wav_ident ident;
        uint64_t frames = 0;
        bm_rf64_reader *r = NULL;
        int orc = bm_path_join(path, sizeof path, take_dir, c->name)
                      ? bm_rf64_open(&r, path, &fmt, &ident, &frames) : BM_ERR_INVALID;
        if (orc == BM_ERR_NOMEM) {
            rc = orc;
            break;
        }
        if (orc != BM_OK) {
            info.n_unreadable++;
            note_problem(&info, c->name, orc == BM_ERR_NOT_FOUND ? "is missing" : "cannot be read");
            continue;
        }
        if (!have_uuid) {
            memcpy(uuid, ident.take_uuid, 16);
            have_uuid = true;
        }
        if (memcmp(uuid, ident.take_uuid, 16) != 0 || (c->id && c->id != ident.track_id)) {
            bm_rf64_reader_close(r);
            info.n_unreadable++;
            note_problem(&info, c->name, "belongs to another take");
            continue;
        }
        /* Without a rate asked for, the first file's is the take's. */
        if (sample_rate == 0) sample_rate = fmt.sample_rate;
        if (fmt.sample_rate != sample_rate) {
            other_rate = true;
            info.sample_rate = fmt.sample_rate;
            bm_rf64_reader_close(r);
            continue;
        }
        tfile->r = r;
        tfile->track_id = ident.track_id;
        tfile->channels = fmt.channels;
        tfile->frames = frames;
        bm_strlcpy(tfile->name, c->name, sizeof tfile->name);
        tf->n_chans += fmt.channels;
        tf->n++;
        if (frames > tf->length) tf->length = frames;
        info.sample_rate = fmt.sample_rate;
        info.bit_depth = (uint8_t)fmt.bit_depth;
    }
    if (rc == BM_OK && cl->dropped)
        bm_log(BM_LOG_WARN, "playback: %s has more than %d track files; %u are not played",
               take_dir, BM_MAX_TRACKS, (unsigned)cl->dropped);
    const uint32_t n_cand = cl->n;
    free(cl);

    if (rc == BM_OK && other_rate) rc = BM_ERR_UNSUPPORTED;
    if (rc == BM_OK && tf->n == 0) rc = n_cand ? BM_ERR_FORMAT : BM_ERR_NOT_FOUND;
    if (rc != BM_OK) {
        bm_take_files_close(tf);
        if (info_out) {
            info_out->sample_rate = info.sample_rate;
            info_out->n_unreadable = info.n_unreadable;
            memcpy(info_out->problem, info.problem, sizeof info.problem);
        }
        return rc;
    }

    for (uint32_t f = 0; f < tf->n; f++)
        if (tf->file[f].frames < tf->length) {
            info.n_short++;
            note_problem(&info, tf->file[f].name, "is shorter than the take");
        }
    tf->sample_rate = sample_rate;
    info.length = tf->length;
    info.n_tracks = tf->n;
    if (info_out) *info_out = info;
    return BM_OK;
}

/* ------------------------------------------------------------------------
 * Fades
 * --------------------------------------------------------------------- */

uint32_t bm_playback_tail_frames(uint32_t sample_rate)
{
    const uint32_t n = (uint32_t)((uint64_t)BM_PLAYBACK_TAIL_MS * sample_rate / 1000u);
    return n ? n : 1;
}

uint32_t bm_playback_cut_fade_frames(uint32_t sample_rate)
{
    return (uint32_t)((uint64_t)BM_PLAYBACK_CUT_FADE_MS * sample_rate / 1000u);
}

void bm_playback_fade_cuts(bm_sample_t *s, bm_frames_t at, uint32_t n, const bm_span *cut,
                           int n_cuts, uint32_t fade)
{
    const uint32_t F = fade;
    const bm_frames_t end = at + n;
    for (int i = 0; i < n_cuts; i++) {
        const bm_span c = cut[i];
        if (c.to + F <= at) continue;
        const bm_frames_t head = c.from > F ? c.from - F : 0;   /* the fade-out begins */
        if (head >= end) break;                                 /* ascending order */
        for (bm_frames_t p = head > at ? head : at; p < c.from && p < end; p++)
            s[p - at] *= (float)(c.from - p) / (float)(F + 1u);
        if (c.from < end && c.to > at) {
            const bm_frames_t a = c.from > at ? c.from : at;
            const bm_frames_t b = c.to < end ? c.to : end;
            memset(s + (a - at), 0, (size_t)(b - a) * sizeof *s);
        }
        for (bm_frames_t p = c.to > at ? c.to : at; p < c.to + F && p < end; p++)
            s[p - at] *= (float)(p - c.to + 1u) / (float)(F + 1u);
    }
}

void bm_playback_fade_tail(bm_sample_t *s, bm_frames_t at, uint32_t n, bm_frames_t end,
                           uint32_t tail_frames)
{
    if (at >= end || end - at >= (bm_frames_t)n + tail_frames) return;
    const float step = 1.0f / (float)tail_frames;
    for (uint32_t i = 0; i < n; i++) {
        if (at + i >= end) break;
        const bm_frames_t to_end = end - (at + i);
        if (to_end < tail_frames) s[i] *= (float)to_end * step;
    }
}
