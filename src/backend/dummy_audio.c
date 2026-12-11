/*
 * dummy_audio.c - the dummy audio backend (see bm_audio_dummy.h).
 *
 * Portable: threads and clocks through bm_platform.h.
 */
#include "breadmix/bm_audio_dummy.h"

#include "breadmix/bm_platform.h"
#include "breadmix/bm_util.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const uint32_t k_rates[] = { 44100, 48000, 88200, 96000, 176400, 192000 };

/* The output peaks are written by the audio thread and read by any thread
 * while the stream runs, so they travel as the float's bits in an atomic. */
static inline float peak_load(atomic_uint_fast32_t *p)
{
    uint32_t bits = (uint32_t)atomic_load_explicit(p, memory_order_relaxed);
    float f;
    memcpy(&f, &bits, sizeof f);
    return f;
}

static inline void peak_store(atomic_uint_fast32_t *p, float f)
{
    uint32_t bits;
    memcpy(&bits, &f, sizeof bits);
    atomic_store_explicit(p, bits, memory_order_relaxed);
}

typedef struct dummy {
    bm_audio_backend base;
    bm_dummy_options opt;

    /* the pretended hardware */
    uint32_t n_devices;
    uint16_t dev_in[BM_MAX_DEVICES];
    uint16_t dev_out[BM_MAX_DEVICES];
    atomic_bool dev_present[BM_MAX_DEVICES];
    atomic_uint dev_flags[BM_MAX_DEVICES];
    uint32_t open_dev[BM_MAX_DEVICES]; /* hardware index for each open slot */

    /* the open stream */
    bool                 opened;
    bool                 started;
    bm_audio_config      cfg;
    bm_audio_stream_info info;
    bm_sample_t         *in_buf;                    /* n_in * block_frames */
    bm_sample_t         *out_buf;                   /* n_out * block_frames */
    const bm_sample_t   *in_ptrs[BM_MAX_INPUTS];
    bm_sample_t         *out_ptrs[BM_MAX_OUTPUTS];
    uint32_t             phase_inc[BM_MAX_INPUTS];  /* sine: per channel */
    bm_sample_t         *capture;                   /* n_out * capture_frames */
    uint32_t             captured;                  /* frames kept so far */
    atomic_uint_fast32_t out_peak_bits[BM_MAX_OUTPUTS];  /* float bits; any thread reads */

    /* the running stream */
    bm_thread           *thread;
    uint64_t             blocks_done;               /* audio thread only */
    uint64_t             start_ns;
    bool                 xrun_pending;
    atomic_bool          run;
    atomic_bool          finished;
    atomic_bool          realtime;
    atomic_uint_fast64_t frames;
    atomic_uint_fast64_t xruns;
} dummy;

/* ------------------------------------------------------------------------
 * Signals.  Each is a pure function of (channel, frame); the block filler
 * and bm_dummy_sample share the helpers below, so they give the same bits.
 * --------------------------------------------------------------------- */

static uint32_t sine_phase_inc(uint32_t rate, uint32_t channel)
{
    uint64_t hz = 110u + 55u * (uint64_t)channel;
    return (uint32_t)((hz << 32) / rate);
}

/* phase: 2^32 = one cycle.  Parabolic sine approximation, exact same result
 * everywhere (no libm). */
static inline float sine_from_phase(uint32_t phase)
{
    float x = (float)(int32_t)phase * (1.0f / 2147483648.0f);   /* -1 .. 1 */
    float ax = x < 0.0f ? -x : x;
    float y = 4.0f * x * (1.0f - ax);
    float ay = y < 0.0f ? -y : y;
    return 0.225f * (y * ay - y) + y;
}

static inline float counter_value(uint32_t channel, bm_frames_t frame)
{
    uint32_t v = (uint32_t)((frame + 1000003ull * channel) & 0xFFFFFFu);
    return bm_s24_to_float((int32_t)v - 0x800000);
}

static inline float noise_value(uint32_t channel, bm_frames_t frame)
{
    uint64_t z = frame * 0x9E3779B97F4A7C15ull +
                 ((uint64_t)channel + 1) * 0xBF58476D1CE4E5B9ull;
    z ^= z >> 30;
    z *= 0xBF58476D1CE4E5B9ull;
    z ^= z >> 27;
    z *= 0x94D049BB133111EBull;
    z ^= z >> 31;
    return bm_s24_to_float((int32_t)(z >> 40) - 0x800000);
}

