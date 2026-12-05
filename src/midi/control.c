/*
 * control.c - controller mapping and learn (bm_midi.h).
 *
 * Threads.  The parsers belong to the backend's MIDI thread, which is the
 * only one that calls on_input and on_ports_changed.  The mapping table and
 * the learn state are shared with bm_app and guarded by one mutex that is
 * held for a table look-up and never while the sink is called: the sink
 * takes bm_app's locks, and bm_app calls into this file with them held.
 */
#include "breadmix/bm_midi.h"

#include "breadmix/bm_platform.h"
#include "breadmix/bm_util.h"

#include <stdlib.h>
#include <string.h>

/* More than BM_MAX_MIDI_PORTS, so that ports which come and go never push
 * out one that is in the middle of a message. */
#define PARSER_SLOTS (2 * BM_MAX_MIDI_PORTS)

/* Controllers 120..127 are channel mode messages ("all notes off" ...). */
#define FIRST_MODE_MESSAGE 120

typedef struct port_parser {
    char           id[BM_ID_LEN];
    uint64_t       last_used;       /* 0 = free */
    bm_midi_parser parser;
} port_parser;

struct bm_midi_control {
    bm_midi_backend *backend;
    bm_midi_sink     sink;
    bool             started;

    /* MIDI thread only */
    port_parser ports[PARSER_SLOTS];
    uint64_t    tick;

    /* under `lock` */
    bm_mutex       *lock;
    bm_midi_mapping maps[BM_MAX_MIDI_MAPPINGS];
    uint32_t        n_maps;
    bool            learning;
    bm_midi_mapping target;
};

/* ---- values -------------------------------------------------------------- */

float bm_midi_cc_to_value(bm_param param, uint8_t cc)
{
    if (cc > 127) cc = 127;
    switch (param) {
    case BM_PARAM_GAIN:
    case BM_PARAM_SEND:
        return bm_cc_to_db(cc);
    case BM_PARAM_TRIM:
        return cc <= 64 ? (cc - 64.0f) * (24.0f / 64) : (cc - 64.0f) * (24.0f / 63);
    case BM_PARAM_PAN:
        /* 64 is the centre, exactly; both ends are reached. */
        return cc <= 64 ? ((float)cc - 64.0f) / 64.0f : ((float)cc - 64.0f) / 63.0f;
    default:
        return cc >= 64 ? 1.0f : 0.0f;
    }
}

/* ---- the MIDI thread ----------------------------------------------------- */

/* The parser of a port.  A port not seen before gets the slot that is free
 * or was used the longest time ago. */
static bm_midi_parser *parser_for(bm_midi_control *mc, const char *id)
{
    port_parser *oldest = &mc->ports[0];
    mc->tick++;
    for (uint32_t i = 0; i < PARSER_SLOTS; i++) {
        port_parser *p = &mc->ports[i];
        if (p->last_used && strcmp(p->id, id) == 0) {
            p->last_used = mc->tick;
            return &p->parser;
        }
        if (p->last_used < oldest->last_used) oldest = p;
    }
    bm_strlcpy(oldest->id, id, sizeof oldest->id);
    oldest->last_used = mc->tick;
    bm_midi_parser_init(&oldest->parser);
    return &oldest->parser;
}

/* The mapping of a controller: one that names the port wins over one for
 * any port. */
static const bm_midi_mapping *find_mapping(const bm_midi_control *mc, const char *port,
                                           uint8_t channel, uint8_t cc)
{
    const bm_midi_mapping *any = NULL;
    for (uint32_t i = 0; i < mc->n_maps; i++) {
        const bm_midi_mapping *m = &mc->maps[i];
        if (m->cc != cc || m->channel != channel) continue;
        if (m->port[0] == '\0') {
            if (!any) any = m;
        } else if (strcmp(m->port, port) == 0) {
            return m;
        }
    }
    return any;
}

static void control_change(bm_midi_control *mc, const char *port, uint8_t channel, uint8_t cc,
                           uint8_t value)
{
    if (cc >= FIRST_MODE_MESSAGE) return;

    bm_midi_mapping m;
    bool learned = false, set = false;
    bm_mutex_lock(mc->lock);
    if (mc->learning) {
        m = mc->target;
        bm_strlcpy(m.port, port, sizeof m.port);
        m.channel = channel;
        m.cc = cc;
        mc->learning = false;
        learned = true;
    } else {
        const bm_midi_mapping *found = find_mapping(mc, port, channel, cc);
        if (found) {
            m = *found;
            set = true;
        }
    }
    bm_mutex_unlock(mc->lock);

    if (learned) mc->sink.learned(mc->sink.user, &m);
    if (set) mc->sink.set_param(mc->sink.user, &m, bm_midi_cc_to_value((bm_param)m.param, value));
}

