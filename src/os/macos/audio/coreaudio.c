/* Fixed engine blocks on a CoreAudio clock; a separate clock supplies silence
 * if HAL stops. All device discovery/recovery stays off both audio threads. */
#include "coreaudio_io.h"
#include "breadmix/bm_platform.h"
#include "breadmix/bm_util.h"

#include <CommonCrypto/CommonDigest.h>
#include <limits.h>
#include <mach/mach_time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

_Static_assert(ATOMIC_BOOL_LOCK_FREE == 2 && ATOMIC_INT_LOCK_FREE == 2 &&
               ATOMIC_LLONG_LOCK_FREE == 2, "audio atomics must be lock-free");
_Static_assert(sizeof(bm_sample_t) == sizeof(Float32), "HAL uses float32");

typedef struct ca_route {
    char id[BM_ID_LEN];
    unsigned in_slot, in_count;   /* engine input range belonging to this endpoint */
    unsigned out_slot, out_count; /* engine output range belonging to this endpoint */
} ca_route;

typedef struct ca_backend {
    bm_audio_backend base;
    const ca_driver *driver;
    void *driver_ctx, *handle;
    bm_thread *monitor, *silence;
    bool opened;
    bm_audio_config cfg;
    bm_audio_stream_info info;
    ca_route route[CA_MAX_ENDPOINTS];
    unsigned n_routes;
    ca_plan attached;
    uint32_t total_in, total_out;
    int input_slot[BM_MAX_INPUTS];   /* physical HAL input channel, -1 if absent */
    int output_slot[BM_MAX_OUTPUTS]; /* physical HAL output channel, -1 if absent */
    mach_timebase_info_data_t timebase;
    uint64_t period_ns;

    /* Each producer publishes entry before checking the mode and the other
     * producer's flag. With sequential consistency, they cannot both enter;
     * neither waits or acquires a lock. HAL serializes each IOProc itself. */
    atomic_bool running, ready, armed, native, allow_silence, pending, native_entered, silence_entered;
    atomic_bool reset_native, native_delivered;
    atomic_uint events, present, devices;
    atomic_ullong frames, xruns, heartbeat, last_delivery;

    /* Used only by the active producer. */
    bm_sample_t *audio;
    const bm_sample_t *in[BM_MAX_INPUTS];
    bm_sample_t *out[BM_MAX_OUTPUTS];
    unsigned filled;
    bool native_last, sample_valid;
    double next_sample;
    uint64_t input_time, last_time;
} ca_backend;

void ca_stable_id(char out[BM_ID_LEN], const char *first, const char *second)
{
    static const char prefix[] = "coreaudio:";
    static const char hex[] = "0123456789abcdef";
    const char *tag = second ? CA_PAIR_PREFIX : "coreaudio-h:";
    size_t len = strlen(first);
    bool simple = len != 0 && len + sizeof prefix <= BM_ID_LEN;
    for (size_t i = 0; simple && i < len; ++i)
        simple = (unsigned char)first[i] > ' ' && (unsigned char)first[i] < 127;
    if (!second && simple) {
        memcpy(out, prefix, sizeof prefix - 1);
        memcpy(out + sizeof prefix - 1, first, len + 1);
        return;
    }
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    if (second) {
        char pair[2 * BM_ID_LEN + 1];
        int n = snprintf(pair, sizeof pair, "%s\n%s", first, second);
        CC_SHA256(pair, (CC_LONG)n, digest);
    } else {
        CC_SHA256(first, (CC_LONG)len, digest);
    }
    len = strlen(tag);
    memcpy(out, tag, len);
    for (unsigned i = 0; i < 24; ++i) {
        out[len++] = hex[digest[i] >> 4];
        out[len++] = hex[digest[i] & 15];
    }
    out[len] = 0;
}

static const ca_device *find_id(const ca_devices *s, const char *id)
{
    for (size_t i = 0; i < s->n; ++i)
        if (!strcmp(id, s->v[i].info.id)) return &s->v[i];
    return NULL;
}

static const ca_device *find_object(const ca_devices *s, AudioObjectID id)
{
    for (size_t i = 0; i < s->n; ++i)
        if (id == s->v[i].object) return &s->v[i];
    return NULL;
}

