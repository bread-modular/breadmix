/*
 * recorder.c - multi-track recording: the realtime side, the disk thread,
 * the start and the end of a take (bm_recorder.h; docs/ARCHITECTURE.md
 * 11.1; files and their order of creation in docs/SESSION_FORMAT.md).
 *
 * Two threads meet in one lock-free ring:
 *
 *   audio thread   bm_recorder_rt_write: one record per block, written as a
 *                  ring transaction (all or nothing).  No lock, no
 *                  allocation, no system call.  A full ring means the block
 *                  is refused and counted, never that the thread waits.
 *   disk thread    takes records, converts them into one RF64 writer per
 *                  track, and keeps a single number, the next take frame
 *                  it expects.  A record that starts later than that means
 *                  blocks were refused: the difference is written as
 *                  silence to EVERY file first.  That one rule keeps all
 *                  files equal in length and every sample at its take
 *                  frame.
 *
 * Whatever goes wrong on the disk ends in take_abort(): all files are cut
 * to the length they have in common and closed as valid files.
 */
#include "breadmix/bm_recorder.h"

#include "breadmix/bm_platform.h"
#include "breadmix/bm_rf64.h"
#include "breadmix/bm_ring.h"
#include "breadmix/bm_util.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define POLL_MS            20u     /* how often the disk thread looks at the ring */
#define RECORDS_PER_ROUND  256u    /* then it looks at the clock and the stop flag */
#define RESERVE_FIXED      (64ull << 20)
#define RESERVE_SECONDS    10u

/* What precedes the samples of one block in the ring. */
typedef struct rec_hdr {
    uint64_t take_frame;
    uint32_t nframes;
    uint32_t n_chans;
} rec_hdr;

struct bm_recorder {
    bm_recorder_config cfg;        /* with the defaults filled in */
    bm_ring     *ring;
    bm_sample_t *zeros;            /* BM_MAX_BLOCK zeros: a channel without input */
    bm_sample_t *scratch;          /* disk thread: the samples of one record */
    uint64_t     reserve_setting;  /* bm_recorder_set_disk_reserve; 0 = default */

    bm_mutex  *lock;               /* guards stop_req, stop_frames, stop_at_written */
    bm_cond   *cond;
    bm_thread *thread;
    bool        stop_req;
    bool        stop_at_written;   /* end the take where the audio ends */
    bm_frames_t stop_frames;

    /* The take.  Set by bm_recorder_start before the disk thread exists,
     * then touched by the disk thread only, until it has been joined. */
    char            dir[BM_PATH_LEN];
    uint32_t        n_tracks;
    uint32_t        n_chans;
    uint8_t         track_ch[BM_MAX_TRACKS];
    uint32_t        bytes_per_frame;     /* of all files together */
    uint64_t        reserve;
    bm_rf64_writer *w[BM_MAX_TRACKS];
    uint64_t        next_frame;          /* the take frame expected next */
    uint64_t        last_flush_ns;
    uint64_t        last_drain_ns;       /* samples handed to the OS (no sync) */
    uint64_t        bytes_since_check;   /* written since the free space was looked at */
    bool            failed;              /* the take was stopped by an error */
    bool            close_failed;        /* and the files could not be closed properly */

    /* Shared with the audio thread and with bm_recorder_get_stats. */
    atomic_bool          active;
    atomic_bool          accepting;      /* rt_write may use the ring */
    atomic_uint          rt_chans;       /* channels per record of this take */
    atomic_uint_fast64_t st_frames;
    atomic_uint_fast64_t st_dropped_blocks, st_dropped_frames, st_silence_frames;
    atomic_size_t        st_fill_peak;   /* bytes */
    atomic_int           st_error;
    atomic_bool          st_free_known;
    atomic_uint_fast64_t st_free, st_reserve, st_byte_rate, st_bytes_per_frame;
};

/* ------------------------------------------------------------------------
 * Create / destroy
 * --------------------------------------------------------------------- */

