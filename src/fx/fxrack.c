/* The two mono paths of the Big Modular 32-bit FX rack. Each host lane has
 * its own full history; settings are shared, never the feedback audio. */
#include "fx_private.h"

#include <stdlib.h>

#define REF_RATE 44100u
#define REF_KHZ  44.1f
#define TAU      6.28318530717958647692f
#define LINES    8u
#define STAGES   4u
#define LFOS     4u
#define LEFT_MIN (10.0f / REF_KHZ)
#define LEFT_MAX (88199.0f / REF_KHZ)
#define RIGHT_MAX (2204.0f / REF_KHZ)

enum { TIME, FEEDBACK, DECAY, MIX };

/* Zero on the time controls and on Resonator feedback is the pre-control
 * state. It is serialized like any other value so recall can reproduce it.
 * The physical controls start at LEFT_MIN, 1 ms and 50% respectively. */
static const bm_fx_param_desc delayverb_params[] = {
    { "delay",    "Delay",      "ms", "lin", "", 0, LEFT_MAX, 0, 0 },
    { "feedback", "Feedback",   "%",  "lin", "", 0, 100, 0, 0 },
    { "decay",    "Hall decay", "s",  "log", "", 0.3f, 20, 3, 0 },
    { "mix",      "Delay ↔ Reverb",   "%",  "lin", "", 0, 100, 0, 0 },
};
static const bm_fx_param_desc resonator_params[] = {
    { "delay",    "Delay",    "ms", "lin", "", 0, RIGHT_MAX, 0, 0 },
    { "feedback", "Feedback", "%",  "lin", "", 0, 100, 0, 0 },
};
static const uint32_t late_ref[LINES] = {2207, 2411, 2621, 2861, 3119, 3407, 3709, 4049};
static const uint32_t spread_ms[STAGES] = {4, 9, 18, 36};
static const uint8_t masks[STAGES] = {0x5a, 0x33, 0x96, 0x69};
static const float lfo_hz[LFOS] = {0.31f, 0.47f, 0.67f, 0.89f};

typedef struct rack_ring {
    float *data;
    uint32_t size, write, filled;
} rack_ring;

typedef struct rack_lane {
    rack_ring comb, pre, diffuser[STAGES][LINES], late[LINES];
    float hp, lp, last_in, damp[LINES], cos_phase[LFOS], sin_phase[LFOS];
} rack_lane;

typedef struct rack_coeff { float gain[LINES], pole[LINES], level; } rack_coeff;

typedef struct fx_rack {
    fx_base b;
    bool verb;
    float *memory;
    rack_lane lane[FX_MAX_CH];
    float delay, delay_target, delay_step, feedback, feedback_target, fb_step, mix;
    uint32_t late_len[LINES], glide_left, glide_frames;
    bool hall_initial;
    float depth, hp_coeff, lp_coeff, hall_step, rot_cos[LFOS], rot_sin[LFOS];
    rack_coeff hall, hall_target;
} fx_rack;

/* Logical clearing is constant-time even for a two-second stereo delay.
 * A tap can only see samples written since the most recent reset. */
static void clear_ring(rack_ring *r) { r->write = r->filled = 0; }

static inline float tap(const rack_ring *r, uint32_t age)
{
    if (age > r->filled) return 0.0f;
    uint32_t i = r->write + r->size - age;
    if (i >= r->size) i -= r->size;
    return r->data[i];
}

static inline void push(rack_ring *r, float x)
{
    r->data[r->write] = x;
    if (++r->write == r->size) r->write = 0;
    if (r->filled < r->size) r->filled++;
}

static inline float swap(rack_ring *r, float x)
{
    float y = tap(r, r->size);
    push(r, x);
    return y;
}

static float coeff_at_rate(float at_ref, uint32_t rate)
{
    return rate == REF_RATE ? at_ref : -expm1f(log1pf(-at_ref) * ((float)REF_RATE / (float)rate));
}