static const ca_device *default_master(const ca_devices *s, const ca_device **mic)
{
    const ca_device *out = find_object(s, s->default_out);
    const ca_device *in = find_object(s, s->default_in);
    *mic = out && !out->aggregate && in && in != out &&
           in->info.in_channels && !in->aggregate ? in : NULL;
    if (out || in) return out ? out : in;
    return s->n ? &s->v[0] : NULL;
}

static const ca_device *select_master(const ca_devices *s, const char *id,
                                     const ca_device **mic)
{
    *mic = NULL;
    if (!*id) return default_master(s, mic);
    if (strncmp(id, CA_PAIR_PREFIX, sizeof CA_PAIR_PREFIX - 1)) return find_id(s, id);
    /* An explicit saved pair still refers to the same endpoints if the
     * user's system defaults have since changed. */
    for (size_t o = 0; o < s->n; ++o) {
        const ca_device *out = &s->v[o];
        if (out->aggregate || !out->info.out_channels) continue;
        for (size_t i = 0; i < s->n; ++i) {
            const ca_device *in = &s->v[i];
            if (in == out || in->aggregate || !in->info.in_channels) continue;
            char pair[BM_ID_LEN];
            ca_stable_id(pair, out->info.id, in->info.id);
            if (!strcmp(id, pair)) { *mic = in; return out; }
        }
    }
    return NULL;
}

static int enumerate(bm_audio_backend *base, bm_audio_device_info *out, int max)
{
    ca_backend *b = (ca_backend *)base;
    if (max < 0 || (!out && max)) return BM_ERR_INVALID;
    ca_devices s = {0};
    int rc = b->driver->scan(b->driver_ctx, &s);
    if (rc < 0) { free(s.v); return rc; }
    const ca_device *mic, *master = default_master(&s, &mic);
    int n = 0;
    if (mic) {
        bm_audio_device_info pair = master->info;
        ca_stable_id(pair.id, master->info.id, mic->info.id);
        snprintf(pair.name, sizeof pair.name, "Default input + output");
        pair.in_channels = mic->info.in_channels;
        if (master->nominal_rate != mic->nominal_rate || !mic->info.n_rates) pair.n_rates = 0;
        pair.flags |= BM_AUDIO_DEV_DEFAULT | (mic->info.flags & BM_AUDIO_DEV_BUSY);
        if (n < max) out[n] = pair;
        ++n;
    }
    for (size_t i = 0; i < s.n; ++i, ++n) {
        if (n >= max) continue;
        out[n] = s.v[i].info;
        if (master == &s.v[i] && !mic) out[n].flags |= BM_AUDIO_DEV_DEFAULT;
    }
    free(s.v);
    return n;
}

static unsigned min_u(unsigned a, unsigned b) { return a < b ? a : b; }

static int channels(unsigned want, unsigned available, unsigned remaining)
{
    if (want > available || want > remaining) return BM_ERR_UNSUPPORTED;
    return (int)(want ? want : min_u(available, remaining));
}

static void route_add(ca_backend *b, const ca_device *d,
                      unsigned in_slot, unsigned n_in,
                      unsigned out_slot, unsigned n_out)
{
    ca_route *r = &b->route[b->n_routes++];
    memcpy(r->id, d->info.id, BM_ID_LEN);
    r->in_slot = in_slot;
    r->in_count = n_in;
    r->out_slot = out_slot;
    r->out_count = n_out;
}

static void inputs_add(bm_audio_stream_info *info, unsigned device, unsigned n)
{
    for (unsigned i = 0; i < n; ++i) {
        info->in_map[info->n_in].device = (uint8_t)device;
        info->in_map[info->n_in++].channel = (uint16_t)i;
    }
}

static void outputs_add(bm_audio_stream_info *info, unsigned device, unsigned n)
{
    for (unsigned i = 0; i < n; ++i) {
        info->out_map[info->n_out].device = (uint8_t)device;
        info->out_map[info->n_out++].channel = (uint16_t)i;
    }
}

static uint64_t duration(const ca_backend *b, unsigned frames)
{
    return (uint64_t)frames * 1000000000ull / b->info.sample_rate;
}