bm_recorder *bm_recorder_create(const bm_recorder_config *cfg)
{
    if (!cfg || cfg->sample_rate == 0) return NULL;

    bm_recorder *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->cfg = *cfg;
    if (r->cfg.block_frames == 0) r->cfg.block_frames = BM_DEFAULT_BLOCK_FRAMES;
    if (r->cfg.block_frames > BM_MAX_BLOCK) r->cfg.block_frames = BM_MAX_BLOCK;
    if (r->cfg.max_channels == 0) r->cfg.max_channels = BM_MAX_TRACKS * BM_MAX_TRACK_CHANNELS;
    if (r->cfg.max_channels > BM_MAX_TRACKS * BM_MAX_TRACK_CHANNELS)
        r->cfg.max_channels = BM_MAX_TRACKS * BM_MAX_TRACK_CHANNELS;
    if (r->cfg.ring_ms == 0) r->cfg.ring_ms = 4000;
    if (r->cfg.flush_interval_ms == 0) r->cfg.flush_interval_ms = 2000;

    /* ring_ms of audio at max_channels, in records of one block each; never
     * less than a few of the largest records there can be. */
    const uint64_t record = sizeof(rec_hdr) +
                            (uint64_t)r->cfg.block_frames * r->cfg.max_channels * sizeof(bm_sample_t);
    uint64_t blocks = ((uint64_t)r->cfg.ring_ms * r->cfg.sample_rate / 1000u +
                       r->cfg.block_frames - 1) / r->cfg.block_frames;
    if (blocks < 4) blocks = 4;

    r->ring = bm_ring_create((size_t)(blocks * record));   /* touches its pages */
    r->zeros = calloc(BM_MAX_BLOCK, sizeof *r->zeros);
    r->scratch = malloc((size_t)r->cfg.max_channels * BM_MAX_BLOCK * sizeof *r->scratch);
    r->lock = bm_mutex_create();
    r->cond = bm_cond_create();
    if (!r->ring || !r->zeros || !r->scratch || !r->lock || !r->cond) {
        bm_recorder_destroy(r);
        return NULL;
    }
    /* The pages the two threads will read and write, now and not then. */
    memset(r->scratch, 0, (size_t)r->cfg.max_channels * BM_MAX_BLOCK * sizeof *r->scratch);
    bm_mem_touch(r->scratch, (size_t)r->cfg.max_channels * BM_MAX_BLOCK * sizeof *r->scratch);
    bm_mem_touch(r->zeros, BM_MAX_BLOCK * sizeof *r->zeros);
    bm_mem_touch(r, sizeof *r);
    atomic_init(&r->st_error, BM_OK);
    return r;
}

static int stop_take(bm_recorder *r, bm_frames_t take_frames, bool at_written);

void bm_recorder_destroy(bm_recorder *r)
{
    if (!r) return;
    /* Not how a take should end, but if one is open its files are closed
     * properly, at the audio that arrived. */
    if (atomic_load(&r->active)) stop_take(r, 0, true);
    bm_ring_destroy(r->ring);
    free(r->zeros);
    free(r->scratch);
    bm_cond_destroy(r->cond);
    bm_mutex_destroy(r->lock);
    free(r);
}

/* ------------------------------------------------------------------------
 * The audio thread
 * --------------------------------------------------------------------- */

bool bm_recorder_rt_write(bm_recorder *r, bm_frames_t take_frame, uint32_t nframes,
                          const bm_sample_t *const *chans, uint32_t n_chans)
{
    /* No take, or the take was stopped by an error: nothing is stored, and
     * the caller is told so. */
    if (!atomic_load_explicit(&r->accepting, memory_order_acquire)) return false;
    if (nframes == 0) return true;

    const uint32_t take_chans = atomic_load_explicit(&r->rt_chans, memory_order_relaxed);
    const size_t chan_bytes = (size_t)nframes * sizeof(bm_sample_t);
    bm_ring_tx tx;
    if (nframes > BM_MAX_BLOCK ||
        !bm_ring_wtx_begin(r->ring, &tx, sizeof(rec_hdr) + take_chans * chan_bytes)) {
        atomic_fetch_add_explicit(&r->st_dropped_blocks, 1, memory_order_relaxed);
        atomic_fetch_add_explicit(&r->st_dropped_frames, nframes, memory_order_relaxed);
        return false;
    }

    const rec_hdr h = { take_frame, nframes, take_chans };
    bm_ring_wtx_put(r->ring, &tx, &h, sizeof h);
    for (uint32_t c = 0; c < take_chans; c++) {
        const bm_sample_t *src = (c < n_chans && chans[c]) ? chans[c] : r->zeros;
        bm_ring_wtx_put(r->ring, &tx, src, chan_bytes);
    }
    bm_ring_wtx_commit(r->ring, &tx);

    const size_t used = bm_ring_capacity(r->ring) - bm_ring_write_avail(r->ring);
    if (used > atomic_load_explicit(&r->st_fill_peak, memory_order_relaxed))
        atomic_store_explicit(&r->st_fill_peak, used, memory_order_relaxed);
    return true;
}

/* ------------------------------------------------------------------------
 * The disk thread
 * --------------------------------------------------------------------- */

/*
 * The take ends here, because of `rc`.  All files get the length they have
 * in common.  With `keep_buffers` (the disk still works, we are only
 * running out of room) what the writers hold in memory is written first,
 * so nothing that was received is lost; after a write error it is not
 * tried again.
 */
static void take_abort(bm_recorder *r, int rc, bool keep_buffers)
{
    atomic_store(&r->accepting, false);
    r->failed = true;

    if (keep_buffers)
        for (uint32_t t = 0; t < r->n_tracks; t++)
            if (bm_rf64_drain(r->w[t]) != BM_OK) break;

    uint64_t common = UINT64_MAX;
    for (uint32_t t = 0; t < r->n_tracks; t++) {
        const uint64_t f = bm_rf64_frames_on_disk(r->w[t]);
        if (f < common) common = f;
    }
    if (common == UINT64_MAX) common = 0;

    int close_rc = BM_OK;
    for (uint32_t t = 0; t < r->n_tracks; t++) {
        int e = bm_rf64_close_at(r->w[t], common);
        r->w[t] = NULL;
        if (e != BM_OK && close_rc == BM_OK) close_rc = e;
    }
    if (close_rc != BM_OK) r->close_failed = true;

    r->next_frame = common;
    atomic_store(&r->st_frames, common);
    atomic_store(&r->st_error, rc);
    bm_log(BM_LOG_ERROR, "recorder: take stopped at frame %llu: %s%s%s",
           (unsigned long long)common, bm_strerror(rc),
           close_rc != BM_OK ? "; closing the files failed too: " : "",
           close_rc != BM_OK ? bm_strerror(close_rc) : "");
}

