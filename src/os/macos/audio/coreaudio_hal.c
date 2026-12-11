/* CoreAudio object discovery and IOProc lifetime. No physical device rate,
 * format, buffer size, system default, or global aggregate is changed. */
#include "coreaudio_io.h"
#include "../privacy/capture_auth.h"
#include "breadmix/bm_platform.h"

#include <CoreFoundation/CoreFoundation.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define GLOBAL kAudioObjectPropertyScopeGlobal
#define IN kAudioObjectPropertyScopeInput
#define OUT kAudioObjectPropertyScopeOutput
#define SYSTEM ((AudioObjectID)kAudioObjectSystemObject)
#define ADDRESS(sel, scope) ((AudioObjectPropertyAddress){sel, scope, kAudioObjectPropertyElementMain})
#define PRIVATE_UID "org.breadmix.private."
#define MAX_PROPERTY (1024u * 1024u)
#define MAX_HAL_HANDLES 16u

typedef struct hal_watch {
    AudioObjectID object;
    AudioObjectPropertyAddress address;
} hal_watch;

typedef struct hal_io {
    AudioObjectID device;
    AudioDeviceIOProcID proc;
    bool aggregate, starting;
    ca_io_fn fn;
    void *user;
    atomic_uint *events;
    atomic_bool enabled;
    atomic_uint entered;
    hal_watch watch[2 * CA_MAX_BUFFERS + 12];
    unsigned n_watch;
    AudioStreamID ids[2][CA_MAX_BUFFERS];
    unsigned n_streams[2];
    uint32_t rate;
    struct hal_io *next;
} hal_io;

/* A driver can refuse teardown. Retain that ownership and retry before
 * preparing anything new. These are control-side only; callbacks never
 * touch the mutex or quarantine. The bound includes live handles. */
static pthread_mutex_t retirement_lock = PTHREAD_MUTEX_INITIALIZER;
static hal_io *retirement;
static unsigned reserved;

static OSStatus get(AudioObjectID object, AudioObjectPropertyAddress a, UInt32 size, void *out)
{
    UInt32 n = size;
    OSStatus rc = AudioObjectGetPropertyData(object, &a, 0, NULL, &n, out);
    return !rc && n != size ? kAudioHardwareBadPropertySizeError : rc;
}

static void *array(AudioObjectID object, AudioObjectPropertyAddress a, UInt32 *n)
{
    *n = 0;
    UInt32 size;
    if (AudioObjectGetPropertyDataSize(object, &a, 0, NULL, &size) || size > MAX_PROPERTY)
        return NULL;
    void *data = malloc(size ? size : 1);
    if (!data) return NULL;
    if (size && AudioObjectGetPropertyData(object, &a, 0, NULL, &size, data)) {
        free(data);
        return NULL;
    }
    *n = size;
    return data;
}

static UInt32 integer(AudioObjectID object, AudioObjectPropertySelector selector,
                      AudioObjectPropertyScope scope)
{
    UInt32 value = 0;
    if (get(object, ADDRESS(selector, scope), sizeof value, &value)) return 0;
    return value;
}

static CFStringRef string(AudioObjectID object, AudioObjectPropertySelector selector)
{
    CFStringRef value = NULL;
    if (get(object, ADDRESS(selector, GLOBAL), sizeof value, &value)) return NULL;
    return value;
}

static uint32_t nominal(AudioObjectID object)
{
    Float64 rate;
    if (get(object, ADDRESS(kAudioDevicePropertyNominalSampleRate, GLOBAL), sizeof rate, &rate) ||
        !(rate >= 1000 && rate <= 768000) || fabs(rate - round(rate)) > 0.01) return 0;
    return (uint32_t)round(rate);
}