static void on_input(void *user, const bm_midi_port_info *port, uint64_t time_ns,
                     const uint8_t *bytes, size_t n)
{
    (void)time_ns;   /* a move takes effect as soon as it is here */
    bm_midi_control *mc = user;
    bm_midi_parser *parser = parser_for(mc, port->id);
    bm_midi_msg msg;
    for (size_t i = 0; i < n; i++)
        if (bm_midi_parser_feed(parser, bytes[i], &msg) && (msg.status & 0xF0) == 0xB0)
            control_change(mc, port->id, msg.status & 0x0F, msg.data1, msg.data2);
}

/* A device that was unplugged in the middle of a message must not find that
 * half message waiting when it returns.  Ports that stay keep their state:
 * one that sends with running status would otherwise be dead until its next
 * status byte. */
static void on_ports_changed(void *user)
{
    bm_midi_control *mc = user;
    bm_midi_port_info *now = calloc(PARSER_SLOTS, sizeof *now);
    int n = now ? mc->backend->vt->enumerate(mc->backend, now, PARSER_SLOTS) : -1;
    if (n > PARSER_SLOTS) n = PARSER_SLOTS;
    for (uint32_t i = 0; n >= 0 && i < PARSER_SLOTS; i++) {
        bool here = false;
        for (int k = 0; k < n && !here; k++) here = strcmp(now[k].id, mc->ports[i].id) == 0;
        if (!here) mc->ports[i].last_used = 0;
    }
    free(now);
    if (mc->sink.ports_changed) mc->sink.ports_changed(mc->sink.user);
}

/* ---- control threads ----------------------------------------------------- */

bm_midi_control *bm_midi_control_create(bm_midi_backend *backend, const bm_midi_sink *sink)
{
    if (!sink || !sink->set_param || !sink->learned) return NULL;
    bm_midi_control *mc = calloc(1, sizeof *mc);
    if (!mc) return NULL;
    mc->lock = bm_mutex_create();
    if (!mc->lock) {
        free(mc);
        return NULL;
    }
    mc->backend = backend;
    mc->sink = *sink;
    return mc;
}

void bm_midi_control_destroy(bm_midi_control *mc)
{
    if (!mc) return;
    bm_midi_control_stop(mc);
    bm_mutex_destroy(mc->lock);
    free(mc);
}

int bm_midi_control_start(bm_midi_control *mc)
{
    if (!mc) return BM_ERR_INVALID;
    if (!mc->backend) return BM_ERR_UNSUPPORTED;
    if (mc->started) return BM_ERR_STATE;
    memset(mc->ports, 0, sizeof mc->ports);
    const bm_midi_config cfg = { on_input, on_ports_changed, mc };
    const int rc = mc->backend->vt->start(mc->backend, &cfg);
    mc->started = rc == BM_OK;
    return rc;
}

int bm_midi_control_stop(bm_midi_control *mc)
{
    if (!mc || !mc->started) return BM_OK;
    mc->started = false;
    return mc->backend->vt->stop(mc->backend);
}

int bm_midi_control_set_mappings(bm_midi_control *mc, const bm_midi_mapping *maps, uint32_t n)
{
    if (!mc || (n && !maps)) return BM_ERR_INVALID;
    if (n > BM_MAX_MIDI_MAPPINGS) return BM_ERR_FULL;
    bm_mutex_lock(mc->lock);
    if (n) memcpy(mc->maps, maps, n * sizeof *maps);
    mc->n_maps = n;
    bm_mutex_unlock(mc->lock);
    return BM_OK;
}

int bm_midi_control_learn(bm_midi_control *mc, const bm_midi_mapping *target)
{
    if (!mc) return BM_ERR_INVALID;
    if (target && !bm_param_applies((bm_strip_kind)target->strip_kind, (bm_param)target->param))
        return BM_ERR_INVALID;
    if (target && !mc->started) return BM_ERR_UNSUPPORTED;   /* nothing could ever arrive */
    bm_mutex_lock(mc->lock);
    mc->learning = target != NULL;
    if (target) {
        mc->target = *target;
        mc->target.port[0] = '\0';
        mc->target.channel = 0;
        mc->target.cc = 0;
    }
    bm_mutex_unlock(mc->lock);
    return BM_OK;
}

bool bm_midi_control_learning(bm_midi_control *mc, bm_midi_mapping *target)
{
    if (!mc) return false;
    bm_mutex_lock(mc->lock);
    const bool on = mc->learning;
    if (on && target) *target = mc->target;
    bm_mutex_unlock(mc->lock);
    return on;
}