static void fill_silence(bm_recorder *r, uint64_t nframes)
{
    for (uint32_t t = 0; t < r->n_tracks; t++) {
        int rc = bm_rf64_write_silence(r->w[t], nframes);
        if (rc != BM_OK) {
            take_abort(r, rc, false);
            return;
        }
    }
    r->next_frame += nframes;
    r->bytes_since_check += nframes * r->bytes_per_frame;
    atomic_store_explicit(&r->st_frames, r->next_frame, memory_order_relaxed);
}

/* One record, whose samples are in r->scratch.  Frames at or after `limit`
 * are not part of the take. */
static void write_record(bm_recorder *r, const rec_hdr *h, uint64_t limit)
{
    uint64_t frame = h->take_frame;
    uint32_t n = h->nframes, skip = 0;

    if (frame < r->next_frame) {
        /* Never produced by the engine (its counter only grows); if it
         * were, the frames already written stay as they are. */
        const uint64_t behind = r->next_frame - frame;
        if (behind >= n) return;
        skip = (uint32_t)behind;
        frame += behind;
        n -= skip;
    }
    if (frame >= limit) return;
    if (n > limit - frame) n = (uint32_t)(limit - frame);

    if (frame > r->next_frame) {
        /* Blocks were refused in between: silence in every file. */
        const uint64_t gap = frame - r->next_frame;
        fill_silence(r, gap);
        if (r->failed) return;
        atomic_fetch_add_explicit(&r->st_silence_frames, gap, memory_order_relaxed);
    }

    uint32_t ch = 0;
    for (uint32_t t = 0; t < r->n_tracks; t++) {
        const bm_sample_t *ptr[BM_MAX_TRACK_CHANNELS];
        for (uint32_t c = 0; c < r->track_ch[t]; c++)
            ptr[c] = r->scratch + (size_t)(ch + c) * h->nframes + skip;
        int rc = bm_rf64_write(r->w[t], ptr, n);
        if (rc != BM_OK) {
            take_abort(r, rc, false);
            return;
        }
        ch += r->track_ch[t];
    }
    r->next_frame += n;
    r->bytes_since_check += (uint64_t)n * r->bytes_per_frame;
    atomic_store_explicit(&r->st_frames, r->next_frame, memory_order_relaxed);
}

/* Takes up to `max_records` records from the ring.  True if there was one. */
static bool drain_ring(bm_recorder *r, uint64_t limit, uint32_t max_records)
{
    uint32_t count = 0;
    while (!r->failed && count < max_records) {
        rec_hdr h;
        if (!bm_ring_peek(r->ring, &h, sizeof h)) break;
        if (h.n_chans != r->n_chans || h.nframes == 0 || h.nframes > BM_MAX_BLOCK) {
            /* Not a record of this take: the ring cannot be trusted. */
            take_abort(r, BM_ERR, true);
            break;
        }
        const size_t payload = (size_t)h.n_chans * h.nframes * sizeof(bm_sample_t);
        bm_ring_tx tx;
        if (!bm_ring_rtx_begin(r->ring, &tx, sizeof h + payload)) break;
        bm_ring_rtx_get(r->ring, &tx, NULL, sizeof h);
        bm_ring_rtx_get(r->ring, &tx, r->scratch, payload);
        bm_ring_rtx_commit(r->ring, &tx);
        count++;
        write_record(r, &h, limit);
    }
    return count > 0;
}

static void check_space(bm_recorder *r)
{
    r->bytes_since_check = 0;
    uint64_t free_bytes = 0;
    if (bm_fs_free_bytes(r->dir, &free_bytes) != BM_OK) return;   /* no answer: go on */
    atomic_store_explicit(&r->st_free, free_bytes, memory_order_relaxed);
    atomic_store_explicit(&r->st_free_known, true, memory_order_relaxed);

    /* What the writers still hold in memory needs room too. */
    uint64_t pending = 0;
    for (uint32_t t = 0; t < r->n_tracks; t++)
        pending += (bm_rf64_frames(r->w[t]) - bm_rf64_frames_on_disk(r->w[t])) *
                   (r->track_ch[t] * (r->bytes_per_frame / r->n_chans));
    if (free_bytes < r->reserve + pending) {
        bm_log(BM_LOG_WARN, "recorder: %llu MB left on the disk, stopping the take",
               (unsigned long long)(free_bytes >> 20));
        take_abort(r, BM_ERR_NO_SPACE, true);
    }
}

/* Hands what every writer has buffered to the OS (no header, no sync).
 * False, and the take is over, if a write failed. */
static bool drain_writers(bm_recorder *r)
{
    for (uint32_t t = 0; t < r->n_tracks; t++) {
        int rc = bm_rf64_drain(r->w[t]);
        if (rc != BM_OK) {
            take_abort(r, rc, false);
            return false;
        }
    }
    return true;
}

static bool drain_ring(bm_recorder *r, uint64_t limit, uint32_t max_records);