static uint64_t capture_time(const ca_backend *b, const AudioTimeStamp *now,
                             const AudioTimeStamp *in, uint64_t wall)
{
    if (now && in && (now->mFlags & in->mFlags & kAudioTimeStampHostTimeValid) &&
        now->mHostTime >= in->mHostTime) {
        uint64_t ticks = now->mHostTime - in->mHostTime;
        if (ticks < UINT32_MAX) {
            uint64_t ns = ticks * b->timebase.numer / b->timebase.denom;
            if (ns < wall) return wall - ns;
        }
    }
    return wall;
}

static void deliver(ca_backend *b, uint64_t t, bool silent)
{
    size_t bytes = b->info.block_frames * sizeof(bm_sample_t);
    if (silent)
        for (unsigned i = 0; i < b->info.n_in; ++i) memset((void *)b->in[i], 0, bytes);
    for (unsigned i = 0; i < b->info.n_out; ++i) memset(b->out[i], 0, bytes);
    uint64_t frame = atomic_load_explicit(&b->frames, memory_order_relaxed);
    bool xrun = atomic_exchange(&b->pending, false);
    if (t < b->last_time) t = b->last_time;
    b->last_time = t;
    const bm_audio_block block = {
        .frame = frame, .time_ns = t, .nframes = b->info.block_frames,
        .flags = xrun ? BM_BLOCK_XRUN : 0u, .n_in = b->info.n_in,
        .n_out = b->info.n_out, .in = b->in, .out = b->out
    };
    b->cfg.process(b->cfg.user, &block);
    if (xrun) atomic_fetch_add_explicit(&b->xruns, 1, memory_order_relaxed);
    atomic_store_explicit(&b->frames, frame + block.nframes, memory_order_relaxed);
}

/* Validate the HAL shape before using channel offsets. A NULL buffer data
 * pointer denotes a silent/disabled stream, not an absent channel range. */
static bool describe(const AudioBufferList *list, unsigned expected, unsigned *frames)
{
    if (!list) return !expected;
    if (list->mNumberBuffers > CA_MAX_BUFFERS) return false;
    unsigned channels_seen = 0;
    for (unsigned j = 0; j < list->mNumberBuffers; ++j) {
        const AudioBuffer *a = &list->mBuffers[j];
        unsigned ch = a->mNumberChannels;
        if (!ch) { if (a->mDataByteSize) return false; continue; }
        if (ch > expected - channels_seen) return false;
        channels_seen += ch;
        unsigned stride = ch * (unsigned)sizeof(bm_sample_t);
        unsigned n = a->mDataByteSize / stride;
        if (a->mDataByteSize % stride || n > CA_MAX_CALLBACK) return false;
        if (n == 0 && !a->mData) continue;
        if (!n || (*frames && *frames != n)) return false;
        *frames = n;
    }
    return channels_seen == expected;
}

typedef struct ca_lane { bm_sample_t *p; unsigned stride; } ca_lane;

static ca_lane lane(const AudioBufferList *list, unsigned channel)
{
    if (list) for (unsigned j = 0; j < list->mNumberBuffers; ++j) {
        const AudioBuffer *a = &list->mBuffers[j];
        if (channel < a->mNumberChannels)
            return (ca_lane){ a->mData ? (bm_sample_t *)a->mData + channel : NULL,
                              a->mNumberChannels };
        channel -= a->mNumberChannels;
    }
    return (ca_lane){0};
}

