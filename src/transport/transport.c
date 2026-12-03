/*
 * transport.c - the transport's states and transitions (bm_transport.h has
 * the rules; this file is nothing but them) and the session timeline.
 */
#include "breadmix/bm_transport.h"

#include <string.h>

enum { LOC_NONE = 0, LOC_BEGUN = 1, LOC_READY = 2 };

void bm_tp_init(bm_tp *t)
{
    memset(t, 0, sizeof *t);
    t->engine = BM_TRANSPORT_STOPPED;
    t->want = BM_TRANSPORT_STOPPED;
}

static bool recording_somehow(const bm_tp *t)
{
    return t->engine == BM_TRANSPORT_RECORDING || t->in_flight == BM_TP_RECORD ||
           t->want == BM_TRANSPORT_RECORDING;
}

/* The engine plays, or has been told to play, the wanted target. */
static bool playing_the_target(const bm_tp *t)
{
    return t->want == BM_TRANSPORT_PLAYING && t->play_serial == t->serial &&
           (t->engine == BM_TRANSPORT_PLAYING || t->in_flight == BM_TP_PLAY);
}

bool bm_tp_idle(const bm_tp *t)
{
    return t->engine == BM_TRANSPORT_STOPPED && t->in_flight == BM_TP_NOTHING &&
           t->want == BM_TRANSPORT_STOPPED;
}

bool bm_tp_settled(const bm_tp *t)
{
    if (t->in_flight != BM_TP_NOTHING || t->engine != t->want) return false;
    return t->want != BM_TRANSPORT_PLAYING || t->play_serial == t->serial;
}

bool bm_tp_engine_has_position(const bm_tp *t)
{
    return t->engine == BM_TRANSPORT_PLAYING && t->in_flight == BM_TP_NOTHING &&
           t->want == BM_TRANSPORT_PLAYING && t->play_serial == t->serial;
}

bm_transport_state bm_tp_shown(const bm_tp *t)
{
    return recording_somehow(t) ? BM_TRANSPORT_RECORDING : (bm_transport_state)t->want;
}

/* ---- commands ----------------------------------------------------------- */

int bm_tp_record(bm_tp *t)
{
    if (!bm_tp_idle(t)) return BM_ERR_STATE;
    t->want = BM_TRANSPORT_RECORDING;
    return BM_OK;
}

static void set_target(bm_tp *t, uint32_t take, bm_frames_t frame)
{
    t->take = take;
    t->frame = frame;
    t->pos_from_engine = false;
}

int bm_tp_play(bm_tp *t, uint32_t take, bm_frames_t frame)
{
    if (recording_somehow(t)) return BM_ERR_STATE;
    set_target(t, take, frame);
    t->want = BM_TRANSPORT_PLAYING;
    t->serial++;
    return BM_OK;
}

int bm_tp_seek(bm_tp *t, uint32_t take, bm_frames_t frame)
{
    if (recording_somehow(t)) return BM_ERR_STATE;
    set_target(t, take, frame);
    if (t->want == BM_TRANSPORT_PLAYING) t->serial++;
    return BM_OK;
}

int bm_tp_stop(bm_tp *t)
{
    /* Where does the transport stand afterwards?  Where the engine stops,
     * if it is playing what was wanted; else at the target that was never
     * reached. */
    if (playing_the_target(t)) t->pos_from_engine = true;
    t->want = BM_TRANSPORT_STOPPED;
    return BM_OK;
}

/* ---- carrying it out ---------------------------------------------------- */

void bm_tp_next(const bm_tp *t, bm_tp_step *s)
{
    memset(s, 0, sizeof *s);
    s->what = BM_TP_NOTHING;
    if (t->in_flight != BM_TP_NOTHING) return;

    switch (t->engine) {
    case BM_TRANSPORT_RECORDING:
        if (t->want != BM_TRANSPORT_RECORDING) s->what = BM_TP_STOP;
        return;

    case BM_TRANSPORT_PLAYING:
        if (t->want != BM_TRANSPORT_PLAYING || t->play_serial != t->serial) s->what = BM_TP_STOP;
        return;

    default:
        break;
    }

    if (t->want == BM_TRANSPORT_RECORDING) {
        s->what = BM_TP_RECORD;
    } else if (t->want == BM_TRANSPORT_PLAYING) {
        s->take = t->take;
        s->frame = t->frame;
        if (t->locate == LOC_NONE || t->locate_serial != t->serial) {
            s->what = BM_TP_LOCATE;
            s->epoch = t->epoch + 1;
        } else {
            s->what = t->locate == LOC_READY ? BM_TP_PLAY : BM_TP_WAIT;
            s->epoch = t->epoch;
        }
    }
}

void bm_tp_sent(bm_tp *t, const bm_tp_step *s, bool ok)
{
    if (!ok) {
        if (s->what == BM_TP_RECORD) t->want = BM_TRANSPORT_STOPPED;
        return;
    }
    t->in_flight = (uint8_t)s->what;
    if (s->what == BM_TP_PLAY) {
        t->play_serial = t->locate_serial;
        t->play_take = s->take;
        t->locate = LOC_NONE;
    }
}