/*
 * Every flush interval: samples to the OS, headers up to date, files
 * synced.  From then on a crash or a power cut cannot take those frames
 * away.
 *
 * The syncs are the slow part, and there is one per file.  Before each of
 * them everything that has arrived meanwhile is taken from the ring and
 * handed to the OS for ALL files.  So the ring is emptied between two
 * syncs (a slow round does not add up to an overflow), and if the process
 * is killed during the round no file is further behind than one sync took:
 * the common length the recovery pass cuts to is the newest one.
 *
 * Four times per interval the samples alone go to the OS.  That costs a
 * write per file and no disk access (the kernel keeps them until the next
 * sync), and it means that a killed process, as opposed to a power cut,
 * loses about a quarter of the interval and not all of it.
 */
static void periodic(bm_recorder *r)
{
    if (r->failed) return;
    const uint64_t now = bm_time_ns();
    const uint64_t interval = (uint64_t)r->cfg.flush_interval_ms * 1000000ull;
    if (now - r->last_flush_ns >= interval) {
        r->last_flush_ns = now;
        r->last_drain_ns = now;
        for (uint32_t t = 0; t < r->n_tracks; t++) {
            if (t > 0) {
                drain_ring(r, UINT64_MAX, 4 * RECORDS_PER_ROUND);
                if (r->failed) return;
            }
            if (!drain_writers(r)) return;
            int rc = bm_rf64_flush(r->w[t]);          /* header + sync */
            if (rc != BM_OK) {
                take_abort(r, rc, false);
                return;
            }
        }
        check_space(r);
        return;
    }
    if (now - r->last_drain_ns >= interval / 4) {
        r->last_drain_ns = now;
        if (!drain_writers(r)) return;
    }
    if (r->bytes_since_check >= r->reserve / 4) {
        /* Faster than real time (tests, soak): the disk could fill up
         * between two flushes. */
        check_space(r);
    }
}

/* The clean end: pad to the length the engine counted and close. */
static void finish_take(bm_recorder *r, uint64_t take_frames)
{
    if (r->next_frame < take_frames) {
        /* The last blocks were refused, so no later record showed the gap. */
        const uint64_t gap = take_frames - r->next_frame;
        fill_silence(r, gap);
        if (r->failed) return;
        atomic_fetch_add(&r->st_silence_frames, gap);
    }

    /* First everything to the OS.  If one file cannot take its last chunk
     * the take ends at the common length like after any other error. */
    for (uint32_t t = 0; t < r->n_tracks; t++) {
        int rc = bm_rf64_drain(r->w[t]);
        if (rc != BM_OK) {
            take_abort(r, rc, false);
            return;
        }
    }

    int close_rc = BM_OK;
    for (uint32_t t = 0; t < r->n_tracks; t++) {
        int e = bm_rf64_close_at(r->w[t], take_frames);   /* cuts, if the engine counted less */
        r->w[t] = NULL;
        if (e != BM_OK && close_rc == BM_OK) close_rc = e;
    }
    r->next_frame = take_frames;
    atomic_store(&r->st_frames, take_frames);
    if (close_rc != BM_OK) {
        r->failed = true;
        r->close_failed = true;
        atomic_store(&r->st_error, close_rc);
        bm_log(BM_LOG_ERROR, "recorder: closing the take's files failed: %s",
               bm_strerror(close_rc));
    }
}

static void disk_thread(void *arg)
{
    bm_recorder *r = arg;
    bool stop = false, at_written = false;
    bm_frames_t stop_frames = 0;

    while (!stop) {
        const bool got = drain_ring(r, UINT64_MAX, RECORDS_PER_ROUND);
        periodic(r);

        bm_mutex_lock(r->lock);
        /* Sleep only when the ring was empty; never signalled by the audio
         * thread, which must not touch a lock. */
        if (!r->stop_req && !got) bm_cond_wait_ms(r->cond, r->lock, POLL_MS);
        stop = r->stop_req;
        stop_frames = r->stop_frames;
        at_written = r->stop_at_written;
        bm_mutex_unlock(r->lock);
    }

    if (r->failed) return;
    /* The engine has stopped: what is in the ring now is all there is. */
    const uint64_t limit = at_written ? UINT64_MAX : stop_frames;
    while (drain_ring(r, limit, RECORDS_PER_ROUND)) {}
    if (r->failed) return;
    finish_take(r, at_written ? r->next_frame : stop_frames);
}

/* ------------------------------------------------------------------------
 * take.json and the marker
 * --------------------------------------------------------------------- */

typedef struct strbuf {
    char  *p;
    size_t len, cap;
    bool   overflow;
} strbuf;

static void sb_put(strbuf *sb, const char *s, size_t n)
{
    if (sb->len + n + 1 > sb->cap) {
        sb->overflow = true;
        return;
    }
    memcpy(sb->p + sb->len, s, n);
    sb->len += n;
    sb->p[sb->len] = '\0';
}

static void sb_str(strbuf *sb, const char *s)
{
    sb_put(sb, s, strlen(s));
}

static void sb_u64(strbuf *sb, uint64_t v)
{
    char tmp[24];
    snprintf(tmp, sizeof tmp, "%llu", (unsigned long long)v);
    sb_str(sb, tmp);
}

