/*
 * source_fade.c - see bm_source_fade.h.  Realtime-safe.
 */
#include "breadmix/bm_source_fade.h"

#include <string.h>

bool bm_fade_mix(bm_sample_t *out, uint32_t n, const bm_fade_part *parts, uint32_t n_parts,
                 float step)
{
    bool any = false;
    for (uint32_t p = 0; p < n_parts; p++) {
        const bm_fade_part *pt = &parts[p];
        if (!pt->src || (pt->gain == 0.0f && pt->target == 0.0f)) continue;
        const bm_sample_t *src = pt->src;
        if (!any) {
            memset(out, 0, (size_t)n * sizeof *out);
            any = true;
        }
        if (pt->gain == pt->target) {
            const float g = pt->gain;
            for (uint32_t i = 0; i < n; i++) out[i] += src[i] * g;
            continue;
        }
        /* The ramp, then the rest at the target. */
        const float dist = pt->target > pt->gain ? pt->target - pt->gain : pt->gain - pt->target;
        const float sstep = pt->target > pt->gain ? step : -step;
        uint32_t ramp = step > 0.0f ? (uint32_t)(dist / step) : 0;
        if (ramp > n) ramp = n;
        const bool up = pt->target > pt->gain;
        for (uint32_t i = 0; i < ramp; i++) {
            float g = pt->gain + sstep * (float)(i + 1);
            if (up ? g > pt->target : g < pt->target) g = pt->target;   /* rounding */
            out[i] += src[i] * g;
        }
        /* A last partial step lands on the target itself. */
        const float g = pt->target;
        if (g != 0.0f)
            for (uint32_t i = ramp; i < n; i++) out[i] += src[i] * g;
    }
    return any;
}
