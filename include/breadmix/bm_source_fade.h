/*
 * bm_source_fade.h - short fades on a track's source, so that nothing the
 * transport or the routing does is heard as a click.
 *
 * OWNER: phase (g).  Implementation in src/transport/source_fade.c, tests
 * in tests/test_source_fade.c.  Used by src/engine/engine.c only.
 *
 * The mixer ramps every gain it applies (faders, mutes, a strip switched on
 * or off).  What it cannot ramp is the signal it is handed: the engine
 * gives it one source per track and block, the live input or the take, and
 * when that choice changes, the signal changes with the block.  The engine
 * therefore makes the choice gradual.  A track's source is
 *
 *     live input x g_live  +  take x g_take  +  previous input x g_old
 *
 * and each g moves to its target (0 or 1) in a straight line over
 * BM_SOURCE_FADE_MS.  That gives: a crossfade when the source switch is
 * thrown, a fade-in of every take track on the same frame when a play
 * starts, a fade-out before the transport stops, and a crossfade from the
 * old input to the new one when a track's input is changed.  While nothing
 * moves, the engine hands the mixer the input or take buffer itself, as
 * before: no copy, not one sample changed.
 *
 * Realtime-safe: no allocation, no locks, no system calls.
 */
#ifndef BREADMIX_BM_SOURCE_FADE_H
#define BREADMIX_BM_SOURCE_FADE_H

#include "bm_types.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BM_SOURCE_FADE_MS 10u

/* The fade's length in frames at a sample rate (at least 1). */
static inline uint32_t bm_source_fade_frames(uint32_t sample_rate)
{
    const uint64_t n = (uint64_t)sample_rate * BM_SOURCE_FADE_MS / 1000u;
    return n ? (uint32_t)n : 1u;
}

/* One of the signals that make up a source. */
typedef struct bm_fade_part {
    const bm_sample_t *src;    /* NULL = silence */
    float gain;                /* where its gain stands before the block */
    float target;              /* where it is going */
} bm_fade_part;

/*
 * A gain `n` samples later: moved towards `target` by `step` per sample and
 * stopped there.  The k-th sample of a block (k = 1 .. n) is played with
 * bm_fade_gain_after(gain, target, step, k): the first one has already
 * moved, and after 1 / step samples the target is reached exactly.
 */
static inline float bm_fade_gain_after(float gain, float target, float step, uint32_t n)
{
    const float d = step * (float)n;
    if (gain < target) return gain + d >= target ? target : gain + d;
    return gain - d <= target ? target : gain - d;
}

/*
 * Writes the sum of the parts, each on its ramp, to out[0 .. nframes).
 * Returns false, and writes nothing, when every part is silent (no source,
 * or a gain that is 0 and stays 0): the caller hands on NULL.
 */
bool bm_fade_mix(bm_sample_t *out, uint32_t nframes, const bm_fade_part *parts,
                 uint32_t n_parts, float step);

#ifdef __cplusplus
}
#endif

#endif /* BREADMIX_BM_SOURCE_FADE_H */