/* Length of the well-formed UTF-8 sequence at s (1..4), or 0. */
static size_t utf8_len(const unsigned char *s)
{
    if (s[0] < 0x80) return 1;
    if (s[0] >= 0xC2 && s[0] <= 0xDF) return (s[1] & 0xC0) == 0x80 ? 2 : 0;
    if (s[0] >= 0xE0 && s[0] <= 0xEF) {
        if ((s[1] & 0xC0) != 0x80 || (s[2] & 0xC0) != 0x80) return 0;
        if (s[0] == 0xE0 && s[1] < 0xA0) return 0;           /* overlong */
        if (s[0] == 0xED && s[1] > 0x9F) return 0;           /* surrogates */
        return 3;
    }
    if (s[0] >= 0xF0 && s[0] <= 0xF4) {
        if ((s[1] & 0xC0) != 0x80 || (s[2] & 0xC0) != 0x80 || (s[3] & 0xC0) != 0x80) return 0;
        if (s[0] == 0xF0 && s[1] < 0x90) return 0;
        if (s[0] == 0xF4 && s[1] > 0x8F) return 0;
        return 4;
    }
    return 0;
}

/* A JSON string (RFC 8259): quotes, backslash and control characters
 * escaped, UTF-8 passed through; bytes that are not UTF-8 (a name cut in
 * the middle of a character) become U+FFFD so the file always parses. */
static void sb_json_string(strbuf *sb, const char *s)
{
    sb_put(sb, "\"", 1);
    const unsigned char *u = (const unsigned char *)s;
    while (*u) {
        if (*u == '"') sb_str(sb, "\\\"");
        else if (*u == '\\') sb_str(sb, "\\\\");
        else if (*u == '\n') sb_str(sb, "\\n");
        else if (*u == '\r') sb_str(sb, "\\r");
        else if (*u == '\t') sb_str(sb, "\\t");
        else if (*u < 0x20 || *u == 0x7F) {
            char esc[8];
            snprintf(esc, sizeof esc, "\\u%04x", (unsigned)*u);
            sb_str(sb, esc);
        } else {
            const size_t n = utf8_len(u);
            if (n == 0) {
                sb_str(sb, "\\ufffd");
                u++;
                continue;
            }
            sb_put(sb, (const char *)u, n);
            u += n;
            continue;
        }
        u++;
    }
    sb_put(sb, "\"", 1);
}

static void hex_uuid(char out[33], const uint8_t uuid[16])
{
    static const char digits[] = "0123456789abcdef";
    for (int i = 0; i < 16; i++) {
        out[2 * i] = digits[uuid[i] >> 4];
        out[2 * i + 1] = digits[uuid[i] & 15];
    }
    out[32] = '\0';
}

/* The take's number is the name of its directory ("0004" -> 4); 0 when the
 * name is not a number. */
static uint64_t take_number_of(const char *dir)
{
    size_t end = strlen(dir);
    while (end > 0 && dir[end - 1] == '/') end--;
    size_t start = end;
    while (start > 0 && dir[start - 1] != '/') start--;
    if (start == end) return 0;
    uint64_t v = 0;
    for (size_t i = start; i < end; i++) {
        if (dir[i] < '0' || dir[i] > '9' || v > UINT64_MAX / 10 - 1) return 0;
        v = v * 10 + (uint64_t)(dir[i] - '0');
    }
    return v;
}

static bool track_file_name(char *out, size_t outlen, uint32_t track_id)
{
    int n = snprintf(out, outlen, "track-%04u.wav", (unsigned)track_id);
    return n > 0 && (size_t)n < outlen;
}

static int write_take_json(const bm_take_spec *spec)
{
    strbuf sb = { NULL, 0, 512 + (size_t)spec->n_tracks * (6 * BM_NAME_LEN + 128), false };
    sb.p = malloc(sb.cap);
    if (!sb.p) return BM_ERR_NOMEM;
    sb.p[0] = '\0';

    char uuid[33];
    hex_uuid(uuid, spec->take_uuid);
    sb_str(&sb, "{\n  \"format\": 1,\n  \"app\": \"breadmix " BM_VERSION_STRING "\",\n  \"take\": ");
    sb_u64(&sb, take_number_of(spec->dir));
    sb_str(&sb, ",\n  \"uuid\": \"");
    sb_str(&sb, uuid);
    sb_str(&sb, "\",\n  \"start_ms\": ");
    if (spec->start_unix_ms < 0) sb_str(&sb, "-");
    sb_u64(&sb, spec->start_unix_ms < 0 ? 0ull - (uint64_t)spec->start_unix_ms
                                        : (uint64_t)spec->start_unix_ms);
    sb_str(&sb, ",\n  \"sample_rate\": ");
    sb_u64(&sb, spec->sample_rate);
    sb_str(&sb, ",\n  \"bit_depth\": ");
    sb_u64(&sb, spec->bit_depth);
    sb_str(&sb, ",\n  \"tracks\": [");
    for (uint32_t t = 0; t < spec->n_tracks; t++) {
        char name[BM_NAME_LEN], file[32];
        bm_strlcpy(name, spec->tracks[t].name, sizeof name);   /* certainly terminated */
        track_file_name(file, sizeof file, spec->tracks[t].track_id);
        sb_str(&sb, t ? ",\n    {\"id\": " : "\n    {\"id\": ");
        sb_u64(&sb, spec->tracks[t].track_id);
        sb_str(&sb, ", \"name\": ");
        sb_json_string(&sb, name);
        sb_str(&sb, ", \"channels\": ");
        sb_u64(&sb, spec->tracks[t].channels);
        sb_str(&sb, ", \"file\": \"");
        sb_str(&sb, file);
        sb_str(&sb, "\"}");
    }
    sb_str(&sb, "\n  ]\n}\n");

    int rc = BM_ERR;
    char path[BM_PATH_LEN];
    if (!sb.overflow && bm_path_join(path, sizeof path, spec->dir, "take.json"))
        rc = bm_fs_write_atomic(path, sb.p, sb.len);
    free(sb.p);
    return rc;
}