static float effective_amplitude(float a)
{
    return a > 0.0f ? a : 0.5f;
}

bm_sample_t bm_dummy_sample(bm_dummy_signal signal, float amplitude,
                            uint32_t sample_rate, uint32_t channel,
                            bm_frames_t frame)
{
    float amp = effective_amplitude(amplitude);
    if (sample_rate == 0) sample_rate = BM_DEFAULT_SAMPLE_RATE;

    switch (signal) {
    case BM_DUMMY_SIG_SINE: {
        uint32_t inc = sine_phase_inc(sample_rate, channel);
        return amp * sine_from_phase((uint32_t)(frame * inc));
    }
    case BM_DUMMY_SIG_COUNTER:
        return counter_value(channel, frame);
    case BM_DUMMY_SIG_NOISE:
        return amp * noise_value(channel, frame);
    case BM_DUMMY_SIG_IMPULSE:
        return frame % sample_rate == 0 ? 1.0f : 0.0f;
    case BM_DUMMY_SIG_SILENCE:
    default:
        return 0.0f;
    }
}

static void fill_channel(const dummy *d, uint32_t ch, bm_frames_t frame,
                         bm_sample_t *out, uint32_t n)
{
    const float amp = effective_amplitude(d->opt.amplitude);

    switch (d->opt.signal) {
    case BM_DUMMY_SIG_SINE: {
        const uint32_t inc = d->phase_inc[ch];
        uint32_t phase = (uint32_t)(frame * inc);
        for (uint32_t i = 0; i < n; i++, phase += inc) out[i] = amp * sine_from_phase(phase);
        break;
    }
    case BM_DUMMY_SIG_COUNTER:
        for (uint32_t i = 0; i < n; i++) out[i] = counter_value(ch, frame + i);
        break;
    case BM_DUMMY_SIG_NOISE:
        for (uint32_t i = 0; i < n; i++) out[i] = amp * noise_value(ch, frame + i);
        break;
    case BM_DUMMY_SIG_IMPULSE: {
        uint32_t rem = (uint32_t)(frame % d->info.sample_rate);
        for (uint32_t i = 0; i < n; i++) {
            out[i] = rem == 0 ? 1.0f : 0.0f;
            if (++rem == d->info.sample_rate) rem = 0;
        }
        break;
    }
    case BM_DUMMY_SIG_SILENCE:
    default:
        memset(out, 0, n * sizeof out[0]);
        break;
    }
}

/* ------------------------------------------------------------------------
 * One block
 * --------------------------------------------------------------------- */

static uint64_t frames_to_ns(uint64_t frames, uint32_t rate)
{
    return (frames / rate) * 1000000000ull + (frames % rate) * 1000000000ull / rate;
}

static bool reached_total(const dummy *d)
{
    return d->opt.total_frames != 0 &&
           d->blocks_done * d->info.block_frames >= d->opt.total_frames;
}

static void deliver_block(dummy *d)
{
    const uint32_t n = d->info.block_frames;
    const bm_frames_t frame = d->blocks_done * n;

    for (uint32_t c = 0; c < d->info.n_in; c++)
        fill_channel(d, c, frame, d->in_buf + (size_t)c * n, n);
    memset(d->out_buf, 0, (size_t)d->info.n_out * n * sizeof d->out_buf[0]);

    bm_audio_block blk;
    blk.frame = frame;
    blk.time_ns = d->start_ns + frames_to_ns(frame, d->info.sample_rate);
    blk.nframes = n;
    blk.flags = 0;
    blk.n_in = d->info.n_in;
    blk.n_out = d->info.n_out;
    blk.in = d->in_ptrs;
    blk.out = d->out_ptrs;

    bool injected = d->opt.xrun_every_blocks != 0 && d->blocks_done != 0 &&
                    d->blocks_done % d->opt.xrun_every_blocks == 0;
    if (injected || d->xrun_pending) {
        blk.flags |= BM_BLOCK_XRUN;
        d->xrun_pending = false;
        atomic_fetch_add_explicit(&d->xruns, 1, memory_order_relaxed);
    }

    d->cfg.process(d->cfg.user, &blk);

    for (uint32_t c = 0; c < d->info.n_out; c++) {
        const bm_sample_t *o = d->out_ptrs[c];
        float peak = peak_load(&d->out_peak_bits[c]);
        for (uint32_t i = 0; i < n; i++) {
            float a = o[i] < 0.0f ? -o[i] : o[i];
            if (a > peak) peak = a;
        }
        peak_store(&d->out_peak_bits[c], peak);
    }
    if (d->capture && d->captured < d->opt.capture_frames) {
        uint32_t take = d->opt.capture_frames - d->captured;
        if (take > n) take = n;
        for (uint32_t c = 0; c < d->info.n_out; c++)
            memcpy(d->capture + (size_t)c * d->opt.capture_frames + d->captured,
                   d->out_ptrs[c], take * sizeof(bm_sample_t));
        d->captured += take;
    }

    d->blocks_done++;
    atomic_store_explicit(&d->frames, d->blocks_done * n, memory_order_release);
}