static int rack_alloc(fx_base *b)
{
    fx_rack *f = (fx_rack *)b;
    uint32_t comb = f->verb ? 2u * b->rate : b->rate / 20u;
    uint32_t pre = b->rate * 22u / 1000u;
    uint32_t diffuser[STAGES][LINES], late[LINES];
    size_t count = comb;
    f->delay_step = coeff_at_rate(0.0001f, b->rate);
    f->fb_step = coeff_at_rate(0.01f, b->rate);
    if (f->verb) {
        float scale = b->fs / (float)REF_RATE;
        f->depth = 10.0f * scale;
        f->hp_coeff = expf(-TAU * 90.0f / b->fs);
        f->lp_coeff = 1.0f - expf(-TAU * 9000.0f / b->fs);
        f->hall_step = coeff_at_rate(0.002f, b->rate);
        f->glide_frames = (4096u * b->rate + REF_RATE / 2u) / REF_RATE;
        for (unsigned k = 0; k < LFOS; k++) {
            float a = TAU * lfo_hz[k] / b->fs;
            f->rot_cos[k] = cosf(a);
            f->rot_sin[k] = sinf(a);
        }
        count += pre;
        uint32_t seed = UINT32_C(0x2545f491);
        for (unsigned s = 0; s < STAGES; s++) {
            float step = (float)spread_ms[s] * b->fs / 8000.0f;
            for (unsigned c = 0; c < LINES; c++) {
                seed = seed * UINT32_C(1664525) + UINT32_C(1013904223);
                float jit = 0.15f + 0.7f * (float)(seed >> 8) / 16777216.0f;
                diffuser[s][c] = (uint32_t)(step * ((float)c + jit)) + 1u;
                count += diffuser[s][c];
            }
        }
        for (unsigned c = 0; c < LINES; c++) {
            f->late_len[c] = (late_ref[c] * b->rate + REF_RATE / 2u) / REF_RATE;
            late[c] = f->late_len[c] + (uint32_t)ceilf(f->depth) + 2u;
            count += late[c];
        }
    }
    count *= b->channels;
    f->memory = malloc(count * sizeof(*f->memory));
    if (!f->memory) return BM_ERR_NOMEM;
    /* Fault in all pages on the control thread, ahead of their RT writes. */
    volatile float *touch = f->memory;
    for (size_t i = 0; i < count; i++) touch[i] = 0.0f;
    float *next = f->memory;
    for (unsigned c = 0; c < b->channels; c++) {
        rack_lane *l = &f->lane[c];
        l->comb = (rack_ring){next, comb, 0, 0};
        next += comb;
        if (!f->verb) continue;
        l->pre = (rack_ring){next, pre, 0, 0};
        next += pre;
        for (unsigned s = 0; s < STAGES; s++) {
            for (unsigned i = 0; i < LINES; i++) {
                uint32_t n = diffuser[s][i];
                l->diffuser[s][i] = (rack_ring){next, n, 0, 0};
                next += n;
            }
        }
        for (unsigned i = 0; i < LINES; i++) {
            l->late[i] = (rack_ring){next, late[i], 0, 0};
            next += late[i];
        }
    }
    return BM_OK;
}

static void rack_release(fx_base *b)
{
    fx_rack *f = (fx_rack *)b;
    free(f->memory);
    f->memory = NULL;
}

static void rack_clear(fx_base *b)
{
    fx_rack *f = (fx_rack *)b;
    f->delay = (float)f->lane[0].comb.size;
    f->feedback = 0.0f;
    f->hall_initial = true;
    for (unsigned c = 0; c < b->channels; c++) {
        rack_lane *l = &f->lane[c];
        clear_ring(&l->comb);
        if (!f->verb) continue;
        clear_ring(&l->pre);
        l->hp = l->lp = l->last_in = 0.0f;
        memset(l->damp, 0, sizeof l->damp);
        for (unsigned s = 0; s < STAGES; s++)
            for (unsigned i = 0; i < LINES; i++) clear_ring(&l->diffuser[s][i]);
        for (unsigned i = 0; i < LINES; i++) clear_ring(&l->late[i]);
        for (unsigned k = 0; k < LFOS; k++) {
            l->cos_phase[k] = cosf(1.3f * (float)k);
            l->sin_phase[k] = sinf(1.3f * (float)k);
        }
    }
}