static int write_marker(const bm_take_spec *spec)
{
    char path[BM_PATH_LEN], uuid[33], text[160];
    if (!bm_path_join(path, sizeof path, spec->dir, "RECORDING")) return BM_ERR_INVALID;
    hex_uuid(uuid, spec->take_uuid);
    int n = snprintf(text, sizeof text, "breadmix recording\nuuid=%s\nstarted_ms=%lld\n", uuid,
                     (long long)spec->start_unix_ms);

    bm_file *f = NULL;
    int rc = bm_file_open(&f, path, BM_FILE_WRITE | BM_FILE_CREATE | BM_FILE_EXCL);
    if (rc != BM_OK) return rc;
    rc = bm_file_write(f, text, (size_t)n);
    if (rc == BM_OK) rc = bm_file_sync(f);
    bm_file_close(f);
    return rc;
}

/* ------------------------------------------------------------------------
 * Disk space
 * --------------------------------------------------------------------- */

uint64_t bm_recorder_default_reserve(uint32_t sample_rate, uint32_t bit_depth, uint32_t channels)
{
    return RESERVE_FIXED +
           (uint64_t)RESERVE_SECONDS * sample_rate * (bit_depth / 8u) * channels;
}

void bm_recorder_set_disk_reserve(bm_recorder *r, uint64_t bytes)
{
    r->reserve_setting = bytes;
}

/* Free bytes on the volume that holds `dir`, or would hold it: the nearest
 * directory above it that exists is asked. */
static int free_bytes_near(const char *dir, uint64_t *out)
{
    char path[BM_PATH_LEN];
    if (!bm_strlcpy(path, dir, sizeof path)) return BM_ERR_INVALID;
    for (;;) {
        int rc = bm_fs_free_bytes(path, out);
        if (rc != BM_ERR_NOT_FOUND) return rc;
        char *slash = strrchr(path, '/');
        if (!slash) return bm_fs_free_bytes(".", out);
        if (slash == path) return bm_fs_free_bytes("/", out);
        *slash = '\0';
    }
}

int bm_recorder_time_left(const char *dir, uint32_t sample_rate, uint32_t bit_depth,
                          uint32_t channels, uint64_t *free_bytes, double *seconds)
{
    if (!dir) return BM_ERR_INVALID;
    uint64_t fb = 0;
    int rc = free_bytes_near(dir, &fb);
    if (rc != BM_OK) return rc;
    if (free_bytes) *free_bytes = fb;
    if (seconds) {
        const uint64_t rate = (uint64_t)sample_rate * (bit_depth / 8u) * channels;
        const uint64_t reserve = bm_recorder_default_reserve(sample_rate, bit_depth, channels);
        *seconds = rate == 0 ? -1.0 : (fb > reserve ? (double)(fb - reserve) / (double)rate : 0.0);
    }
    return BM_OK;
}

/* ------------------------------------------------------------------------
 * Start and stop
 * --------------------------------------------------------------------- */

static bool parent_of(char *out, size_t outlen, const char *dir)
{
    if (!bm_strlcpy(out, dir, outlen)) return false;
    size_t len = strlen(out);
    while (len > 1 && out[len - 1] == '/') out[--len] = '\0';
    char *slash = strrchr(out, '/');
    if (!slash) return bm_strlcpy(out, ".", outlen);
    if (slash == out) out[1] = '\0';
    else *slash = '\0';
    return true;
}

/* A start that failed leaves nothing behind.  Only what this call created
 * is removed: the directory did not exist before it. */
static void undo_start(bm_recorder *r, const bm_take_spec *spec)
{
    static const char *const small[] = { "RECORDING", "take.json", "take.json.tmp" };
    char path[BM_PATH_LEN], name[32];

    for (uint32_t t = 0; t < BM_MAX_TRACKS; t++) {
        if (r->w[t]) bm_rf64_close_at(r->w[t], 0);
        r->w[t] = NULL;
    }
    for (uint32_t t = 0; t < spec->n_tracks; t++)
        if (track_file_name(name, sizeof name, spec->tracks[t].track_id) &&
            bm_path_join(path, sizeof path, spec->dir, name))
            bm_fs_remove(path);
    for (size_t i = 0; i < BM_ARRAY_LEN(small); i++)
        if (bm_path_join(path, sizeof path, spec->dir, small[i])) bm_fs_remove(path);
    bm_fs_remove(spec->dir);
}