static bool width(AudioObjectID object, AudioObjectPropertyScope scope, unsigned *out)
{
    UInt32 bytes;
    AudioObjectPropertyAddress a = ADDRESS(kAudioDevicePropertyStreamConfiguration, scope);
    *out = 0;
    if (!AudioObjectHasProperty(object, &a)) return true;
    AudioBufferList *list = array(object, a, &bytes);
    bool ok = list && bytes >= offsetof(AudioBufferList, mBuffers) &&
              list->mNumberBuffers <= CA_MAX_BUFFERS &&
              list->mNumberBuffers <= (bytes - offsetof(AudioBufferList, mBuffers)) / sizeof(AudioBuffer);
    if (ok) for (unsigned i = 0; i < list->mNumberBuffers; ++i) {
        unsigned ch = list->mBuffers[i].mNumberChannels;
        if (ch > UINT16_MAX - *out) { ok = false; break; }
        *out += ch;
    }
    free(list);
    return ok;
}

static bool busy(AudioObjectID object)
{
    pid_t owner = -1;
    return !get(object, ADDRESS(kAudioDevicePropertyHogMode, GLOBAL), sizeof owner, &owner) &&
           owner != -1 && owner != getpid();
}

static uint32_t latency(AudioObjectID object, AudioObjectPropertyScope scope, uint32_t period)
{
    UInt32 stream_max = 0, bytes;
    AudioStreamID *ids = array(object, ADDRESS(kAudioDevicePropertyStreams, scope), &bytes);
    if (ids) for (unsigned i = 0; i < bytes / sizeof *ids; ++i) {
        UInt32 frames = integer(ids[i], kAudioStreamPropertyLatency, GLOBAL);
        if (frames > stream_max) stream_max = frames;
    }
    free(ids);
    uint64_t n = (uint64_t)integer(object, kAudioDevicePropertyLatency, scope) +
                 integer(object, kAudioDevicePropertySafetyOffset, scope) + stream_max + period;
    /* Real latency is much smaller; leave headroom for the engine block. */
    return n > UINT32_MAX - BM_MAX_BLOCK ? 0 : (uint32_t)n;
}

static bool supports_io(AudioObjectID object, AudioObjectPropertyScope scope,
                        uint32_t rate, unsigned channels)
{
    if (!channels) return true;
    UInt32 bytes;
    AudioStreamID *ids = array(object, ADDRESS(kAudioDevicePropertyStreams, scope), &bytes);
    unsigned n = bytes / sizeof *ids;
    bool ok = ids && n && n <= CA_MAX_BUFFERS && bytes % sizeof *ids == 0;
    unsigned total = 0;
    for (unsigned i = 0; ok && i < n; ++i) {
        AudioStreamBasicDescription f;
        ok = !get(ids[i], ADDRESS(kAudioStreamPropertyVirtualFormat, GLOBAL), sizeof f, &f) &&
             ca_hal_float_format(&f, rate) && f.mChannelsPerFrame <= channels - total;
        if (ok) total += f.mChannelsPerFrame;
    }
    free(ids);
    return ok && total == channels;
}

