/*
 * bm_render.h - a recorded take mixed offline: the master, or one track,
 * as interleaved stereo float, chunk by chunk.
 *
 * Implementation in src/render/render.c, tests in tests/test_render*.c.
 * Used by the export (src/export/), which turns the chunks into files.
 *
 * What comes out is what playback plays (docs/ARCHITECTURE.md, 11.4):
 *
 *   - the take's track files, matched to the model's tracks by id and
 *     channel count, opened exactly as bm_playback_open opens them
 *     (bm_take_files_open), with the cuts of edits.json silenced and the
 *     take's last BM_PLAYBACK_TAIL_MS faded with the same functions
 *     (bm_playback_fade_cuts, _fade_tail);
 *   - through a mixer of its own (bm_mixer.h) configured from the model:
 *     the tracks, the buses, the groups and their members, their widths
 *     (mono, stereo), sends, pre/post, to_master, fader, pan, mute and
 *     solo (a bus or group on a direct out is not in the master, so it
 *     is not in the render of the master either), and the insert
 *     effects of the model's strips (bm_fx.h: made, prepared for the
 *     take's rate and BM_RENDER_BLOCK, set to the model's values; a
 *     bypassed one is left out); an effect that cannot be made fails the
 *     open (BM_ERR_UNSUPPORTED for a type this build does not have, or the
 *     processor's error), with `info.problem`;
 *   - every automatable parameter has, as in the engine (rt_auto in
 *     src/engine/engine.c): when its lane is muted, the model's value;
 *     else, when the take's mix has an edit for it, the edit; else, when
 *     the automation log has values for it, those (the value at `from`,
 *     with everything before it, then each change on its sample with the
 *     mixer's ramps); else the model's value.  With `automation` off,
 *     the model's values only (no edits, no lane mutes), as bm_app plays
 *     a take with automation replay off.
 *
 * A range is the exact slice of the whole take's render: the samples of
 * [from, to) are those the render of [0, length) has at those frames, bit
 * for bit, with no fade at `from` or `to` (only the take's own end fades).
 * To get there the mixer is run silently, without reading audio, from the
 * last place before `from` where no automation was moving
 * (BM_RENDER_PREROLL_MS at most); info.exact_start says whether one was
 * found.  Without one (automation that never rested 20 ms in that time)
 * the ramps under way at `from` can differ from the whole render for at
 * most the length of a ramp.  Insert effects remember their input: with
 * any (not bypassed) the search starts BM_RENDER_FX_PREROLL_MS before
 * `from` and the pre-roll is mixed with the take's audio, so they have
 * heard at least that much of it.  The slice is then exact when that
 * reaches back to frame 0 (exact_start says so); later, an effect whose
 * memory is longer than the pre-roll (a long release) can differ a little.
 *
 * A stem (BM_RENDER_TRACK) is one track's own output: after its fader and
 * pan, gated as its direct way to the master is gated in the mix, that is
 * by its mute and by the solo switches of every track and bus (all with
 * their automation, edits and lane mutes), after its own insert effects.
 * So the stem of a track is silent while another track or a bus is
 * soloed, and a soloed track is heard even when it is muted (section 5.1).  It does not go through the
 * buses (its sends are left out), nor through its group's fader, balance,
 * mute, inserts, width and direct out (a soloed group still solos it), nor through the
 * master's inserts, fader and mute, and its to_master switch does not
 * matter: the stems of the tracks that go to the master add up to the
 * master's direct part before its inserts and fader, those of a group's
 * members to the group's input.
 *
 * Deterministic: the same spec over the same files gives the same bits,
 * however the caller cuts it into reads.  No thread of its own, no global
 * state, nothing shared with the engine: any thread may own a renderer,
 * several may run at once, also while the daemon plays or records (the
 * files are only read).  Memory is fixed when it is opened and does not
 * depend on the length of the take (BM_RENDER_MAX_BYTES, plus what the
 * insert effects allocate).
 */
#ifndef BREADMIX_BM_RENDER_H
#define BREADMIX_BM_RENDER_H

#include "bm_app.h"       /* bm_lane, bm_take_values: types only */
#include "bm_model.h"
#include "bm_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct bm_render bm_render;

typedef enum bm_render_target {
    BM_RENDER_MASTER = 0,     /* the master output */
    BM_RENDER_TRACK  = 1      /* one track's own output (a stem), see above */
} bm_render_target;

/* How far before `from` the mixer is run to arrive at the state of the
 * whole render; see the head of this file. */
#define BM_RENDER_PREROLL_MS 10000u

/* With insert effects: how much of the take's audio before `from` they
 * hear at least (see the head of this file). */
#define BM_RENDER_FX_PREROLL_MS 5000u

/* Frames mixed at a time: a read does at most ceil(max_frames / this)
 * mixer blocks. */
#define BM_RENDER_BLOCK 1024u

/* An upper bound of what one renderer allocates, for any take and model:
 * 64 track files (64 KiB of read buffer each), a log with the largest
 * records.  Measured with 64 tracks and an ordinary log: 4.7 MiB for the
 * master, 0.75 MiB for a stem (it reads one file). */