static int spec_check(const bm_recorder *r, const bm_take_spec *spec, uint32_t *n_chans)
{
    if (!spec || spec->dir[0] == '\0' || spec->sample_rate == 0) return BM_ERR_INVALID;
    if (spec->bit_depth != 16 && spec->bit_depth != 24) return BM_ERR_INVALID;
    if (spec->n_tracks == 0 || spec->n_tracks > BM_MAX_TRACKS) return BM_ERR_INVALID;
    uint32_t chans = 0;
    for (uint32_t t = 0; t < spec->n_tracks; t++) {
        if (spec->tracks[t].channels < 1 || spec->tracks[t].channels > BM_MAX_TRACK_CHANNELS)
            return BM_ERR_INVALID;
        /* Two tracks with one id would be one file. */
        for (uint32_t u = 0; u < t; u++)
            if (spec->tracks[u].track_id == spec->tracks[t].track_id) return BM_ERR_INVALID;
        chans += spec->tracks[t].channels;
    }
    if (chans > r->cfg.max_channels) return BM_ERR_INVALID;
    *n_chans = chans;
    return BM_OK;
}

int bm_recorder_start(bm_recorder *r, const bm_take_spec *spec)
{
    if (!r) return BM_ERR_INVALID;
    if (atomic_load(&r->active)) return BM_ERR_STATE;

    uint32_t n_chans = 0;
    int rc = spec_check(r, spec, &n_chans);
    if (rc != BM_OK) return rc;

    rc = bm_fs_stat(spec->dir, NULL);
    if (rc == BM_OK) return BM_ERR_EXISTS;        /* never write into an existing take */
    if (rc != BM_ERR_NOT_FOUND) return rc;

    const uint32_t bytes_per_frame = n_chans * (spec->bit_depth / 8u);
    const uint64_t reserve =
        r->reserve_setting ? r->reserve_setting
                           : bm_recorder_default_reserve(spec->sample_rate, spec->bit_depth, n_chans);
    uint64_t free_bytes = 0;
    const bool free_known = free_bytes_near(spec->dir, &free_bytes) == BM_OK;
    if (free_known && free_bytes < reserve) return BM_ERR_NO_SPACE;

    char parent[BM_PATH_LEN], grand[BM_PATH_LEN];
    if (!parent_of(parent, sizeof parent, spec->dir) || !parent_of(grand, sizeof grand, parent))
        return BM_ERR_INVALID;
    const bool parent_was_there = bm_fs_stat(parent, NULL) == BM_OK;

    /* SESSION_FORMAT.md 2: the directory, the marker, take.json, every
     * track file with its header; each synced, then the directories.  The
     * marker comes first so that whatever a crash leaves from here on is
     * known to be unfinished. */
    memset(r->w, 0, sizeof r->w);
    rc = bm_fs_mkdir_p(spec->dir);
    if (rc != BM_OK) return rc;
    rc = write_marker(spec);
    if (rc == BM_OK) rc = write_take_json(spec);
    for (uint32_t t = 0; rc == BM_OK && t < spec->n_tracks; t++) {
        char path[BM_PATH_LEN], name[32];
        if (!track_file_name(name, sizeof name, spec->tracks[t].track_id) ||
            !bm_path_join(path, sizeof path, spec->dir, name)) {
            rc = BM_ERR_INVALID;
            break;
        }
        bm_wav_format fmt = { spec->sample_rate, spec->tracks[t].channels, spec->bit_depth };
        bm_wav_ident ident;
        ident.track_id = spec->tracks[t].track_id;
        memcpy(ident.take_uuid, spec->take_uuid, 16);
        ident.start_unix_ms = spec->start_unix_ms;
        rc = bm_rf64_create(&r->w[t], path, &fmt, &ident);
        if (rc == BM_OK) rc = bm_rf64_flush(r->w[t]);        /* header on the disk */
    }
    if (rc == BM_OK) rc = bm_fs_sync_dir(spec->dir);
    if (rc == BM_OK) rc = bm_fs_sync_dir(parent);
    if (rc == BM_OK && !parent_was_there) rc = bm_fs_sync_dir(grand);
    if (rc != BM_OK) {
        undo_start(r, spec);
        return rc;
    }

    bm_strlcpy(r->dir, spec->dir, sizeof r->dir);
    r->n_tracks = spec->n_tracks;
    r->n_chans = n_chans;
    for (uint32_t t = 0; t < spec->n_tracks; t++) r->track_ch[t] = spec->tracks[t].channels;
    r->bytes_per_frame = bytes_per_frame;
    r->reserve = reserve;
    r->next_frame = 0;
    r->last_flush_ns = bm_time_ns();
    r->last_drain_ns = r->last_flush_ns;
    r->bytes_since_check = 0;
    r->failed = false;
    r->close_failed = false;
    r->stop_req = false;
    r->stop_at_written = false;
    r->stop_frames = 0;

    bm_ring_reset(r->ring);          /* neither end is in use between takes */
    atomic_store(&r->st_frames, 0);
    atomic_store(&r->st_dropped_blocks, 0);
    atomic_store(&r->st_dropped_frames, 0);
    atomic_store(&r->st_silence_frames, 0);
    atomic_store(&r->st_fill_peak, 0);
    atomic_store(&r->st_error, BM_OK);
    atomic_store(&r->st_free, free_bytes);
    atomic_store(&r->st_free_known, free_known);
    atomic_store(&r->st_reserve, reserve);
    atomic_store(&r->st_bytes_per_frame, bytes_per_frame);
    atomic_store(&r->st_byte_rate, (uint64_t)bytes_per_frame * spec->sample_rate);
    atomic_store(&r->rt_chans, n_chans);

    r->thread = bm_thread_create("bm-rec", BM_PRIO_HIGH, disk_thread, r);
    if (!r->thread) {
        undo_start(r, spec);
        return BM_ERR_NOMEM;
    }
    atomic_store(&r->active, true);
    atomic_store(&r->accepting, true);
    return BM_OK;
}