static void dummy_thread(void *arg)
{
    dummy *d = arg;
    const uint64_t period_ns = frames_to_ns(d->info.block_frames, d->info.sample_rate);

    while (atomic_load_explicit(&d->run, memory_order_acquire)) {
        if (reached_total(d)) break;

        if (d->opt.pace == BM_DUMMY_PACE_FAST) {
            if (d->opt.throttle && !d->opt.throttle(d->opt.throttle_user)) {
                bm_sleep_ns(1000 * 1000);
                continue;
            }
        } else {
            /* A card hands over a block when its last frame was captured. */
            uint64_t deadline = d->start_ns +
                frames_to_ns((d->blocks_done + 1) * d->info.block_frames, d->info.sample_rate);
            bm_sleep_until_ns(deadline);
            uint64_t now = bm_time_ns();
            if (now > deadline + period_ns) {
                /* We were kept off the CPU for more than a block: a real
                 * card would have lost samples.  Report it, and do not
                 * burst to catch up. */
                d->xrun_pending = true;
                d->start_ns += now - deadline;
            }
        }
        deliver_block(d);
    }
    if (reached_total(d)) atomic_store_explicit(&d->finished, true, memory_order_release);
}

/* ------------------------------------------------------------------------
 * The backend interface
 * --------------------------------------------------------------------- */

static void device_id(char *buf, size_t n, uint32_t index)
{
    snprintf(buf, n, "dummy:%u", (unsigned)index);
}

/* Index of the dummy device with this id; "" = first present device; -1 = unknown. */
static int find_device(const dummy *d, const char *id)
{
    if (id[0] == '\0') {
        for (uint32_t i = 0; i < d->n_devices; i++)
            if (atomic_load_explicit(&d->dev_present[i], memory_order_acquire)) return (int)i;
        return -1;
    }
    for (uint32_t i = 0; i < d->n_devices; i++) {
        if (!atomic_load_explicit(&d->dev_present[i], memory_order_acquire)) continue;
        char want[BM_ID_LEN];
        device_id(want, sizeof want, i);
        if (strcmp(want, id) == 0) return (int)i;
    }
    return -1;
}

static int dummy_enumerate(bm_audio_backend *b, bm_audio_device_info *out, int max)
{
    dummy *d = (dummy *)b;
    int n = 0;
    for (uint32_t i = 0; i < d->n_devices; i++) {
        if (!atomic_load_explicit(&d->dev_present[i], memory_order_acquire)) continue;
        if (n < max) {
            bm_audio_device_info *di = &out[n];
            memset(di, 0, sizeof *di);
            device_id(di->id, sizeof di->id, i);
            snprintf(di->name, sizeof di->name, "Dummy %u%s", (unsigned)i,
                     i == 0 ? " (test signals)" : (d->dev_out[i] ? "" : " (inputs only)"));
            di->in_channels = d->dev_in[i];
            di->out_channels = d->dev_out[i];
            di->n_rates = BM_ARRAY_LEN(k_rates);
            memcpy(di->rates, k_rates, sizeof k_rates);
            di->flags = (i == 0 ? BM_AUDIO_DEV_DEFAULT : 0u) |
                        atomic_load_explicit(&d->dev_flags[i], memory_order_acquire);
        }
        n++;
    }
    return n;
}

