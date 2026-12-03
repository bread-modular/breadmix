/*
 * midifile.c - automation.mid, a Standard MIDI File made from the log
 * (docs/SESSION_FORMAT.md, section 7).
 *
 * The log is one sequence in time, the file has one chunk per strip, and an
 * eight hour take can have gigabytes of log.  So the log is read twice: the
 * first pass only counts how long each chunk will be, which gives every
 * chunk its place in the file, the second writes all of them side by side
 * through one small buffer each.  Both passes run the same code, so the
 * lengths cannot disagree.
 */
#include "autolog_format.h"

#include "breadmix/bm_platform.h"
#include "breadmix/bm_util.h"

#include <stdio.h>
#include <stdlib.h>

#define MID_NAME        "automation.mid"
#define TICKS_PER_BEAT  960u
#define TICKS_PER_SEC   (2u * TICKS_PER_BEAT)        /* 120 beats per minute */
#define STRIP_BUF       4096u
#define MAX_DELTA       0x0FFFFFFFu                  /* the largest number of 4 x 7 bits */

/* More than a session can have: a log may also name strips deleted since. */
#define MAX_STRIPS      1024u
#define CONTROLLERS     (4u + BM_MAX_BUSES)

typedef struct strip {
    uint8_t  kind;
    uint32_t id;
    uint64_t tick;                    /* of the last event written */
    int16_t  last[CONTROLLERS];       /* last value of each controller, -1 = none */
    uint64_t size;                    /* bytes of the chunk's body so far */
    uint64_t counted;                 /* what the first pass made of it */
    uint64_t offset;                  /* where the next buffer goes in the file */
    uint8_t *buf;
    uint32_t n_buf;
} strip;

typedef struct export_job {
    const bm_model *model;
    bm_file        *f;                /* NULL in the counting pass */
    int             rc;
    strip          *strips;
    uint32_t        n;
    uint32_t        rate;
} export_job;

/* ---- bytes ----------------------------------------------------------------- */

static void flush(export_job *j, strip *s)
{
    if (!j->f || s->n_buf == 0) return;
    if (j->rc == BM_OK) j->rc = bm_file_pwrite(j->f, s->buf, s->n_buf, s->offset);
    s->offset += s->n_buf;
    s->n_buf = 0;
}

static void put(export_job *j, strip *s, const void *data, size_t n)
{
    s->size += n;
    if (!j->f) return;
    if (s->n_buf + n > STRIP_BUF) flush(j, s);
    memcpy(s->buf + s->n_buf, data, n);        /* n is small: names are < BM_NAME_LEN */
    s->n_buf += (uint32_t)n;
}

static size_t vlq(uint8_t out[4], uint32_t v)
{
    size_t n = 0;
    for (int shift = 21; shift > 0; shift -= 7)
        if (n || (v >> shift) != 0) out[n++] = (uint8_t)(0x80 | ((v >> shift) & 0x7F));
    out[n++] = (uint8_t)(v & 0x7F);
    return n;
}

static void put_meta(export_job *j, strip *s, uint8_t type, const char *text)
{
    const size_t len = strlen(text);
    const uint8_t head[] = { 0, 0xFF, type, (uint8_t)len };   /* delta 0; len < 128 */
    put(j, s, head, sizeof head);
    put(j, s, text, len);
}

static void put_controller(export_job *j, strip *s, uint64_t tick, uint8_t cc, uint8_t value)
{
    uint64_t delta = tick > s->tick ? tick - s->tick : 0;
    s->tick += delta;
    while (delta > MAX_DELTA) {                 /* 38 hours without a move */
        static const uint8_t wait[] = { 0xFF, 0xFF, 0xFF, 0x7F, 0xFF, 0x01, 0x00 };
        put(j, s, wait, sizeof wait);           /* an empty text event */
        delta -= MAX_DELTA;
    }
    uint8_t ev[8];
    size_t n = vlq(ev, (uint32_t)delta);
    ev[n++] = 0xB0;
    ev[n++] = cc;
    ev[n++] = value;
    put(j, s, ev, n);
}

/* ---- events ---------------------------------------------------------------- */

static strip *strip_of(export_job *j, const bm_auto_event *e)
{
    for (uint32_t i = 0; i < j->n; i++)
        if (j->strips[i].id == e->strip_id && j->strips[i].kind == e->strip_kind)
            return &j->strips[i];
    return NULL;
}

/* Which controller, and its place in strip.last; false = not exported. */
static bool controller_of(const export_job *j, const bm_auto_event *e, uint8_t *cc, uint32_t *at)
{
    static const uint8_t fixed[4] = { 7, 10, 12, 13 };    /* gain, pan, mute, solo */
    if (e->param < 4) {
        *at = e->param;
        *cc = fixed[e->param];
        return true;
    }
    if (e->param != BM_PARAM_SEND) return false;
    const int bus = bm_model_find_bus(j->model, e->bus_id);
    if (bus < 0 || bus >= BM_MAX_BUSES) return false;
    *at = 4u + (uint32_t)bus;
    *cc = (uint8_t)(20 + bus);
    return true;
}