static void io(void *ctx, const AudioBufferList *input, AudioBufferList *output,
               const AudioTimeStamp *now, const AudioTimeStamp *stamp)
{
    ca_backend *b = ctx;
    /* HAL supplies zeroed output, including all unselected streams. */
    if (!atomic_load(&b->armed)) return;
    atomic_store(&b->native_entered, true);
    if (!atomic_load(&b->ready) || !atomic_load(&b->armed)) {
        atomic_store(&b->native_entered, false);
        return;
    }
    unsigned frames = 0;
    if ((atomic_load(&b->events) & CA_IO_CHANGED) ||
        !describe(input, b->total_in, &frames) || !describe(output, b->total_out, &frames) ||
        !frames) {
        atomic_fetch_or(&b->events, CA_IO_CHANGED);
        atomic_store(&b->native_entered, false);
        return;
    }

    uint64_t wall = bm_time_ns();
    atomic_store(&b->heartbeat, wall);
    /* A successful AudioDeviceStart is not a clock. Only a valid packet
     * can hand delivery back, and only once the silence producer is idle. */
    atomic_store(&b->native, true);
    if (!atomic_load(&b->armed) || atomic_load(&b->silence_entered)) {
        atomic_store(&b->native, false);
        atomic_store(&b->native_entered, false);
        return;
    }
    bool xrun = (atomic_fetch_and(&b->events, ~((unsigned)CA_IO_XRUN)) & CA_IO_XRUN) != 0;
    bool reset = atomic_exchange(&b->reset_native, false) || !b->native_last;
    bool valid = stamp && (stamp->mFlags & kAudioTimeStampSampleTimeValid);
    if (valid && !reset && b->sample_valid &&
        fabs(stamp->mSampleTime - b->next_sample) > 0.5) xrun = true;
    b->sample_valid = valid;
    if (valid) b->next_sample = stamp->mSampleTime + frames;
    if (xrun) atomic_store(&b->pending, true);
    if (xrun || reset) {
        b->filled = 0;
        for (unsigned c = 0; c < b->info.n_out; ++c)
            memset(b->out[c], 0, b->info.block_frames * sizeof(bm_sample_t));
    }
    b->native_last = true;
    ca_lane in[BM_MAX_INPUTS], out[BM_MAX_OUTPUTS];
    for (unsigned c = 0; c < b->info.n_in; ++c)
        in[c] = b->input_slot[c] < 0 ? (ca_lane){0} : lane(input, (unsigned)b->input_slot[c]);
    for (unsigned c = 0; c < b->info.n_out; ++c)
        out[c] = b->output_slot[c] < 0 ? (ca_lane){0} : lane(output, (unsigned)b->output_slot[c]);
    uint64_t t = capture_time(b, now, stamp, wall);

    /* One block of output buffering, and at most one partial input block.
     * Read slices from the previous output block before overwriting it. */
    for (unsigned pos = 0; pos < frames;) {
        unsigned off = b->filled;
        unsigned n = min_u(frames - pos, b->info.block_frames - off);
        if (!off) b->input_time = t + duration(b, pos);
        for (unsigned c = 0; c < b->info.n_in; ++c) {
            bm_sample_t *dst = (bm_sample_t *)b->in[c] + off;
            if (!in[c].p) memset(dst, 0, n * sizeof *dst);
            else for (unsigned i = 0; i < n; ++i)
                dst[i] = in[c].p[(pos + i) * in[c].stride];
        }
        for (unsigned c = 0; c < b->info.n_out; ++c) {
            if (!out[c].p) continue;
            const bm_sample_t *src = b->out[c] + off;
            for (unsigned i = 0; i < n; ++i) out[c].p[(pos + i) * out[c].stride] = src[i];
        }
        b->filled += n;
        pos += n;
        if (b->filled == b->info.block_frames) {
            atomic_store(&b->native_delivered, true);
            deliver(b, b->input_time, false);
            atomic_store(&b->last_delivery, wall);
            b->filled = 0;
        }
    }
    atomic_store(&b->native_entered, false);
}

static void silence_loop(void *arg)
{
    ca_backend *b = arg;
    uint64_t tick = min_u((unsigned)b->period_ns, 5000000u);
    while (atomic_load(&b->running)) {
        uint64_t now = bm_time_ns();
        uint64_t next = atomic_load(&b->last_delivery) + b->period_ns;
        if (atomic_load(&b->ready) && atomic_load(&b->allow_silence) &&
            (!atomic_load(&b->native) || !atomic_load(&b->armed)) && now >= next) {
            atomic_store(&b->silence_entered, true);
            if ((atomic_load(&b->native) && atomic_load(&b->armed)) ||
                atomic_load(&b->native_entered) || !atomic_load(&b->ready)) {
                atomic_store(&b->silence_entered, false);
                bm_sleep_ns(tick);
                continue;
            }
            /* Do not emit a burst of stale blocks after a sleep or stall. */
            b->native_last = false;
            b->filled = 0;
            deliver(b, now, true);
            atomic_store(&b->last_delivery, now - next > b->period_ns ? now : next);
            atomic_store(&b->silence_entered, false);
            next = atomic_load(&b->last_delivery) + b->period_ns;
        }
        now = bm_time_ns();
        bm_sleep_until_ns(next > now && next - now < tick ? next : now + tick);
    }
}

/* Freeze the engine map, rebuilding only the corresponding HAL offsets.
 * A missing extra never shifts the engine channels of any later extra. */