void bm_tp_located(bm_tp *t, const bm_tp_step *s, int rc)
{
    if (rc != BM_OK) {
        t->want = BM_TRANSPORT_STOPPED;
        t->locate = LOC_NONE;
        return;
    }
    t->epoch = s->epoch;
    t->locate = LOC_BEGUN;
    t->locate_serial = t->serial;
}

void bm_tp_ready(bm_tp *t, bool ready)
{
    if (ready && t->locate == LOC_BEGUN) t->locate = LOC_READY;
}

static void engine_now(bm_tp *t, bm_transport_state state, bm_frames_t take_frame,
                       bool by_itself, bm_tp_result *out)
{
    const bm_transport_state shown = bm_tp_shown(t);
    const uint32_t take = t->take;
    const bm_frames_t frame = t->frame;
    const uint8_t before = t->engine;
    t->engine = (uint8_t)state;

    if (state == BM_TRANSPORT_STOPPED) {
        if (before == BM_TRANSPORT_RECORDING) {
            out->finish_take = true;
            out->take_frames = take_frame;
            if (t->want == BM_TRANSPORT_RECORDING) t->want = BM_TRANSPORT_STOPPED;
        } else if (before == BM_TRANSPORT_PLAYING) {
            if (by_itself && t->want == BM_TRANSPORT_PLAYING && t->play_serial == t->serial) {
                /* The take ended: stopped, and back at its start. */
                t->want = BM_TRANSPORT_STOPPED;
                t->take = t->play_take;
                t->frame = 0;
                out->play_ended = true;
            } else if (t->want == BM_TRANSPORT_STOPPED && t->pos_from_engine) {
                t->take = t->play_take;
                t->frame = by_itself ? 0 : take_frame;
                if (by_itself) out->play_ended = true;
            }
        }
        t->pos_from_engine = false;
    }
    out->changed = shown != bm_tp_shown(t) || take != t->take || frame != t->frame ||
                   before != t->engine;
}

void bm_tp_event(bm_tp *t, bm_transport_state state, bm_frames_t take_frame,
                 bool by_itself, bm_tp_result *out)
{
    memset(out, 0, sizeof *out);
    switch (state) {
    case BM_TRANSPORT_RECORDING:
        if (t->in_flight == BM_TP_RECORD) t->in_flight = BM_TP_NOTHING;
        break;
    case BM_TRANSPORT_PLAYING:
        if (t->in_flight == BM_TP_PLAY) t->in_flight = BM_TP_NOTHING;
        break;
    case BM_TRANSPORT_STOPPED:
        /* Stopped by command: the answer to the STOP.  Stopped by itself:
         * a STOP on its way will find the engine stopped and get no answer. */
        if (t->in_flight == BM_TP_STOP) t->in_flight = BM_TP_NOTHING;
        break;
    default:
        return;
    }
    engine_now(t, state, take_frame, by_itself, out);
}

void bm_tp_resync(bm_tp *t, bm_transport_state state, bm_frames_t take_frame,
                  bm_tp_result *out)
{
    memset(out, 0, sizeof *out);
    const uint8_t was = t->in_flight;
    t->in_flight = BM_TP_NOTHING;
    if (state == BM_TRANSPORT_PLAYING && t->engine != BM_TRANSPORT_PLAYING && was != BM_TP_PLAY) {
        /* Playing something this side never asked for cannot be; if it
         * were, the rules would stop it: it is not the wanted target. */
        t->play_serial = t->serial - 1;
    }
    engine_now(t, state, take_frame, false, out);
}

/* ------------------------------------------------------------------------
 * The session timeline
 * --------------------------------------------------------------------- */

bm_frames_t bm_timeline_length(const bm_take_entry *take, uint32_t rate)
{
    if (take->sample_rate == 0 || take->sample_rate == rate) return take->length;
    /* rounded up: the take needs the room */
    const long double f = (long double)take->length * rate / take->sample_rate;
    bm_frames_t n = (bm_frames_t)f;
    return (long double)n < f ? n + 1 : n;
}

static bm_frames_t wall_frames(int64_t ms, int64_t origin_ms, uint32_t rate)
{
    if (ms <= origin_ms) return 0;
    const uint64_t d = (uint64_t)(ms - origin_ms);
    /* d * rate / 1000 without overflow for any plausible date */
    return d / 1000u * rate + d % 1000u * rate / 1000u;
}

bm_frames_t bm_timeline_layout(const bm_take_entry *takes, int n, uint32_t rate,
                               bm_frames_t *starts)
{
    bm_frames_t end = 0;
    for (int i = 0; i < n; i++) {
        bm_frames_t at = i == 0 ? 0 : wall_frames(takes[i].start_unix_ms, takes[0].start_unix_ms, rate);
        if (at < end) at = end;
        if (starts) starts[i] = at;
        end = at + bm_timeline_length(&takes[i], rate);
    }
    return end;
}

bm_frames_t bm_timeline_next_start(const bm_take_entry *takes, int n, uint32_t rate,
                                   int64_t start_unix_ms)
{
    if (n <= 0) return 0;
    const bm_frames_t end = bm_timeline_layout(takes, n, rate, NULL);
    const bm_frames_t at = wall_frames(start_unix_ms, takes[0].start_unix_ms, rate);
    return at < end ? end : at;
}