static bool read_device(AudioObjectID object, ca_device *d)
{
    if (!integer(object, kAudioDevicePropertyDeviceIsAlive, GLOBAL)) return false;
    unsigned in, out;
    if (!width(object, IN, &in) || !width(object, OUT, &out) || (!in && !out)) return false;
    CFStringRef uid = string(object, kAudioDevicePropertyDeviceUID);
    if (!uid) return false;
    bool private_device = CFStringHasPrefix(uid, CFSTR(PRIVATE_UID));
    CFIndex max = CFStringGetMaximumSizeForEncoding(CFStringGetLength(uid), kCFStringEncodingUTF8);
    char *raw = !private_device && max > 0 && max < MAX_PROPERTY ? malloc((size_t)max + 1) : NULL;
    bool ok = raw && CFStringGetCString(uid, raw, max + 1, kCFStringEncodingUTF8) && raw[0];
    CFRelease(uid);
    if (ok) ca_stable_id(d->info.id, raw, NULL);
    free(raw);
    if (!ok) return false;
    CFStringRef name = string(object, kAudioObjectPropertyName);
    if (name) {
        /* CFStringGetCString fails rather than truncating long UTF-8 names. */
        CFIndex used = 0;
        CFStringGetBytes(name, CFRangeMake(0, CFStringGetLength(name)), kCFStringEncodingUTF8,
                         0, false, (UInt8 *)d->info.name, sizeof d->info.name - 1, &used);
        d->info.name[used] = 0;
        CFRelease(name);
    }
    if (!d->info.name[0]) memcpy(d->info.name, "CoreAudio Device", sizeof "CoreAudio Device");
    d->object = object;
    d->info.in_channels = (uint16_t)in;
    d->info.out_channels = (uint16_t)out;
    d->info.flags = busy(object) ? BM_AUDIO_DEV_BUSY : 0;
    d->aggregate = integer(object, kAudioObjectPropertyClass, GLOBAL) == kAudioAggregateDeviceClassID;
    d->nominal_rate = nominal(object);
    d->period_frames = integer(object, kAudioDevicePropertyBufferFrameSize, GLOBAL);
    if (in) d->in_latency = latency(object, IN, d->period_frames);
    if (out) d->out_latency = latency(object, OUT, d->period_frames);
    if (d->nominal_rate && d->period_frames && d->period_frames <= CA_MAX_CALLBACK &&
        integer(object, kAudioDevicePropertyUsesVariableBufferFrameSizes, GLOBAL) <= CA_MAX_CALLBACK &&
        supports_io(object, IN, d->nominal_rate, in) && supports_io(object, OUT, d->nominal_rate, out)) {
        d->info.rates[0] = d->nominal_rate;
        d->info.n_rates = 1;
    }
    return true;
}

static int scan(void *ctx, ca_devices *s)
{
    (void)ctx;
    UInt32 bytes;
    AudioDeviceID *ids = array(SYSTEM, ADDRESS(kAudioHardwarePropertyDevices, GLOBAL), &bytes);
    if (!ids) return BM_ERR_IO;
    unsigned count = bytes / sizeof *ids;
    s->v = calloc(count ? count : 1, sizeof *s->v);
    if (!s->v) { free(ids); return BM_ERR_NOMEM; }
    s->n = 0;
    s->default_in = integer(SYSTEM, kAudioHardwarePropertyDefaultInputDevice, GLOBAL);
    s->default_out = integer(SYSTEM, kAudioHardwarePropertyDefaultOutputDevice, GLOBAL);
    for (unsigned i = 0; i < count; ++i) {
        ca_device d = {0};
        if (read_device(ids[i], &d)) s->v[s->n++] = d;
    }
    free(ids);
    return BM_OK;
}

static int error(OSStatus rc)
{
    switch (rc) {
    case 0: return BM_OK;
    case kAudioHardwareBadObjectError:
    case kAudioHardwareBadDeviceError: return BM_ERR_NOT_FOUND;
    case kAudioDevicePermissionsError: return BM_ERR_BUSY;
    case kAudioHardwareUnsupportedOperationError:
    case kAudioDeviceUnsupportedFormatError: return BM_ERR_UNSUPPORTED;
    default: return BM_ERR_IO;
    }
}