#define BM_RENDER_MAX_BYTES (16u * 1024u * 1024u)

typedef struct bm_render_spec {
    const char *session_dir;          /* the take is <session_dir>/takes/NNNN */
    uint32_t    take;                 /* its number, from 1 */
    uint8_t     target;               /* bm_render_target */
    uint32_t    track_id;             /* BM_RENDER_TRACK: which track */
    /* Take frames from .. to - 1.  `to` BM_FRAME_NOW: the end of the take
     * (from 0: the whole take). */
    bm_frames_t from, to;
    /* The session's strips and the values of their controls (bm_app_get_
     * model).  Required. */
    const bm_model *model;
    /* The edits of the take's mix (bm_app_get_take_mix): its entries with
     * source BM_TAKE_EDITED.  NULL, or one of another take (take_mix->take
     * != take): the take's mix.json is read instead. */
    const bm_take_values *take_mix;
    /* The muted automation lanes (bm_app_get_muted_lanes). */
    const bm_lane *muted;
    uint32_t       n_muted;
    bool           automation;        /* the take with its automation, as bm_app */
                                      /* plays it with replay on */
    /* Refuse (BM_ERR_FORMAT) a take with a track file that is missing,
     * damaged or short, or whose edits.json, mix.json or automation.bmal
     * cannot be read.  Otherwise those are played as playback plays them:
     * silence where audio is missing, the take as recorded where its edits
     * cannot be read, no automation from a log that cannot be read; and
     * `info` says so. */
    bool           strict;
    /* Makes the insert effects' processors: NULL = bm_fx_create.  For
     * tests (bm_app_set_fx_factory has the rules). */
    bm_processor *(*fx_create)(void *user, const char *type);
    void          *fx_user;
} bm_render_spec;                     /* nothing of it is kept after open */

typedef struct bm_render_info {
    uint32_t    sample_rate;          /* the take's own */
    uint32_t    channels;             /* 2: left, right */
    bm_frames_t frames;               /* to - from: what the reads deliver */
    bm_frames_t take_length;
    uint32_t    n_tracks;             /* track files of the take that can be read */
    uint32_t    n_matched;            /* of those, files of a track in the model */
    uint32_t    n_unreadable;         /* as bm_take_info */
    uint32_t    n_short;
    char        problem[96];
    int         edits_error;          /* edits.json: BM_OK or why not */
    int         mix_error;            /* mix.json (when it was read) */
    int         automation_error;     /* automation.bmal (a take without one is BM_OK) */
    bool        has_automation;
    bool        exact_start;          /* see the head of this file */
    uint32_t    n_inserts;            /* insert effects in the mix */
    bm_frames_t preroll_frames;       /* how far before `from` the mixer began */
} bm_render_info;

/*
 * Any thread.  Opens the take and prepares the mix up to `from` (the pre-
 * roll: at most BM_RENDER_PREROLL_MS of silent mixing, well under 100 ms).
 * `info` may be NULL; it is filled as far as known also on error.
 *
 *   BM_ERR_INVALID    no spec, session_dir or model; take 0; an unknown
 *                     target; from >= to; to beyond the take's end
 *   BM_ERR_NOT_FOUND  no such take, no track file in it; for
 *                     BM_RENDER_TRACK a track that is not in the model or
 *                     has no file in the take
 *   BM_ERR_STATE      the take is being recorded or was not repaired
 *                     (RECORDING marker)
 *   BM_ERR_UNSUPPORTED track files of different sample rates
 *   BM_ERR_FORMAT     no file can be read; with `strict`: see above
 *   BM_ERR_IO         the automation log (or, with insert effects, a track
 *                     file) could not be read during the pre-roll
 *   BM_ERR_UNSUPPORTED also: an insert effect of a type this build does not
 *                     have; an effect whose processor cannot be made or
 *                     prepared: its error (BM_ERR_NOMEM ...); `problem`
 *                     names the slot
 *   BM_ERR_NOMEM
 */
int bm_render_open(bm_render **out, const bm_render_spec *spec, bm_render_info *info);

/*
 * The owner's thread.  The next frames, at most `max_frames` (> 0), as
 * interleaved stereo float (L R L R ...), unclipped.  Returns how many
 * (> 0), 0 when all of [from, to) has been delivered, or a negative
 * bm_err: BM_ERR_INVALID for a NULL argument or max_frames 0, BM_ERR_IO
 * when a track file or the automation log cannot be read.  After an error
 * every further read returns the same error: a render is never silently
 * incomplete.
 */
int64_t bm_render_read(bm_render *r, float *interleaved_lr, uint32_t max_frames);

/* Frames delivered so far (for a progress display). */
bm_frames_t bm_render_position(const bm_render *r);

/* NULL is allowed.  A render may be closed before its end (cancelled). */
void bm_render_close(bm_render *r);

/* The length of a take and its sample rate, as a render would see them.
 * Errors as bm_render_open. */
int bm_render_take_length(const char *session_dir, uint32_t take, bm_frames_t *frames,
                          uint32_t *sample_rate);

#ifdef __cplusplus
}
#endif

#endif /* BREADMIX_BM_RENDER_H */