static uint8_t value_of(const bm_auto_event *e)
{
    switch (e->param) {
    case BM_PARAM_GAIN:
    case BM_PARAM_SEND: return bm_db_to_cc(e->value);
    case BM_PARAM_PAN:  return (uint8_t)lrintf((bm_clampf(e->value, -1.0f, 1.0f) + 1.0f) * 63.5f);
    default:            return e->value >= 0.5f ? 127 : 0;
    }
}

static int pass(export_job *j, bm_autolog *log)
{
    for (uint32_t i = 0; i < j->n; i++) {
        strip *s = &j->strips[i];
        s->tick = s->size = 0;
        for (uint32_t k = 0; k < CONTROLLERS; k++) s->last[k] = -1;
    }

    /* Names first. */
    for (uint32_t i = 0; i < j->n; i++) {
        strip *s = &j->strips[i];
        char name[BM_NAME_LEN];
        int at = s->kind == BM_STRIP_TRACK ? bm_model_find_track(j->model, s->id)
                 : s->kind == BM_STRIP_BUS ? bm_model_find_bus(j->model, s->id) : -1;
        if (s->kind == BM_STRIP_MASTER) snprintf(name, sizeof name, "Master");
        else if (at < 0)
            snprintf(name, sizeof name, "%s %u", s->kind == BM_STRIP_BUS ? "bus" : "track",
                     (unsigned)s->id);
        else
            bm_strlcpy(name, s->kind == BM_STRIP_BUS ? j->model->buses[at].name
                                                     : j->model->tracks[at].name, sizeof name);
        put_meta(j, s, 0x03, name);
    }

    bmal_rewind(log);
    bm_auto_event e;
    strip *s = NULL;
    int rc = BM_OK;
    while (j->rc == BM_OK && (rc = bmal_next_record(log, &e)) == BM_OK) {
        if ((e.flags & BM_AUTO_KEYFRAME) && e.frame != 0) continue;
        uint8_t cc;
        uint32_t at;
        if (!s || s->id != e.strip_id || s->kind != e.strip_kind) s = strip_of(j, &e);
        if (!s || !controller_of(j, &e, &cc, &at)) continue;
        const uint8_t v = value_of(&e);
        if (s->last[at] == v) continue;
        s->last[at] = v;
        /* round(frame * 1920 / rate), without overflow at any length */
        const uint64_t tick = e.frame / j->rate * TICKS_PER_SEC +
                              (e.frame % j->rate * TICKS_PER_SEC + j->rate / 2) / j->rate;
        put_controller(j, s, tick, cc, v);
    }
    if (j->rc == BM_OK && rc != BM_ERR_NOT_FOUND) j->rc = rc;   /* not the end: unreadable */
    static const uint8_t end[] = { 0, 0xFF, 0x2F, 0 };
    for (uint32_t i = 0; i < j->n; i++) {
        strip *x = &j->strips[i];
        put(j, x, end, sizeof end);
        flush(j, x);
        if (!j->f) x->counted = x->size;
        else if (j->rc == BM_OK && x->size != x->counted) j->rc = BM_ERR_IO;
    }
    return j->rc;
}

/* ---- the strips the log names ---------------------------------------------- */

/* Display order: the model's tracks, deleted tracks by id, then the buses the
 * same way, the master last. */
static uint64_t order_key(const bm_model *m, const strip *s)
{
    const int at = s->kind == BM_STRIP_TRACK ? bm_model_find_track(m, s->id)
                   : s->kind == BM_STRIP_BUS ? bm_model_find_bus(m, s->id) : 0;
    return (uint64_t)s->kind << 40 | (at >= 0 ? (uint64_t)at : (1ull << 32) + s->id);
}

static int collect(export_job *j, bm_autolog *log)
{
    bm_auto_event e;
    strip *s = NULL;
    bmal_rewind(log);
    int rc;
    while ((rc = bmal_next_record(log, &e)) == BM_OK) {
        uint8_t cc;
        uint32_t at;
        if (e.strip_kind > BM_STRIP_MASTER || !controller_of(j, &e, &cc, &at)) continue;
        if (s && s->id == e.strip_id && s->kind == e.strip_kind) continue;
        s = strip_of(j, &e);
        if (s) continue;
        if (j->n == MAX_STRIPS) return BM_ERR_FULL;
        strip *more = realloc(j->strips, (j->n + 1) * sizeof *more);
        if (!more) return BM_ERR_NOMEM;
        j->strips = more;
        s = &j->strips[j->n++];
        memset(s, 0, sizeof *s);
        s->kind = e.strip_kind;
        s->id = e.strip_id;
    }
    if (rc != BM_ERR_NOT_FOUND) return rc;
    /* Insertion sort: there are a handful, mostly in order already. */
    for (uint32_t i = 1; i < j->n; i++) {
        const strip x = j->strips[i];
        uint32_t k = i;
        for (; k > 0 && order_key(j->model, &j->strips[k - 1]) > order_key(j->model, &x); k--)
            j->strips[k] = j->strips[k - 1];
        j->strips[k] = x;
    }
    return BM_OK;
}