static unsigned make_plan(ca_backend *b, const ca_devices *s, ca_plan *plan,
                          int *in_map, int *out_map, uint32_t *nin, uint32_t *nout)
{
    unsigned present = 0;
    unsigned split = !strcmp(b->route[0].id, b->info.device_ids[0]) ? 0u : 1u;
    *nin = 0; *nout = 0;
    memset(plan, 0, sizeof *plan);
    plan->rate = b->info.sample_rate;
    for (unsigned c = 0; c < b->info.n_in; ++c) in_map[c] = -1;
    for (unsigned c = 0; c < b->info.n_out; ++c) out_map[c] = -1;
    for (unsigned k = 0; k < b->n_routes; ++k) {
        const ca_route *r = &b->route[k];
        const ca_device *d = find_id(s, r->id);
        if (!d || d->nominal_rate != plan->rate || !d->info.n_rates ||
            (!b->info.n_in && d->info.in_channels) || d->info.in_channels < r->in_count ||
            d->info.out_channels < r->out_count || (d->info.flags & BM_AUDIO_DEV_BUSY))
            continue;
        present |= 1u << (k <= split ? 0 : k - split);
        plan->out_used[plan->n] = (uint16_t)r->out_count;
        plan->endpoint[plan->n++] = *d;
        for (unsigned c = 0; c < r->in_count; ++c) in_map[r->in_slot + c] = (int)(*nin + c);
        for (unsigned c = 0; c < r->out_count; ++c) out_map[r->out_slot + c] = (int)(*nout + c);
        *nin += d->info.in_channels;
        *nout += d->info.out_channels;
    }
    const ca_device *master = find_id(s, b->route[0].id);
    if (!plan->n || !master || plan->endpoint[0].object != master->object) {
        plan->n = 0;
        present &= ~1u;
    } else if (split && b->route[1].in_count && in_map[b->route[1].in_slot] < 0) {
        present &= ~1u;
    }
    return present;
}

static void detach(ca_backend *b)
{
    atomic_store(&b->armed, false);
    atomic_store(&b->native, false);
    if (b->handle) b->driver->close(b->driver_ctx, b->handle);
    b->handle = NULL;
}

static int prepare(ca_backend *b, const ca_plan *plan, const int *in_map, const int *out_map,
                   unsigned nin, unsigned nout, bool authorize)
{
    atomic_store(&b->events, 0);
    int rc = b->driver->prepare(b->driver_ctx, plan, io, b, &b->events, authorize, &b->handle);
    if (rc < 0) return rc;
    b->attached = *plan;
    b->total_in = nin;
    b->total_out = nout;
    memcpy(b->input_slot, in_map, b->info.n_in * sizeof *in_map);
    memcpy(b->output_slot, out_map, b->info.n_out * sizeof *out_map);
    return BM_OK;
}

static int activate(ca_backend *b)
{
    int rc = b->driver->start(b->driver_ctx, b->handle);
    if (rc == BM_OK) {
        atomic_store(&b->heartbeat, bm_time_ns());
        atomic_store(&b->reset_native, true);
        atomic_store(&b->native_delivered, false);
        atomic_store(&b->armed, true);
    }
    return rc;
}

static bool same_plan(const ca_plan *a, const ca_plan *b)
{
    if (a->n != b->n) return false;
    for (unsigned i = 0; i < a->n; ++i) {
        const ca_device *x = &a->endpoint[i], *y = &b->endpoint[i];
        if (x->object != y->object || strcmp(x->info.id, y->info.id) ||
            x->nominal_rate != y->nominal_rate || x->period_frames != y->period_frames ||
            x->info.in_channels != y->info.in_channels || x->info.out_channels != y->info.out_channels)
            return false;
    }
    return true;
}

static void lose_native(ca_backend *b)
{
    atomic_store(&b->armed, false);
    atomic_store(&b->allow_silence, true);
    if (atomic_exchange(&b->native_delivered, false)) atomic_store(&b->pending, true);
    detach(b);
}

