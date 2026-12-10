/*
 * bm_types.h - common types, limits, ids and conversions.
 *
 * SHARED, FROZEN (phase 1).  Every module includes this.  Change it only
 * through the interface-change rule in docs/ARCHITECTURE.md.
 *
 * Portable C11: no OS headers.
 */
#ifndef BREADMIX_BM_TYPES_H
#define BREADMIX_BM_TYPES_H

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BM_VERSION_STRING "0.1.0-phase1"

/* ------------------------------------------------------------------------
 * Samples and the sample clock
 * --------------------------------------------------------------------- */

/*
 * Inside the engine every sample is a 32-bit float, full scale +-1.0, and
 * every buffer is planar: one array of `nframes` samples per channel.
 */
typedef float bm_sample_t;

/*
 * The sample clock: a count of frames, 64 bits wide, never wraps (2^64
 * frames at 192 kHz is three million years).  Two timelines use this type:
 *
 *   engine frames  frames processed since the audio stream started
 *                  (bm_audio_block.frame);
 *   take frames    frames since the start of a take (0 = first recorded
 *                  frame).  Recorded audio and automation events carry take
 *                  frames, which is why they cannot drift apart.
 */
typedef uint64_t bm_frames_t;

/* In a control message: "apply at the start of the next block". */
#define BM_FRAME_NOW UINT64_MAX

/* ------------------------------------------------------------------------
 * Limits (compile-time capacities; the RT thread never allocates)
 * --------------------------------------------------------------------- */

#define BM_MAX_TRACKS          64   /* track strips */
#define BM_MAX_BUSES            8   /* bus strips; send k of a track feeds bus k */
#define BM_DEFAULT_BUSES        2   /* = default number of sends per track */
#define BM_MAX_TRACK_CHANNELS   2   /* a track is mono or stereo */
#define BM_MAX_DEVICES          8   /* clock master + 7 more input cards */
#define BM_MAX_INPUTS         128   /* input channels over all devices */
#define BM_MAX_OUTPUTS         64   /* output channels of the master device */
#define BM_MAX_BLOCK         4096   /* frames per block, upper bound */
#define BM_STRIP_OUTPUTS        4   /* outputs a bus, a group or the master can have */
#define BM_INLINE_INSERTS       4   /* original session/protocol slots */
#define BM_MAX_INSERTS         32   /* addressable positions per strip */
#define BM_EXTRA_INSERTS      128   /* occupied overflow slots across the session */
#define BM_INSERT_CAPACITY ((BM_MAX_TRACKS + BM_MAX_BUSES + 1u) * BM_INLINE_INSERTS + BM_EXTRA_INSERTS)
#define BM_MAX_MIDI_PORTS      16
#define BM_MAX_MIDI_MAPPINGS  256
#define BM_MAX_RATES            8   /* sample rates listed per device */

#define BM_NAME_LEN            48   /* names, including the 0 terminator */
#define BM_ID_LEN              64   /* device / port ids */
#define BM_PATH_LEN          1024

#define BM_DEFAULT_SAMPLE_RATE 48000u
#define BM_DEFAULT_BIT_DEPTH      24u   /* 16 or 24 (PCM); see SESSION_FORMAT */
#define BM_DEFAULT_BLOCK_FRAMES  256u
#define BM_DEFAULT_PORT         8686u   /* HTTP + WebSocket on 127.0.0.1 */

#define BM_NO_INPUT 0xFFFFu             /* "no input channel" in routing */

/* ------------------------------------------------------------------------
 * Errors: functions return BM_OK (0) or a negative bm_err
 * --------------------------------------------------------------------- */

typedef enum bm_err {
    BM_OK                  =  0,
    BM_ERR                 = -1,   /* unspecified failure */
    BM_ERR_INVALID         = -2,   /* bad argument */
    BM_ERR_NOMEM           = -3,
    BM_ERR_IO              = -4,
    BM_ERR_BUSY            = -5,   /* device or resource in use */
    BM_ERR_NOT_FOUND       = -6,
    BM_ERR_EXISTS          = -7,
    BM_ERR_NO_SPACE        = -8,   /* disk full */
    BM_ERR_ACCESS          = -9,   /* permission denied */
    BM_ERR_WOULD_BLOCK     = -10,  /* non-blocking call has nothing to do */
    BM_ERR_CLOSED          = -11,  /* peer closed the connection */
    BM_ERR_TIMEOUT         = -12,
    BM_ERR_FULL            = -13,  /* queue, table or ring is full */
    BM_ERR_STATE           = -14,  /* not allowed in the current state */
    BM_ERR_UNSUPPORTED     = -15,  /* not available on this OS / device */
    BM_ERR_NOT_IMPLEMENTED = -16,  /* stub: a later phase fills this in */
    BM_ERR_FORMAT          = -17,  /* malformed file or message */
    BM_ERR_STALE_TARGET    = -18   /* the object addressed by an edit changed */
} bm_err;