/* ---- the file -------------------------------------------------------------- */

static void be32(uint8_t *p, uint32_t v)
{
    for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (24 - 8 * i));
}

static int write_file(export_job *j, bm_autolog *log, const char *path, uint32_t take_number)
{
    /* The head, and track 0: tempo, time signature, which take this is. */
    char text[48];
    snprintf(text, sizeof text, "BreadMix take %u", (unsigned)take_number);
    const uint32_t len = (uint32_t)strlen(text);
    uint8_t h[128] = { 'M', 'T', 'h', 'd', 0, 0, 0, 6, 0, 1 };
    h[10] = (uint8_t)((j->n + 1) >> 8);
    h[11] = (uint8_t)(j->n + 1);
    h[12] = (uint8_t)(TICKS_PER_BEAT >> 8);
    h[13] = (uint8_t)(TICKS_PER_BEAT & 0xFF);
    static const uint8_t timing[] = { 0, 0xFF, 0x51, 3, 0x07, 0xA1, 0x20,        /* 500000 us */
                                      0, 0xFF, 0x58, 4, 4, 2, 24, 8 };           /* 4/4 */
    uint32_t n = 14;
    memcpy(h + n, "MTrk", 4);
    be32(h + n + 4, (uint32_t)sizeof timing + 4 + len + 4);
    n += 8;
    memcpy(h + n, timing, sizeof timing);
    n += (uint32_t)sizeof timing;
    const uint8_t meta[] = { 0, 0xFF, 0x01, (uint8_t)len };
    memcpy(h + n, meta, sizeof meta);
    memcpy(h + n + 4, text, len);
    n += 4 + len;
    const uint8_t end[] = { 0, 0xFF, 0x2F, 0 };
    memcpy(h + n, end, sizeof end);
    n += 4;

    int rc = bm_file_open(&j->f, path, BM_FILE_WRITE | BM_FILE_CREATE | BM_FILE_TRUNC);
    if (rc != BM_OK) return rc;
    rc = bm_file_pwrite(j->f, h, n, 0);

    /* Every chunk gets its place. */
    uint64_t at = n;
    for (uint32_t i = 0; i < j->n && rc == BM_OK; i++) {
        strip *s = &j->strips[i];
        if (s->size > UINT32_MAX) rc = BM_ERR_FULL;   /* 4 GiB of moves on one strip */
        uint8_t ch[8] = { 'M', 'T', 'r', 'k' };
        be32(ch + 4, (uint32_t)s->size);
        if (rc == BM_OK) rc = bm_file_pwrite(j->f, ch, sizeof ch, at);
        s->offset = at + 8;
        at += 8 + s->size;
        s->buf = malloc(STRIP_BUF);
        if (!s->buf) rc = BM_ERR_NOMEM;
    }
    if (rc == BM_OK) rc = pass(j, log);
    if (rc == BM_OK) rc = bm_file_sync(j->f);
    bm_file_close(j->f);
    j->f = NULL;
    return rc;
}

int bm_automation_export_mid(const char *take_dir, uint32_t sample_rate, const bm_model *model,
                             uint32_t take_number)
{
    char path[BM_PATH_LEN], tmp[BM_PATH_LEN];
    if (!take_dir || !model || !bm_path_join(path, sizeof path, take_dir, MID_NAME) ||
        !bm_path_join(tmp, sizeof tmp, take_dir, MID_NAME ".tmp"))
        return BM_ERR_INVALID;

    bm_autolog *log;
    int rc = bm_autolog_open(&log, take_dir);
    if (rc != BM_OK) return rc;
    export_job j;
    memset(&j, 0, sizeof j);
    j.model = model;
    j.rate = sample_rate ? sample_rate : bm_autolog_sample_rate(log);
    rc = collect(&j, log);
    if (rc == BM_OK) rc = pass(&j, log);          /* counts */
    if (rc == BM_OK) rc = write_file(&j, log, tmp, take_number);
    if (rc == BM_OK) rc = bm_fs_rename(tmp, path);
    else bm_fs_remove(tmp);
    if (rc == BM_OK) rc = bm_fs_sync_dir(take_dir);
    for (uint32_t i = 0; i < j.n; i++) free(j.strips[i].buf);
    free(j.strips);
    bm_autolog_close(log);
    return rc;
}