static void dummy_free_stream(dummy *d)
{
    free(d->in_buf);
    free(d->out_buf);
    free(d->capture);
    d->in_buf = NULL;
    d->out_buf = NULL;
    d->capture = NULL;
    d->captured = 0;
    d->opened = false;
}

static int dummy_open(bm_audio_backend *b, const bm_audio_config *cfg,
                      bm_audio_stream_info *info)
{
    dummy *d = (dummy *)b;
    if (!cfg || !cfg->process) return BM_ERR_INVALID;
    if (d->opened) return BM_ERR_STATE;

    uint32_t rate = cfg->sample_rate ? cfg->sample_rate : BM_DEFAULT_SAMPLE_RATE;
    uint32_t block = cfg->block_frames ? cfg->block_frames : BM_DEFAULT_BLOCK_FRAMES;
    if (block > BM_MAX_BLOCK) return BM_ERR_INVALID;
    bool rate_ok = false;
    for (size_t i = 0; i < BM_ARRAY_LEN(k_rates); i++) rate_ok |= k_rates[i] == rate;
    if (!rate_ok) return BM_ERR_UNSUPPORTED;
    if (cfg->n_extra > BM_MAX_DEVICES - 1) return BM_ERR_INVALID;

    bm_audio_stream_info si;
    memset(&si, 0, sizeof si);
    si.sample_rate = rate;
    si.block_frames = block;

    /* master first, then the extra devices (inputs and / or outputs) */
    bool used[BM_MAX_DEVICES] = { false };
    uint32_t open_dev[BM_MAX_DEVICES] = { 0 };
    for (uint32_t k = 0; k <= cfg->n_extra; k++) {
        const bm_audio_device_sel *sel = k == 0 ? &cfg->master : &cfg->extra[k - 1];
        int dev = find_device(d, sel->id);
        if (dev < 0) return BM_ERR_NOT_FOUND;
        if (atomic_load_explicit(&d->dev_flags[dev], memory_order_acquire) & BM_AUDIO_DEV_BUSY)
            return BM_ERR_BUSY;
        if (used[dev]) return BM_ERR_INVALID;
        used[dev] = true;
        open_dev[k] = (uint32_t)dev;

        uint16_t want_in = sel->in_channels ? sel->in_channels : d->dev_in[dev];
        if (want_in > d->dev_in[dev]) return BM_ERR_UNSUPPORTED;
        if (si.n_in + want_in > BM_MAX_INPUTS) return BM_ERR_UNSUPPORTED;

        uint16_t want_out = sel->out_channels ? sel->out_channels : d->dev_out[dev];
        if (want_out > d->dev_out[dev]) return BM_ERR_UNSUPPORTED;
        if (si.n_out + want_out > BM_MAX_OUTPUTS) return BM_ERR_UNSUPPORTED;

        device_id(si.device_ids[k], sizeof si.device_ids[k], (uint32_t)dev);
        for (uint16_t c = 0; c < want_in; c++) {
            si.in_map[si.n_in].device = (uint8_t)k;
            si.in_map[si.n_in].channel = c;
            si.n_in++;
        }
        for (uint16_t c = 0; c < want_out; c++) {
            si.out_map[si.n_out].device = (uint8_t)k;
            si.out_map[si.n_out].channel = c;
            si.n_out++;
        }
        si.n_devices++;
    }
    memcpy(d->open_dev, open_dev, sizeof open_dev);

    d->in_buf = calloc((size_t)(si.n_in ? si.n_in : 1) * block, sizeof(bm_sample_t));
    d->out_buf = calloc((size_t)(si.n_out ? si.n_out : 1) * block, sizeof(bm_sample_t));
    if (d->opt.capture_frames && si.n_out)
        d->capture = calloc((size_t)si.n_out * d->opt.capture_frames, sizeof(bm_sample_t));
    if (!d->in_buf || !d->out_buf || (d->opt.capture_frames && si.n_out && !d->capture)) {
        dummy_free_stream(d);
        return BM_ERR_NOMEM;
    }
    /* calloc touches nothing; the callback's thread must not be the one to
     * map these (and it would spoil every block time measured here). */
    bm_mem_touch(d->in_buf, (size_t)(si.n_in ? si.n_in : 1) * block * sizeof(bm_sample_t));
    bm_mem_touch(d->out_buf, (size_t)(si.n_out ? si.n_out : 1) * block * sizeof(bm_sample_t));
    if (d->capture)
        bm_mem_touch(d->capture, (size_t)si.n_out * d->opt.capture_frames * sizeof(bm_sample_t));
    for (uint32_t c = 0; c < si.n_in; c++) {
        d->in_ptrs[c] = d->in_buf + (size_t)c * block;
        d->phase_inc[c] = sine_phase_inc(rate, c);
    }
    for (uint32_t c = 0; c < si.n_out; c++) d->out_ptrs[c] = d->out_buf + (size_t)c * block;

    d->cfg = *cfg;
    d->info = si;
    d->opened = true;
    if (info) *info = si;
    return BM_OK;
}