static void rack_targets(fx_base *b, uint32_t changed, bool reset)
{
    fx_rack *f = (fx_rack *)b;
    if (changed & (1u << TIME)) {
        float ms = b->param[TIME];
        if (ms == 0.0f) {
            f->delay_target = fmaxf(1.0f, b->fs / (float)REF_RATE);
        } else {
            float min = f->verb ? LEFT_MIN : 1.0f, max = f->verb ? LEFT_MAX : RIGHT_MAX;
            float low = f->verb ? 10.0f * b->fs / (float)REF_RATE : (float)(b->rate / 1000u);
            float high = (float)(f->lane[0].comb.size - 1u);
            float n = (fmaxf(ms, min) - min) / (max - min);
            float d = low + (high - low) * n;
            f->delay_target = f->verb ? d : (float)(uint32_t)d;
        }
    }
    if (changed & (1u << FEEDBACK)) {
        float pct = b->param[FEEDBACK];
        f->feedback_target = !f->verb && pct > 0.0f ? fmaxf(pct, 50.0f) / 100.0f : pct / 100.0f;
    }
    if (!f->verb) return;
    f->mix = b->param[MIX] / 100.0f;
    if (changed & (1u << DECAY)) {
        float rt60 = b->param[DECAY];
        for (unsigned c = 0; c < LINES; c++) {
            float d = (float)f->late_len[c];
            float g = powf(10.0f, -3.0f * d / (b->fs * rt60));
            float g_ny = powf(10.0f, -3.0f * d / (b->fs * (rt60 * 0.25f)));
            float r = g_ny / g;
            f->hall_target.gain[c] = g;
            f->hall_target.pole[c] = (1.0f - r) / (1.0f + r);
        }
        f->hall_target.level = 0.5f / sqrtf(1.0f + rt60);
        f->glide_left = reset || f->hall_initial ? 0 : f->glide_frames;
    }
}

static void hall_glide(fx_rack *f)
{
    if (f->hall_initial) {
        f->hall_initial = false;
        f->hall = f->hall_target;
    } else if (f->glide_left) {
        for (unsigned c = 0; c < LINES; c++) {
            f->hall.gain[c] += (f->hall_target.gain[c] - f->hall.gain[c]) * f->hall_step;
            f->hall.pole[c] += (f->hall_target.pole[c] - f->hall.pole[c]) * f->hall_step;
        }
        f->hall.level += (f->hall_target.level - f->hall.level) * f->hall_step;
        if (--f->glide_left == 0) f->hall = f->hall_target;
    }
}

static void hadamard(float x[LINES])
{
    for (unsigned step = 1; step < LINES; step *= 2) {
        for (unsigned i = 0; i < LINES; i += step * 2) {
            for (unsigned j = i; j < i + step; j++) {
                float a = x[j], b = x[j + step];
                x[j] = a + b;
                x[j + step] = a - b;
            }
        }
    }
}