static void monitor_loop(void *arg)
{
    ca_backend *b = arg;
    uint64_t probe = bm_time_ns() + 100000000ull;
    while (atomic_load(&b->running)) {
        if (!atomic_load(&b->ready)) { bm_sleep_ns(1000000ull); continue; }
        uint64_t now = bm_time_ns();
        uint64_t beat = atomic_load(&b->heartbeat);
        uint64_t grace = 25000000ull + 3 * duration(b, b->attached.endpoint[0].period_frames);
        bool fault = b->handle && ((atomic_load(&b->events) & CA_IO_CHANGED) ||
                                   (now > beat && now - beat > grace));
        if (fault) {
            atomic_fetch_and(&b->present, ~1u);
            lose_native(b);
        }
        if (fault || now >= probe) {
            ca_devices s = {0};
            if (b->driver->scan(b->driver_ctx, &s) == BM_OK) {
                ca_plan p;
                int in_map[BM_MAX_INPUTS], out_map[BM_MAX_OUTPUTS];
                uint32_t nin, nout;
                unsigned present = make_plan(b, &s, &p, in_map, out_map, &nin, &nout);
                if (b->handle && (!same_plan(&b->attached, &p) ||
                                  (b->driver->valid && !b->driver->valid(b->driver_ctx, b->handle)))) {
                    lose_native(b);
                }
                if (!b->handle && p.n && atomic_load(&b->running)) {
                    if (prepare(b, &p, in_map, out_map, nin, nout, false) == BM_OK && activate(b) < 0)
                        detach(b);
                }
                atomic_store(&b->present, b->handle ? present : present & ~1u);
            }
            free(s.v);
            probe = bm_time_ns() + 100000000ull;
        }
        bm_sleep_ns(5000000ull);
    }
    detach(b);
}

static bool rate_matches(const ca_device *d, uint32_t rate)
{
    if (d->nominal_rate == rate) return d->info.n_rates != 0;
    if (d->nominal_rate)
        bm_log(BM_LOG_ERROR, "Core Audio device '%s' is at %u Hz, but BreadMix requested %u Hz. "
               "Use --rate to match all selected devices, or choose another route from --list-devices.",
               d->info.name, d->nominal_rate, rate);
    return false;
}