static int stop_take(bm_recorder *r, bm_frames_t take_frames, bool at_written)
{
    atomic_store(&r->accepting, false);

    bm_mutex_lock(r->lock);
    r->stop_req = true;
    r->stop_frames = take_frames;
    r->stop_at_written = at_written;
    bm_cond_signal(r->cond);
    bm_mutex_unlock(r->lock);
    bm_thread_join(r->thread);
    r->thread = NULL;

    int rc = atomic_load(&r->st_error);
    if (!r->close_failed) {
        /* Every file is complete and they are equal in length: the take is
         * finished, also when an error made it shorter than intended.
         * Last of all the marker goes. */
        char path[BM_PATH_LEN];
        int mrc = bm_path_join(path, sizeof path, r->dir, "RECORDING") ? bm_fs_remove(path)
                                                                       : BM_ERR_INVALID;
        if (mrc == BM_OK) mrc = bm_fs_sync_dir(r->dir);
        if (mrc != BM_OK) {
            bm_log(BM_LOG_ERROR, "recorder: removing the RECORDING marker failed: %s",
                   bm_strerror(mrc));
            if (rc == BM_OK) rc = mrc;
        }
    }
    atomic_store(&r->active, false);
    return rc;
}

int bm_recorder_stop(bm_recorder *r, bm_frames_t take_frames)
{
    if (!r) return BM_ERR_INVALID;
    if (!atomic_load(&r->active)) return BM_ERR_STATE;
    return stop_take(r, take_frames, false);
}

typedef struct cancel_names {
    char     name[BM_MAX_TRACKS + 16][64];
    uint32_t n;
} cancel_names;

static bool cancel_collect(void *user, const char *name, bool is_dir)
{
    cancel_names *c = user;
    if (!is_dir && c->n < BM_ARRAY_LEN(c->name) && bm_strlcpy(c->name[c->n], name, sizeof c->name[0]))
        c->n++;
    return true;
}

int bm_recorder_cancel(bm_recorder *r)
{
    if (!r) return BM_ERR_INVALID;
    if (!atomic_load(&r->active)) return BM_ERR_STATE;
    (void)stop_take(r, 0, false);

    /* The names first: a directory is not changed while it is being read. */
    cancel_names *c = calloc(1, sizeof *c);
    if (!c) return BM_ERR_NOMEM;
    char path[BM_PATH_LEN], parent[BM_PATH_LEN];
    bm_fs_list(r->dir, cancel_collect, c);
    for (uint32_t i = 0; i < c->n; i++)
        if (bm_path_join(path, sizeof path, r->dir, c->name[i])) bm_fs_remove(path);
    free(c);
    int rc = bm_fs_remove(r->dir);
    if (rc == BM_OK && parent_of(parent, sizeof parent, r->dir)) rc = bm_fs_sync_dir(parent);
    return rc;
}

void bm_recorder_get_stats(bm_recorder *r, bm_recorder_stats *out)
{
    memset(out, 0, sizeof *out);
    out->seconds_left = -1.0;
    if (!r) return;

    const size_t cap = bm_ring_capacity(r->ring);
    out->active = atomic_load(&r->active);
    /* The error first: the disk thread stores the final length and then
     * the error, so an error that is seen comes with the length that
     * belongs to it. */
    out->error = atomic_load(&r->st_error);
    out->frames_written = atomic_load(&r->st_frames);
    out->bytes_written = out->frames_written * atomic_load(&r->st_bytes_per_frame);
    out->dropped_blocks = atomic_load(&r->st_dropped_blocks);
    out->dropped_frames = atomic_load(&r->st_dropped_frames);
    out->silence_frames = atomic_load(&r->st_silence_frames);
    out->ring_fill = (float)bm_ring_read_avail(r->ring) / (float)cap;
    out->ring_fill_peak = (float)atomic_load(&r->st_fill_peak) / (float)cap;

    if (out->active && atomic_load(&r->st_free_known)) {
        const uint64_t free_bytes = atomic_load(&r->st_free);
        const uint64_t reserve = atomic_load(&r->st_reserve);
        const uint64_t rate = atomic_load(&r->st_byte_rate);
        out->disk_known = true;
        out->disk_free_bytes = free_bytes;
        if (rate > 0)
            out->seconds_left = free_bytes > reserve ? (double)(free_bytes - reserve) / (double)rate
                                                     : 0.0;
    }
}