static int dummy_start(bm_audio_backend *b)
{
    dummy *d = (dummy *)b;
    if (!d->opened || d->started) return BM_ERR_STATE;

    d->blocks_done = 0;
    d->captured = 0;
    d->xrun_pending = false;
    for (uint32_t c = 0; c < BM_MAX_OUTPUTS; c++) peak_store(&d->out_peak_bits[c], 0.0f);
    atomic_store(&d->frames, 0);
    atomic_store(&d->xruns, 0);
    atomic_store(&d->finished, false);
    atomic_store(&d->realtime, false);
    atomic_store(&d->run, true);
    d->start_ns = bm_time_ns();

    if (d->opt.pace != BM_DUMMY_PACE_MANUAL) {
        bm_thread_prio prio = d->opt.pace == BM_DUMMY_PACE_REALTIME ? BM_PRIO_REALTIME
                                                                    : BM_PRIO_NORMAL;
        d->thread = bm_thread_create("bm-audio", prio, dummy_thread, d);
        if (!d->thread) {
            atomic_store(&d->run, false);
            return BM_ERR;
        }
        atomic_store(&d->realtime, bm_thread_priority(d->thread) == BM_PRIO_REALTIME);
    }
    d->started = true;
    return BM_OK;
}

static int dummy_stop(bm_audio_backend *b)
{
    dummy *d = (dummy *)b;
    if (!d->started) return BM_OK;
    atomic_store_explicit(&d->run, false, memory_order_release);
    bm_thread_join(d->thread);
    d->thread = NULL;
    d->started = false;
    return BM_OK;
}

static void dummy_close(bm_audio_backend *b)
{
    dummy *d = (dummy *)b;
    dummy_stop(b);
    if (d->opened) dummy_free_stream(d);
}

static void dummy_get_stats(bm_audio_backend *b, bm_audio_stats *out)
{
    dummy *d = (dummy *)b;
    memset(out, 0, sizeof *out);
    out->frames = atomic_load_explicit(&d->frames, memory_order_acquire);
    out->xruns = atomic_load_explicit(&d->xruns, memory_order_relaxed);
    out->realtime = atomic_load_explicit(&d->realtime, memory_order_relaxed);
    out->n_devices = d->opened ? d->info.n_devices : 0;
    for (uint32_t i = 0; i < out->n_devices; i++)
        out->dev[i].present = atomic_load_explicit(&d->dev_present[d->open_dev[i]],
                                                   memory_order_acquire);
}

static void dummy_destroy(bm_audio_backend *b)
{
    dummy_close(b);
    free(b);
}

static const bm_audio_backend_vtbl k_dummy_vtbl = {
    "dummy",
    dummy_enumerate,
    dummy_open,
    dummy_start,
    dummy_stop,
    dummy_close,
    dummy_get_stats,
    dummy_destroy,
};