static int open_stream(bm_audio_backend *base, const bm_audio_config *cfg,
                       bm_audio_stream_info *info)
{
    ca_backend *b = (ca_backend *)base;
    if (b->opened) return BM_ERR_STATE;
    if (!cfg || !info || !cfg->process || cfg->n_extra >= BM_MAX_DEVICES ||
        !memchr(cfg->master.id, 0, BM_ID_LEN)) return BM_ERR_INVALID;
    for (unsigned e = 0; e < cfg->n_extra; ++e)
        if (!memchr(cfg->extra[e].id, 0, BM_ID_LEN)) return BM_ERR_INVALID;
    bm_audio_stream_info i = {0};
    i.sample_rate = cfg->sample_rate ? cfg->sample_rate : BM_DEFAULT_SAMPLE_RATE;
    i.block_frames = cfg->block_frames ? cfg->block_frames : BM_DEFAULT_BLOCK_FRAMES;
    if (i.block_frames > BM_MAX_BLOCK || i.sample_rate < 1000 || i.sample_rate > 768000)
        return BM_ERR_UNSUPPORTED;
    ca_devices s = {0};
    int rc = b->driver->scan(b->driver_ctx, &s);
    if (rc < 0) goto done;
    const ca_device *mic, *master = select_master(&s, cfg->master.id, &mic);
    rc = BM_ERR_NOT_FOUND;
    if (!master) goto done;
    rc = BM_ERR_BUSY;
    if ((master->info.flags | (mic ? mic->info.flags : 0u)) & BM_AUDIO_DEV_BUSY) goto done;
    rc = BM_ERR_UNSUPPORTED;
    if (mic && master->nominal_rate && mic->nominal_rate &&
        master->nominal_rate != mic->nominal_rate) {
        bm_log(BM_LOG_ERROR, "Core Audio cannot pair output '%s' (%u Hz) with input '%s' (%u Hz). "
               "No --rate matches both. Use --list-devices to choose a different route "
               "with --device ID, or match the rates in Audio MIDI Setup before retrying.",
               master->info.name, master->nominal_rate, mic->info.name, mic->nominal_rate);
        goto done;
    }
    if (!rate_matches(master, i.sample_rate) || (mic && !rate_matches(mic, i.sample_rate)) ||
        (master->aggregate && cfg->n_extra)) goto done;
    const ca_device *capture = mic ? mic : master;
    int nin = channels(cfg->master.in_channels, capture->info.in_channels, BM_MAX_INPUTS);
    int nout = channels(cfg->master.out_channels, master->info.out_channels, BM_MAX_OUTPUTS);
    if (nin < 0 || nout < 0 || (!nin && !nout)) goto done;
    b->n_routes = 0;
    route_add(b, master, 0, mic ? 0u : (unsigned)nin, 0, (unsigned)nout);
    if (mic) route_add(b, mic, 0, (unsigned)nin, 0, 0u);
    i.n_devices = 1;
    if (mic) ca_stable_id(i.device_ids[0], master->info.id, mic->info.id);
    else memcpy(i.device_ids[0], master->info.id, BM_ID_LEN);
    inputs_add(&i, 0, (unsigned)nin);
    outputs_add(&i, 0, (unsigned)nout);
    i.in_latency_frames[0] = nin ? capture->in_latency + i.block_frames : 0;
    i.out_latency_frames[0] = nout ? master->out_latency + i.block_frames : 0;
    for (unsigned e = 0; e < cfg->n_extra; ++e) {
        const ca_device *d;
        if (!cfg->extra[e].id[0]) {
            /* An unspecified extra follows the system input. */
            d = find_object(&s, s.default_in);
        } else d = find_id(&s, cfg->extra[e].id);
        if (!d) { rc = BM_ERR_NOT_FOUND; goto done; }
        if (d->info.flags & BM_AUDIO_DEV_BUSY) { rc = BM_ERR_BUSY; goto done; }
        if (d->aggregate || !rate_matches(d, i.sample_rate)) goto done;
        for (unsigned j = 0; j < b->n_routes; ++j)
            if (!strcmp(d->info.id, b->route[j].id)) { rc = BM_ERR_INVALID; goto done; }
        int ein = channels(cfg->extra[e].in_channels, d->info.in_channels, BM_MAX_INPUTS - i.n_in);
        int eout = channels(cfg->extra[e].out_channels, d->info.out_channels, BM_MAX_OUTPUTS - i.n_out);
        if (ein < 0 || eout < 0 || (!ein && !eout)) goto done;
        route_add(b, d, i.n_in, (unsigned)ein, i.n_out, (unsigned)eout);
        unsigned k = i.n_devices++;
        memcpy(i.device_ids[k], d->info.id, BM_ID_LEN);
        inputs_add(&i, k, (unsigned)ein);
        outputs_add(&i, k, (unsigned)eout);
        i.in_latency_frames[k] = ein ? d->in_latency + i.block_frames : 0;
        i.out_latency_frames[k] = eout ? d->out_latency + i.block_frames : 0;
    }

    b->info = i;
    b->cfg = *cfg;
    b->period_ns = duration(b, i.block_frames);
    size_t bytes = (i.n_in + i.n_out) * (size_t)i.block_frames * sizeof(bm_sample_t);
    b->audio = calloc(1, bytes);
    if (!b->audio) { rc = BM_ERR_NOMEM; goto done; }
    bm_mem_touch(b->audio, bytes);
    for (unsigned c = 0; c < i.n_in; ++c) b->in[c] = b->audio + c * i.block_frames;
    for (unsigned c = 0; c < i.n_out; ++c) b->out[c] = b->audio + (c + i.n_in) * i.block_frames;
    ca_plan plan;
    int in_map[BM_MAX_INPUTS], out_map[BM_MAX_OUTPUTS];
    uint32_t pi, po;
    unsigned present = make_plan(b, &s, &plan, in_map, out_map, &pi, &po);
    rc = prepare(b, &plan, in_map, out_map, pi, po, i.n_in != 0);
    if (rc == BM_OK) {
        *info = i;
        atomic_store(&b->present, present);
        atomic_store(&b->devices, i.n_devices);
        b->opened = true;
    } else {
        free(b->audio);
        b->audio = NULL;
    }
done:
    free(s.v);
    return rc;
}

static int stop(bm_audio_backend *base)
{
    ca_backend *b = (ca_backend *)base;
    atomic_store(&b->ready, false);
    atomic_store(&b->running, false);
    if (b->monitor) bm_thread_join(b->monitor);
    if (b->silence) bm_thread_join(b->silence);
    b->monitor = b->silence = NULL;
    return BM_OK;
}