/* A short constant English text for an error code ("ok" for BM_OK). */
const char *bm_strerror(int err);

/*
 * The machine-readable code of an error, as the protocol sends it in
 * {"op":"error","code":...} (docs/PROTOCOL.md, section 3): "invalid",
 * "not_found", "exists", "state", "busy", "access", "unsupported",
 * "no_space", "io", "full", "format", "not_implemented", and "internal"
 * for everything else (BM_ERR, NOMEM, WOULD_BLOCK, CLOSED, TIMEOUT, unknown
 * numbers).  "ok" for BM_OK.  The protocol's "bad_request" and
 * "unknown_op" are not a bm_err; they are the server's own.
 */
const char *bm_err_code(int err);

/* ------------------------------------------------------------------------
 * Mixer addressing
 * --------------------------------------------------------------------- */

/*
 * A strip is a track, a bus or the master.  The RT side addresses strips by
 * (kind, slot): the slot is an index into a fixed table, 0..BM_MAX_TRACKS-1
 * for tracks, 0..BM_MAX_BUSES-1 for buses, always 0 for the master.  The
 * control side and the protocol address them by a stable numeric id (see
 * bm_model.h); only bm_app translates.
 */
typedef enum bm_strip_kind {
    BM_STRIP_TRACK  = 0,
    BM_STRIP_BUS    = 1,
    BM_STRIP_MASTER = 2
} bm_strip_kind;

/*
 * Strip parameters.  The numbers are stored in automation logs
 * (docs/SESSION_FORMAT.md): never renumber, only append.
 */
typedef enum bm_param {
    BM_PARAM_GAIN      = 0,  /* fader, dB (float); track, bus, master      */
    BM_PARAM_PAN       = 1,  /* -1 left .. +1 right; track (balance if     */
                             /* stereo), bus (balance)                     */
    BM_PARAM_MUTE      = 2,  /* 0 / 1; track, bus, master                  */
    BM_PARAM_SOLO      = 3,  /* 0 / 1; track, bus                          */
    BM_PARAM_SEND      = 4,  /* send level, dB; track; index = bus slot    */
    BM_PARAM_SEND_PRE  = 5,  /* 0 post-fader (default) / 1 pre-fader;      */
                             /* track; index = bus slot                    */
    BM_PARAM_TO_MASTER = 6,  /* 0 / 1: the track's own output feeds the    */
                             /* master (default 1); track                  */
    BM_PARAM_SOURCE    = 7,  /* bm_source; track                           */
    BM_PARAM_REC_ARM   = 8,  /* 0 / 1: recorded by the next take; track    */
    BM_PARAM_TRIM      = 9,  /* track input trim, dB; session, not automation */
    BM_PARAM_COUNT_
} bm_param;

/* What a track listens to. */
typedef enum bm_source {
    BM_SOURCE_LIVE = 0,      /* the sound card input */
    BM_SOURCE_TAKE = 1       /* the recorded take (silence while stopped) */
} bm_source;

/* Who caused a parameter change. */
typedef enum bm_origin {
    BM_ORIGIN_INTERNAL   = 0,  /* engine sync, session load */
    BM_ORIGIN_UI         = 1,
    BM_ORIGIN_MIDI       = 2,
    BM_ORIGIN_AUTOMATION = 3   /* replayed from a take */
} bm_origin;

typedef enum bm_transport_state {
    BM_TRANSPORT_STOPPED   = 0,
    BM_TRANSPORT_RECORDING = 1,
    BM_TRANSPORT_PLAYING   = 2
} bm_transport_state;

/* True for the parameters that are written to the automation log. */
static inline bool bm_param_is_automatable(bm_param p)
{
    return p == BM_PARAM_GAIN || p == BM_PARAM_PAN || p == BM_PARAM_MUTE ||
           p == BM_PARAM_SOLO || p == BM_PARAM_SEND;
}