bm_audio_backend *bm_audio_dummy_create(const bm_dummy_options *opt)
{
    dummy *d = calloc(1, sizeof *d);
    if (!d) return NULL;
    d->base.vt = &k_dummy_vtbl;
    if (opt) d->opt = *opt;

    if (d->opt.n_devices == 0) {
        d->n_devices = 1;
        d->dev_in[0] = 8;
        d->dev_out[0] = d->opt.dev_out_channels[0] ? d->opt.dev_out_channels[0]
                      : (d->opt.out_channels ? d->opt.out_channels : 2);
        if (d->dev_out[0] > BM_MAX_OUTPUTS) d->dev_out[0] = BM_MAX_OUTPUTS;
    } else {
        d->n_devices = d->opt.n_devices > BM_MAX_DEVICES ? BM_MAX_DEVICES : d->opt.n_devices;
        for (uint32_t i = 0; i < d->n_devices; i++) {
            uint16_t ch = d->opt.in_channels[i];
            d->dev_in[i] = ch > BM_MAX_INPUTS ? BM_MAX_INPUTS : ch;
            uint16_t och = d->opt.dev_out_channels[i];
            if (och == 0 && i == 0) och = d->opt.out_channels ? d->opt.out_channels : 2;
            d->dev_out[i] = och > BM_MAX_OUTPUTS ? BM_MAX_OUTPUTS : och;
        }
    }
    for (uint32_t i = 0; i < BM_MAX_DEVICES; i++) {
        atomic_init(&d->dev_present[i], i < d->n_devices);
        atomic_init(&d->dev_flags[i], 0u);
    }
    atomic_init(&d->run, false);
    atomic_init(&d->finished, false);
    atomic_init(&d->realtime, false);
    atomic_init(&d->frames, 0);
    atomic_init(&d->xruns, 0);
    return &d->base;
}

static dummy *as_dummy(bm_audio_backend *b)
{
    return b && b->vt == &k_dummy_vtbl ? (dummy *)b : NULL;
}

int bm_audio_dummy_step(bm_audio_backend *b, uint32_t nblocks)
{
    dummy *d = as_dummy(b);
    if (!d) return BM_ERR_INVALID;
    if (!d->started || d->opt.pace != BM_DUMMY_PACE_MANUAL) return BM_ERR_STATE;

    uint32_t done = 0;
    for (; done < nblocks && !reached_total(d); done++) deliver_block(d);
    if (reached_total(d)) atomic_store(&d->finished, true);
    return (int)done;
}

bool bm_audio_dummy_finished(bm_audio_backend *b)
{
    dummy *d = as_dummy(b);
    return d && atomic_load_explicit(&d->finished, memory_order_acquire);
}

int bm_audio_dummy_wait(bm_audio_backend *b, uint32_t timeout_ms)
{
    dummy *d = as_dummy(b);
    if (!d) return BM_ERR_INVALID;

    const uint64_t t0 = bm_time_ns();
    for (;;) {
        if (atomic_load_explicit(&d->finished, memory_order_acquire)) return BM_OK;
        if (timeout_ms == 0) {
            if (!atomic_load_explicit(&d->run, memory_order_acquire)) return BM_OK;
        } else if (bm_time_ns() - t0 >= (uint64_t)timeout_ms * 1000000ull) {
            return BM_ERR_TIMEOUT;
        }
        bm_sleep_ns(1000 * 1000);
    }
}

const bm_sample_t *bm_audio_dummy_captured(bm_audio_backend *b, uint32_t out_channel,
                                           uint32_t *nframes)
{
    dummy *d = as_dummy(b);
    if (nframes) *nframes = 0;
    if (!d || !d->capture || out_channel >= d->info.n_out) return NULL;
    if (nframes) *nframes = d->captured;
    return d->capture + (size_t)out_channel * d->opt.capture_frames;
}

float bm_audio_dummy_output_peak(bm_audio_backend *b, uint32_t out_channel)
{
    dummy *d = as_dummy(b);
    if (!d || !d->opened || out_channel >= d->info.n_out) return 0.0f;
    return peak_load(&d->out_peak_bits[out_channel]);
}

void bm_audio_dummy_set_present(bm_audio_backend *b, uint32_t dev_index, bool present)
{
    dummy *d = as_dummy(b);
    if (!d || dev_index >= d->n_devices) return;
    atomic_store_explicit(&d->dev_present[dev_index], present, memory_order_release);
}

void bm_audio_dummy_set_flags(bm_audio_backend *b, uint32_t dev_index, uint32_t flags)
{
    dummy *d = as_dummy(b);
    if (!d || dev_index >= d->n_devices) return;
    atomic_store_explicit(&d->dev_flags[dev_index], flags, memory_order_release);
}