static int start(bm_audio_backend *base)
{
    ca_backend *b = (ca_backend *)base;
    if (!b->opened || atomic_load(&b->running)) return BM_ERR_STATE;
    if (!b->handle) {
        ca_devices s = {0};
        int rc = b->driver->scan(b->driver_ctx, &s);
        if (rc == BM_OK) {
            ca_plan p;
            int in_map[BM_MAX_INPUTS], out_map[BM_MAX_OUTPUTS];
            uint32_t pi, po;
            unsigned present = make_plan(b, &s, &p, in_map, out_map, &pi, &po);
            if (!p.n) rc = BM_ERR_NOT_FOUND;
            else rc = prepare(b, &p, in_map, out_map, pi, po, false);
            if (rc == BM_OK) atomic_store(&b->present, present);
        }
        free(s.v);
        if (rc < 0) return rc;
    }
    b->filled = 0;
    atomic_store(&b->allow_silence, false);
    b->native_last = b->sample_valid = false;
    b->last_time = 0;
    atomic_store(&b->pending, false);
    atomic_store(&b->frames, 0);
    atomic_store(&b->xruns, 0);
    atomic_store(&b->last_delivery, bm_time_ns());
    /* Do not let a callback escape from a start that returns an error. */
    atomic_store(&b->running, true);
    b->silence = bm_thread_create("bm-ca-silence", BM_PRIO_HIGH, silence_loop, b);
    b->monitor = b->silence ? bm_thread_create("bm-ca-monitor", BM_PRIO_NORMAL, monitor_loop, b) : NULL;
    int rc = b->monitor ? activate(b) : BM_ERR_IO;
    if (rc < 0) {
        stop(base);
        detach(b);
        return rc;
    }
    atomic_store(&b->ready, true);
    return BM_OK;
}

static void close_stream(bm_audio_backend *base)
{
    ca_backend *b = (ca_backend *)base;
    stop(base);
    detach(b);
    free(b->audio);
    b->audio = NULL;
    b->opened = false;
    atomic_store(&b->devices, 0);
    atomic_store(&b->present, 0);
    atomic_store(&b->frames, 0);
    atomic_store(&b->xruns, 0);
}

static void stats(bm_audio_backend *base, bm_audio_stats *out)
{
    ca_backend *b = (ca_backend *)base;
    *out = (bm_audio_stats){0};
    out->frames = atomic_load(&b->frames);
    out->xruns = atomic_load(&b->xruns);
    out->n_devices = atomic_load(&b->devices);
    unsigned present = atomic_load(&b->present);
    /* HAL does not expose aggregate drift/fill, nor the callback's actual
     * scheduling policy via this interface. Do not claim measured values. */
    for (unsigned d = 0; d < out->n_devices; ++d) out->dev[d].present = (present & (1u << d)) != 0;
}

static void destroy(bm_audio_backend *base)
{
    close_stream(base);
    free(base);
}

static const bm_audio_backend_vtbl vtbl = {
    "coreaudio", enumerate, open_stream, start, stop, close_stream, stats, destroy
};

bm_audio_backend *ca_create_with_driver(const ca_driver *driver, void *ctx)
{
    ca_backend *b = calloc(1, sizeof *b);
    if (!b) return NULL;
    b->base.vt = &vtbl;
    b->driver = driver;
    b->driver_ctx = ctx;
    atomic_init(&b->running, false);
    atomic_init(&b->native, false);
    atomic_init(&b->armed, false);
    atomic_init(&b->allow_silence, false);
    atomic_init(&b->pending, false);
    atomic_init(&b->native_entered, false);
    atomic_init(&b->silence_entered, false);
    atomic_init(&b->ready, false);
    atomic_init(&b->native_delivered, false);
    atomic_init(&b->reset_native, false);
    atomic_init(&b->events, 0);
    atomic_init(&b->present, 0);
    atomic_init(&b->devices, 0);
    atomic_init(&b->frames, 0);
    atomic_init(&b->xruns, 0);
    atomic_init(&b->heartbeat, 0);
    atomic_init(&b->last_delivery, 0);
    if (mach_timebase_info(&b->timebase) != KERN_SUCCESS || !b->timebase.denom) {
        free(b);
        return NULL;
    }
    return &b->base;
}

bm_audio_backend *bm_audio_coreaudio_create(void)
{
    return ca_create_with_driver(&ca_hal_driver, NULL);
}