/* ------------------------------------------------------------------------
 * Levels
 *
 * Faders and sends are stored and transmitted in dB.  BM_GAIN_MIN_DB is the
 * bottom of the fader and means "off": the gain is exactly 0, the UI shows
 * "-inf".  The fader taper below is the one the UI draws and the one MIDI
 * controllers go through, so a controller at 2/3 of its travel and a fader
 * drawn at 2/3 of its height mean the same level.
 * --------------------------------------------------------------------- */

#define BM_GAIN_MIN_DB  (-60.0f)   /* off */
#define BM_GAIN_MAX_DB  (12.0f)
#define BM_FADER_TAPER  2.0f       /* position = ((dB - min) / (max - min))^2 */

static inline float bm_clampf(float v, float lo, float hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

/* dB to linear gain; BM_GAIN_MIN_DB and below give exactly 0. */
static inline float bm_db_to_gain(float db)
{
    return db <= BM_GAIN_MIN_DB ? 0.0f : powf(10.0f, db * 0.05f);
}

/* Linear gain (or peak) to dB, floored at `floor_db`. */
static inline float bm_gain_to_db(float gain, float floor_db)
{
    if (!(gain > 0.0f)) return floor_db;
    float db = 20.0f * log10f(gain);
    return db < floor_db ? floor_db : db;
}

/* Fader position 0..1 to dB (0 -> BM_GAIN_MIN_DB, 1 -> BM_GAIN_MAX_DB). */
static inline float bm_fader_pos_to_db(float pos)
{
    pos = bm_clampf(pos, 0.0f, 1.0f);
    return BM_GAIN_MIN_DB + (BM_GAIN_MAX_DB - BM_GAIN_MIN_DB) * sqrtf(pos);
}

/* dB to fader position 0..1 (inverse of bm_fader_pos_to_db). */
static inline float bm_fader_db_to_pos(float db)
{
    float n = (bm_clampf(db, BM_GAIN_MIN_DB, BM_GAIN_MAX_DB) - BM_GAIN_MIN_DB) /
              (BM_GAIN_MAX_DB - BM_GAIN_MIN_DB);
    return n * n;
}

/* A 7-bit MIDI controller value to dB, and back (for the .mid export). */
static inline float bm_cc_to_db(uint8_t cc)
{
    return bm_fader_pos_to_db((float)(cc > 127 ? 127 : cc) / 127.0f);
}

static inline uint8_t bm_db_to_cc(float db)
{
    return (uint8_t)lrintf(bm_fader_db_to_pos(db) * 127.0f);
}

/* ------------------------------------------------------------------------
 * PCM conversion
 *
 * One scale for every integer format, so that 24-bit samples from a card go
 * through float, to disk and back without changing a bit:
 * a float holds every 24-bit integer exactly and 2^23 is a power of two.
 * --------------------------------------------------------------------- */

#define BM_S24_SCALE 8388608.0f   /* 2^23 */
#define BM_S16_SCALE 32768.0f     /* 2^15 */

static inline bm_sample_t bm_s24_to_float(int32_t s)
{
    return (bm_sample_t)s / BM_S24_SCALE;
}

static inline int32_t bm_float_to_s24(bm_sample_t f)
{
    float v = f * BM_S24_SCALE;
    if (!(v > -8388608.0f)) return -8388608;   /* also catches NaN */
    if (v > 8388607.0f) return 8388607;
    return (int32_t)lrintf(v);
}

static inline bm_sample_t bm_s16_to_float(int16_t s)
{
    return (bm_sample_t)s / BM_S16_SCALE;
}

static inline int16_t bm_float_to_s16(bm_sample_t f)
{
    float v = f * BM_S16_SCALE;
    if (!(v > -32768.0f)) return -32768;
    if (v > 32767.0f) return 32767;
    return (int16_t)lrintf(v);
}

/* ------------------------------------------------------------------------
 * Small helpers
 * --------------------------------------------------------------------- */

#if defined(__GNUC__) || defined(__clang__)
#define BM_PRINTF(fmt_idx, arg_idx) __attribute__((format(printf, fmt_idx, arg_idx)))
#else
#define BM_PRINTF(fmt_idx, arg_idx)
#endif

#define BM_ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))

#ifdef __cplusplus
}
#endif

#endif /* BREADMIX_BM_TYPES_H */