static int aggregate(const ca_plan *p, AudioObjectID *out)
{
    int rc = BM_ERR_NOMEM;
    const int one = 1, zero = 0;
    CFNumberRef yes = CFNumberCreate(NULL, kCFNumberIntType, &one);
    CFNumberRef no = CFNumberCreate(NULL, kCFNumberIntType, &zero);
    CFUUIDRef uuid = CFUUIDCreate(NULL);
    CFStringRef token = uuid ? CFUUIDCreateString(NULL, uuid) : NULL;
    CFStringRef uid = token ? CFStringCreateWithFormat(NULL, NULL, CFSTR(PRIVATE_UID "%@"), token) : NULL;
    CFMutableArrayRef parts = CFArrayCreateMutable(NULL, p->n, &kCFTypeArrayCallBacks);
    CFStringRef clock = NULL;
    if (!yes || !no || !uid || !parts) goto done;
    const void *part_keys[] = { CFSTR(kAudioSubDeviceUIDKey), CFSTR(kAudioSubDeviceDriftCompensationKey) };
    for (unsigned i = 0; i < p->n; ++i) {
        if (p->endpoint[i].aggregate) { rc = BM_ERR_UNSUPPORTED; goto done; }
        CFStringRef member = string(p->endpoint[i].object, kAudioDevicePropertyDeviceUID);
        if (!member) { rc = BM_ERR_NOT_FOUND; goto done; }
        if (!i) clock = CFRetain(member);
        const void *values[] = { member, i ? yes : no };
        CFDictionaryRef part = CFDictionaryCreate(NULL, part_keys, values, 2,
                                                   &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CFRelease(member);
        if (!part) goto done;
        CFArrayAppendValue(parts, part);
        CFRelease(part);
    }
    const void *keys[] = { CFSTR(kAudioAggregateDeviceUIDKey), CFSTR(kAudioAggregateDeviceNameKey),
                           CFSTR(kAudioAggregateDeviceIsPrivateKey), CFSTR(kAudioAggregateDeviceSubDeviceListKey),
                           CFSTR(kAudioAggregateDeviceMainSubDeviceKey) };
    const void *values[] = { uid, CFSTR("BreadMix Audio"), yes, parts, clock };
    CFDictionaryRef composition = CFDictionaryCreate(NULL, keys, values, 5,
                                                       &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    if (composition) {
        rc = error(AudioHardwareCreateAggregateDevice(composition, out));
        CFRelease(composition);
    }
done:
    if (clock) CFRelease(clock);
    if (parts) CFRelease(parts);
    if (uid) CFRelease(uid);
    if (token) CFRelease(token);
    if (uuid) CFRelease(uuid);
    if (no) CFRelease(no);
    if (yes) CFRelease(yes);
    return rc;
}

static bool composition_ready(AudioObjectID object, const ca_plan *p)
{
    CFArrayRef order = NULL;
    if (get(object, ADDRESS(kAudioAggregateDevicePropertyFullSubDeviceList, GLOBAL), sizeof order, &order) || !order)
        return false;
    bool ok = CFArrayGetCount(order) == p->n;
    for (unsigned i = 0; ok && i < p->n; ++i) {
        CFStringRef uid = string(p->endpoint[i].object, kAudioDevicePropertyDeviceUID);
        ok = uid && CFEqual(uid, CFArrayGetValueAtIndex(order, i));
        if (uid) CFRelease(uid);
    }
    CFRelease(order);
    if (!ok) return false;
    AudioObjectID active[CA_MAX_ENDPOINTS];
    return !get(object, ADDRESS(kAudioAggregateDevicePropertyActiveSubDeviceList, GLOBAL),
                (UInt32)(p->n * sizeof active[0]), active);
}

static bool enter(hal_io *h)
{
    atomic_fetch_add(&h->entered, 1);
    if (atomic_load(&h->enabled)) return true;
    atomic_fetch_sub(&h->entered, 1);
    return false;
}

static OSStatus notify(AudioObjectID object, UInt32 n, const AudioObjectPropertyAddress a[], void *arg)
{
    (void)object;
    hal_io *h = arg;
    if (enter(h)) {
        unsigned mask = 0;
        for (UInt32 i = 0; i < n; ++i)
            mask |= a[i].mSelector == kAudioDeviceProcessorOverload ? CA_IO_XRUN : CA_IO_CHANGED;
        if (mask) atomic_fetch_or(h->events, mask);
        atomic_fetch_sub(&h->entered, 1);
    }
    return 0;
}

static OSStatus io_proc(AudioObjectID object, const AudioTimeStamp *now,
                        const AudioBufferList *in, const AudioTimeStamp *input_time,
                        AudioBufferList *out, const AudioTimeStamp *output_time, void *arg)
{
    (void)object;
    hal_io *h = arg;
    if (enter(h)) {
        h->fn(h->user, in, out, now, input_time && input_time->mFlags ? input_time : output_time);
        atomic_fetch_sub(&h->entered, 1);
    }
    return 0;
}

static bool watch(hal_io *h, AudioObjectID object, AudioObjectPropertyAddress a)
{
    if (h->n_watch == sizeof h->watch / sizeof h->watch[0] ||
        AudioObjectAddPropertyListener(object, &a, notify, h)) return false;
    h->watch[h->n_watch++] = (hal_watch){object, a};
    return true;
}

static bool gone(OSStatus rc)
{
    return rc == kAudioHardwareBadDeviceError || rc == kAudioHardwareBadObjectError ||
           rc == kAudioHardwareBadStreamError;
}

static bool retire(hal_io *h)
{
    atomic_store(&h->enabled, false);
    if (h->proc) {
        if (h->starting) {
            OSStatus rc = AudioDeviceStop(h->device, h->proc);
            if (!rc || gone(rc) || rc == kAudioHardwareNotRunningError) h->starting = false;
        }
        OSStatus rc = AudioDeviceDestroyIOProcID(h->device, h->proc);
        if (!rc || gone(rc)) h->proc = NULL;
    }
    unsigned remaining = 0;
    for (unsigned i = 0; i < h->n_watch; ++i) {
        const hal_watch *w = &h->watch[i];
        OSStatus rc = AudioObjectRemovePropertyListener(w->object, &w->address, notify, h);
        if (rc && !gone(rc) && rc != kAudioHardwareUnknownPropertyError)
            h->watch[remaining++] = *w;
    }
    h->n_watch = remaining;
    if (h->aggregate && !h->proc && !h->n_watch) {
        OSStatus rc = AudioHardwareDestroyAggregateDevice(h->device);
        if (!rc || gone(rc)) h->aggregate = false;
    }
    while (atomic_load(&h->entered)) bm_sleep_ns(100000ull);
    return !h->proc && !h->n_watch && !h->aggregate;
}

static void close_io(void *ctx, void *arg)
{
    (void)ctx;
    hal_io *h = arg;
    bool done = retire(h);
    pthread_mutex_lock(&retirement_lock);
    if (done) { --reserved; free(h); }
    else { h->next = retirement; retirement = h; }
    pthread_mutex_unlock(&retirement_lock);
}

static bool reserve_handle(void)
{
    pthread_mutex_lock(&retirement_lock);
    for (hal_io **next = &retirement; *next;) {
        hal_io *h = *next;
        if (retire(h)) { *next = h->next; free(h); --reserved; }
        else next = &h->next;
    }
    bool ok = !retirement && reserved < MAX_HAL_HANDLES;
    if (ok) ++reserved;
    pthread_mutex_unlock(&retirement_lock);
    return ok;
}

bool ca_hal_float_format(const AudioStreamBasicDescription *f, uint32_t rate)
{
    UInt32 flags = f->mFormatFlags;
    UInt32 stride = flags & kAudioFormatFlagIsNonInterleaved ? 1 : f->mChannelsPerFrame;
    return f->mChannelsPerFrame && f->mFormatID == kAudioFormatLinearPCM && fabs(f->mSampleRate - rate) < 0.01 &&
           (flags & (kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked)) ==
               (kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked) &&
           (flags & kAudioFormatFlagIsBigEndian) == kAudioFormatFlagsNativeEndian &&
           f->mBitsPerChannel == 32 && stride && stride <= UINT16_MAX &&
           f->mBytesPerFrame == sizeof(bm_sample_t) * stride &&
           f->mFramesPerPacket == 1 && f->mBytesPerPacket == f->mBytesPerFrame;
}

static bool stream_out_used(const ca_plan *p, unsigned lo, unsigned hi)
{
    unsigned base = 0;
    for (unsigned i = 0; i < p->n; ++i) {
        unsigned used_hi = base + p->out_used[i];
        if (p->out_used[i] && lo < used_hi && hi > base) return true;
        base += p->endpoint[i].info.out_channels;
    }
    return false;
}

static bool verify_streams(hal_io *h, AudioObjectPropertyScope scope, unsigned nch,
                           const ca_plan *p)
{
    AudioObjectPropertyAddress streams = ADDRESS(kAudioDevicePropertyStreams, scope);
    if (AudioObjectHasProperty(h->device, &streams)) {
        if (!watch(h, h->device, streams)) return false;
    } else return !nch;
    UInt32 bytes;
    AudioStreamID *ids = array(h->device, streams, &bytes);
    unsigned n = bytes / sizeof *ids;
    if (!ids || bytes % sizeof *ids || n > CA_MAX_BUFFERS || (!n && nch)) { free(ids); return false; }
    unsigned seen = 0;
    AudioHardwareIOProcStreamUsage *usage = NULL;
    UInt32 usage_size = (UInt32)(offsetof(AudioHardwareIOProcStreamUsage, mStreamIsOn) + n * sizeof(UInt32));
    if (scope == OUT && nch) usage = calloc(1, usage_size);
    bool any_off = false;
    bool ok = true;
    for (unsigned i = 0; i < n; ++i) {
        AudioStreamBasicDescription f;
        AudioObjectPropertyAddress a = ADDRESS(kAudioStreamPropertyVirtualFormat, GLOBAL);
        if (!watch(h, ids[i], a) || get(ids[i], a, sizeof f, &f) || !ca_hal_float_format(&f, p->rate) ||
            f.mChannelsPerFrame > nch - seen) { ok = false; break; }
        if (usage) {
            bool on = stream_out_used(p, seen, seen + f.mChannelsPerFrame);
            usage->mStreamIsOn[i] = on;
            if (!on) any_off = true;
        }
        seen += f.mChannelsPerFrame;
    }
    if (usage && any_off && ok && seen == nch) {
        /* IOProcID is declared as a function pointer, but this HAL
         * property stores its opaque pointer representation. */
        _Static_assert(sizeof usage->mIOProc == sizeof h->proc, "HAL IOProc identity");
        memcpy(&usage->mIOProc, &h->proc, sizeof h->proc);
        usage->mNumberStreams = n;
        AudioObjectPropertyAddress a = ADDRESS(kAudioDevicePropertyIOProcStreamUsage, OUT);
        /* Optional per-IOProc optimization: if unsupported, these lanes
         * remain at the HAL-provided zeros and are never sent engine audio. */
        (void)AudioObjectSetPropertyData(h->device, &a, 0, NULL, usage_size, usage);
    }
    free(usage);
    if (ok && seen == nch) {
        unsigned dir = scope == IN ? 0u : 1u;
        h->n_streams[dir] = n;
        memcpy(h->ids[dir], ids, bytes);
    }
    free(ids);
    return ok && seen == nch;
}

static bool valid(void *ctx, void *arg)
{
    (void)ctx;
    const hal_io *h = arg;
    if (nominal(h->device) != h->rate) return false;
    for (unsigned dir = 0; dir < 2; ++dir) {
        AudioObjectPropertyAddress a = ADDRESS(kAudioDevicePropertyStreams, dir ? OUT : IN);
        if (!h->n_streams[dir] && !AudioObjectHasProperty(h->device, &a)) continue;
        UInt32 bytes;
        AudioStreamID *ids = array(h->device, a, &bytes);
        bool ok = ids && bytes == h->n_streams[dir] * sizeof *ids && !memcmp(ids, h->ids[dir], bytes);
        for (unsigned i = 0; ok && i < h->n_streams[dir]; ++i) {
            AudioStreamBasicDescription f;
            ok = !get(ids[i], ADDRESS(kAudioStreamPropertyVirtualFormat, GLOBAL), sizeof f, &f) &&
                 ca_hal_float_format(&f, h->rate);
        }
        free(ids);
        if (!ok) return false;
    }
    return true;
}

static int prepare(void *ctx, const ca_plan *p, ca_io_fn fn, void *user, atomic_uint *events,
                   bool authorize_capture, void **handle)
{
    if (!p->n || p->n > CA_MAX_ENDPOINTS) return BM_ERR_NOT_FOUND;
    if (authorize_capture) {
        int rc = bm_macos_capture_authorize();
        if (rc != BM_OK) return rc;
    }
    hal_io *h = calloc(1, sizeof *h);
    if (!h) return BM_ERR_NOMEM;
    if (!reserve_handle()) { free(h); return BM_ERR_BUSY; }
    h->rate = p->rate;
    h->device = p->endpoint[0].object;
    h->fn = fn;
    h->user = user;
    h->events = events;
    atomic_init(&h->enabled, true);
    atomic_init(&h->entered, 0);
    int rc = BM_OK;
    if (p->n > 1) {
        AudioObjectID object = kAudioObjectUnknown;
        rc = aggregate(p, &object);
        if (rc < 0) goto fail;
        h->device = object;
        h->aggregate = true;
    }
    unsigned in = 0, out = 0;
    for (unsigned i = 0; i < p->n; ++i) {
        in += p->endpoint[i].info.in_channels;
        out += p->endpoint[i].info.out_channels;
    }
    unsigned ni, no;
    for (unsigned tries = 0;; ++tries) {
        if (nominal(h->device) == p->rate &&
            width(h->device, IN, &ni) && width(h->device, OUT, &no) && ni == in && no == out &&
            (!h->aggregate || composition_ready(h->device, p))) break;
        if (!h->aggregate || tries == 39) { rc = BM_ERR_UNSUPPORTED; goto fail; }
        bm_sleep_ns(5000000ull);
    }
    unsigned period = integer(h->device, kAudioDevicePropertyBufferFrameSize, GLOBAL);
    unsigned variable = integer(h->device, kAudioDevicePropertyUsesVariableBufferFrameSizes, GLOBAL);
    if (!period || period > CA_MAX_CALLBACK || variable > CA_MAX_CALLBACK) { rc = BM_ERR_UNSUPPORTED; goto fail; }
    rc = error(AudioDeviceCreateIOProcID(h->device, io_proc, h, &h->proc));
    if (rc < 0) goto fail;
    (void)watch(h, h->device, ADDRESS(kAudioDevicePropertyDeviceIsAlive, GLOBAL));
    (void)watch(h, h->device, ADDRESS(kAudioDeviceProcessorOverload, GLOBAL));
    (void)watch(h, h->device, ADDRESS(kAudioDevicePropertyNominalSampleRate, GLOBAL));
    (void)watch(h, h->device, ADDRESS(kAudioDevicePropertyBufferFrameSize, GLOBAL));
    (void)watch(h, h->device, ADDRESS(kAudioDevicePropertyStreamConfiguration, IN));
    (void)watch(h, h->device, ADDRESS(kAudioDevicePropertyStreamConfiguration, OUT));
    if ((h->aggregate || p->endpoint[0].aggregate) &&
        !watch(h, h->device, ADDRESS(kAudioAggregateDevicePropertyActiveSubDeviceList, GLOBAL))) {
        rc = BM_ERR_UNSUPPORTED;
        goto fail;
    }
    if (!verify_streams(h, IN, in, p) ||
        !verify_streams(h, OUT, out, p) || !valid(ctx, h)) {
        rc = BM_ERR_UNSUPPORTED;
        goto fail;
    }
    *handle = h;
    return BM_OK;
fail:
    close_io(ctx, h);
    return rc;
}

static int start(void *ctx, void *arg)
{
    (void)ctx;
    hal_io *h = arg;
    h->starting = true;
    return error(AudioDeviceStart(h->device, h->proc));
}

const ca_driver ca_hal_driver = { scan, prepare, start, valid, close_io };