static float hall_sample(const fx_rack *f, rack_lane *l, float in)
{
    l->hp = f->hp_coeff * (l->hp + in - l->last_in);
    l->last_in = in;
    l->lp += (l->hp - l->lp) * f->lp_coeff;
    float pre = swap(&l->pre, l->lp + 1e-20f);
    float x[LINES], early = 0.0f;
    for (unsigned c = 0; c < LINES; c++) x[c] = pre / 64.0f;
    for (unsigned s = 0; s < STAGES; s++) {
        for (unsigned c = 0; c < LINES; c++) {
            x[c] = swap(&l->diffuser[s][c], x[c]);
            if (masks[s] & (1u << c)) x[c] = -x[c];
            if (s == STAGES - 1) early += x[c];
        }
        hadamard(x);
    }
    float sum = 0.0f;
    for (unsigned c = 0; c < LINES; c++) {
        float mod = (c & 1u) ? l->sin_phase[c / 2] : l->cos_phase[c / 2];
        float d = (float)f->late_len[c] + f->depth * mod;
        uint32_t age = (uint32_t)d;
        float a = tap(&l->late[c], age), b = tap(&l->late[c], age + 1u);
        float y = a + (b - a) * (d - (float)age);
        float pole = f->hall.pole[c];
        l->damp[c] = f->hall.gain[c] * (1.0f - pole) * y + pole * l->damp[c];
        sum += l->damp[c];
    }
    for (unsigned c = 0; c < LINES; c++)
        push(&l->late[c], l->damp[c] - sum * 0.25f + x[c]);
    for (unsigned k = 0; k < LFOS; k++) {
        float co = l->cos_phase[k], si = l->sin_phase[k];
        float a = co * f->rot_cos[k] - si * f->rot_sin[k];
        float b = si * f->rot_cos[k] + co * f->rot_sin[k];
        float norm = 1.5f - 0.5f * (a * a + b * b);
        l->cos_phase[k] = a * norm;
        l->sin_phase[k] = b * norm;
    }
    const float *z = l->damp;
    float late = z[0] - z[1] + z[2] - z[3] - z[4] + z[5] - z[6] + z[7];
    float y = late * f->hall.level + 0.25f * early;
    float mag = fabsf(y);
    return mag > 0.7f ? copysignf(0.7f + 0.3f * tanhf((mag - 0.7f) / 0.3f), y) : y;
}

static void rack_process(bm_processor *p, float *const *io, uint32_t ch, uint32_t n)
{
    fx_rack *f = (fx_rack *)p;
    fx_base *b = &f->b;
    if (!b->prepared || !io || !ch || !n) return;
    if (ch > b->channels) ch = b->channels;
    /* Unlike the mastering effects, the next frame sees the new targets.
     * Then the firmware's own per-sample glides run, independent of blocks. */
    if (b->changed) {
        rack_targets(b, b->changed, false);
        b->changed = 0;
    }
    uint32_t cap = f->lane[0].comb.size;
    for (uint32_t i = 0; i < n; i++) {
        f->delay += (f->delay_target - f->delay) * f->delay_step;
        f->feedback += (f->feedback_target - f->feedback) * f->fb_step;
        uint32_t age = (uint32_t)f->delay;
        /* The full-capacity tap reads the slot about to be overwritten. */
        if (!age) age = cap;
        if (f->verb) hall_glide(f);
        for (unsigned c = 0; c < ch; c++) {
            rack_lane *l = &f->lane[c];
            float in = io[c][i], comb = tap(&l->comb, age);
            push(&l->comb, in + comb * f->feedback);
            if (f->verb) {
                float hall = hall_sample(f, l, in);
                io[c][i] = (1.0f - f->mix) * comb + f->mix * hall;
            } else {
                io[c][i] = comb;
            }
        }
    }
}

static const fx_ops rack_ops = {
    .tick = rack_targets, .clear = rack_clear, .alloc = rack_alloc, .release = rack_release,
};

#define RACK_VTBL(name) { name, fx_prepare, fx_reset, rack_process, fx_set_param, fx_latency, fx_destroy, NULL, NULL }
static const bm_processor_vtbl delayverb_vt = RACK_VTBL("delayverb");
static const bm_processor_vtbl resonator_vt = RACK_VTBL("resonator");

static bm_processor *delayverb_create(const bm_fx_module *module)
{
    fx_rack *f = (fx_rack *)fx_new(sizeof(*f), &module->desc, &rack_ops, module->vt);
    if (f) f->verb = true;
    return f ? &f->b.proc : NULL;
}

static bm_processor *resonator_create(const bm_fx_module *module)
{
    fx_base *b = fx_new(sizeof(fx_rack), &module->desc, &rack_ops, module->vt);
    return b ? &b->proc : NULL;
}

const bm_fx_module bm_fx_delayverb_module = {
    .desc = { "delayverb", "DelayVerb", 4, delayverb_params },
    .vt = &delayverb_vt,
    .create = delayverb_create,
};

const bm_fx_module bm_fx_resonator_module = {
    .desc = { "resonator", "Resonator", 2, resonator_params },
    .vt = &resonator_vt,
    .create = resonator_create,
};
